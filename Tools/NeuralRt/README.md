# Flare Engine 混合光线追踪神经网络训练与导出工具（`SENN4`）

本目录包含 Flare Engine **纯 SM 6.5 HLSL 双阶段光追神经引导物理半径 ReBLUR 重建**的完整 PyTorch 模型定义、跨场景训练脚本与 `SENN4` 权重导出器。模型前向与引擎运行时着色器 [`Resources/Shaders/RayTracingNeural.hlsl`](../../Resources/Shaders/RayTracingNeural.hlsl)（`11` 个 SM 6.5 计算着色器，打包为 `SENNSHD3`）严格逐像素数学等价，运行时**零外部 DLL（无 DirectML / ONNX 依赖）**，全部权重常驻单个 `16 KiB` 128-bit `StructuredBuffer<uint4>` Root SRV（`register(t0, space1)`，零描述符表开销并彻底规避 DXC `cbufferLoadLegacy.f16` 驱动隐患）。

## 1. 网络架构与模块说明

| 文件 | 作用 | 模型规模 |
| :--- | :--- | :--- |
| `model_vis.py` | 阶段 1 可见性网络 `FlareVisKpnNet`（太阳软阴影 + RTAO，1/8 屏 8→16ch ConvNeXt + 视距与太阳角半径驱动的屏幕投影物理半影半径 + 零额外显存 `13+9` 双趟互补级联 + 去遮挡宽半径助推） | `1,392` 参数（`2.72 KiB` FP16） |
| `model.py` | 阶段 2 间接光网络 `FlareRtKpnNet`（GI + Specular，1/8 屏 16→24ch ConvNeXt 28ch 物理核预测 + 零额外显存 `13+13` 物理半径双趟级联 + 掠射平面斜率容忍与 GGX 各向异性椭圆核 + 可逆带符号 Karis 感知域高光 + `histLen < 5` 去遮挡宽半径助推） | `4,180` 参数（`8.16 KiB` FP16） |
| `dataset.py` | `SERTDS02`（4 帧动态遮挡序列，78ch FP16 只读 `np.memmap` 按片加载 + `projY` 焦距元数据）与 `SERTDS01` 兼容加载器（含 `0.25x–4.0x` 曝光增强、同姿态冷启动合成与水平翻转） | — |
| `train_vis.py` | 阶段 1 可见性跨场景（室内 / Basic3D / 户外 / 窄缝）`1×` 与 `2×` 多尺度泛化训练评测脚本 | — |
| `train.py` | 阶段 2 间接光双帧 `192 SPP` 暴力真值监督 + `2×` 多尺度泛化 + 掠射反射与动态去遮挡 RMSE 评测脚本 | — |
| `export_senn.py` | 将阶段 2（`best_v6.pt` / `best_v5.pt`）与阶段 1（`best_vis_v4.pt`）统一打包为带 SHA-256 校验的 `SENN4` 紧凑二进制权重包 | 统一包 **`21.03 KiB`**（`21,536 B`，`24` 张量） |

## 2. 环境准备

```powershell
py -3.12 -m pip install -r Tools/NeuralRt/requirements.txt
```

> 建议使用支持 CUDA 的 PyTorch（如 `torch>=2.4+cu124`），在 6 GiB 显存笔记本显卡（RTX 3060 Laptop）上可在低宿主机内存占用下稳定完成完整 `65` 轮训练。

## 3. 训练与导出流程

引擎源码仓库已内置预训练好的生产权重 [`Resources/Lighting/rt-reconstruction.senn`](../../Resources/Lighting/rt-reconstruction.senn)（`21,536` 字节，`SENN4`），普通构建与运行**无需安装 Python 或重新训练**。如需使用自采数据集重新训练并替换权重：

```powershell
# 1. 训练阶段 1 可见性网络（太阳软阴影 + RTAO，1x / 2x 物理半影多尺度泛化）
py -3.12 -u Tools/NeuralRt/train_vis.py --data NeuralTraining/dataset_vis --out NeuralTraining --ckpt-name best_vis_v4.pt --metrics-name metrics_vis_v4.json --epochs 65 --batch-size 16

# 2. 训练阶段 2 间接光网络（GI + GGX 镜面空间复用 + 虚拟反射点重投影 + 动态去遮挡）
py -3.12 -u Tools/NeuralRt/train.py --data NeuralTraining/dataset_temporal_v5 --out NeuralTraining --ckpt-name best_v5.pt --metrics-name metrics_v5.json --epochs 65 --batch-size 16

# 3. 导出并自检统一 SENN4 双阶段权重包（SHA-256 自动校验）
py -3.12 Tools/NeuralRt/export_senn.py `
  --ckpt NeuralTraining/checkpoints/best_v5.pt `
  --vis-ckpt NeuralTraining/checkpoints/best_vis_v4.pt `
  --out Resources/Lighting/rt-reconstruction.senn
```

导出后重新构建 `BuildShadingResources` 或重启编辑器即可生效；若需对比传统算法，可在编辑器场景渲染设置中将 **光追降噪重建 (`RT denoiser`)** 切换为 `1: SVGF` 或设置环境变量 `FLARE_DISABLE_RT_NEURAL=1` 无损回退。
