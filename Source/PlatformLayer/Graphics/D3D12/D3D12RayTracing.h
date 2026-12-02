#pragma once

#include "D3D12DepthNormals.h"
#include "D3D12UploadArena.h"
#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <vector>

struct D3D12Context;

struct alignas(16) D3D12RayTracingInstanceData
{
    flare::Vec4 worldRow0;
    flare::Vec4 worldRow1;
    flare::Vec4 worldRow2;
    flare::Vec4 normalRow0;
    flare::Vec4 normalRow1;
    flare::Vec4 normalRow2;
    flare::Vec4 baseColor;
    flare::Vec4 materialParams;
    std::array<std::uint32_t, 4> meshMeta{};
};
static_assert(sizeof(D3D12RayTracingInstanceData) == 144);

struct alignas(16) D3D12RayTracingConstants
{
    flare::Mat4 viewFromWorld;
    flare::Mat4 clipFromView;
    flare::Mat4 viewFromClip;
    flare::Mat4 worldFromView;
    flare::Mat4 previousClipFromWorld;
    flare::Vec4 viewport;
    flare::Vec4 halfViewport;
    flare::Vec4 visViewport;
    flare::Vec4 sunDirection;
    flare::Vec4 sunRadiance;
    flare::Vec4 skyZenith;
    flare::Vec4 skyHorizon;
    flare::Vec4 skyGround;
    flare::Vec4 strengths;
    flare::Vec4 tracingParams;
    flare::Vec4 temporalParams;
    std::array<std::uint32_t, 4> flags{};
    std::array<std::uint32_t, 4> indirectFlags{};
    std::array<std::uint32_t, 4> extraFlags{}; // x=denoiserMode, y=captureFlags, z=visScale, w=cacheFrame
    std::array<flare::Vec4, 8> pointPosRange{};
    std::array<flare::Vec4, 8> pointRadiance{};
    std::array<flare::Vec4, 8> localPosRange{};
    std::array<flare::Vec4, 8> localRadiance{};
    std::array<flare::Vec4, 8> localDirection{};
    std::array<flare::Vec4, 8> localCone{};
};
static_assert(sizeof(D3D12RayTracingConstants) == 1312);

struct D3D12RayTracingNeuralTargets;

struct D3D12RayTracingTargets
{
    Microsoft::WRL::ComPtr<ID3D12Resource> visibility; // RG16_FLOAT (AO, SunShadow) at raster width x height
    std::shared_ptr<D3D12DescriptorRange> visibilityGraphicsSrv;
    Microsoft::WRL::ComPtr<ID3D12Resource> visRaw;
    Microsoft::WRL::ComPtr<ID3D12Resource> visScratch;
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> visHistory;
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> visMoments;

    Microsoft::WRL::ComPtr<ID3D12Resource> sourceHdr;
    Microsoft::WRL::ComPtr<ID3D12Resource> specRaw;
    Microsoft::WRL::ComPtr<ID3D12Resource> giRaw;
    Microsoft::WRL::ComPtr<ID3D12Resource> hitDistRaw;
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> indirectMoments;
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> specHistory;
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> giHistory;
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> hitDistHistory;
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> specPing;
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> giPing;
    Microsoft::WRL::ComPtr<ID3D12Resource> radianceCache; // 65536 * 16B = 1 MiB L2-resident world-space hash cache
    std::shared_ptr<D3D12RayTracingNeuralTargets> neural;

    UINT width = 0, height = 0, visWidth = 0, visHeight = 0, halfWidth = 0, halfHeight = 0;
    UINT visScale = 1;
    UINT visHistoryIndex = 0, indirectHistoryIndex = 0;
    UINT64 visFrames = 0, indirectFrames = 0;
    UINT64 visLastSubmission = 0, indirectLastSubmission = 0;
    UINT64 visSceneToken = 0, indirectSceneToken = 0;
    UINT64 allocatedBytes = 0;
    bool radianceCacheNeedsClear = true;
};

struct D3D12RayTracingSystem;

