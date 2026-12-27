# DXR 1.1 混合硬件光线追踪与纯 HLSL 双阶段神经重建

这篇文档拆解 Flare Engine 的混合硬件光线追踪与神经降噪管线。开启场景渲染设置中的 `render.rayTracing` 后，在支持 DXR 1.1（`RayTracingTier1_1` Inline `RayQuery`）的显卡上，引擎以光栅化 [DepthNormals](shadows.md#depthnormals-几何预通道) 作为一级表面输入，用硬件光追接管或增强太阳软阴影、RTAO、镜面/粗糙反射与多弹射 RTGI；在支持 SM 6.5 原生 16 位着色器运算的显卡上，默认启用**零外部 DLL 的纯 HLSL 双阶段片上神经引导物理半径 ReBLUR 重建（`SENN4`）**；硬件不支持或权重缺失时，零开销自动回退至传统 3 趟 SVGF 或光栅/屏幕空间路径。

## 混合光追一帧执行流程图

```text
1. PrepareD3D12RayTracing()（帧录制前）
   ├─ 收集不透明网格、Mask 镂空材质、80B 动态骨骼蒙皮与阴影投射物（含镜头外物体，复用预留暂存容器 + 帧间 ≤8,192 项 3×3 仿射法线矩阵缓存跳过静态/纯平移实例 4×4 求逆）
   ├─ 16B 压缩顶点执行一次性 GPU 解压并常驻静态 BLAS；80B 骨骼蒙皮逐帧 GPU 预变换并原地 PERFORM_UPDATE 动态 BLAS
   ├─ 构建每帧槽 TLAS（≤ 4,096 实例，InstanceMask 区分 0x03 投射阴影与 0x01 castsShadow=false 仅可见）
   ├─ 增量维护 512 槽唯一网格几何 / 反照率 / 金属粗糙度描述符表（space1..4）+ 多态局部光缓冲（≤ 4,096 盏 Point/Spot/Rectangle）
   ├─ 4× SSAA 下自动按 visScale 解耦可见性、ReSTIR DI 与间接光分辨率，大幅降低追踪与显存开销
   └─ 上传 D3D12RayTracingConstants 与 D3D12RayTracingInstanceData
          │
          ▼
2. DepthNormals Prepass（D32 深度 + RG16F 法线 + R8G8B8A8_UNORM 32-bit 紧凑材质 [伽马 2.0 反照率 + 8×31 金属粗糙度] + RG16F 逐物体精确运动向量 DepthNormals.Velocity）
          │
          ▼
3. RecordD3D12RayTracingPreOpaque()（不透明主着色之前，全部 RayQuery 原生支持 Mask Alpha-Cutout 候选镂空检测）
   ├─ 可见性：CSTraceVisibility ──▶ CSTemporalVisibility ──▶ [SENN4 神经双趟级联 / 3 趟 SVGF] ──▶ t13 (x=RTAO, y=太阳软阴影)
   └─ 多态局部光 ReSTIR DI（存在局部光且开启 render.rtRestirDi 时）：
      [> 8 盏局部光自动前置 CSBuildLightTiles：16×16 屏幕瓦片凸视锥切片 8 顶点 3D AABB 精确光源预剔除 + 并行序位排序，零显存复用 transientHalfSlotB]
        ──▶ CSRestirDiTemporal（双帧棋盘格 50% 活跃像素追踪 + 瓦片无灯早退 / ≤4 可达灯零方差全枚举 / >4 灯 M=4 分层无偏 RIS + 时域同源点/聚光初始阴影射线去重 + 双缓冲 64-bit RG32_UINT 紧凑蓄水池时域复用）
        ──▶ CSRestirDiSpatial（首帧 2 邻域快速建场 / 时域有效帧 1 邻域黄金角旋转 2^N 指数级空域复合 + 同源光样本 BRDF 与阴影射线去重 + 瞬态半宽 diHalfDiff/diHalfSpec 紧凑输出）
        ──▶ CSRestirDiDenoise（独立 PSO：16×8 满占空比 18×10 共享内存棋盘格重建 + 共享 visMoments R32_UINT 几何 + R11G11B10_FLOAT 32-bit 双历史时域累积）
        ──▶ CSRestirDiSpatialFilter（独立零 LDS PSO：已收敛低方差像素早退 + 跨帧正交/对角交替 5-Tap 保边空间滤波，零额外纹理原地写回空闲历史槽）
        ──▶ 输出 R11G11B10_FLOAT t33 (rtDirectDiffuseMap) 与 t34 (rtDirectSpecularMap)
          │
          ▼
4. Opaque Forward Shading（读取 t13 应用 RTAO / 太阳软阴影，读取 t33 / t34 应用 ReSTIR DI 多局部光直接漫反射与高光）
          │
          ▼
5. RecordD3D12RayTracingPostOpaque()（不透明绘制后，全部光追与神经 Pass 采用资源代数描述符脏缓存消除逐帧 >700 次 CPU 视图重建）
   └─ 不透明间接光：CSTraceIndirect（GGX VNDF + RTGI + 65536 槽相机距离自适应 LOD 无自激世界空间入射辐射缓存，带切平面亚体素防接缝抖动与开关灯瞬态快速收敛门控）
        ──▶ CSReuseIndirectGI ──▶ CSTemporalIndirect ──▶ [SENN4 神经 13+13 物理半径级联 / SVGF / Raw] ──▶ 合成回线性 HDR
          │
          ▼
6. RecordD3D12RayTracingPreTransparent()（OpaqueTemporal 与 Shading.OpaqueSceneCopy 之后、Transparent Forward 之前，存在 Blend 玻璃或 .fshader.hlsl 水面且开启 render.rtReflections 时执行，直接复用 Shading.OpaqueSceneCopy 省去重复全屏 HDR 拷贝）
   └─ 最前层半透明单 MRT R10G10B10A2_UNORM (octN + roughness + valid) 紧凑预绘 ──▶ CSTraceTransparentReflections（半分辨率追踪写入瞬态槽 specPing[0]）
        ──▶ CSFilterTransparentReflections（光滑镜面/平静水面零模糊直出，毛玻璃/粗糙水面 9-Tap Karis 深度法线双边空间降噪，再省 -12.19 MiB 显存）
        ──▶ 挂载 t32 (rtTransparentReflectionMap) 供 Transparent Forward 与 FlareTraceScreenReflection 双线性命中覆盖权重无黑边采样
```

## RayTracingSettings

`flare::rhi::RayTracingSettings`（`Source/PlatformLayer/Graphics/Rhi.h`）由 `ApplyFeatureFrameData()` 从 `RenderSettingsComponent` 提取并写入 `ForwardLighting::rayTracing`，内部按 `VisibilityEnabled()`、`RestirDiEnabled()` 与 `IndirectEnabled()` 拆分为可独立开关的子阶段，并支持 C# 脚本 `F_Graphics.SetRayTracing(...)` 运行时热覆盖：

```cpp
enum class RayTracingDenoiser : std::uint8_t { Raw = 0, Svgf = 1, Neural = 2 };

struct RayTracingSettings
{
    bool  enabled = false;
    bool  shadows = true, restirDi = true, reflections = true, ambientOcclusion = true, globalIllumination = true;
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
| `render.rtRestirDi` | `true` | 多态局部光源（`Point` / `Spot` / `Rectangle` 面光源，最高 4,096 盏）`ReSTIR DI` 时空重要性重采样直接软阴影与面光源高光/漫反射 |
| `render.rtAmbientOcclusion` / `rtAoStrength` / `rtAoRadius` | `true` / `0.85` / `1.5 m` | 余弦加权半球硬件光追环境遮蔽（RTAO） |
| `render.rtReflections` / `rtReflectionStrength` | `true` / `1.0` | GGX VNDF 不透明粗糙/镜面反射（粗糙度上限 `0.78`），并自动为 `Blend` 半透明玻璃与 `.fshader.hlsl` 水面生成 `t32` 屏外硬件光追反射 |
| `render.rtGi` / `rtGiStrength` | `true` / `1.0` | 命中点估算直接光（太阳 + 多态局部光阴影 + 天空）并结合世界空间哈希缓存实现多弹射漫反射 |
| `render.rtMaxDistance` | `120 m` | 单条光线最大追踪距离 |

## D3D12RayTracingSystem 与纯 HLSL 神经重建 (`SENN4`)

`D3D12RayTracingSystem` 定义在 `D3D12RayTracing.h/.cpp`，神经网络子系统独立封装在 `D3D12RayTracingNeural.h/.cpp` 与 `Resources/Shaders/RayTracingNeural.hlsl`：

- **零外部 DLL、全显卡通用**：推理全程基于标准 SM 6.5 HLSL（`-enable-16bit-types`）片上 `groupshared` 卷积实现，预编译着色器包 `SENNSHD3` 含 `11` 个计算着色器，不依赖 `DirectML.dll` 或厂商私有扩展（NVIDIA / AMD / Intel 均原生运行）；初始化时显式查询 `D3D12_FEATURE_D3D12_OPTIONS4::Native16BitShaderOpsSupported` 与 `D3D_SHADER_MODEL_6_5`，不满足条件则自动回退 `SVGF`。
- **128-bit Root SRV 常驻 `16 KiB` 权重表（零 `NaN` 确定性读取）**：两阶段网络（阶段 1 `FlareVisKpnNet` `1,392` 参数 + 阶段 2 `FlareRtKpnNet` `4,180` 参数）统一打包为 **`21,536 B`（`21.03 KiB`）** 的 SHA-256 校验权重包 `Resources/Lighting/rt-reconstruction.senn`（格式 `SENN4`），加载后以零描述符表开销的 128-bit `StructuredBuffer<uint4> wBuf : register(t0, space1)` Root SRV 常驻 `16 KiB` 显存读取（彻底规避旧式 16-bit 常量缓存驱动隐患，1080p 连续两轮运行像素差 `MAE <= 0.032 LSB`）。
- **阶段 1 可见性物理半影双趟级联（替代 3 趟 `CSATrousVisibility`）**：`CSVisConv0..2` 通过分层子采样在 `1/8` 分辨率预测 16 通道空间核参数，由 `CSVisPassA`（`13-tap`，零额外显存复用旧历史槽 `visHistory[1 - currVis]`）与 `CSApplyVisNeural`（`9-tap`）按视距和太阳角半径驱动的屏幕投影半影半径执行双趟互补级联，兼备无方向光室内快速剪枝、已收敛开阔平面早退、`histLen < 5` 去遮挡宽半径助推与接触阴影硬锁；540p 至 4K 物理尺度一致，1080p 可见性降噪仅 `0.995 ms`，较 SVGF 快 **`2.65×`**。
- **阶段 2 空间复用 + 虚拟反射点重投影 + `13+13` 物理半径级联（替代 3 趟 `CSATrousIndirect`）与三槽跨阶段瞬态显存别名**：
  - 3 组生命周期严格互斥的 `D3D12TransientAliasSlot`（全屏 `transientTexSlot` 共享 `visRaw` / `diReservoirTemp` / `sourceHdr`；半屏 `transientHalfSlotA` 共享 `diHalfDiff` / `specReused` / `specPing[0]`；半屏 `transientHalfSlotB` 共享 `diLightTiles` / `diHalfSpec` / `hitNormalRaw` / `giPing[0]`），结合零独立 `specRaw`/`giRaw`/`directDiffuse`/`directSpecular` 原地历史槽接力、32-bit `R8G8B8A8_UNORM` `indirectMoments` 与 `DepthNormals.Material` G-Buffer 压缩，将 1080p 室内光追目标显存压降至 **`147.81 MiB`**（室外 **`2.89 ms` / `97.19 MiB`**，外加 G-Buffer 再省 **`-8.44 MiB`** @ 1080p / **`-33.75 MiB`** @ 4× SSAA）；
  - `CSReuseIndirectGI` 在同一 Pass 中融合无偏 Pairwise-MIS 空间 ReSTIR GI 与 2 邻域黄金角自归一化 GGX 镜面空间复用（带 GGX 波瓣贡献门控剪枝，借用 `specHistory`/`giHistory` 空闲历史槽与 32-bit `hitNormalRaw` 传递原始追踪样本，3D 命中点视差重连 + `TraceAnyHitShadow` 可见性校验）；
  - `CSTemporalIndirect` 基于 `10×10` `groupshared` 共享瓦片一次预载 `3×3` 方差/曲率邻域，为平滑高光面启用曲率/粗糙度门控的虚拟反射点双路径重投影，并用可逆带符号 Karis 压缩包裹高光 AABB 夹紧；
  - `CSIndConv0..3` 在 `1/8` 分辨率输出 28 通道无量纲核参数，`CSIndPassA` 与 `CSApplyNeuralKernel` 基于物理命中距离比 `p = hitT / (hitT + z)` 与垂直焦距像素执行零额外显存 `13+13` 双趟物理半径级联（复用 `specHistory`/`giHistory` 旧槽、共享 `±1` 十字邻域寄存器并前置剪枝深度跳变点），结合掠射平面斜率容忍、GGX 各向异性椭圆反射核与 `histLen < 5` 去遮挡首帧宽半径助推，1080p 室内全功能光追总耗时降至 **`4.70 ms`**（较同管线 SVGF 快 **`28.3%`**，4× SSAA 降至 **`5.82 ms` / `206.38 MiB`**，含透明玻璃/水面的渲染工作室降至 **`1.80 ms` / `169.38 MiB`**）。
- **离线训练源码公开可复现**：PyTorch 模型定义、跨场景多尺度训练脚本与 `SENN4` 导出器位于仓库 [`Tools/NeuralRt/`](https://github.com/xuu-xuu-xuu/FlareEngine/blob/main/Tools/NeuralRt/README.md)。

## RayTracingStatistics

`flare::rhi::RayTracingStatistics`（`Source/PlatformLayer/Graphics/Rhi.h`）零回读地向性能诊断与 HUD 暴露光追与神经重建实时指标：

| 字段 | 含义 |
| --- | --- |
| `requested` / `supported` / `valid` | 是否请求启用、当前显卡是否具备 DXR 1.1、本帧光追是否有效运行 |
| `neuralRequested` / `neuralActive` | 是否请求神经重建模式、本帧双阶段神经重建是否成功激活 |
| `shadowsValid` / `aoValid` / `reflectionsValid` / `giValid` | 四个主子通道各自的本帧有效状态 |
| `restirDiValid` / `transparentReflectionsValid` | 本帧多局部光 `ReSTIR DI`（`t33/t34`）与半透明玻璃/水面光追反射（`t32`）是否激活 |
| `fallback` (`RayTracingFallback`) | 回退原因：`None`、`UnsupportedHardware`、`MissingDepthNormals`、`IncompleteGeometry`、`EmptyAccelerationStructure`、`ShaderUnavailable`、`ResourceFailure` |
| `traceVisMs` / `denoiseVisMs` / `restirDiMs` / `traceIndirectMs` / `denoiseIndirectMs` / `compositeMs` / `transReflMs` | GPU 硬件时间戳测得的各子阶段真实耗时（毫秒） |
| `blasCount` / `blasBuilds` / `blasCacheHits` | 本帧静态（含 16B 压缩解压常驻）与 80B 动态骨骼蒙皮 BLAS 总数、新建数及缓存命中（含蒙皮原地 `PERFORM_UPDATE`）数 |
| `tlasInstances` / `uniqueMeshes` / `polymorphicLights` / `unsupportedDraws` | 本帧 TLAS 实例数、512 槽唯一网格表占用数、多态局部光源数与跳过的不支持绘制数 |
| `accelerationBytes` / `scratchBytes` / `denoiserBytes` | 加速结构、暂存缓冲与降噪目标（含 1/8 屏神经乒乓缓冲）各自占用的显存字节数 |

::: tip 排障与无损回退入口
- 若开启 `render.rayTracing` 后画面没有变化，优先检查 `RayTracingStatistics::fallback`：最常见原因是设备不支持 `RayTracingTier1_1`（`UnsupportedHardware`），或 `Resources/Shaders/` 缺少预编译着色器包且本机未找到 Windows SDK DXC（`ShaderUnavailable`）。
- 若需临时禁用神经重建以对比传统 SVGF，可在编辑器把 **光追降噪重建 (`RT denoiser`)** 切至 `1: SVGF`、在 C# 脚本调用 `F_Graphics.SetRayTracing(denoiser: F_RayTracingDenoiser.Svgf)`，或设置环境变量 `FLARE_DISABLE_RT_NEURAL=1`（强制无损回退至 SVGF）。
- 切换场景或视口缩放时，引擎自动通过 `sceneToken` 与分辨率校验重置历史有效位与世界空间辐射缓存，避免旧帧重投影残留鬼影。
:::
