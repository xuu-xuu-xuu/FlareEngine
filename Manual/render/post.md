# 后处理、抗锯齿与调色

这篇文档说明线性 HDR 场景渲染完成后，画面如何经过时间抗锯齿（TAA）、自动曝光直方图、泛光（Bloom）、光学色差/电影暗角/色调映射与 3D LUT 调色、FXAA、深度散景景深（DOF）、35mm 胶片颗粒与 UI 叠加，最终写入可显示的 LDR 交换链缓冲（并支持 `4× SSAA` 超采样抗锯齿）。

## 后处理一帧数据流

```text
线性 HDR SceneColor (RGBA16F) + SceneDepth (D32) + DepthNormals.Velocity (RG16F 逐物体精确运动向量)
   │
   ├─ [可选] 纯 SM 6.5 时域超分 TAAU (render.taau, render.renderScale = 0.50..1.00)：
   │    16 相位 Halton 子像素抖动低分辨率渲染 ──▶ 3×3 最近深度速度膨胀 + Catmull-Rom 历史 + FP32 YCoCg 方差椭球裁剪 + RCAS ──▶ 全分辨率 HDR + SV_Depth
   │
   ├─ [可选] 4× SSAA (render.supersample4x)：2×2 超采样内部渲染目标，输出前下采样锐化抗锯齿（启用 TAAU 时自动让位）
   │
   ├─ [可选] D3D12Taa：Halton 8 相位抖动 → 优先零重绘直连 DepthNormals.Velocity → Resolve()（历史邻域夹取）
   │
   ├─ [可选] D3D12Exposure：256 桶 log2 亮度直方图 → 60%~80% 分位目标 → 亮/暗速适应 (1×1 曝光)
   │
   ├─ [可选] Bloom（半分辨率）：BloomExtract → BloomHorizontal → BloomVertical
   │
   ├─ ToneMap（镜头边缘色差 + Reinhard / SE_TONEMAP_ACES + 自动曝光 + 线性暗角 + 33³ 3D LUT）──▶ LDR
   │
   ├─ FXAA + [可选] 20-Tap Vogel 散景景深 (t1 深度) + 35mm 卤化银胶片颗粒 ──▶ UI Overlay ──▶ Output
```

## HDR 输出、泛光与自动曝光

### Pass 录制与参数钳制

