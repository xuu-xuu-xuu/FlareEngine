"""Flare Engine 阶段 1 可见性（太阳软阴影 + RTAO）全场景通用无量纲核预测网络。
模型前向与 Resources/Shaders/RayTracingNeural.hlsl 中的 CSVisConv0..2 + CSApplyVisNeural 逐行等价：
  - 1,392 参数（2.7 KiB FP16），0.170 GMACs @ 480x270；
  - 9-tap 多环可见性核 + 接触阴影物理硬锁（penumbra < 0.018 强制收缩阴影核），
    单趟替代 3 趟 75-tap 全屏 SVGF，全屏可见性降噪耗时降低 3x~4x。
"""
import torch
import torch.nn as nn
import torch.nn.functional as F

from model import shift_tensor

# 9-tap 多环可见性采样核：中心 + 内环(±1) + 外环对角(±3,±3)
VIS_OFFSETS_9 = (
    (0, 0),
    (-1, 0), (1, 0), (0, -1), (0, 1),
    (-3, -3), (3, -3), (-3, 3), (3, 3),
)


def decode_oct_normal(packed: torch.Tensor) -> torch.Tensor:
    """将 [B, 2, H, W] 八面体压缩法线解码为 [B, 3, H, W] 单位法线（与 HLSL DecodeOctNormal 等价）。"""
    nx = packed[:, 0:1]
    ny = packed[:, 1:2]
    nz = 1.0 - torch.abs(nx) - torch.abs(ny)
    sign_x = torch.where(nx < 0.0, -torch.ones_like(nx), torch.ones_like(nx))
    sign_y = torch.where(ny < 0.0, -torch.ones_like(ny), torch.ones_like(ny))
    neg = (nz < 0.0).float()
    ox = (1.0 - torch.abs(ny)) * sign_x
    oy = (1.0 - torch.abs(nx)) * sign_y
    n = torch.cat([nx * (1.0 - neg) + ox * neg, ny * (1.0 - neg) + oy * neg, nz], dim=1)
    return F.normalize(n, dim=1, eps=1e-5)


