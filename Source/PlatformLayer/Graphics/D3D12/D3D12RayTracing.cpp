#include "D3D12RayTracing.h"
#include "D3D12RayTracingNeural.h"
#include "D3D12AmbientOcclusion.h"
#include "D3D12Context.h"
#include "D3D12DepthNormals.h"
#include "D3D12Memory.h"
#include "D3D12PipelineCache.h"
#include "D3D12Presentation.h"
#include "D3D12Result.h"
#include "D3D12Shader.h"
#include "D3D12ShadingExtensions.h"
#include "CoreLayer/Hash.h"
#include "CoreLayer/Localization.h"
#include "CoreLayer/Log.h"
#include "PlatformLayer/Windows/ExecutablePath.h"
#include <dxcapi.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <fstream>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;
namespace rhi = flare::rhi;

namespace
{
using Json = nlohmann::json;

constexpr char RtArtifactMagic[8]{'S', 'E', 'R', 'T', '4', '\0', '\0', '\0'};
constexpr UINT MaxUniqueRtMeshes = 512;
constexpr UINT MaxRtInstances = 4096;
constexpr UINT PassSrvCount = 18; // t2..t19 (t17=sceneVelocity, t18=rtLights, t19=rtReservoirIn)
constexpr UINT PassUavCount = 8;  // u0..u7  (u5/u6=R32_UINT, u7=rtReservoirOut)
constexpr UINT PassStride = PassSrvCount + PassUavCount;
constexpr UINT MeshTableCount = MaxUniqueRtMeshes * 4; // 512 VB + 512 IB + 512 Albedo + 512 MetallicRoughness
constexpr UINT TotalPassCount = 20;                    // 0..4 vis, 5..11 ind, 12..15 ReSTIR DI, 16..17 trans refl, 18 light tiles, 19 geom dummy
constexpr UINT CompositeSrvBase = MeshTableCount + TotalPassCount * PassStride;
constexpr UINT MaxGeomPrePasses = 256;
constexpr UINT GeomStride = 3; // t20=srcVb, t21=skinPalette, u8=dstVb
constexpr UINT GeomTableBase = CompositeSrvBase + PassSrvCount;
constexpr UINT TotalHeapDescriptors = GeomTableBase + (MaxGeomPrePasses + 1) * GeomStride;
constexpr UINT RtTimestampCount = 11;
constexpr UINT RadianceCacheCells = 65536;
constexpr UINT64 RadianceCacheBytes = UINT64(RadianceCacheCells) * 16ull;
constexpr std::size_t MaxShaderFileBytes = 16 * 1024 * 1024;

#if defined(FLARE_ENABLE_RT_DATASET_CAPTURE)
D3D12RayTracingDatasetCapture* gDatasetCapture = nullptr;
#endif

constexpr UINT ComputeStageCount = 17;
constexpr const wchar_t* ComputeEntryNames[ComputeStageCount]{
    L"CSTraceVisibility",
    L"CSTemporalVisibility",
    L"CSATrousVisibility",
    L"CSTraceIndirect",
    L"CSTemporalIndirect",
    L"CSATrousIndirect",
    L"CSClearRadianceCache",
    L"CSReuseIndirectGI",
    L"CSDecompressVertices",
    L"CSSkinVertices",
    L"CSTraceTransparentReflections",
    L"CSRestirDiTemporal",
    L"CSRestirDiSpatial",
    L"CSRestirDiDenoise",
    L"CSRestirDiSpatialFilter",
    L"CSFilterTransparentReflections",
    L"CSBuildLightTiles"};

enum ComputeStage : UINT
{
    StageTraceVis = 0,
    StageTemporalVis = 1,
    StageATrousVis = 2,
    StageTraceIndirect = 3,
    StageTemporalIndirect = 4,
    StageATrousIndirect = 5,
    StageClearCache = 6,
    StageReuseIndirectGi = 7,
    StageDecompressVertices = 8,
    StageSkinVertices = 9,
    StageTraceTransparentRefl = 10,
    StageRestirDiTemporal = 11,
    StageRestirDiSpatial = 12,
    StageRestirDiDenoise = 13,
    StageRestirDiSpatialFilter = 14,
    StageFilterTransparentRefl = 15,
    StageBuildLightTiles = 16
};

UINT64 AlignUp(UINT64 value, UINT64 alignment) noexcept
{
    return (value + alignment - 1ull) & ~(alignment - 1ull);
}

void AppendU32(std::vector<std::uint8_t>& out, UINT value)
{
    for (UINT shift = 0; shift < 32; shift += 8)
        out.push_back(static_cast<std::uint8_t>(value >> shift));
}

UINT ReadU32(const std::uint8_t* bytes) noexcept
{
    return UINT(bytes[0]) | (UINT(bytes[1]) << 8) | (UINT(bytes[2]) << 16) | (UINT(bytes[3]) << 24);
}

std::string PathUtf8(const fs::path& path)
{
    const auto u8 = path.generic_u8string();
    return {reinterpret_cast<const char*>(u8.data()), u8.size()};
}

bool ReadBytes(const fs::path& path, std::vector<std::uint8_t>& output)
{
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) return false;
    const auto count = input.tellg();
    if (count <= 0 || static_cast<UINT64>(count) > MaxShaderFileBytes) return false;
    output.resize(static_cast<std::size_t>(count));
    input.seekg(0);
    return static_cast<bool>(input.read(reinterpret_cast<char*>(output.data()), static_cast<std::streamsize>(count)));
}

bool AtomicWrite(const fs::path& path, std::span<const std::uint8_t> bytes)
{
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec || bytes.size() > MAXDWORD) return false;
    static std::atomic<UINT64> sequence{1};
    auto tmp = path;
    tmp += L".tmp." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(sequence++);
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

std::tuple<unsigned, unsigned, unsigned, unsigned> ParseSdkVersion(std::wstring_view text)
{
    unsigned parts[4]{};
    std::size_t part = 0;
    unsigned current = 0;
    for (wchar_t ch : text)
    {
        if (ch >= L'0' && ch <= L'9')
            current = current * 10u + unsigned(ch - L'0');
        else if (ch == L'.')
        {
            if (part < 4) parts[part++] = current;
            current = 0;
        }
        else
            return {};
    }
    if (part < 4) parts[part] = current;
    return {parts[0], parts[1], parts[2], parts[3]};
}

fs::path FindDxcDirectory()
{
    std::array<wchar_t, 32768> pathBuffer{};
    const DWORD found = SearchPathW(nullptr, L"dxcompiler.dll", nullptr,
        static_cast<DWORD>(pathBuffer.size()), pathBuffer.data(), nullptr);
    if (found > 0 && found < pathBuffer.size())
    {
        std::error_code dxilEc;
        const fs::path candidate = fs::path(pathBuffer.data()).parent_path();
        if (fs::exists(candidate / "dxil.dll", dxilEc) && !dxilEc) return candidate;
    }

    std::vector<fs::path> searchRoots;
    wchar_t programFiles86[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"ProgramFiles(x86)", programFiles86, MAX_PATH) > 0)
        searchRoots.push_back(fs::path(programFiles86) / "Windows Kits/10/bin");
    searchRoots.push_back(L"C:/Program Files (x86)/Windows Kits/10/bin");

    std::tuple<unsigned, unsigned, unsigned, unsigned> bestVersion{};
    fs::path bestDir;
    std::error_code ec;
    for (const auto& root : searchRoots)
    {
        if (!fs::exists(root, ec) || ec) continue;
        for (const auto& entry : fs::directory_iterator(root, ec))
        {
            if (ec || !entry.is_directory(ec)) continue;
            const auto candidate = entry.path() / "x64";
            if (!fs::exists(candidate / "dxcompiler.dll", ec) || !fs::exists(candidate / "dxil.dll", ec))
                continue;
            const auto version = ParseSdkVersion(entry.path().filename().wstring());
            if (version > bestVersion)
            {
                bestVersion = version;
                bestDir = candidate;
            }
        }
    }
    return bestDir;
}

struct RtDxcSession
{
    HMODULE dxilModule = nullptr;
    HMODULE compilerModule = nullptr;
    ComPtr<IDxcUtils> utils;
    ComPtr<IDxcCompiler3> compiler;
    ComPtr<IDxcIncludeHandler> includes;

    ~RtDxcSession()
    {
        includes.Reset();
        compiler.Reset();
        utils.Reset();
        if (compilerModule) FreeLibrary(compilerModule);
        if (dxilModule) FreeLibrary(dxilModule);
    }

    bool Initialize(const Localization& text)
    {
        const fs::path sdkDir = FindDxcDirectory();
        if (sdkDir.empty())
        {
            Log(LogLevel::Error, text.GetText("Shader.DxcUnavailable"));
            return false;
        }
        dxilModule = LoadLibraryW((sdkDir / "dxil.dll").c_str());
        compilerModule = LoadLibraryW((sdkDir / "dxcompiler.dll").c_str());
        if (!dxilModule || !compilerModule)
        {
            Log(LogLevel::Error, text.GetText("Shader.DxcUnavailable") + ": " + PathUtf8(sdkDir));
            return false;
        }
        const auto createInstance = reinterpret_cast<DxcCreateInstanceProc>(
            GetProcAddress(compilerModule, "DxcCreateInstance"));
        if (!createInstance
            || FAILED(createInstance(CLSID_DxcUtils, IID_PPV_ARGS(utils.GetAddressOf())))
            || FAILED(createInstance(CLSID_DxcCompiler, IID_PPV_ARGS(compiler.GetAddressOf())))
            || FAILED(utils->CreateDefaultIncludeHandler(includes.GetAddressOf())))
        {
            Log(LogLevel::Error, text.GetText("Shader.DxcUnavailable"));
            return false;
        }
        return true;
    }

    bool CompileCs65(const fs::path& shaderPath, std::span<const std::uint8_t> sourceBytes,
        const wchar_t* entry, std::vector<std::uint8_t>& output, const Localization& text) const
    {
        const std::wstring nameW = shaderPath.filename().wstring();
        const std::wstring includeW = shaderPath.parent_path().wstring();
        const wchar_t* args[]{
            nameW.c_str(),
            L"-E", entry,
            L"-T", L"cs_6_5",
            L"-HV", L"2018",
            L"-O3",
            L"-Ges",
            L"-I", includeW.c_str()};
        DxcBuffer srcBuffer{sourceBytes.data(), sourceBytes.size(), DXC_CP_UTF8};
        ComPtr<IDxcResult> result;
        if (FAILED(compiler->Compile(&srcBuffer, args, static_cast<UINT32>(std::size(args)),
            includes.Get(), IID_PPV_ARGS(result.GetAddressOf()))) || !result)
        {
            Log(LogLevel::Error, text.GetText("Shader.WriteFailed") + ": " + PathUtf8(shaderPath));
            return false;
        }
        HRESULT status = E_FAIL;
        result->GetStatus(&status);
        ComPtr<IDxcBlobUtf8> errors;
        result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(errors.GetAddressOf()), nullptr);
        if (FAILED(status))
        {
            const std::string detail = (errors && errors->GetStringLength())
                ? std::string(errors->GetStringPointer(), errors->GetStringLength()) : std::string{};
            Log(LogLevel::Error, text.GetText("Shader.WriteFailed") + ": " + detail);
            return false;
        }
        ComPtr<IDxcBlob> object;
        if (FAILED(result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(object.GetAddressOf()), nullptr))
            || !object || object->GetBufferSize() == 0)
        {
            return false;
        }
        const auto* ptr = static_cast<const std::uint8_t*>(object->GetBufferPointer());
        output.assign(ptr, ptr + object->GetBufferSize());
        return true;
    }
};

struct RtShaderBundle
{
    std::array<std::vector<std::uint8_t>, ComputeStageCount> computeBlobs;
    std::vector<std::uint8_t> vsComposite;
    std::vector<std::uint8_t> psComposite;
};

Json MakeRtShaderIdentity(std::span<const std::uint8_t> sourceBytes)
{
    const auto sha = flare::Sha256(sourceBytes);
    if (sha.empty()) return {};
    return {
        {"schema", 7},
        {"kind", "dxr11-hybrid-rt"},
        {"constants_bytes", sizeof(D3D12RayTracingConstants)},
        {"instance_bytes", sizeof(D3D12RayTracingInstanceData)},
        {"source_sha256", sha}
    };
}

bool CompileRtShaderBundle(const fs::path& sourcePath, std::span<const std::uint8_t> sourceBytes,
    RtShaderBundle& outBundle, const Localization& text)
{
    RtDxcSession dxc;
    if (!dxc.Initialize(text)) return false;
    for (std::size_t i = 0; i < std::size(ComputeEntryNames); ++i)
    {
        if (!dxc.CompileCs65(sourcePath, sourceBytes, ComputeEntryNames[i], outBundle.computeBlobs[i], text))
            return false;
    }
    const D3D_SHADER_MACRO compositeDefines[]{{"SE_RT_COMPOSITE_ONLY", "1"}, {nullptr, nullptr}};
    ComPtr<ID3DBlob> vsBlob, psBlob;
    if (!CompileD3D12Shader(sourcePath, "VSComposite", "vs_5_1", vsBlob, text, 0, compositeDefines)
        || !CompileD3D12Shader(sourcePath, "PSComposite", "ps_5_1", psBlob, text, 0, compositeDefines))
    {
        return false;
    }
    const auto* vsPtr = static_cast<const std::uint8_t*>(vsBlob->GetBufferPointer());
    outBundle.vsComposite.assign(vsPtr, vsPtr + vsBlob->GetBufferSize());
    const auto* psPtr = static_cast<const std::uint8_t*>(psBlob->GetBufferPointer());
    outBundle.psComposite.assign(psPtr, psPtr + psBlob->GetBufferSize());
    return true;
}

bool ReadRtShaderArtifact(const fs::path& artifactPath, const Json& expectedIdentity, RtShaderBundle& outBundle)
{
    std::vector<std::uint8_t> bytes;
    if (!ReadBytes(artifactPath, bytes) || bytes.size() < 16
        || std::memcmp(bytes.data(), RtArtifactMagic, sizeof(RtArtifactMagic)) != 0)
    {
        return false;
    }
    constexpr UINT expectedBlobs = ComputeStageCount + 2u;
    const UINT jsonLen = ReadU32(bytes.data() + 8);
    const UINT blobCount = ReadU32(bytes.data() + 12);
    if (jsonLen == 0 || jsonLen > 65536 || blobCount != expectedBlobs || 16ull + jsonLen > bytes.size())
        return false;

    try
    {
        const auto meta = Json::parse(bytes.begin() + 16, bytes.begin() + 16 + jsonLen);
        if (meta.at("identity") != expectedIdentity) return false;
        const auto& hashes = meta.at("blob_sha256");
        if (!hashes.is_array() || hashes.size() != expectedBlobs) return false;

        std::size_t cursor = 16u + jsonLen;
        std::array<std::vector<std::uint8_t>*, expectedBlobs> targets{};
        for (std::size_t i = 0; i < ComputeStageCount; ++i)
            targets[i] = &outBundle.computeBlobs[i];
        targets[ComputeStageCount] = &outBundle.vsComposite;
        targets[ComputeStageCount + 1u] = &outBundle.psComposite;
        for (std::size_t i = 0; i < expectedBlobs; ++i)
        {
            if (cursor + 4 > bytes.size()) return false;
            const UINT len = ReadU32(bytes.data() + cursor);
            cursor += 4;
            if (len == 0 || cursor + len > bytes.size()) return false;
            targets[i]->assign(bytes.data() + cursor, bytes.data() + cursor + len);
            cursor += len;
            if (flare::Sha256(*targets[i]) != hashes[i].get<std::string>()) return false;
        }
        return cursor == bytes.size();
    }
    catch (...)
    {
        return false;
    }
}

struct BlasKey
{
    const ID3D12Resource* vb = nullptr;
    UINT64 vbGpuVa = 0;
    UINT vbBytes = 0;
    UINT vbStride = 0;
    const ID3D12Resource* ib = nullptr;
    UINT64 ibGpuVa = 0;
    UINT ibBytes = 0;
    DXGI_FORMAT ibFormat = DXGI_FORMAT_R32_UINT;
    UINT indexCount = 0;

    bool operator==(const BlasKey&) const = default;
};

struct BlasKeyHash
{
    std::size_t operator()(const BlasKey& k) const noexcept
    {
        std::size_t h = std::hash<const void*>{}(k.vb);
        auto mix = [&](std::size_t v) {
            h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
        };
        mix(std::hash<UINT64>{}(k.vbGpuVa));
        mix(k.vbBytes);
        mix(k.vbStride);
        mix(std::hash<const void*>{}(k.ib));
        mix(std::hash<UINT64>{}(k.ibGpuVa));
        mix(k.indexCount);
        mix(static_cast<std::size_t>(k.ibFormat));
        return h;
    }
};

struct BlasEntry
{
    ComPtr<ID3D12Resource> vbKeepAlive;
    ComPtr<ID3D12Resource> ibKeepAlive;
    ComPtr<ID3D12Resource> decodedVb; // 16B 压缩网格首次构建时 GPU 一次性解压为 48B Vertex 并永久缓存
    ComPtr<ID3D12Resource> blas;
    UINT64 bytes = 0;
    UINT64 decodedVbBytes = 0;
    UINT64 lastUsedSubmission = 0;
    UINT64 lastFenceValue = 0;
    bool built = false;
};

struct DynamicSkinnedBlasKey
{
    const ID3D12Resource* vb = nullptr;
    UINT64 vbGpuVa = 0;
    UINT vbBytes = 0;
    const ID3D12Resource* ib = nullptr;
    UINT64 ibGpuVa = 0;
    UINT ibBytes = 0;
    DXGI_FORMAT ibFormat = DXGI_FORMAT_R32_UINT;
    UINT indexCount = 0;
    UINT occurrence = 0;
    bool operator==(const DynamicSkinnedBlasKey&) const = default;
};

struct DynamicSkinnedBlasKeyHash
{
    std::size_t operator()(const DynamicSkinnedBlasKey& k) const noexcept
    {
        std::size_t h = std::hash<const void*>{}(k.vb);
        auto mix = [&](std::size_t v) { h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2); };
        mix(std::hash<UINT64>{}(k.vbGpuVa));
        mix(k.vbBytes);
        mix(std::hash<const void*>{}(k.ib));
        mix(std::hash<UINT64>{}(k.ibGpuVa));
        mix(k.indexCount);
        mix(static_cast<std::size_t>(k.ibFormat));
        mix(k.occurrence);
        return h;
    }
};

struct DynamicSkinnedBlasEntry
{
    ComPtr<ID3D12Resource> vbKeepAlive;
    ComPtr<ID3D12Resource> ibKeepAlive;
    std::array<ComPtr<ID3D12Resource>, D3D12Presentation::frameCount> skinnedVb;
    std::array<ComPtr<ID3D12Resource>, D3D12Presentation::frameCount> blas;
    std::array<UINT64, D3D12Presentation::frameCount> blasBytes{};
    std::array<UINT64, D3D12Presentation::frameCount> vbBytes{};
    std::array<bool, D3D12Presentation::frameCount> built{};
    UINT64 lastUsedSubmission = 0;
    UINT64 lastFenceValue = 0;
};

struct PendingGeomPrePass
{
    bool isSkinned = false;
    ID3D12Resource* srcVb = nullptr;
    UINT64 srcFirstWord = 0;
    UINT srcWords = 0;
    D3D12UploadSlice paletteSlice{};
    UINT paletteFirstWord = 0;
    UINT paletteWords = 0;
    UINT jointCount = 0;
    ID3D12Resource* dstVb = nullptr;
    UINT dstWords = 0;
    UINT vertCount = 0;
};

struct PendingBlasBuild
{
    ID3D12Resource* blas = nullptr;
    ID3D12Resource* vb = nullptr;
    ID3D12Resource* ib = nullptr;
    bool* builtFlag = nullptr;
    bool allowUpdate = false;
    bool performUpdate = false;
    D3D12_RAYTRACING_GEOMETRY_DESC geomDesc{};
    UINT64 scratchOffset = 0;
    UINT64 scratchBytes = 0;
};

struct UniqueMeshBinding
{
    ID3D12Resource* vb = nullptr;
    ID3D12Resource* ib = nullptr;
    ID3D12Resource* albedoTex = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE albedoSrv{};
    ID3D12Resource* mrTex = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE mrSrv{};
    UINT64 vbFirstWord = 0;
    UINT vbWords = 0;
    UINT64 ibFirstIndex = 0;
    UINT indexCount = 0;
    DXGI_FORMAT indexFormat = DXGI_FORMAT_R32_UINT;
};

struct CommonSceneDescKey
{
    UINT64 targetsSerial = 0;
    UINT64 depthSerial = 0;
    SIZE_T depthSrvPtr = 0;
    UINT64 normalSerial = 0;
    SIZE_T normalSrvPtr = 0;
    UINT64 materialSerial = 0;
    SIZE_T materialSrvPtr = 0;
    UINT64 velocitySerial = 0;
    SIZE_T velocitySrvPtr = 0;
    UINT64 envCubeSerial = 0;
    SIZE_T envCubeSrvPtr = 0;
    UINT envCubeMip = 0;
    UINT64 envBrdfSerial = 0;
    SIZE_T envBrdfSrvPtr = 0;
    UINT envBrdfMip = 0;
    UINT64 sourceHdrSerial = 0;
    bool operator==(const CommonSceneDescKey&) const = default;
};

struct VisDescCacheKey
{
    CommonSceneDescKey scene{};
    UINT currVis = 0;
    UINT64 aoFallbackSerial = 0;
    UINT64 visScratchSerial = 0;
    bool valid = false;
    bool operator==(const VisDescCacheKey&) const = default;
};

struct DiDescCacheKey
{
    CommonSceneDescKey scene{};
    UINT64 diReservoirSerial = 0;
    UINT prevDi = 0;
    UINT prevGeomSlot = 0;
    UINT currGeomSlot = 0;
    bool rawDiMode = false;
    bool diWriteGeom = false;
    bool useCheckerboard = false;
    bool useLightTiles = false;
    bool valid = false;
    bool operator==(const DiDescCacheKey&) const = default;
};

struct IndDescCacheKey
{
    CommonSceneDescKey scene{};
    UINT currInd = 0;
    bool runRestirGi = false;
    bool runRestirSpec = false;
    bool rawOnlyMode = false;
    UINT64 specPing1Serial = 0;
    UINT64 giPing1Serial = 0;
    bool valid = false;
    bool operator==(const IndDescCacheKey&) const = default;
};

struct TransDescCacheKey
{
    CommonSceneDescKey scene{};
    UINT64 transDepthSerial = 0;
    UINT64 transNormalSerial = 0;
    UINT64 transReflSerial = 0;
    bool valid = false;
    bool operator==(const TransDescCacheKey&) const = default;
};

struct FrameSlotResources
{
    ComPtr<ID3D12Resource> tlas;
    UINT64 tlasCapacity = 0;
    ComPtr<ID3D12DescriptorHeap> descriptors;
    UINT descriptorIncrement = 0;
    UINT prevUniqueMeshCount = 0;
    VisDescCacheKey visDescCache{};
    DiDescCacheKey diDescCache{};
    IndDescCacheKey indDescCache{};
    TransDescCacheKey transDescCache{};
    ComPtr<ID3D12QueryHeap> timestampHeap;
    ComPtr<ID3D12Resource> timestampReadback;
    UINT64 timestampFence = 0;
    bool timestampHadVis = false;
    bool timestampHadIndirect = false;
    bool timestampHadRestirDi = false;
    bool timestampHadTransRefl = false;
    std::vector<PendingGeomPrePass> pendingGeomPrePasses;
    std::vector<PendingBlasBuild> pendingBlasBuilds;
    std::vector<UniqueMeshBinding> uniqueMeshes;
    std::vector<ComPtr<ID3D12Resource>> frameLeases;
    UINT64 requiredScratchBytes = 0;
    UINT64 tlasScratchOffset = 0;
};

struct MeshSurfaceKey
{
    ID3D12Resource* vb = nullptr;
    UINT64 vbLoc = 0;
    UINT vbBytes = 0;
    ID3D12Resource* ib = nullptr;
    UINT64 ibLoc = 0;
    UINT indexCount = 0;
    DXGI_FORMAT indexFormat = DXGI_FORMAT_UNKNOWN;
    ID3D12Resource* albedoTex = nullptr;
    SIZE_T albedoSrvPtr = 0;
    ID3D12Resource* mrTex = nullptr;
    SIZE_T mrSrvPtr = 0;
    bool operator==(const MeshSurfaceKey&) const = default;
};

struct MeshSurfaceKeyHash
{
    std::size_t operator()(const MeshSurfaceKey& k) const noexcept
    {
        std::size_t h = std::hash<void*>{}(k.vb);
        auto mix = [&](std::size_t v) { h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2); };
        mix(std::hash<UINT64>{}(k.vbLoc));
        mix(std::hash<UINT>{}(k.vbBytes));
        mix(std::hash<void*>{}(k.ib));
        mix(std::hash<UINT64>{}(k.ibLoc));
        mix(std::hash<UINT>{}(k.indexCount));
        mix(std::hash<int>{}(static_cast<int>(k.indexFormat)));
        mix(std::hash<void*>{}(k.albedoTex));
        mix(std::hash<SIZE_T>{}(k.albedoSrvPtr));
        mix(std::hash<void*>{}(k.mrTex));
        mix(std::hash<SIZE_T>{}(k.mrSrvPtr));
        return h;
    }
};

struct InstanceDedupeKey
{
    ID3D12Resource* vb = nullptr;
    UINT64 vbLoc = 0;
    ID3D12Resource* ib = nullptr;
    UINT64 ibLoc = 0;
    UINT indexCount = 0;
    const void* skinTag = nullptr;
    std::array<std::uint32_t, 12> worldBits{};
    bool operator==(const InstanceDedupeKey&) const = default;
};

struct InstanceDedupeKeyHash
{
    std::size_t operator()(const InstanceDedupeKey& k) const noexcept
    {
        std::size_t h = std::hash<void*>{}(k.vb);
        auto mix = [&](std::size_t v) { h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2); };
        mix(std::hash<UINT64>{}(k.vbLoc));
        mix(std::hash<void*>{}(k.ib));
        mix(std::hash<UINT64>{}(k.ibLoc));
        mix(std::hash<UINT>{}(k.indexCount));
        mix(std::hash<const void*>{}(k.skinTag));
        for (std::uint32_t bits : k.worldBits)
            mix(std::hash<std::uint32_t>{}(bits));
        return h;
    }
};

struct NormalMatrixKey
{
    std::array<std::uint32_t, 9> m3x3Bits{};
    bool operator==(const NormalMatrixKey&) const = default;
};

struct NormalMatrixKeyHash
{
    std::size_t operator()(const NormalMatrixKey& k) const noexcept
    {
        std::size_t h = 0x9e3779b97f4a7c15ull;
        for (std::uint32_t b : k.m3x3Bits)
            h ^= std::size_t(b) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
        return h;
    }
};

struct NormalMatrixEntry
{
    bool invertible = false;
    flare::Vec3 row0{};
    flare::Vec3 row1{};
    flare::Vec3 row2{};
};
} // namespace

struct D3D12RayTracingSystem
{
    ComPtr<ID3D12Device5> device5;
    ComPtr<ID3D12RootSignature> computeRoot;
    ComPtr<ID3D12RootSignature> compositeRoot;
    std::array<ComPtr<ID3D12PipelineState>, ComputeStageCount> computePipelines;
    ComPtr<ID3D12PipelineState> compositePipeline;

    std::unordered_map<BlasKey, BlasEntry, BlasKeyHash> blasCache;
    std::unordered_map<DynamicSkinnedBlasKey, DynamicSkinnedBlasEntry, DynamicSkinnedBlasKeyHash> skinnedBlasCache;
    std::unordered_map<NormalMatrixKey, NormalMatrixEntry, NormalMatrixKeyHash> normalMatrixCache;
    std::unordered_map<MeshSurfaceKey, UINT, MeshSurfaceKeyHash> meshToSlotScratch;
    std::unordered_set<InstanceDedupeKey, InstanceDedupeKeyHash> emittedInstancesScratch;
    std::unordered_set<ID3D12Resource*> queuedBlasScratch;
    std::vector<D3D12_RAYTRACING_INSTANCE_DESC> tlasInstancesScratch;
    std::vector<D3D12RayTracingInstanceData> surfaceInstancesScratch;
    std::vector<std::pair<UINT64, ComPtr<ID3D12Resource>>> retiringResources;
    ComPtr<ID3D12Resource> scratchBuffer;
    UINT64 scratchCapacity = 0;
    std::array<FrameSlotResources, D3D12Presentation::frameCount> slots;
    std::shared_ptr<D3D12RayTracingTargets> targets;
    std::shared_ptr<D3D12RayTracingNeuralSystem> neural;
    UINT64 timestampFrequency = 0;
    double lastTraceVisMs = 0.0, lastDenoiseVisMs = 0.0;
    double lastTraceIndirectMs = 0.0, lastDenoiseIndirectMs = 0.0, lastCompositeMs = 0.0;
    double lastRestirDiMs = 0.0, lastTransReflMs = 0.0;
    bool initialized = false;
    bool initFailed = false;

