"""Flare Engine 二期全场景通用光追核预测网络（1/8 分辨率 24ch 融合 ConvNeXt + 片上两级无孔洞滤波）。
模型前向与 Resources/Shaders/RayTracingNeural.hlsl 中的 CSIndConv0..3 + CSApplyNeuralKernel 逐行等价：
  - 4,130 参数（8.07 KiB FP16），0.123 GMACs @ 240x135；
  - 片上两级无孔洞融合（3x3 致密双边预积分 + 13-tap ±4 多环神经核 = 11x11 无十字星斑等效感受野）；
  - 升级 ③：GGX 微表面掠射角各向异性椭圆反射核（带平面曲率安全锁 + 粗糙度自适应预积分混合）；
  - 升级 ④：26 通道输出含死区零开销自适应时域/3x3 Raw 门控（静止像素精确跳过全局 Raw 读取）。
"""
import torch
import torch.nn as nn
import torch.nn.functional as F

# 二期 GI 13-tap 多环偏移：外环 ±4 半屏叠加 3x3 致密双边预积分 -> 11x11 (22x22 全屏) 无孔洞感受野
GI_OFFSETS = (
    (0, 0),
    (-1, 0), (1, 0), (0, -1), (0, 1),
    (-2, -2), (2, -2), (-2, 2), (2, 2),
    (-4, 0), (4, 0), (0, -4), (0, 4),
)

# 9 个 Specular 局部核基偏移（运行时沿视线法线投影做各向异性椭圆拉伸，限幅 ±4）
SPEC_OFFSETS = (
    (0, 0),
    (-1, 0), (1, 0), (0, -1), (0, 1),
    (-1, -1), (1, -1), (-1, 1), (1, 1),
)

DENSE_3X3_NEIGHBORS = (
    (-1, -1), (0, -1), (1, -1),
    (-1, 0),           (1, 0),
    (-1, 1),  (0, 1),  (1, 1),
)


def signed_log1p(x: torch.Tensor) -> torch.Tensor:
    return torch.sign(x) * torch.log1p(torch.abs(x))


def signed_expm1(x: torch.Tensor) -> torch.Tensor:
    return torch.sign(x) * torch.expm1(torch.abs(x).clamp(max=10.0))


def shift_tensor(t: torch.Tensor, dx: int, dy: int) -> torch.Tensor:
    """按 clamp-to-edge 边界语义偏移 [B, C, H, W]，对应 HLSL clamp(p + int2(dx, dy), 0, extent-1)。"""
    if dx == 0 and dy == 0:
        return t
    _, _, h, w = t.shape
    pad_l = max(0, -dx)
    pad_r = max(0, dx)
    pad_t = max(0, -dy)
    pad_b = max(0, dy)
    padded = F.pad(t, (pad_l, pad_r, pad_t, pad_b), mode="replicate")
    y0 = max(0, dy)
    x0 = max(0, dx)
    return padded[:, :, y0:y0 + h, x0:x0 + w]


def preintegrate_3x3(
    gi: torch.Tensor,
    spec: torch.Tensor,
    z0: torch.Tensor,
    n0: torch.Tensor,
) -> tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
    """片上 3x3 致密双边预积分（与 HLSL gsPreGi / gsPreSpec 逐像素等价）并返回十字最小法线点积。"""
    sigma_z_pre = (z0 * 0.03 + 0.03).clamp(min=1e-4)
    g_acc = gi
    s_acc = spec
    w_acc = torch.ones_like(z0)
    min_cross_cos = torch.ones_like(z0)

    for dx, dy in DENSE_3X3_NEIGHBORS:
        zq = shift_tensor(z0, dx, dy)
        nq = shift_tensor(n0, dx, dy)
        gq = shift_tensor(gi, dx, dy)
        sq = shift_tensor(spec, dx, dy)
        tap_valid = (zq > 0.0).float()
        dz = torch.abs(zq - z0) / sigma_z_pre
        w_z = torch.exp(-0.5 * dz * dz)
        cos_n = (n0 * nq).sum(dim=1, keepdim=True).clamp(min=0.0)
        if abs(dx) + abs(dy) == 1:
            eff_cos = torch.where(tap_valid > 0.5, cos_n, torch.ones_like(cos_n))
            min_cross_cos = torch.minimum(min_cross_cos, eff_cos)
        w = tap_valid * w_z * torch.pow(cos_n, 16.0)
        g_acc = g_acc + gq * w
        s_acc = s_acc + sq * w
        w_acc = w_acc + w

    inv_w = 1.0 / w_acc.clamp(min=1e-6)
    return g_acc * inv_w, s_acc * inv_w, min_cross_cos