- [`PostProcessRenderer::Initialize()`](https://github.com/xuu-xuu-xuu/FlareEngine/blob/4030e29/Source/FunctionLayer/Rendering/PostProcessRenderer.cpp#L7) 准备 `BloomExtract`、`BloomBlur`、`ToneMap`（含可选 `SE_TONEMAP_ACES` 变体）、`Fxaa` 与 `UiOverlay` 管线。
- [`PreparePostProcessSettings()`](https://github.com/xuu-xuu-xuu/FlareEngine/blob/4030e29/Source/FunctionLayer/Rendering/PostProcessRenderer.cpp#L33) 对全部浮点参数做有限数与安全区间钳制（矩阵非法时直接关停 TAA 防止 NaN 速度），再由 [`RecordPostProcessPasses()`](https://github.com/xuu-xuu-xuu/FlareEngine/blob/4030e29/Source/FunctionLayer/Rendering/PostProcessRenderer.cpp#L79) 按固定顺序发出 Pass。
- 当通过 `FrameGraph` 录制且启用 `transientAliasing` 时，互不重叠的半分辨率 `BloomB` 与全分辨率 `LdrColor` 会自动复用同一 64 KiB 对齐物理显存槽。

### 自动曝光（256 桶 log2 直方图）

GPU 路径由 [`D3D12Exposure`](https://github.com/xuu-xuu-xuu/FlareEngine/blob/4030e29/Source/PlatformLayer/Graphics/D3D12/D3D12Exposure.h#L43) 录制直方图统计与时间适应计算，并将结果绑定到 `ToneMap` 的 `t2`（布局版本 `ToneMapLayoutVersion = 27`）；CPU 参考实现 [`BuildExposureHistogram()`](https://github.com/xuu-xuu-xuu/FlareEngine/blob/4030e29/Source/FunctionLayer/Rendering/AutoExposure.cpp#L30) 与 [`AutoExposure`](https://github.com/xuu-xuu-xuu/FlareEngine/blob/4030e29/Source/FunctionLayer/Rendering/AutoExposure.h#L34) 与其严格同构：

| 默认参数 (`ExposureSettings`) | 默认值 | 说明 |
| --- | --- | --- |
| `histogramMinLog2` / `histogramMaxLog2` | `-12.0` / `4.0` | 256 桶对数亮度区间，屏蔽非有限值与 `≤ 0` 极暗像素 |
| `lowPercentile` / `highPercentile` | `0.60` / `0.80` | 取 60%~80% 分位几何中点作为目标亮度，抑制极端高光与纯黑边角干扰 |
| `brightAdaptation` / `darkAdaptation` | `3.0/s` / `1.0/s` | 进亮处快适应、进暗处慢适应的双速指数趋近 |
| `minimumExposure` / `maximumExposure` / `keyValue` | `1/1024` / `64` / `0.18` | 曝光上下限与 18% 中灰基准键 |

## 逐物体运动向量、时间抗锯齿（TAA）与纯 SM 6.5 时域超分（TAAU）

### 逐物体精确运动向量（`DepthNormals.Velocity`）

`DepthNormals` 预通道在输出深度、世界几何法线与表面材质的同时，同步向 `RT1/RT2` 写出 `RG16_FLOAT` 逐物体去抖动屏幕空间速度 `prevUv - currUv`（天空与首帧无历史物体清除为哨兵值 `{2.0, 2.0}`）：
- **全几何与动画路径覆盖**：同时支持标准刚体（`previousWorld`）、16B 量化压缩网格、Alpha-Mask 镂空植被、80B 骨骼蒙皮角色（绑定上一帧骨骼调色板 `previousSkinPalette` 到 `t9`）以及 `.fshader.hlsl` / `.fshader.json` 顶点动画（在 `t` 与 `t - dt` 双时刻求值顶点位移，含 Unity 风格 `_Time` / `_SinTime` / `_CosTime` 自动历史时刻覆写）。
- **全管线共享零重绘**：当 `DepthNormals` 完整覆盖不透明几何时，`D3D12Taa`、`TAAU`、硬件光追可见性 / 间接光重投影、`ReSTIR DI` 时域复用与 `SENN4` 神经重建 `c14` 运动特征直接共享该速度图，自动跳过传统 `D3D12Taa::RecordVelocity()` 的二次几何重绘。

### 时间抗锯齿（TAA）

TAA 通过子像素抖动采样在多帧间重建亚像素几何与高光细节：

```cpp
// Source/FunctionLayer/Rendering/TemporalAA.cpp
// 8 帧（TAA）或 16 帧（TAAU）循环的 Halton(2, 3) 低差异子像素抖动，范围 [-0.5, +0.5] 渲染像素
TaaJitter HaltonJitter(std::uint32_t frameIndex, std::uint32_t phaseCount = 8u);
```

- **投影抖动与速度场**：`HaltonJitter()` 生成抖动并由 `ApplyProjectionJitter()` 偏移投影矩阵；D3D12 后端优先零开销复用 `DepthNormals.Velocity`，仅在未运行完整预通道时回退 `D3D12Taa::RecordVelocity()`。
- **重投影与邻域夹取**：`D3D12Taa::Resolve()`（CPU 对照见 `ResolveTaa()`）按速度重投影历史颜色，并以当前帧 3×3 邻域色彩范围夹取历史值，有效抑制运动物体拖影（Ghosting），并按 `taaStaticBlend`（默认 `0.1`）与 `taaDynamicBlend`（默认 `0.2`）自适应混合。

### 纯 SM 6.5 时域超分辨率（`TAAU`，`50%–100%` 渲染缩放）

开启 `render.taau` 并设置 `render.renderScale`（范围 `0.50..1.00`，默认质量档 `0.75`，即约 `56%` 像素开销重建 `100%` 原生输出分辨率）后，引擎启用零外部 DLL 的纯 HLSL 时域超分管线（`Resources/Shaders/TaauResolve.hlsl` 与 `D3D12SceneCoverage.cpp`，构建期由 `ShaderBuilder taau` 预编译为带源码 SHA-256 校验的双架构二进制包 `TaauResolve.hlsl.sebin` / 格式 `SETA1`，同时内嵌 SM 6.5 原生 FP16 DXIL 与 SM 5.1 兼容字节码，终端玩家机器零 `dxcompiler.dll` 依赖、零首帧编译卡顿）：
- **16 相位缩放对齐抖动与自动负 MIP 偏移**：按内部低分辨率目标尺寸缩放 16 相位 Halton(2, 3) 投影抖动，并在主渲染采样器自动注入负纹理 MIP 偏移 `clamp(log2(renderScale) - 0.35, -1.5, 0.0)`，在 `50%–75%` 渲染缩放下完整保留原生全分辨率贴图高频纹理。
- **3×3 最近深度速度膨胀、`12×12` 共享内存预载与 5-Tap Catmull-Rom 历史重采样**：通过 `12×12`（`2.25 KiB`）`groupshared` 线程组协作预载将每线程全局纹理读取压降 `8×`，在低分辨率深度上做 3×3 前景最近深度膨胀（消除运动物体边缘亚像素剪影拖尾），再用防振铃 5-tap Catmull-Rom 双三次核采样全分辨率历史缓冲。
- **子像素抖动对齐上采样 + FP32 向心 YCoCg 方差裁剪 + RCAS 锐化**：按当前输出像素到低分辨率抖动采样中心的真实欧氏偏移计算 Blackman-Harris 空间权重与 HDR Karis 亮度压制权重；在完整 FP32 精度下统计 3×3 YCoCg 一阶/二阶矩并执行指向邻域质心的射线裁剪（`ClipYCoCgTowardsCenter`，消除对角偏色与 `>= 256` 超亮 HDR 平方溢出），配合静止亚像素细线防闪烁保护、命中置信度（`history.a`）快速收敛、自抗振铃 RCAS 锐化（`taauSharpen`，默认 `0.35`）与全分辨率 `D32_FLOAT` `SV_Depth` 深度同步（确保下游景深 DOF 对焦精准）。
- **多端统一接入**：同时支持编辑器 **渲染设置 (`Render Settings`)** 检视面板、独立游戏玩家画质配置（`sampling = "taau"`）以及 C# 脚本 `F_Graphics.SetTemporalUpscaling(enabled, renderScale)` 运行时零重启热切换。

## 色调映射与颜色分级（3D LUT）

色调映射和三级色彩校正既在 GPU `ToneMap.hlsl` 执行，也在 CPU [`ColorGrading.cpp`](https://github.com/xuu-xuu-xuu/FlareEngine/blob/4030e29/Source/FunctionLayer/Rendering/ColorGrading.cpp#L160) 保留精确对照：

```cpp
// Source/FunctionLayer/Rendering/ColorGrading.cpp#L160
Vec3 Tonemap(Vec3 linear, ToneMapper mapper)
{
    return mapper == ToneMapper::AcesFitted ? TonemapAcesFitted(linear) : TonemapReinhard(linear);
}

Vec3 ApplyLiftGammaGain(Vec3 linear, const ColorGradingSettings& settings)
{
    const auto apply = [&](float value, float lift, float gamma, float gain) {
        const auto safeGamma = std::isfinite(gamma) && gamma > 1e-4f ? gamma : 1.0f;
        const auto graded    = std::max(0.0f, value * gain + lift);
        return std::pow(graded, 1.0f / safeGamma);
    };
    return {apply(linear.x, settings.lift[0], settings.gamma[0], settings.gain[0]),
            apply(linear.y, settings.lift[1], settings.gamma[1], settings.gain[1]),
            apply(linear.z, settings.lift[2], settings.gamma[2], settings.gain[2])};
}
```

- **33³ LUT 布局**：GPU 将 3D LUT 打包为 `1089 × 33` 的 2D Strip（支持 `Rgba8` 或 `Rgba16Float`），供 `ToneMap`（`t3`，布局 `27`）或直接输出通道（`t2`，布局 `OutputLutLayoutVersion = 29`）采样。
- **`.selut` 热重载**：[`ColorLutFile`](https://github.com/xuu-xuu-xuu/FlareEngine/blob/4030e29/Source/FunctionLayer/Rendering/ColorLutFile.h#L25) 按轮询间隔（默认 `0.20 s`）仅检查文件时间戳与字节数，变化时才重载并递增 `revision` 触发 GPU 上传；若磁盘文件被误删或写坏，保留上次有效 LUT 避免画面闪回未调色状态。

## 电影级镜头后处理（景深 / 色差 / 暗角 / 胶片颗粒）与 4× SSAA

`v0.2.0` 在不新增全屏 Render Target 带宽开销的前提下，将四项电影级光学效果合并进现有 `ToneMap.hlsl` 与 `Fxaa.hlsl` 通道，并支持 `render.supersample4x`（默认开启的 4× 空间超采样）：

| 效果与场景设置键 | 执行阶段 | 实现机制与边界 |
| --- | --- | --- |
| **镜头边缘色差** (`render.chromaticAberration`) | `ToneMap.hlsl` | 按画面中心到四角的 `r²` 径向偏移分别微调 R/B 通道（中心零位移保锐），并按局部亮度上限钳制防暗剪影彩边溢出 |
| **电影暗角** (`render.vignette`) | `ToneMap.hlsl` | 在 HDR 线性空间执行平滑边缘压暗，先于色调映射以保持高光柔和滚落 |
| **20-Tap Vogel 散景景深** (`render.dofBlur` / `dofFocusDistance` / `dofFocusRange`) | `Fxaa.hlsl` | 开启时将场景深度绑定至 `t1`，基于薄透镜弥散圆（CoC）与线性空间 20-tap 黄金角螺旋核实现散景虚化，内置前景保护权重防止清晰物体边缘渗入虚化背景；支持 C# 运行时调用 `EngineSession.SetDepthOfField(...)` 热覆盖 |
| **35mm 胶片颗粒** (`render.filmGrain`) | `Fxaa.hlsl` | 分辨率/SSAA 自适应双层乳剂团块噪声与轻微三层感光色偏，中间调响应最强、暗部与极亮部自然衰减，在 4× SSAA 下采样后仍保留清晰质感 |

::: tip 排障与调色建议
- **开启 TAA 后有闪烁或重影**：确认 `DepthNormals` 预通道完整、相机与动态物体正确传入了上一帧矩阵，且 `taaDepthThreshold` / `taaVelocityThreshold` 未被调得过大。
- **编辑 `.selut` 没生效**：查看 `ColorLutFile::Status()` 的 `error`、`reloads` 与 `failures`，确认 `render.lutEnabled` 与 `render.post` 均已开启。
:::