    bool EnsureInitialized(ID3D12Device& baseDevice, const Localization& text)
    {
        if (initialized) return true;
        if (initFailed) return false;

        if (FAILED(baseDevice.QueryInterface(IID_PPV_ARGS(device5.GetAddressOf()))) || !device5)
        {
            initFailed = true;
            return false;
        }

        const fs::path exeDir = GetExecutableDirectory();
        fs::path shaderPath = exeDir / "Resources/Shaders/RayTracing.hlsl";
        std::error_code shaderEc;
        if (!fs::exists(shaderPath, shaderEc) || shaderEc)
            shaderPath = fs::path("Resources/Shaders/RayTracing.hlsl");
        fs::path artifactPath = shaderPath;
        artifactPath += L".sebin";

        std::vector<std::uint8_t> sourceBytes;
        if (!ReadBytes(shaderPath, sourceBytes))
        {
            initFailed = true;
            return false;
        }
        const Json identity = MakeRtShaderIdentity(sourceBytes);
        RtShaderBundle bundle;
        if (identity.is_null()
            || (!ReadRtShaderArtifact(artifactPath, identity, bundle)
                && !CompileRtShaderBundle(shaderPath, sourceBytes, bundle, text)))
        {
            initFailed = true;
            return false;
        }

        // 1. 计算根签名（DXR 1.1 内联 RayQuery + SVGF / ReSTIR DI + 几何解压/蒙皮共用）
        D3D12_DESCRIPTOR_RANGE srvRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, PassSrvCount, 2, 0, 0};
        D3D12_DESCRIPTOR_RANGE uavRange{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, PassUavCount, 0, 0, 0};
        D3D12_DESCRIPTOR_RANGE meshRanges[4]{
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, MaxUniqueRtMeshes, 0, 1, 0},
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, MaxUniqueRtMeshes, 0, 2, MaxUniqueRtMeshes},
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, MaxUniqueRtMeshes, 0, 3, MaxUniqueRtMeshes * 2},
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, MaxUniqueRtMeshes, 0, 4, MaxUniqueRtMeshes * 3}};
        D3D12_DESCRIPTOR_RANGE geomRanges[2]{
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 20, 0, 0},
            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 8, 0, 2}};

        D3D12_ROOT_PARAMETER computeParams[8]{};
        computeParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        computeParams[0].Descriptor = {0, 0};
        computeParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        computeParams[1].Descriptor = {1, 0};
        computeParams[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        computeParams[2].Descriptor = {0, 0};
        computeParams[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        computeParams[3].Constants = {1, 0, 4};
        computeParams[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        computeParams[4].DescriptorTable = {1, &srvRange};
        computeParams[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        computeParams[5].DescriptorTable = {1, &uavRange};
        computeParams[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        computeParams[6].DescriptorTable = {4, meshRanges};
        computeParams[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        computeParams[7].DescriptorTable = {2, geomRanges};
        for (auto& p : computeParams) p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_STATIC_SAMPLER_DESC samplers[2]{};
        for (UINT s = 0; s < 2; ++s)
        {
            samplers[s].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
            samplers[s].AddressU = samplers[s].AddressV = samplers[s].AddressW =
                (s == 0) ? D3D12_TEXTURE_ADDRESS_MODE_CLAMP : D3D12_TEXTURE_ADDRESS_MODE_WRAP;
            samplers[s].MaxLOD = D3D12_FLOAT32_MAX;
            samplers[s].ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
            samplers[s].MaxAnisotropy = 1;
            samplers[s].ShaderRegister = s;
            samplers[s].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }

        D3D12_ROOT_SIGNATURE_DESC computeSigDesc{8, computeParams, 2, samplers, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> sigBlob, sigErr;
        if (FAILED(D3D12SerializeRootSignature(&computeSigDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &sigErr))
            || FAILED(baseDevice.CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(),
                IID_PPV_ARGS(computeRoot.GetAddressOf()))))
        {
            initFailed = true;
            return false;
        }

        for (std::size_t i = 0; i < ComputeStageCount; ++i)
        {
            D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
            psoDesc.pRootSignature = computeRoot.Get();
            psoDesc.CS = {bundle.computeBlobs[i].data(), bundle.computeBlobs[i].size()};
            if (FAILED(baseDevice.CreateComputePipelineState(&psoDesc,
                IID_PPV_ARGS(computePipelines[i].GetAddressOf()))))
            {
                initFailed = true;
                return false;
            }
        }

        // 2. 全屏双边升采样 HDR 合成图形根签名与 PSO
        D3D12_ROOT_PARAMETER gfxParams[2]{};
        gfxParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        gfxParams[0].Descriptor = {0, 0};
        gfxParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        gfxParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        gfxParams[1].DescriptorTable = {1, &srvRange};
        gfxParams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_STATIC_SAMPLER_DESC gfxSampler = samplers[0];
        gfxSampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC gfxSigDesc{2, gfxParams, 1, &gfxSampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> gfxSigBlob, gfxSigErr;
        if (FAILED(D3D12SerializeRootSignature(&gfxSigDesc, D3D_ROOT_SIGNATURE_VERSION_1, &gfxSigBlob, &gfxSigErr))
            || FAILED(baseDevice.CreateRootSignature(0, gfxSigBlob->GetBufferPointer(), gfxSigBlob->GetBufferSize(),
                IID_PPV_ARGS(compositeRoot.GetAddressOf()))))
        {
            initFailed = true;
            return false;
        }

        D3D12_GRAPHICS_PIPELINE_STATE_DESC gfxPso{};
        gfxPso.pRootSignature = compositeRoot.Get();
        gfxPso.VS = {bundle.vsComposite.data(), bundle.vsComposite.size()};
        gfxPso.PS = {bundle.psComposite.data(), bundle.psComposite.size()};
        gfxPso.SampleDesc = {1, 0};
        gfxPso.SampleMask = UINT_MAX;
        gfxPso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        gfxPso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        gfxPso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        gfxPso.RasterizerState.DepthClipEnable = TRUE;
        gfxPso.NumRenderTargets = 1;
        gfxPso.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
        gfxPso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        if (FAILED(baseDevice.CreateGraphicsPipelineState(&gfxPso, IID_PPV_ARGS(compositePipeline.GetAddressOf()))))
        {
            initFailed = true;
            return false;
        }

        initialized = true;
        return true;
    }
};

bool WriteD3D12RayTracingShaders(const fs::path& sourcePath, const fs::path& outputPath, const Localization& text)
{
    std::vector<std::uint8_t> sourceBytes;
    if (!ReadBytes(sourcePath, sourceBytes)) return false;
    const Json identity = MakeRtShaderIdentity(sourceBytes);
    RtShaderBundle bundle;
    if (identity.is_null() || !CompileRtShaderBundle(sourcePath, sourceBytes, bundle, text))
        return false;

    constexpr UINT totalBlobs = ComputeStageCount + 2u;
    std::array<const std::vector<std::uint8_t>*, totalBlobs> blobs{};
    for (std::size_t i = 0; i < ComputeStageCount; ++i)
        blobs[i] = &bundle.computeBlobs[i];
    blobs[ComputeStageCount] = &bundle.vsComposite;
    blobs[ComputeStageCount + 1u] = &bundle.psComposite;
    Json hashes = Json::array();
    for (const auto* b : blobs) hashes.push_back(flare::Sha256(*b));
    const std::string metaText = Json{{"identity", identity}, {"blob_sha256", hashes}}.dump(2);

    std::vector<std::uint8_t> payload(RtArtifactMagic, RtArtifactMagic + sizeof(RtArtifactMagic));
    AppendU32(payload, static_cast<UINT>(metaText.size()));
    AppendU32(payload, totalBlobs);
    payload.insert(payload.end(), metaText.begin(), metaText.end());
    for (const auto* b : blobs)
    {
        AppendU32(payload, static_cast<UINT>(b->size()));
        payload.insert(payload.end(), b->begin(), b->end());
    }

    fs::path manifest = outputPath;
    manifest += L".json";
    return AtomicWrite(manifest, std::span(reinterpret_cast<const std::uint8_t*>(metaText.data()), metaText.size()))
        && AtomicWrite(outputPath, payload);
}

bool ValidD3D12RayTracingSettings(const rhi::RayTracingSettings& s)
{
    if (!s.enabled) return true;
    const auto inRange = [](float v, float lo, float hi) { return std::isfinite(v) && v >= lo && v <= hi; };
    if (!inRange(s.shadowStrength, 0.f, 1.f)
        || !inRange(s.reflectionStrength, 0.f, 4.f)
        || !inRange(s.aoStrength, 0.f, 1.f)
        || !inRange(s.giStrength, 0.f, 4.f)
        || !inRange(s.aoRadius, 0.01f, 100.f)
        || !inRange(s.maxDistance, 0.5f, 10000.f)
        || !inRange(s.sunAngularRadius, 0.f, 0.2f)
        || !inRange(s.normalBias, 0.0005f, 0.5f)
        || !inRange(s.maxRoughness, 0.05f, 1.f)
        || !inRange(s.historyBlendWeight, 0.f, 0.98f)
        || static_cast<std::uint32_t>(s.denoiser) > 2u)
    {
        return false;
    }
    if (s.Active())
    {
        if (!flare::IsFinite(s.view) || !flare::IsFinite(s.clipFromView)
            || !flare::Inverse(s.view) || !flare::Inverse(s.clipFromView)
            || (s.historyValid && !flare::IsFinite(s.previousClipFromWorld)))
        {
            return false;
        }
    }
    return true;
}

D3D12_CPU_DESCRIPTOR_HANDLE GetD3D12RayTracingVisibilityView(const D3D12FrameContext& frame)
{
    if (!frame.rayTracing || !frame.rayTracing->visibilityValid
        || !frame.rayTracing->targets || !frame.rayTracing->targets->visibilityGraphicsSrv)
    {
        return {};
    }
    return frame.rayTracing->targets->visibilityGraphicsSrv->Cpu();
}

D3D12_CPU_DESCRIPTOR_HANDLE GetD3D12RayTracingTransparentReflectionView(const D3D12FrameContext& frame)
{
    if (!frame.rayTracing || !frame.rayTracing->transparentReflectionsValid
        || !frame.rayTracing->targets || !frame.rayTracing->targets->transGraphicsSrv)
    {
        return {};
    }
    return frame.rayTracing->targets->transGraphicsSrv->Cpu(0);
}

D3D12_CPU_DESCRIPTOR_HANDLE GetD3D12RayTracingDirectDiffuseView(const D3D12FrameContext& frame)
{
    if (!frame.rayTracing || !frame.rayTracing->restirDiValid
        || !frame.rayTracing->targets || !frame.rayTracing->targets->directGraphicsSrvs)
    {
        return {};
    }
    const UINT slot = frame.rayTracing->directOutSlot & 1u;
    return frame.rayTracing->targets->directGraphicsSrvs->Cpu(slot * 2u + 0u);
}

D3D12_CPU_DESCRIPTOR_HANDLE GetD3D12RayTracingDirectSpecularView(const D3D12FrameContext& frame)
{
    if (!frame.rayTracing || !frame.rayTracing->restirDiValid
        || !frame.rayTracing->targets || !frame.rayTracing->targets->directGraphicsSrvs)
    {
        return {};
    }
    const UINT slot = frame.rayTracing->directOutSlot & 1u;
    return frame.rayTracing->targets->directGraphicsSrvs->Cpu(slot * 2u + 1u);
}

void SyncD3D12RayTracingScreenFallback(D3D12FrameContext& frame)
{
    if (!frame.rayTracing || !frame.rayTracing->valid || !frame.rayTracing->visibilityValid
        || !frame.rayTracing->constants.cpu)
    {
        return;
    }
    UINT fallbackMode = 0u;
    if (frame.ambientOcclusion && frame.ambientOcclusion->statistics.valid)
    {
        if (!frame.rayTracing->statistics.aoValid && frame.ambientOcclusion->statistics.aoValid)
            fallbackMode |= 1u;
        if (!frame.rayTracing->statistics.shadowsValid && frame.ambientOcclusion->statistics.contactValid)
            fallbackMode |= 2u;
    }
    auto* cb = reinterpret_cast<D3D12RayTracingConstants*>(frame.rayTracing->constants.cpu);
    cb->temporalParams.w = float(fallbackMode);
    frame.rayTracing->aoValid = frame.rayTracing->statistics.aoValid || ((fallbackMode & 1u) != 0u);
    frame.rayTracing->shadowsValid = frame.rayTracing->statistics.shadowsValid || ((fallbackMode & 2u) != 0u);
}

void ResetD3D12RayTracingTargets(D3D12Presentation& presentation)
{
    presentation.rayTracingStatistics = {};
    if (!presentation.rayTracing) return;
    presentation.rayTracing->targets.reset();
    presentation.rayTracing->skinnedBlasCache.clear();
    presentation.rayTracing->normalMatrixCache.clear();
    presentation.rayTracing->retiringResources.clear();
    presentation.rayTracing->lastTraceVisMs = 0.0;
    presentation.rayTracing->lastDenoiseVisMs = 0.0;
    presentation.rayTracing->lastTraceIndirectMs = 0.0;
    presentation.rayTracing->lastDenoiseIndirectMs = 0.0;
    presentation.rayTracing->lastCompositeMs = 0.0;
    presentation.rayTracing->lastRestirDiMs = 0.0;
    presentation.rayTracing->lastTransReflMs = 0.0;
    for (auto& slot : presentation.rayTracing->slots)
    {
        slot.pendingGeomPrePasses.clear();
        slot.pendingBlasBuilds.clear();
        slot.uniqueMeshes.clear();
        slot.frameLeases.clear();
        slot.visDescCache = {};
        slot.diDescCache = {};
        slot.indDescCache = {};
        slot.transDescCache = {};
        slot.requiredScratchBytes = 0;
        slot.timestampFence = 0;
        slot.timestampHadVis = false;
        slot.timestampHadIndirect = false;
        slot.timestampHadRestirDi = false;
        slot.timestampHadTransRefl = false;
    }
}

namespace
{
UINT64 NextRayTracingTargetsSerial() noexcept
{
    static std::atomic<UINT64> sTargetsSerial{1};
    return sTargetsSerial.fetch_add(1, std::memory_order_relaxed);
}

UINT64 TrackedResourceSerial(const D3D12Presentation& p, const ID3D12Resource* res) noexcept
{
    if (!res) return 0;
    if (p.states)
    {
        if (const auto rec = p.states->Find(*const_cast<ID3D12Resource*>(res)))
            return rec->serial;
    }
    return static_cast<UINT64>(reinterpret_cast<std::uintptr_t>(res));
}

bool EnsureRayTracingTargets(D3D12Presentation& p, ID3D12Device& device,
    UINT width, UINT height, UINT visW, UINT visH, UINT visRawW, UINT halfW, UINT halfH,
    std::shared_ptr<D3D12RayTracingTargets>& output, const Localization& text)
{
    visW = (visW > 0 && visW <= width) ? visW : width;
    visH = (visH > 0 && visH <= height) ? visH : height;
    visRawW = (visRawW > 0 && visRawW <= visW) ? visRawW : visW;
    halfW = (halfW > 0 && halfW <= width) ? halfW : (std::max)(1u, (width + 1u) / 2u);
    halfH = (halfH > 0 && halfH <= height) ? halfH : (std::max)(1u, (height + 1u) / 2u);
    const UINT visScale = (visW < width && width >= visW * 2u) ? ((width + visW - 1u) / visW) : 1u;
    if (output && output->width == width && output->height == height
        && output->visWidth == visW && output->visHeight == visH && output->visRawWidth == visRawW
        && output->halfWidth == halfW && output->halfHeight == halfH)
    {
        return true;
    }

    auto next = std::make_shared<D3D12RayTracingTargets>();
    next->targetsSerial = NextRayTracingTargetsSerial();
    next->width = width;
    next->height = height;
    next->visWidth = visW;
    next->visHeight = visH;
    next->visRawWidth = visRawW;
    next->visScale = visScale;
    next->halfWidth = halfW;
    next->halfHeight = halfH;

    auto makeTex = [&](UINT w, UINT h, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags,
                       ComPtr<ID3D12Resource>& outRes, const char* debugName) -> bool {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = w;
        desc.Height = h;
        desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.Format = fmt;
        desc.SampleDesc = {1, 0};
        desc.Flags = flags;
        if (!CheckGraphicsResult(p.memory->Create(desc, D3D12_RESOURCE_STATE_COMMON, nullptr, outRes, debugName),
            text, "D3D12.PostTargetsFailed"))
        {
            return false;
        }
        if (const auto alloc = p.memory->Allocation(*outRes.Get()))
            next->allocatedBytes += alloc->bytes;
        return true;
    };

    constexpr auto uavFlag = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    auto makeDesc2d = [](UINT w, UINT h, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags) {
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w;
        d.Height = h;
        d.DepthOrArraySize = d.MipLevels = 1;
        d.Format = fmt;
        d.SampleDesc = {1, 0};
        d.Flags = flags;
        return d;
    };

    const UINT visAllocW = (std::max)(visRawW, visW);
    const UINT diHalfW = (std::max)(1u, (visW + 1u) / 2u);
    const UINT diHalfH = (std::max)(1u, visH);
    const UINT diTileTexW = ((std::max)(1u, (visW + 15u) / 16u)) * 16u;
    const UINT diTileTexH = (std::max)(1u, (visH + 15u) / 16u);
    const D3D12_RESOURCE_DESC visRawDesc = makeDesc2d(visAllocW, visH, DXGI_FORMAT_R8G8B8A8_UNORM, uavFlag);
    const D3D12_RESOURCE_DESC sourceHdrDesc = makeDesc2d(width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_NONE);
    const D3D12_RESOURCE_DESC diTempDesc = makeDesc2d((std::max)(1u, visW), diHalfH, DXGI_FORMAT_R32G32_UINT, uavFlag);
    const D3D12_RESOURCE_DESC diHalfDesc = makeDesc2d(diHalfW, diHalfH, DXGI_FORMAT_R11G11B10_FLOAT, uavFlag);
    const D3D12_RESOURCE_DESC diTilesDesc = makeDesc2d(diTileTexW, diTileTexH, DXGI_FORMAT_R32_UINT, uavFlag);
    const D3D12_RESOURCE_DESC specHalfDesc = makeDesc2d(halfW, halfH, DXGI_FORMAT_R16G16B16A16_FLOAT, uavFlag);
    const D3D12_RESOURCE_DESC giHalfDesc = makeDesc2d(halfW, halfH, DXGI_FORMAT_R11G11B10_FLOAT, uavFlag);
    const D3D12_RESOURCE_DESC hitNormDesc = makeDesc2d(halfW, halfH, DXGI_FORMAT_R8G8B8A8_UNORM, uavFlag);

    if (p.memory->IsPlacedMode())
    {
        const auto aVis = device.GetResourceAllocationInfo(0, 1, &visRawDesc);
        const auto aHdr = device.GetResourceAllocationInfo(0, 1, &sourceHdrDesc);
        const auto aDi  = device.GetResourceAllocationInfo(0, 1, &diTempDesc);
        const UINT64 slotAlign = (std::max)({UINT64{D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT},
            aVis.Alignment, aHdr.Alignment, aDi.Alignment});
        const UINT64 slotBytes = AlignUp((std::max)({aVis.SizeInBytes, aHdr.SizeInBytes, aDi.SizeInBytes}), slotAlign);

        const auto aSpecHalf = device.GetResourceAllocationInfo(0, 1, &specHalfDesc);
        const auto aGiHalf   = device.GetResourceAllocationInfo(0, 1, &giHalfDesc);
        const auto aHitNorm  = device.GetResourceAllocationInfo(0, 1, &hitNormDesc);
        const auto aDiHalf   = device.GetResourceAllocationInfo(0, 1, &diHalfDesc);
        const auto aDiTiles  = device.GetResourceAllocationInfo(0, 1, &diTilesDesc);
        const UINT64 halfAlignA = (std::max)({UINT64{D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT},
            aSpecHalf.Alignment, aDiHalf.Alignment});
        const UINT64 halfBytesA = AlignUp((std::max)(aSpecHalf.SizeInBytes, aDiHalf.SizeInBytes), halfAlignA);
        const UINT64 halfAlignB = (std::max)({UINT64{D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT},
            aGiHalf.Alignment, aHitNorm.Alignment, aDiHalf.Alignment, aDiTiles.Alignment});
        const UINT64 halfBytesB = AlignUp((std::max)({aGiHalf.SizeInBytes, aHitNorm.SizeInBytes, aDiHalf.SizeInBytes, aDiTiles.SizeInBytes}), halfAlignB);

        if (!CheckGraphicsResult(p.memory->CreateTransientSlot(slotBytes, slotAlign,
                D3D12MemoryCategory::Texture, next->transientTexSlot, "RT.TransientTexSlot"),
                text, "D3D12.PostTargetsFailed")
            || !CheckGraphicsResult(p.memory->CreateTransientSlot(halfBytesA, halfAlignA,
                D3D12MemoryCategory::Texture, next->transientHalfSlotA, "RT.TransientHalfSlotA"),
                text, "D3D12.PostTargetsFailed")
            || !CheckGraphicsResult(p.memory->CreateTransientSlot(halfBytesB, halfAlignB,
                D3D12MemoryCategory::Texture, next->transientHalfSlotB, "RT.TransientHalfSlotB"),
                text, "D3D12.PostTargetsFailed")
            || !CheckGraphicsResult(p.memory->CreateAliasedResource(next->transientTexSlot, 0,
                visRawDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, next->visRaw, "RT.VisRaw"),
                text, "D3D12.PostTargetsFailed")
            || !CheckGraphicsResult(p.memory->CreateAliasedResource(next->transientTexSlot, 0,
                sourceHdrDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, next->sourceHdr, "RT.SourceHDR"),
                text, "D3D12.PostTargetsFailed")
            || !CheckGraphicsResult(p.memory->CreateAliasedResource(next->transientHalfSlotA, 0,
                specHalfDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, next->specReused, "RT.SpecReused"),
                text, "D3D12.PostTargetsFailed")
            || !CheckGraphicsResult(p.memory->CreateAliasedResource(next->transientHalfSlotA, 0,
                specHalfDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, next->specPing[0], "RT.SpecPingA"),
                text, "D3D12.PostTargetsFailed")
            || !CheckGraphicsResult(p.memory->CreateAliasedResource(next->transientHalfSlotB, 0,
                hitNormDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, next->hitNormalRaw, "RT.HitNormalRaw"),
                text, "D3D12.PostTargetsFailed")
            || !CheckGraphicsResult(p.memory->CreateAliasedResource(next->transientHalfSlotB, 0,
                giHalfDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, next->giPing[0], "RT.GiPingA"),
                text, "D3D12.PostTargetsFailed"))
        {
            return false;
        }
        next->transientTexSlotBytes = slotBytes;
        next->transientHalfSlotABytes = halfBytesA;
        next->transientHalfSlotBBytes = halfBytesB;
        next->allocatedBytes += slotBytes + halfBytesA + halfBytesB;
    }
    else
    {
        if (!makeTex(visAllocW, visH, DXGI_FORMAT_R8G8B8A8_UNORM, uavFlag, next->visRaw, "RT.VisRaw")
            || !makeTex(width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_NONE, next->sourceHdr, "RT.SourceHDR")
            || !makeTex(halfW, halfH, DXGI_FORMAT_R16G16B16A16_FLOAT, uavFlag, next->specReused, "RT.SpecReused")
            || !makeTex(halfW, halfH, DXGI_FORMAT_R16G16B16A16_FLOAT, uavFlag, next->specPing[0], "RT.SpecPingA")
            || !makeTex(halfW, halfH, DXGI_FORMAT_R8G8B8A8_UNORM, uavFlag, next->hitNormalRaw, "RT.HitNormalRaw")
            || !makeTex(halfW, halfH, DXGI_FORMAT_R11G11B10_FLOAT, uavFlag, next->giPing[0], "RT.GiPingA"))
        {
            return false;
        }
    }

    // 显存池极致瘦身（3 个不相交瞬态物理别名槽 + R8G8B8A8_UNORM 间接矩/命中法线 + R32_UINT 可见性历史 + 零冗余原始缓冲）：
    //   - transientTexSlot:   visRaw (1A) / diReservoirTemp (1B) / sourceHdr (PostOpaque & PreTransparent)
    //   - transientHalfSlotA: diHalfDiff (1B) / specReused (2A) / specPing[0] (2B)
    //   - transientHalfSlotB: diHalfSpec (1B) / hitNormalRaw (2A) / giPing[0] (2B)
    if (!makeTex(width, height, DXGI_FORMAT_R8G8_UNORM, uavFlag, next->visibility, "RT.Visibility")
        || !makeTex(visW, visH, DXGI_FORMAT_R32_UINT, uavFlag, next->visHistory[0], "RT.VisHistoryA")
        || !makeTex(visW, visH, DXGI_FORMAT_R32_UINT, uavFlag, next->visHistory[1], "RT.VisHistoryB")
        || !makeTex(visW, visH, DXGI_FORMAT_R32_UINT, uavFlag, next->visMoments[0], "RT.VisMomentsA")
        || !makeTex(visW, visH, DXGI_FORMAT_R32_UINT, uavFlag, next->visMoments[1], "RT.VisMomentsB")
        || !makeTex(halfW, halfH, DXGI_FORMAT_R11G11B10_FLOAT, uavFlag, next->giReused, "RT.GiReused")
        || !makeTex(halfW, halfH, DXGI_FORMAT_R16G16_FLOAT, uavFlag, next->hitDistRaw, "RT.HitDistRaw")
        || !makeTex(halfW, halfH, DXGI_FORMAT_R8G8B8A8_UNORM, uavFlag, next->indirectMoments[0], "RT.IndirectMomentsA")
        || !makeTex(halfW, halfH, DXGI_FORMAT_R8G8B8A8_UNORM, uavFlag, next->indirectMoments[1], "RT.IndirectMomentsB")
        || !makeTex(halfW, halfH, DXGI_FORMAT_R16G16B16A16_FLOAT, uavFlag, next->specHistory[0], "RT.SpecHistoryA")
        || !makeTex(halfW, halfH, DXGI_FORMAT_R16G16B16A16_FLOAT, uavFlag, next->specHistory[1], "RT.SpecHistoryB")
        || !makeTex(halfW, halfH, DXGI_FORMAT_R11G11B10_FLOAT, uavFlag, next->giHistory[0], "RT.GiHistoryA")
        || !makeTex(halfW, halfH, DXGI_FORMAT_R11G11B10_FLOAT, uavFlag, next->giHistory[1], "RT.GiHistoryB")
        || !makeTex(halfW, halfH, DXGI_FORMAT_R16G16_FLOAT, uavFlag, next->hitDistHistory[0], "RT.HitDistHistoryA")
        || !makeTex(halfW, halfH, DXGI_FORMAT_R16G16_FLOAT, uavFlag, next->hitDistHistory[1], "RT.HitDistHistoryB"))
    {
        return false;
    }

    D3D12_RESOURCE_DESC cacheDesc{};
    cacheDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    cacheDesc.Width = RadianceCacheBytes;
    cacheDesc.Height = cacheDesc.DepthOrArraySize = cacheDesc.MipLevels = 1;
    cacheDesc.Format = DXGI_FORMAT_UNKNOWN;
    cacheDesc.SampleDesc = {1, 0};
    cacheDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    cacheDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (!CheckGraphicsResult(p.memory->Create(cacheDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        next->radianceCache, "RT.RadianceCache"), text, "D3D12.PostTargetsFailed"))
    {
        return false;
    }
    if (const auto alloc = p.memory->Allocation(*next->radianceCache.Get()))
        next->allocatedBytes += alloc->bytes;
    next->radianceCacheNeedsClear = true;

    if (!CheckGraphicsResult(p.srvPool->Allocate(1, next->visibilityGraphicsSrv),
        text, "D3D12.DescriptorCapacityExceeded"))
    {
        return false;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC visSrv{};
    visSrv.Format = DXGI_FORMAT_R8G8_UNORM;
    visSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    visSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    visSrv.Texture2D.MipLevels = 1;
    device.CreateShaderResourceView(next->visibility.Get(), &visSrv, next->visibilityGraphicsSrv->Cpu());

    output = std::move(next);
    return true;
}

bool SyncRayTracingSvgfScratch(D3D12Presentation& p, D3D12RayTracingTargets& targets,
    bool needVisScratch, bool needIndPing1,
    std::vector<std::pair<UINT64, ComPtr<ID3D12Resource>>>& retiring, UINT64 retireFence,
    const Localization& text)
{
    constexpr auto uavFlag = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    auto makeTex = [&](UINT w, UINT h, DXGI_FORMAT fmt, ComPtr<ID3D12Resource>& outRes, UINT64& outBytes, const char* name) -> bool {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = w;
        desc.Height = h;
        desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.Format = fmt;
        desc.SampleDesc = {1, 0};
        desc.Flags = uavFlag;
        if (!CheckGraphicsResult(p.memory->Create(desc, D3D12_RESOURCE_STATE_COMMON, nullptr, outRes, name),
            text, "D3D12.PostTargetsFailed"))
        {
            return false;
        }
        if (const auto alloc = p.memory->Allocation(*outRes.Get()))
            outBytes += alloc->bytes;
        return true;
    };

    if (needVisScratch)
    {
        if (!targets.visScratch)
        {
            UINT64 bytes = 0;
            if (!makeTex(targets.visWidth, targets.visHeight, DXGI_FORMAT_R32_UINT,
                    targets.visScratch, bytes, "RT.VisScratch"))
            {
                return false;
            }
            targets.visScratchBytes = bytes;
            targets.allocatedBytes += bytes;
            targets.targetsSerial = NextRayTracingTargetsSerial();
        }
    }
    else if (targets.visScratch)
    {
        retiring.emplace_back(retireFence, std::move(targets.visScratch));
        targets.allocatedBytes = (targets.allocatedBytes >= targets.visScratchBytes)
            ? (targets.allocatedBytes - targets.visScratchBytes) : 0ull;
        targets.visScratchBytes = 0;
        targets.targetsSerial = NextRayTracingTargetsSerial();
    }

    if (needIndPing1)
    {
        if (!targets.specPing[1] || !targets.giPing[1])
        {
            UINT64 bytes = 0;
            ComPtr<ID3D12Resource> newSpecPing1 = targets.specPing[1];
            ComPtr<ID3D12Resource> newGiPing1 = targets.giPing[1];
            if ((!newSpecPing1
                    && !makeTex(targets.halfWidth, targets.halfHeight, DXGI_FORMAT_R16G16B16A16_FLOAT,
                        newSpecPing1, bytes, "RT.SpecPingB"))
                || (!newGiPing1
                    && !makeTex(targets.halfWidth, targets.halfHeight, DXGI_FORMAT_R11G11B10_FLOAT,
                        newGiPing1, bytes, "RT.GiPingB")))
            {
                return false;
            }
            targets.specPing[1] = std::move(newSpecPing1);
            targets.giPing[1] = std::move(newGiPing1);
            targets.indSvgfPingBytes += bytes;
            targets.allocatedBytes += bytes;
            targets.targetsSerial = NextRayTracingTargetsSerial();
        }
    }
    else if (targets.specPing[1] || targets.giPing[1])
    {
        if (targets.specPing[1]) retiring.emplace_back(retireFence, std::move(targets.specPing[1]));
        if (targets.giPing[1]) retiring.emplace_back(retireFence, std::move(targets.giPing[1]));
        targets.allocatedBytes = (targets.allocatedBytes >= targets.indSvgfPingBytes)
            ? (targets.allocatedBytes - targets.indSvgfPingBytes) : 0ull;
        targets.indSvgfPingBytes = 0;
        targets.targetsSerial = NextRayTracingTargetsSerial();
    }
    return true;
}

bool SyncRayTracingExtraTargets(D3D12Presentation& p, ID3D12Device& device, D3D12RayTracingTargets& targets,
    bool needRestirDi, bool needTransRefl,
    std::vector<std::pair<UINT64, ComPtr<ID3D12Resource>>>& retiring, UINT64 retireFence,
    const Localization& text)
{
    constexpr auto uavFlag = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    auto makeTex = [&](UINT w, UINT h, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags,
                       const D3D12_CLEAR_VALUE* clearVal, ComPtr<ID3D12Resource>& outRes,
                       UINT64& outBytes, const char* name) -> bool {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = w;
        desc.Height = h;
        desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.Format = fmt;
        desc.SampleDesc = {1, 0};
        desc.Flags = flags;
        if (!CheckGraphicsResult(p.memory->Create(desc, D3D12_RESOURCE_STATE_COMMON, clearVal, outRes, name),
            text, "D3D12.PostTargetsFailed"))
        {
            return false;
        }
        if (const auto alloc = p.memory->Allocation(*outRes.Get()))
            outBytes += alloc->bytes;
        return true;
    };

    if (needRestirDi)
    {
        if (!targets.diReservoir)
        {
            const UINT diW = (std::max)(1u, targets.visWidth);
            const UINT diH = (std::max)(1u, targets.visHeight);
            const UINT diHalfW = (std::max)(1u, (diW + 1u) / 2u);
            UINT64 bytes = 0;
            bool tempOk = false;
            if (targets.transientTexSlot)
            {
                D3D12_RESOURCE_DESC diTempDesc{};
                diTempDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                diTempDesc.Width = diW;
                diTempDesc.Height = diH;
                diTempDesc.DepthOrArraySize = diTempDesc.MipLevels = 1;
                diTempDesc.Format = DXGI_FORMAT_R32G32_UINT;
                diTempDesc.SampleDesc = {1, 0};
                diTempDesc.Flags = uavFlag;
                tempOk = CheckGraphicsResult(p.memory->CreateAliasedResource(targets.transientTexSlot, 0,
                    diTempDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, targets.diReservoirTemp, "RT.DiReservoirTemp"),
                    text, "D3D12.PostTargetsFailed");
            }
            else
            {
                tempOk = makeTex(diW, diH, DXGI_FORMAT_R32G32_UINT, uavFlag, nullptr, targets.diReservoirTemp, bytes, "RT.DiReservoirTemp");
            }

            bool halfOk = false;
            const UINT diTileTexW = ((std::max)(1u, (diW + 15u) / 16u)) * 16u;
            const UINT diTileTexH = (std::max)(1u, (diH + 15u) / 16u);
            if (targets.transientHalfSlotA && targets.transientHalfSlotB)
            {
                D3D12_RESOURCE_DESC diHalfDesc{};
                diHalfDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                diHalfDesc.Width = diHalfW;
                diHalfDesc.Height = diH;
                diHalfDesc.DepthOrArraySize = diHalfDesc.MipLevels = 1;
                diHalfDesc.Format = DXGI_FORMAT_R11G11B10_FLOAT;
                diHalfDesc.SampleDesc = {1, 0};
                diHalfDesc.Flags = uavFlag;

                D3D12_RESOURCE_DESC diTilesDesc = diHalfDesc;
                diTilesDesc.Width = diTileTexW;
                diTilesDesc.Height = diTileTexH;
                diTilesDesc.Format = DXGI_FORMAT_R32_UINT;

                halfOk = CheckGraphicsResult(p.memory->CreateAliasedResource(targets.transientHalfSlotA, 0,
                    diHalfDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, targets.diHalfDiff, "RT.DiHalfDiff"),
                    text, "D3D12.PostTargetsFailed")
                    && CheckGraphicsResult(p.memory->CreateAliasedResource(targets.transientHalfSlotB, 0,
                        diHalfDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, targets.diHalfSpec, "RT.DiHalfSpec"),
                        text, "D3D12.PostTargetsFailed")
                    && CheckGraphicsResult(p.memory->CreateAliasedResource(targets.transientHalfSlotB, 0,
                        diTilesDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, targets.diLightTiles, "RT.DiLightTiles"),
                        text, "D3D12.PostTargetsFailed");
            }
            else
            {
                halfOk = makeTex(diHalfW, diH, DXGI_FORMAT_R11G11B10_FLOAT, uavFlag, nullptr, targets.diHalfDiff, bytes, "RT.DiHalfDiff")
                    && makeTex(diHalfW, diH, DXGI_FORMAT_R11G11B10_FLOAT, uavFlag, nullptr, targets.diHalfSpec, bytes, "RT.DiHalfSpec")
                    && makeTex(diTileTexW, diTileTexH, DXGI_FORMAT_R32_UINT, uavFlag, nullptr, targets.diLightTiles, bytes, "RT.DiLightTiles");
            }

            if (!tempOk || !halfOk
                || !makeTex(diW, diH, DXGI_FORMAT_R32G32_UINT, uavFlag, nullptr, targets.diReservoir, bytes, "RT.DiReservoir")
                || !makeTex(diW, diH, DXGI_FORMAT_R11G11B10_FLOAT, uavFlag, nullptr, targets.diDiffHistory[0], bytes, "RT.DiDiffHistA")
                || !makeTex(diW, diH, DXGI_FORMAT_R11G11B10_FLOAT, uavFlag, nullptr, targets.diDiffHistory[1], bytes, "RT.DiDiffHistB")
                || !makeTex(diW, diH, DXGI_FORMAT_R11G11B10_FLOAT, uavFlag, nullptr, targets.diSpecHistory[0], bytes, "RT.DiSpecHistA")
                || !makeTex(diW, diH, DXGI_FORMAT_R11G11B10_FLOAT, uavFlag, nullptr, targets.diSpecHistory[1], bytes, "RT.DiSpecHistB")
                || !CheckGraphicsResult(p.srvPool->Allocate(4, targets.directGraphicsSrvs), text, "D3D12.DescriptorCapacityExceeded"))
            {
                targets.diHalfDiff.Reset();
                targets.diHalfSpec.Reset();
                targets.diLightTiles.Reset();
                targets.diReservoir.Reset();
                targets.diReservoirTemp.Reset();
                targets.diDiffHistory[0].Reset();
                targets.diDiffHistory[1].Reset();
                targets.diSpecHistory[0].Reset();
                targets.diSpecHistory[1].Reset();
                targets.directGraphicsSrvs.reset();
                return false;
            }
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Format = DXGI_FORMAT_R11G11B10_FLOAT;
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv.Texture2D.MipLevels = 1;
            device.CreateShaderResourceView(targets.diDiffHistory[0].Get(), &srv, targets.directGraphicsSrvs->Cpu(0));
            device.CreateShaderResourceView(targets.diSpecHistory[0].Get(), &srv, targets.directGraphicsSrvs->Cpu(1));
            device.CreateShaderResourceView(targets.diDiffHistory[1].Get(), &srv, targets.directGraphicsSrvs->Cpu(2));
            device.CreateShaderResourceView(targets.diSpecHistory[1].Get(), &srv, targets.directGraphicsSrvs->Cpu(3));
            targets.diFrames = 0;
            targets.diHistoryIndex = 0;
            targets.directDiffuse = targets.diDiffHistory[0];
            targets.directSpecular = targets.diSpecHistory[0];
            targets.restirDiAllocatedBytes = bytes;
            targets.allocatedBytes += bytes;
            targets.targetsSerial = NextRayTracingTargetsSerial();
        }
    }
    else if (targets.diReservoir)
    {
        targets.directDiffuse.Reset();
        targets.directSpecular.Reset();
        auto retire = [&](ComPtr<ID3D12Resource>& r) { if (r) retiring.emplace_back(retireFence, std::move(r)); };
        retire(targets.diHalfDiff);
        retire(targets.diHalfSpec);
        retire(targets.diLightTiles);
        retire(targets.diReservoir);
        retire(targets.diReservoirTemp);
        retire(targets.diDiffHistory[0]);
        retire(targets.diDiffHistory[1]);
        retire(targets.diSpecHistory[0]);
        retire(targets.diSpecHistory[1]);
        targets.directGraphicsSrvs.reset();
        targets.diFrames = 0;
        targets.allocatedBytes = (targets.allocatedBytes >= targets.restirDiAllocatedBytes)
            ? (targets.allocatedBytes - targets.restirDiAllocatedBytes) : 0ull;
        targets.restirDiAllocatedBytes = 0;
        targets.targetsSerial = NextRayTracingTargetsSerial();
    }

    if (needTransRefl)
    {
        if (!targets.transparentReflection)
        {
            UINT64 bytes = 0;
            D3D12_CLEAR_VALUE packedZeroClear{};
            packedZeroClear.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
            const UINT trW = (std::max)(1u, targets.halfWidth);
            const UINT trH = (std::max)(1u, targets.halfHeight);
            if (!makeTex(targets.width, targets.height, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, nullptr, targets.transDepth, bytes, "RT.TransDepth")
                || !makeTex(targets.width, targets.height, DXGI_FORMAT_R10G10B10A2_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, &packedZeroClear, targets.transNormal, bytes, "RT.TransNormalRough")
                || !makeTex(trW, trH, DXGI_FORMAT_R16G16B16A16_FLOAT, uavFlag, nullptr, targets.transparentReflection, bytes, "RT.TransparentReflection")
                || !CheckGraphicsResult(p.dsvPool->Allocate(1, targets.transDsv), text, "D3D12.DescriptorCapacityExceeded")
                || !CheckGraphicsResult(p.rtvPool->Allocate(1, targets.transRtv), text, "D3D12.DescriptorCapacityExceeded")
                || !CheckGraphicsResult(p.srvPool->Allocate(1, targets.transGraphicsSrv), text, "D3D12.DescriptorCapacityExceeded"))
            {
                targets.transDepth.Reset();
                targets.transNormal.Reset();
                targets.transparentReflection.Reset();
                targets.transDsv.reset();
                targets.transRtv.reset();
                targets.transGraphicsSrv.reset();
                return false;
            }
            D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
            dsv.Format = DXGI_FORMAT_D32_FLOAT;
            dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
            device.CreateDepthStencilView(targets.transDepth.Get(), &dsv, targets.transDsv->Cpu(0));
            device.CreateRenderTargetView(targets.transNormal.Get(), nullptr, targets.transRtv->Cpu(0));

            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv.Texture2D.MipLevels = 1;
            device.CreateShaderResourceView(targets.transparentReflection.Get(), &srv, targets.transGraphicsSrv->Cpu(0));
            targets.transAllocatedBytes = bytes;
            targets.allocatedBytes += bytes;
            targets.targetsSerial = NextRayTracingTargetsSerial();
        }
    }
    else if (targets.transparentReflection)
    {
        auto retire = [&](ComPtr<ID3D12Resource>& r) { if (r) retiring.emplace_back(retireFence, std::move(r)); };
        retire(targets.transDepth);
        retire(targets.transNormal);
        retire(targets.transparentReflection);
        targets.transDsv.reset();
        targets.transRtv.reset();
        targets.transGraphicsSrv.reset();
        targets.allocatedBytes = (targets.allocatedBytes >= targets.transAllocatedBytes)
            ? (targets.allocatedBytes - targets.transAllocatedBytes) : 0ull;
        targets.transAllocatedBytes = 0;
        targets.targetsSerial = NextRayTracingTargetsSerial();
    }
    return true;
}

bool EnsureRawUavBuffer(D3D12Presentation& p, UINT64 exactBytes, ComPtr<ID3D12Resource>& buffer,
    UINT64& capacity, const char* name, std::vector<std::pair<UINT64, ComPtr<ID3D12Resource>>>& retiring,
    UINT64 retireFence, const Localization& text)
{
    const UINT64 aligned = AlignUp((std::max)(UINT64{256}, exactBytes), 256ull);
    if (buffer && capacity >= aligned) return true;
    if (buffer) retiring.emplace_back(retireFence, std::move(buffer));

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = aligned;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc = {1, 0};
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    ComPtr<ID3D12Resource> created;
    if (!CheckGraphicsResult(p.memory->Create(desc, D3D12_RESOURCE_STATE_COMMON, nullptr, created, name),
        text, "D3D12.RayTracingBuildFailed"))
    {
        capacity = 0;
        return false;
    }
    buffer = std::move(created);
    capacity = aligned;
    return true;
}

bool EnsureAsBuffer(D3D12Presentation& p, UINT64 minBytes, ComPtr<ID3D12Resource>& buffer,
    UINT64& capacity, const char* name, std::vector<std::pair<UINT64, ComPtr<ID3D12Resource>>>& retiring,
    UINT64 retireFence, const Localization& text)
{
    const UINT64 aligned = AlignUp((std::max)(UINT64{256}, minBytes),
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
    if (buffer && capacity >= aligned) return true;
    if (buffer) retiring.emplace_back(retireFence, std::move(buffer));

    const UINT64 allocBytes = AlignUp((std::max)(aligned, capacity * 2ull), 65536ull);
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = allocBytes;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc = {1, 0};
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    ComPtr<ID3D12Resource> created;
    if (!CheckGraphicsResult(p.memory->Create(desc, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
        nullptr, created, name), text, "D3D12.RayTracingBuildFailed"))
    {
        capacity = 0;
        return false;
    }
    buffer = std::move(created);
    capacity = allocBytes;
    return true;
}

bool EnsureScratchBuffer(D3D12Presentation& p, UINT64 minBytes, ComPtr<ID3D12Resource>& buffer,
    UINT64& capacity, std::vector<std::pair<UINT64, ComPtr<ID3D12Resource>>>& retiring,
    UINT64 retireFence, const Localization& text)
{
    const UINT64 aligned = AlignUp((std::max)(UINT64{256}, minBytes),
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
    if (buffer && capacity >= aligned) return true;
    if (buffer) retiring.emplace_back(retireFence, std::move(buffer));

    const UINT64 allocBytes = AlignUp((std::max)(aligned, (std::max)(UINT64{256 * 1024}, capacity * 2ull)), 65536ull);
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = allocBytes;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc = {1, 0};
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    ComPtr<ID3D12Resource> created;
    if (!CheckGraphicsResult(p.memory->Create(desc, D3D12_RESOURCE_STATE_COMMON,
        nullptr, created, "RT.Scratch"), text, "D3D12.RayTracingBuildFailed"))
    {
        capacity = 0;
        return false;
    }
    buffer = std::move(created);
    capacity = allocBytes;
    return true;
}
} // namespace

bool PrepareD3D12RayTracing(D3D12Presentation& p,
    D3D12FrameContext& frame, const D3D12FrameContent& content,
    UINT width, UINT height, const Localization& text,
    UINT sceneWidth, UINT sceneHeight)
{
    frame.rayTracing.reset();
    p.rayTracingStatistics = {};
    if (!content.forward || !content.forward->rayTracing.Active())
    {
        if (p.rayTracing) p.rayTracing->targets.reset();
        return true;
    }

    const auto& lighting = *content.forward;
    const auto& rt = lighting.rayTracing;

    // 收集多态局部光缓冲（优先使用无截断的 lighting.rtLocalLights；直接 RHI 测试未填时从 points/cluster/localLights/rect 自动合成）。
    std::vector<rhi::RtPolymorphicLight> polyLights = lighting.rtLocalLights;
    if (polyLights.empty())
    {
        for (const auto& loc : lighting.localLights)
        {
            if (polyLights.size() >= 4096u) break;
            if (loc.radiance.x <= 0.f && loc.radiance.y <= 0.f && loc.radiance.z <= 0.f) continue;
            rhi::RtPolymorphicLight pl{};
            pl.posRadius = {loc.position.x, loc.position.y, loc.position.z, loc.range};
            pl.radianceType = {loc.radiance.x, loc.radiance.y, loc.radiance.z, loc.spot ? 1.f : 0.f};
            pl.dirSoftRadius = {loc.direction.x, loc.direction.y, loc.direction.z, std::clamp(loc.range * 0.015f, 0.02f, 0.16f)};
            pl.aux0 = {loc.innerCos, loc.outerCos, 0.f, 0.f};
            polyLights.push_back(pl);
        }
        if (!lighting.cluster.lights.empty())
        {
            for (const auto& pt : lighting.cluster.lights)
            {
                if (polyLights.size() >= 4096u) break;
                if (pt.radiance.x <= 0.f && pt.radiance.y <= 0.f && pt.radiance.z <= 0.f) continue;
                rhi::RtPolymorphicLight pl{};
                pl.posRadius = {pt.position.x, pt.position.y, pt.position.z, pt.range};
                pl.radianceType = {pt.radiance.x, pt.radiance.y, pt.radiance.z, 0.f};
                pl.dirSoftRadius = {0.f, 0.f, -1.f, std::clamp(pt.range * 0.015f, 0.02f, 0.16f)};
                polyLights.push_back(pl);
            }
        }
        else
        {
            const std::uint32_t ptN = (std::min)(lighting.pointCount, rhi::MaximumPointLights);
            for (std::uint32_t i = 0; i < ptN; ++i)
            {
                const auto& pt = lighting.points[i];
                if (pt.radiance.x <= 0.f && pt.radiance.y <= 0.f && pt.radiance.z <= 0.f) continue;
                rhi::RtPolymorphicLight pl{};
                pl.posRadius = {pt.position.x, pt.position.y, pt.position.z, pt.range};
                pl.radianceType = {pt.radiance.x, pt.radiance.y, pt.radiance.z, 0.f};
                pl.dirSoftRadius = {0.f, 0.f, -1.f, std::clamp(pt.range * 0.015f, 0.02f, 0.16f)};
                polyLights.push_back(pl);
            }
        }
        const UINT rectN = (std::min)(4u, static_cast<UINT>(std::lround(std::max(0.f, lighting.shading.constants.modes.w))));
        for (UINT i = 0; i < rectN; ++i)
        {
            const auto& rc = lighting.shading.constants.rectCenter[i];
            const auto& ru = lighting.shading.constants.rectHalfU[i];
            const auto& rv = lighting.shading.constants.rectHalfV[i];
            const auto& rr = lighting.shading.constants.rectRadiance[i];
            if (rr.x <= 0.f && rr.y <= 0.f && rr.z <= 0.f) continue;
            const flare::Vec3 hu{ru.x, ru.y, ru.z}, hv{rv.x, rv.y, rv.z};
            const float area = 4.f * flare::Length(flare::Cross(hu, hv));
            if (area <= 1e-6f) continue;
            const float peakRad = (std::max)({rr.x, rr.y, rr.z});
            rhi::RtPolymorphicLight pl{};
            pl.posRadius = {rc.x, rc.y, rc.z, std::clamp(std::sqrt(area * peakRad * 400.f), 2.f, 2000.f)};
            pl.radianceType = {rr.x, rr.y, rr.z, 2.f};
            pl.dirSoftRadius = {hu.x, hu.y, hu.z, area};
            pl.aux0 = {hv.x, hv.y, hv.z, 0.f};
            polyLights.push_back(pl);
        }
    }

    const bool aoActive = rt.ambientOcclusion && rt.aoStrength > 0.f && rt.aoRadius > 0.f;
    const bool shadowsActive = rt.shadows && rt.shadowStrength > 0.f && lighting.directionalEnabled;
    const bool restirDiActive = lighting.shading.enabled && rt.RestirDiEnabled() && !polyLights.empty();
    const bool reflActive = rt.reflections && rt.reflectionStrength > 0.f;
    const bool giActive = rt.globalIllumination && rt.giStrength > 0.f;
    if (!aoActive && !shadowsActive && !restirDiActive && !reflActive && !giActive)
    {
        if (p.rayTracing) p.rayTracing->targets.reset();
        return true;
    }

    rhi::RayTracingStatistics stats{};
    stats.requested = true;
    stats.supported = p.rayTracingTier1_1;

    ComPtr<ID3D12Device> device;
    if (!p.rayTracingTier1_1 || !p.queue || FAILED(p.queue->GetDevice(IID_PPV_ARGS(device.GetAddressOf()))) || !device)
    {
        stats.fallback = rhi::RayTracingFallback::UnsupportedHardware;
        p.rayTracingStatistics = stats;
        return true;
    }
    if (!frame.depthNormals || !frame.depthNormals->statistics.valid || !frame.depthNormals->target)
    {
        stats.fallback = rhi::RayTracingFallback::MissingDepthNormals;
        p.rayTracingStatistics = stats;
        return true;
    }
    if (!frame.depthNormals->statistics.complete
        || ((rt.IndirectEnabled() || restirDiActive) && !frame.depthNormals->target->material))
    {
        stats.fallback = rhi::RayTracingFallback::IncompleteGeometry;
        p.rayTracingStatistics = stats;
        return true;
    }

    if (!p.rayTracing) p.rayTracing = std::make_shared<D3D12RayTracingSystem>();
    auto& sys = *p.rayTracing;
    if (!sys.EnsureInitialized(*device.Get(), text))
    {
        stats.fallback = rhi::RayTracingFallback::ShaderUnavailable;
        p.rayTracingStatistics = stats;
        return true;
    }

    // 回收已完成 Fence 的退役加速结构与长时间未使用的 BLAS。
    const UINT64 completedFence = p.fence ? p.fence->GetCompletedValue() : 0;
    std::erase_if(sys.retiringResources, [&](const auto& item) { return completedFence >= item.first; });
    for (auto it = sys.blasCache.begin(); it != sys.blasCache.end();)
    {
        if (p.submittedFrames > it->second.lastUsedSubmission + 180ull
            && completedFence >= it->second.lastFenceValue)
        {
            it = sys.blasCache.erase(it);
        }
        else
        {
            ++it;
        }
    }
    for (auto it = sys.skinnedBlasCache.begin(); it != sys.skinnedBlasCache.end();)
    {
        if (p.submittedFrames > it->second.lastUsedSubmission + 180ull
            && completedFence >= it->second.lastFenceValue)
        {
            it = sys.skinnedBlasCache.erase(it);
        }
        else
        {
            ++it;
        }
    }

    const UINT slotIdx = p.frameCursor % D3D12Presentation::frameCount;
    auto& slot = sys.slots[slotIdx];
    if (sys.timestampFrequency == 0 && p.queue)
        p.queue->GetTimestampFrequency(&sys.timestampFrequency);
    if (slot.timestampFence > 0 && completedFence >= slot.timestampFence && slot.timestampReadback && sys.timestampFrequency > 0)
    {
        void* mapped = nullptr;
        const D3D12_RANGE readRange{0, sizeof(UINT64) * RtTimestampCount};
        if (SUCCEEDED(slot.timestampReadback->Map(0, &readRange, &mapped)) && mapped)
        {
            std::array<UINT64, RtTimestampCount> ticks{};
            std::memcpy(ticks.data(), mapped, sizeof(ticks));
            const D3D12_RANGE noWrite{0, 0};
            slot.timestampReadback->Unmap(0, &noWrite);
            const double scale = 1000.0 / double(sys.timestampFrequency);
            if (slot.timestampHadVis && ticks[2] >= ticks[1] && ticks[1] >= ticks[0])
            {
                sys.lastTraceVisMs = double(ticks[1] - ticks[0]) * scale;
                sys.lastDenoiseVisMs = double(ticks[2] - ticks[1]) * scale;
            }
            else if (!slot.timestampHadVis)
            {
                sys.lastTraceVisMs = 0.0;
                sys.lastDenoiseVisMs = 0.0;
            }
            if (slot.timestampHadIndirect && ticks[6] >= ticks[5] && ticks[5] >= ticks[4] && ticks[4] >= ticks[3])
            {
                sys.lastTraceIndirectMs = double(ticks[4] - ticks[3]) * scale;
                sys.lastDenoiseIndirectMs = double(ticks[5] - ticks[4]) * scale;
                sys.lastCompositeMs = double(ticks[6] - ticks[5]) * scale;
            }
            else if (!slot.timestampHadIndirect)
            {
                sys.lastTraceIndirectMs = 0.0;
                sys.lastDenoiseIndirectMs = 0.0;
                sys.lastCompositeMs = 0.0;
            }
            if (slot.timestampHadRestirDi && ticks[8] >= ticks[7])
                sys.lastRestirDiMs = double(ticks[8] - ticks[7]) * scale;
            else if (!slot.timestampHadRestirDi)
                sys.lastRestirDiMs = 0.0;
            if (slot.timestampHadTransRefl && ticks[10] >= ticks[9])
                sys.lastTransReflMs = double(ticks[10] - ticks[9]) * scale;
            else if (!slot.timestampHadTransRefl)
                sys.lastTransReflMs = 0.0;
        }
        slot.timestampFence = 0;
        slot.timestampHadVis = false;
        slot.timestampHadIndirect = false;
        slot.timestampHadRestirDi = false;
        slot.timestampHadTransRefl = false;
    }
    if (!slot.timestampHeap)
    {
        D3D12_QUERY_HEAP_DESC qh{};
        qh.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        qh.Count = RtTimestampCount;
        if (SUCCEEDED(device->CreateQueryHeap(&qh, IID_PPV_ARGS(slot.timestampHeap.GetAddressOf()))))
        {
            D3D12_HEAP_PROPERTIES rbHeap{};
            rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
            rbHeap.CreationNodeMask = rbHeap.VisibleNodeMask = 1;
            D3D12_RESOURCE_DESC rbDesc{};
            rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            rbDesc.Width = sizeof(UINT64) * RtTimestampCount;
            rbDesc.Height = rbDesc.DepthOrArraySize = rbDesc.MipLevels = 1;
            rbDesc.SampleDesc = {1, 0};
            rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (FAILED(device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(slot.timestampReadback.GetAddressOf()))))
            {
                slot.timestampHeap.Reset();
            }
        }
    }
    slot.pendingGeomPrePasses.clear();
    slot.pendingBlasBuilds.clear();
    slot.uniqueMeshes.clear();
    slot.frameLeases.clear();
    slot.requiredScratchBytes = 0;

    const auto makeDedupeKey = [](const D3D12Mesh& mesh, const flare::Mat4& world, const void* skinTag) {
        InstanceDedupeKey key{};
        key.vb = mesh.vertices.Get();
        key.vbLoc = mesh.vertexView.BufferLocation;
        key.ib = mesh.indices.Get();
        key.ibLoc = mesh.indexView.BufferLocation;
        key.indexCount = mesh.indexCount;
        key.skinTag = skinTag;
        UINT k = 0;
        for (UINT r = 0; r < 3; ++r)
        {
            for (UINT c = 0; c < 4; ++c)
            {
                float v = world(r, c);
                if (v == 0.f) v = 0.f;
                std::memcpy(&key.worldBits[k++], &v, sizeof(float));
            }
        }
        return key;
    };

    struct FrameSkinnedPaletteKey
    {
        const ID3D12Resource* vb = nullptr;
        UINT64 vbLoc = 0;
        const ID3D12Resource* ib = nullptr;
        UINT64 ibLoc = 0;
        UINT indexCount = 0;
        const std::byte* palettePtr = nullptr;
        UINT jointCount = 0;
        bool operator==(const FrameSkinnedPaletteKey&) const = default;
    };
    struct FrameSkinnedPaletteKeyHash
    {
        std::size_t operator()(const FrameSkinnedPaletteKey& k) const noexcept
        {
            std::size_t h = std::hash<const void*>{}(k.vb);
            auto mix = [&](std::size_t v) { h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2); };
            mix(std::hash<UINT64>{}(k.vbLoc));
            mix(std::hash<const void*>{}(k.ib));
            mix(std::hash<UINT64>{}(k.ibLoc));
            mix(k.indexCount);
            mix(std::hash<const void*>{}(k.palettePtr));
            mix(k.jointCount);
            return h;
        }
    };
    struct FrameSkinnedPrepared
    {
        ID3D12Resource* blas = nullptr;
        ID3D12Resource* skinnedVb = nullptr;
        UINT skinnedVbBytes = 0;
    };

    auto& meshToSlot = sys.meshToSlotScratch;
    auto& emittedInstances = sys.emittedInstancesScratch;
    auto& queuedBlas = sys.queuedBlasScratch;
    auto& tlasInstances = sys.tlasInstancesScratch;
    auto& surfaceInstances = sys.surfaceInstancesScratch;
    meshToSlot.clear();
    emittedInstances.clear();
    queuedBlas.clear();
    tlasInstances.clear();
    surfaceInstances.clear();

    std::unordered_map<FrameSkinnedPaletteKey, FrameSkinnedPrepared, FrameSkinnedPaletteKeyHash> frameSkinnedMap;
    std::unordered_map<BlasKey, UINT, BlasKeyHash> skinnedOccurrences;
    std::vector<std::pair<const std::byte*, std::pair<std::size_t, D3D12UploadSlice>>> uploadedPalettes;

    const std::size_t opaqueCount = (std::min)(content.opaqueDrawCount, content.meshes.size());
    const std::size_t approxDraws = (std::min)(opaqueCount + content.shadowMeshes.size(), std::size_t{MaxRtInstances});
    if (tlasInstances.capacity() < approxDraws)
    {
        tlasInstances.reserve(approxDraws);
        surfaceInstances.reserve(approxDraws);
    }
    UINT64 scratchCursor = 0;
    std::uint32_t unsupportedCasters = 0;

    const auto failToRaster = [&](rhi::RayTracingFallback reason) {
        slot.pendingGeomPrePasses.clear();
        slot.pendingBlasBuilds.clear();
        slot.uniqueMeshes.clear();
        slot.frameLeases.clear();
        slot.visDescCache = {};
        slot.diDescCache = {};
        slot.indDescCache = {};
        slot.transDescCache = {};
        slot.requiredScratchBytes = 0;
        frame.rayTracing.reset();
        stats.valid = stats.aoValid = stats.shadowsValid = stats.reflectionsValid = stats.giValid = false;
        stats.restirDiValid = stats.transparentReflectionsValid = false;
        stats.fallback = reason;
        p.rayTracingStatistics = stats;
        return true;
    };

    const auto processDraw = [&](const D3D12MeshDraw& draw, bool fromShadowCasters) -> bool {
        if (!draw.mesh || !draw.mesh->vertices || !draw.mesh->indices
            || draw.alphaMode == flare::MaterialAlphaMode::Blend)
        {
            if (fromShadowCasters) ++unsupportedCasters;
            else ++stats.unsupportedDraws;
            return true;
        }
        const auto& mesh = *draw.mesh;
        const UINT stride = mesh.vertexView.StrideInBytes;
        const bool isCompressed = draw.compressedVertices || stride == 16u;
        const bool isSkinned = !draw.skinPalette.empty() && draw.skinJointCount > 0;
        const UINT vertCount = stride > 0 ? (mesh.vertexView.SizeInBytes / stride) : 0;
        if ((isCompressed && (isSkinned || stride != 16u))
            || (isSkinned && (stride != sizeof(rhi::SkinnedVertex) || !draw.instances.empty()
                || draw.skinJointOffset + std::size_t(draw.skinJointCount) * 48u > draw.skinPalette.size()))
            || (!isCompressed && !isSkinned && stride != sizeof(rhi::Vertex) && stride != sizeof(rhi::SkinnedVertex))
            || vertCount < 3 || mesh.indexCount < 3 || (mesh.indexCount % 3) != 0)
        {
            if (fromShadowCasters) ++unsupportedCasters;
            else ++stats.unsupportedDraws;
            return true;
        }
        const void* skinTag = isSkinned ? static_cast<const void*>(draw.skinPalette.data() + draw.skinJointOffset) : nullptr;
        if (fromShadowCasters && draw.instances.empty()
            && emittedInstances.contains(makeDedupeKey(mesh, draw.world, skinTag)))
        {
            return true;
        }

        ID3D12Resource* activeBlas = nullptr;
        ID3D12Resource* activeVb = mesh.vertices.Get();
        UINT64 activeVbLoc = mesh.vertexView.BufferLocation;
        UINT activeVbBytes = mesh.vertexView.SizeInBytes;
        UINT activeStride = stride;

        if (isSkinned)
        {
            const std::byte* palBytes = draw.skinPalette.data() + draw.skinJointOffset;
            const std::size_t palSize = std::size_t(draw.skinJointCount) * 48u;
            FrameSkinnedPaletteKey fKey{
                mesh.vertices.Get(), mesh.vertexView.BufferLocation,
                mesh.indices.Get(), mesh.indexView.BufferLocation,
                mesh.indexCount, palBytes, draw.skinJointCount};
            if (auto foundF = frameSkinnedMap.find(fKey); foundF != frameSkinnedMap.end())
            {
                activeBlas = foundF->second.blas;
                activeVb = foundF->second.skinnedVb;
                activeVbLoc = activeVb->GetGPUVirtualAddress();
                activeVbBytes = foundF->second.skinnedVbBytes;
                activeStride = sizeof(rhi::Vertex);
                ++stats.blasCacheHits;
            }
            else
            {
                if (slot.pendingGeomPrePasses.size() >= MaxGeomPrePasses)
                {
                    if (fromShadowCasters) ++unsupportedCasters;
                    else ++stats.unsupportedDraws;
                    return true;
                }
                BlasKey occBase{
                    mesh.vertices.Get(), mesh.vertexView.BufferLocation, mesh.vertexView.SizeInBytes, stride,
                    mesh.indices.Get(), mesh.indexView.BufferLocation, mesh.indexView.SizeInBytes,
                    mesh.indexView.Format, mesh.indexCount};
                const UINT occurrence = skinnedOccurrences[occBase]++;
                DynamicSkinnedBlasKey dynKey{
                    mesh.vertices.Get(), mesh.vertexView.BufferLocation, mesh.vertexView.SizeInBytes,
                    mesh.indices.Get(), mesh.indexView.BufferLocation, mesh.indexView.SizeInBytes,
                    mesh.indexView.Format, mesh.indexCount, occurrence};
                auto& dynEntry = sys.skinnedBlasCache[dynKey];
                dynEntry.lastUsedSubmission = p.submittedFrames + 1;
                dynEntry.lastFenceValue = p.nextFenceValue;
                dynEntry.vbKeepAlive = mesh.vertices;
                dynEntry.ibKeepAlive = mesh.indices;

                const UINT64 decodedBytes = UINT64(vertCount) * sizeof(rhi::Vertex);
                if (!EnsureRawUavBuffer(p, decodedBytes, dynEntry.skinnedVb[slotIdx], dynEntry.vbBytes[slotIdx],
                    "RT.SkinnedVB", sys.retiringResources, p.nextFenceValue, text))
                {
                    return false;
                }

                D3D12UploadSlice palSlice{};
                bool foundPal = false;
                for (const auto& up : uploadedPalettes)
                {
                    if (up.first == palBytes && up.second.first == palSize)
                    {
                        palSlice = up.second.second;
                        foundPal = true;
                        break;
                    }
                }
                if (!foundPal)
                {
                    if (!CheckGraphicsResult(frame.uploads.Allocate(palSize, 16, palSlice),
                        text, "D3D12.UploadCapacityExceeded"))
                    {
                        return false;
                    }
                    std::memcpy(palSlice.cpu, palBytes, palSize);
                    uploadedPalettes.push_back({palBytes, {palSize, palSlice}});
                }

                const UINT64 srcBase = mesh.vertices->GetGPUVirtualAddress();
                PendingGeomPrePass pre{};
                pre.isSkinned = true;
                pre.srcVb = mesh.vertices.Get();
                pre.srcFirstWord = mesh.vertexView.BufferLocation >= srcBase
                    ? (mesh.vertexView.BufferLocation - srcBase) / 4u : 0u;
                pre.srcWords = mesh.vertexView.SizeInBytes / 4u;
                pre.paletteSlice = palSlice;
                pre.paletteFirstWord = static_cast<UINT>(palSlice.offset / 4ull);
                pre.paletteWords = static_cast<UINT>(palSize / 4u);
                pre.jointCount = draw.skinJointCount;
                pre.dstVb = dynEntry.skinnedVb[slotIdx].Get();
                pre.dstWords = static_cast<UINT>(decodedBytes / 4ull);
                pre.vertCount = vertCount;
                slot.pendingGeomPrePasses.push_back(pre);

                D3D12_RAYTRACING_GEOMETRY_DESC geom{};
                geom.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
                geom.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
                geom.Triangles.Transform3x4 = 0;
                geom.Triangles.IndexFormat = mesh.indexView.Format;
                geom.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
                geom.Triangles.IndexCount = mesh.indexCount;
                geom.Triangles.VertexCount = vertCount;
                geom.Triangles.IndexBuffer = mesh.indexView.BufferLocation;
                geom.Triangles.VertexBuffer = {dynEntry.skinnedVb[slotIdx]->GetGPUVirtualAddress(), sizeof(rhi::Vertex)};

                D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
                inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
                inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD
                    | D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
                inputs.NumDescs = 1;
                inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
                inputs.pGeometryDescs = &geom;

                D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO prebuild{};
                sys.device5->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &prebuild);
                if (prebuild.ResultDataMaxSizeInBytes == 0)
                {
                    if (fromShadowCasters) ++unsupportedCasters;
                    else ++stats.unsupportedDraws;
                    return true;
                }

                const UINT64 prevCap = dynEntry.blasBytes[slotIdx];
                if (!EnsureAsBuffer(p, prebuild.ResultDataMaxSizeInBytes, dynEntry.blas[slotIdx], dynEntry.blasBytes[slotIdx],
                    "RT.DynamicSkinnedBLAS", sys.retiringResources, p.nextFenceValue, text))
                {
                    return false;
                }
                if (dynEntry.blasBytes[slotIdx] != prevCap)
                    dynEntry.built[slotIdx] = false;

                const bool doUpdate = dynEntry.built[slotIdx];
                const UINT64 reqScratch = (std::max)(prebuild.ScratchDataSizeInBytes, prebuild.UpdateScratchDataSizeInBytes);
                const UINT64 alignedScratch = AlignUp((std::max)(UINT64{256}, reqScratch),
                    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
                slot.pendingBlasBuilds.push_back({
                    dynEntry.blas[slotIdx].Get(), dynEntry.skinnedVb[slotIdx].Get(), mesh.indices.Get(),
                    &dynEntry.built[slotIdx], true, doUpdate, geom, scratchCursor, alignedScratch});
                scratchCursor += alignedScratch;
                if (doUpdate) ++stats.blasCacheHits;
                else ++stats.blasBuilds;

                activeBlas = dynEntry.blas[slotIdx].Get();
                activeVb = dynEntry.skinnedVb[slotIdx].Get();
                activeVbLoc = activeVb->GetGPUVirtualAddress();
                activeVbBytes = static_cast<UINT>(decodedBytes);
                activeStride = sizeof(rhi::Vertex);
                slot.frameLeases.push_back(dynEntry.blas[slotIdx]);
                slot.frameLeases.push_back(dynEntry.skinnedVb[slotIdx]);
                frameSkinnedMap.emplace(fKey, FrameSkinnedPrepared{activeBlas, activeVb, activeVbBytes});
            }
        }
        else
        {
            BlasKey key{
                mesh.vertices.Get(), mesh.vertexView.BufferLocation, mesh.vertexView.SizeInBytes, stride,
                mesh.indices.Get(), mesh.indexView.BufferLocation, mesh.indexView.SizeInBytes,
                mesh.indexView.Format, mesh.indexCount};

            auto [blasIt, inserted] = sys.blasCache.try_emplace(key);
            auto& blasEntry = blasIt->second;
            blasEntry.lastUsedSubmission = p.submittedFrames + 1;
            blasEntry.lastFenceValue = p.nextFenceValue;

            if (isCompressed)
            {
                const UINT64 decodedBytes = UINT64(vertCount) * sizeof(rhi::Vertex);
                if (!blasEntry.decodedVb)
                {
                    if (slot.pendingGeomPrePasses.size() >= MaxGeomPrePasses)
                    {
                        if (fromShadowCasters) ++unsupportedCasters;
                        else ++stats.unsupportedDraws;
                        return true;
                    }
                    if (!EnsureRawUavBuffer(p, decodedBytes, blasEntry.decodedVb, blasEntry.decodedVbBytes,
                        "RT.DecodedCompressedVB", sys.retiringResources, p.nextFenceValue, text))
                    {
                        sys.blasCache.erase(blasIt);
                        return false;
                    }
                    blasEntry.built = false;
                }
                activeVb = blasEntry.decodedVb.Get();
                activeVbLoc = activeVb->GetGPUVirtualAddress();
                activeVbBytes = static_cast<UINT>(decodedBytes);
                activeStride = sizeof(rhi::Vertex);
            }

            if ((inserted || !blasEntry.blas || !blasEntry.built) && (!blasEntry.blas || !queuedBlas.contains(blasEntry.blas.Get())))
            {
                if (isCompressed)
                {
                    if (slot.pendingGeomPrePasses.size() >= MaxGeomPrePasses)
                    {
                        if (fromShadowCasters) ++unsupportedCasters;
                        else ++stats.unsupportedDraws;
                        return true;
                    }
                    const UINT64 srcBase = mesh.vertices->GetGPUVirtualAddress();
                    PendingGeomPrePass pre{};
                    pre.isSkinned = false;
                    pre.srcVb = mesh.vertices.Get();
                    pre.srcFirstWord = mesh.vertexView.BufferLocation >= srcBase
                        ? (mesh.vertexView.BufferLocation - srcBase) / 4u : 0u;
                    pre.srcWords = mesh.vertexView.SizeInBytes / 4u;
                    pre.dstVb = blasEntry.decodedVb.Get();
                    pre.dstWords = activeVbBytes / 4u;
                    pre.vertCount = vertCount;
                    slot.pendingGeomPrePasses.push_back(pre);
                }

                D3D12_RAYTRACING_GEOMETRY_DESC geom{};
                geom.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
                geom.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
                geom.Triangles.Transform3x4 = 0;
                geom.Triangles.IndexFormat = mesh.indexView.Format;
                geom.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
                geom.Triangles.IndexCount = mesh.indexCount;
                geom.Triangles.VertexCount = vertCount;
                geom.Triangles.IndexBuffer = mesh.indexView.BufferLocation;
                geom.Triangles.VertexBuffer = {activeVbLoc, activeStride};

                D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
                inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
                inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
                inputs.NumDescs = 1;
                inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
                inputs.pGeometryDescs = &geom;

                D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO prebuild{};
                sys.device5->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &prebuild);
                if (prebuild.ResultDataMaxSizeInBytes == 0)
                {
                    sys.blasCache.erase(blasIt);
                    if (fromShadowCasters) ++unsupportedCasters;
                    else ++stats.unsupportedDraws;
                    return true;
                }

                if (!EnsureAsBuffer(p, prebuild.ResultDataMaxSizeInBytes, blasEntry.blas, blasEntry.bytes,
                    "RT.BLAS", sys.retiringResources, p.nextFenceValue, text))
                {
                    sys.blasCache.erase(blasIt);
                    return false;
                }
                blasEntry.vbKeepAlive = mesh.vertices;
                blasEntry.ibKeepAlive = mesh.indices;
                blasEntry.built = false;

                const UINT64 alignedScratch = AlignUp((std::max)(UINT64{256}, prebuild.ScratchDataSizeInBytes),
                    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
                slot.pendingBlasBuilds.push_back({
                    blasEntry.blas.Get(), activeVb, mesh.indices.Get(),
                    &blasEntry.built, false, false, geom, scratchCursor, alignedScratch});
                queuedBlas.insert(blasEntry.blas.Get());
                scratchCursor += alignedScratch;
                ++stats.blasBuilds;
            }
            else
            {
                ++stats.blasCacheHits;
            }

            activeBlas = blasEntry.blas.Get();
            slot.frameLeases.push_back(blasEntry.blas);
            if (blasEntry.decodedVb) slot.frameLeases.push_back(blasEntry.decodedVb);
        }

        slot.frameLeases.push_back(mesh.vertices);
        slot.frameLeases.push_back(mesh.indices);
        if (mesh.texture) slot.frameLeases.push_back(mesh.texture);
        if (mesh.pbrTextures[1].resource) slot.frameLeases.push_back(mesh.pbrTextures[1].resource);

        const D3D12_CPU_DESCRIPTOR_HANDLE albedoSrv = mesh.textureViews
            ? mesh.textureViews->Cpu(draw.textureIsData ? 1 : 0)
            : D3D12_CPU_DESCRIPTOR_HANDLE{};
        const D3D12_CPU_DESCRIPTOR_HANDLE mrSrv = (mesh.pbrTextures[1].resource && mesh.pbrTextures[1].views)
            ? mesh.pbrTextures[1].views->Cpu(1)
            : D3D12_CPU_DESCRIPTOR_HANDLE{};
        const MeshSurfaceKey surfKey{
            activeVb, activeVbLoc, activeVbBytes,
            mesh.indices.Get(), mesh.indexView.BufferLocation, mesh.indexCount, mesh.indexView.Format,
            mesh.texture.Get(), albedoSrv.ptr,
            mesh.pbrTextures[1].resource.Get(), mrSrv.ptr};

        UINT meshSlot = 0xFFFFFFFFu;
        if (auto foundSlot = meshToSlot.find(surfKey); foundSlot != meshToSlot.end())
        {
            meshSlot = foundSlot->second;
        }
        else if (slot.uniqueMeshes.size() < MaxUniqueRtMeshes && (activeVbBytes % 4u) == 0u)
        {
            meshSlot = static_cast<UINT>(slot.uniqueMeshes.size());
            meshToSlot.emplace(surfKey, meshSlot);
            UniqueMeshBinding binding{};
            binding.vb = activeVb;
            binding.ib = mesh.indices.Get();
            binding.albedoTex = mesh.texture.Get();
            binding.albedoSrv = albedoSrv;
            binding.mrTex = mesh.pbrTextures[1].resource.Get();
            binding.mrSrv = mrSrv;
            const UINT64 vbBase = activeVb->GetGPUVirtualAddress();
            const UINT64 ibBase = mesh.indices->GetGPUVirtualAddress();
            const UINT ibStride = mesh.indexView.Format == DXGI_FORMAT_R16_UINT ? 2u : 4u;
            binding.vbFirstWord = activeVbLoc >= vbBase ? (activeVbLoc - vbBase) / 4u : 0u;
            binding.vbWords = activeVbBytes / 4u;
            binding.ibFirstIndex = mesh.indexView.BufferLocation >= ibBase
                ? (mesh.indexView.BufferLocation - ibBase) / ibStride : 0u;
            binding.indexCount = mesh.indexCount;
            binding.indexFormat = mesh.indexView.Format;
            slot.uniqueMeshes.push_back(binding);
        }

        const UINT texMask = ((meshSlot < MaxUniqueRtMeshes && albedoSrv.ptr != 0) ? 1u : 0u)
            | ((meshSlot < MaxUniqueRtMeshes && mrSrv.ptr != 0) ? 2u : 0u);
        const bool isAlphaMask = (draw.alphaMode == flare::MaterialAlphaMode::Mask);
        const float cutoffValue = isAlphaMask ? std::max(0.f, draw.alphaCutoff) : -1.f;
        const bool isShadowCaster = fromShadowCasters || draw.castsShadow;
        if (isShadowCaster)
        {
            const bool overflowedMaskTex = isAlphaMask && albedoSrv.ptr != 0 && meshSlot >= MaxUniqueRtMeshes;
            const bool userProceduralSurface = draw.pipeline && draw.pipeline->prepared && draw.pipeline->prepared->program
                && draw.pipeline->prepared->program->source.materialLayoutVersion == rhi::UserSurfaceMaterialLayoutVersion;
            if (overflowedMaskTex || userProceduralSurface)
                ++unsupportedCasters;
        }

        const auto appendInstance = [&](const flare::Mat4& world, flare::Vec4 tint, float metallic,
                                        float roughness, bool unlit, bool doubleSided) {
            const auto dedupeKey = makeDedupeKey(mesh, world, skinTag);
            if (emittedInstances.contains(dedupeKey)) return;
            if (tlasInstances.size() >= MaxRtInstances || !flare::IsFinite(world))
            {
                if (fromShadowCasters) ++unsupportedCasters;
                else ++stats.unsupportedDraws;
                return;
            }
            flare::Vec3 nRow0{}, nRow1{}, nRow2{};
            const bool isAffine = (world(3, 0) == 0.f && world(3, 1) == 0.f && world(3, 2) == 0.f && world(3, 3) == 1.f);
            if (isAffine)
            {
                const NormalMatrixKey nKey{{
                    dedupeKey.worldBits[0], dedupeKey.worldBits[1], dedupeKey.worldBits[2],
                    dedupeKey.worldBits[4], dedupeKey.worldBits[5], dedupeKey.worldBits[6],
                    dedupeKey.worldBits[8], dedupeKey.worldBits[9], dedupeKey.worldBits[10]}};
                auto nIt = sys.normalMatrixCache.find(nKey);
                if (nIt == sys.normalMatrixCache.end())
                {
                    if (sys.normalMatrixCache.size() >= 8192u)
                        sys.normalMatrixCache.clear();
                    NormalMatrixEntry entry{};
                    flare::Mat4 rotScale = world;
                    rotScale(0, 3) = rotScale(1, 3) = rotScale(2, 3) = 0.f;
                    if (const auto invRotScale = flare::Inverse(rotScale); invRotScale && flare::IsFinite(*invRotScale))
                    {
                        const flare::Mat4 normalMat = flare::Transpose(*invRotScale);
                        entry.invertible = true;
                        entry.row0 = {normalMat(0, 0), normalMat(0, 1), normalMat(0, 2)};
                        entry.row1 = {normalMat(1, 0), normalMat(1, 1), normalMat(1, 2)};
                        entry.row2 = {normalMat(2, 0), normalMat(2, 1), normalMat(2, 2)};
                    }
                    nIt = sys.normalMatrixCache.emplace(nKey, entry).first;
                }
                if (!nIt->second.invertible)
                {
                    if (fromShadowCasters) ++unsupportedCasters;
                    else ++stats.unsupportedDraws;
                    return;
                }
                nRow0 = nIt->second.row0;
                nRow1 = nIt->second.row1;
                nRow2 = nIt->second.row2;
            }
            else
            {
                const auto invWorld = flare::Inverse(world);
                if (!invWorld || !flare::IsFinite(*invWorld))
                {
                    if (fromShadowCasters) ++unsupportedCasters;
                    else ++stats.unsupportedDraws;
                    return;
                }
                const flare::Mat4 normalMat = flare::Transpose(*invWorld);
                nRow0 = {normalMat(0, 0), normalMat(0, 1), normalMat(0, 2)};
                nRow1 = {normalMat(1, 0), normalMat(1, 1), normalMat(1, 2)};
                nRow2 = {normalMat(2, 0), normalMat(2, 1), normalMat(2, 2)};
            }
            emittedInstances.insert(dedupeKey);

            const UINT instIndex = static_cast<UINT>(tlasInstances.size());
            D3D12_RAYTRACING_INSTANCE_DESC desc{};
            for (UINT r = 0; r < 3; ++r)
                for (UINT c = 0; c < 4; ++c)
                    desc.Transform[r][c] = world(r, c);
            desc.InstanceID = instIndex;
            desc.InstanceMask = isShadowCaster ? 0x03u : 0x01u;
            desc.InstanceContributionToHitGroupIndex = 0;
            desc.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE
                | (isAlphaMask ? D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_NON_OPAQUE
                               : D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_OPAQUE);
            desc.AccelerationStructure = activeBlas->GetGPUVirtualAddress();
            tlasInstances.push_back(desc);

            D3D12RayTracingInstanceData surf{};
            surf.worldRow0 = {world(0, 0), world(0, 1), world(0, 2), world(0, 3)};
            surf.worldRow1 = {world(1, 0), world(1, 1), world(1, 2), world(1, 3)};
            surf.worldRow2 = {world(2, 0), world(2, 1), world(2, 2), world(2, 3)};
            surf.normalRow0 = {nRow0.x, nRow0.y, nRow0.z, cutoffValue};
            surf.normalRow1 = {nRow1.x, nRow1.y, nRow1.z, 0.f};
            surf.normalRow2 = {nRow2.x, nRow2.y, nRow2.z, 0.f};
            surf.baseColor = tint;
            surf.materialParams = {
                std::clamp(metallic, 0.f, 1.f),
                std::clamp(roughness, 0.045f, 1.f),
                unlit ? 1.f : 0.f,
                doubleSided ? 1.f : 0.f};
            surf.meshMeta = {meshSlot, activeStride, mesh.indexCount, texMask};
            surfaceInstances.push_back(surf);
        };

        if (draw.instances.empty())
        {
            appendInstance(draw.world, draw.tint, draw.pbr.metallic, draw.pbr.roughness,
                           draw.unlit, draw.pbr.doubleSided);
        }
        else
        {
            for (const auto& inst : draw.instances)
                appendInstance(inst.world, inst.tint, inst.metallic, inst.roughness, inst.unlit, inst.doubleSided);
        }
        return true;
    };

    for (std::size_t drawIdx = 0; drawIdx < opaqueCount; ++drawIdx)
    {
        if (!processDraw(content.meshes[drawIdx], false))
            return failToRaster(rhi::RayTracingFallback::ResourceFailure);
    }
    for (const auto& shadowDraw : content.shadowMeshes)
    {
        if (!processDraw(shadowDraw, true))
            return failToRaster(rhi::RayTracingFallback::ResourceFailure);
    }

    if (tlasInstances.empty())
    {
        return failToRaster(rhi::RayTracingFallback::EmptyAccelerationStructure);
    }

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS tlasInputs{};
    tlasInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    tlasInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
    tlasInputs.NumDescs = static_cast<UINT>(tlasInstances.size());
    tlasInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;

    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO tlasPrebuild{};
    sys.device5->GetRaytracingAccelerationStructurePrebuildInfo(&tlasInputs, &tlasPrebuild);
    if (tlasPrebuild.ResultDataMaxSizeInBytes == 0
        || !EnsureAsBuffer(p, tlasPrebuild.ResultDataMaxSizeInBytes, slot.tlas, slot.tlasCapacity,
            "RT.TLAS", sys.retiringResources, p.nextFenceValue, text))
    {
        return failToRaster(rhi::RayTracingFallback::ResourceFailure);
    }

    const UINT64 tlasScratch = AlignUp((std::max)(UINT64{256}, tlasPrebuild.ScratchDataSizeInBytes),
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
    slot.tlasScratchOffset = 0;
    slot.requiredScratchBytes = (std::max)(scratchCursor, tlasScratch);
    if (!EnsureScratchBuffer(p, slot.requiredScratchBytes, sys.scratchBuffer, sys.scratchCapacity,
        sys.retiringResources, p.nextFenceValue, text))
    {
        return failToRaster(rhi::RayTracingFallback::ResourceFailure);
    }

    const UINT baseSceneW = (sceneWidth > 0 && sceneWidth <= width) ? sceneWidth : width;
    const UINT baseSceneH = (sceneHeight > 0 && sceneHeight <= height) ? sceneHeight : height;
    const UINT halfTargetW = (std::max)(1u, (baseSceneW + 1u) / 2u);
    const UINT halfTargetH = (std::max)(1u, (baseSceneH + 1u) / 2u);
    bool forceFullVis = false;
#if defined(FLARE_ENABLE_RT_DATASET_CAPTURE)
    if (gDatasetCapture && gDatasetCapture->forceFullResVisibility)
        forceFullVis = true;
#endif
    // 升级 ①：全基础分辨率 1-spp 可见性 + R32_UINT 位压缩历史/几何 + R8G8_UNORM 输出（显存直降 41%，零棋盘格/半分辨率阴影模糊）。
    const UINT visTargetW = forceFullVis ? width : baseSceneW;
    const UINT visTargetH = forceFullVis ? height : baseSceneH;
    const UINT visRawTargetW = visTargetW;
    if (!EnsureRayTracingTargets(p, *device.Get(), width, height, visTargetW, visTargetH, visRawTargetW, halfTargetW, halfTargetH, sys.targets, text))
    {
        return failToRaster(rhi::RayTracingFallback::ResourceFailure);
    }

    const bool transReflActive = reflActive && lighting.shading.enabled
        && frame.depthNormals->hasTransparentPipelines && (opaqueCount < content.meshes.size());
    if (!SyncRayTracingExtraTargets(p, *device.Get(), *sys.targets, restirDiActive, transReflActive,
            sys.retiringResources, p.nextFenceValue, text))
    {
        return failToRaster(rhi::RayTracingFallback::ResourceFailure);
    }

    if (!slot.descriptors)
    {
        D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heapDesc.NumDescriptors = TotalHeapDescriptors;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (!CheckGraphicsResult(device->CreateDescriptorHeap(&heapDesc,
            IID_PPV_ARGS(slot.descriptors.GetAddressOf())), text, "D3D12.DescriptorCapacityExceeded"))
        {
            return failToRaster(rhi::RayTracingFallback::ResourceFailure);
        }
        slot.descriptorIncrement = device->GetDescriptorHandleIncrementSize(
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        slot.prevUniqueMeshCount = 0;

        // 预初始化全部 512x4 网格描述符槽与几何预处理默认空槽，避免逐帧重写未用空描述符。
        const auto hStart = slot.descriptors->GetCPUDescriptorHandleForHeapStart();
        auto cpuInit = [&](UINT idx) {
            D3D12_CPU_DESCRIPTOR_HANDLE h = hStart;
            h.ptr += SIZE_T(idx) * slot.descriptorIncrement;
            return h;
        };
        D3D12_SHADER_RESOURCE_VIEW_DESC nullRawSrv{};
        nullRawSrv.Format = DXGI_FORMAT_R32_TYPELESS;
        nullRawSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        nullRawSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        nullRawSrv.Buffer.NumElements = 1;
        nullRawSrv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;

        D3D12_SHADER_RESOURCE_VIEW_DESC nullIbSrv{};
        nullIbSrv.Format = DXGI_FORMAT_R32_UINT;
        nullIbSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        nullIbSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        nullIbSrv.Buffer.NumElements = 1;

        D3D12_SHADER_RESOURCE_VIEW_DESC nullTex{};
        nullTex.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        nullTex.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        nullTex.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        nullTex.Texture2D.MipLevels = 1;

        for (UINT i = 0; i < MaxUniqueRtMeshes; ++i)
        {
            device->CreateShaderResourceView(nullptr, &nullRawSrv, cpuInit(i));
            device->CreateShaderResourceView(nullptr, &nullIbSrv, cpuInit(MaxUniqueRtMeshes + i));
            device->CreateShaderResourceView(nullptr, &nullTex, cpuInit(MaxUniqueRtMeshes * 2 + i));
            device->CreateShaderResourceView(nullptr, &nullTex, cpuInit(MaxUniqueRtMeshes * 3 + i));
        }

        D3D12_UNORDERED_ACCESS_VIEW_DESC nullRawUav{};
        nullRawUav.Format = DXGI_FORMAT_R32_TYPELESS;
        nullRawUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        nullRawUav.Buffer.NumElements = 1;
        nullRawUav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device->CreateShaderResourceView(nullptr, &nullRawSrv, cpuInit(GeomTableBase + 0));
        device->CreateShaderResourceView(nullptr, &nullRawSrv, cpuInit(GeomTableBase + 1));
        device->CreateUnorderedAccessView(nullptr, nullptr, &nullRawUav, cpuInit(GeomTableBase + 2));

        // 预初始化几何预处理专用的独立空描述符表 (Pass 19)，避免动态蒙皮逐帧覆写 Pass 0 缓存表。
        const UINT geomDummyBase = MeshTableCount + 19u * PassStride;
        D3D12_SHADER_RESOURCE_VIEW_DESC nullSrvF32{};
        nullSrvF32.Format = DXGI_FORMAT_R32_FLOAT;
        nullSrvF32.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        nullSrvF32.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        nullSrvF32.Texture2D.MipLevels = 1;
        D3D12_SHADER_RESOURCE_VIEW_DESC nullSrvRg16 = nullSrvF32;
        nullSrvRg16.Format = DXGI_FORMAT_R16G16_FLOAT;
        D3D12_SHADER_RESOURCE_VIEW_DESC nullSrvRgba16 = nullSrvF32;
        nullSrvRgba16.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        D3D12_SHADER_RESOURCE_VIEW_DESC nullCube{};
        nullCube.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        nullCube.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        nullCube.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        nullCube.TextureCube.MipLevels = 1;
        D3D12_SHADER_RESOURCE_VIEW_DESC nullLights{};
        nullLights.Format = DXGI_FORMAT_UNKNOWN;
        nullLights.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        nullLights.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        nullLights.Buffer.StructureByteStride = sizeof(rhi::RtPolymorphicLight);
        nullLights.Buffer.NumElements = 1;
        device->CreateShaderResourceView(nullptr, &nullSrvF32, cpuInit(geomDummyBase + 0));
        device->CreateShaderResourceView(nullptr, &nullSrvRg16, cpuInit(geomDummyBase + 1));
        device->CreateShaderResourceView(nullptr, &nullTex, cpuInit(geomDummyBase + 2));
        device->CreateShaderResourceView(nullptr, &nullSrvRgba16, cpuInit(geomDummyBase + 3));
        device->CreateShaderResourceView(nullptr, &nullCube, cpuInit(geomDummyBase + 4));
        device->CreateShaderResourceView(nullptr, &nullSrvRg16, cpuInit(geomDummyBase + 5));
        device->CreateShaderResourceView(nullptr, &nullSrvRg16, cpuInit(geomDummyBase + 15));
        device->CreateShaderResourceView(nullptr, &nullLights, cpuInit(geomDummyBase + 16));
        D3D12_SHADER_RESOURCE_VIEW_DESC nullSrvU = nullSrvF32;
        nullSrvU.Format = DXGI_FORMAT_R32_UINT;
        D3D12_SHADER_RESOURCE_VIEW_DESC nullSrvU2 = nullSrvF32;
        nullSrvU2.Format = DXGI_FORMAT_R32G32_UINT;
        for (UINT s = 6; s < 10; ++s) device->CreateShaderResourceView(nullptr, &nullSrvRgba16, cpuInit(geomDummyBase + s));
        for (UINT s = 10; s < 12; ++s) device->CreateShaderResourceView(nullptr, &nullSrvRg16, cpuInit(geomDummyBase + s));
        device->CreateShaderResourceView(nullptr, &nullSrvRgba16, cpuInit(geomDummyBase + 12));
        device->CreateShaderResourceView(nullptr, &nullSrvU, cpuInit(geomDummyBase + 13));
        device->CreateShaderResourceView(nullptr, &nullSrvU, cpuInit(geomDummyBase + 14));
        device->CreateShaderResourceView(nullptr, &nullSrvU2, cpuInit(geomDummyBase + 17));
        D3D12_UNORDERED_ACCESS_VIEW_DESC nullUav4{};
        nullUav4.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        nullUav4.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        for (UINT u = 0; u < 3; ++u) device->CreateUnorderedAccessView(nullptr, nullptr, &nullUav4, cpuInit(geomDummyBase + PassSrvCount + u));
        D3D12_UNORDERED_ACCESS_VIEW_DESC nullUav2{};
        nullUav2.Format = DXGI_FORMAT_R16G16_FLOAT;
        nullUav2.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView(nullptr, nullptr, &nullUav2, cpuInit(geomDummyBase + PassSrvCount + 3));
        device->CreateUnorderedAccessView(nullptr, nullptr, &nullRawUav, cpuInit(geomDummyBase + PassSrvCount + 4));
        D3D12_UNORDERED_ACCESS_VIEW_DESC nullUavU{};
        nullUavU.Format = DXGI_FORMAT_R32_UINT;
        nullUavU.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView(nullptr, nullptr, &nullUavU, cpuInit(geomDummyBase + PassSrvCount + 5));
        device->CreateUnorderedAccessView(nullptr, nullptr, &nullUavU, cpuInit(geomDummyBase + PassSrvCount + 6));
        D3D12_UNORDERED_ACCESS_VIEW_DESC nullUavU2{};
        nullUavU2.Format = DXGI_FORMAT_R32G32_UINT;
        nullUavU2.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView(nullptr, nullptr, &nullUavU2, cpuInit(geomDummyBase + PassSrvCount + 7));
        slot.visDescCache = {};
        slot.diDescCache = {};
        slot.indDescCache = {};
        slot.transDescCache = {};
    }

    auto candidate = std::make_shared<D3D12RayTracingFrame>();
    candidate->targets = sys.targets;
    candidate->transDsvLease = sys.targets->transDsv;
    candidate->transRtvLease = sys.targets->transRtv;
    candidate->transGraphicsSrvLease = sys.targets->transGraphicsSrv;
    candidate->directGraphicsSrvsLease = sys.targets->directGraphicsSrvs;
    candidate->slotIndex = slotIdx;
    candidate->instanceCount = static_cast<UINT>(tlasInstances.size());
    candidate->uniqueMeshCount = static_cast<UINT>(slot.uniqueMeshes.size());
    candidate->allShadowCastersTraced = (stats.unsupportedDraws == 0 && unsupportedCasters == 0);
    candidate->polymorphicLightCount = static_cast<UINT>((std::min)(polyLights.size(), std::size_t{4096}));

    if (candidate->polymorphicLightCount > 0)
    {
        const UINT64 polyBytes = UINT64(candidate->polymorphicLightCount) * sizeof(rhi::RtPolymorphicLight);
        if (!CheckGraphicsResult(frame.uploads.Allocate(polyBytes, sizeof(rhi::RtPolymorphicLight),
                candidate->polymorphicLightsUpload), text, "D3D12.UploadCapacityExceeded"))
        {
            return failToRaster(rhi::RayTracingFallback::ResourceFailure);
        }
        std::memcpy(candidate->polymorphicLightsUpload.cpu, polyLights.data(), polyBytes);
    }

    const UINT64 tlasDescBytes = tlasInstances.size() * sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
    const UINT64 surfDataBytes = surfaceInstances.size() * sizeof(D3D12RayTracingInstanceData);
    if (!CheckGraphicsResult(frame.uploads.Allocate(tlasDescBytes,
            D3D12_RAYTRACING_INSTANCE_DESCS_BYTE_ALIGNMENT, candidate->tlasInstancesUpload),
            text, "D3D12.UploadCapacityExceeded")
        || !CheckGraphicsResult(frame.uploads.Allocate(surfDataBytes, 16, candidate->surfaceInstancesUpload),
            text, "D3D12.UploadCapacityExceeded")
        || !CheckGraphicsResult(frame.uploads.Allocate(sizeof(D3D12RayTracingConstants), 256, candidate->constants),
            text, "D3D12.UploadCapacityExceeded"))
    {
        return failToRaster(rhi::RayTracingFallback::ResourceFailure);
    }
    std::memcpy(candidate->tlasInstancesUpload.cpu, tlasInstances.data(), tlasDescBytes);
    std::memcpy(candidate->surfaceInstancesUpload.cpu, surfaceInstances.data(), surfDataBytes);

    const auto invView = flare::Inverse(rt.view);
    const auto invProj = flare::Inverse(rt.clipFromView);
    if (!invView || !invProj)
        return failToRaster(rhi::RayTracingFallback::ResourceFailure);

    const UINT visW = sys.targets->visWidth;
    const UINT visH = sys.targets->visHeight;
    const UINT halfW = sys.targets->halfWidth;
    const UINT halfH = sys.targets->halfHeight;

    const bool baseHistoryOk = rt.historyValid && flare::IsFinite(rt.previousClipFromWorld);
    const bool visHistoryValid = baseHistoryOk && (aoActive || shadowsActive)
        && sys.targets->visFrames > 0
        && sys.targets->visLastSubmission == p.submittedFrames
        && sys.targets->visSceneToken == rt.sceneToken;
    const bool indirectHistoryValid = baseHistoryOk && (reflActive || giActive)
        && sys.targets->indirectFrames > 0
        && sys.targets->indirectLastSubmission == p.submittedFrames
        && sys.targets->indirectSceneToken == rt.sceneToken;
    const bool currRawDiMode = (rt.denoiser == rhi::RayTracingDenoiser::Raw);
    if (sys.targets->diLastRawMode != currRawDiMode)
    {
        sys.targets->diFrames = 0;
        sys.targets->diLastRawMode = currRawDiMode;
    }
    const bool restirDiHistoryValid = baseHistoryOk && restirDiActive
        && !currRawDiMode
        && sys.targets->diFrames > 0
        && sys.targets->diLastSubmission == p.submittedFrames
        && sys.targets->diSceneToken == rt.sceneToken;
    const UINT historyMask = (visHistoryValid ? 1u : 0u)
        | (indirectHistoryValid ? 2u : 0u)
        | (restirDiHistoryValid ? 4u : 0u);
    if (sys.targets->indirectSceneToken != rt.sceneToken)
        sys.targets->radianceCacheNeedsClear = true;

    std::uint32_t captureFlags = 0u;
#if defined(FLARE_ENABLE_RT_DATASET_CAPTURE)
    if (gDatasetCapture)
    {
        if (gDatasetCapture->lockSubpixelPhase)
            captureFlags |= 1u | ((gDatasetCapture->lockedPhase & 3u) << 2u);
        if (gDatasetCapture->disableCacheWrite)
            captureFlags |= 2u;
    }
#endif
    const std::uint32_t packedExtraY = (captureFlags & 0xFFFFu)
        | ((candidate->polymorphicLightCount & 0xFFFFu) << 16u);

    D3D12RayTracingConstants cb{};
    cb.viewFromWorld = rt.view;
    cb.clipFromView = rt.clipFromView;
    cb.viewFromClip = *invProj;
    cb.worldFromView = *invView;
    cb.previousClipFromWorld = baseHistoryOk ? rt.previousClipFromWorld : flare::Mat4::Identity();
    cb.viewport = {float(width), float(height), 1.f / float(width), 1.f / float(height)};
    cb.halfViewport = {float(halfW), float(halfH), 1.f / float(halfW), 1.f / float(halfH)};
    cb.visViewport = {float(visW), float(visH), 1.f / float(visW), 1.f / float(visH)};
    const flare::Vec3 sunDir = flare::Normalize(lighting.directionToLight);
    cb.sunDirection = {sunDir.x, sunDir.y, sunDir.z, lighting.directionalEnabled ? 1.f : 0.f};
    cb.sunRadiance = {lighting.directionalRadiance.x, lighting.directionalRadiance.y,
                      lighting.directionalRadiance.z, rt.sunAngularRadius};

    float envIntensity = 0.f, envCos = 1.f, envSin = 0.f, envMaxMip = 0.f;
    if (content.environment && content.environmentTextures[1] && content.environmentTextures[2])
    {
        envIntensity = content.environment->intensity;
        envCos = std::cos(content.environment->yaw);
        envSin = std::sin(content.environment->yaw);
        envMaxMip = float((std::max)(UINT{1}, static_cast<UINT>(content.environmentTextures[1]->resource->GetDesc().MipLevels)) - 1u);
    }
    cb.skyZenith = {lighting.skySettings.zenithColor.x, lighting.skySettings.zenithColor.y,
                    lighting.skySettings.zenithColor.z, envIntensity};
    cb.skyHorizon = {lighting.skySettings.horizonColor.x, lighting.skySettings.horizonColor.y,
                     lighting.skySettings.horizonColor.z, envCos};
    cb.skyGround = {lighting.skySettings.groundColor.x, lighting.skySettings.groundColor.y,
                    lighting.skySettings.groundColor.z, envSin};
    cb.strengths = {rt.shadowStrength, rt.aoStrength, rt.reflectionStrength, rt.giStrength};
    cb.tracingParams = {rt.aoRadius, rt.maxDistance, rt.normalBias, rt.maxRoughness};

    UINT fallbackMode = 0u;
    if (frame.ambientOcclusion && frame.ambientOcclusion->statistics.valid)
    {
        if (!aoActive && frame.ambientOcclusion->statistics.aoValid) fallbackMode |= 1u;
        if (!shadowsActive && frame.ambientOcclusion->statistics.contactValid) fallbackMode |= 2u;
    }

    cb.temporalParams = {rt.historyBlendWeight, float(historyMask), envMaxMip, float(fallbackMode)};
    const std::uint32_t ptCount = (std::min)(lighting.pointCount, 8u);
    cb.flags = {rt.frameIndex, shadowsActive ? 1u : 0u, aoActive ? 1u : 0u, ptCount};
    const std::uint32_t localCount = static_cast<std::uint32_t>((std::min)(lighting.localLights.size(), std::size_t{8}));
    cb.indirectFlags = {reflActive ? 1u : 0u, giActive ? 1u : 0u, candidate->instanceCount, localCount};
    cb.extraFlags = {
        static_cast<std::uint32_t>(rt.denoiser),
        packedExtraY,
        sys.targets->visScale,
        static_cast<std::uint32_t>(p.submittedFrames & 0xFFFFFFFFull)};

    for (std::uint32_t i = 0; i < ptCount; ++i)
    {
        const auto& pt = lighting.points[i];
        cb.pointPosRange[i] = {pt.position.x, pt.position.y, pt.position.z, pt.range};
        cb.pointRadiance[i] = {pt.radiance.x, pt.radiance.y, pt.radiance.z, 0.f};
    }
    for (std::uint32_t i = 0; i < localCount; ++i)
    {
        const auto& loc = lighting.localLights[i];
        cb.localPosRange[i] = {loc.position.x, loc.position.y, loc.position.z, loc.range};
        cb.localRadiance[i] = {loc.radiance.x, loc.radiance.y, loc.radiance.z, loc.spot ? 1.f : 0.f};
        cb.localDirection[i] = {loc.direction.x, loc.direction.y, loc.direction.z, loc.innerCos};
        cb.localCone[i] = {loc.outerCos, 0.f, 0.f, 0.f};
    }
    std::memcpy(candidate->constants.cpu, &cb, sizeof(cb));

    candidate->valid = true;
    candidate->aoValid = aoActive || ((fallbackMode & 1u) != 0u);
    candidate->shadowsValid = shadowsActive || ((fallbackMode & 2u) != 0u);
    candidate->visibilityValid = aoActive || shadowsActive;
    candidate->restirDiValid = restirDiActive;
    candidate->restirDiHistoryValid = restirDiHistoryValid;
    candidate->directOutSlot = sys.targets->diHistoryIndex & 1u;
    if (restirDiActive && sys.targets->diReservoir)
    {
        sys.targets->directDiffuse = sys.targets->diDiffHistory[candidate->directOutSlot];
        sys.targets->directSpecular = sys.targets->diSpecHistory[candidate->directOutSlot];
    }
    candidate->transparentReflectionsValid = transReflActive;
    candidate->reflectionsValid = reflActive;
    candidate->giValid = giActive;
    candidate->indirectValid = reflActive || giActive;

    UINT64 totalBlasBytes = 0;
    for (const auto& [_, entry] : sys.blasCache) totalBlasBytes += entry.bytes + entry.decodedVbBytes;
    for (const auto& [_, dyn] : sys.skinnedBlasCache)
    {
        for (std::size_t s = 0; s < D3D12Presentation::frameCount; ++s)
            totalBlasBytes += dyn.blasBytes[s] + dyn.vbBytes[s];
    }
    stats.valid = true;
    stats.aoValid = aoActive;
    stats.shadowsValid = shadowsActive;
    stats.reflectionsValid = reflActive;
    stats.giValid = giActive;
    stats.restirDiValid = restirDiActive;
    stats.transparentReflectionsValid = transReflActive;
    stats.blasCount = static_cast<std::uint32_t>(sys.blasCache.size() + sys.skinnedBlasCache.size());
    stats.tlasInstances = candidate->instanceCount;
    stats.uniqueMeshes = candidate->uniqueMeshCount;
    stats.polymorphicLights = candidate->polymorphicLightCount;
    stats.accelerationBytes = totalBlasBytes + slot.tlasCapacity;
    stats.scratchBytes = sys.scratchCapacity;
    const bool neuralRequested = (rt.denoiser == rhi::RayTracingDenoiser::Neural)
        && (candidate->indirectValid || candidate->visibilityValid);
    bool neuralActive = false;
    if (neuralRequested)
    {
        if (PrepareD3D12RayTracingNeural(p, sys.neural, *sys.targets, text))
            neuralActive = candidate->indirectValid || HasD3D12RayTracingNeuralVisibility(sys.neural);
    }
    else
    {
        ReleaseD3D12RayTracingNeural(*sys.targets);
    }
    candidate->neuralLease = sys.targets->neural;

    bool captureNeedsVisSvgf = false;
    bool captureNeedsIndSvgf = false;
#if defined(FLARE_ENABLE_RT_DATASET_CAPTURE)
    if (gDatasetCapture && gDatasetCapture->captureVisibility && !gDatasetCapture->captureRawOnly)
        captureNeedsVisSvgf = true;
    if (gDatasetCapture && gDatasetCapture->captureIndirect && !gDatasetCapture->captureRawOnly)
        captureNeedsIndSvgf = true;
#endif
    const bool needVisSvgf = captureNeedsVisSvgf
        || (candidate->visibilityValid && !(neuralActive && HasD3D12RayTracingNeuralVisibility(sys.neural)));
    const bool needIndSvgf = captureNeedsIndSvgf
        || (candidate->indirectValid && (rt.denoiser != rhi::RayTracingDenoiser::Raw) && !neuralActive);
    if (!SyncRayTracingSvgfScratch(p, *sys.targets, needVisSvgf, needIndSvgf, sys.retiringResources, p.nextFenceValue, text))
        return failToRaster(rhi::RayTracingFallback::ResourceFailure);

    stats.denoiserBytes = sys.targets->allocatedBytes;
    stats.neuralRequested = neuralRequested;
    stats.neuralActive = neuralActive;
    stats.traceVisMs = sys.lastTraceVisMs;
    stats.denoiseVisMs = sys.lastDenoiseVisMs;
    stats.traceIndirectMs = sys.lastTraceIndirectMs;
    stats.denoiseIndirectMs = sys.lastDenoiseIndirectMs;
    stats.compositeMs = sys.lastCompositeMs;
    stats.restirDiMs = sys.lastRestirDiMs;
    stats.transReflMs = sys.lastTransReflMs;

    candidate->statistics = stats;
    p.rayTracingStatistics = stats;
    frame.rayTracing = std::move(candidate);
    return true;
}

namespace
{
CommonSceneDescKey MakeCommonSceneDescKey(const D3D12Presentation& p,
    const D3D12FrameContent& content,
    const D3D12DepthNormalTarget& depthTarget, const D3D12RayTracingTargets& targets,
    const ID3D12Resource* sourceHdr) noexcept
{
    CommonSceneDescKey k{};
    k.targetsSerial = targets.targetsSerial;
    k.depthSerial = TrackedResourceSerial(p, depthTarget.depth.Get());
    k.depthSrvPtr = depthTarget.views ? depthTarget.views->Cpu(0).ptr : 0;
    k.normalSerial = TrackedResourceSerial(p, depthTarget.normal.Get());
    k.normalSrvPtr = depthTarget.views ? depthTarget.views->Cpu(1).ptr : 0;
    k.materialSerial = TrackedResourceSerial(p, depthTarget.material.Get());
    k.materialSrvPtr = (depthTarget.material && depthTarget.views) ? depthTarget.views->Cpu(2).ptr : 0;
    k.velocitySerial = TrackedResourceSerial(p, depthTarget.velocity.Get());
    k.velocitySrvPtr = (depthTarget.velocity && depthTarget.velocityView) ? depthTarget.velocityView->Cpu(0).ptr : 0;
    if (content.environment && content.environmentTextures[1] && content.environmentTextures[2])
    {
        k.envCubeSerial = TrackedResourceSerial(p, content.environmentTextures[1]->resource.Get());
        k.envCubeSrvPtr = content.environmentTextures[1]->views ? content.environmentTextures[1]->views->Cpu(1).ptr : 0;
        k.envCubeMip = content.environmentTextures[1]->mostDetailedMip;
        k.envBrdfSerial = TrackedResourceSerial(p, content.environmentTextures[2]->resource.Get());
        k.envBrdfSrvPtr = content.environmentTextures[2]->views ? content.environmentTextures[2]->views->Cpu(1).ptr : 0;
        k.envBrdfMip = content.environmentTextures[2]->mostDetailedMip;
    }
    k.sourceHdrSerial = TrackedResourceSerial(p, sourceHdr);
    return k;
}

void WritePassLightsSrv(ID3D12Device& device, const D3D12RayTracingFrame& rtFrame,
    D3D12_CPU_DESCRIPTOR_HANDLE lightSlotCpu)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC lightSrv{};
    lightSrv.Format = DXGI_FORMAT_UNKNOWN;
    lightSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    lightSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    lightSrv.Buffer.StructureByteStride = sizeof(rhi::RtPolymorphicLight);
    if (rtFrame.polymorphicLightCount > 0 && rtFrame.polymorphicLightsUpload.resource)
    {
        lightSrv.Buffer.FirstElement = rtFrame.polymorphicLightsUpload.offset / sizeof(rhi::RtPolymorphicLight);
        lightSrv.Buffer.NumElements = rtFrame.polymorphicLightCount;
        device.CreateShaderResourceView(rtFrame.polymorphicLightsUpload.resource, &lightSrv, lightSlotCpu);
    }
    else
    {
        lightSrv.Buffer.NumElements = 1;
        device.CreateShaderResourceView(nullptr, &lightSrv, lightSlotCpu);
    }
}

void WriteCommonSceneSrvs(ID3D12Device& device, const D3D12FrameContent& content,
    const D3D12DepthNormalTarget& depthTarget, ID3D12Resource* sourceHdr,
    D3D12_CPU_DESCRIPTOR_HANDLE passCpuBase, UINT increment)
{
    auto cpuAt = [&](UINT offset) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = passCpuBase;
        h.ptr += SIZE_T(offset) * increment;
        return h;
    };
    auto srv2d = [&](UINT offset, ID3D12Resource* res, DXGI_FORMAT fmt) {
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = fmt;
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Texture2D.MipLevels = 1;
        device.CreateShaderResourceView(res, &d, cpuAt(offset));
    };

    // t2=depth, t3=normal, t4=material, t5=sourceHdr, t6=envCube, t7=envBrdf
    device.CopyDescriptorsSimple(1, cpuAt(0), depthTarget.views->Cpu(0), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    device.CopyDescriptorsSimple(1, cpuAt(1), depthTarget.views->Cpu(1), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (depthTarget.material)
        device.CopyDescriptorsSimple(1, cpuAt(2), depthTarget.views->Cpu(2), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    else
        srv2d(2, nullptr, DXGI_FORMAT_R8G8B8A8_UNORM);

    srv2d(3, sourceHdr, DXGI_FORMAT_R16G16B16A16_FLOAT);

    if (content.environment && content.environmentTextures[1] && content.environmentTextures[2])
    {
        device.CopyDescriptorsSimple(1, cpuAt(4), content.environmentTextures[1]->views->Cpu(1),
                                     D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        device.CopyDescriptorsSimple(1, cpuAt(5), content.environmentTextures[2]->views->Cpu(1),
                                     D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    else
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC cubeNull{};
        cubeNull.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        cubeNull.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        cubeNull.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        cubeNull.TextureCube.MipLevels = 1;
        device.CreateShaderResourceView(nullptr, &cubeNull, cpuAt(4));
        srv2d(5, nullptr, DXGI_FORMAT_R16G16_FLOAT);
    }
    if (depthTarget.velocity && depthTarget.velocityView)
        device.CopyDescriptorsSimple(1, cpuAt(15), depthTarget.velocityView->Cpu(0), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    else
        srv2d(15, nullptr, DXGI_FORMAT_R16G16_FLOAT);

    // t18: 默认绑定安全空 StructuredBuffer<RTPolymorphicLight>，绝不在非灯光 Pass 中残留跨帧 Upload 页指针；
    // 真正读取 rtLights 的 5 个 Pass (5, 12, 13, 16, 18) 在每帧录制时无条件覆写当帧 Upload 切片。
    D3D12_SHADER_RESOURCE_VIEW_DESC nullLightSrv{};
    nullLightSrv.Format = DXGI_FORMAT_UNKNOWN;
    nullLightSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    nullLightSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    nullLightSrv.Buffer.NumElements = 1;
    nullLightSrv.Buffer.StructureByteStride = sizeof(rhi::RtPolymorphicLight);
    device.CreateShaderResourceView(nullptr, &nullLightSrv, cpuAt(16));
}

void ClearPassExtraSlots(ID3D12Device& device, D3D12_CPU_DESCRIPTOR_HANDLE passCpuBase, UINT increment, bool includeUavs)
{
    auto cpuAt = [&](UINT offset) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = passCpuBase;
        h.ptr += SIZE_T(offset) * increment;
        return h;
    };
    D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv{};
    nullSrv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    nullSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    nullSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    nullSrv.Texture2D.MipLevels = 1;
    for (UINT i = 6; i < 10; ++i)
        device.CreateShaderResourceView(nullptr, &nullSrv, cpuAt(i));

    D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv2 = nullSrv;
    nullSrv2.Format = DXGI_FORMAT_R16G16_FLOAT;
    for (UINT i = 10; i < 12; ++i)
        device.CreateShaderResourceView(nullptr, &nullSrv2, cpuAt(i));
    device.CreateShaderResourceView(nullptr, &nullSrv, cpuAt(12)); // t14 rtInputE (RGBA16F)

    D3D12_SHADER_RESOURCE_VIEW_DESC nullSrvU = nullSrv;
    nullSrvU.Format = DXGI_FORMAT_R32_UINT;
    device.CreateShaderResourceView(nullptr, &nullSrvU, cpuAt(13)); // t15 rtInputU0 (R32_UINT)
    device.CreateShaderResourceView(nullptr, &nullSrvU, cpuAt(14)); // t16 rtInputU1 (R32_UINT)

    D3D12_SHADER_RESOURCE_VIEW_DESC nullSrvU2 = nullSrv;
    nullSrvU2.Format = DXGI_FORMAT_R32G32_UINT;
    device.CreateShaderResourceView(nullptr, &nullSrvU2, cpuAt(17)); // t19 rtReservoirIn (RG32_UINT)

    if (includeUavs)
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC nullUav4{};
        nullUav4.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        nullUav4.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        for (UINT u = 0; u < 3; ++u)
            device.CreateUnorderedAccessView(nullptr, nullptr, &nullUav4, cpuAt(PassSrvCount + u));

        D3D12_UNORDERED_ACCESS_VIEW_DESC nullUav2{};
        nullUav2.Format = DXGI_FORMAT_R16G16_FLOAT;
        nullUav2.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device.CreateUnorderedAccessView(nullptr, nullptr, &nullUav2, cpuAt(PassSrvCount + 3));

        D3D12_UNORDERED_ACCESS_VIEW_DESC nullRawBuf{};
        nullRawBuf.Format = DXGI_FORMAT_R32_TYPELESS;
        nullRawBuf.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        nullRawBuf.Buffer.NumElements = 1;
        nullRawBuf.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device.CreateUnorderedAccessView(nullptr, nullptr, &nullRawBuf, cpuAt(PassSrvCount + 4));

        D3D12_UNORDERED_ACCESS_VIEW_DESC nullUavU{};
        nullUavU.Format = DXGI_FORMAT_R32_UINT;
        nullUavU.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device.CreateUnorderedAccessView(nullptr, nullptr, &nullUavU, cpuAt(PassSrvCount + 5));
        device.CreateUnorderedAccessView(nullptr, nullptr, &nullUavU, cpuAt(PassSrvCount + 6));

        D3D12_UNORDERED_ACCESS_VIEW_DESC nullUavU2{};
        nullUavU2.Format = DXGI_FORMAT_R32G32_UINT;
        nullUavU2.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device.CreateUnorderedAccessView(nullptr, nullptr, &nullUavU2, cpuAt(PassSrvCount + 7));
    }
}

#if defined(FLARE_ENABLE_RT_DATASET_CAPTURE)
// 离线采集专用暂存读回状态（仅本地开发工具构建启用，正式发行版完全剔除）。
struct DatasetReadbackSlot
{
    ComPtr<ID3D12Resource> buffer;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 totalBytes = 0;
    UINT width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};

struct DatasetReadbackState
{
    DatasetReadbackSlot rawSpec, rawGi, rawHit;
    DatasetReadbackSlot histSpec, histGi, histHit, moments;
    DatasetReadbackSlot svgfSpec, svgfGi;
    DatasetReadbackSlot fullNormal, fullMaterial, fullVelocity;
    bool hasFullVelocity = false;
    flare::Mat4 viewFromWorld{};
    flare::Mat4 viewFromClip{};
    flare::Mat4 worldFromView{};
    flare::Mat4 previousClipFromWorld{};
    UINT fullW = 0, fullH = 0, halfW = 0, halfH = 0;
    UINT frameIndex = 0, captureFlags = 0;
    float projY = 2.1445f;
    bool hasPending = false;
    bool rawOnly = false;

    DatasetReadbackSlot visRaw, visHist, visMom, visSvgf, visFullDepth, visFullNormal;
    flare::Mat4 visViewFromWorld{};
    flare::Mat4 visViewFromClip{};
    UINT visW = 0, visH = 0, visFullW = 0, visFullH = 0, visPhase = 0;
    float visProjY = 2.1445f, visAoRadius = 2.5f;
    bool hasPendingVis = false;
    bool visRawOnly = false;
} gDatasetReadback;

float Float11ToFloat(std::uint32_t bits) noexcept
{
    const std::uint32_t e = (bits >> 6) & 0x1Fu;
    const std::uint32_t m = bits & 0x3Fu;
    std::uint32_t fbits = 0;
    if (e == 0)
    {
        if (m != 0)
        {
            std::uint32_t mant = m;
            std::uint32_t exp = 127u - 14u;
            while ((mant & 0x40u) == 0) { mant <<= 1; --exp; }
            fbits = (exp << 23) | ((mant & 0x3Fu) << 17);
        }
    }
    else if (e == 31) fbits = 0x7F800000u | (m << 17);
    else fbits = ((e + (127u - 15u)) << 23) | (m << 17);
    float out = 0.f;
    std::memcpy(&out, &fbits, sizeof(out));
    return std::isfinite(out) ? out : 0.f;
}

float Float10ToFloat(std::uint32_t bits) noexcept
{
    const std::uint32_t e = (bits >> 5) & 0x1Fu;
    const std::uint32_t m = bits & 0x1Fu;
    std::uint32_t fbits = 0;
    if (e == 0)
    {
        if (m != 0)
        {
            std::uint32_t mant = m;
            std::uint32_t exp = 127u - 14u;
            while ((mant & 0x20u) == 0) { mant <<= 1; --exp; }
            fbits = (exp << 23) | ((mant & 0x1Fu) << 18);
        }
    }
    else if (e == 31) fbits = 0x7F800000u | (m << 18);
    else fbits = ((e + (127u - 15u)) << 23) | (m << 18);
    float out = 0.f;
    std::memcpy(&out, &fbits, sizeof(out));
    return std::isfinite(out) ? out : 0.f;
}

bool MapReadbackR11G11B10(const DatasetReadbackSlot& slot, std::vector<float>& outRgb4)
{
    if (!slot.buffer) return false;
    void* mapped = nullptr;
    const D3D12_RANGE range{0, static_cast<SIZE_T>(slot.totalBytes)};
    if (FAILED(slot.buffer->Map(0, &range, &mapped)) || !mapped) return false;
    outRgb4.resize(std::size_t(slot.width) * slot.height * 4u);
    const auto* base = static_cast<const std::uint8_t*>(mapped);
    for (UINT y = 0; y < slot.height; ++y)
    {
        const auto* row = reinterpret_cast<const std::uint32_t*>(base + std::size_t(y) * slot.footprint.Footprint.RowPitch);
        for (UINT x = 0; x < slot.width; ++x)
        {
            const std::uint32_t p = row[x];
            const std::size_t dst = (std::size_t(y) * slot.width + x) * 4u;
            outRgb4[dst + 0] = Float11ToFloat(p & 0x7FFu);
            outRgb4[dst + 1] = Float11ToFloat((p >> 11) & 0x7FFu);
            outRgb4[dst + 2] = Float10ToFloat((p >> 22) & 0x3FFu);
            outRgb4[dst + 3] = 0.f;
        }
    }
    const D3D12_RANGE noWrite{0, 0};
    slot.buffer->Unmap(0, &noWrite);
    return true;
}

bool MapReadbackFloat32(const DatasetReadbackSlot& slot, std::vector<float>& out)
{
    if (!slot.buffer) return false;
    void* mapped = nullptr;
    const D3D12_RANGE range{0, static_cast<SIZE_T>(slot.totalBytes)};
    if (FAILED(slot.buffer->Map(0, &range, &mapped)) || !mapped) return false;
    out.resize(std::size_t(slot.width) * slot.height);
    const auto* base = static_cast<const std::uint8_t*>(mapped);
    for (UINT y = 0; y < slot.height; ++y)
    {
        const auto* row = reinterpret_cast<const float*>(base + std::size_t(y) * slot.footprint.Footprint.RowPitch);
        std::memcpy(out.data() + std::size_t(y) * slot.width, row, std::size_t(slot.width) * sizeof(float));
    }
    const D3D12_RANGE noWrite{0, 0};
    slot.buffer->Unmap(0, &noWrite);
    return true;
}

float HalfToFloat(std::uint16_t h) noexcept
{
    const std::uint32_t s = (std::uint32_t(h) & 0x8000u) << 16;
    const std::uint32_t e = (std::uint32_t(h) >> 10) & 0x1Fu;
    const std::uint32_t m = std::uint32_t(h) & 0x03FFu;
    std::uint32_t bits = 0;
    if (e == 0)
    {
        if (m == 0) bits = s;
        else
        {
            std::uint32_t mant = m;
            std::uint32_t exp = 127u - 14u;
            while ((mant & 0x0400u) == 0) { mant <<= 1; --exp; }
            bits = s | (exp << 23) | ((mant & 0x03FFu) << 13);
        }
    }
    else if (e == 31)
    {
        bits = s | 0x7F800000u | (m << 13);
    }
    else
    {
        bits = s | ((e + (127u - 15u)) << 23) | (m << 13);
    }
    float out = 0.f;
    std::memcpy(&out, &bits, sizeof(out));
    return std::isfinite(out) ? out : 0.f;
}

bool RecordTextureReadback(ID3D12Device& device, ID3D12GraphicsCommandList& cmd,
    D3D12StateRecording& states, ID3D12Resource& src, DatasetReadbackSlot& slot,
    const Localization& text)
{
    auto desc = src.GetDesc();
    if (desc.Format == DXGI_FORMAT_R32_TYPELESS)
        desc.Format = DXGI_FORMAT_R32_FLOAT;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT numRows = 0;
    UINT64 rowBytes = 0, totalBytes = 0;
    device.GetCopyableFootprints(&desc, 0, 1, 0, &fp, &numRows, &rowBytes, &totalBytes);
    if (!slot.buffer || slot.totalBytes < totalBytes || slot.width != UINT(desc.Width)
        || slot.height != desc.Height || slot.format != desc.Format)
    {
        slot.buffer.Reset();
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        hp.CreationNodeMask = hp.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = totalBytes;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc = {1, 0};
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device.CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(slot.buffer.GetAddressOf()))))
        {
            return false;
        }
        slot.totalBytes = totalBytes;
        slot.width = UINT(desc.Width);
        slot.height = desc.Height;
        slot.format = desc.Format;
    }
    slot.footprint = fp;
    if (!CheckGraphicsResult(states.Use(cmd, src, D3D12_RESOURCE_STATE_COPY_SOURCE, "RT.DatasetCopy"),
        text, "D3D12.StateTrackingFailed"))
    {
        return false;
    }
    D3D12_TEXTURE_COPY_LOCATION dstLoc{};
    dstLoc.pResource = slot.buffer.Get();
    dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dstLoc.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION srcLoc{};
    srcLoc.pResource = &src;
    srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    cmd.CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
    return true;
}

bool MapReadbackUnorm8(const DatasetReadbackSlot& slot, UINT channels, std::vector<float>& out)
{
    if (!slot.buffer) return false;
    void* mapped = nullptr;
    const D3D12_RANGE range{0, static_cast<SIZE_T>(slot.totalBytes)};
    if (FAILED(slot.buffer->Map(0, &range, &mapped)) || !mapped) return false;
    out.resize(std::size_t(slot.width) * slot.height * channels);
    const auto* base = static_cast<const std::uint8_t*>(mapped);
    for (UINT y = 0; y < slot.height; ++y)
    {
        const auto* row = base + std::size_t(y) * slot.footprint.Footprint.RowPitch;
        for (UINT x = 0; x < slot.width; ++x)
        {
            const std::size_t dstIdx = (std::size_t(y) * slot.width + x) * channels;
            for (UINT c = 0; c < channels; ++c)
                out[dstIdx + c] = float(row[std::size_t(x) * channels + c]) * (1.f / 255.f);
        }
    }
    const D3D12_RANGE noWrite{0, 0};
    slot.buffer->Unmap(0, &noWrite);
    return true;
}

bool MapReadbackUint32(const DatasetReadbackSlot& slot, std::vector<std::uint32_t>& out)
{
    if (!slot.buffer) return false;
    void* mapped = nullptr;
    const D3D12_RANGE range{0, static_cast<SIZE_T>(slot.totalBytes)};
    if (FAILED(slot.buffer->Map(0, &range, &mapped)) || !mapped) return false;
    out.resize(std::size_t(slot.width) * slot.height);
    const auto* base = static_cast<const std::uint8_t*>(mapped);
    for (UINT y = 0; y < slot.height; ++y)
    {
        const auto* row = reinterpret_cast<const std::uint32_t*>(base + std::size_t(y) * slot.footprint.Footprint.RowPitch);
        std::memcpy(out.data() + std::size_t(y) * slot.width, row, std::size_t(slot.width) * sizeof(std::uint32_t));
    }
    const D3D12_RANGE noWrite{0, 0};
    slot.buffer->Unmap(0, &noWrite);
    return true;
}

bool MapReadbackHalf(const DatasetReadbackSlot& slot, UINT channels, std::vector<float>& out)
{
    if (!slot.buffer) return false;
    void* mapped = nullptr;
    const D3D12_RANGE range{0, static_cast<SIZE_T>(slot.totalBytes)};
    if (FAILED(slot.buffer->Map(0, &range, &mapped)) || !mapped) return false;
    out.resize(std::size_t(slot.width) * slot.height * channels);
    const auto* base = static_cast<const std::uint8_t*>(mapped);
    for (UINT y = 0; y < slot.height; ++y)
    {
        const auto* row = reinterpret_cast<const std::uint16_t*>(base + std::size_t(y) * slot.footprint.Footprint.RowPitch);
        for (UINT x = 0; x < slot.width; ++x)
        {
            const std::size_t dstIdx = (std::size_t(y) * slot.width + x) * channels;
            for (UINT c = 0; c < channels; ++c)
                out[dstIdx + c] = HalfToFloat(row[std::size_t(x) * channels + c]);
        }
    }
    const D3D12_RANGE noWrite{0, 0};
    slot.buffer->Unmap(0, &noWrite);
    return true;
}
#endif
} // namespace

#if defined(FLARE_ENABLE_RT_DATASET_CAPTURE)
void SetD3D12RayTracingDatasetCapture(D3D12RayTracingDatasetCapture* capture) noexcept
{
    gDatasetCapture = capture;
    if (!capture)
    {
        gDatasetReadback = {};
    }
}

bool FlushD3D12RayTracingDatasetCapture()
{
    if (!gDatasetCapture || (!gDatasetReadback.hasPending && !gDatasetReadback.hasPendingVis)) return false;
    auto& cap = *gDatasetCapture;
    bool anyOk = true;

    if (gDatasetReadback.hasPendingVis)
    {
        const UINT vw = gDatasetReadback.visW;
        const UINT vh = gDatasetReadback.visH;
        const std::size_t vCount = std::size_t(vw) * vh;
        cap.visWidth = vw;
        cap.visHeight = vh;
        cap.visPhase = gDatasetReadback.visPhase;
        cap.visProjY = gDatasetReadback.visProjY;
        cap.visAoRadius = gDatasetReadback.visAoRadius;

        std::vector<float> vRaw4;
        const bool rawOk = (gDatasetReadback.visRaw.format == DXGI_FORMAT_R8G8B8A8_UNORM)
            ? MapReadbackUnorm8(gDatasetReadback.visRaw, 4, vRaw4)
            : MapReadbackHalf(gDatasetReadback.visRaw, 4, vRaw4);
        if (!rawOk)
        {
            gDatasetReadback.hasPendingVis = false;
            return false;
        }
        const std::size_t rawCount = std::size_t(gDatasetReadback.visRaw.width) * gDatasetReadback.visRaw.height;
        cap.visRawAo.resize(rawCount);
        cap.visRawSh.resize(rawCount);
        for (std::size_t i = 0; i < rawCount; ++i)
        {
            cap.visRawAo[i] = vRaw4[i * 4 + 0];
            cap.visRawSh[i] = vRaw4[i * 4 + 1];
        }

        if (!gDatasetReadback.visRawOnly)
        {
            std::vector<std::uint32_t> vHistU, vMomU;
            std::vector<float> vSvgf2, vFullD, vFullN2;
            const bool svgfOk = (gDatasetReadback.visSvgf.format == DXGI_FORMAT_R8G8_UNORM)
                ? MapReadbackUnorm8(gDatasetReadback.visSvgf, 2, vSvgf2)
                : MapReadbackHalf(gDatasetReadback.visSvgf, 2, vSvgf2);
            if (!MapReadbackUint32(gDatasetReadback.visHist, vHistU)
                || !MapReadbackUint32(gDatasetReadback.visMom, vMomU)
                || !svgfOk
                || !MapReadbackFloat32(gDatasetReadback.visFullDepth, vFullD)
                || !MapReadbackHalf(gDatasetReadback.visFullNormal, 2, vFullN2))
            {
                gDatasetReadback.hasPendingVis = false;
                return false;
            }
            const UINT fw = gDatasetReadback.visFullW;
            const UINT fh = gDatasetReadback.visFullH;
            const std::size_t fCount = std::size_t(fw) * fh;
            cap.visFullWidth = fw;
            cap.visFullHeight = fh;
            cap.visHist4.resize(4 * vCount);
            cap.visMom4.resize(4 * vCount);
            cap.visSvgfAo.resize(fCount);
            cap.visSvgfSh.resize(fCount);
            cap.visFullZn3.resize(3 * fCount);

            std::vector<float> vHist4(vCount * 4u, 0.f);
            std::vector<float> vMom4(vCount * 4u, 0.f);
            for (std::size_t i = 0; i < vCount; ++i)
            {
                const std::uint32_t hu = vHistU[i];
                const std::uint32_t gu = vMomU[i];
                const float ao = float(hu & 511u) * (1.f / 511.f);
                const float sh = float((hu >> 9) & 511u) * (1.f / 511.f);
                const float sv = float((hu >> 18) & 31u) * (1.f / 31.f);
                const float sp = float((hu >> 23) & 31u) * (1.f / 31.f);
                const float hLen = float((hu >> 28) & 15u);
                const std::uint16_t z16 = static_cast<std::uint16_t>(gu & 0xFFFFu);
                const float z = (z16 == 0u) ? -1.f : HalfToFloat(z16);
                const float ox = float((gu >> 16) & 255u) * (2.f / 255.f) - 1.f;
                const float oy = float((gu >> 24) & 255u) * (2.f / 255.f) - 1.f;

                vHist4[i * 4 + 0] = ao;
                vHist4[i * 4 + 1] = sh;
                vHist4[i * 4 + 2] = z;
                vHist4[i * 4 + 3] = hLen;
                vMom4[i * 4 + 0] = sv * sv;
                vMom4[i * 4 + 1] = sp * sp;
                vMom4[i * 4 + 2] = ox;
                vMom4[i * 4 + 3] = oy;

                for (int c = 0; c < 4; ++c)
                {
                    cap.visHist4[std::size_t(c) * vCount + i] = vHist4[i * 4 + c];
                    cap.visMom4[std::size_t(c) * vCount + i] = vMom4[i * 4 + c];
                }
            }
            const auto& vfc = gDatasetReadback.visViewFromClip;
            for (UINT fy = 0; fy < fh; ++fy)
            {
                for (UINT fx = 0; fx < fw; ++fx)
                {
                    const std::size_t fi = std::size_t(fy) * fw + fx;
                    cap.visSvgfAo[fi] = vSvgf2[fi * 2 + 0];
                    cap.visSvgfSh[fi] = vSvgf2[fi * 2 + 1];
                    const float d = vFullD[fi];
                    float zFull = -1.f;
                    if (d < 1.f)
                    {
                        const float u = (float(fx) + 0.5f) / float(fw);
                        const float v = (float(fy) + 0.5f) / float(fh);
                        const float cx = u * 2.f - 1.f;
                        const float cy = 1.f - v * 2.f;
                        const float vz = vfc(2, 0) * cx + vfc(2, 1) * cy + vfc(2, 2) * d + vfc(2, 3);
                        const float vw4 = vfc(3, 0) * cx + vfc(3, 1) * cy + vfc(3, 2) * d + vfc(3, 3);
                        if (std::abs(vw4) > 1e-8f)
                            zFull = (std::max)(1e-4f, -(vz / vw4));
                    }
                    cap.visFullZn3[0 * fCount + fi] = zFull;
                    cap.visFullZn3[1 * fCount + fi] = vFullN2[fi * 2 + 0];
                    cap.visFullZn3[2 * fCount + fi] = vFullN2[fi * 2 + 1];
                }
            }

            // 按与 RayTracingNeural.hlsl GatherVisQuarter8 完全一致的动态步长有效汇聚生成 x8_quarter
            const UINT halfRefW = (fw > vw) ? vw : (std::max)(1u, (vw + 1u) / 2u);
            const UINT halfRefH = (fh > vh) ? vh : (std::max)(1u, (vh + 1u) / 2u);
            const UINT qw = (((halfRefW + 1u) / 2u) + 1u) & ~1u;
            const UINT qh = (((halfRefH + 1u) / 2u) + 1u) & ~1u;
            const int gStep = (std::max)(1, int(std::lround(double(vw) / double(qw))));
            const std::size_t qCount = std::size_t(qw) * qh;
            cap.visQuarterW = qw;
            cap.visQuarterH = qh;
            cap.visX8Quarter.assign(8 * qCount, 0.f);

            const auto& vfw = gDatasetReadback.visViewFromWorld;
            for (UINT qy = 0; qy < qh; ++qy)
            {
                for (UINT qx = 0; qx < qw; ++qx)
                {
                    float aoSum = 0.f, shSum = 0.f, stdSum = 0.f, penMax = 0.f, lenSum = 0.f, wCnt = 0.f;
                    float nxSum = 0.f, nySum = 0.f, nzSum = 0.f;
                    for (int oy = 0; oy < gStep; ++oy)
                    {
                        for (int ox = 0; ox < gStep; ++ox)
                        {
                            const UINT vx = (std::min)(qx * UINT(gStep) + UINT(ox), vw - 1u);
                            const UINT vy = (std::min)(qy * UINT(gStep) + UINT(oy), vh - 1u);
                            const std::size_t vi = std::size_t(vy) * vw + vx;
                            if (vHist4[vi * 4 + 2] <= 0.f) continue;
                            aoSum += vHist4[vi * 4 + 0];
                            shSum += vHist4[vi * 4 + 1];
                            stdSum += std::sqrt((std::max)(0.f, vMom4[vi * 4 + 0]));
                            penMax = (std::max)(penMax, vMom4[vi * 4 + 1]);
                            lenSum += vHist4[vi * 4 + 3];
                            float nx = vMom4[vi * 4 + 2], ny = vMom4[vi * 4 + 3];
                            float nz = 1.f - std::abs(nx) - std::abs(ny);
                            if (nz < 0.f)
                            {
                                const float oxn = (1.f - std::abs(ny)) * (nx < 0.f ? -1.f : 1.f);
                                const float oyn = (1.f - std::abs(nx)) * (ny < 0.f ? -1.f : 1.f);
                                nx = oxn; ny = oyn;
                            }
                            const float nLen = std::sqrt(nx * nx + ny * ny + nz * nz);
                            if (nLen > 1e-6f) { nx /= nLen; ny /= nLen; nz /= nLen; }
                            else { nx = 0.f; ny = 1.f; nz = 0.f; }
                            nxSum += nx; nySum += ny; nzSum += nz;
                            wCnt += 1.f;
                        }
                    }
                    if (wCnt < 0.5f) continue;
                    const float invC = 1.f / wCnt;
                    const float sLen = std::sqrt(nxSum * nxSum + nySum * nySum + nzSum * nzSum);
                    float wnX = 0.f, wnY = 1.f, wnZ = 0.f;
                    if (sLen > 1e-6f) { wnX = nxSum / sLen; wnY = nySum / sLen; wnZ = nzSum / sLen; }
                    float vnx = vfw(0, 0) * wnX + vfw(0, 1) * wnY + vfw(0, 2) * wnZ;
                    float vny = vfw(1, 0) * wnX + vfw(1, 1) * wnY + vfw(1, 2) * wnZ;
                    float vnz = vfw(2, 0) * wnX + vfw(2, 1) * wnY + vfw(2, 2) * wnZ;
                    const float vnLen = std::sqrt(vnx * vnx + vny * vny + vnz * vnz);
                    if (vnLen > 1e-6f) { vnx /= vnLen; vny /= vnLen; vnz /= vnLen; }
                    else { vnx = 0.f; vny = 0.f; vnz = 1.f; }

                    const std::size_t qi = std::size_t(qy) * qw + qx;
                    cap.visX8Quarter[0 * qCount + qi] = std::clamp(aoSum * invC, 0.f, 1.f);
                    cap.visX8Quarter[1 * qCount + qi] = std::clamp(shSum * invC, 0.f, 1.f);
                    cap.visX8Quarter[2 * qCount + qi] = std::clamp(stdSum * invC, 0.f, 1.f);
                    cap.visX8Quarter[3 * qCount + qi] = std::clamp(penMax, 0.f, 1.f);
                    cap.visX8Quarter[4 * qCount + qi] = vnx;
                    cap.visX8Quarter[5 * qCount + qi] = vny;
                    cap.visX8Quarter[6 * qCount + qi] = vnz;
                    cap.visX8Quarter[7 * qCount + qi] = std::clamp((lenSum * invC) / 15.f, 0.f, 1.f);
                }
            }
        }
        gDatasetReadback.hasPendingVis = false;
    }

    if (!gDatasetReadback.hasPending) return anyOk;
    const UINT hw = gDatasetReadback.halfW;
    const UINT hh = gDatasetReadback.halfH;
    const std::size_t count = std::size_t(hw) * hh;
    cap.halfWidth = hw;
    cap.halfHeight = hh;
    cap.projY = gDatasetReadback.projY;

    std::vector<float> rSpec4, rGi4;
    if (!MapReadbackHalf(gDatasetReadback.rawSpec, 4, rSpec4)
        || !(gDatasetReadback.rawGi.format == DXGI_FORMAT_R11G11B10_FLOAT
             ? MapReadbackR11G11B10(gDatasetReadback.rawGi, rGi4)
             : MapReadbackHalf(gDatasetReadback.rawGi, 4, rGi4)))
    {
        gDatasetReadback.hasPending = false;
        return false;
    }
    cap.rawSpec.resize(count * 3);
    cap.rawGi.resize(count * 3);
    for (std::size_t i = 0; i < count; ++i)
    {
        for (int c = 0; c < 3; ++c)
        {
            cap.rawSpec[i * 3 + c] = rSpec4[i * 4 + c];
            cap.rawGi[i * 3 + c] = rGi4[i * 4 + c];
        }
    }

    if (!gDatasetReadback.rawOnly)
    {
        std::vector<float> hSpec4, hGi4, hHit2, rHit2, mom4, sSpec4, sGi4, fNorm2, fMat4, fVel2;
        const bool momOk = (gDatasetReadback.moments.format == DXGI_FORMAT_R8G8B8A8_UNORM)
            ? MapReadbackUnorm8(gDatasetReadback.moments, 4, mom4)
            : MapReadbackHalf(gDatasetReadback.moments, 4, mom4);
        const bool matOk = (gDatasetReadback.fullMaterial.format == DXGI_FORMAT_R8G8B8A8_UNORM)
            ? MapReadbackUnorm8(gDatasetReadback.fullMaterial, 4, fMat4)
            : MapReadbackHalf(gDatasetReadback.fullMaterial, 4, fMat4);
        if (!MapReadbackHalf(gDatasetReadback.histSpec, 4, hSpec4)
            || !(gDatasetReadback.histGi.format == DXGI_FORMAT_R11G11B10_FLOAT
                 ? MapReadbackR11G11B10(gDatasetReadback.histGi, hGi4)
                 : MapReadbackHalf(gDatasetReadback.histGi, 4, hGi4))
            || !MapReadbackHalf(gDatasetReadback.histHit, 2, hHit2)
            || !MapReadbackHalf(gDatasetReadback.rawHit, 2, rHit2)
            || !momOk
            || !MapReadbackHalf(gDatasetReadback.svgfSpec, 4, sSpec4)
            || !(gDatasetReadback.svgfGi.format == DXGI_FORMAT_R11G11B10_FLOAT
                 ? MapReadbackR11G11B10(gDatasetReadback.svgfGi, sGi4)
                 : MapReadbackHalf(gDatasetReadback.svgfGi, 4, sGi4))
            || !MapReadbackHalf(gDatasetReadback.fullNormal, 2, fNorm2)
            || !matOk
            || (gDatasetReadback.hasFullVelocity && !MapReadbackHalf(gDatasetReadback.fullVelocity, 2, fVel2)))
        {
            gDatasetReadback.hasPending = false;
            return false;
        }
        cap.svgfSpec.resize(count * 3);
        cap.svgfGi.resize(count * 3);
        cap.feat16.assign(16 * count, 0.f);

        const int scaleX = (std::max)(1, int(std::lround(double(gDatasetReadback.fullW) / double(hw))));
        const int scaleY = (std::max)(1, int(std::lround(double(gDatasetReadback.fullH) / double(hh))));
        const UINT phase = ((gDatasetReadback.captureFlags & 1u) != 0u)
            ? ((gDatasetReadback.captureFlags >> 2u) & 3u)
            : (gDatasetReadback.frameIndex & 3u);
        int subX = int(phase & 1u), subY = int((phase >> 1u) & 1u);
        if (scaleX >= 4) { subX *= 2; subY *= 2; }

        const auto& vfw = gDatasetReadback.viewFromWorld;
        const auto& vfc = gDatasetReadback.viewFromClip;
        const auto& wfv = gDatasetReadback.worldFromView;
        const auto& pcw = gDatasetReadback.previousClipFromWorld;
        auto mul4 = [](const flare::Mat4& m, float x, float y, float z, float w) -> std::array<float, 4> {
            return {
                m(0, 0) * x + m(0, 1) * y + m(0, 2) * z + m(0, 3) * w,
                m(1, 0) * x + m(1, 1) * y + m(1, 2) * z + m(1, 3) * w,
                m(2, 0) * x + m(2, 1) * y + m(2, 2) * z + m(2, 3) * w,
                m(3, 0) * x + m(3, 1) * y + m(3, 2) * z + m(3, 3) * w
            };
        };
        auto signedLog = [](float x) {
            return (x < 0.f ? -1.f : 1.f) * std::log1p(std::abs(x));
        };

        for (UINT hy = 0; hy < hh; ++hy)
        {
            for (UINT hx = 0; hx < hw; ++hx)
            {
                const std::size_t idx = std::size_t(hy) * hw + hx;
                for (int c = 0; c < 3; ++c)
                {
                    cap.svgfSpec[idx * 3 + c] = sSpec4[idx * 4 + c];
                    cap.svgfGi[idx * 3 + c] = sGi4[idx * 4 + c];
                }
                const float viewDist = hSpec4[idx * 4 + 3];
                if (viewDist <= 0.f) continue;

                const int fx = (std::min)(int(hx) * scaleX + subX, int(gDatasetReadback.fullW) - 1);
                const int fy = (std::min)(int(hy) * scaleY + subY, int(gDatasetReadback.fullH) - 1);
                const std::size_t fIdx = std::size_t(fy) * gDatasetReadback.fullW + fx;

                float nx = fNorm2[fIdx * 2 + 0];
                float ny = fNorm2[fIdx * 2 + 1];
                float nz = 1.f - std::abs(nx) - std::abs(ny);
                if (nz < 0.f)
                {
                    const float ox = (1.f - std::abs(ny)) * (nx < 0.f ? -1.f : 1.f);
                    const float oy = (1.f - std::abs(nx)) * (ny < 0.f ? -1.f : 1.f);
                    nx = ox; ny = oy;
                }
                const float nLen = std::sqrt(nx * nx + ny * ny + nz * nz);
                if (nLen > 1e-6f) { nx /= nLen; ny /= nLen; nz /= nLen; }
                else { nx = 0.f; ny = 1.f; nz = 0.f; }
                float vnx = vfw(0, 0) * nx + vfw(0, 1) * ny + vfw(0, 2) * nz;
                float vny = vfw(1, 0) * nx + vfw(1, 1) * ny + vfw(1, 2) * nz;
                float vnz = vfw(2, 0) * nx + vfw(2, 1) * ny + vfw(2, 2) * nz;
                const float vnLen = std::sqrt(vnx * vnx + vny * vny + vnz * vnz);
                if (vnLen > 1e-6f) { vnx /= vnLen; vny /= vnLen; vnz /= vnLen; }

                const float matA = fMat4[fIdx * 4 + 3];
                float rough = 0.5f;
                if (gDatasetReadback.fullMaterial.format == DXGI_FORMAT_R8G8B8A8_UNORM)
                {
                    const UINT packed = static_cast<UINT>(std::lround(std::clamp(matA, 0.f, 1.f) * 255.f));
                    if (packed > 0u)
                        rough = 0.045f + float(((std::min)(packed - 1u, 247u)) % 31u) * (0.955f / 30.f);
                }
                else
                {
                    const UINT code = matA >= 0.f ? static_cast<UINT>(std::lround(matA)) : 16u;
                    rough = (std::max)(0.045f, float(code % 32u) / 31.f);
                }
                const float specHit = (std::max)(0.f, hHit2[idx * 2 + 0]);
                const float giHit = (std::max)(0.f, hHit2[idx * 2 + 1]);
                const float rawSpecHit = (std::max)(0.f, rHit2[idx * 2 + 0]);
                const float rawGiHit = (std::max)(0.f, rHit2[idx * 2 + 1]);
                const float histLen = (gDatasetReadback.moments.format == DXGI_FORMAT_R8G8B8A8_UNORM)
                    ? std::clamp(mom4[idx * 4 + 2], 0.f, 1.f)
                    : std::clamp(mom4[idx * 4 + 2] / 24.f, 0.f, 1.f);

                // c14: 与 HLSL ComputeScreenMotionSpeed 完全等价的无量纲屏幕运动速度（优先读取逐物体速度缓冲）
                float c14 = 1.f;
                bool usedObjVel = false;
                if (gDatasetReadback.hasFullVelocity && fIdx * 2 + 1 < fVel2.size())
                {
                    const float vx = fVel2[fIdx * 2 + 0];
                    const float vy = fVel2[fIdx * 2 + 1];
                    if (std::abs(vx) <= 1.5f && std::abs(vy) <= 1.5f)
                    {
                        c14 = std::clamp(std::sqrt(vx * vx + vy * vy) * 20.f, 0.f, 1.f);
                        usedObjVel = true;
                    }
                }
                if (!usedObjVel)
                {
                    const float uvX = (float(fx) + 0.5f) / float(gDatasetReadback.fullW);
                    const float uvY = (float(fy) + 0.5f) / float(gDatasetReadback.fullH);
                    const auto rayV = mul4(vfc, uvX * 2.f - 1.f, 1.f - uvY * 2.f, 0.5f, 1.f);
                    const float invRw = std::abs(rayV[3]) > 1e-8f ? (1.f / rayV[3]) : 1.f;
                    const float rx = rayV[0] * invRw, ry = rayV[1] * invRw, rz = rayV[2] * invRw;
                    const float zScale = (std::abs(rz) > 1e-6f) ? (viewDist / (-rz)) : viewDist;
                    const auto wp = mul4(wfv, rx * zScale, ry * zScale, -viewDist, 1.f);
                    const auto pc = mul4(pcw, wp[0], wp[1], wp[2], 1.f);
                    if (pc[3] > 1e-6f)
                    {
                        const float puvX = (pc[0] / pc[3]) * 0.5f + 0.5f;
                        const float puvY = (pc[1] / pc[3]) * -0.5f + 0.5f;
                        if (puvX >= 0.f && puvX < 1.f && puvY >= 0.f && puvY < 1.f)
                        {
                            const float dx = uvX - puvX, dy = uvY - puvY;
                            c14 = std::clamp(std::sqrt(dx * dx + dy * dy) * 20.f, 0.f, 1.f);
                        }
                    }
                }
                const float dh0 = rawSpecHit - specHit;
                const float dh1 = rawGiHit - giHit;
                const float c15 = std::clamp(std::sqrt(dh0 * dh0 + dh1 * dh1) / (viewDist + 0.1f), 0.f, 1.f);

                cap.feat16[0 * count + idx] = std::log1p((std::max)(0.f, hGi4[idx * 4 + 0]));
                cap.feat16[1 * count + idx] = std::log1p((std::max)(0.f, hGi4[idx * 4 + 1]));
                cap.feat16[2 * count + idx] = std::log1p((std::max)(0.f, hGi4[idx * 4 + 2]));
                cap.feat16[3 * count + idx] = signedLog(hSpec4[idx * 4 + 0]);
                cap.feat16[4 * count + idx] = signedLog(hSpec4[idx * 4 + 1]);
                cap.feat16[5 * count + idx] = signedLog(hSpec4[idx * 4 + 2]);
                cap.feat16[6 * count + idx] = std::log1p(viewDist);
                cap.feat16[7 * count + idx] = vnx;
                cap.feat16[8 * count + idx] = vny;
                cap.feat16[9 * count + idx] = vnz;
                cap.feat16[10 * count + idx] = giHit / (giHit + viewDist + 1e-4f);
                cap.feat16[11 * count + idx] = specHit / (specHit + viewDist + 1e-4f);
                cap.feat16[12 * count + idx] = rough;
                cap.feat16[13 * count + idx] = histLen;
                cap.feat16[14 * count + idx] = c14;
                cap.feat16[15 * count + idx] = c15;
            }
        }
    }
    gDatasetReadback.hasPending = false;
    return true;
}
#endif

bool RecordD3D12RayTracingPreOpaque(D3D12Presentation& p, D3D12FrameContext& frame,
    const D3D12FrameContent& content, D3D12StateRecording& states, const Localization& text)
{
    if (!frame.rayTracing || !frame.rayTracing->valid || !p.rayTracing) return true;
    auto& sys = *p.rayTracing;
    auto& rtFrame = *frame.rayTracing;
    auto& slot = sys.slots[rtFrame.slotIndex];
    auto& targets = *rtFrame.targets;
    auto& depthTarget = *frame.depthNormals->target;

    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12GraphicsCommandList4> cmd4;
    if (FAILED(p.queue->GetDevice(IID_PPV_ARGS(device.GetAddressOf())))
        || FAILED(p.commandList.As(&cmd4)) || !cmd4)
    {
        return false;
    }
    auto& commands = *p.commandList.Get();
    const auto use = [&](ID3D12Resource& res, D3D12_RESOURCE_STATES desired, const char* pass) {
        return CheckGraphicsResult(states.Use(commands, res, desired, pass), text, "D3D12.StateTrackingFailed");
    };
    const auto uavBarrier = [&](ID3D12Resource& res, const char* pass) {
        return CheckGraphicsResult(states.UavBarrier(commands, res, pass), text, "D3D12.StateTrackingFailed");
    };

    const UINT inc = slot.descriptorIncrement;
    const auto heapCpu = slot.descriptors->GetCPUDescriptorHandleForHeapStart();
    const auto heapGpu = slot.descriptors->GetGPUDescriptorHandleForHeapStart();
    auto cpuSlot = [&](UINT idx) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = heapCpu;
        h.ptr += SIZE_T(idx) * inc;
        return h;
    };
    auto gpuSlot = [&](UINT idx) {
        D3D12_GPU_DESCRIPTOR_HANDLE h = heapGpu;
        h.ptr += UINT64(idx) * inc;
        return h;
    };
    auto passBase = [&](UINT passIdx) { return MeshTableCount + passIdx * PassStride; };
    auto setSrv2d = [&](UINT absSlot, ID3D12Resource* res, DXGI_FORMAT fmt = DXGI_FORMAT_R16G16B16A16_FLOAT) {
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = fmt;
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(res, &d, cpuSlot(absSlot));
    };
    auto setUav2d = [&](UINT absSlot, ID3D12Resource* res, DXGI_FORMAT fmt = DXGI_FORMAT_R16G16B16A16_FLOAT) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
        u.Format = fmt;
        u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView(res, nullptr, &u, cpuSlot(absSlot));
    };

    if (!use(*sys.scratchBuffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.Scratch")
        || !use(*rtFrame.tlasInstancesUpload.resource, D3D12_RESOURCE_STATE_GENERIC_READ, "RT.InstanceDescs")
        || !use(*rtFrame.surfaceInstancesUpload.resource, D3D12_RESOURCE_STATE_GENERIC_READ, "RT.SurfaceInstances")
        || !use(*rtFrame.constants.resource, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, "RT.Constants")
        || (rtFrame.polymorphicLightsUpload.resource
            && !use(*rtFrame.polymorphicLightsUpload.resource, D3D12_RESOURCE_STATE_GENERIC_READ, "RT.PolyLights")))
    {
        return false;
    }

    ID3D12DescriptorHeap* heaps[]{slot.descriptors.Get()};

    // 1. 先行增量更新 512 槽网格 VB / IB / Albedo / MetallicRoughness 表，确保进入 GPU 录制前清除任何已卸载/缩放退役资源的旧 SRV。
    {
        const UINT currMeshCount = static_cast<UINT>(slot.uniqueMeshes.size());
        const UINT writeMeshCount = (std::min)(MaxUniqueRtMeshes, (std::max)(currMeshCount, slot.prevUniqueMeshCount));
        D3D12_SHADER_RESOURCE_VIEW_DESC nullTex{};
        nullTex.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        nullTex.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        nullTex.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        nullTex.Texture2D.MipLevels = 1;

        for (UINT i = 0; i < writeMeshCount; ++i)
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC vbSrv{};
            vbSrv.Format = DXGI_FORMAT_R32_TYPELESS;
            vbSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            vbSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            vbSrv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;

            D3D12_SHADER_RESOURCE_VIEW_DESC ibSrv{};
            ibSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            ibSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;

            if (i < currMeshCount)
            {
                const auto& m = slot.uniqueMeshes[i];
                vbSrv.Buffer.FirstElement = m.vbFirstWord;
                vbSrv.Buffer.NumElements = (std::max)(1u, m.vbWords);
                device->CreateShaderResourceView(m.vb, &vbSrv, cpuSlot(i));

                ibSrv.Format = m.indexFormat;
                ibSrv.Buffer.FirstElement = m.ibFirstIndex;
                ibSrv.Buffer.NumElements = (std::max)(1u, m.indexCount);
                device->CreateShaderResourceView(m.ib, &ibSrv, cpuSlot(MaxUniqueRtMeshes + i));

                if (m.albedoSrv.ptr != 0)
                    device->CopyDescriptorsSimple(1, cpuSlot(MaxUniqueRtMeshes * 2 + i), m.albedoSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                else
                    device->CreateShaderResourceView(nullptr, &nullTex, cpuSlot(MaxUniqueRtMeshes * 2 + i));

                if (m.mrSrv.ptr != 0)
                    device->CopyDescriptorsSimple(1, cpuSlot(MaxUniqueRtMeshes * 3 + i), m.mrSrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                else
                    device->CreateShaderResourceView(nullptr, &nullTex, cpuSlot(MaxUniqueRtMeshes * 3 + i));
            }
            else
            {
                vbSrv.Buffer.NumElements = 1;
                device->CreateShaderResourceView(nullptr, &vbSrv, cpuSlot(i));
                ibSrv.Format = DXGI_FORMAT_R32_UINT;
                ibSrv.Buffer.NumElements = 1;
                device->CreateShaderResourceView(nullptr, &ibSrv, cpuSlot(MaxUniqueRtMeshes + i));
                device->CreateShaderResourceView(nullptr, &nullTex, cpuSlot(MaxUniqueRtMeshes * 2 + i));
                device->CreateShaderResourceView(nullptr, &nullTex, cpuSlot(MaxUniqueRtMeshes * 3 + i));
            }
        }
        slot.prevUniqueMeshCount = currMeshCount;
    }

    // 2. 阶段 3 几何预处理：16B 压缩顶点一次解压 + 80B 骨骼蒙皮逐帧变换 -> 标准 48B Vertex（复用预初始化空表 Pass 19，不绑定 space1..4 避免 dstVb SRV/UAV 冲突）。
    if (!slot.pendingGeomPrePasses.empty())
    {
        const UINT baseGeom = passBase(19);

        for (std::size_t g = 0; g < slot.pendingGeomPrePasses.size(); ++g)
        {
            const auto& pre = slot.pendingGeomPrePasses[g];
            if (!use(*pre.srcVb, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.GeomSrcVB")
                || !use(*pre.dstVb, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.GeomDstVB")
                || (pre.isSkinned && pre.paletteSlice.resource
                    && !use(*pre.paletteSlice.resource, D3D12_RESOURCE_STATE_GENERIC_READ, "RT.GeomSkinPal")))
            {
                return false;
            }

            const UINT gBase = GeomTableBase + static_cast<UINT>(g + 1) * GeomStride;
            D3D12_SHADER_RESOURCE_VIEW_DESC rawSrv{};
            rawSrv.Format = DXGI_FORMAT_R32_TYPELESS;
            rawSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            rawSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            rawSrv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
            rawSrv.Buffer.FirstElement = pre.srcFirstWord;
            rawSrv.Buffer.NumElements = (std::max)(1u, pre.srcWords);
            device->CreateShaderResourceView(pre.srcVb, &rawSrv, cpuSlot(gBase + 0));

            if (pre.isSkinned && pre.paletteSlice.resource)
            {
                rawSrv.Buffer.FirstElement = pre.paletteFirstWord;
                rawSrv.Buffer.NumElements = (std::max)(1u, pre.paletteWords);
                device->CreateShaderResourceView(pre.paletteSlice.resource, &rawSrv, cpuSlot(gBase + 1));
            }
            else
            {
                rawSrv.Buffer.FirstElement = 0;
                rawSrv.Buffer.NumElements = 1;
                device->CreateShaderResourceView(nullptr, &rawSrv, cpuSlot(gBase + 1));
            }

            D3D12_UNORDERED_ACCESS_VIEW_DESC rawUav{};
            rawUav.Format = DXGI_FORMAT_R32_TYPELESS;
            rawUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            rawUav.Buffer.FirstElement = 0;
            rawUav.Buffer.NumElements = (std::max)(1u, pre.dstWords);
            rawUav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            device->CreateUnorderedAccessView(pre.dstVb, nullptr, &rawUav, cpuSlot(gBase + 2));
        }

        commands.SetDescriptorHeaps(1, heaps);
        commands.SetComputeRootSignature(sys.computeRoot.Get());
        commands.SetComputeRootShaderResourceView(1, rtFrame.surfaceInstancesUpload.Gpu());
        commands.SetComputeRootConstantBufferView(2, rtFrame.constants.Gpu());
        commands.SetComputeRootDescriptorTable(4, gpuSlot(baseGeom));
        commands.SetComputeRootDescriptorTable(5, gpuSlot(baseGeom + PassSrvCount));

        for (std::size_t g = 0; g < slot.pendingGeomPrePasses.size(); ++g)
        {
            const auto& pre = slot.pendingGeomPrePasses[g];
            const UINT gBase = GeomTableBase + static_cast<UINT>(g + 1) * GeomStride;
            const UINT params[4]{1u, pre.vertCount, pre.jointCount, 0u};
            commands.SetComputeRoot32BitConstants(3, 4, params, 0);
            commands.SetComputeRootDescriptorTable(7, gpuSlot(gBase));
            commands.SetPipelineState(sys.computePipelines[pre.isSkinned ? StageSkinVertices : StageDecompressVertices].Get());
            commands.Dispatch((pre.vertCount + 63u) / 64u, 1, 1);
        }
        for (const auto& pre : slot.pendingGeomPrePasses)
        {
            if (!uavBarrier(*pre.dstVb, "RT.GeomPreSync")
                || !use(*pre.dstVb, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.GeomDstReady"))
            {
                return false;
            }
        }
    }

    // 3. 批量合并全部 512 槽网格缓冲与贴图状态屏障，大幅降低多网格场景 D3D12 驱动录制开销。
    {
        D3D12BarrierBatchScope meshBatch(states, commands);
        for (const auto& m : slot.uniqueMeshes)
        {
            if (!use(*m.vb, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.MeshVB")
                || !use(*m.ib, D3D12_RESOURCE_STATE_INDEX_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.MeshIB"))
            {
                return false;
            }
            if (m.albedoTex
                && !use(*m.albedoTex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.MeshAlbedo"))
            {
                return false;
            }
            if (m.mrTex
                && !use(*m.mrTex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.MeshMR"))
            {
                return false;
            }
        }
        for (const auto& build : slot.pendingBlasBuilds)
        {
            if (!use(*build.vb, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.BlasVB")
                || !use(*build.ib, D3D12_RESOURCE_STATE_INDEX_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.BlasIB"))
            {
                return false;
            }
        }
    }

    // 4. 并行构建静态/压缩 BLAS 与原地更新动态蒙皮 BLAS，随后单次屏障衔接 TLAS 构建。
    if (!slot.pendingBlasBuilds.empty())
    {
        for (const auto& build : slot.pendingBlasBuilds)
        {
            if (!use(*build.blas, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, "RT.BlasBuild"))
                return false;
            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC blasDesc{};
            blasDesc.DestAccelerationStructureData = build.blas->GetGPUVirtualAddress();
            blasDesc.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
            if (build.allowUpdate)
            {
                blasDesc.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD
                    | D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
                if (build.performUpdate)
                {
                    blasDesc.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
                    blasDesc.SourceAccelerationStructureData = blasDesc.DestAccelerationStructureData;
                }
            }
            else
            {
                blasDesc.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
            }
            blasDesc.Inputs.NumDescs = 1;
            blasDesc.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
            blasDesc.Inputs.pGeometryDescs = &build.geomDesc;
            blasDesc.ScratchAccelerationStructureData = sys.scratchBuffer->GetGPUVirtualAddress() + build.scratchOffset;
            cmd4->BuildRaytracingAccelerationStructure(&blasDesc, 0, nullptr);
        }
        if (!uavBarrier(*sys.scratchBuffer.Get(), "RT.BlasScratchSync")) return false;
        for (const auto& build : slot.pendingBlasBuilds)
            if (!uavBarrier(*build.blas, "RT.BlasReady")) return false;
    }
    const auto commitBlasBuilds = [&]() {
        for (const auto& build : slot.pendingBlasBuilds)
            if (build.builtFlag) *build.builtFlag = true;
    };

    // 5. 构建当前帧 TLAS。
    if (!use(*slot.tlas.Get(), D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, "RT.TlasBuild"))
        return false;
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC tlasDesc{};
    tlasDesc.DestAccelerationStructureData = slot.tlas->GetGPUVirtualAddress();
    tlasDesc.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    tlasDesc.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
    tlasDesc.Inputs.NumDescs = rtFrame.instanceCount;
    tlasDesc.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    tlasDesc.Inputs.InstanceDescs = rtFrame.tlasInstancesUpload.Gpu();
    tlasDesc.ScratchAccelerationStructureData = sys.scratchBuffer->GetGPUVirtualAddress() + slot.tlasScratchOffset;
    cmd4->BuildRaytracingAccelerationStructure(&tlasDesc, 0, nullptr);
    if (!uavBarrier(*slot.tlas.Get(), "RT.TlasReady")
        || !uavBarrier(*sys.scratchBuffer.Get(), "RT.TlasScratchSync"))
    {
        return false;
    }

    if (!rtFrame.visibilityValid && !rtFrame.restirDiValid)
    {
        commitBlasBuilds();
        return true;
    }

    // 6. 公共几何输入状态准备（阶段 1 可见性与阶段 4 ReSTIR DI 共享）。
    if (!use(*depthTarget.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.VisDepth")
        || !use(*depthTarget.normal.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.VisNormal")
        || (depthTarget.velocity
            && !use(*depthTarget.velocity.Get(),
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                    "RT.VisVelocity")))
    {
        return false;
    }
    if (depthTarget.material
        && !use(*depthTarget.material.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.VisMaterial"))
    {
        return false;
    }
    if (content.environment)
    {
        for (UINT e = 1; e <= 2; ++e)
        {
            if (content.environmentTextures[e]
                && !use(*content.environmentTextures[e]->resource.Get(),
                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                        "RT.VisEnv"))
            {
                return false;
            }
        }
    }

    const auto bindComputeRoot = [&]() {
        commands.SetDescriptorHeaps(1, heaps);
        commands.SetComputeRootSignature(sys.computeRoot.Get());
        commands.SetComputeRootShaderResourceView(0, slot.tlas->GetGPUVirtualAddress());
        commands.SetComputeRootShaderResourceView(1, rtFrame.surfaceInstancesUpload.Gpu());
        commands.SetComputeRootConstantBufferView(2, rtFrame.constants.Gpu());
        commands.SetComputeRootDescriptorTable(6, gpuSlot(0));
        commands.SetComputeRootDescriptorTable(7, gpuSlot(GeomTableBase));
    };

    const UINT prevGeomSlot = targets.visHistoryIndex;
    const UINT currGeomSlot = 1u - prevGeomSlot;
    bool visWroteGeom = false;

    if (rtFrame.visibilityValid)
    {
        const UINT prevVis = prevGeomSlot;
        const UINT currVis = currGeomSlot;
        const UINT visW = targets.visWidth;
        const UINT visH = targets.visHeight;

        const UINT visTraceW = targets.visRawWidth;
        const bool checkerboardVis = (visTraceW < visW);
        ID3D12Resource* aoFallbackTex = (frame.ambientOcclusion && frame.ambientOcclusion->statistics.valid
            && frame.ambientOcclusion->output && frame.ambientOcclusion->output->visibility)
            ? frame.ambientOcclusion->output->visibility.Get()
            : nullptr;
        if (aoFallbackTex
            && !use(*aoFallbackTex,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                    "RT.FallbackScreenVis"))
        {
            return false;
        }

        const VisDescCacheKey desiredVisKey{
            MakeCommonSceneDescKey(p, content, depthTarget, targets, nullptr),
            currVis, TrackedResourceSerial(p, aoFallbackTex), TrackedResourceSerial(p, targets.visScratch.Get()), true};
        if (!(slot.visDescCache == desiredVisKey))
        {
            for (UINT passIdx = 0; passIdx < 5; ++passIdx)
            {
                const UINT base = passBase(passIdx);
                WriteCommonSceneSrvs(*device.Get(), content, depthTarget, nullptr, cpuSlot(base), inc);
                ClearPassExtraSlots(*device.Get(), cpuSlot(base), inc, true);
            }

            // Pass 0: CSTraceVisibility
            {
                const UINT b = passBase(0);
                if (aoFallbackTex)
                    setSrv2d(b + 9, aoFallbackTex, DXGI_FORMAT_R16G16_FLOAT);
                setUav2d(b + PassSrvCount + 0, targets.visRaw.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
            }
            // Pass 1: CSTemporalVisibility
            {
                const UINT b = passBase(1);
                setSrv2d(b + 6, targets.visRaw.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
                setSrv2d(b + 13, targets.visHistory[prevVis].Get(), DXGI_FORMAT_R32_UINT);
                setSrv2d(b + 14, targets.visMoments[prevVis].Get(), DXGI_FORMAT_R32_UINT);
                setUav2d(b + PassSrvCount + 5, targets.visHistory[currVis].Get(), DXGI_FORMAT_R32_UINT);
                setUav2d(b + PassSrvCount + 6, targets.visMoments[currVis].Get(), DXGI_FORMAT_R32_UINT);
            }
            // Pass 2..4: CSATrousVisibility
            if (targets.visScratch)
            {
                const UINT b2 = passBase(2);
                setSrv2d(b2 + 13, targets.visHistory[currVis].Get(), DXGI_FORMAT_R32_UINT);
                setSrv2d(b2 + 14, targets.visMoments[currVis].Get(), DXGI_FORMAT_R32_UINT);
                setUav2d(b2 + PassSrvCount + 5, targets.visScratch.Get(), DXGI_FORMAT_R32_UINT);

                const UINT b3 = passBase(3);
                setSrv2d(b3 + 13, targets.visScratch.Get(), DXGI_FORMAT_R32_UINT);
                setSrv2d(b3 + 14, targets.visMoments[currVis].Get(), DXGI_FORMAT_R32_UINT);
                setUav2d(b3 + PassSrvCount + 5, targets.visHistory[prevVis].Get(), DXGI_FORMAT_R32_UINT);

                const UINT b4 = passBase(4);
                setSrv2d(b4 + 13, targets.visHistory[prevVis].Get(), DXGI_FORMAT_R32_UINT);
                setSrv2d(b4 + 14, targets.visMoments[currVis].Get(), DXGI_FORMAT_R32_UINT);
                setUav2d(b4 + PassSrvCount + 3, targets.visibility.Get(), DXGI_FORMAT_R8G8_UNORM);
            }
            slot.visDescCache = desiredVisKey;
        }

        bindComputeRoot();

        const auto dispatchVisPass = [&](ComputeStage stage, UINT passIdx, UINT stepSize, UINT dispatchW, UINT dispatchH, UINT passSubIdx) {
            const UINT base = passBase(passIdx);
            const UINT params[4]{stepSize, dispatchW, dispatchH, passSubIdx};
            commands.SetComputeRoot32BitConstants(3, 4, params, 0);
            commands.SetComputeRootDescriptorTable(4, gpuSlot(base));
            commands.SetComputeRootDescriptorTable(5, gpuSlot(base + PassSrvCount));
            commands.SetPipelineState(sys.computePipelines[stage].Get());
            const UINT tileX = (stage == StageTemporalVis) ? 16u : 8u;
            commands.Dispatch((dispatchW + tileX - 1u) / tileX, (dispatchH + 7u) / 8u, 1);
        };

        if (!use(*targets.visRaw.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.TraceVisWrite")) return false;
        if (slot.timestampHeap) commands.EndQuery(slot.timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
        dispatchVisPass(StageTraceVis, 0, 1, visTraceW, visH, checkerboardVis ? 0u : 1u);
        if (slot.timestampHeap) commands.EndQuery(slot.timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
        if (!uavBarrier(*targets.visRaw.Get(), "RT.TraceVisSync")) return false;

        bool skipVisRest = false;
#if defined(FLARE_ENABLE_RT_DATASET_CAPTURE)
        if (gDatasetCapture && gDatasetCapture->captureVisibility)
        {
            const auto* cb = reinterpret_cast<const D3D12RayTracingConstants*>(rtFrame.constants.cpu);
            gDatasetReadback.visViewFromWorld = cb->viewFromWorld;
            gDatasetReadback.visViewFromClip = cb->viewFromClip;
            gDatasetReadback.visW = visW;
            gDatasetReadback.visH = visH;
            gDatasetReadback.visFullW = targets.width;
            gDatasetReadback.visFullH = targets.height;
            gDatasetReadback.visPhase = ((cb->extraFlags[1] & 1u) != 0u)
                ? ((cb->extraFlags[1] >> 2u) & 3u)
                : (cb->flags[0] & 3u);
            gDatasetReadback.visProjY = std::abs(cb->clipFromView(1, 1));
            gDatasetReadback.visAoRadius = cb->tracingParams.x;
            gDatasetReadback.visRawOnly = gDatasetCapture->captureRawOnly;
            if (!RecordTextureReadback(*device.Get(), commands, states, *targets.visRaw.Get(), gDatasetReadback.visRaw, text))
                return false;
            if (gDatasetCapture->captureRawOnly)
            {
                gDatasetReadback.hasPendingVis = true;
                if (!use(*targets.visibility.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, "RT.VisCapRawRead"))
                    return false;
                skipVisRest = true;
            }
        }
#endif
        if (!skipVisRest)
        {
            if (!use(*targets.visRaw.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.TraceVisRead"))
                return false;
            if (!use(*targets.visHistory[prevVis].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.VisHistRead")
                || !use(*targets.visMoments[prevVis].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.VisMomRead")
                || !use(*targets.visHistory[currVis].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.VisHistWrite")
                || !use(*targets.visMoments[currVis].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.VisMomWrite"))
            {
                return false;
            }
            dispatchVisPass(StageTemporalVis, 1, 1, visW, visH, checkerboardVis ? 0u : 1u);
            if (!uavBarrier(*targets.visHistory[currVis].Get(), "RT.VisHistSync")
                || !uavBarrier(*targets.visMoments[currVis].Get(), "RT.VisMomSync")
                || !use(*targets.visHistory[currVis].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.VisHistCurrRead")
                || !use(*targets.visMoments[currVis].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.VisMomCurrRead"))
            {
                return false;
            }

            bool usedNeuralVis = false;
            if (rtFrame.statistics.neuralActive && sys.neural && targets.neural
                && HasD3D12RayTracingNeuralVisibility(sys.neural)
#if defined(FLARE_ENABLE_RT_DATASET_CAPTURE)
                && (!gDatasetCapture || !gDatasetCapture->captureVisibility)
#endif
                )
            {
                usedNeuralVis = RecordD3D12RayTracingNeuralVisibility(p, *sys.neural, frame, targets, states, currVis, text);
                if (!usedNeuralVis) bindComputeRoot();
            }
            if (!usedNeuralVis && !targets.visScratch) return false;
            bool visFinalSynced = false;
            if (!usedNeuralVis && targets.visScratch)
            {
                if (!use(*targets.visScratch.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.VisATrous0Write")) return false;
                dispatchVisPass(StageATrousVis, 2, 1, visW, visH, 0);
                if (!uavBarrier(*targets.visScratch.Get(), "RT.VisATrous0Sync")
                    || !use(*targets.visScratch.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.VisATrous0Read")
                    || !use(*targets.visHistory[prevVis].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.VisATrous1Write"))
                {
                    return false;
                }
                dispatchVisPass(StageATrousVis, 3, 2, visW, visH, 1);
                if (!uavBarrier(*targets.visHistory[prevVis].Get(), "RT.VisATrous1Sync")
                    || !use(*targets.visHistory[prevVis].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.VisATrous1Read")
                    || !use(*targets.visibility.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.VisFinalWrite"))
                {
                    return false;
                }
                dispatchVisPass(StageATrousVis, 4, 4, visW, visH, 2);
#if defined(FLARE_ENABLE_RT_DATASET_CAPTURE)
                if (gDatasetCapture && gDatasetCapture->captureVisibility && !gDatasetCapture->captureRawOnly)
                {
                    if (!uavBarrier(*targets.visibility.Get(), "RT.VisCapSvgfSync")
                        || !RecordTextureReadback(*device.Get(), commands, states, *targets.visHistory[currVis].Get(), gDatasetReadback.visHist, text)
                        || !RecordTextureReadback(*device.Get(), commands, states, *targets.visMoments[currVis].Get(), gDatasetReadback.visMom, text)
                        || !RecordTextureReadback(*device.Get(), commands, states, *targets.visibility.Get(), gDatasetReadback.visSvgf, text)
                        || !RecordTextureReadback(*device.Get(), commands, states, *depthTarget.depth.Get(), gDatasetReadback.visFullDepth, text)
                        || !RecordTextureReadback(*device.Get(), commands, states, *depthTarget.normal.Get(), gDatasetReadback.visFullNormal, text))
                    {
                        return false;
                    }
                    visFinalSynced = true;
                    gDatasetReadback.hasPendingVis = true;
                }
#endif
            }
            if (slot.timestampHeap && slot.timestampReadback)
            {
                commands.EndQuery(slot.timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2);
                commands.ResolveQueryData(slot.timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 3, slot.timestampReadback.Get(), 0);
                slot.timestampFence = p.nextFenceValue;
                slot.timestampHadVis = true;
            }
            if ((!visFinalSynced && !uavBarrier(*targets.visibility.Get(), "RT.VisFinalSync"))
                || !use(*targets.visibility.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, "RT.VisGraphicsRead"))
            {
                return false;
            }
            targets.visHistoryIndex = currVis;
            visWroteGeom = true;
            ++targets.visFrames;
            targets.visLastSubmission = p.submittedFrames + 1;
            targets.visSceneToken = content.forward->rayTracing.sceneToken;
        }
    }

    // 7. 阶段 4：ReSTIR DI 多局部光硬件直接光面阴影（16x16 瓦片光源精确 3D AABB 预剔除 + 双缓冲蓄水池 + 半宽瞬态棋盘格 + 原地历史槽复用）。
    if (rtFrame.restirDiValid && targets.diReservoir && targets.diHalfDiff && targets.diHalfSpec && targets.diLightTiles && depthTarget.material)
    {
        const UINT prevDi = rtFrame.directOutSlot & 1u;
        const UINT currDi = 1u - prevDi;
        const UINT diW = (std::max)(1u, targets.visWidth);
        const UINT diH = (std::max)(1u, targets.visHeight);
        const bool rawDiMode = (content.forward->rayTracing.denoiser == rhi::RayTracingDenoiser::Raw);
        const bool diWriteGeom = !visWroteGeom && !rawDiMode;
        const bool useCheckerboard = !rawDiMode && rtFrame.restirDiHistoryValid;
        const bool useLightTiles = (rtFrame.polymorphicLightCount > 8u);
        const UINT cbStep = useCheckerboard ? 2u : 1u;
        const UINT cbW = (cbStep == 2u) ? ((diW + 1u) / 2u) : diW;
        ID3D12Resource* diRawDiffTex = useCheckerboard ? targets.diHalfDiff.Get() : targets.diDiffHistory[prevDi].Get();
        ID3D12Resource* diRawSpecTex = useCheckerboard ? targets.diHalfSpec.Get() : targets.diSpecHistory[prevDi].Get();
        ID3D12Resource* diFinalDiffTex = targets.diDiffHistory[prevDi].Get();
        ID3D12Resource* diFinalSpecTex = targets.diSpecHistory[prevDi].Get();

        const DiDescCacheKey desiredDiKey{
            MakeCommonSceneDescKey(p, content, depthTarget, targets, nullptr),
            TrackedResourceSerial(p, targets.diReservoir.Get()),
            prevDi, prevGeomSlot, currGeomSlot, rawDiMode, diWriteGeom, useCheckerboard, useLightTiles, true};
        if (!(slot.diDescCache == desiredDiKey))
        {
            const UINT diPasses[5]{12u, 13u, 14u, 15u, 18u};
            for (UINT passIdx : diPasses)
            {
                const UINT base = passBase(passIdx);
                WriteCommonSceneSrvs(*device.Get(), content, depthTarget, nullptr, cpuSlot(base), inc);
                ClearPassExtraSlots(*device.Get(), cpuSlot(base), inc, true);
            }

            // Pass 18: CSBuildLightTiles (仅在 polyCount > 8 时构建 16x16 瓦片光源表 -> diLightTiles u5)
            if (useLightTiles)
            {
                const UINT b18 = passBase(18);
                setUav2d(b18 + PassSrvCount + 5, targets.diLightTiles.Get(), DXGI_FORMAT_R32_UINT);
            }
            // Pass 12: CSRestirDiTemporal (polyCount > 8 时读取瓦片光源表 t16，<=8 灯直接分层抽样省去瓦片裁剪 Pass)
            {
                const UINT b = passBase(12);
                if (!rawDiMode)
                    setSrv2d(b + 13, targets.visMoments[prevGeomSlot].Get(), DXGI_FORMAT_R32_UINT); // t15 rtInputU0
                if (useLightTiles)
                    setSrv2d(b + 14, targets.diLightTiles.Get(), DXGI_FORMAT_R32_UINT);             // t16 rtInputU1
                setSrv2d(b + 17, targets.diReservoir.Get(), DXGI_FORMAT_R32G32_UINT);
                setUav2d(b + PassSrvCount + 7, targets.diReservoirTemp.Get(), DXGI_FORMAT_R32G32_UINT);
            }
            // Pass 13: CSRestirDiSpatial (Pairwise-MIS spatial reuse -> diHalfDiff/Spec when cbStep==2, else diDiffHistory[prevDi])
            {
                const UINT b = passBase(13);
                setSrv2d(b + 17, targets.diReservoirTemp.Get(), DXGI_FORMAT_R32G32_UINT);
                setUav2d(b + PassSrvCount + 7, targets.diReservoir.Get(), DXGI_FORMAT_R32G32_UINT);
                setUav2d(b + PassSrvCount + 0, diRawDiffTex, DXGI_FORMAT_R11G11B10_FLOAT);
                setUav2d(b + PassSrvCount + 1, diRawSpecTex, DXGI_FORMAT_R11G11B10_FLOAT);
            }
            if (!rawDiMode)
            {
                // Pass 14: CSRestirDiDenoise (18x10 groupshared checkerboard reconstruction + R11G11B10F temporal accumulation -> currDi)
                const UINT b14 = passBase(14);
                setSrv2d(b14 + 6, diRawDiffTex, DXGI_FORMAT_R11G11B10_FLOAT);
                setSrv2d(b14 + 7, diRawSpecTex, DXGI_FORMAT_R11G11B10_FLOAT);
                if (useCheckerboard)
                {
                    setSrv2d(b14 + 8, targets.diDiffHistory[prevDi].Get(), DXGI_FORMAT_R11G11B10_FLOAT);
                    setSrv2d(b14 + 9, targets.diSpecHistory[prevDi].Get(), DXGI_FORMAT_R11G11B10_FLOAT);
                }
                setSrv2d(b14 + 13, targets.visMoments[prevGeomSlot].Get(), DXGI_FORMAT_R32_UINT);
                if (!diWriteGeom)
                    setSrv2d(b14 + 14, targets.visMoments[currGeomSlot].Get(), DXGI_FORMAT_R32_UINT);
                setUav2d(b14 + PassSrvCount + 0, targets.diDiffHistory[currDi].Get(), DXGI_FORMAT_R11G11B10_FLOAT);
                setUav2d(b14 + PassSrvCount + 1, targets.diSpecHistory[currDi].Get(), DXGI_FORMAT_R11G11B10_FLOAT);
                setUav2d(b14 + PassSrvCount + 2, targets.visRaw.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
                if (diWriteGeom)
                    setUav2d(b14 + PassSrvCount + 5, targets.visMoments[currGeomSlot].Get(), DXGI_FORMAT_R32_UINT);

                // Pass 15: CSRestirDiSpatialFilter (5-tap temporal-alternating spatial filter -> prevDi, preserving untouched currDi history!)
                const UINT b15 = passBase(15);
                setSrv2d(b15 + 6, targets.diDiffHistory[currDi].Get(), DXGI_FORMAT_R11G11B10_FLOAT);
                setSrv2d(b15 + 7, targets.diSpecHistory[currDi].Get(), DXGI_FORMAT_R11G11B10_FLOAT);
                setSrv2d(b15 + 8, targets.visRaw.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
                setSrv2d(b15 + 13, targets.visMoments[currGeomSlot].Get(), DXGI_FORMAT_R32_UINT);
                setUav2d(b15 + PassSrvCount + 0, diFinalDiffTex, DXGI_FORMAT_R11G11B10_FLOAT);
                setUav2d(b15 + PassSrvCount + 1, diFinalSpecTex, DXGI_FORMAT_R11G11B10_FLOAT);
            }
            slot.diDescCache = desiredDiKey;
        }
        if (useLightTiles)
            WritePassLightsSrv(*device.Get(), rtFrame, cpuSlot(passBase(18) + 16));
        WritePassLightsSrv(*device.Get(), rtFrame, cpuSlot(passBase(12) + 16));
        WritePassLightsSrv(*device.Get(), rtFrame, cpuSlot(passBase(13) + 16));

        // 确保几何缓冲处于 NON_PIXEL_SHADER_RESOURCE；polyCount > 8 时先在空闲 transientHalfSlotB 构建 16x16 瓦片光源列表。
        {
            D3D12BarrierBatchScope diPreBatch(states, commands);
            if (!use(*depthTarget.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.DiDepth")
                || !use(*depthTarget.normal.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.DiNormal")
                || !use(*depthTarget.material.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.DiMaterial")
                || (!rawDiMode && !use(*targets.visMoments[prevGeomSlot].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.DiPrevGeomRead"))
                || !use(*targets.diReservoir.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.DiResPrevRead")
                || !use(*targets.diReservoirTemp.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.DiResTempWrite")
                || (useLightTiles && !use(*targets.diLightTiles.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.DiTilesWrite")))
            {
                return false;
            }
        }

        bindComputeRoot();
        const auto dispatchDiPass = [&](ComputeStage stage, UINT passIdx, UINT stepParam, UINT dispW, UINT passSubIdx) {
            const UINT base = passBase(passIdx);
            const UINT params[4]{stepParam, diW, diH, passSubIdx};
            commands.SetComputeRoot32BitConstants(3, 4, params, 0);
            commands.SetComputeRootDescriptorTable(4, gpuSlot(base));
            commands.SetComputeRootDescriptorTable(5, gpuSlot(base + PassSrvCount));
            commands.SetPipelineState(sys.computePipelines[stage].Get());
            const UINT tileX = (stage == StageBuildLightTiles || stage == StageRestirDiDenoise) ? 16u : 8u;
            const UINT tileY = (stage == StageBuildLightTiles) ? 16u : 8u;
            commands.Dispatch((dispW + tileX - 1u) / tileX, (diH + tileY - 1u) / tileY, 1);
        };

        if (slot.timestampHeap) commands.EndQuery(slot.timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 7);
        if (useLightTiles)
        {
            dispatchDiPass(StageBuildLightTiles, 18, 1u, diW, 0u);
            if (!uavBarrier(*targets.diLightTiles.Get(), "RT.DiTilesSync")
                || !use(*targets.diLightTiles.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.DiTilesRead"))
            {
                return false;
            }
        }
        dispatchDiPass(StageRestirDiTemporal, 12, cbStep, cbW, useLightTiles ? 1u : 0u);
        {
            D3D12BarrierBatchScope b12To13(states, commands);
            if (!uavBarrier(*targets.diReservoirTemp.Get(), "RT.DiResTempSync")
                || !use(*targets.diReservoirTemp.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.DiResTempRead")
                || !use(*targets.diReservoir.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.DiResCurrWrite")
                || !use(*diRawDiffTex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.DiSpatialOutD")
                || !use(*diRawSpecTex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.DiSpatialOutS"))
            {
                return false;
            }
        }
        dispatchDiPass(StageRestirDiSpatial, 13, cbStep, cbW, 0);
        {
            D3D12BarrierBatchScope b13Sync(states, commands);
            if (!uavBarrier(*targets.diReservoir.Get(), "RT.DiResCurrSync")
                || !uavBarrier(*diRawDiffTex, "RT.DiSpatialDSync")
                || !uavBarrier(*diRawSpecTex, "RT.DiSpatialSSync"))
            {
                return false;
            }
        }

        if (!rawDiMode)
        {
            {
                D3D12BarrierBatchScope b13To14(states, commands);
                if (!use(*diRawDiffTex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.DiDiffRawRead")
                    || !use(*diRawSpecTex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.DiSpecRawRead")
                    || (useCheckerboard && (!use(*targets.diDiffHistory[prevDi].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.DiDiffHistPrevRead")
                        || !use(*targets.diSpecHistory[prevDi].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.DiSpecHistPrevRead")))
                    || !use(*targets.visMoments[currGeomSlot].Get(),
                            diWriteGeom ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                            "RT.DiCurrGeomAccess")
                    || !use(*targets.diDiffHistory[currDi].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.DiDiffHistCurrWrite")
                    || !use(*targets.diSpecHistory[currDi].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.DiSpecHistCurrWrite")
                    || !use(*targets.visRaw.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.DiVarWrite"))
                {
                    return false;
                }
            }
            dispatchDiPass(StageRestirDiDenoise, 14, cbStep, diW, diWriteGeom ? 2u : 0u);
            {
                D3D12BarrierBatchScope b14To15(states, commands);
                if (!uavBarrier(*targets.diDiffHistory[currDi].Get(), "RT.DiDiffHistSync")
                    || !uavBarrier(*targets.diSpecHistory[currDi].Get(), "RT.DiSpecHistSync")
                    || !uavBarrier(*targets.visRaw.Get(), "RT.DiVarSync")
                    || (diWriteGeom && (!uavBarrier(*targets.visMoments[currGeomSlot].Get(), "RT.DiCurrGeomSync")
                        || !use(*targets.visMoments[currGeomSlot].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.DiCurrGeomRead")))
                    || !use(*targets.diDiffHistory[currDi].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.DiDiffHistCurrRead")
                    || !use(*targets.diSpecHistory[currDi].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.DiSpecHistCurrRead")
                    || !use(*targets.visRaw.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.DiVarRead")
                    || !use(*diFinalDiffTex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.DiFinalDiffWrite")
                    || !use(*diFinalSpecTex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.DiFinalSpecWrite"))
                {
                    return false;
                }
            }
            dispatchDiPass(StageRestirDiSpatialFilter, 15, 1u, diW, 1u);
            {
                D3D12BarrierBatchScope b15Sync(states, commands);
                if (!uavBarrier(*diFinalDiffTex, "RT.DiFinalDiffSync")
                    || !uavBarrier(*diFinalSpecTex, "RT.DiFinalSpecSync"))
                {
                    return false;
                }
            }
            if (diWriteGeom)
                targets.visHistoryIndex = currGeomSlot;
        }

        if (slot.timestampHeap && slot.timestampReadback)
        {
            commands.EndQuery(slot.timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 8);
            commands.ResolveQueryData(slot.timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 7, 2,
                                      slot.timestampReadback.Get(), sizeof(UINT64) * 7);
            slot.timestampFence = p.nextFenceValue;
            slot.timestampHadRestirDi = true;
        }
        if (!use(*diFinalDiffTex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, "RT.DiGraphicsDiffRead")
            || !use(*diFinalSpecTex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, "RT.DiGraphicsSpecRead"))
        {
            return false;
        }
        if (rawDiMode)
        {
            targets.diFrames = 0;
        }
        else
        {
            targets.diHistoryIndex = currDi;
            ++targets.diFrames;
            targets.diLastSubmission = p.submittedFrames + 1;
            targets.diSceneToken = content.forward->rayTracing.sceneToken;
        }
    }

    commitBlasBuilds();
    return true;
}

bool RecordD3D12RayTracingPostOpaque(D3D12Presentation& p, D3D12FrameContext& frame,
    const D3D12FrameContent& content, D3D12StateRecording& states,
    ID3D12Resource& rasterColor, D3D12_CPU_DESCRIPTOR_HANDLE rtv,
    UINT width, UINT height, const Localization& text)
{
    if (!frame.rayTracing || !frame.rayTracing->valid || !frame.rayTracing->indirectValid || !p.rayTracing)
        return true;

    auto& sys = *p.rayTracing;
    auto& rtFrame = *frame.rayTracing;
    auto& slot = sys.slots[rtFrame.slotIndex];
    auto& targets = *rtFrame.targets;
    auto& depthTarget = *frame.depthNormals->target;
    if (targets.width != width || targets.height != height || !depthTarget.material)
        return true;

    ComPtr<ID3D12Device> device;
    if (FAILED(p.queue->GetDevice(IID_PPV_ARGS(device.GetAddressOf())))) return false;

    auto& commands = *p.commandList.Get();
    const auto use = [&](ID3D12Resource& res, D3D12_RESOURCE_STATES desired, const char* pass) {
        return CheckGraphicsResult(states.Use(commands, res, desired, pass), text, "D3D12.StateTrackingFailed");
    };
    const auto uavBarrier = [&](ID3D12Resource& res, const char* pass) {
        return CheckGraphicsResult(states.UavBarrier(commands, res, pass), text, "D3D12.StateTrackingFailed");
    };

    // 1. 拷贝已着色的不透明 HDR 颜色快照，避免读写同源并供屏内命中直接复用多光源着色。
    if (!use(rasterColor, D3D12_RESOURCE_STATE_COPY_SOURCE, "RT.CopySourceHDR")
        || !use(*targets.sourceHdr.Get(), D3D12_RESOURCE_STATE_COPY_DEST, "RT.CopySourceHDR"))
    {
        return false;
    }
    commands.CopyResource(targets.sourceHdr.Get(), &rasterColor);

    if (!use(*targets.sourceHdr.Get(),
             D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
             "RT.SourceHdrRead")
        || !use(*depthTarget.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.IndDepth")
        || !use(*depthTarget.normal.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.IndNormal")
        || !use(*depthTarget.material.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.IndMaterial")
        || (depthTarget.velocity
            && !use(*depthTarget.velocity.Get(),
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                    "RT.IndVelocity"))
        || !use(*rtFrame.surfaceInstancesUpload.resource, D3D12_RESOURCE_STATE_GENERIC_READ, "RT.IndSurface")
        || !use(*rtFrame.constants.resource, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, "RT.IndConstants"))
    {
        return false;
    }
    for (const auto& m : slot.uniqueMeshes)
    {
        if (!use(*m.vb, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.IndMeshVB")
            || !use(*m.ib, D3D12_RESOURCE_STATE_INDEX_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.IndMeshIB"))
        {
            return false;
        }
        if (m.albedoTex
            && !use(*m.albedoTex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.IndMeshAlbedo"))
        {
            return false;
        }
        if (m.mrTex
            && !use(*m.mrTex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.IndMeshMR"))
        {
            return false;
        }
    }
    if (rtFrame.polymorphicLightsUpload.resource
        && !use(*rtFrame.polymorphicLightsUpload.resource, D3D12_RESOURCE_STATE_GENERIC_READ, "RT.IndPolyLights"))
    {
        return false;
    }
    if (content.environment)
    {
        for (UINT e = 1; e <= 2; ++e)
        {
            if (content.environmentTextures[e]
                && !use(*content.environmentTextures[e]->resource.Get(),
                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                        "RT.IndEnv"))
            {
                return false;
            }
        }
    }

    const UINT inc = slot.descriptorIncrement;
    const auto heapCpu = slot.descriptors->GetCPUDescriptorHandleForHeapStart();
    const auto heapGpu = slot.descriptors->GetGPUDescriptorHandleForHeapStart();
    auto cpuSlot = [&](UINT idx) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = heapCpu;
        h.ptr += SIZE_T(idx) * inc;
        return h;
    };
    auto gpuSlot = [&](UINT idx) {
        D3D12_GPU_DESCRIPTOR_HANDLE h = heapGpu;
        h.ptr += UINT64(idx) * inc;
        return h;
    };
    auto passBase = [&](UINT passIdx) { return MeshTableCount + passIdx * PassStride; };
    auto setSrv2d = [&](UINT absSlot, ID3D12Resource* res, DXGI_FORMAT fmt = DXGI_FORMAT_R16G16B16A16_FLOAT) {
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = fmt;
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(res, &d, cpuSlot(absSlot));
    };
    auto setUav2d = [&](UINT absSlot, ID3D12Resource* res, DXGI_FORMAT fmt = DXGI_FORMAT_R16G16B16A16_FLOAT) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
        u.Format = fmt;
        u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView(res, nullptr, &u, cpuSlot(absSlot));
    };
    auto setRawUav = [&](UINT absSlot, ID3D12Resource* res, UINT words) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
        u.Format = DXGI_FORMAT_R32_TYPELESS;
        u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        u.Buffer.NumElements = words;
        u.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device->CreateUnorderedAccessView(res, nullptr, &u, cpuSlot(absSlot));
    };

    const UINT prevInd = targets.indirectHistoryIndex;
    const UINT currInd = 1u - prevInd;
    const UINT halfW = targets.halfWidth;
    const UINT halfH = targets.halfHeight;
    const auto denoiserMode = content.forward->rayTracing.denoiser;
    const bool rawOnlyMode = (denoiserMode == rhi::RayTracingDenoiser::Raw);
    bool runRestirGi = rtFrame.giValid && targets.giReused != nullptr;
    bool runRestirSpec = rtFrame.reflectionsValid && targets.specReused != nullptr;
#if defined(FLARE_ENABLE_RT_DATASET_CAPTURE)
    if (gDatasetCapture && gDatasetCapture->disableRestirGi)
    {
        runRestirGi = false;
        runRestirSpec = false;
    }
#endif
    const bool runSpatialReuse = runRestirGi || runRestirSpec;
    ID3D12Resource* traceSpecOut = runRestirSpec ? targets.specHistory[currInd].Get() : targets.specReused.Get();
    ID3D12Resource* traceGiOut   = runRestirGi ? targets.giHistory[currInd].Get() : targets.giReused.Get();
    ID3D12Resource* activeSpecRaw = targets.specReused.Get();
    ID3D12Resource* activeGiRaw   = targets.giReused.Get();

    const IndDescCacheKey desiredIndKey{
        MakeCommonSceneDescKey(p, content, depthTarget, targets, targets.sourceHdr.Get()),
        currInd, runRestirGi, runRestirSpec, rawOnlyMode,
        TrackedResourceSerial(p, targets.specPing[1].Get()),
        TrackedResourceSerial(p, targets.giPing[1].Get()), true};
    if (!(slot.indDescCache == desiredIndKey))
    {
        for (UINT passIdx = 5; passIdx < 12; ++passIdx)
        {
            const UINT base = passBase(passIdx);
            WriteCommonSceneSrvs(*device.Get(), content, depthTarget, targets.sourceHdr.Get(), cpuSlot(base), inc);
            ClearPassExtraSlots(*device.Get(), cpuSlot(base), inc, true);
        }

        // Pass 10: CSClearRadianceCache
        {
            const UINT b = passBase(10);
            setRawUav(b + PassSrvCount + 4, targets.radianceCache.Get(), RadianceCacheCells * 4u);
        }
        // Pass 5: CSTraceIndirect（临时借用空闲的 specHistory[currInd]/giHistory[currInd] 与 32-bit hitNormalRaw，彻底省去独立 specRaw/giRaw！）
        {
            const UINT b = passBase(5);
            setUav2d(b + PassSrvCount + 0, traceSpecOut);
            setUav2d(b + PassSrvCount + 1, traceGiOut, DXGI_FORMAT_R11G11B10_FLOAT);
            setUav2d(b + PassSrvCount + 2, targets.hitNormalRaw.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
            setUav2d(b + PassSrvCount + 3, targets.hitDistRaw.Get(), DXGI_FORMAT_R16G16_FLOAT);
            setRawUav(b + PassSrvCount + 4, targets.radianceCache.Get(), RadianceCacheCells * 4u);
        }
        // Pass 11: CSReuseIndirectGI（融合单帧无偏 Pairwise-MIS GI + 自归一化 Pairwise-MIS GGX 镜面空间复用）
        if (runSpatialReuse)
        {
            const UINT b = passBase(11);
            setSrv2d(b + 6, traceSpecOut);
            setSrv2d(b + 7, traceGiOut, DXGI_FORMAT_R11G11B10_FLOAT);
            setSrv2d(b + 8, targets.hitNormalRaw.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
            setSrv2d(b + 10, targets.hitDistRaw.Get(), DXGI_FORMAT_R16G16_FLOAT);
            if (runRestirGi) setUav2d(b + PassSrvCount + 0, targets.giReused.Get(), DXGI_FORMAT_R11G11B10_FLOAT);
            if (runRestirSpec) setUav2d(b + PassSrvCount + 1, targets.specReused.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
        }
        // Pass 6: CSTemporalIndirect
        {
            const UINT b = passBase(6);
            setSrv2d(b + 6, activeSpecRaw);
            setSrv2d(b + 7, activeGiRaw, DXGI_FORMAT_R11G11B10_FLOAT);
            setSrv2d(b + 8, targets.specHistory[prevInd].Get());
            setSrv2d(b + 9, targets.giHistory[prevInd].Get(), DXGI_FORMAT_R11G11B10_FLOAT);
            setSrv2d(b + 10, targets.hitDistRaw.Get(), DXGI_FORMAT_R16G16_FLOAT);
            setSrv2d(b + 11, targets.hitDistHistory[prevInd].Get(), DXGI_FORMAT_R16G16_FLOAT);
            setSrv2d(b + 12, targets.indirectMoments[prevInd].Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
            setUav2d(b + PassSrvCount + 0, targets.specHistory[currInd].Get());
            setUav2d(b + PassSrvCount + 1, targets.giHistory[currInd].Get(), DXGI_FORMAT_R11G11B10_FLOAT);
            setUav2d(b + PassSrvCount + 2, targets.indirectMoments[currInd].Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
            setUav2d(b + PassSrvCount + 3, targets.hitDistHistory[currInd].Get(), DXGI_FORMAT_R16G16_FLOAT);
        }
        // Pass 7..9: CSATrousIndirect (steps 1, 2, 4；仅在 SVGF 缓冲分配时写入)
        if (targets.specPing[1] && targets.giPing[1])
        {
            const UINT b7 = passBase(7);
            setSrv2d(b7 + 6, targets.specHistory[currInd].Get());
            setSrv2d(b7 + 7, targets.giHistory[currInd].Get(), DXGI_FORMAT_R11G11B10_FLOAT);
            setSrv2d(b7 + 8, targets.indirectMoments[currInd].Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
            setUav2d(b7 + PassSrvCount + 0, targets.specPing[0].Get());
            setUav2d(b7 + PassSrvCount + 1, targets.giPing[0].Get(), DXGI_FORMAT_R11G11B10_FLOAT);

            const UINT b8 = passBase(8);
            setSrv2d(b8 + 6, targets.specPing[0].Get());
            setSrv2d(b8 + 7, targets.giPing[0].Get(), DXGI_FORMAT_R11G11B10_FLOAT);
            setSrv2d(b8 + 8, targets.indirectMoments[currInd].Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
            setUav2d(b8 + PassSrvCount + 0, targets.specPing[1].Get());
            setUav2d(b8 + PassSrvCount + 1, targets.giPing[1].Get(), DXGI_FORMAT_R11G11B10_FLOAT);

            const UINT b9 = passBase(9);
            setSrv2d(b9 + 6, targets.specPing[1].Get());
            setSrv2d(b9 + 7, targets.giPing[1].Get(), DXGI_FORMAT_R11G11B10_FLOAT);
            setSrv2d(b9 + 8, targets.indirectMoments[currInd].Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
            setUav2d(b9 + PassSrvCount + 0, targets.specPing[0].Get());
            setUav2d(b9 + PassSrvCount + 1, targets.giPing[0].Get(), DXGI_FORMAT_R11G11B10_FLOAT);
        }
        // Composite SRV table
        {
            WriteCommonSceneSrvs(*device.Get(), content, depthTarget, targets.sourceHdr.Get(),
                                 cpuSlot(CompositeSrvBase), inc);
            ClearPassExtraSlots(*device.Get(), cpuSlot(CompositeSrvBase), inc, false);
            setSrv2d(CompositeSrvBase + 6, rawOnlyMode ? activeSpecRaw : targets.specPing[0].Get());
            setSrv2d(CompositeSrvBase + 7, rawOnlyMode ? activeGiRaw : targets.giPing[0].Get(), DXGI_FORMAT_R11G11B10_FLOAT);
        }
        slot.indDescCache = desiredIndKey;
    }
    WritePassLightsSrv(*device.Get(), rtFrame, cpuSlot(passBase(5) + 16));

    ID3D12DescriptorHeap* heaps[]{slot.descriptors.Get()};
    commands.SetDescriptorHeaps(1, heaps);
    commands.SetComputeRootSignature(sys.computeRoot.Get());
    commands.SetComputeRootShaderResourceView(0, slot.tlas->GetGPUVirtualAddress());
    commands.SetComputeRootShaderResourceView(1, rtFrame.surfaceInstancesUpload.Gpu());
    commands.SetComputeRootConstantBufferView(2, rtFrame.constants.Gpu());
    commands.SetComputeRootDescriptorTable(6, gpuSlot(0));
    commands.SetComputeRootDescriptorTable(7, gpuSlot(GeomTableBase));

    const UINT gx = (halfW + 7u) / 8u;
    const UINT gy = (halfH + 7u) / 8u;
    const auto dispatchPass = [&](ComputeStage stage, UINT passIdx, UINT stepSize, UINT passSubIdx) {
        const UINT base = passBase(passIdx);
        const UINT params[4]{stepSize, halfW, halfH, passSubIdx};
        commands.SetComputeRoot32BitConstants(3, 4, params, 0);
        commands.SetComputeRootDescriptorTable(4, gpuSlot(base));
        commands.SetComputeRootDescriptorTable(5, gpuSlot(base + PassSrvCount));
        commands.SetPipelineState(sys.computePipelines[stage].Get());
        commands.Dispatch(gx, gy, 1);
    };

    if (!use(*targets.radianceCache.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.RadCacheWrite"))
        return false;
    if (targets.radianceCacheNeedsClear)
    {
        const UINT base = passBase(10);
        const UINT params[4]{1u, RadianceCacheCells, 1u, 0u};
        commands.SetComputeRoot32BitConstants(3, 4, params, 0);
        commands.SetComputeRootDescriptorTable(4, gpuSlot(base));
        commands.SetComputeRootDescriptorTable(5, gpuSlot(base + PassSrvCount));
        commands.SetPipelineState(sys.computePipelines[StageClearCache].Get());
        commands.Dispatch(RadianceCacheCells / 256u, 1, 1);
        if (!uavBarrier(*targets.radianceCache.Get(), "RT.RadCacheClearSync")) return false;
        targets.radianceCacheNeedsClear = false;
    }

    if (!use(*traceSpecOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.SpecRawWrite")
        || !use(*traceGiOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.GiRawWrite")
        || !use(*targets.hitNormalRaw.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.HitNormWrite")
        || !use(*targets.hitDistRaw.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.HitRawWrite"))
    {
        return false;
    }
    if (slot.timestampHeap) commands.EndQuery(slot.timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 3);
    dispatchPass(StageTraceIndirect, 5, 1, 0);
    if (!uavBarrier(*traceSpecOut, "RT.SpecRawSync")
        || !uavBarrier(*traceGiOut, "RT.GiRawSync")
        || !uavBarrier(*targets.hitNormalRaw.Get(), "RT.HitNormSync")
        || !uavBarrier(*targets.hitDistRaw.Get(), "RT.HitRawSync")
        || !uavBarrier(*targets.radianceCache.Get(), "RT.RadCacheSync"))
    {
        return false;
    }

    if (runSpatialReuse)
    {
        if (!use(*traceSpecOut, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.RestirSpecRead")
            || !use(*traceGiOut, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.RestirGiRead")
            || !use(*targets.hitNormalRaw.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.RestirResRead")
            || !use(*targets.hitDistRaw.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.RestirHitRead"))
        {
            return false;
        }
        if ((runRestirGi && !use(*targets.giReused.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.RestirOutWrite"))
            || (runRestirSpec && !use(*targets.specReused.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.RestirSpecOutWrite")))
        {
            return false;
        }
        const UINT reuseMask = (runRestirGi ? 1u : 0u) | (runRestirSpec ? 2u : 0u);
        dispatchPass(StageReuseIndirectGi, 11, 1, reuseMask);
        if ((runRestirGi && !uavBarrier(*targets.giReused.Get(), "RT.RestirOutSync"))
            || (runRestirSpec && !uavBarrier(*targets.specReused.Get(), "RT.RestirSpecOutSync")))
        {
            return false;
        }
    }
    if (slot.timestampHeap) commands.EndQuery(slot.timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 4);

#if defined(FLARE_ENABLE_RT_DATASET_CAPTURE)
    bool rawReadbackDone = false;
    if (gDatasetCapture && gDatasetCapture->captureIndirect)
    {
        // 在 specPing[0] 复用 transientHalfSlotA 覆盖 specReused 之前先行拷出 activeSpecRaw / activeGiRaw。
        rawReadbackDone = RecordTextureReadback(*device.Get(), commands, states, *activeSpecRaw, gDatasetReadback.rawSpec, text)
            && RecordTextureReadback(*device.Get(), commands, states, *activeGiRaw, gDatasetReadback.rawGi, text);
    }
#endif

    if (rawOnlyMode)
    {
        if (!use(*activeSpecRaw, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, "RT.SpecRawComp")
            || !use(*activeGiRaw, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, "RT.GiRawComp"))
        {
            return false;
        }
    }
    else
    {
        if (!use(*activeSpecRaw, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.SpecRawRead")
            || !use(*activeGiRaw, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.GiRawRead")
            || !use(*targets.hitDistRaw.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.HitRawRead"))
        {
            return false;
        }
        if (!use(*targets.specHistory[prevInd].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.SpecHistRead")
            || !use(*targets.giHistory[prevInd].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.GiHistRead")
            || !use(*targets.hitDistHistory[prevInd].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.HitHistRead")
            || !use(*targets.indirectMoments[prevInd].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.IndMomPrevRead")
            || !use(*targets.specHistory[currInd].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.SpecHistWrite")
            || !use(*targets.giHistory[currInd].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.GiHistWrite")
            || !use(*targets.hitDistHistory[currInd].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.HitHistWrite")
            || !use(*targets.indirectMoments[currInd].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.IndMomWrite"))
        {
            return false;
        }
        dispatchPass(StageTemporalIndirect, 6, 1, 0);
        if (!uavBarrier(*targets.specHistory[currInd].Get(), "RT.SpecHistSync")
            || !uavBarrier(*targets.giHistory[currInd].Get(), "RT.GiHistSync")
            || !uavBarrier(*targets.hitDistHistory[currInd].Get(), "RT.HitHistSync")
            || !uavBarrier(*targets.indirectMoments[currInd].Get(), "RT.IndMomSync")
            || !use(*targets.specHistory[currInd].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.SpecHistCurrRead")
            || !use(*targets.giHistory[currInd].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.GiHistCurrRead")
            || !use(*targets.hitDistHistory[currInd].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.HitHistCurrRead")
            || !use(*targets.indirectMoments[currInd].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.IndMomRead"))
        {
            return false;
        }

        bool usedNeural = false;
        if (rtFrame.statistics.neuralActive && sys.neural && targets.neural
#if defined(FLARE_ENABLE_RT_DATASET_CAPTURE)
            && (!gDatasetCapture || !gDatasetCapture->captureIndirect)
#endif
            )
        {
            usedNeural = RecordD3D12RayTracingNeural(p, *sys.neural, frame, targets, states, currInd, text);
            if (!usedNeural)
            {
                rtFrame.statistics.neuralActive = false;
                p.rayTracingStatistics.neuralActive = false;
                commands.SetDescriptorHeaps(1, heaps);
                commands.SetComputeRootSignature(sys.computeRoot.Get());
                commands.SetComputeRootShaderResourceView(0, slot.tlas->GetGPUVirtualAddress());
                commands.SetComputeRootShaderResourceView(1, rtFrame.surfaceInstancesUpload.Gpu());
                commands.SetComputeRootConstantBufferView(2, rtFrame.constants.Gpu());
                commands.SetComputeRootDescriptorTable(6, gpuSlot(0));
                commands.SetComputeRootDescriptorTable(7, gpuSlot(GeomTableBase));
            }
        }
        if (!usedNeural && (!targets.specPing[1] || !targets.giPing[1]))
            return false;
        if (!usedNeural && targets.specPing[1] && targets.giPing[1])
        {
            const UINT steps[3]{1u, 2u, 4u};
            for (UINT pass = 0; pass < 3; ++pass)
            {
                ID3D12Resource& outSpec = *targets.specPing[pass % 2u].Get();
                ID3D12Resource& outGi = *targets.giPing[pass % 2u].Get();
                if (!use(outSpec, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.SpecATrousWrite")
                    || !use(outGi, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.GiATrousWrite"))
                {
                    return false;
                }
                dispatchPass(StageATrousIndirect, 7u + pass, steps[pass], pass);
                if (!uavBarrier(outSpec, "RT.SpecATrousSync") || !uavBarrier(outGi, "RT.GiATrousSync"))
                    return false;
                const auto nextState = (pass == 2u)
                    ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
                    : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                if (!use(outSpec, nextState, "RT.SpecATrousRead") || !use(outGi, nextState, "RT.GiATrousRead"))
                    return false;
            }
        }
    }

#if defined(FLARE_ENABLE_RT_DATASET_CAPTURE)
    // 离线数据集采集暂存拷贝（仅本地开发工具构建启用，正式发行版完全剔除）。
    if (gDatasetCapture && gDatasetCapture->captureIndirect)
    {
        const auto* cb = reinterpret_cast<const D3D12RayTracingConstants*>(rtFrame.constants.cpu);
        gDatasetReadback.viewFromWorld = cb->viewFromWorld;
        gDatasetReadback.viewFromClip = cb->viewFromClip;
        gDatasetReadback.worldFromView = cb->worldFromView;
        gDatasetReadback.previousClipFromWorld = cb->previousClipFromWorld;
        gDatasetReadback.fullW = width;
        gDatasetReadback.fullH = height;
        gDatasetReadback.halfW = halfW;
        gDatasetReadback.halfH = halfH;
        gDatasetReadback.frameIndex = cb->flags[0];
        gDatasetReadback.captureFlags = cb->extraFlags[1];
        gDatasetReadback.projY = std::abs(cb->clipFromView(1, 1));
        gDatasetReadback.rawOnly = gDatasetCapture->captureRawOnly || rawOnlyMode;
        bool ok = rawReadbackDone;
        if (ok && !gDatasetReadback.rawOnly)
        {
            ok = RecordTextureReadback(*device.Get(), commands, states, *targets.hitDistRaw.Get(), gDatasetReadback.rawHit, text)
                && RecordTextureReadback(*device.Get(), commands, states, *targets.specHistory[currInd].Get(), gDatasetReadback.histSpec, text)
                && RecordTextureReadback(*device.Get(), commands, states, *targets.giHistory[currInd].Get(), gDatasetReadback.histGi, text)
                && RecordTextureReadback(*device.Get(), commands, states, *targets.hitDistHistory[currInd].Get(), gDatasetReadback.histHit, text)
                && RecordTextureReadback(*device.Get(), commands, states, *targets.indirectMoments[currInd].Get(), gDatasetReadback.moments, text)
                && RecordTextureReadback(*device.Get(), commands, states, *targets.specPing[0].Get(), gDatasetReadback.svgfSpec, text)
                && RecordTextureReadback(*device.Get(), commands, states, *targets.giPing[0].Get(), gDatasetReadback.svgfGi, text)
                && RecordTextureReadback(*device.Get(), commands, states, *depthTarget.normal.Get(), gDatasetReadback.fullNormal, text)
                && RecordTextureReadback(*device.Get(), commands, states, *depthTarget.material.Get(), gDatasetReadback.fullMaterial, text);
            gDatasetReadback.hasFullVelocity = ok && (depthTarget.velocity != nullptr)
                && RecordTextureReadback(*device.Get(), commands, states, *depthTarget.velocity.Get(), gDatasetReadback.fullVelocity, text);
        }
        gDatasetReadback.hasPending = ok;
        // 恢复合成所需的着色器读取状态
        if (rawOnlyMode)
        {
            if (!use(*activeSpecRaw, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, "RT.SpecRawRestore")
                || !use(*activeGiRaw, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, "RT.GiRawRestore"))
            {
                return false;
            }
        }
        else if (!use(*targets.specPing[0].Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, "RT.SpecPingRestore")
            || !use(*targets.giPing[0].Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, "RT.GiPingRestore"))
        {
            return false;
        }
    }
#endif

    // 2. 全屏双边升采样与物理能量守恒 HDR 合成。
    if (slot.timestampHeap) commands.EndQuery(slot.timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 5);
    if (!use(*depthTarget.depth.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, "RT.CompDepth")
        || !use(*depthTarget.normal.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, "RT.CompNormal")
        || !use(*depthTarget.material.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, "RT.CompMaterial")
        || !use(rasterColor, D3D12_RESOURCE_STATE_RENDER_TARGET, "RT.CompHDR"))
    {
        return false;
    }

    commands.SetGraphicsRootSignature(sys.compositeRoot.Get());
    commands.SetDescriptorHeaps(1, heaps);
    commands.SetGraphicsRootConstantBufferView(0, rtFrame.constants.Gpu());
    commands.SetGraphicsRootDescriptorTable(1, gpuSlot(CompositeSrvBase));
    commands.SetPipelineState(sys.compositePipeline.Get());
    const D3D12_VIEWPORT vp{0.f, 0.f, float(width), float(height), 0.f, 1.f};
    const D3D12_RECT scissor{0, 0, LONG(width), LONG(height)};
    commands.RSSetViewports(1, &vp);
    commands.RSSetScissorRects(1, &scissor);
    commands.OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    commands.IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    commands.DrawInstanced(3, 1, 0, 0);
    if (slot.timestampHeap && slot.timestampReadback)
    {
        commands.EndQuery(slot.timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 6);
        commands.ResolveQueryData(slot.timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 3, 4,
                                  slot.timestampReadback.Get(), sizeof(UINT64) * 3);
        slot.timestampFence = p.nextFenceValue;
        slot.timestampHadIndirect = true;
    }

    targets.indirectHistoryIndex = currInd;
    ++targets.indirectFrames;
    targets.indirectLastSubmission = p.submittedFrames + 1;
    targets.indirectSceneToken = content.forward->rayTracing.sceneToken;
    return true;
}

bool RecordD3D12RayTracingPreTransparent(D3D12Presentation& p, D3D12FrameContext& frame,
    const D3D12FrameContent& content, ID3D12Resource& rasterColor, ID3D12Resource& rasterDepth,
    UINT width, UINT height, D3D12StateRecording& states, const Localization& text)
{
    if (!frame.rayTracing || !frame.rayTracing->valid || !frame.rayTracing->transparentReflectionsValid
        || !p.rayTracing || !p.depthNormalBuilder || !frame.depthNormals || !frame.depthNormals->hasTransparentPipelines)
    {
        return true;
    }

    auto& sys = *p.rayTracing;
    auto& rtFrame = *frame.rayTracing;
    auto& slot = sys.slots[rtFrame.slotIndex];
    auto& targets = *rtFrame.targets;
    auto& depthTarget = *frame.depthNormals->target;
    if (targets.width != width || targets.height != height
        || !targets.transparentReflection || !targets.transDepth || !targets.transNormal)
    {
        return true;
    }

    ComPtr<ID3D12Device> device;
    if (FAILED(p.queue->GetDevice(IID_PPV_ARGS(device.GetAddressOf())))) return false;
    auto& commands = *p.commandList.Get();
    const auto use = [&](ID3D12Resource& res, D3D12_RESOURCE_STATES desired, const char* pass) {
        return CheckGraphicsResult(states.Use(commands, res, desired, pass), text, "D3D12.StateTrackingFailed");
    };
    const auto uavBarrier = [&](ID3D12Resource& res, const char* pass) {
        return CheckGraphicsResult(states.UavBarrier(commands, res, pass), text, "D3D12.StateTrackingFailed");
    };

    if (slot.timestampHeap) commands.EndQuery(slot.timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 9);
    // 1. 先令 transparentReflection 处于 PIXEL_SHADER_RESOURCE，以满足透明 G-Buffer 绘制阶段已绑描述符表的状态校验。
    if (!use(*targets.transparentReflection.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, "RT.TransReflPreState")
        || !use(rasterDepth, D3D12_RESOURCE_STATE_COPY_SOURCE, "RT.CopyOpaqueDepthToTrans")
        || !use(*targets.transDepth.Get(), D3D12_RESOURCE_STATE_COPY_DEST, "RT.CopyOpaqueDepthToTrans"))
    {
        return false;
    }
    commands.CopyResource(targets.transDepth.Get(), &rasterDepth);

    const auto restoreDepthState = (frame.shading && frame.shading->backdrop)
        ? (D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
        : D3D12_RESOURCE_STATE_DEPTH_READ;
    if (!use(rasterDepth, restoreDepthState, "RT.RestoreOpaqueDepthForTransGbuf")
        || !use(*targets.transDepth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, "RT.TransGbufDepth")
        || !use(*targets.transNormal.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, "RT.TransGbufNormalRough"))
    {
        return false;
    }

    const float zeroPackedSurface[4]{0.f, 0.f, 0.f, 0.f};
    commands.ClearRenderTargetView(targets.transRtv->Cpu(0), zeroPackedSurface, 0, nullptr);
    p.depthNormalBuilder->RecordTransparent(frame, content, commands,
        targets.transRtv->Cpu(0), targets.transDsv->Cpu(0), width, height);

    // 2. 优先直接复用 ShadingExtensions 已拷好的 backdrop->colorCopy，彻底省去透明前第二次全屏 HDR CopyResource！
    ID3D12Resource* transHdrSource = (frame.shading && frame.shading->backdrop && frame.shading->backdrop->colorCopy)
        ? frame.shading->backdrop->colorCopy.Get()
        : nullptr;
    if (!transHdrSource)
    {
        if (!use(rasterColor, D3D12_RESOURCE_STATE_COPY_SOURCE, "RT.TransCopySourceHDR")
            || !use(*targets.sourceHdr.Get(), D3D12_RESOURCE_STATE_COPY_DEST, "RT.TransCopySourceHDR"))
        {
            return false;
        }
        commands.CopyResource(targets.sourceHdr.Get(), &rasterColor);
        transHdrSource = targets.sourceHdr.Get();
    }

    {
        D3D12BarrierBatchScope transBatch(states, commands);
        if (!use(*transHdrSource,
                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                 "RT.TransSourceHdrRead")
            || !use(*depthTarget.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.TransOpaqueDepth")
            || !use(*depthTarget.normal.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.TransOpaqueNormal")
            || (depthTarget.material
                && !use(*depthTarget.material.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.TransOpaqueMat"))
            || !use(*targets.transDepth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.TransDepthRead")
            || !use(*targets.transNormal.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.TransNormalRead")
            || !use(*targets.specPing[0].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.TransRawWrite")
            || !use(*targets.radianceCache.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.TransRadCache")
            || !use(*rtFrame.surfaceInstancesUpload.resource, D3D12_RESOURCE_STATE_GENERIC_READ, "RT.TransSurface")
            || !use(*rtFrame.constants.resource, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, "RT.TransConstants")
            || (rtFrame.polymorphicLightsUpload.resource
                && !use(*rtFrame.polymorphicLightsUpload.resource, D3D12_RESOURCE_STATE_GENERIC_READ, "RT.TransPolyLights")))
        {
            return false;
        }
        for (const auto& m : slot.uniqueMeshes)
        {
            if (!use(*m.vb, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.TransMeshVB")
                || !use(*m.ib, D3D12_RESOURCE_STATE_INDEX_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.TransMeshIB"))
            {
                return false;
            }
            if (m.albedoTex
                && !use(*m.albedoTex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.TransMeshAlbedo"))
            {
                return false;
            }
            if (m.mrTex
                && !use(*m.mrTex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.TransMeshMR"))
            {
                return false;
            }
        }
        if (content.environment)
        {
            for (UINT e = 1; e <= 2; ++e)
            {
                if (content.environmentTextures[e]
                    && !use(*content.environmentTextures[e]->resource.Get(),
                            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                            "RT.TransEnv"))
                {
                    return false;
                }
            }
        }
    }

    const UINT inc = slot.descriptorIncrement;
    const auto heapCpu = slot.descriptors->GetCPUDescriptorHandleForHeapStart();
    const auto heapGpu = slot.descriptors->GetGPUDescriptorHandleForHeapStart();
    auto cpuSlot = [&](UINT idx) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = heapCpu;
        h.ptr += SIZE_T(idx) * inc;
        return h;
    };
    auto gpuSlot = [&](UINT idx) {
        D3D12_GPU_DESCRIPTOR_HANDLE h = heapGpu;
        h.ptr += UINT64(idx) * inc;
        return h;
    };
    const UINT b16 = MeshTableCount + 16u * PassStride;
    const UINT b17 = MeshTableCount + 17u * PassStride;

    const TransDescCacheKey desiredTransKey{
        MakeCommonSceneDescKey(p, content, depthTarget, targets, transHdrSource),
        TrackedResourceSerial(p, targets.transDepth.Get()),
        TrackedResourceSerial(p, targets.transNormal.Get()),
        TrackedResourceSerial(p, targets.transparentReflection.Get()), true};
    if (!(slot.transDescCache == desiredTransKey))
    {
        WriteCommonSceneSrvs(*device.Get(), content, depthTarget, transHdrSource, cpuSlot(b16), inc);
        ClearPassExtraSlots(*device.Get(), cpuSlot(b16), inc, true);
        WriteCommonSceneSrvs(*device.Get(), content, depthTarget, transHdrSource, cpuSlot(b17), inc);
        ClearPassExtraSlots(*device.Get(), cpuSlot(b17), inc, true);

        auto setSrv2d = [&](UINT absSlot, ID3D12Resource* res, DXGI_FORMAT fmt) {
            D3D12_SHADER_RESOURCE_VIEW_DESC d{};
            d.Format = fmt;
            d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            d.Texture2D.MipLevels = 1;
            device->CreateShaderResourceView(res, &d, cpuSlot(absSlot));
        };
        setSrv2d(b16 + 6, targets.transDepth.Get(), DXGI_FORMAT_R32_FLOAT);          // t8 rtInputA (.x = transDepth)
        setSrv2d(b16 + 7, targets.transNormal.Get(), DXGI_FORMAT_R10G10B10A2_UNORM); // t9 rtInputB (octN.xy, rough, valid)

        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView(targets.specPing[0].Get(), nullptr, &uav, cpuSlot(b16 + PassSrvCount + 0));

        D3D12_UNORDERED_ACCESS_VIEW_DESC cacheUav{};
        cacheUav.Format = DXGI_FORMAT_R32_TYPELESS;
        cacheUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        cacheUav.Buffer.NumElements = static_cast<UINT>(RadianceCacheBytes / 4ull);
        cacheUav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device->CreateUnorderedAccessView(targets.radianceCache.Get(), nullptr, &cacheUav, cpuSlot(b16 + PassSrvCount + 4));

        // Pass 17: CSFilterTransparentReflections (读取 specPing[0] + transNormal + transDepth -> 写入半屏 transparentReflection)
        setSrv2d(b17 + 6, targets.specPing[0].Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
        setSrv2d(b17 + 7, targets.transNormal.Get(), DXGI_FORMAT_R10G10B10A2_UNORM);
        setSrv2d(b17 + 8, targets.transDepth.Get(), DXGI_FORMAT_R32_FLOAT);
        device->CreateUnorderedAccessView(targets.transparentReflection.Get(), nullptr, &uav, cpuSlot(b17 + PassSrvCount + 0));
        slot.transDescCache = desiredTransKey;
    }
    WritePassLightsSrv(*device.Get(), rtFrame, cpuSlot(b16 + 16));

    ID3D12DescriptorHeap* heaps[]{slot.descriptors.Get()};
    commands.SetDescriptorHeaps(1, heaps);
    commands.SetComputeRootSignature(sys.computeRoot.Get());
    commands.SetComputeRootShaderResourceView(0, slot.tlas->GetGPUVirtualAddress());
    commands.SetComputeRootShaderResourceView(1, rtFrame.surfaceInstancesUpload.Gpu());
    commands.SetComputeRootConstantBufferView(2, rtFrame.constants.Gpu());
    commands.SetComputeRootDescriptorTable(4, gpuSlot(b16));
    commands.SetComputeRootDescriptorTable(5, gpuSlot(b16 + PassSrvCount));
    commands.SetComputeRootDescriptorTable(6, gpuSlot(0));
    commands.SetComputeRootDescriptorTable(7, gpuSlot(GeomTableBase));
    if (targets.radianceCacheNeedsClear)
    {
        const UINT clearParams[4]{1u, RadianceCacheCells, 1u, 0u};
        commands.SetComputeRoot32BitConstants(3, 4, clearParams, 0);
        commands.SetPipelineState(sys.computePipelines[StageClearCache].Get());
        commands.Dispatch((RadianceCacheCells + 255u) / 256u, 1, 1);
        if (!uavBarrier(*targets.radianceCache.Get(), "RT.TransClearCacheSync")) return false;
        targets.radianceCacheNeedsClear = false;
    }
    const UINT trW = (std::max)(1u, targets.halfWidth);
    const UINT trH = (std::max)(1u, targets.halfHeight);
    const UINT trScale = (std::max)({1u, (width + trW - 1u) / trW, (height + trH - 1u) / trH});
    const UINT params[4]{trScale, trW, trH, 0u};
    commands.SetComputeRoot32BitConstants(3, 4, params, 0);
    commands.SetPipelineState(sys.computePipelines[StageTraceTransparentRefl].Get());
    commands.Dispatch((trW + 7u) / 8u, (trH + 7u) / 8u, 1);

    if (!uavBarrier(*targets.specPing[0].Get(), "RT.TransRawSync")
        || !use(*targets.specPing[0].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "RT.TransRawRead")
        || !use(*targets.transparentReflection.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "RT.TransFilterWrite"))
    {
        return false;
    }
    commands.SetComputeRootDescriptorTable(4, gpuSlot(b17));
    commands.SetComputeRootDescriptorTable(5, gpuSlot(b17 + PassSrvCount));
    commands.SetPipelineState(sys.computePipelines[StageFilterTransparentRefl].Get());
    commands.Dispatch((trW + 7u) / 8u, (trH + 7u) / 8u, 1);

    if (slot.timestampHeap && slot.timestampReadback)
    {
        commands.EndQuery(slot.timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 10);
        commands.ResolveQueryData(slot.timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 9, 2,
                                  slot.timestampReadback.Get(), sizeof(UINT64) * 9);
        slot.timestampFence = p.nextFenceValue;
        slot.timestampHadTransRefl = true;
    }

    if (!uavBarrier(*targets.transparentReflection.Get(), "RT.TransReflSync")
        || !use(*targets.transparentReflection.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, "RT.TransReflGraphicsRead")
        || (transHdrSource != targets.sourceHdr.Get()
            && !use(*transHdrSource, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, "RT.RestoreBackdropColorRead")))
    {
        return false;
    }
    return true;
}