def filter_raw_3x3(
    r_val: torch.Tensor,
    z0: torch.Tensor,
    n0: torch.Tensor,
    sigma_z: torch.Tensor,
    n_pow: torch.Tensor | float,
) -> torch.Tensor:
    """对单帧原始光照做 3x3 致密双边过滤（仅在去遮挡死区门控激活时生效）。"""
    acc = r_val
    w_acc = torch.ones_like(z0)
    sig = sigma_z.clamp(min=1e-4)
    for dx, dy in DENSE_3X3_NEIGHBORS:
        zq = shift_tensor(z0, dx, dy)
        nq = shift_tensor(n0, dx, dy)
        rq = shift_tensor(r_val, dx, dy)
        tap_valid = (zq > 0.0).float()
        dz = torch.abs(zq - z0) / sig
        w_z = torch.exp(-0.5 * dz * dz)
        cos_n = (n0 * nq).sum(dim=1, keepdim=True).clamp(min=1e-5 if torch.is_tensor(n_pow) else 0.0)
        w_n = torch.pow(cos_n, n_pow)
        w = tap_valid * w_z * w_n
        acc = acc + rq * w
        w_acc = w_acc + w
    return acc / w_acc.clamp(min=1e-6)


class FlareRtKpnNet(nn.Module):
    """1/8 分辨率 24ch 融合深度可分离 ConvNeXt 间接光核预测网络（4,130 参数，~8.07 KiB FP16）。
    输出 26 通道核参数语义：
      0..11 : GI 12 个邻域偏移 logits（中心固定 0.0）
      12    : GI 有界乘法去偏增益 gi_gain = 0.80 + 0.50 * sigmoid(ch12)
      13..20: Spec 8 个邻域偏移 logits（中心固定 0.0）
      21    : Spec 有界乘法去偏增益 spec_gain = 0.80 + 0.50 * sigmoid(ch21)
      22    : GI 双边深度锐度门控 gi_edge_scale = 0.5 + 3.5 * sigmoid(ch22)
      23    : Spec 双边深度锐度门控 spec_edge_scale = 0.5 + 3.5 * sigmoid(ch23)
      24    : GI 死区 Raw 去遮挡门控 raw_mix_gi = clamp((sigmoid(-ch24 - 1.6) - 0.05) / 0.95, 0, 1)
      25    : Spec 死区 Raw 去遮挡门控 raw_mix_sp = clamp((sigmoid(-ch25 - 1.6) - 0.05) / 0.95, 0, 1)
    """

    def __init__(self) -> None:
        super().__init__()
        self.conv_stem = nn.Conv2d(16, 24, kernel_size=2, stride=2, padding=0, bias=True)
        self.dw1 = nn.Conv2d(24, 24, kernel_size=3, stride=1, padding=1, groups=24, bias=True)
        self.pw1 = nn.Conv2d(24, 24, kernel_size=1, stride=1, padding=0, bias=True)
        self.dw2 = nn.Conv2d(24, 24, kernel_size=3, stride=1, padding=2, dilation=2, groups=24, bias=True)
        self.pw2 = nn.Conv2d(24, 24, kernel_size=1, stride=1, padding=0, bias=True)
        self.dw3 = nn.Conv2d(24, 24, kernel_size=3, stride=1, padding=1, groups=24, bias=True)
        self.head = nn.Conv2d(24, 26, kernel_size=1, stride=1, padding=0, bias=True)
        self.act = nn.LeakyReLU(negative_slope=0.1, inplace=False)

        nn.init.zeros_(self.head.bias)
        with torch.no_grad():
            self.head.weight.mul_(0.15)
            self.head.bias[0:12].fill_(-0.2)
            self.head.bias[12:13].fill_(-0.4)
            self.head.bias[13:21].fill_(-1.0)
            self.head.bias[21:22].fill_(-0.4)
            self.head.bias[22:24].fill_(0.0)
            self.head.bias[24:26].fill_(0.5)

    def forward_raw_logits(self, x16: torch.Tensor) -> torch.Tensor:
        """先对有效像素做 2x2 汇聚到 1/4 屏，再经 2x2 stem 下采样至 1/8 屏预测平滑核并双线性升采样至半屏。"""
        _, _, h, w = x16.shape
        pad_h = (4 - (h % 4)) % 4
        pad_w = (4 - (w % 4)) % 4
        xp = F.pad(x16, (0, pad_w, 0, pad_h), mode="replicate") if (pad_h or pad_w) else x16
        v = (xp[:, 6:7] > 0.0).float()
        x_q = F.avg_pool2d(xp * v, kernel_size=2, stride=2) / F.avg_pool2d(v, kernel_size=2, stride=2).clamp(min=0.25)

        e = self.act(self.conv_stem(x_q))
        e = self.act(self.pw1(self.act(self.dw1(e)))) + e
        e = self.act(self.pw2(self.act(self.dw2(e)))) + e
        out26 = self.head(self.act(self.dw3(e)))
        return F.interpolate(out26, size=(h, w), mode="bilinear", align_corners=False)

    def apply_kernel(
        self,
        logits26: torch.Tensor,
        hist_gi: torch.Tensor,
        hist_spec: torch.Tensor,
        view_dist: torch.Tensor,
        view_normal: torch.Tensor,
        roughness: torch.Tensor,
        raw_gi: torch.Tensor | None = None,
        raw_spec: torch.Tensor | None = None,
        enable_aniso: bool = True,
        enable_temp_gate: bool = True,
    ) -> tuple[torch.Tensor, torch.Tensor]:
        """物理能量守恒两级核应用：3x3 预积分 * 13-tap GI / 9-tap GGX 各向异性 Spec * 死区 Raw 门控 * 镜面直通。"""
        logits = logits26.float()
        gi = hist_gi.float()
        spec = hist_spec.float()
        r_gi = gi if raw_gi is None else raw_gi.float()
        r_spec = spec if raw_spec is None else raw_spec.float()
        z0 = view_dist.float()
        n0 = F.normalize(view_normal.float(), dim=1, eps=1e-5)
        rough = roughness.float()
        valid = (z0 > 0.0).float()

        b, _, img_h, img_w = z0.shape
        device = z0.device

        # Stage A: 片上 3x3 致密双边预积分
        gi_pre, spec_pre, min_cross_cos = preintegrate_3x3(gi, spec, z0, n0)

        zero_center = torch.zeros_like(z0)
        gi_gain = 0.80 + 0.50 * torch.sigmoid(logits[:, 12:13])
        spec_gain = 0.80 + 0.50 * torch.sigmoid(logits[:, 21:22])
        gi_edge_scale = 0.5 + 3.5 * torch.sigmoid(logits[:, 22:23])
        spec_edge_scale = 0.5 + 3.5 * torch.sigmoid(logits[:, 23:24])

        # Stage B1: GI 13-tap 多环双边安全核（作用于 gi_pre -> 11x11 无孔洞感受野）
        gi_logits13 = torch.cat([zero_center, logits[:, 0:12].clamp(-20.0, 20.0)], dim=1)
        gi_probs = torch.softmax(gi_logits13, dim=1)
        sigma_z_gi = (z0 * 0.035 + 0.04) * gi_edge_scale
        w0_gi = gi_probs[:, 0:1] + 1e-4
        gi_sum = gi_pre * w0_gi
        gi_wsum = w0_gi

        for idx in range(1, 13):
            dx, dy = GI_OFFSETS[idx]
            z_tap = shift_tensor(z0, dx, dy)
            n_tap = shift_tensor(n0, dx, dy)
            gi_tap = shift_tensor(gi_pre, dx, dy)
            tap_valid = (z_tap > 0.0).float()
            dz = torch.abs(z_tap - z0) / sigma_z_gi.clamp(min=1e-4)
            w_z = torch.exp(-0.5 * dz * dz)
            cos_n = (n0 * n_tap).sum(dim=1, keepdim=True).clamp(min=0.0)
            w_n = torch.pow(cos_n, 16.0)
            w = gi_probs[:, idx:idx + 1] * (tap_valid * w_z * w_n)
            gi_sum = gi_sum + gi_tap * w
            gi_wsum = gi_wsum + w

        gi_filtered = gi_sum / gi_wsum.clamp(min=1e-6)
        if enable_temp_gate:
            raw_mix_gi = ((torch.sigmoid(-logits[:, 24:25] - 1.6) - 0.05) / 0.95).clamp(0.0, 1.0)
            r_gi_3x3 = filter_raw_3x3(r_gi, z0, n0, sigma_z_gi, 16.0)
            gi_filtered = gi_filtered * (1.0 - raw_mix_gi) + r_gi_3x3 * raw_mix_gi
        out_gi = (gi_filtered * gi_gain).clamp(min=0.0) * valid

        # Stage B2: Specular 9-tap 向量化 GGX 各向异性椭圆核 + 粗糙度自适应预积分 + roughness < 0.06 镜面直通
        spec_logits9 = torch.cat([zero_center, logits[:, 13:21].clamp(-20.0, 20.0)], dim=1)
        spec_probs = torch.softmax(spec_logits9, dim=1)
        sigma_z_spec = (z0 * 0.025 + 0.03) * spec_edge_scale
        spec_n_pow = 48.0 - 34.0 * rough.clamp(0.0, 1.0)
        rough_pre_mix = ((rough - 0.22) * 2.2).clamp(0.0, 1.0)

        w0_sp = spec_probs[:, 0:1] + 1e-4
        c_sp = spec * (1.0 - rough_pre_mix) + spec_pre * rough_pre_mix
        spec_sum = c_sp * w0_sp
        spec_wsum = w0_sp

        if enable_aniso:
            xy_len = torch.sqrt(n0[:, 0:1] ** 2 + n0[:, 1:2] ** 2 + 1e-12)
            has_xy = (xy_len > 0.08).float()
            u_maj_x = has_xy * (n0[:, 0:1] / xy_len)
            u_maj_y = has_xy * (n0[:, 1:2] / xy_len) + (1.0 - has_xy)
            u_min_x = has_xy * (-u_maj_y) + (1.0 - has_xy)
            u_min_y = has_xy * u_maj_x
            flatness = ((min_cross_cos - 0.92) / 0.07).clamp(0.0, 1.0)
            aniso_stretch = 1.0 + has_xy * flatness * (1.0 - torch.abs(n0[:, 2:3])) * (rough * 2.2).clamp(0.0, 1.0) * 1.25

            bx_t = torch.tensor([o[0] for o in SPEC_OFFSETS[1:]], device=device, dtype=torch.float32).view(1, 8, 1, 1)
            by_t = torch.tensor([o[1] for o in SPEC_OFFSETS[1:]], device=device, dtype=torch.float32).view(1, 8, 1, 1)
            ox = torch.round(u_min_x * bx_t + u_maj_x * (by_t * aniso_stretch)).clamp(-4.0, 4.0).long()
            oy = torch.round(u_min_y * bx_t + u_maj_y * (by_t * aniso_stretch)).clamp(-4.0, 4.0).long()

            ys = torch.arange(img_h, device=device, dtype=torch.long).view(1, 1, img_h, 1)
            xs = torch.arange(img_w, device=device, dtype=torch.long).view(1, 1, 1, img_w)
            qx = (xs + ox).clamp(0, img_w - 1)
            qy = (ys + oy).clamp(0, img_h - 1)
            flat_idx = (qy * img_w + qx).reshape(b, 1, 8 * img_h * img_w)

            # 单次合并收集 z0(1) + n0(3) + spec(3) + spec_pre(3) = 10 通道，CUDA 训练提速 ~3x
            packed = torch.cat([z0, n0, spec, spec_pre], dim=1).reshape(b, 10, img_h * img_w)
            gathered = torch.gather(packed, 2, flat_idx.expand(b, 10, 8 * img_h * img_w)).view(b, 10, 8, img_h, img_w)

            z_taps = gathered[:, 0]       # [B, 8, H, W]
            n_taps = gathered[:, 1:4]     # [B, 3, 8, H, W]
            sp_raw_taps = gathered[:, 4:7]
            sp_pre_taps = gathered[:, 7:10]
            rpm = rough_pre_mix.unsqueeze(2)  # [B, 1, 1, H, W]
            sp_taps = sp_raw_taps * (1.0 - rpm) + sp_pre_taps * rpm

            tap_valid = (z_taps > 0.0).float()
            dz = torch.abs(z_taps - z0) / sigma_z_spec.clamp(min=1e-4)
            w_z = torch.exp(-0.5 * dz * dz)
            cos_n = (n0.unsqueeze(2) * n_taps).sum(dim=1).clamp(min=1e-5)
            w_n = torch.pow(cos_n, spec_n_pow)
            w_all = spec_probs[:, 1:9] * (tap_valid * w_z * w_n)  # [B, 8, H, W]

            spec_sum = spec_sum + (sp_taps * w_all.unsqueeze(1)).sum(dim=2)
            spec_wsum = spec_wsum + w_all.sum(dim=1, keepdim=True)
        else:
            for idx in range(1, 9):
                bx, by = SPEC_OFFSETS[idx]
                z_tap = shift_tensor(z0, bx, by)
                n_tap = shift_tensor(n0, bx, by)
                sp_tap = shift_tensor(spec, bx, by) * (1.0 - rough_pre_mix) + shift_tensor(spec_pre, bx, by) * rough_pre_mix
                tap_valid = (z_tap > 0.0).float()
                dz = torch.abs(z_tap - z0) / sigma_z_spec.clamp(min=1e-4)
                w_z = torch.exp(-0.5 * dz * dz)
                cos_n = (n0 * n_tap).sum(dim=1, keepdim=True).clamp(min=1e-5)
                w_n = torch.pow(cos_n, spec_n_pow)
                w = spec_probs[:, idx:idx + 1] * (tap_valid * w_z * w_n)
                spec_sum = spec_sum + sp_tap * w
                spec_wsum = spec_wsum + w

        sp_filtered = spec_sum / spec_wsum.clamp(min=1e-6)
        if enable_temp_gate:
            raw_mix_sp = ((torch.sigmoid(-logits[:, 25:26] - 1.6) - 0.05) / 0.95).clamp(0.0, 1.0)
            r_sp_3x3 = filter_raw_3x3(r_spec, z0, n0, sigma_z_spec, spec_n_pow)
            sp_filtered = sp_filtered * (1.0 - raw_mix_sp) + r_sp_3x3 * raw_mix_sp
        filtered_spec = sp_filtered * spec_gain
        mirror_mask = (rough < 0.06).float()
        out_spec = (mirror_mask * spec + (1.0 - mirror_mask) * filtered_spec) * valid
        return out_gi, out_spec

    def forward(
        self,
        x16: torch.Tensor,
        hist_gi: torch.Tensor,
        hist_spec: torch.Tensor,
        view_dist: torch.Tensor,
        view_normal: torch.Tensor,
        roughness: torch.Tensor,
        raw_gi: torch.Tensor | None = None,
        raw_spec: torch.Tensor | None = None,
    ) -> tuple[torch.Tensor, torch.Tensor]:
        logits26 = self.forward_raw_logits(x16)
        return self.apply_kernel(logits26, hist_gi, hist_spec, view_dist, view_normal, roughness, raw_gi, raw_spec)


def count_parameters(model: nn.Module) -> int:
    return sum(p.numel() for p in model.parameters())
