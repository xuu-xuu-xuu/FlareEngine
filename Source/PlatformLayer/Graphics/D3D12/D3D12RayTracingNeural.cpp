#include "D3D12RayTracingNeural.h"
#include "D3D12Context.h"
#include "D3D12Memory.h"
#include "D3D12Presentation.h"
#include "D3D12Result.h"
#include "D3D12StateTracker.h"
#include "CoreLayer/Hash.h"
#include "CoreLayer/Localization.h"
#include "CoreLayer/Log.h"
#include "PlatformLayer/Windows/ExecutablePath.h"
#include <dxcapi.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <fstream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

namespace
{
using Json = nlohmann::json;

constexpr char NeuralShaderMagic[8]{'S', 'E', 'N', 'N', 'S', 'H', 'D', '3'};
constexpr char WeightFileMagicV4[8]{'S', 'E', 'N', 'N', '4', '\0', '\0', '\0'};
constexpr std::size_t MaxNeuralFileBytes = 16 * 1024 * 1024;
constexpr UINT64 WeightCbBytes = 16384ull; // 1024 * Half8 = 16 KiB Root SRV StructuredBuffer<uint4> 权重缓冲

constexpr UINT NeuralSrvCount = 15; // t0..t14 (t12/t13 = R32_UINT 压缩可见性历史/几何, t14 = RG16F 逐物体运动矢量)
constexpr UINT NeuralUavCount = 5;  // u0..u4 (u4 = R32_UINT 阶段1 PassA 复用乒乓缓冲)
constexpr UINT PassDescStride = NeuralSrvCount + NeuralUavCount; // 19 descriptors per dispatch
constexpr UINT MaxNeuralPassesPerFrame = 11; // 5 Vis + 6 Ind

enum NeuralStage : UINT
{
    StageIndConv0 = 0,
    StageIndConv1 = 1,
    StageIndConv2 = 2,
    StageIndConv3 = 3,
    StageIndApply = 4,
    StageVisConv0 = 5,
    StageVisConv1 = 6,
    StageVisConv2 = 7,
    StageVisApply = 8,
    StageIndPre   = 9,
    StageVisPre   = 10,
    StageCount    = 11
};

constexpr const wchar_t* StageEntryNames[StageCount]{
    L"CSIndConv0",
    L"CSIndConv1",
    L"CSIndConv2",
    L"CSIndConv3",
    L"CSApplyNeuralKernel",
    L"CSVisConv0",
    L"CSVisConv1",
    L"CSVisConv2",
    L"CSApplyVisNeural",
    L"CSIndPassA",
    L"CSVisPassA"
};

// 与 RayTracingNeural.hlsl 中 StructuredBuffer<uint4> wBuf (t0, space1; 1024 * Half8) 严格一致
constexpr UINT OffIndStemW = 0u,   OffIndStemB = 192u;
constexpr UINT OffIndDw1W  = 195u, OffIndDw1B  = 222u;
constexpr UINT OffIndPw1W  = 225u, OffIndPw1B  = 297u;
constexpr UINT OffIndDw2W  = 300u, OffIndDw2B  = 327u;
constexpr UINT OffIndPw2W  = 330u, OffIndPw2B  = 402u;
constexpr UINT OffIndDw3W  = 405u, OffIndDw3B  = 432u;
constexpr UINT OffIndHeadW = 435u, OffIndHeadB = 531u;

constexpr UINT OffVisStemW = 535u, OffVisStemB = 599u;
constexpr UINT OffVisDw1W  = 601u, OffVisDw1B  = 619u;
constexpr UINT OffVisPw1W  = 621u, OffVisPw1B  = 653u;
constexpr UINT OffVisDw2W  = 655u, OffVisDw2B  = 673u;
constexpr UINT OffVisHeadW = 675u, OffVisHeadB = 707u;

struct PackedWeightBank
{
    std::array<std::uint16_t, 8192> fp16{}; // 16,384 bytes = 1024 * Half8
    UINT indOutChannels = 26;
    UINT visOutTaps = 9;
    bool enableAniso = true;
    bool enableTempGate = true;
    bool hasVisWeights = false;
    bool valid = false;
};

UINT64 AlignUp(UINT64 v, UINT64 a) noexcept
{
    return (v + a - 1ull) & ~(a - 1ull);
}

void AppendU32(std::vector<std::uint8_t>& out, UINT value)
{
    for (UINT shift = 0; shift < 32; shift += 8)
        out.push_back(static_cast<std::uint8_t>(value >> shift));
}

UINT ReadU32(const std::uint8_t* p) noexcept
{
    return UINT(p[0]) | (UINT(p[1]) << 8) | (UINT(p[2]) << 16) | (UINT(p[3]) << 24);
}

bool IsNeuralDisabledByEnv() noexcept
{
    wchar_t buf[16]{};
    const DWORD n = GetEnvironmentVariableW(L"FLARE_DISABLE_RT_NEURAL", buf, 16);
    return n > 0 && !(n == 1 && buf[0] == L'0');
}

bool ReadFileBytes(const fs::path& path, std::vector<std::uint8_t>& out)
{
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return false;
    const auto size = in.tellg();
    if (size <= 0 || static_cast<UINT64>(size) > MaxNeuralFileBytes) return false;
    out.resize(static_cast<std::size_t>(size));
    in.seekg(0);
    return static_cast<bool>(in.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(size)));
}

bool AtomicWriteFile(const fs::path& path, std::span<const std::uint8_t> bytes)
{
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec || bytes.size() > MAXDWORD) return false;
    static std::atomic<UINT64> seq{1};
    auto tmp = path;
    tmp += L".tmp." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(seq++);
    HANDLE file = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const bool ok = WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr)
        && written == bytes.size() && FlushFileBuffers(file);
    const bool closed = CloseHandle(file) != FALSE;
    if (!ok || !closed || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

std::tuple<unsigned, unsigned, unsigned, unsigned> ParseSdkVer(std::wstring_view text)
{
    unsigned parts[4]{};
    std::size_t part = 0;
    unsigned cur = 0;
    for (wchar_t ch : text)
    {
        if (ch >= L'0' && ch <= L'9') cur = cur * 10u + unsigned(ch - L'0');
        else if (ch == L'.') { if (part < 4) parts[part++] = cur; cur = 0; }
        else return {};
    }
    if (part < 4) parts[part] = cur;
    return {parts[0], parts[1], parts[2], parts[3]};
}

fs::path FindDxcDir()
{
    std::array<wchar_t, 32768> buf{};
    const DWORD n = SearchPathW(nullptr, L"dxcompiler.dll", nullptr, static_cast<DWORD>(buf.size()), buf.data(), nullptr);
    if (n > 0 && n < buf.size())
    {
        std::error_code ec;
        const fs::path cand = fs::path(buf.data()).parent_path();
        if (fs::exists(cand / "dxil.dll", ec) && !ec) return cand;
    }
    std::vector<fs::path> roots;
    wchar_t pf86[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"ProgramFiles(x86)", pf86, MAX_PATH) > 0)
        roots.push_back(fs::path(pf86) / "Windows Kits/10/bin");
    roots.push_back(L"C:/Program Files (x86)/Windows Kits/10/bin");

    std::tuple<unsigned, unsigned, unsigned, unsigned> bestVer{};
    fs::path bestDir;
    std::error_code ec;
    for (const auto& root : roots)
    {
        if (!fs::exists(root, ec) || ec) continue;
        for (const auto& entry : fs::directory_iterator(root, ec))
        {
            if (ec || !entry.is_directory(ec)) continue;
            const auto cand = entry.path() / "x64";
            if (!fs::exists(cand / "dxcompiler.dll", ec) || !fs::exists(cand / "dxil.dll", ec)) continue;
            const auto ver = ParseSdkVer(entry.path().filename().wstring());
            if (ver > bestVer) { bestVer = ver; bestDir = cand; }
        }
    }
    return bestDir;
}

