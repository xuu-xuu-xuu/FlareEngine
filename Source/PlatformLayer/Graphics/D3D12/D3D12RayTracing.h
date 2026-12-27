#pragma once

#include "D3D12DepthNormals.h"
#include "D3D12UploadArena.h"
#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <vector>

struct D3D12Context;
struct D3D12TransientAliasSlot;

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
    Microsoft::WRL::ComPtr<ID3D12Resource> visibility; // R8G8_UNORM (AO, SunShadow) at raster width x height
    std::shared_ptr<D3D12DescriptorRange> visibilityGraphicsSrv;
    Microsoft::WRL::ComPtr<ID3D12Resource> visRaw;     // R8G8B8A8_UNORM (ao, sh, sqrtPen, valid) checkerboard or full-res
    Microsoft::WRL::ComPtr<ID3D12Resource> visScratch; // R32_UINT SVGF-only scratch
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> visHistory; // R32_UINT (ao9, sh9, sqrtVar5, sqrtPen5, histLen4)
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> visMoments; // R32_UINT (fp16Z16, octNx8, octNy8)

    Microsoft::WRL::ComPtr<ID3D12Resource> sourceHdr;
    Microsoft::WRL::ComPtr<ID3D12Resource> specReused;   // 4 邻域自归一化 Pairwise-MIS GGX 镜面空间复用 / 直通高光输出 (RGBA16F，位于 transientHalfSlotA)
    Microsoft::WRL::ComPtr<ID3D12Resource> giReused;     // 单帧 Pairwise-MIS 空间 ReSTIR GI 复用 / 直通漫反射输出 (R11G11B10F)
    Microsoft::WRL::ComPtr<ID3D12Resource> hitNormalRaw; // Pass 5 -> Pass 11 紧凑 32-bit 命中法线缓存 (RGBA8_UNORM，位于 transientHalfSlotB)
    Microsoft::WRL::ComPtr<ID3D12Resource> hitDistRaw;
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> indirectMoments; // RGBA8_UNORM (octN.xy, histNorm, sqrtVar)
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> specHistory;
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> giHistory; // R11G11B10_FLOAT
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> hitDistHistory;
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> specPing;
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> giPing;
    Microsoft::WRL::ComPtr<ID3D12Resource> radianceCache; // 65536 * 16B = 1 MiB L2-resident world-space hash cache
    std::shared_ptr<D3D12TransientAliasSlot> transientTexSlot;   // 全分辨率跨阶段瞬态槽 (visRaw / diReservoirTemp / sourceHdr)
    std::shared_ptr<D3D12TransientAliasSlot> transientHalfSlotA; // 半屏瞬态槽 A (diHalfDiff / specReused / specPing[0])
    std::shared_ptr<D3D12TransientAliasSlot> transientHalfSlotB; // 半屏瞬态槽 B (diHalfSpec / hitNormalRaw / giPing[0])
    UINT64 transientTexSlotBytes = 0;
    UINT64 transientHalfSlotABytes = 0;
    UINT64 transientHalfSlotBBytes = 0;
    std::shared_ptr<D3D12RayTracingNeuralTargets> neural;

    // 阶段 ③：水面与透明玻璃混合 DXR 反射目标（单张 32-bit R10G10B10A2 紧凑法线+粗糙度预绘，仅在透明反射激活时懒分配）
    Microsoft::WRL::ComPtr<ID3D12Resource> transDepth;
    Microsoft::WRL::ComPtr<ID3D12Resource> transNormal;
    Microsoft::WRL::ComPtr<ID3D12Resource> transparentReflection;
    std::shared_ptr<D3D12DescriptorRange> transDsv;
    std::shared_ptr<D3D12DescriptorRange> transRtv;
    std::shared_ptr<D3D12DescriptorRange> transGraphicsSrv;
    UINT64 transAllocatedBytes = 0;

    // 阶段 ④：ReSTIR DI 多局部光硬件直接光软阴影目标（双缓冲 RG32_UINT 蓄水池 + 16x16 瓦片光源裁剪 + 半宽瞬态棋盘格 + 零额外最终输出纹理复用）
    Microsoft::WRL::ComPtr<ID3D12Resource> directDiffuse;  // 指向本帧最终输出槽 diDiffHistory[directOutSlot]
    Microsoft::WRL::ComPtr<ID3D12Resource> directSpecular; // 指向本帧最终输出槽 diSpecHistory[directOutSlot]
    Microsoft::WRL::ComPtr<ID3D12Resource> diHalfDiff;     // 半宽紧凑棋盘格漫反射缓冲 (位于 transientHalfSlotA)
    Microsoft::WRL::ComPtr<ID3D12Resource> diHalfSpec;     // 半宽紧凑棋盘格高光缓冲 (位于 transientHalfSlotB)
    Microsoft::WRL::ComPtr<ID3D12Resource> diLightTiles;   // 16x16 屏幕瓦片可达局部光列表 (R32_UINT，位于 transientHalfSlotB，0 额外显存)
    std::shared_ptr<D3D12DescriptorRange> directGraphicsSrvs;
    Microsoft::WRL::ComPtr<ID3D12Resource> diReservoir;
    Microsoft::WRL::ComPtr<ID3D12Resource> diReservoirTemp;
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> diDiffHistory;
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> diSpecHistory;
    UINT diHistoryIndex = 0;
    bool diLastRawMode = false;
    UINT64 diFrames = 0, diLastSubmission = 0, diSceneToken = 0;
    UINT64 restirDiAllocatedBytes = 0;

    UINT width = 0, height = 0, visWidth = 0, visHeight = 0, visRawWidth = 0, halfWidth = 0, halfHeight = 0;
    UINT visScale = 1;
    UINT visHistoryIndex = 0, indirectHistoryIndex = 0;
    UINT64 visFrames = 0, indirectFrames = 0;
    UINT64 visLastSubmission = 0, indirectLastSubmission = 0;
    UINT64 visSceneToken = 0, indirectSceneToken = 0;
    UINT64 allocatedBytes = 0;
    UINT64 visScratchBytes = 0, indSvgfPingBytes = 0;
    UINT64 targetsSerial = 0;
    bool radianceCacheNeedsClear = true;
};

