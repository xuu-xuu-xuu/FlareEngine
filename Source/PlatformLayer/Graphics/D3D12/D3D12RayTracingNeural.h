#pragma once

#include "D3D12RayTracing.h"
#include <filesystem>
#include <memory>

class Localization;
struct D3D12Presentation;
struct D3D12FrameContext;
class D3D12StateRecording;

struct D3D12RayTracingNeuralSystem;

// 将 Resources/Shaders/RayTracingNeural.hlsl 离线编译为 SENNSHD3 打包产物（11 个 SM 6.5 计算着色器）。
bool WriteD3D12RayTracingNeuralShaders(const std::filesystem::path& sourcePath,
    const std::filesystem::path& outputPath, const Localization& text);

// 释放附着在目标上的神经网络特征乒乓缓冲并同步回退 targets.allocatedBytes。
void ReleaseD3D12RayTracingNeural(D3D12RayTracingTargets& targets) noexcept;

// 查询当前已加载权重是否包含阶段 1 可见性（太阳软阴影 + RTAO）神经权重。
bool HasD3D12RayTracingNeuralVisibility(const std::shared_ptr<D3D12RayTracingNeuralSystem>& system) noexcept;

// 确保纯原生 HLSL 片上卷积神经网络系统与 1/8 分辨率特征乒乓缓冲就绪（不支持原生 16 位着色器或缺失权重时返回 false 以无损回退 SVGF）。
bool PrepareD3D12RayTracingNeural(D3D12Presentation& presentation,
    std::shared_ptr<D3D12RayTracingNeuralSystem>& system,
    D3D12RayTracingTargets& targets,
    const Localization& text);

// 阶段 1 可见性神经网络重建（替代 3 趟 CSATrousVisibility），直接输出至 targets.visibility。
bool RecordD3D12RayTracingNeuralVisibility(D3D12Presentation& presentation,
    D3D12RayTracingNeuralSystem& system,
    D3D12FrameContext& frame,
    D3D12RayTracingTargets& targets,
    D3D12StateRecording& states,
    UINT currVisHistoryIndex,
    const Localization& text);

// 阶段 2 间接光神经网络重建（纯 HLSL groupshared 卷积 + 物理核应用），输出至 targets.specPing[0] 与 giPing[0]。
bool RecordD3D12RayTracingNeural(D3D12Presentation& presentation,
    D3D12RayTracingNeuralSystem& system,
    D3D12FrameContext& frame,
    D3D12RayTracingTargets& targets,
    D3D12StateRecording& states,
    UINT currIndirectHistoryIndex,
    const Localization& text);