bool CompileNeuralCsBlob(const fs::path& sourcePath, std::span<const std::uint8_t> sourceBytes,
    const wchar_t* entryPoint, std::vector<std::uint8_t>& outBlob)
{
    static HMODULE sDxcMod = nullptr;
    static DxcCreateInstanceProc sDxcCreate = nullptr;
    if (!sDxcCreate)
    {
        const fs::path dir = FindDxcDir();
        if (!dir.empty())
        {
            LoadLibraryExW((dir / "dxil.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            sDxcMod = LoadLibraryExW((dir / "dxcompiler.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        }
        else
        {
            LoadLibraryW(L"dxil.dll");
            sDxcMod = LoadLibraryW(L"dxcompiler.dll");
        }
        if (sDxcMod)
            sDxcCreate = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(sDxcMod, "DxcCreateInstance"));
    }
    if (!sDxcCreate) return false;

    ComPtr<IDxcUtils> utils;
    ComPtr<IDxcCompiler3> compiler;
    if (FAILED(sDxcCreate(CLSID_DxcUtils, IID_PPV_ARGS(utils.GetAddressOf())))
        || FAILED(sDxcCreate(CLSID_DxcCompiler, IID_PPV_ARGS(compiler.GetAddressOf()))))
    {
        return false;
    }

    const std::wstring srcName = sourcePath.wstring();
    const wchar_t* args[]{
        srcName.c_str(),
        L"-E", entryPoint,
        L"-T", L"cs_6_5",
        L"-enable-16bit-types",
        L"-O3",
        L"-HV", L"2021"
    };
    DxcBuffer srcBuf{sourceBytes.data(), sourceBytes.size(), DXC_CP_UTF8};
    ComPtr<IDxcResult> result;
    if (FAILED(compiler->Compile(&srcBuf, args, static_cast<UINT32>(std::size(args)), nullptr,
        IID_PPV_ARGS(result.GetAddressOf()))) || !result)
    {
        return false;
    }

    HRESULT status = E_FAIL;
    result->GetStatus(&status);
    if (FAILED(status))
    {
        ComPtr<IDxcBlobUtf8> errors;
        if (SUCCEEDED(result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(errors.GetAddressOf()), nullptr))
            && errors && errors->GetStringLength() > 0)
        {
            Log(LogLevel::Error, std::string("RayTracingNeural DXC: ") + errors->GetStringPointer());
        }
        return false;
    }

    ComPtr<IDxcBlob> obj;
    if (FAILED(result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(obj.GetAddressOf()), nullptr))
        || !obj || obj->GetBufferSize() == 0)
    {
        return false;
    }
    outBlob.resize(obj->GetBufferSize());
    std::memcpy(outBlob.data(), obj->GetBufferPointer(), outBlob.size());
    return true;
}

Json MakeShaderIdentity(std::span<const std::uint8_t> sourceBytes)
{
    const std::string sha = flare::Sha256(sourceBytes);
    if (sha.empty()) return {};
    return Json{
        {"schema", 10},
        {"profile", "cs_6_5_reblur_kpn_v4"},
        {"stage_count", StageCount},
        {"source_sha256", sha}
    };
}

bool LoadPrecompiledNeuralShaders(const fs::path& sebinPath, const Json* expectedId,
    std::array<std::vector<std::uint8_t>, StageCount>& blobs)
{
    std::vector<std::uint8_t> raw;
    if (!ReadFileBytes(sebinPath, raw) || raw.size() < 12 + StageCount * 4u) return false;
    if (std::memcmp(raw.data(), NeuralShaderMagic, 8) != 0) return false;
    const UINT jsonLen = ReadU32(raw.data() + 8);
    std::array<UINT, StageCount> lengths{};
    UINT64 total = 12ull + StageCount * 4ull + jsonLen;
    for (UINT i = 0; i < StageCount; ++i)
    {
        lengths[i] = ReadU32(raw.data() + 12 + i * 4u);
        if (lengths[i] == 0) return false;
        total += lengths[i];
    }
    if (total != raw.size()) return false;
    const std::size_t jsonStart = 12u + StageCount * 4u;
    if (expectedId)
    {
        const Json meta = Json::parse(raw.begin() + jsonStart, raw.begin() + jsonStart + jsonLen, nullptr, false);
        if (meta.is_discarded() || meta != *expectedId) return false;
    }
    std::size_t cursor = jsonStart + jsonLen;
    for (UINT i = 0; i < StageCount; ++i)
    {
        blobs[i].assign(raw.begin() + cursor, raw.begin() + cursor + lengths[i]);
        cursor += lengths[i];
    }
    return true;
}

// 将标准卷积 (OutC, InC, KH, KW) 按 (ky, kx, ic, oc) 写入 Half8 常量表，供 Accum8To32 / Accum8To16 编译期立即数读取。
bool PackDenseConvToCb(std::span<const std::uint8_t> payload, UINT64 wOff, UINT64 wBytes,
    UINT64 bOff, UINT64 bBytes, UINT outC, UINT paddedOutC, UINT inC, UINT kh, UINT kw,
    UINT dstWeightHalf8, UINT dstBiasHalf8, PackedWeightBank& bank)
{
    const UINT64 expectedW = UINT64(outC) * inC * kh * kw * 2ull;
    const UINT64 expectedB = UINT64(outC) * 2ull;
    if ((paddedOutC % 8u) != 0u || wBytes != expectedW || bBytes != expectedB
        || wOff + wBytes > payload.size() || bOff + bBytes > payload.size())
    {
        return false;
    }
    const auto* wSrc = reinterpret_cast<const std::uint16_t*>(payload.data() + wOff);
    const auto* bSrc = reinterpret_cast<const std::uint16_t*>(payload.data() + bOff);
    const std::size_t wDstBase = std::size_t(dstWeightHalf8) * 8u;
    const std::size_t bDstBase = std::size_t(dstBiasHalf8) * 8u;
    if (wDstBase + std::size_t(kh) * kw * inC * paddedOutC > bank.fp16.size()
        || bDstBase + paddedOutC > bank.fp16.size())
    {
        return false;
    }

    for (UINT ky = 0; ky < kh; ++ky)
    {
        for (UINT kx = 0; kx < kw; ++kx)
        {
            const std::size_t tapOff = (std::size_t(ky) * kw + kx) * inC * paddedOutC;
            for (UINT ic = 0; ic < inC; ++ic)
            {
                const std::size_t icOff = wDstBase + tapOff + std::size_t(ic) * paddedOutC;
                for (UINT oc = 0; oc < outC; ++oc)
                {
                    const std::size_t srcIdx = ((std::size_t(oc) * inC + ic) * kh + ky) * kw + kx;
                    bank.fp16[icOff + oc] = wSrc[srcIdx];
                }
            }
        }
    }
    for (UINT oc = 0; oc < outC; ++oc)
        bank.fp16[bDstBase + oc] = bSrc[oc];
    return true;
}

// 将深度卷积 (C, 1, 3, 3) 按 (ky, kx, c) 写入 Half8 常量表，每次 tap 读取直接向量化 MadHalf8。
bool PackDepthwiseConvToCb(std::span<const std::uint8_t> payload, UINT64 wOff, UINT64 wBytes,
    UINT64 bOff, UINT64 bBytes, UINT channels, UINT dstWeightHalf8, UINT dstBiasHalf8, PackedWeightBank& bank)
{
    const UINT64 expectedW = UINT64(channels) * 9ull * 2ull;
    const UINT64 expectedB = UINT64(channels) * 2ull;
    if ((channels % 8u) != 0u || wBytes != expectedW || bBytes != expectedB
        || wOff + wBytes > payload.size() || bOff + bBytes > payload.size())
    {
        return false;
    }
    const auto* wSrc = reinterpret_cast<const std::uint16_t*>(payload.data() + wOff);
    const auto* bSrc = reinterpret_cast<const std::uint16_t*>(payload.data() + bOff);
    const std::size_t wDstBase = std::size_t(dstWeightHalf8) * 8u;
    const std::size_t bDstBase = std::size_t(dstBiasHalf8) * 8u;
    if (wDstBase + std::size_t(9u) * channels > bank.fp16.size()
        || bDstBase + channels > bank.fp16.size())
    {
        return false;
    }

    for (UINT ky = 0; ky < 3u; ++ky)
    {
        for (UINT kx = 0; kx < 3u; ++kx)
        {
            const std::size_t tapOff = wDstBase + (std::size_t(ky) * 3u + kx) * channels;
            for (UINT c = 0; c < channels; ++c)
                bank.fp16[tapOff + c] = wSrc[(std::size_t(c) * 3u + ky) * 3u + kx];
        }
    }
    for (UINT c = 0; c < channels; ++c)
        bank.fp16[bDstBase + c] = bSrc[c];
    return true;
}