struct D3D12RayTracingSystem;

struct D3D12RayTracingFrame
{
    std::shared_ptr<D3D12RayTracingTargets> targets;
    std::shared_ptr<D3D12RayTracingNeuralTargets> neuralLease;
    std::shared_ptr<D3D12DescriptorRange> transDsvLease;
    std::shared_ptr<D3D12DescriptorRange> transRtvLease;
    std::shared_ptr<D3D12DescriptorRange> transGraphicsSrvLease;
    std::shared_ptr<D3D12DescriptorRange> directGraphicsSrvsLease;
    D3D12UploadSlice constants;
    D3D12UploadSlice tlasInstancesUpload;
    D3D12UploadSlice surfaceInstancesUpload;
    D3D12UploadSlice polymorphicLightsUpload;
    UINT polymorphicLightCount = 0;
    bool valid = false;
    bool visibilityValid = false;
    bool aoValid = false;
    bool shadowsValid = false;
    bool restirDiValid = false;
    bool restirDiHistoryValid = false;
    bool transparentReflectionsValid = false;
    bool allShadowCastersTraced = false;
    bool indirectValid = false;
    bool reflectionsValid = false;
    bool giValid = false;
    UINT slotIndex = 0;
    UINT directOutSlot = 0;
    UINT instanceCount = 0;
    UINT uniqueMeshCount = 0;
    flare::rhi::RayTracingStatistics statistics;
};

bool WriteD3D12RayTracingShaders(const std::filesystem::path& sourcePath,
    const std::filesystem::path& outputPath, const Localization& text);

bool ValidD3D12RayTracingSettings(const flare::rhi::RayTracingSettings& settings);

D3D12_CPU_DESCRIPTOR_HANDLE GetD3D12RayTracingVisibilityView(const D3D12FrameContext& frame);
D3D12_CPU_DESCRIPTOR_HANDLE GetD3D12RayTracingTransparentReflectionView(const D3D12FrameContext& frame);
D3D12_CPU_DESCRIPTOR_HANDLE GetD3D12RayTracingDirectDiffuseView(const D3D12FrameContext& frame);
D3D12_CPU_DESCRIPTOR_HANDLE GetD3D12RayTracingDirectSpecularView(const D3D12FrameContext& frame);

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
    bool disableRestirGi = false; // 为 true 时跳过空间 ReSTIR GI（用于 192-SPP 纯暴力蒙特卡洛真值与偏差校验）
    bool forceFullResVisibility = false; // 为 true 时可见性阶段以全分辨率运行，用于采集全分辨率真值与 SVGF 基线
    UINT halfWidth = 0, halfHeight = 0;
    float projY = 2.1445f;
    std::vector<float> rawGi;       // [halfW * halfH * 3]
    std::vector<float> rawSpec;     // [halfW * halfH * 3]
    std::vector<float> svgfGi;      // [halfW * halfH * 3]
    std::vector<float> svgfSpec;    // [halfW * halfH * 3]
    std::vector<float> feat16;      // [16 * halfW * halfH] (NCHW，含 c14 运动速度与 c15 命中深度跳变)

    // 阶段 1 可见性（太阳软阴影 + RTAO）离线采集输出
    UINT visWidth = 0, visHeight = 0, visQuarterW = 0, visQuarterH = 0;
    UINT visFullWidth = 0, visFullHeight = 0;
    std::uint32_t visPhase = 0;
    float visProjY = 2.1445f;
    float visAoRadius = 2.5f;
    std::vector<float> visRawAo;     // [visW * visH]
    std::vector<float> visRawSh;     // [visW * visH]
    std::vector<float> visHist4;     // [4 * visW * visH] (NCHW: ao, sh, z, histLen)
    std::vector<float> visMom4;      // [4 * visW * visH] (NCHW: var, penumbra, octNx, octNy)
    std::vector<float> visSvgfAo;    // [visFullW * visFullH] (全分辨率 SVGF 输出)
    std::vector<float> visSvgfSh;    // [visFullW * visFullH] (全分辨率 SVGF 输出)
    std::vector<float> visFullZn3;   // [3 * visFullW * visFullH] (NCHW: zFull, octNx, octNy，供神经引导超分训练)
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

bool RecordD3D12RayTracingPreTransparent(D3D12Presentation& presentation, D3D12FrameContext& frame,
    const D3D12FrameContent& content, ID3D12Resource& rasterColor, ID3D12Resource& rasterDepth,
    UINT width, UINT height, D3D12StateRecording& states, const Localization& text);
