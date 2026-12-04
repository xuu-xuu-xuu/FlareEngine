"""Flare Engine 四期（Route A / SENN4）阶段 1 可见性（太阳软阴影 + RTAO）神经引导物理半径 ReBLUR 网络。
模型前向与 Resources/Shaders/RayTracingNeural.hlsl 中的 CSVisConv0..2 + CSVisPassA + CSApplyVisNeural 逐行等价：
  - 1,392 参数（2.72 KiB FP16），0.170 GMACs @ 240x135；
  - 物理屏幕投影半径（100% 分辨率与 FOV 无关：360p == 1080p == 4K）；
  - 双趟互补多环级联（PassA 13-tap + 半影膨胀 + PassB 9-tap = 22-tap 覆盖最大 37x37 全屏无孔洞）；
  - 彻底消除 1080p 户外石砖地面 10-20px 云状斑驳与软阴影半影斑块噪点，同时锁定接触阴影根部锐度。
"""
import math
import torch
import torch.nn as nn
import torch.nn.functional as F

from model import gather_offsets_2d, _broadcast_param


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
    """融合深度可分离 ConvNeXt 可见性神经核预测网络（1,392 参数，2.72 KiB FP16）。
    输入 x8 [B, 8, evenQH, evenQW]（由全分辨率 R32_UINT visHistory/visMoments 4x4 有效汇聚得到）：
      0: ao_hist, 1: shadow_hist, 2: sqrt(variance), 3: max_penumbra,
      4..6: view_normal (xyz), 7: hist_len / 15
    输出 16 通道无量纲参数（双线性升采样至全分辨率 visH x visW）：
      0..3  : PassA 4 环 logits（cross1, midDiag, outerAo, outerSh；中心固定 0.0）
      4..11 : PassB 8 个独立方向 logits（1..4 内十字 + 5..8 外对角；中心固定 0.0）
      12    : ao_edge_scale = 0.4 + 3.6 * sigmoid(ch12)
      13    : sh_edge_scale = 0.25 + 3.75 * sigmoid(ch13)
      14    : ao_gain = 0.92 + 0.16 * sigmoid(ch14)
      15    : contact_soft = 0.5 + 1.5 * sigmoid(ch15)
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
            self.head.bias[0] = 0.2
            self.head.bias[1] = 0.0
            self.head.bias[2] = -0.2
            self.head.bias[3] = -0.2
            self.head.bias[4:12].fill_(-0.2)
            self.head.bias[12:16].fill_(0.0)

    def forward_raw_logits(self, x8: torch.Tensor, out_h: int, out_w: int) -> torch.Tensor:
        h = self.act(self.stem(x8))
        h = self.act(self.pw1(self.act(self.dw1(h)))) + h
        out16 = self.head(self.act(self.dw2(h)))
        return F.interpolate(out16, size=(out_h, out_w), mode="bilinear", align_corners=False)

    def apply_vis_kernel(
        self,
        logits16: torch.Tensor,
        vis_hist4: torch.Tensor,
        vis_mom4: torch.Tensor,
        proj_y: torch.Tensor | float | None = None,
        ao_radius: torch.Tensor | float | None = None,
        frame_h: torch.Tensor | float | None = None,
    ) -> tuple[torch.Tensor, torch.Tensor]:
        """双趟物理投影半径可见性滤波（与 HLSL CSVisPassA + CSApplyVisNeural 逐行等价）。"""
        lg = logits16.float()
        vh = vis_hist4.float()
        vm = vis_mom4.float()

        c_ao = vh[:, 0:1].clamp(0.0, 1.0)
        c_sh = vh[:, 1:2].clamp(0.0, 1.0)
        z0 = vh[:, 2:3]
        hist_len = vh[:, 3:4].clamp(min=1.0)
        variance = vm[:, 0:1].clamp(min=1e-5)
        penumbra = vm[:, 1:2].clamp(0.0, 1.0)
        n0 = decode_oct_normal(vm[:, 2:4])
        valid = (z0 > 0.0).float()

        _, _, img_h, _ = z0.shape
        py_t = _broadcast_param(proj_y, 2.1445, z0)
        ao_rad_t = _broadcast_param(ao_radius, 2.5, z0)
        vis_h_t = _broadcast_param(frame_h, float(img_h), z0)

        h_scale = vis_h_t * (1.0 / 1080.0)
        focal_px = 0.5 * vis_h_t * py_t
        hist_shrink = 1.0 + (0.75 - 1.0) * ((hist_len - 1.0) * 0.1).clamp(0.0, 1.0)
        r_ao_base = ((ao_rad_t * focal_px / z0.clamp(min=0.25)) * 0.085 * hist_shrink).clamp(
            min=2.0 * h_scale, max=13.0 * h_scale
        )

        ao_edge_scale = 0.4 + 3.6 * torch.sigmoid(lg[:, 12:13])
        sh_edge_scale = 0.25 + 3.75 * torch.sigmoid(lg[:, 13:14])
        ao_gain = 0.92 + 0.16 * torch.sigmoid(lg[:, 14:15])
        contact_soft = 0.5 + 1.5 * torch.sigmoid(lg[:, 15:16])

        sigma_z_ao = (z0 * 0.025 * ao_edge_scale).clamp(min=0.02)
        sigma_z_sh = (z0 * 0.020 * sh_edge_scale).clamp(min=0.015)

        zero_c = torch.zeros_like(z0)
        one_l = torch.ones_like(z0, dtype=torch.long)
        zero_l = torch.zeros_like(z0, dtype=torch.long)

        # =====================================================================
        # Pass A: 13-tap Physical-Radius Wide Blur + Penumbra Dilation
        # =====================================================================
        r_sh_a = (penumbra * 0.16 * vis_h_t).clamp(max=15.0 * h_scale)
        r_vis_a = torch.maximum(r_ao_base, r_sh_a)
        d_a1 = torch.round(r_vis_a * 0.36).clamp(min=1.0).long()
        d_a2 = torch.round(r_vis_a * 0.92).clamp(min=2.0).long()

        ox_a = torch.cat([
            -one_l, one_l, zero_l, zero_l,
            -d_a1, d_a1, -d_a1, d_a1,
            -d_a2, d_a2, zero_l, zero_l,
        ], dim=1)
        oy_a = torch.cat([
            zero_l, zero_l, -one_l, one_l,
            -d_a1, -d_a1, d_a1, d_a1,
            zero_l, zero_l, -d_a2, d_a2,
        ], dim=1)
        dist_a = torch.cat([
            torch.ones_like(z0).expand(-1, 4, -1, -1),
            (d_a1.float() * math.sqrt(2.0)).expand(-1, 4, -1, -1),
            d_a2.float().expand(-1, 4, -1, -1),
        ], dim=1)

        r_ao_p = torch.softmax(torch.cat([zero_c, lg[:, 0:3].clamp(-20.0, 20.0)], dim=1), dim=1)
        r_sh_p = torch.softmax(torch.cat([zero_c, lg[:, 0:2].clamp(-20.0, 20.0), lg[:, 3:4].clamp(-20.0, 20.0)], dim=1), dim=1)
        tap_ao_p = torch.cat([
            (r_ao_p[:, 1:2] * 0.25).expand(-1, 4, -1, -1),
            (r_ao_p[:, 2:3] * 0.25).expand(-1, 4, -1, -1),
            (r_ao_p[:, 3:4] * 0.25).expand(-1, 4, -1, -1),
        ], dim=1)
        tap_sh_p = torch.cat([
            (r_sh_p[:, 1:2] * 0.25).expand(-1, 4, -1, -1),
            (r_sh_p[:, 2:3] * 0.25).expand(-1, 4, -1, -1),
            (r_sh_p[:, 3:4] * 0.25).expand(-1, 4, -1, -1),
        ], dim=1)

        sh_contact_a = ((penumbra * contact_soft + torch.where(hist_len < 4.5, torch.full_like(z0, 0.008), zero_c)) / 0.016).clamp(0.0, 1.0)
        sh_sig_v_a = ((0.45 + 3.0 * penumbra) * torch.sqrt(variance) * sh_edge_scale + 0.12 * penumbra).clamp(min=0.05)

        with torch.no_grad():
            packed_a = torch.cat([c_ao, c_sh, z0, penumbra, n0], dim=1)  # 7ch 常量输入，无需反向散射
            g_a = gather_offsets_2d(packed_a, ox_a, oy_a)
            q_ao_a = g_a[:, 0]
            q_sh_a = g_a[:, 1]
            q_z_a = g_a[:, 2]
            q_pen_a = g_a[:, 3]
            q_n_a = g_a[:, 4:7]

            v_a = (q_z_a > 0.0).float()
            cos_a = (n0.unsqueeze(2) * q_n_a).sum(dim=1).clamp(0.0, 1.0)
            n_ok_a = (cos_a >= 0.75).float()
            c2 = cos_a * cos_a
            c4 = c2 * c2
            c8 = c4 * c4
            c16 = c8 * c8
            w_n_a = (c16 * c16) * n_ok_a * v_a
            dz_a = torch.abs(q_z_a - z0)
            r_rat_ao_a = dist_a / r_ao_base.clamp(min=0.5)
            r_rat_sh_a = dist_a / r_sh_a.clamp(min=0.35)
            r_rat_ao_a_sq = r_rat_ao_a * r_rat_ao_a
            r_rat_sh_a_sq = r_rat_sh_a * r_rat_sh_a
            abs_dsh_a = torch.abs(q_sh_a - c_sh)

        dz_ao_a = dz_a / sigma_z_ao
        w_ao_a = tap_ao_p * w_n_a * torch.exp(-0.5 * (dz_ao_a * dz_ao_a + r_rat_ao_a_sq))

        dz_sh_a = dz_a / sigma_z_sh
        w_z_sh_a = torch.exp(-0.5 * dz_sh_a * dz_sh_a)
        w_sh_a = (
            tap_sh_p * w_n_a
            * torch.exp(-0.5 * (dz_sh_a * dz_sh_a + r_rat_sh_a_sq) - abs_dsh_a / sh_sig_v_a)
            * sh_contact_a
        )

        w0_ao_a = r_ao_p[:, 0:1] + 1e-4
        w0_sh_a = r_sh_p[:, 0:1] + 1e-4
        ao_a = ((c_ao * w0_ao_a + (q_ao_a * w_ao_a).sum(dim=1, keepdim=True)) / (w0_ao_a + w_ao_a.sum(dim=1, keepdim=True)).clamp(min=1e-6)).clamp(0.0, 1.0)
        sh_a = ((c_sh * w0_sh_a + (q_sh_a * w_sh_a).sum(dim=1, keepdim=True)) / (w0_sh_a + w_sh_a.sum(dim=1, keepdim=True)).clamp(min=1e-6)).clamp(0.0, 1.0)
        pen_a = torch.maximum(penumbra, (q_pen_a * w_n_a * w_z_sh_a * 0.95).amax(dim=1, keepdim=True)).clamp(0.0, 1.0).detach()
        var_a = (variance * 0.4).clamp(min=1e-5)

        # =====================================================================
        # Pass B: 9-tap Complementary Tight Cleanup (Directional Steering)
        # =====================================================================
        with torch.no_grad():
            r_sh_b_base = (pen_a * 0.16 * vis_h_t).clamp(max=15.0 * h_scale)
            r_vis_b = torch.maximum(r_ao_base, r_sh_b_base)
            d_b1 = torch.round(r_vis_b * 0.20).clamp(min=1.0).long()
            d_b2 = torch.round(r_vis_b * 0.34).clamp(min=1.0).long()

            ox_b = torch.cat([-d_b1, d_b1, zero_l, zero_l, -d_b2, d_b2, -d_b2, d_b2], dim=1)
            oy_b = torch.cat([zero_l, zero_l, -d_b1, d_b1, -d_b2, -d_b2, d_b2, d_b2], dim=1)
            dist_b = torch.cat([
                d_b1.float().expand(-1, 4, -1, -1),
                (d_b2.float() * math.sqrt(2.0)).expand(-1, 4, -1, -1),
            ], dim=1)

            geom_b = gather_offsets_2d(torch.cat([z0, n0], dim=1), ox_b, oy_b)
            q_z_b = geom_b[:, 0]
            q_n_b = geom_b[:, 1:4]
            v_b = (q_z_b > 0.0).float()
            cos_b = (n0.unsqueeze(2) * q_n_b).sum(dim=1).clamp(0.0, 1.0)
            n_ok_b = (cos_b >= 0.75).float()
            cb2 = cos_b * cos_b
            cb4 = cb2 * cb2
            cb8 = cb4 * cb4
            cb16 = cb8 * cb8
            w_n_b = (cb16 * cb16) * n_ok_b * v_b
            dz_b = torch.abs(q_z_b - z0)
            r_rat_ao_b_sq = (dist_b / (0.48 * r_ao_base).clamp(min=0.5)) ** 2
            r_rat_sh_b_sq = (dist_b / (0.48 * r_sh_b_base).clamp(min=0.35)) ** 2

        p_b = torch.softmax(torch.cat([zero_c, lg[:, 4:12].clamp(-20.0, 20.0)], dim=1), dim=1)
        sh_contact_b = ((pen_a * contact_soft + torch.where(hist_len < 4.5, torch.full_like(z0, 0.008), zero_c)) / 0.016).clamp(0.0, 1.0)
        sh_sig_v_b = ((0.35 + 2.5 * pen_a) * torch.sqrt(var_a) * sh_edge_scale + 0.10 * pen_a).clamp(min=0.04)

        val_b = gather_offsets_2d(torch.cat([ao_a, sh_a], dim=1), ox_b, oy_b)  # 仅对 2ch 中间光照建图
        q_ao_b = val_b[:, 0]
        q_sh_b = val_b[:, 1]

        dz_ao_b = dz_b / sigma_z_ao
        w_ao_b = p_b[:, 1:9] * w_n_b * torch.exp(-0.5 * (dz_ao_b * dz_ao_b + r_rat_ao_b_sq))

        dz_sh_b = dz_b / sigma_z_sh
        w_sh_b = (
            p_b[:, 1:9] * w_n_b
            * torch.exp(-0.5 * (dz_sh_b * dz_sh_b + r_rat_sh_b_sq) - torch.abs(q_sh_b - sh_a) / sh_sig_v_b)
            * sh_contact_b
        )

        w0_b = p_b[:, 0:1] + 1e-4
        out_ao = (((ao_a * w0_b + (q_ao_b * w_ao_b).sum(dim=1, keepdim=True)) / (w0_b + w_ao_b.sum(dim=1, keepdim=True)).clamp(min=1e-6)) * ao_gain).clamp(0.0, 1.0)
        out_sh = ((sh_a * w0_b + (q_sh_b * w_sh_b).sum(dim=1, keepdim=True)) / (w0_b + w_sh_b.sum(dim=1, keepdim=True)).clamp(min=1e-6)).clamp(0.0, 1.0)
        out_ao = torch.where(valid > 0.5, out_ao, c_ao)
        out_sh = torch.where(valid > 0.5, out_sh, c_sh)
        return out_ao, out_sh

    def forward(
        self,
        x8: torch.Tensor,
        vis_hist4: torch.Tensor,
        vis_mom4: torch.Tensor,
        proj_y: torch.Tensor | float | None = None,
        ao_radius: torch.Tensor | float | None = None,
        frame_h: torch.Tensor | float | None = None,
    ) -> tuple[torch.Tensor, torch.Tensor]:
        out_h, out_w = vis_hist4.shape[2], vis_hist4.shape[3]
        logits16 = self.forward_raw_logits(x8, out_h, out_w)
        return self.apply_vis_kernel(logits16, vis_hist4, vis_mom4, proj_y, ao_radius, frame_h)