bool LoadWeightFile(const fs::path& path, PackedWeightBank& out)
{
    out = {};
    std::vector<std::uint8_t> raw;
    if (!ReadFileBytes(path, raw) || raw.size() < 256) return false;
    const bool isV4 = (std::memcmp(raw.data(), WeightFileMagicV4, 8) == 0);
    if (!isV4) return false;

    const UINT jsonLen = ReadU32(raw.data() + 8);
    const UINT tensorCount = ReadU32(raw.data() + 12);
    const UINT64 payloadStart = AlignUp(16ull + jsonLen, 256ull);
    if (tensorCount < 14u || payloadStart >= raw.size()) return false;

    const Json meta = Json::parse(raw.begin() + 16, raw.begin() + 16 + jsonLen, nullptr, false);
    if (meta.is_discarded() || !meta.is_object()) return false;
    if (meta.value("schema", 0) != 4 || meta.value("dtype", std::string{}) != "float16")
        return false;

    const UINT64 payloadBytes = meta.value("payload_bytes", UINT64{0});
    const std::string expectedSha = meta.value("payload_sha256", std::string{});
    if (payloadStart + payloadBytes != raw.size() || expectedSha.empty()) return false;

    const std::span<const std::uint8_t> payloadSpan(raw.data() + payloadStart, static_cast<std::size_t>(payloadBytes));
    if (flare::Sha256(payloadSpan) != expectedSha) return false;

    const auto& tensorsJson = meta.at("tensors");
    if (!tensorsJson.is_array() || tensorsJson.size() != tensorCount) return false;

    struct TensorEntry { std::array<UINT, 4> shape{}; UINT64 off = 0, bytes = 0; bool found = false; };
    auto findTensor = [&](const std::string& name) -> TensorEntry {
        for (const auto& tj : tensorsJson)
        {
            if (tj.value("name", std::string{}) != name) continue;
            const auto sh = tj.value("shape", std::vector<UINT>{});
            if (sh.size() != 4) return {};
            return {{sh[0], sh[1], sh[2], sh[3]}, tj.value("offset", UINT64{0}), tj.value("bytes", UINT64{0}), true};
        }
        return {};
    };

    // 1. 解析阶段 2 融合 ConvNeXt 间接光网络权重（14 张量）
    const auto stW = findTensor("conv_stem.weight"), stB = findTensor("conv_stem.bias");
    const auto d1W = findTensor("dw1.weight"),       d1B = findTensor("dw1.bias");
    const auto p1W = findTensor("pw1.weight"),       p1B = findTensor("pw1.bias");
    const auto d2W = findTensor("dw2.weight"),       d2B = findTensor("dw2.bias");
    const auto p2W = findTensor("pw2.weight"),       p2B = findTensor("pw2.bias");
    const auto d3W = findTensor("dw3.weight"),       d3B = findTensor("dw3.bias");
    const auto hdW = findTensor("head.weight"),      hdB = findTensor("head.bias");
    if (!stW.found || !stB.found || !d1W.found || !d1B.found || !p1W.found || !p1B.found
        || !d2W.found || !d2B.found || !p2W.found || !p2B.found || !d3W.found || !d3B.found
        || !hdW.found || !hdB.found)
    {
        return false;
    }
    const UINT expectedIndOut = 28u;
    if (stW.shape != std::array<UINT, 4>{24, 16, 2, 2}
        || d1W.shape != std::array<UINT, 4>{24, 1, 3, 3}
        || p1W.shape != std::array<UINT, 4>{24, 24, 1, 1}
        || d2W.shape != std::array<UINT, 4>{24, 1, 3, 3}
        || p2W.shape != std::array<UINT, 4>{24, 24, 1, 1}
        || d3W.shape != std::array<UINT, 4>{24, 1, 3, 3}
        || hdW.shape != std::array<UINT, 4>{expectedIndOut, 24, 1, 1})
    {
        return false;
    }

    if (!PackDenseConvToCb(payloadSpan, stW.off, stW.bytes, stB.off, stB.bytes, 24, 24, 16, 2, 2, OffIndStemW, OffIndStemB, out)
        || !PackDepthwiseConvToCb(payloadSpan, d1W.off, d1W.bytes, d1B.off, d1B.bytes, 24, OffIndDw1W, OffIndDw1B, out)
        || !PackDenseConvToCb(payloadSpan, p1W.off, p1W.bytes, p1B.off, p1B.bytes, 24, 24, 24, 1, 1, OffIndPw1W, OffIndPw1B, out)
        || !PackDepthwiseConvToCb(payloadSpan, d2W.off, d2W.bytes, d2B.off, d2B.bytes, 24, OffIndDw2W, OffIndDw2B, out)
        || !PackDenseConvToCb(payloadSpan, p2W.off, p2W.bytes, p2B.off, p2B.bytes, 24, 24, 24, 1, 1, OffIndPw2W, OffIndPw2B, out)
        || !PackDepthwiseConvToCb(payloadSpan, d3W.off, d3W.bytes, d3B.off, d3B.bytes, 24, OffIndDw3W, OffIndDw3B, out)
        || !PackDenseConvToCb(payloadSpan, hdW.off, hdW.bytes, hdB.off, hdB.bytes, expectedIndOut, 32, 24, 1, 1, OffIndHeadW, OffIndHeadB, out))
    {
        return false;
    }
    out.indOutChannels = expectedIndOut;
    out.visOutTaps = meta.value("vis_out_taps", 9u);
    out.enableAniso = meta.value("enable_aniso", true);
    out.enableTempGate = meta.value("enable_temp_gate", true);

    // 2. 可选解析阶段 1 可见性 ConvNeXt 权重（10 张量）
    const auto vsW = findTensor("vis.stem.weight"), vsB = findTensor("vis.stem.bias");
    const auto vd1W = findTensor("vis.dw1.weight"), vd1B = findTensor("vis.dw1.bias");
    const auto vp1W = findTensor("vis.pw1.weight"), vp1B = findTensor("vis.pw1.bias");
    const auto vd2W = findTensor("vis.dw2.weight"), vd2B = findTensor("vis.dw2.bias");
    const auto vhW = findTensor("vis.head.weight"), vhB = findTensor("vis.head.bias");
    if (vsW.found && vsB.found && vd1W.found && vd1B.found && vp1W.found && vp1B.found
        && vd2W.found && vd2B.found && vhW.found && vhB.found)
    {
        if (vsW.shape == std::array<UINT, 4>{16, 8, 2, 2}
            && vd1W.shape == std::array<UINT, 4>{16, 1, 3, 3}
            && vp1W.shape == std::array<UINT, 4>{16, 16, 1, 1}
            && vd2W.shape == std::array<UINT, 4>{16, 1, 3, 3}
            && vhW.shape == std::array<UINT, 4>{16, 16, 1, 1}
            && PackDenseConvToCb(payloadSpan, vsW.off, vsW.bytes, vsB.off, vsB.bytes, 16, 16, 8, 2, 2, OffVisStemW, OffVisStemB, out)
            && PackDepthwiseConvToCb(payloadSpan, vd1W.off, vd1W.bytes, vd1B.off, vd1B.bytes, 16, OffVisDw1W, OffVisDw1B, out)
            && PackDenseConvToCb(payloadSpan, vp1W.off, vp1W.bytes, vp1B.off, vp1B.bytes, 16, 16, 16, 1, 1, OffVisPw1W, OffVisPw1B, out)
            && PackDepthwiseConvToCb(payloadSpan, vd2W.off, vd2W.bytes, vd2B.off, vd2B.bytes, 16, OffVisDw2W, OffVisDw2B, out)
            && PackDenseConvToCb(payloadSpan, vhW.off, vhW.bytes, vhB.off, vhB.bytes, 16, 16, 16, 1, 1, OffVisHeadW, OffVisHeadB, out))
        {
            out.hasVisWeights = true;
        }
    }

    out.valid = true;
    return true;
}

fs::path ResolveAssetPath(const fs::path& rel)
{
    std::error_code ec;
    const fs::path exePath = GetExecutableDirectory() / rel;
    if (fs::exists(exePath, ec) && !ec) return exePath;
    const fs::path cwdPath = fs::current_path(ec) / rel;
    if (!ec && fs::exists(cwdPath, ec) && !ec) return cwdPath;
    return {};
}
UINT64 TrackedNeuralResourceSerial(const D3D12Presentation& p, const ID3D12Resource* res) noexcept
{
    if (!res) return 0;
    if (p.states)
    {
        if (const auto rec = p.states->Find(*const_cast<ID3D12Resource*>(res)))
            return rec->serial;
    }
    return static_cast<UINT64>(reinterpret_cast<std::uintptr_t>(res));
}
} // namespace

