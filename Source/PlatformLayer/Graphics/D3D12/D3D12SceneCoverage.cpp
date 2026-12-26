#include "D3D12SceneCoverage.h"
#include "D3D12Presentation.h"
#include "D3D12Memory.h"
#include "D3D12Shader.h"
#include "D3D12StateTracker.h"
#include "D3D12Result.h"
#include "CoreLayer/Hash.h"
#include "CoreLayer/Math/Projection.h"
#include <dxcapi.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace
{
struct TaauShaderConstants
{
    float inputSize[2]{};
    float invInputSize[2]{};
    float outputSize[2]{};
    float invOutputSize[2]{};
    float jitterPixels[2]{};
    float staticBlend=0.09f;
    float dynamicBlend=0.22f;
    float depthThreshold=0.04f;
    float sharpen=0.35f;
    UINT historyValid=0;
    UINT hasVelocityTex=0;
    flare::Mat4 prevClipFromCurrClip{};
};
static_assert(sizeof(TaauShaderConstants)==32*sizeof(UINT));

constexpr char TaauArtifactMagic[8]{'S','E','T','A','1','\0','\0','\0'};
static constexpr D3D_SHADER_MACRO kTaauOutputMacros[]{{"SE_TAAU_OUTPUT_ONLY","1"},{nullptr,nullptr}};

struct PrebuiltTaauBundle
{
    std::vector<std::uint8_t> cs65;
    std::vector<std::uint8_t> cs51;
    std::vector<std::uint8_t> vs51;
    std::vector<std::uint8_t> ps51;
};

bool ReadShaderSourceBytes(const std::filesystem::path& path,std::vector<char>& out)
{
    std::ifstream file(path,std::ios::binary|std::ios::ate);
    if(!file)return false;
    const auto count=file.tellg();
    if(count<=0||count>4*1024*1024)return false;
    out.resize(static_cast<std::size_t>(count));
    file.seekg(0);
    return bool(file.read(out.data(),count));
}

bool SupportsDeviceSm65Fp16(ID3D12Device& device)
{
    D3D12_FEATURE_DATA_D3D12_OPTIONS4 opt4{};
    D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_5};
    return SUCCEEDED(device.CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS4,&opt4,sizeof(opt4)))
        &&opt4.Native16BitShaderOpsSupported
        &&SUCCEEDED(device.CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL,&sm,sizeof(sm)))
        &&sm.HighestShaderModel>=D3D_SHADER_MODEL_6_5;
}

bool CompileTaauCs65Fp16FromBytes(const std::filesystem::path& shaderPath,std::span<const char> src,std::vector<std::uint8_t>& outDxil)
{
    static DxcCreateInstanceProc cachedCreateInst=[]() -> DxcCreateInstanceProc
    {
        auto findDxcDir=[]() -> std::filesystem::path
        {
            std::array<wchar_t,32768> buf{};
            const DWORD n=SearchPathW(nullptr,L"dxcompiler.dll",nullptr,static_cast<DWORD>(buf.size()),buf.data(),nullptr);
            if(n>0&&n<buf.size())
            {
                const auto dir=std::filesystem::path(buf.data()).parent_path();
                std::error_code ec;
                if(std::filesystem::exists(dir/L"dxil.dll",ec))return dir;
            }
            for(const wchar_t* root:{L"C:\\Program Files (x86)\\Windows Kits\\10\\bin",L"C:\\Program Files\\Windows Kits\\10\\bin"})
            {
                std::error_code ec;
                if(!std::filesystem::exists(root,ec))continue;
                std::filesystem::path best;
                std::wstring bestName;
                for(const auto& entry:std::filesystem::directory_iterator(root,ec))
                {
                    if(!entry.is_directory(ec))continue;
                    const auto name=entry.path().filename().wstring();
                    const auto x64=entry.path()/L"x64";
                    if(std::filesystem::exists(x64/L"dxcompiler.dll",ec)&&std::filesystem::exists(x64/L"dxil.dll",ec)&&name>=bestName)
                    {
                        bestName=name;
                        best=x64;
                    }
                }
                if(!best.empty())return best;
            }
            return {};
        };

        const auto dxcDir=findDxcDir();
        if(dxcDir.empty())return nullptr;
        if(!LoadLibraryExW((dxcDir/L"dxil.dll").c_str(),nullptr,LOAD_WITH_ALTERED_SEARCH_PATH))return nullptr;
        HMODULE mod=LoadLibraryExW((dxcDir/L"dxcompiler.dll").c_str(),nullptr,LOAD_WITH_ALTERED_SEARCH_PATH);
        return mod?reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(mod,"DxcCreateInstance")):nullptr;
    }();
    const auto createInst=cachedCreateInst;
    ComPtr<IDxcUtils> utils;
    ComPtr<IDxcCompiler3> compiler;
    ComPtr<IDxcIncludeHandler> includes;
    if(!createInst
        ||FAILED(createInst(CLSID_DxcUtils,IID_PPV_ARGS(&utils)))
        ||FAILED(createInst(CLSID_DxcCompiler,IID_PPV_ARGS(&compiler)))
        ||FAILED(utils->CreateDefaultIncludeHandler(&includes)))
    {
        return false;
    }

    const std::wstring nameW=shaderPath.filename().wstring();
    const std::wstring incW=shaderPath.parent_path().wstring();
    const wchar_t* args[]{
        nameW.c_str(),
        L"-E",L"CSTaauAccumulate",
        L"-T",L"cs_6_5",
        L"-enable-16bit-types",
        L"-D",L"SE_TAAU_FP16=1",
        L"-HV",L"2018",
        L"-O3",
        L"-WX",
        L"-I",incW.c_str()};
    DxcBuffer buf{src.data(),src.size(),DXC_CP_UTF8};
    ComPtr<IDxcResult> res;
    if(FAILED(compiler->Compile(&buf,args,static_cast<UINT32>(std::size(args)),includes.Get(),IID_PPV_ARGS(&res)))||!res)
        return false;
    HRESULT status=E_FAIL;
    res->GetStatus(&status);
    if(FAILED(status))return false;
    ComPtr<IDxcBlob> dxil;
    if(FAILED(res->GetOutput(DXC_OUT_OBJECT,IID_PPV_ARGS(&dxil),nullptr))||!dxil||dxil->GetBufferSize()==0)
        return false;
    outDxil.resize(dxil->GetBufferSize());
    std::memcpy(outDxil.data(),dxil->GetBufferPointer(),outDxil.size());
    return true;
}

