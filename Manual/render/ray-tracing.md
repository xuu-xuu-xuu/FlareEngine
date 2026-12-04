# DXR 1.1 混合硬件光线追踪与纯 HLSL 双阶段神经重建

这篇文档拆解 Flare Engine 的混合硬件光线追踪与神经降噪管线。开启场景渲染设置中的 `render.rayTracing` 后，在支持 DXR 1.1（`RayTracingTier1_1` Inline `RayQuery`）的显卡上，引擎以光栅化 [DepthNormals](shadows.md#深度、法线与屏幕空间遮蔽) 作为一级表面输入，用硬件光追接管或增强太阳软阴影、RTAO、镜面/粗糙反射与多弹射 RTGI；在支持 SM 6.5 原生 16 位着色器运算的显卡上，默认启用**零外部 DLL 的纯 HLSL 双阶段片上神经引导物理半径 ReBLUR 重建（`SENN4`）**；硬件不支持或权重缺失时，零开销自动回退至传统 3 趟 SVGF 或光栅/屏幕空间路径。

## 混合光追一帧执行流程图

```text
1. PrepareD3D12RayTracing()（帧录制前）
   ├─ 收集不透明网格 + 阴影投射物（含镜头外物体）
   ├─ 静态网格按几何缓冲身份查常驻 GPU BLAS 缓存（blasCacheHits / blasBuilds）
   ├─ 构建每帧槽 TLAS（≤ 4,096 实例）+ 唯一网格几何/反照率表（≤ 64 种网格）
   ├─ 4× SSAA 下自动按 visScale 解耦可见性与间接光分辨率，大幅降低追踪与显存开销
   └─ 上传 D3D12RayTracingConstants (1312 B) 与 D3D12RayTracingInstanceData (144 B/实例)
          │
          ▼
2. DepthNormals Prepass（全分辨率 D32 深度 + RG16F 法线 + RGBA16F 材质）
          │
          ▼
3. RecordD3D12RayTracingPreOpaque()（不透明主着色之前）
   CSTraceVisibility（R32_UINT 压缩可见性）──▶ CSTemporalVisibility（含 penHistMax 物理半影传播）
        ──▶ [Neural: CSVisConv0..2 + CSVisPassA (13-tap) + CSApplyVisNeural (9-tap 物理半影双趟级联)]
            └─ 或回退 3 趟 CSATrousVisibility (SVGF)
   └─ 输出全分辨率 RG16_FLOAT（x=RTAO, y=太阳软阴影）挂载到 t13
   └─ 仅开其一时，SyncD3D12RayTracingScreenFallback() 保留另一通道的屏幕空间 GTAO/接触阴影
          │
          ▼
4. Opaque Forward Shading（读取 t13 直接应用 RTAO 与 RT 太阳阴影）
          │
          ▼
5. RecordD3D12RayTracingPostOpaque()（不透明绘制后、Transparent 之前）
   CSTraceIndirect（GGX VNDF + RTGI + RIS 局部光阴影 + 65536 槽世界空间辐射缓存）
        ──▶ CSReuseIndirectGI（Pairwise-MIS 空间 ReSTIR GI + 4 邻域自归一化 GGX 镜面空间复用 RT.SpecReused）
        ──▶ CSTemporalIndirect（虚拟反射点双路径重投影 + 可逆 Karis 高光夹紧 + 真实 1..24 histLen）
        ──▶ [Neural: CSIndConv0..3 + CSIndPassA (13-tap) + CSApplyNeuralKernel (13-tap 物理半径双趟级联 + GGX 各向异性核 + 去遮挡宽半径助推)]
            └─ 或回退 3 趟 CSATrousIndirect (SVGF) / Raw 直出
        ──▶ 全屏双边升采样合成叠加回线性 HDR
```

## RayTracingSettings

`flare::rhi::RayTracingSettings`（`Source/PlatformLayer/Graphics/Rhi.h`）由 `ApplyFeatureFrameData()` 从 `RenderSettingsComponent` 提取并写入 `ForwardLighting::rayTracing`，内部按 `VisibilityEnabled()` 与 `IndirectEnabled()` 拆分为前/后两个可独立开关的阶段，并支持 C# 脚本 `F_Graphics.SetRayTracing(...)` 运行时热覆盖：

```cpp
enum class RayTracingDenoiser : std::uint8_t { Raw = 0, Svgf = 1, Neural = 2 };

struct RayTracingSettings
{
    bool  enabled = false;
    bool  shadows = true, reflections = true, ambientOcclusion = true, globalIllumination = true;
    float shadowStrength = 1.f, reflectionStrength = 1.f, aoStrength = .85f, giStrength = 1.f;
    float aoRadius = 1.5f, maxDistance = 120.f, sunAngularRadius = .0093f, normalBias = .015f;
    float maxRoughness = .78f, historyBlendWeight = .90f;
    RayTracingDenoiser denoiser = RayTracingDenoiser::Neural;
    Mat4  view, clipFromView, previousClipFromWorld = Mat4::Identity();
    std::uint32_t frameIndex = 0;
    bool  historyValid = false;
    std::uint64_t sceneToken = 0;
};
```

| 子通道与场景键 | 默认值 | 说明 |
| --- | --- | --- |
| `render.rayTracing` | `false` | 混合硬件光线追踪总开关 |
| `render.rtDenoiser` | `2` (`Neural`) | 空间重建模式：`0 = Raw`（原始直出调试）、`1 = SVGF`（传统 3 趟小波）、`2 = Neural`（纯 HLSL 双阶段神经重建） |
| `render.rtShadows` / `rtShadowStrength` / `rtSunAngularRadius` | `true` / `1.0` / `0.0093 rad` | 在太阳圆盘角半径内按 R2 低差异序列抖动采样软阴影 |
| `render.rtAmbientOcclusion` / `rtAoStrength` / `rtAoRadius` | `true` / `0.85` / `1.5 m` | 余弦加权半球硬件光追环境遮蔽（RTAO） |
| `render.rtReflections` / `rtReflectionStrength` | `true` / `1.0` | GGX VNDF 重要性采样镜面与粗糙表面反射（粗糙度上限 `0.78`） |
| `render.rtGi` / `rtGiStrength` | `true` / `1.0` | 命中点估算直接光（太阳 + RIS 局部光阴影 + 8 点光 + 天空）并结合世界空间哈希缓存实现多弹射漫反射 |
| `render.rtMaxDistance` | `120 m` | 单条光线最大追踪距离 |

## D3D12RayTracingSystem 与纯 HLSL 神经重建 (`SENN4`)

`D3D12RayTracingSystem` 定义在 `D3D12RayTracing.h/.cpp`，神经网络子系统独立封装在 `D3D12RayTracingNeural.h/.cpp` 与 `Resources/Shaders/RayTracingNeural.hlsl`：

- **零外部 DLL、全显卡通用**：推理全程基于标准 SM 6.5 HLSL（`-enable-16bit-types`）片上 `groupshared` 卷积实现，预编译着色器包 `SENNSHD3` 含 `11` 个计算着色器，不依赖 `DirectML.dll` 或厂商私有扩展（NVIDIA / AMD / Intel 均原生运行）；初始化时显式查询 `D3D12_FEATURE_D3D12_OPTIONS4::Native16BitShaderOpsSupported` 与 `D3D_SHADER_MODEL_6_5`，不满足条件则自动回退 `SVGF`。
- **128-bit Root SRV 常驻 `16 KiB` 权重表（零 `NaN` 确定性读取）**：两阶段网络（阶段 1 `FlareVisKpnNet` `1,392` 参数 + 阶段 2 `FlareRtKpnNet` `4,180` 参数）统一打包为 **`21,536 B`（`21.03 KiB`）** 的 SHA-256 校验权重包 `Resources/Lighting/rt-reconstruction.senn`（格式 `SENN4`），加载后以零描述符表开销的 128-bit `StructuredBuffer<uint4> wBuf : register(t0, space1)` Root SRV 常驻 `16 KiB` 显存读取（彻底规避旧式 16-bit 常量缓存驱动隐患，1080p 连续两轮运行像素差 `MAE <= 0.032 LSB`）。
- **阶段 1 可见性物理半影双趟级联（替代 3 趟 `CSATrousVisibility`）**：`CSVisConv0..2` 在 `1/8` 分辨率预测 16 通道空间核参数，由 `CSVisPassA`（`13-tap`，零额外显存复用旧历史槽 `visHistory[1 - currVis]`）与 `CSApplyVisNeural`（`9-tap`）按视距和太阳角半径驱动的屏幕投影半影半径执行双趟互补级联，并含 `histLen < 5` 去遮挡宽半径助推与接触阴影硬锁；540p 至 4K 物理尺度一致，1080p 可见性降噪较 SVGF 快 **`1.87×`**。
- **阶段 2 空间复用 + 虚拟反射点重投影 + `13+13` 物理半径级联（替代 3 趟 `CSATrousIndirect`）**：
  - `CSReuseIndirectGI` 在同一 Pass 中融合无偏 Pairwise-MIS 空间 ReSTIR GI 与 4 邻域自归一化 GGX 镜面空间复用（仅新增 1 张半分辨率 `RT.SpecReused`，零额外 Reservoir 缓冲，3D 命中点视差重连 + `TraceAnyHitShadow` 可见性校验）；
  - `CSTemporalIndirect` 为平滑高光面启用曲率/粗糙度门控的虚拟反射点双路径重投影，并用可逆带符号 Karis 压缩包裹高光 AABB 夹紧；
  - `CSIndConv0..3` 在 `1/8` 分辨率输出 28 通道无量纲核参数，`CSIndPassA` 与 `CSApplyNeuralKernel` 基于物理命中距离比 `p = hitT / (hitT + z)` 与垂直焦距像素执行零额外显存 `13+13` 双趟物理半径级联（复用 `specHistory`/`giHistory` 旧槽），结合掠射平面斜率容忍、GGX 各向异性椭圆反射核与 `histLen < 5` 去遮挡首帧宽半径助推，1080p 总光追较同管线 3 趟 SVGF 快 **`20%–26%`** 且降噪显存净省 **`-11.50 MiB`**。
- **离线训练源码公开可复现**：PyTorch 模型定义、跨场景多尺度训练脚本与 `SENN4` 导出器位于仓库 [`Tools/NeuralRt/`](https://github.com/xuu-xuu-xuu/FlareEngine/blob/main/Tools/NeuralRt/README.md)。

## RayTracingStatistics

`flare::rhi::RayTracingStatistics`（`Source/PlatformLayer/Graphics/Rhi.h`）零回读地向性能诊断与 HUD 暴露光追与神经重建实时指标：

| 字段 | 含义 |
| --- | --- |
| `requested` / `supported` / `valid` | 是否请求启用、当前显卡是否具备 DXR 1.1、本帧光追是否有效运行 |
| `neuralRequested` / `neuralActive` | 是否请求神经重建模式、本帧双阶段神经重建是否成功激活 |
| `shadowsValid` / `aoValid` / `reflectionsValid` / `giValid` | 四个子通道各自的本帧有效状态 |
| `fallback` (`RayTracingFallback`) | 回退原因：`None`、`UnsupportedHardware`、`MissingDepthNormals`、`IncompleteGeometry`、`EmptyAccelerationStructure`、`ShaderUnavailable`、`ResourceFailure` |
| `traceVisMs` / `denoiseVisMs` / `traceIndirectMs` / `denoiseIndirectMs` / `compositeMs` | GPU 硬件时间戳测得的五段真实耗时（毫秒） |
| `blasCount` / `blasBuilds` / `blasCacheHits` | 常驻 BLAS 总数、本帧新建数、缓存命中数 |
| `tlasInstances` / `uniqueMeshes` / `unsupportedDraws` | 本帧 TLAS 实例数、唯一网格表数量与跳过的不支持绘制数 |
| `accelerationBytes` / `scratchBytes` / `denoiserBytes` | 加速结构、暂存缓冲与降噪目标（含 1/8 屏神经乒乓缓冲）各自占用的显存字节数 |

::: tip 排障与无损回退入口
- 若开启 `render.rayTracing` 后画面没有变化，优先检查 `RayTracingStatistics::fallback`：最常见原因是设备不支持 `RayTracingTier1_1`（`UnsupportedHardware`），或 `Resources/Shaders/` 缺少预编译着色器包且本机未找到 Windows SDK DXC（`ShaderUnavailable`）。
- 若需临时禁用神经重建以对比传统 SVGF，可在编辑器把 **光追降噪重建 (`RT denoiser`)** 切至 `1: SVGF`、在 C# 脚本调用 `F_Graphics.SetRayTracing(denoiser: F_RayTracingDenoiser.Svgf)`，或设置环境变量 `FLARE_DISABLE_RT_NEURAL=1`（强制无损回退至 SVGF）。
- 切换场景或视口缩放时，引擎自动通过 `sceneToken` 与分辨率校验重置历史有效位与世界空间辐射缓存，避免旧帧重投影残留鬼影。
:::