struct NeuralVisDescCacheKey
{
    UINT64 targetsSerial = 0;
    UINT64 depthSerial = 0;
    SIZE_T depthSrvPtr = 0;
    UINT64 normalSerial = 0;
    SIZE_T normalSrvPtr = 0;
    UINT64 matSerial = 0;
    SIZE_T matSrvPtr = 0;
    UINT64 velSerial = 0;
    SIZE_T velSrvPtr = 0;
    UINT64 vHistSerial = 0;
    UINT64 vScratchSerial = 0;
    UINT64 vMomSerial = 0;
    UINT64 visOutSerial = 0;
    bool valid = false;
    bool operator==(const NeuralVisDescCacheKey&) const = default;
};

struct NeuralIndDescCacheKey
{
    UINT64 targetsSerial = 0;
    UINT64 depthSerial = 0;
    SIZE_T depthSrvPtr = 0;
    UINT64 normalSerial = 0;
    SIZE_T normalSrvPtr = 0;
    UINT64 matSerial = 0;
    SIZE_T matSrvPtr = 0;
    UINT64 velSerial = 0;
    SIZE_T velSrvPtr = 0;
    UINT64 sHistSerial = 0;
    UINT64 gHistSerial = 0;
    UINT64 sPreSerial = 0;
    UINT64 gPreSerial = 0;
    UINT64 hHistSerial = 0;
    UINT64 momSerial = 0;
    UINT64 sRawSerial = 0;
    UINT64 gRawSerial = 0;
    UINT64 hRawSerial = 0;
    UINT64 specPing0Serial = 0;
    UINT64 giPing0Serial = 0;
    bool valid = false;
    bool operator==(const NeuralIndDescCacheKey&) const = default;
};

struct D3D12RayTracingNeuralTargets
{
    UINT halfW = 0, halfH = 0, evenHalfW = 0, evenHalfH = 0, quarterW = 0, quarterH = 0;
    UINT64 featBufBytes = 0;
    UINT64 allocatedBytes = 0;

    ComPtr<ID3D12DescriptorHeap> descriptorHeap;
    ComPtr<ID3D12Resource> featBuf0; // 1/8 分辨率特征乒乓缓冲 A（阶段 1/2 复用，1080p 约 1.98 MiB）
    ComPtr<ID3D12Resource> featBuf1; // 1/8 分辨率特征乒乓缓冲 B（阶段 1/2 复用，1080p 约 1.98 MiB）
    std::array<NeuralVisDescCacheKey, D3D12Presentation::frameCount> visDescCache{};
    std::array<NeuralIndDescCacheKey, D3D12Presentation::frameCount> indDescCache{};
};

struct D3D12RayTracingNeuralSystem
{
    ComPtr<ID3D12RootSignature> rootSignature;
    std::array<ComPtr<ID3D12PipelineState>, StageCount> pipelines;
    ComPtr<ID3D12Resource> weightCbDevice; // 16 KiB DEFAULT 常量缓存（VRAM 常驻，全线程组广播）
    ComPtr<ID3D12Resource> weightCbUpload;
    bool weightsUploaded = false;
    UINT64 uploadFenceValue = 0;

    PackedWeightBank bank;
    bool initialized = false;
    bool unavailable = false;

    bool EnsureInitialized(ID3D12Device& device, const Localization& text)
    {
        if (initialized) return true;
        if (unavailable) return false;

        // 0. 显式预检原生 16 位着色器运算与 SM 6.5 能力，不支持时在创建 PSO 前优雅回退至 SVGF
        D3D12_FEATURE_DATA_D3D12_OPTIONS4 opt4{};
        D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_5};
        if (FAILED(device.CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS4, &opt4, sizeof(opt4)))
            || !opt4.Native16BitShaderOpsSupported
            || FAILED(device.CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm)))
            || sm.HighestShaderModel < D3D_SHADER_MODEL_6_5)
        {
            unavailable = true;
            return false;
        }

        // 1. 加载并 SHA-256 校验 SENN4 双阶段权重包
        const fs::path weightPath = ResolveAssetPath("Resources/Lighting/rt-reconstruction.senn");
        if (weightPath.empty() || !LoadWeightFile(weightPath, bank))
        {
            unavailable = true;
            return false;
        }

        // 2. 加载预编译 SENNSHD3 或实时 DXC 编译 11 个 SM 6.5 片上卷积着色器
        const fs::path shaderSrcPath = ResolveAssetPath("Resources/Shaders/RayTracingNeural.hlsl");
        const fs::path sebinPath = ResolveAssetPath("Resources/Shaders/RayTracingNeural.hlsl.sebin");
        std::array<std::vector<std::uint8_t>, StageCount> blobs;
        bool shadersLoaded = false;
        if (!shaderSrcPath.empty())
        {
            std::vector<std::uint8_t> srcBytes;
            if (ReadFileBytes(shaderSrcPath, srcBytes))
            {
                const Json id = MakeShaderIdentity(srcBytes);
                if (!sebinPath.empty() && !id.is_null()
                    && LoadPrecompiledNeuralShaders(sebinPath, &id, blobs))
                {
                    shadersLoaded = true;
                }
                else
                {
                    bool ok = true;
                    for (UINT i = 0; i < StageCount && ok; ++i)
                        ok = CompileNeuralCsBlob(shaderSrcPath, srcBytes, StageEntryNames[i], blobs[i]);
                    shadersLoaded = ok;
                }
            }
        }
        else if (!sebinPath.empty() && LoadPrecompiledNeuralShaders(sebinPath, nullptr, blobs))
        {
            shadersLoaded = true;
        }
        if (!shadersLoaded)
        {
            unavailable = true;
            return false;
        }

        // 3. 创建根签名（b0 帧常量 + b1 8x32-bit 调度常量 + t0,space1 16KiB 权重 Root SRV + t0..t13 SRV + u0..u4 UAV）
        D3D12_DESCRIPTOR_RANGE srvRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, NeuralSrvCount, 0, 0, 0};
        D3D12_DESCRIPTOR_RANGE uavRange{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, NeuralUavCount, 0, 0, 0};
        D3D12_ROOT_PARAMETER params[5]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[0].Descriptor = {0, 0};
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[1].Constants = {1, 0, 8};
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[2].Descriptor = {0, 1}; // StructuredBuffer<uint4> wBuf : register(t0, space1)
        params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[3].DescriptorTable = {1, &srvRange};
        params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[4].DescriptorTable = {1, &uavRange};
        for (auto& prm : params) prm.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC rsDesc{5, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> sigBlob, errBlob;
        if (FAILED(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob))
            || FAILED(device.CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(),
                IID_PPV_ARGS(rootSignature.GetAddressOf()))))
        {
            unavailable = true;
            return false;
        }

        for (UINT i = 0; i < StageCount; ++i)
        {
            D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
            psoDesc.pRootSignature = rootSignature.Get();
            psoDesc.CS = {blobs[i].data(), blobs[i].size()};
            if (FAILED(device.CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(pipelines[i].GetAddressOf()))))
            {
                unavailable = true;
                return false;
            }
        }

        // 4. 创建 16 KiB 硬件常量缓存（DEFAULT VRAM 常驻 + 一次性 Upload 中转）
        D3D12_RESOURCE_DESC cbDesc{};
        cbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        cbDesc.Width = WeightCbBytes;
        cbDesc.Height = cbDesc.DepthOrArraySize = cbDesc.MipLevels = 1;
        cbDesc.Format = DXGI_FORMAT_UNKNOWN;
        cbDesc.SampleDesc = {1, 0};
        cbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        D3D12_HEAP_PROPERTIES defHeap{};
        defHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
        defHeap.CreationNodeMask = defHeap.VisibleNodeMask = 1;
        if (FAILED(device.CreateCommittedResource(&defHeap, D3D12_HEAP_FLAG_NONE, &cbDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(weightCbDevice.GetAddressOf()))))
        {
            unavailable = true;
            return false;
        }

        D3D12_HEAP_PROPERTIES upHeap{};
        upHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
        upHeap.CreationNodeMask = upHeap.VisibleNodeMask = 1;
        if (FAILED(device.CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &cbDesc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(weightCbUpload.GetAddressOf()))))
        {
            unavailable = true;
            return false;
        }
        void* mapped = nullptr;
        const D3D12_RANGE noRead{0, 0};
        if (FAILED(weightCbUpload->Map(0, &noRead, &mapped)) || !mapped)
        {
            unavailable = true;
            return false;
        }
        std::memcpy(mapped, bank.fp16.data(), WeightCbBytes);
        weightCbUpload->Unmap(0, nullptr);

        (void)text;
        initialized = true;
        return true;
    }

    void EnsureWeightsUploaded(ID3D12GraphicsCommandList& commands, UINT64 nextFence)
    {
        if (weightsUploaded || !weightCbDevice || !weightCbUpload) return;
        commands.CopyBufferRegion(weightCbDevice.Get(), 0, weightCbUpload.Get(), 0, WeightCbBytes);
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = weightCbDevice.Get();
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        commands.ResourceBarrier(1, &b);
        weightsUploaded = true;
        uploadFenceValue = nextFence;
    }
};