// 优先通过 Windows SDK / 系统自带 dxcompiler.dll + dxil.dll 编译 SM 6.5 原生 FP16 计算核；
// 若运行环境缺失 DXC 或显卡不支持 Native16BitShaderOps，自动无损回退至 D3DCompiler cs_5_1。
bool TryCompileTaauCs65Fp16(ID3D12Device& device,const std::filesystem::path& shaderPath,std::vector<std::uint8_t>& outDxil)
{
    if(!SupportsDeviceSm65Fp16(device))return false;
    std::vector<char> src;
    return ReadShaderSourceBytes(shaderPath,src)&&CompileTaauCs65Fp16FromBytes(shaderPath,src,outDxil);
}

bool TryLoadPrebuiltTaauBundle(const std::filesystem::path& shaderPath,PrebuiltTaauBundle& out)
{
    std::filesystem::path sebin=shaderPath;
    sebin+=L".sebin";
    std::vector<char> raw;
    if(!ReadShaderSourceBytes(sebin,raw)||raw.size()<72+16)return false;
    if(std::memcmp(raw.data(),TaauArtifactMagic,8)!=0)return false;

    const std::string_view embeddedHash(raw.data()+8,64);
    std::vector<char> srcBytes;
    if(ReadShaderSourceBytes(shaderPath,srcBytes))
    {
        const std::string actualHash=flare::Sha256(std::string_view(srcBytes.data(),srcBytes.size()));
        if(actualHash!=embeddedHash)return false;
    }

    std::size_t cursor=72;
    auto readBlob=[&](std::vector<std::uint8_t>& dst) -> bool
    {
        if(cursor+4>raw.size())return false;
        const auto* p=reinterpret_cast<const std::uint8_t*>(raw.data()+cursor);
        const std::uint32_t sz=std::uint32_t(p[0])|(std::uint32_t(p[1])<<8)|(std::uint32_t(p[2])<<16)|(std::uint32_t(p[3])<<24);
        cursor+=4;
        if(sz==0||cursor+sz>raw.size())return false;
        dst.assign(p+4,p+4+sz);
        cursor+=sz;
        return true;
    };
    return readBlob(out.cs65)&&readBlob(out.cs51)&&readBlob(out.vs51)&&readBlob(out.ps51)&&cursor==raw.size();
}

