#pragma once
#include "D3D12Gui.h"
#include "CoreLayer/Math/Math.h"
#include <filesystem>

struct D3D12TaauParams
{
    float jitterX=0.0f,jitterY=0.0f;
    float staticBlend=0.09f,dynamicBlend=0.22f;
    float depthThreshold=0.04f,sharpen=0.35f;
    bool historyValid=false;
    flare::Mat4 currentUnjitteredClipFromWorld=flare::Mat4::Identity();
    flare::Mat4 previousUnjitteredClipFromWorld=flare::Mat4::Identity();
};

// 着色器与不可变描述符由使用它们的帧持有，窗口或视口尺寸变化无需等待整条队列。
// 同时承载 4x SSAA（2x2 空间超采样下采样）与 SM 6.5 TAAU（50%~100% 亚像素时域超分辨率重建）。
struct D3D12SceneCoverage
{
    D3D12GuiTarget samples;
    UINT outputWidth=0,outputHeight=0;
    UINT rasterWidth=0,rasterHeight=0;
    bool taauMode=false;
    bool sm65Fp16Active=false;

    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> views;

    // SM 6.5 TAAU 全输出分辨率历史缓冲与计算/输出管线
    Microsoft::WRL::ComPtr<ID3D12Resource> taauHistoryColor[2];
    Microsoft::WRL::ComPtr<ID3D12Resource> taauHistoryDepth[2];
    Microsoft::WRL::ComPtr<ID3D12RootSignature> taauComputeRoot;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> taauComputePipeline;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> taauOutputRoot;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> taauOutputPipeline;
    UINT historyIndex=0;
    UINT64 frames=0;
    UINT64 lastSubmission=0;

    bool Initialize(D3D12Presentation&,UINT width,UINT height,const std::filesystem::path& shader,const Localization&);
    bool InitializeTaau(D3D12Presentation&,UINT outWidth,UINT outHeight,UINT internalWidth,UINT internalHeight,
        const std::filesystem::path& shader,const Localization&,const D3D12SceneCoverage* reusePipelines=nullptr);
    bool Resolve(D3D12Presentation&,D3D12StateRecording&,ID3D12Resource& color,ID3D12Resource& depth,
        D3D12_CPU_DESCRIPTOR_HANDLE rtv,D3D12_CPU_DESCRIPTOR_HANDLE dsv,const Localization&) const;
    bool ResolveTaau(D3D12Presentation&,D3D12StateRecording&,ID3D12Resource* velocityTexture,
        const D3D12TaauParams& params,ID3D12Resource& color,ID3D12Resource& depth,
        D3D12_CPU_DESCRIPTOR_HANDLE rtv,D3D12_CPU_DESCRIPTOR_HANDLE dsv,const Localization&);
};

bool WriteD3D12TaauShaders(const std::filesystem::path& sourcePath,
    const std::filesystem::path& outputPath,const Localization& text);
