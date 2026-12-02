# Flare Engine 混合光线追踪神经网络训练与导出工具（`SENN2`）

本目录包含 Flare Engine **纯 SM 6.5 HLSL 双阶段光追神经重建**的完整 PyTorch 模型定义、跨场景训练脚本与 `SENN2` 权重导出器。模型前向与引擎运行时着色器 [`Resources/Shaders/RayTracingNeural.hlsl`](../../Resources/Shaders/RayTracingNeural.hlsl) 严格逐像素数学等价，运行时**零外部 DLL（无 DirectML / ONNX 依赖）**，全部权重常驻单个 `16 KiB` 硬件常量缓冲（`cbuffer b2`）。

## 1. 网络架构与模块说明

| 文件 | 作用 | 模型规模 |
| :--- | :--- | :--- |
| `model_vis.py` | 阶段 1 可见性网络 `FlareVisKpnNet`（太阳软阴影 + RTAO，1/8 屏 16ch ConvNeXt + 9-tap 物理接触阴影锁与方差引导边缘保护） | `1,392` 参数（`2.72 KiB` FP16） |
| `model.py` | 阶段 2 间接光网络 `FlareRtKpnNet`（GI + Specular，1/8 屏 24ch ConvNeXt + 片上 `3×3` 双边预积分 + 13-tap `±4` 多环核 + GGX 掠射角各向异性椭圆反射核 + 死区零开销 Raw 去遮挡门控） | `4,130` 参数（`8.07 KiB` FP16） |
| `dataset.py` | `SERTDS02`（4 帧动态遮挡序列，78ch FP16）与 `SERTDS01` 加载器（含 `0.25x–4.0x` 曝光增强、同姿态冷启动合成与水平翻转） | — |
| `train_vis.py` | 阶段 1 可见性跨场景训练与分场景族（室内 / Basic3D / 户外）PSNR 评测脚本 | — |
| `train.py` | 阶段 2 间接光双帧真值监督 + 静态门控时域一致性 + 掠射反射消融与去残影 RMSE 评测脚本 | — |
| `export_senn.py` | 将 `best.pt`（阶段 2）与 `best_vis.pt`（阶段 1）统一打包为带 SHA-256 校验的 `SENN2` 紧凑二进制权重包 | 统一包 **`20.5 KiB`** |

## 2. 环境准备

```powershell
py -3.12 -m pip install -r Tools/NeuralRt/requirements.txt
```

> 建议使用支持 CUDA 的 PyTorch（如 `torch>=2.4+cu124`），在 6 GiB 显存笔记本显卡（RTX 3060 Laptop）上训练两阶段合计约 18 分钟。

## 3. 训练与导出流程

引擎源码仓库已内置预训练好的生产权重 [`Resources/Lighting/rt-reconstruction.senn`](../../Resources/Lighting/rt-reconstruction.senn)（`21,024` 字节），普通构建与运行**无需安装 Python 或重新训练**。如需使用自采数据集重新训练并替换权重：

```powershell
# 1. 训练阶段 1 可见性网络（太阳软阴影 + RTAO）
py -3.12 -u Tools/NeuralRt/train_vis.py --data NeuralTraining/dataset_vis --out NeuralTraining --epochs 45 --batch-size 16

# 2. 训练阶段 2 间接光网络（GI + GGX 各向异性反射 + 动态去遮挡）
py -3.12 -u Tools/NeuralRt/train.py --data NeuralTraining/dataset_temporal --out NeuralTraining --epochs 45 --batch-size 16

# 3. 导出并自检统一 SENN2 双阶段权重包（SHA-256 自动校验）
py -3.12 Tools/NeuralRt/export_senn.py `
  --ckpt NeuralTraining/checkpoints/best.pt `
  --vis-ckpt NeuralTraining/checkpoints/best_vis.pt `
  --out Resources/Lighting/rt-reconstruction.senn
```

导出后重新构建 `BuildShadingResources` 或重启编辑器即可生效；若需对比传统算法，可在编辑器场景渲染设置中将 **光追降噪重建 (`RT denoiser`)** 切换为 `1: SVGF` 或设置环境变量 `FLARE_DISABLE_RT_NEURAL=1` 无损回退。