// TAAU 描述符堆固定布局（共 18 槽）：
//   0..4  : Compute SRV Table [prev=0] (inputColor, inputDepth, velocity, histColor0, histDepth0)
//   5..9  : Compute SRV Table [prev=1] (inputColor, inputDepth, velocity, histColor1, histDepth1)
//   10..11: Compute UAV Table [curr=0] (histColor0, histDepth0)
//   12..13: Compute UAV Table [curr=1] (histColor1, histDepth1)
//   14..15: Output PS SRV Table [curr=0] (histColor0, histDepth0)
//   16..17: Output PS SRV Table [curr=1] (histColor1, histDepth1)
enum : UINT
{
    TaauCompSrv0 = 0,
    TaauCompSrv1 = 5,
    TaauCompUav0 = 10,
    TaauCompUav1 = 12,
    TaauOutSrv0  = 14,
    TaauOutSrv1  = 16,
    TaauHeapCount = 18
};

D3D12_CPU_DESCRIPTOR_HANDLE CpuAt(D3D12_CPU_DESCRIPTOR_HANDLE base,UINT inc,UINT idx)
{
    base.ptr+=static_cast<SIZE_T>(inc)*idx;
    return base;
}
D3D12_GPU_DESCRIPTOR_HANDLE GpuAt(D3D12_GPU_DESCRIPTOR_HANDLE base,UINT inc,UINT idx)
{
    base.ptr+=static_cast<UINT64>(inc)*idx;
    return base;
}
}

bool D3D12SceneCoverage::Initialize(D3D12Presentation& p,UINT width,UINT height,const std::filesystem::path& shader,const Localization& text)
{
    const auto check=[&](HRESULT hr){return CheckGraphicsResult(hr,text,"D3D12.SceneCoverageFailed");};
    if(!width||!height||width>D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION/2||height>D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION/2)return check(E_INVALIDARG);
    taauMode=false;
    sm65Fp16Active=false;
    outputWidth=width;outputHeight=height;
    rasterWidth=width*2;rasterHeight=height*2;
    ComPtr<ID3D12Device> device;
    if(!check(p.queue->GetDevice(IID_PPV_ARGS(&device)))||
        !CreateD3D12GuiTarget(p,{rasterWidth,rasterHeight,true,false,flare::rhi::TextureFormat::Rgba16Float},samples,text,nullptr,true))return false;
    D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,2,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
    if(!check(device->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&views))))return false;
    auto cpu=views->GetCPUDescriptorHandleForHeapStart();
    device->CopyDescriptorsSimple(1,cpu,samples.color.views->Cpu(1),heap.Type);
    cpu.ptr+=device->GetDescriptorHandleIncrementSize(heap.Type);
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};srv.Format=DXGI_FORMAT_R32_FLOAT;srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;srv.Texture2D.MipLevels=1;
    device->CreateShaderResourceView(samples.depth.Get(),&srv,cpu);
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,2,0,0,0};
    D3D12_ROOT_PARAMETER table{};table.ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    table.DescriptorTable={1,&range};table.ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC signature{1,&table,0,nullptr,D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> blob,errors,vs,ps;
    if(!check(D3D12SerializeRootSignature(&signature,D3D_ROOT_SIGNATURE_VERSION_1,&blob,&errors))||
        !check(device->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&root)))||
        !CompileD3D12Shader(shader,"VSMain","vs_5_1",vs,text)||!CompileD3D12Shader(shader,"PSMain","ps_5_1",ps,text))return false;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};desc.pRootSignature=root.Get();
    desc.VS={vs->GetBufferPointer(),vs->GetBufferSize()};desc.PS={ps->GetBufferPointer(),ps->GetBufferSize()};
    desc.SampleDesc.Count=1;desc.SampleMask=UINT_MAX;desc.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;desc.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;desc.RasterizerState.DepthClipEnable=TRUE;
    desc.NumRenderTargets=1;desc.RTVFormats[0]=DXGI_FORMAT_R16G16B16A16_FLOAT;desc.DSVFormat=DXGI_FORMAT_D32_FLOAT;
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask=D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.DepthStencilState.DepthEnable=TRUE;desc.DepthStencilState.DepthWriteMask=D3D12_DEPTH_WRITE_MASK_ALL;desc.DepthStencilState.DepthFunc=D3D12_COMPARISON_FUNC_ALWAYS;
    return check(device->CreateGraphicsPipelineState(&desc,IID_PPV_ARGS(&pipeline)));
}