struct D3D12RayTracingFrame
{
    std::shared_ptr<D3D12RayTracingTargets> targets;
    D3D12UploadSlice constants;
    D3D12UploadSlice tlasInstancesUpload;
    D3D12UploadSlice surfaceInstancesUpload;
    bool valid = false;
    bool visibilityValid = false;
    bool aoValid = false;
    bool shadowsValid = false;
    bool allShadowCastersTraced = false;
    bool indirectValid = false;
    bool reflectionsValid = false;
    bool giValid = false;
    UINT slotIndex = 0;
    UINT instanceCount = 0;
    UINT uniqueMeshCount = 0;
    flare::rhi::RayTracingStatistics statistics;
};

bool WriteD3D12RayTracingShaders(const std::filesystem::path& sourcePath,
    const std::filesystem::path& outputPath, const Localization& text);

bool ValidD3D12RayTracingSettings(const flare::rhi::RayTracingSettings& settings);

D3D12_CPU_DESCRIPTOR_HANDLE GetD3D12RayTracingVisibilityView(const D3D12FrameContext& frame);

void SyncD3D12RayTracingScreenFallback(D3D12FrameContext& frame);

void ResetD3D12RayTracingTargets(D3D12Presentation& presentation);

#if defined(FLARE_ENABLE_RT_DATASET_CAPTURE)
// 离线训练数据采集钩子（仅本地开发工具构建启用，正式发行版完全剔除）。
struct D3D12RayTracingDatasetCapture
{
    bool lockSubpixelPhase = false;
    std::uint32_t lockedPhase = 0;
    bool disableCacheWrite = false;
    bool captureIndirect = false;
    bool captureVisibility = false;
    bool captureRawOnly = false; // 仅读回 rawGi/rawSpec 或 visRaw，加速 256~512 SPP 真值累积
    UINT halfWidth = 0, halfHeight = 0;
    std::vector<float> rawGi;       // [halfW * halfH * 3]
    std::vector<float> rawSpec;     // [halfW * halfH * 3]
    std::vector<float> svgfGi;      // [halfW * halfH * 3]
    std::vector<float> svgfSpec;    // [halfW * halfH * 3]
    std::vector<float> feat16;      // [16 * halfW * halfH] (NCHW，含 c14 运动速度与 c15 命中深度跳变)

    // 阶段 1 可见性（太阳软阴影 + RTAO）离线采集输出
    UINT visWidth = 0, visHeight = 0, visQuarterW = 0, visQuarterH = 0;
    std::vector<float> visRawAo;     // [visW * visH]
    std::vector<float> visRawSh;     // [visW * visH]
    std::vector<float> visHist4;     // [4 * visW * visH] (NCHW: ao, sh, z, histLen)
    std::vector<float> visMom4;      // [4 * visW * visH] (NCHW: var, penumbra, octNx, octNy)
    std::vector<float> visSvgfAo;    // [visW * visH]
    std::vector<float> visSvgfSh;    // [visW * visH]
    std::vector<float> visX8Quarter; // [8 * evenQW * evenQH] (NCHW，与 CSVisConv0 GatherVisQuarter8 等价)
};

void SetD3D12RayTracingDatasetCapture(D3D12RayTracingDatasetCapture* capture) noexcept;
bool FlushD3D12RayTracingDatasetCapture();
#endif

bool PrepareD3D12RayTracing(D3D12Presentation& presentation,
    D3D12FrameContext& frame, const D3D12FrameContent& content,
    UINT width, UINT height, const Localization& text,
    UINT sceneWidth = 0, UINT sceneHeight = 0);

bool RecordD3D12RayTracingPreOpaque(D3D12Presentation& presentation, D3D12FrameContext& frame,
    const D3D12FrameContent& content, D3D12StateRecording& states, const Localization& text);

bool RecordD3D12RayTracingPostOpaque(D3D12Presentation& presentation, D3D12FrameContext& frame,
    const D3D12FrameContent& content, D3D12StateRecording& states,
    ID3D12Resource& rasterColor, D3D12_CPU_DESCRIPTOR_HANDLE rtv,
    UINT width, UINT height, const Localization& text);