bool WriteD3D12RayTracingNeuralShaders(const fs::path& sourcePath,
    const fs::path& outputPath, const Localization& text)
{
    (void)text;
    std::vector<std::uint8_t> srcBytes;
    if (!ReadFileBytes(sourcePath, srcBytes)) return false;
    const Json id = MakeShaderIdentity(srcBytes);
    if (id.is_null()) return false;

    std::array<std::vector<std::uint8_t>, StageCount> blobs;
    for (UINT i = 0; i < StageCount; ++i)
    {
        if (!CompileNeuralCsBlob(sourcePath, srcBytes, StageEntryNames[i], blobs[i]))
            return false;
    }

    const std::string idStr = id.dump();
    std::size_t totalBytes = 12u + StageCount * 4u + idStr.size();
    for (const auto& b : blobs) totalBytes += b.size();

    std::vector<std::uint8_t> out;
    out.reserve(totalBytes);
    out.insert(out.end(), NeuralShaderMagic, NeuralShaderMagic + 8);
    AppendU32(out, static_cast<UINT>(idStr.size()));
    for (const auto& b : blobs) AppendU32(out, static_cast<UINT>(b.size()));
    out.insert(out.end(), idStr.begin(), idStr.end());
    for (const auto& b : blobs) out.insert(out.end(), b.begin(), b.end());

    const std::string sidecarStr = id.dump(2);
    auto sidecarPath = outputPath;
    sidecarPath += L".json";
    return AtomicWriteFile(outputPath, out)
        && AtomicWriteFile(sidecarPath, {reinterpret_cast<const std::uint8_t*>(sidecarStr.data()), sidecarStr.size()});
}

void ReleaseD3D12RayTracingNeural(D3D12RayTracingTargets& targets) noexcept
{
    if (targets.neural)
    {
        if (targets.allocatedBytes >= targets.neural->allocatedBytes)
            targets.allocatedBytes -= targets.neural->allocatedBytes;
        targets.neural.reset();
    }
}

bool HasD3D12RayTracingNeuralVisibility(const std::shared_ptr<D3D12RayTracingNeuralSystem>& system) noexcept
{
    return system && system->initialized && system->bank.hasVisWeights;
}

bool PrepareD3D12RayTracingNeural(D3D12Presentation& p,
    std::shared_ptr<D3D12RayTracingNeuralSystem>& sysPtr,
    D3D12RayTracingTargets& targets,
    const Localization& text)
{
    auto releaseTargets = [&]() { ReleaseD3D12RayTracingNeural(targets); };

    if (IsNeuralDisabledByEnv() || !p.queue || !p.memory || targets.halfWidth == 0 || targets.halfHeight == 0)
    {
        releaseTargets();
        return false;
    }

    ComPtr<ID3D12Device> device;
    if (FAILED(p.queue->GetDevice(IID_PPV_ARGS(device.GetAddressOf()))) || !device)
    {
        releaseTargets();
        return false;
    }

    if (!sysPtr) sysPtr = std::make_shared<D3D12RayTracingNeuralSystem>();
    auto& sys = *sysPtr;
    if (!sys.EnsureInitialized(*device.Get(), text))
    {
        releaseTargets();
        return false;
    }

    // 16 KiB 常量缓存上传完成后释放中转 Upload 缓冲
    if (sys.weightsUploaded && sys.weightCbUpload && p.fence
        && p.fence->GetCompletedValue() >= sys.uploadFenceValue)
    {
        sys.weightCbUpload.Reset();
    }

    if (targets.neural && targets.neural->halfW == targets.halfWidth && targets.neural->halfH == targets.halfHeight)
        return true;

    releaseTargets();

    const UINT halfW = targets.halfWidth;
    const UINT halfH = targets.halfHeight;
    const UINT quarterW = (std::max)(1u, (halfW + 1u) / 2u);
    const UINT quarterH = (std::max)(1u, (halfH + 1u) / 2u);
    const UINT evenQW = (quarterW + 1u) & ~1u;
    const UINT evenQH = (quarterH + 1u) & ~1u;
    const UINT eW = (std::max)(1u, evenQW / 2u);
    const UINT eH = (std::max)(1u, evenQH / 2u);
    const UINT64 featBytes = AlignUp(UINT64(eW) * eH * 64ull, 256ull); // 1/8 分辨率 32 FP16 = 64B/px (1080p 下仅 1.98 MiB)

    auto next = std::make_shared<D3D12RayTracingNeuralTargets>();
    next->halfW = halfW;
    next->halfH = halfH;
    next->evenHalfW = evenQW;
    next->evenHalfH = evenQH;
    next->quarterW = eW;
    next->quarterH = eH;
    next->featBufBytes = featBytes;

    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heapDesc.NumDescriptors = D3D12Presentation::frameCount * MaxNeuralPassesPerFrame * PassDescStride;
    heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(next->descriptorHeap.GetAddressOf()))))
        return false;

    auto makeFeatBuf = [&](ComPtr<ID3D12Resource>& outBuf, const char* name) -> bool {
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = featBytes;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN;
        bd.SampleDesc = {1, 0};
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (!CheckGraphicsResult(p.memory->Create(bd, D3D12_RESOURCE_STATE_COMMON, nullptr, outBuf, name),
            text, "D3D12.PostTargetsFailed"))
        {
            return false;
        }
        if (const auto alloc = p.memory->Allocation(*outBuf.Get()))
            next->allocatedBytes += alloc->bytes;
        return true;
    };

    if (!makeFeatBuf(next->featBuf0, "RT.NeuralFeatA")
        || !makeFeatBuf(next->featBuf1, "RT.NeuralFeatB"))
    {
        return false;
    }

    targets.allocatedBytes += next->allocatedBytes;
    targets.neural = std::move(next);
    return true;
}

namespace
{
void WriteNeuralPassDescriptors(ID3D12Device& device, ID3D12DescriptorHeap& heap, UINT baseIdx, UINT inc,
    const D3D12DepthNormalTarget& depthTarget,
    ID3D12Resource* histA, ID3D12Resource* histB, ID3D12Resource* hitHist,
    ID3D12Resource* moments, ID3D12Resource* rawA, ID3D12Resource* rawB, ID3D12Resource* hitRaw,
    ID3D12Resource* featIn, UINT64 featInBytes,
    ID3D12Resource* featOut, UINT64 featOutBytes,
    ID3D12Resource* outTexA, ID3D12Resource* outTexB, ID3D12Resource* outVisFinal,
    ID3D12Resource* extraSrv11 = nullptr,
    ID3D12Resource* visHistU = nullptr,
    ID3D12Resource* visGeomU = nullptr,
    ID3D12Resource* outVisHistU = nullptr)
{
    auto cpuAt = [&](UINT off) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = heap.GetCPUDescriptorHandleForHeapStart();
        h.ptr += SIZE_T(baseIdx + off) * inc;
        return h;
    };
    auto srv2d = [&](UINT off, ID3D12Resource* res, DXGI_FORMAT fmt) {
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = fmt;
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Texture2D.MipLevels = 1;
        device.CreateShaderResourceView(res, &d, cpuAt(off));
    };