bool D3D12SceneCoverage::InitializeTaau(D3D12Presentation& p,UINT outW,UINT outH,UINT inW,UINT inH,
    const std::filesystem::path& shader,const Localization& text,const D3D12SceneCoverage* reusePipelines)
{
    const auto check=[&](HRESULT hr){return CheckGraphicsResult(hr,text,"D3D12.SceneCoverageFailed");};
    if(!outW||!outH||!inW||!inH||outW>D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION||outH>D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION
        ||inW>D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION||inH>D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)
        return check(E_INVALIDARG);

    taauMode=true;
    outputWidth=outW;outputHeight=outH;
    rasterWidth=inW;rasterHeight=inH;
    historyIndex=0;frames=0;lastSubmission=0;

    ComPtr<ID3D12Device> device;
    if(!check(p.queue->GetDevice(IID_PPV_ARGS(&device)))
        ||!CreateD3D12GuiTarget(p,{inW,inH,true,false,flare::rhi::TextureFormat::Rgba16Float},samples,text,nullptr,true))
        return false;

    D3D12_RESOURCE_DESC histColorDesc{};
    histColorDesc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    histColorDesc.Width=outW;histColorDesc.Height=outH;
    histColorDesc.DepthOrArraySize=histColorDesc.MipLevels=1;
    histColorDesc.Format=DXGI_FORMAT_R16G16B16A16_FLOAT;
    histColorDesc.SampleDesc={1,0};
    histColorDesc.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    D3D12_RESOURCE_DESC histDepthDesc=histColorDesc;
    histDepthDesc.Format=DXGI_FORMAT_R32_FLOAT;

    for(UINT i=0;i<2;++i)
    {
        if(!check(p.memory->Create(histColorDesc,D3D12_RESOURCE_STATE_COMMON,nullptr,taauHistoryColor[i],
            i?"Taau.HistoryColorB":"Taau.HistoryColorA")))return false;
        if(!check(p.memory->Create(histDepthDesc,D3D12_RESOURCE_STATE_COMMON,nullptr,taauHistoryDepth[i],
            i?"Taau.HistoryDepthB":"Taau.HistoryDepthA")))return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,TaauHeapCount,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
    if(!check(device->CreateDescriptorHeap(&heapDesc,IID_PPV_ARGS(&views))))return false;
    const UINT inc=device->GetDescriptorHandleIncrementSize(heapDesc.Type);
    const auto cpu=views->GetCPUDescriptorHandleForHeapStart();

    D3D12_SHADER_RESOURCE_VIEW_DESC colorSrv{};
    colorSrv.Format=DXGI_FORMAT_R16G16B16A16_FLOAT;colorSrv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
    colorSrv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;colorSrv.Texture2D.MipLevels=1;

    D3D12_SHADER_RESOURCE_VIEW_DESC depthSrv=colorSrv;
    depthSrv.Format=DXGI_FORMAT_R32_FLOAT;

    D3D12_SHADER_RESOURCE_VIEW_DESC nullVelSrv=colorSrv;
    nullVelSrv.Format=DXGI_FORMAT_R16G16_FLOAT;

    D3D12_UNORDERED_ACCESS_VIEW_DESC colorUav{};
    colorUav.Format=DXGI_FORMAT_R16G16B16A16_FLOAT;colorUav.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;

    D3D12_UNORDERED_ACCESS_VIEW_DESC depthUav{};
    depthUav.Format=DXGI_FORMAT_R32_FLOAT;depthUav.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;

    for(UINT pIdx=0;pIdx<2;++pIdx)
    {
        const UINT base=pIdx?TaauCompSrv1:TaauCompSrv0;
        device->CopyDescriptorsSimple(1,CpuAt(cpu,inc,base+0),samples.color.views->Cpu(1),heapDesc.Type);
        device->CreateShaderResourceView(samples.depth.Get(),&depthSrv,CpuAt(cpu,inc,base+1));
        device->CreateShaderResourceView(nullptr,&nullVelSrv,CpuAt(cpu,inc,base+2));
        device->CreateShaderResourceView(taauHistoryColor[pIdx].Get(),&colorSrv,CpuAt(cpu,inc,base+3));
        device->CreateShaderResourceView(taauHistoryDepth[pIdx].Get(),&depthSrv,CpuAt(cpu,inc,base+4));

        const UINT uavBase=pIdx?TaauCompUav1:TaauCompUav0;
        device->CreateUnorderedAccessView(taauHistoryColor[pIdx].Get(),nullptr,&colorUav,CpuAt(cpu,inc,uavBase+0));
        device->CreateUnorderedAccessView(taauHistoryDepth[pIdx].Get(),nullptr,&depthUav,CpuAt(cpu,inc,uavBase+1));

        const UINT outBase=pIdx?TaauOutSrv1:TaauOutSrv0;
        device->CreateShaderResourceView(taauHistoryColor[pIdx].Get(),&colorSrv,CpuAt(cpu,inc,outBase+0));
        device->CreateShaderResourceView(taauHistoryDepth[pIdx].Get(),&depthSrv,CpuAt(cpu,inc,outBase+1));
    }

    if(reusePipelines&&reusePipelines->taauMode&&reusePipelines->taauComputeRoot&&reusePipelines->taauComputePipeline
        &&reusePipelines->taauOutputRoot&&reusePipelines->taauOutputPipeline)
    {
        taauComputeRoot=reusePipelines->taauComputeRoot;
        taauComputePipeline=reusePipelines->taauComputePipeline;
        taauOutputRoot=reusePipelines->taauOutputRoot;
        taauOutputPipeline=reusePipelines->taauOutputPipeline;
        sm65Fp16Active=reusePipelines->sm65Fp16Active;
        return true;
    }

    // 1. Compute Root Signature & PSO (SM 6.5 FP16 优先，自动回退 SM 5.1)
    D3D12_DESCRIPTOR_RANGE compSrvRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,5,0,0,D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND};
    D3D12_DESCRIPTOR_RANGE compUavRange{D3D12_DESCRIPTOR_RANGE_TYPE_UAV,2,0,0,D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND};
    D3D12_ROOT_PARAMETER compParams[3]{};
    compParams[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    compParams[0].Constants={0,0,sizeof(TaauShaderConstants)/sizeof(UINT)};
    compParams[0].ShaderVisibility=D3D12_SHADER_VISIBILITY_ALL;
    compParams[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    compParams[1].DescriptorTable={1,&compSrvRange};
    compParams[1].ShaderVisibility=D3D12_SHADER_VISIBILITY_ALL;
    compParams[2].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    compParams[2].DescriptorTable={1,&compUavRange};
    compParams[2].ShaderVisibility=D3D12_SHADER_VISIBILITY_ALL;

    D3D12_STATIC_SAMPLER_DESC linearSampler{};
    linearSampler.Filter=D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    linearSampler.AddressU=linearSampler.AddressV=linearSampler.AddressW=D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    linearSampler.ComparisonFunc=D3D12_COMPARISON_FUNC_ALWAYS;
    linearSampler.MaxLOD=D3D12_FLOAT32_MAX;
    linearSampler.ShaderVisibility=D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC compSigDesc{3,compParams,1,&linearSampler,D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> compSigBlob,errors;
    if(!check(D3D12SerializeRootSignature(&compSigDesc,D3D_ROOT_SIGNATURE_VERSION_1,&compSigBlob,&errors))
        ||!check(device->CreateRootSignature(0,compSigBlob->GetBufferPointer(),compSigBlob->GetBufferSize(),IID_PPV_ARGS(&taauComputeRoot))))
        return false;

    PrebuiltTaauBundle prebuilt;
    const bool hasPrebuilt=TryLoadPrebuiltTaauBundle(shader,prebuilt);

    std::vector<std::uint8_t> cs65Bytes;
    ComPtr<ID3DBlob> cs51Blob;
    D3D12_COMPUTE_PIPELINE_STATE_DESC compPso{};
    compPso.pRootSignature=taauComputeRoot.Get();
    if(hasPrebuilt)
    {
        sm65Fp16Active=SupportsDeviceSm65Fp16(*device.Get())&&!prebuilt.cs65.empty();
        const auto& chosen=sm65Fp16Active?prebuilt.cs65:prebuilt.cs51;
        compPso.CS={chosen.data(),chosen.size()};
    }
    else if(TryCompileTaauCs65Fp16(*device.Get(),shader,cs65Bytes))
    {
        sm65Fp16Active=true;
        compPso.CS={cs65Bytes.data(),cs65Bytes.size()};
    }
    else
    {
        sm65Fp16Active=false;
        if(!CompileD3D12Shader(shader,"CSTaauAccumulate","cs_5_1",cs51Blob,text))return false;
        compPso.CS={cs51Blob->GetBufferPointer(),cs51Blob->GetBufferSize()};
    }
    if(!check(device->CreateComputePipelineState(&compPso,IID_PPV_ARGS(&taauComputePipeline))))return false;

    // 2. Output RCAS + Depth Graphics Root Signature & PSO
    D3D12_DESCRIPTOR_RANGE outSrvRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,2,3,0,D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND};
    D3D12_ROOT_PARAMETER outParams[2]{};
    outParams[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    outParams[0].Constants={0,0,sizeof(TaauShaderConstants)/sizeof(UINT)};
    outParams[0].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    outParams[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    outParams[1].DescriptorTable={1,&outSrvRange};
    outParams[1].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC outSigDesc{2,outParams,0,nullptr,D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> outSigBlob,vsBlob,psBlob;
    if(!check(D3D12SerializeRootSignature(&outSigDesc,D3D_ROOT_SIGNATURE_VERSION_1,&outSigBlob,&errors))
        ||!check(device->CreateRootSignature(0,outSigBlob->GetBufferPointer(),outSigBlob->GetBufferSize(),IID_PPV_ARGS(&taauOutputRoot))))
        return false;
    if(!hasPrebuilt)
    {
        if(!CompileD3D12Shader(shader,"VSMain","vs_5_1",vsBlob,text,0,kTaauOutputMacros)
            ||!CompileD3D12Shader(shader,"PSTaauOutput","ps_5_1",psBlob,text,0,kTaauOutputMacros))
            return false;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC gfxDesc{};
    gfxDesc.pRootSignature=taauOutputRoot.Get();
    if(hasPrebuilt)
    {
        gfxDesc.VS={prebuilt.vs51.data(),prebuilt.vs51.size()};
        gfxDesc.PS={prebuilt.ps51.data(),prebuilt.ps51.size()};
    }
    else
    {
        gfxDesc.VS={vsBlob->GetBufferPointer(),vsBlob->GetBufferSize()};
        gfxDesc.PS={psBlob->GetBufferPointer(),psBlob->GetBufferSize()};
    }
    gfxDesc.SampleDesc={1,0};gfxDesc.SampleMask=UINT_MAX;
    gfxDesc.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    gfxDesc.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;
    gfxDesc.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;
    gfxDesc.RasterizerState.DepthClipEnable=TRUE;
    gfxDesc.NumRenderTargets=1;
    gfxDesc.RTVFormats[0]=DXGI_FORMAT_R16G16B16A16_FLOAT;
    gfxDesc.DSVFormat=DXGI_FORMAT_D32_FLOAT;
    gfxDesc.BlendState.RenderTarget[0].RenderTargetWriteMask=D3D12_COLOR_WRITE_ENABLE_ALL;
    gfxDesc.DepthStencilState.DepthEnable=TRUE;
    gfxDesc.DepthStencilState.DepthWriteMask=D3D12_DEPTH_WRITE_MASK_ALL;
    gfxDesc.DepthStencilState.DepthFunc=D3D12_COMPARISON_FUNC_ALWAYS;
    return check(device->CreateGraphicsPipelineState(&gfxDesc,IID_PPV_ARGS(&taauOutputPipeline)));
}

bool D3D12SceneCoverage::Resolve(D3D12Presentation& p,D3D12StateRecording& states,ID3D12Resource& color,ID3D12Resource& depth,
    D3D12_CPU_DESCRIPTOR_HANDLE rtv,D3D12_CPU_DESCRIPTOR_HANDLE dsv,const Localization& text) const
{
    auto& cmd=*p.commandList.Get();
    const auto use=[&](ID3D12Resource& r,D3D12_RESOURCE_STATES s){return CheckGraphicsResult(states.Use(cmd,r,s,"SceneCoverageResolve"),text,"D3D12.StateTrackingFailed");};
    if(!use(*samples.color.resource.Get(),D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)||!use(*samples.depth.Get(),D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
        ||!use(color,D3D12_RESOURCE_STATE_RENDER_TARGET)||!use(depth,D3D12_RESOURCE_STATE_DEPTH_WRITE))return false;
    cmd.SetGraphicsRootSignature(root.Get());cmd.SetPipelineState(pipeline.Get());
    ID3D12DescriptorHeap* heaps[]{views.Get()};cmd.SetDescriptorHeaps(1,heaps);cmd.SetGraphicsRootDescriptorTable(0,views->GetGPUDescriptorHandleForHeapStart());
    const UINT w=outputWidth?outputWidth:(samples.color.width/2),h=outputHeight?outputHeight:(samples.color.height/2);
    const D3D12_VIEWPORT viewport{0,0,float(w),float(h),0,1};const D3D12_RECT scissor{0,0,LONG(w),LONG(h)};
    cmd.RSSetViewports(1,&viewport);cmd.RSSetScissorRects(1,&scissor);cmd.OMSetRenderTargets(1,&rtv,FALSE,&dsv);
    cmd.IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);cmd.DrawInstanced(3,1,0,0);return true;
}

bool D3D12SceneCoverage::ResolveTaau(D3D12Presentation& p,D3D12StateRecording& states,ID3D12Resource* velocityTexture,
    const D3D12TaauParams& params,ID3D12Resource& color,ID3D12Resource& depth,
    D3D12_CPU_DESCRIPTOR_HANDLE rtv,D3D12_CPU_DESCRIPTOR_HANDLE dsv,const Localization& text)
{
    if(!taauMode||!taauComputePipeline||!taauOutputPipeline)return false;
    ComPtr<ID3D12Device> device;
    if(FAILED(p.queue->GetDevice(IID_PPV_ARGS(&device))))return false;

    auto& cmd=*p.commandList.Get();
    const auto use=[&](ID3D12Resource& r,D3D12_RESOURCE_STATES s){return CheckGraphicsResult(states.Use(cmd,r,s,"TaauResolve"),text,"D3D12.StateTrackingFailed");};
    const auto uavBarrier=[&](ID3D12Resource& r){return CheckGraphicsResult(states.UavBarrier(cmd,r,"TaauBarrier"),text,"D3D12.StateTrackingFailed");};

    const UINT prev=historyIndex,curr=1u-prev;
    const UINT inc=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const auto cpu=views->GetCPUDescriptorHandleForHeapStart();
    const auto gpu=views->GetGPUDescriptorHandleForHeapStart();

    ID3D12Resource* validVel=nullptr;
    if(velocityTexture)
    {
        const auto vd=velocityTexture->GetDesc();
        if(vd.Width==rasterWidth&&vd.Height==rasterHeight&&vd.Format==DXGI_FORMAT_R16G16_FLOAT)
            validVel=velocityTexture;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC velSrv{};
    velSrv.Format=DXGI_FORMAT_R16G16_FLOAT;velSrv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
    velSrv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;velSrv.Texture2D.MipLevels=1;
    device->CreateShaderResourceView(validVel,&velSrv,CpuAt(cpu,inc,(prev?TaauCompSrv1:TaauCompSrv0)+2u));

    {
        D3D12BarrierBatchScope batch(states,cmd);
        if(!use(*samples.color.resource.Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
            ||!use(*samples.depth.Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
            ||(validVel&&!use(*validVel,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))
            ||!use(*taauHistoryColor[prev].Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
            ||!use(*taauHistoryDepth[prev].Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
            ||!use(*taauHistoryColor[curr].Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
            ||!use(*taauHistoryDepth[curr].Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
            return false;
    }

    TaauShaderConstants cb{};
    cb.inputSize[0]=float(rasterWidth);cb.inputSize[1]=float(rasterHeight);
    cb.invInputSize[0]=1.0f/float(rasterWidth);cb.invInputSize[1]=1.0f/float(rasterHeight);
    cb.outputSize[0]=float(outputWidth);cb.outputSize[1]=float(outputHeight);
    cb.invOutputSize[0]=1.0f/float(outputWidth);cb.invOutputSize[1]=1.0f/float(outputHeight);
    cb.jitterPixels[0]=params.jitterX;cb.jitterPixels[1]=params.jitterY;
    cb.staticBlend=std::clamp(params.staticBlend,0.01f,1.0f);
    cb.dynamicBlend=std::clamp(params.dynamicBlend,0.02f,1.0f);
    cb.depthThreshold=std::clamp(params.depthThreshold,0.002f,0.5f);
    cb.sharpen=std::clamp(params.sharpen,0.0f,1.5f);
    cb.historyValid=(params.historyValid&&frames>0&&lastSubmission==p.submittedFrames)?1u:0u;
    cb.hasVelocityTex=validVel?1u:0u;
    if(const auto invCurr=flare::Inverse(params.currentUnjitteredClipFromWorld))
        cb.prevClipFromCurrClip=params.previousUnjitteredClipFromWorld*(*invCurr);
    else
        cb.prevClipFromCurrClip=flare::Mat4::Identity();

    ID3D12DescriptorHeap* heaps[]{views.Get()};
    cmd.SetDescriptorHeaps(1,heaps);

    // 1. SM 6.5 时域超分辨率累积
    cmd.SetComputeRootSignature(taauComputeRoot.Get());
    cmd.SetComputeRoot32BitConstants(0,sizeof(TaauShaderConstants)/sizeof(UINT),&cb,0);
    cmd.SetComputeRootDescriptorTable(1,GpuAt(gpu,inc,prev?TaauCompSrv1:TaauCompSrv0));
    cmd.SetComputeRootDescriptorTable(2,GpuAt(gpu,inc,curr?TaauCompUav1:TaauCompUav0));
    cmd.SetPipelineState(taauComputePipeline.Get());
    cmd.Dispatch((outputWidth+7u)/8u,(outputHeight+7u)/8u,1u);

    {
        D3D12BarrierBatchScope batch(states,cmd);
        if(!uavBarrier(*taauHistoryColor[curr].Get())
            ||!uavBarrier(*taauHistoryDepth[curr].Get())
            ||!use(*taauHistoryColor[curr].Get(),D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
            ||!use(*taauHistoryDepth[curr].Get(),D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
            ||!use(color,D3D12_RESOURCE_STATE_RENDER_TARGET)
            ||!use(depth,D3D12_RESOURCE_STATE_DEPTH_WRITE))
            return false;
    }

    // 2. 全屏 RCAS 防振铃锐化输出至 sceneHdr + 同步写回 D32F sceneDepth
    cmd.SetGraphicsRootSignature(taauOutputRoot.Get());
    cmd.SetPipelineState(taauOutputPipeline.Get());
    cmd.SetGraphicsRoot32BitConstants(0,sizeof(TaauShaderConstants)/sizeof(UINT),&cb,0);
    cmd.SetGraphicsRootDescriptorTable(1,GpuAt(gpu,inc,curr?TaauOutSrv1:TaauOutSrv0));
    const D3D12_VIEWPORT vp{0.f,0.f,float(outputWidth),float(outputHeight),0.f,1.f};
    const D3D12_RECT sc{0,0,LONG(outputWidth),LONG(outputHeight)};
    cmd.RSSetViewports(1,&vp);cmd.RSSetScissorRects(1,&sc);
    cmd.OMSetRenderTargets(1,&rtv,FALSE,&dsv);
    cmd.IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cmd.DrawInstanced(3,1,0,0);

    historyIndex=curr;
    ++frames;
    lastSubmission=p.submittedFrames+1;
    return true;
}

bool WriteD3D12TaauShaders(const std::filesystem::path& sourcePath,const std::filesystem::path& outputPath,const Localization& text)
{
    std::vector<char> src;
    if(!ReadShaderSourceBytes(sourcePath,src))return false;
    const std::string sha256=flare::Sha256(std::string_view(src.data(),src.size()));
    if(sha256.size()!=64)return false;

    std::vector<std::uint8_t> cs65;
    ComPtr<ID3DBlob> cs51,vs51,ps51;
    if(!CompileTaauCs65Fp16FromBytes(sourcePath,src,cs65)
        ||!CompileD3D12Shader(sourcePath,"CSTaauAccumulate","cs_5_1",cs51,text)
        ||!CompileD3D12Shader(sourcePath,"VSMain","vs_5_1",vs51,text,0,kTaauOutputMacros)
        ||!CompileD3D12Shader(sourcePath,"PSTaauOutput","ps_5_1",ps51,text,0,kTaauOutputMacros))
    {
        return false;
    }

    std::vector<std::uint8_t> payload;
    payload.insert(payload.end(),TaauArtifactMagic,TaauArtifactMagic+8);
    payload.insert(payload.end(),sha256.begin(),sha256.end());
    auto appendBlob=[&](const void* ptr,std::size_t sz)
    {
        const auto n=static_cast<std::uint32_t>(sz);
        payload.push_back(static_cast<std::uint8_t>(n&0xFFu));
        payload.push_back(static_cast<std::uint8_t>((n>>8)&0xFFu));
        payload.push_back(static_cast<std::uint8_t>((n>>16)&0xFFu));
        payload.push_back(static_cast<std::uint8_t>((n>>24)&0xFFu));
        const auto* b=static_cast<const std::uint8_t*>(ptr);
        payload.insert(payload.end(),b,b+sz);
    };
    appendBlob(cs65.data(),cs65.size());
    appendBlob(cs51->GetBufferPointer(),cs51->GetBufferSize());
    appendBlob(vs51->GetBufferPointer(),vs51->GetBufferSize());
    appendBlob(ps51->GetBufferPointer(),ps51->GetBufferSize());

    auto atomicWrite=[](const std::filesystem::path& dst,const void* data,std::size_t bytes) -> bool
    {
        std::error_code ec;
        std::filesystem::create_directories(dst.parent_path(),ec);
        std::filesystem::path tmp=dst;
        tmp+=L".tmp."+std::to_wstring(GetCurrentProcessId());
        {
            std::ofstream out(tmp,std::ios::binary|std::ios::trunc);
            if(!out)return false;
            out.write(static_cast<const char*>(data),static_cast<std::streamsize>(bytes));
            if(!out)return false;
        }
        std::filesystem::rename(tmp,dst,ec);
        if(ec)
        {
            std::filesystem::remove(dst,ec);
            ec.clear();
            std::filesystem::rename(tmp,dst,ec);
        }
        return !ec;
    };

    const std::string manifest="{\n  \"format\": \"SETA1\",\n  \"sourceSha256\": \""+sha256+"\",\n  \"cs65Bytes\": "
        +std::to_string(cs65.size())+",\n  \"cs51Bytes\": "+std::to_string(cs51->GetBufferSize())+"\n}\n";
    std::filesystem::path manifestPath=outputPath;
    manifestPath+=L".json";
    return atomicWrite(manifestPath,manifest.data(),manifest.size())
        &&atomicWrite(outputPath,payload.data(),payload.size());
}