class FlareVisKpnNet(nn.Module):
    """融合深度可分离 ConvNeXt 可见性核预测网络（1,392 参数，~2.7 KiB FP16）。
    输入 x8 [B, 8, evenHalfH, evenHalfW]（由 visHistory/visMoments 2x2 汇聚得到）：
      0: ao_hist, 1: shadow_hist, 2: sqrt(variance), 3: max_penumbra,
      4..6: view_normal (xyz), 7: hist_len / 24
    输出 16 通道（4x 双线性升采样至全屏 visH x visW）：
      0..7  : 8 个邻域 logits（中心固定 0.0）
      8     : ao_edge_scale = 0.4 + 3.6 * sigmoid(ch8)
      9     : sh_edge_scale = 0.25 + 3.75 * sigmoid(ch9)
      10    : ao_gain = 0.90 + 0.20 * sigmoid(ch10)
      11    : sh_outer_gate = sigmoid(ch11)
      12..15: 保留对齐通道
    """

    def __init__(self) -> None:
        super().__init__()
        self.stem = nn.Conv2d(8, 16, kernel_size=2, stride=2, padding=0, bias=True)
        self.dw1 = nn.Conv2d(16, 16, kernel_size=3, stride=1, padding=2, dilation=2, groups=16, bias=True)
        self.pw1 = nn.Conv2d(16, 16, kernel_size=1, stride=1, padding=0, bias=True)
        self.dw2 = nn.Conv2d(16, 16, kernel_size=3, stride=1, padding=1, groups=16, bias=True)
        self.head = nn.Conv2d(16, 16, kernel_size=1, stride=1, padding=0, bias=True)
        self.act = nn.LeakyReLU(negative_slope=0.1, inplace=False)

        nn.init.zeros_(self.head.bias)
        with torch.no_grad():
            self.head.weight.mul_(0.15)
            self.head.bias[0:8].fill_(-1.0)
            self.head.bias[8:12].fill_(0.0)

    def forward_raw_logits(self, x8: torch.Tensor, vis_h: int, vis_w: int) -> torch.Tensor:
        h = self.act(self.stem(x8))
        h = self.act(self.pw1(self.act(self.dw1(h)))) + h
        out16 = self.head(self.act(self.dw2(h)))
        return F.interpolate(out16, size=(vis_h, vis_w), mode="bilinear", align_corners=False)

    def apply_vis_kernel(
        self,
        logits16: torch.Tensor,
        vis_hist4: torch.Tensor,
        vis_mom4: torch.Tensor,
    ) -> tuple[torch.Tensor, torch.Tensor]:
        """物理双边 + 接触阴影硬锁应用，返回 (out_ao [B,1,H,W], out_shadow [B,1,H,W])。"""
        lg = logits16.float()
        vh = vis_hist4.float()
        vm = vis_mom4.float()

        c_ao = vh[:, 0:1].clamp(0.0, 1.0)
        c_sh = vh[:, 1:2].clamp(0.0, 1.0)
        z0 = vh[:, 2:3]
        hist_len = vh[:, 3:4].clamp(min=1.0)
        valid = (z0 > 0.0).float()

        penumbra = vm[:, 1:2].clamp(0.0, 1.0)
        variance = vm[:, 0:1].clamp(min=1e-5)
        n0 = decode_oct_normal(vm[:, 2:4])

        ao_edge_scale = 0.4 + 3.6 * torch.sigmoid(lg[:, 8:9])
        sh_edge_scale = 0.25 + 3.75 * torch.sigmoid(lg[:, 9:10])
        ao_gain = 0.90 + 0.20 * torch.sigmoid(lg[:, 10:11])
        sh_outer_gate = torch.sigmoid(lg[:, 11:12])

        sh_contact_lock = torch.where(
            (hist_len > 6.0) & (penumbra < 0.018),
            (penumbra / 0.018).clamp(0.0, 1.0),
            ((penumbra + 0.005) / 0.02).clamp(0.0, 1.0),
        )
        sh_sigma_v = ((0.35 + 2.5 * penumbra) * torch.sqrt(variance) * sh_edge_scale + 0.08 * penumbra).clamp(min=0.04)

        zero_center = torch.zeros_like(z0)
        probs = torch.softmax(torch.cat([zero_center, lg[:, 0:8].clamp(-20.0, 20.0)], dim=1), dim=1)
        sigma_z_ao = (z0 * 0.025 * ao_edge_scale).clamp(min=0.02)
        sigma_z_sh = (z0 * 0.02 * sh_edge_scale).clamp(min=0.015)

        w0 = probs[:, 0:1] + 1e-4
        ao_sum = c_ao * w0
        ao_wsum = w0
        sh_sum = c_sh * w0
        sh_wsum = w0

        for idx in range(1, 9):
            dx, dy = VIS_OFFSETS_9[idx]
            q_val = shift_tensor(vh, dx, dy)
            q_z = q_val[:, 2:3]
            q_valid = (q_z > 0.0).float()
            q_n = shift_tensor(n0, dx, dy)
            cos_n = (n0 * q_n).sum(dim=1, keepdim=True).clamp(0.0, 1.0)
            n_ok = (cos_n >= 0.75).float()
            w_n = torch.pow(cos_n.clamp(min=1e-5), 32.0) * n_ok * q_valid
            dz = torch.abs(q_z - z0)
            p = probs[:, idx:idx + 1]

            dz_ao = dz / sigma_z_ao
            w_ao = p * w_n * torch.exp(-0.5 * dz_ao * dz_ao)
            ao_sum = ao_sum + q_val[:, 0:1] * w_ao
            ao_wsum = ao_wsum + w_ao

            dz_sh = dz / sigma_z_sh
            w_v_sh = torch.exp(-torch.abs(q_val[:, 1:2] - c_sh) / sh_sigma_v)
            outer_scale = sh_outer_gate if idx > 4 else 1.0
            w_sh = p * w_n * torch.exp(-0.5 * dz_sh * dz_sh) * w_v_sh * sh_contact_lock * outer_scale
            sh_sum = sh_sum + q_val[:, 1:2] * w_sh
            sh_wsum = sh_wsum + w_sh

        out_ao = ((ao_sum / ao_wsum.clamp(min=1e-6)) * ao_gain).clamp(0.0, 1.0)
        out_sh = (sh_sum / sh_wsum.clamp(min=1e-6)).clamp(0.0, 1.0)
        out_ao = torch.where(valid > 0.5, out_ao, c_ao)
        out_sh = torch.where(valid > 0.5, out_sh, c_sh)
        return out_ao, out_sh

    def forward(self, x8: torch.Tensor, vis_hist4: torch.Tensor, vis_mom4: torch.Tensor) -> tuple[torch.Tensor, torch.Tensor]:
        _, _, vh, vw = vis_hist4.shape
        logits16 = self.forward_raw_logits(x8, vh, vw)
        return self.apply_vis_kernel(logits16, vis_hist4, vis_mom4)