    // t0=depth, t1=normal, t2=material
    device.CopyDescriptorsSimple(1, cpuAt(0), depthTarget.views->Cpu(0), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    device.CopyDescriptorsSimple(1, cpuAt(1), depthTarget.views->Cpu(1), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (depthTarget.material)
        device.CopyDescriptorsSimple(1, cpuAt(2), depthTarget.views->Cpu(2), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    else
        srv2d(2, nullptr, DXGI_FORMAT_R8G8B8A8_UNORM);

    srv2d(3, histA, DXGI_FORMAT_R16G16B16A16_FLOAT);
    srv2d(4, histB, DXGI_FORMAT_R11G11B10_FLOAT);
    srv2d(5, hitHist, DXGI_FORMAT_R16G16_FLOAT);
    srv2d(6, moments, DXGI_FORMAT_R8G8B8A8_UNORM);
    srv2d(7, rawA, DXGI_FORMAT_R16G16B16A16_FLOAT);
    srv2d(8, rawB, DXGI_FORMAT_R11G11B10_FLOAT);
    srv2d(9, hitRaw, DXGI_FORMAT_R16G16_FLOAT);

    D3D12_SHADER_RESOURCE_VIEW_DESC rawSrv{};
    rawSrv.Format = DXGI_FORMAT_R32_TYPELESS;
    rawSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    rawSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    rawSrv.Buffer.NumElements = static_cast<UINT>((std::max)(UINT64{1}, featInBytes / 4ull));
    rawSrv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    device.CreateShaderResourceView(featIn, &rawSrv, cpuAt(10));
    srv2d(11, extraSrv11, DXGI_FORMAT_R16G16B16A16_FLOAT);
    srv2d(12, visHistU, DXGI_FORMAT_R32_UINT);
    srv2d(13, visGeomU, DXGI_FORMAT_R32_UINT);
    if (depthTarget.velocity && depthTarget.velocityView)
        device.CopyDescriptorsSimple(1, cpuAt(14), depthTarget.velocityView->Cpu(0), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    else
        srv2d(14, nullptr, DXGI_FORMAT_R16G16_FLOAT);

    D3D12_UNORDERED_ACCESS_VIEW_DESC rawUav{};
    rawUav.Format = DXGI_FORMAT_R32_TYPELESS;
    rawUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    rawUav.Buffer.NumElements = static_cast<UINT>((std::max)(UINT64{1}, featOutBytes / 4ull));
    rawUav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    device.CreateUnorderedAccessView(featOut, nullptr, &rawUav, cpuAt(NeuralSrvCount + 0));

    auto uav2d = [&](UINT uOff, ID3D12Resource* res, DXGI_FORMAT fmt) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
        d.Format = fmt;
        d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device.CreateUnorderedAccessView(res, nullptr, &d, cpuAt(NeuralSrvCount + uOff));
    };
    uav2d(1, outTexA, DXGI_FORMAT_R16G16B16A16_FLOAT);
    uav2d(2, outTexB, DXGI_FORMAT_R11G11B10_FLOAT);
    uav2d(3, outVisFinal, DXGI_FORMAT_R8G8_UNORM);
    uav2d(4, outVisHistU, DXGI_FORMAT_R32_UINT);
}
} // namespace

bool RecordD3D12RayTracingNeuralVisibility(D3D12Presentation& p,
    D3D12RayTracingNeuralSystem& sys,
    D3D12FrameContext& frame,
    D3D12RayTracingTargets& targets,
    D3D12StateRecording& states,
    UINT currVis,
    const Localization& text)
{
    if (!sys.initialized || !sys.bank.hasVisWeights || !targets.neural
        || !frame.rayTracing || !frame.depthNormals || !frame.depthNormals->target)
    {
        return false;
    }

    auto& nt = *targets.neural;
    auto& depthTarget = *frame.depthNormals->target;
    auto& commands = *p.commandList.Get();

    ComPtr<ID3D12Device> device;
    if (FAILED(p.queue->GetDevice(IID_PPV_ARGS(device.GetAddressOf()))) || !device) return false;

    const auto use = [&](ID3D12Resource& res, D3D12_RESOURCE_STATES desired, const char* pass) {
        return CheckGraphicsResult(states.Use(commands, res, desired, pass), text, "D3D12.StateTrackingFailed");
    };
    const auto uavBarrier = [&](ID3D12Resource& res, const char* pass) {
        return CheckGraphicsResult(states.UavBarrier(commands, res, pass), text, "D3D12.StateTrackingFailed");
    };

    sys.EnsureWeightsUploaded(commands, p.nextFenceValue);

    const UINT slotIdx = frame.rayTracing->slotIndex % D3D12Presentation::frameCount;
    const UINT slotBase = slotIdx * MaxNeuralPassesPerFrame * PassDescStride;
    const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto gpuAt = [&](UINT idx) {
        D3D12_GPU_DESCRIPTOR_HANDLE h = nt.descriptorHeap->GetGPUDescriptorHandleForHeapStart();
        h.ptr += UINT64(idx) * inc;
        return h;
    };

    // 阶段 1 占用每帧槽的前 5 个 Pass 位 (0..4)：Conv0..2 + VisPassA (写入空闲 visHistory[1-currVis]) + ApplyVisNeural
    const UINT p0 = slotBase + 0u * PassDescStride;
    const UINT p1 = slotBase + 1u * PassDescStride;
    const UINT p2 = slotBase + 2u * PassDescStride;
    const UINT p3 = slotBase + 3u * PassDescStride;
    const UINT p4 = slotBase + 4u * PassDescStride;
    auto* vHist = targets.visHistory[currVis].Get();
    auto* vScratch = targets.visHistory[1u - currVis].Get(); // 已消费的旧历史槽，本帧零显存复用为 PassA 中间缓冲
    auto* vMom = targets.visMoments[currVis].Get();

    const NeuralVisDescCacheKey desiredVisKey{
        targets.targetsSerial,
        TrackedNeuralResourceSerial(p, depthTarget.depth.Get()), depthTarget.views ? depthTarget.views->Cpu(0).ptr : 0,
        TrackedNeuralResourceSerial(p, depthTarget.normal.Get()), depthTarget.views ? depthTarget.views->Cpu(1).ptr : 0,
        TrackedNeuralResourceSerial(p, depthTarget.material.Get()), (depthTarget.material && depthTarget.views) ? depthTarget.views->Cpu(2).ptr : 0,
        TrackedNeuralResourceSerial(p, depthTarget.velocity.Get()), (depthTarget.velocity && depthTarget.velocityView) ? depthTarget.velocityView->Cpu(0).ptr : 0,
        TrackedNeuralResourceSerial(p, vHist),
        TrackedNeuralResourceSerial(p, vScratch),
        TrackedNeuralResourceSerial(p, vMom),
        TrackedNeuralResourceSerial(p, targets.visibility.Get()), true};
    if (!(nt.visDescCache[slotIdx] == desiredVisKey))
    {
        WriteNeuralPassDescriptors(*device.Get(), *nt.descriptorHeap.Get(), p0, inc, depthTarget,
            nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
            nullptr, 4, nt.featBuf0.Get(), nt.featBufBytes, nullptr, nullptr, nullptr, nullptr, vHist, vMom);
        WriteNeuralPassDescriptors(*device.Get(), *nt.descriptorHeap.Get(), p1, inc, depthTarget,
            nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
            nt.featBuf0.Get(), nt.featBufBytes, nt.featBuf1.Get(), nt.featBufBytes, nullptr, nullptr, nullptr, nullptr, vHist, vMom);
        WriteNeuralPassDescriptors(*device.Get(), *nt.descriptorHeap.Get(), p2, inc, depthTarget,
            nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
            nt.featBuf1.Get(), nt.featBufBytes, nt.featBuf0.Get(), nt.featBufBytes, nullptr, nullptr, nullptr, nullptr, vHist, vMom);
        WriteNeuralPassDescriptors(*device.Get(), *nt.descriptorHeap.Get(), p3, inc, depthTarget,
            nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
            nt.featBuf0.Get(), nt.featBufBytes, nullptr, 4, nullptr, nullptr, nullptr, nullptr, vHist, vMom, vScratch);
        WriteNeuralPassDescriptors(*device.Get(), *nt.descriptorHeap.Get(), p4, inc, depthTarget,
            nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
            nt.featBuf0.Get(), nt.featBufBytes, nullptr, 4, nullptr, nullptr, targets.visibility.Get(), nullptr, vScratch, vMom);
        nt.visDescCache[slotIdx] = desiredVisKey;
    }

    ID3D12DescriptorHeap* heaps[]{nt.descriptorHeap.Get()};
    commands.SetDescriptorHeaps(1, heaps);
    commands.SetComputeRootSignature(sys.rootSignature.Get());
    commands.SetComputeRootConstantBufferView(0, frame.rayTracing->constants.Gpu());
    const UINT rootConsts[8]{
        nt.evenHalfW, nt.evenHalfH, nt.quarterW, nt.quarterH,
        sys.bank.indOutChannels, sys.bank.enableAniso ? 1u : 0u, sys.bank.enableTempGate ? 1u : 0u, sys.bank.visOutTaps};
    commands.SetComputeRoot32BitConstants(1, 8, rootConsts, 0);
    commands.SetComputeRootShaderResourceView(2, sys.weightCbDevice->GetGPUVirtualAddress());

    const UINT qgx = (nt.quarterW + 7u) / 8u;
    const UINT qgy = (nt.quarterH + 7u) / 8u;

    // VisConv0 -> featBuf0
    if (!use(*nt.featBuf0.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.VisN0Write")) return false;
    commands.SetComputeRootDescriptorTable(3, gpuAt(p0));
    commands.SetComputeRootDescriptorTable(4, gpuAt(p0 + NeuralSrvCount));
    commands.SetPipelineState(sys.pipelines[StageVisConv0].Get());
    commands.Dispatch(qgx, qgy, 1);
    if (!uavBarrier(*nt.featBuf0.Get(), "RT.VisN0Sync")
        || !use(*nt.featBuf0.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.VisN0Read")
        || !use(*nt.featBuf1.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.VisN1Write"))
    {
        return false;
    }

    // VisConv1 -> featBuf1
    commands.SetComputeRootDescriptorTable(3, gpuAt(p1));
    commands.SetComputeRootDescriptorTable(4, gpuAt(p1 + NeuralSrvCount));
    commands.SetPipelineState(sys.pipelines[StageVisConv1].Get());
    commands.Dispatch(qgx, qgy, 1);
    if (!uavBarrier(*nt.featBuf1.Get(), "RT.VisN1Sync")
        || !use(*nt.featBuf1.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.VisN1Read")
        || !use(*nt.featBuf0.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.VisN2Write"))
    {
        return false;
    }

    // VisConv2 -> featBuf0
    commands.SetComputeRootDescriptorTable(3, gpuAt(p2));
    commands.SetComputeRootDescriptorTable(4, gpuAt(p2 + NeuralSrvCount));
    commands.SetPipelineState(sys.pipelines[StageVisConv2].Get());
    commands.Dispatch(qgx, qgy, 1);
    if (!uavBarrier(*nt.featBuf0.Get(), "RT.VisN2Sync")
        || !use(*nt.featBuf0.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.VisN2Read")
        || !use(*vScratch, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.VisNPassAWrite"))
    {
        return false;
    }

    // VisPassA -> vScratch (13-tap 物理投影半径多环宽滤波 + 半影膨胀，0 额外显存)
    const UINT vgx = (targets.visWidth + 15u) / 16u;
    const UINT vgy = (targets.visHeight + 7u) / 8u;
    commands.SetComputeRootDescriptorTable(3, gpuAt(p3));
    commands.SetComputeRootDescriptorTable(4, gpuAt(p3 + NeuralSrvCount));
    commands.SetPipelineState(sys.pipelines[StageVisPre].Get());
    commands.Dispatch(vgx, vgy, 1);
    if (!uavBarrier(*vScratch, "RT.VisNPassASync")
        || !use(*vScratch, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.VisNPassARead")
        || !use(*targets.visibility.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.VisNApplyWrite"))
    {
        return false;
    }

    // ApplyVisNeural -> targets.visibility (9-tap 互补方向收紧滤波 -> R8G8_UNORM)
    commands.SetComputeRootDescriptorTable(3, gpuAt(p4));
    commands.SetComputeRootDescriptorTable(4, gpuAt(p4 + NeuralSrvCount));
    commands.SetPipelineState(sys.pipelines[StageVisApply].Get());
    commands.Dispatch(vgx, vgy, 1);
    return true;
}

bool RecordD3D12RayTracingNeural(D3D12Presentation& p,
    D3D12RayTracingNeuralSystem& sys,
    D3D12FrameContext& frame,
    D3D12RayTracingTargets& targets,
    D3D12StateRecording& states,
    UINT currInd,
    const Localization& text)
{
    if (!sys.initialized || !targets.neural || !frame.rayTracing
        || !frame.depthNormals || !frame.depthNormals->target)
    {
        return false;
    }
    auto& nt = *targets.neural;
    auto& depthTarget = *frame.depthNormals->target;
    auto& commands = *p.commandList.Get();

    ComPtr<ID3D12Device> device;
    if (FAILED(p.queue->GetDevice(IID_PPV_ARGS(device.GetAddressOf()))) || !device) return false;

    const auto use = [&](ID3D12Resource& res, D3D12_RESOURCE_STATES desired, const char* pass) {
        return CheckGraphicsResult(states.Use(commands, res, desired, pass), text, "D3D12.StateTrackingFailed");
    };
    const auto uavBarrier = [&](ID3D12Resource& res, const char* pass) {
        return CheckGraphicsResult(states.UavBarrier(commands, res, pass), text, "D3D12.StateTrackingFailed");
    };

    sys.EnsureWeightsUploaded(commands, p.nextFenceValue);

    const UINT slotIdx = frame.rayTracing->slotIndex % D3D12Presentation::frameCount;
    const UINT slotBase = slotIdx * MaxNeuralPassesPerFrame * PassDescStride;
    const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto gpuAt = [&](UINT idx) {
        D3D12_GPU_DESCRIPTOR_HANDLE h = nt.descriptorHeap->GetGPUDescriptorHandleForHeapStart();
        h.ptr += UINT64(idx) * inc;
        return h;
    };

    // 阶段 2 占用每帧槽的后 6 个 Pass 位 (5..10)：Conv0..3 + IndPassA + Apply
    const UINT p0 = slotBase + 5u * PassDescStride;
    const UINT p1 = slotBase + 6u * PassDescStride;
    const UINT p2 = slotBase + 7u * PassDescStride;
    const UINT p3 = slotBase + 8u * PassDescStride;
    const UINT pPre = slotBase + 9u * PassDescStride;
    const UINT p4 = slotBase + 10u * PassDescStride;

    const UINT scratchInd = 1u - currInd; // 已完成时域读取的旧历史缓冲，本帧剩余阶段完全空闲，零显存复用为 PassA 中间缓冲
    auto* sHist = targets.specHistory[currInd].Get();
    auto* gHist = targets.giHistory[currInd].Get();
    auto* sPre  = targets.specHistory[scratchInd].Get();
    auto* gPre  = targets.giHistory[scratchInd].Get();
    auto* hHist = targets.hitDistHistory[currInd].Get();
    auto* mom = targets.indirectMoments[currInd].Get();
    auto* sRaw = targets.specReused.Get();
    auto* gRaw = targets.giReused.Get();
    auto* hRaw = targets.hitDistRaw.Get();

    const NeuralIndDescCacheKey desiredIndKey{
        targets.targetsSerial,
        TrackedNeuralResourceSerial(p, depthTarget.depth.Get()), depthTarget.views ? depthTarget.views->Cpu(0).ptr : 0,
        TrackedNeuralResourceSerial(p, depthTarget.normal.Get()), depthTarget.views ? depthTarget.views->Cpu(1).ptr : 0,
        TrackedNeuralResourceSerial(p, depthTarget.material.Get()), (depthTarget.material && depthTarget.views) ? depthTarget.views->Cpu(2).ptr : 0,
        TrackedNeuralResourceSerial(p, depthTarget.velocity.Get()), (depthTarget.velocity && depthTarget.velocityView) ? depthTarget.velocityView->Cpu(0).ptr : 0,
        TrackedNeuralResourceSerial(p, sHist), TrackedNeuralResourceSerial(p, gHist),
        TrackedNeuralResourceSerial(p, sPre), TrackedNeuralResourceSerial(p, gPre),
        TrackedNeuralResourceSerial(p, hHist), TrackedNeuralResourceSerial(p, mom),
        TrackedNeuralResourceSerial(p, sRaw), TrackedNeuralResourceSerial(p, gRaw), TrackedNeuralResourceSerial(p, hRaw),
        TrackedNeuralResourceSerial(p, targets.specPing[0].Get()),
        TrackedNeuralResourceSerial(p, targets.giPing[0].Get()), true};
    if (!(nt.indDescCache[slotIdx] == desiredIndKey))
    {
        WriteNeuralPassDescriptors(*device.Get(), *nt.descriptorHeap.Get(), p0, inc, depthTarget,
            sHist, gHist, hHist, mom, nullptr, nullptr, hRaw,
            nullptr, 4, nt.featBuf0.Get(), nt.featBufBytes, nullptr, nullptr, nullptr);
        WriteNeuralPassDescriptors(*device.Get(), *nt.descriptorHeap.Get(), p1, inc, depthTarget,
            sHist, gHist, hHist, mom, nullptr, nullptr, nullptr,
            nt.featBuf0.Get(), nt.featBufBytes, nt.featBuf1.Get(), nt.featBufBytes, nullptr, nullptr, nullptr);
        WriteNeuralPassDescriptors(*device.Get(), *nt.descriptorHeap.Get(), p2, inc, depthTarget,
            sHist, gHist, hHist, mom, nullptr, nullptr, nullptr,
            nt.featBuf1.Get(), nt.featBufBytes, nt.featBuf0.Get(), nt.featBufBytes, nullptr, nullptr, nullptr);
        WriteNeuralPassDescriptors(*device.Get(), *nt.descriptorHeap.Get(), p3, inc, depthTarget,
            sHist, gHist, hHist, mom, nullptr, nullptr, nullptr,
            nt.featBuf0.Get(), nt.featBufBytes, nt.featBuf1.Get(), nt.featBufBytes, nullptr, nullptr, nullptr);
        // pPre: CSIndPassA (物理命中距离宽滤波 + Karis Spec + 去遮挡门控，读取 featBuf1 & sRaw/gRaw -> sPre/gPre)
        WriteNeuralPassDescriptors(*device.Get(), *nt.descriptorHeap.Get(), pPre, inc, depthTarget,
            sHist, gHist, hHist, mom, sRaw, gRaw, nullptr,
            nt.featBuf1.Get(), nt.featBufBytes, nullptr, 4, sPre, gPre, nullptr);
        // p4: CSApplyNeuralKernel (PassB 收紧互补滤波 + GGX 各向异性 + Karis 解压 -> specPing[0], giPing[0]；不绑定与 specPing[0] 共享槽的 sRaw)
        WriteNeuralPassDescriptors(*device.Get(), *nt.descriptorHeap.Get(), p4, inc, depthTarget,
            sHist, gPre, hHist, mom, nullptr, nullptr, nullptr,
            nt.featBuf1.Get(), nt.featBufBytes, nullptr, 4, targets.specPing[0].Get(), targets.giPing[0].Get(), nullptr,
            sPre);
        nt.indDescCache[slotIdx] = desiredIndKey;
    }

    ID3D12DescriptorHeap* heaps[]{nt.descriptorHeap.Get()};
    commands.SetDescriptorHeaps(1, heaps);
    commands.SetComputeRootSignature(sys.rootSignature.Get());
    commands.SetComputeRootConstantBufferView(0, frame.rayTracing->constants.Gpu());
    const UINT rootConsts[8]{
        nt.evenHalfW, nt.evenHalfH, nt.quarterW, nt.quarterH,
        sys.bank.indOutChannels, sys.bank.enableAniso ? 1u : 0u, sys.bank.enableTempGate ? 1u : 0u,
        sys.bank.hasVisWeights ? 1u : 0u};
    commands.SetComputeRoot32BitConstants(1, 8, rootConsts, 0);
    commands.SetComputeRootShaderResourceView(2, sys.weightCbDevice->GetGPUVirtualAddress());

    const UINT qgx = (nt.quarterW + 7u) / 8u;
    const UINT qgy = (nt.quarterH + 7u) / 8u;

    // 1. CSIndConv0: 1/4 屏有效汇聚 + 2x2 stem -> 1/8 屏 featBuf0 (24ch)
    if (!use(*nt.featBuf0.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.IndN0Write")) return false;
    commands.SetComputeRootDescriptorTable(3, gpuAt(p0));
    commands.SetComputeRootDescriptorTable(4, gpuAt(p0 + NeuralSrvCount));
    commands.SetPipelineState(sys.pipelines[StageIndConv0].Get());
    commands.Dispatch(qgx, qgy, 1);
    if (!uavBarrier(*nt.featBuf0.Get(), "RT.IndN0Sync")
        || !use(*nt.featBuf0.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.IndN0Read")
        || !use(*nt.featBuf1.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.IndN1Write"))
    {
        return false;
    }

    // 2. CSIndConv1: DW3x3 + PW1x1 + Residual -> featBuf1 (24ch)
    commands.SetComputeRootDescriptorTable(3, gpuAt(p1));
    commands.SetComputeRootDescriptorTable(4, gpuAt(p1 + NeuralSrvCount));
    commands.SetPipelineState(sys.pipelines[StageIndConv1].Get());
    commands.Dispatch(qgx, qgy, 1);
    if (!uavBarrier(*nt.featBuf1.Get(), "RT.IndN1Sync")
        || !use(*nt.featBuf1.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.IndN1Read")
        || !use(*nt.featBuf0.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.IndN2Write"))
    {
        return false;
    }

    // 3. CSIndConv2: DW3x3(d=2) + PW1x1 + Residual -> featBuf0 (24ch)
    commands.SetComputeRootDescriptorTable(3, gpuAt(p2));
    commands.SetComputeRootDescriptorTable(4, gpuAt(p2 + NeuralSrvCount));
    commands.SetPipelineState(sys.pipelines[StageIndConv2].Get());
    commands.Dispatch(qgx, qgy, 1);
    if (!uavBarrier(*nt.featBuf0.Get(), "RT.IndN2Sync")
        || !use(*nt.featBuf0.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.IndN2Read")
        || !use(*nt.featBuf1.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.IndN3Write"))
    {
        return false;
    }

    // 4. CSIndConv3: DW3x3 + Head(24->28) -> featBuf1 (32ch padded)
    commands.SetComputeRootDescriptorTable(3, gpuAt(p3));
    commands.SetComputeRootDescriptorTable(4, gpuAt(p3 + NeuralSrvCount));
    commands.SetPipelineState(sys.pipelines[StageIndConv3].Get());
    commands.Dispatch(qgx, qgy, 1);

    // 5. CSIndPassA 依赖 featBuf1 核参数，必须先完成 featBuf1 同步与 SRV 转换
    if (!uavBarrier(*nt.featBuf1.Get(), "RT.IndN3Sync")
        || !use(*nt.featBuf1.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.IndN3Read")
        || !use(*sPre, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.IndPreSpecWrite")
        || !use(*gPre, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.IndPreGiWrite"))
    {
        return false;
    }
    const UINT hgx = (nt.halfW + 15u) / 16u;
    const UINT hgy = (nt.halfH + 7u) / 8u;
    commands.SetComputeRootDescriptorTable(3, gpuAt(pPre));
    commands.SetComputeRootDescriptorTable(4, gpuAt(pPre + NeuralSrvCount));
    commands.SetPipelineState(sys.pipelines[StageIndPre].Get());
    commands.Dispatch(hgx, hgy, 1);

    if (!uavBarrier(*sPre, "RT.IndPreSpecSync")
        || !uavBarrier(*gPre, "RT.IndPreGiSync")
        || !use(*sPre, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.IndPreSpecRead")
        || !use(*gPre, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.IndPreGiRead")
        || !use(*targets.specPing[0].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.NeuralSpecOut")
        || !use(*targets.giPing[0].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.NeuralGiOut"))
    {
        return false;
    }

    // 6. CSApplyNeuralKernel (PassB 收紧互补滤波 + GGX 各向异性 + Karis 解压) -> specPing[0] / giPing[0]
    commands.SetComputeRootDescriptorTable(3, gpuAt(p4));
    commands.SetComputeRootDescriptorTable(4, gpuAt(p4 + NeuralSrvCount));
    commands.SetPipelineState(sys.pipelines[StageIndApply].Get());
    commands.Dispatch(hgx, hgy, 1);

    if (!uavBarrier(*targets.specPing[0].Get(), "RT.NeuralSpecSync")
        || !uavBarrier(*targets.giPing[0].Get(), "RT.NeuralGiSync")
        || !use(*targets.specPing[0].Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, "RT.NeuralSpecComp")
        || !use(*targets.giPing[0].Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, "RT.NeuralGiComp"))
    {
        return false;
    }
    return true;
}
