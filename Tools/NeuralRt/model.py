"""Flare Engine 五期满配（Route A / SENN4 v5）全场景通用间接光神经引导物理半径 ReBLUR 网络（统一 13+13 级联 + 去遮挡宽半径助推）。
模型前向与 Resources/Shaders/RayTracingNeural.hlsl 中的 CSIndConv0..3 + CSIndPassA + CSApplyNeuralKernel 逐行等价：
  - 4,180 参数（8.16 KiB FP16），0.123 GMACs @ 240x135；
  - 物理命中距离投影半径（100% 分辨率与 FOV 无关：360p == 1080p == 4K）；
  - 统一 13+13 双趟互补多环级联（PassA ±1 十字 + 中环对角 + 外环宽半径，PassB 互补方向收紧，叠加 histLen < 5 去遮挡宽半径助推）；
  - Signed Karis 感知域 Specular 滤波（彻底消除光滑地板台灯反射白点萤火虫，无需 dLumSp 锁死）。
"""
import math
import torch
import torch.nn as nn
import torch.nn.functional as F

DENSE_3X3_NEIGHBORS = (
    (-1, -1), (0, -1), (1, -1),
    (-1, 0),           (1, 0),
    (-1, 1),  (0, 1),  (1, 1),
)


def signed_log1p(x: torch.Tensor) -> torch.Tensor:
    return torch.sign(x) * torch.log1p(torch.abs(x))


def signed_expm1(x: torch.Tensor) -> torch.Tensor:
    return torch.sign(x) * torch.expm1(torch.abs(x).clamp(max=10.0))


def compress_spec_hdr(c: torch.Tensor) -> torch.Tensor:
    """可逆有符号 Karis 感知压缩（与 HLSL CompressSpecHdr 完全一致）。"""
    m = torch.amax(torch.abs(c), dim=1, keepdim=True)
    return c / (1.0 + m)


def expand_spec_hdr(y: torch.Tensor) -> torch.Tensor:
    """可逆有符号 Karis 感知解压（与 HLSL ExpandSpecHdr 完全一致）。"""
    m = torch.amax(torch.abs(y), dim=1, keepdim=True)
    return y / (1.0 - m).clamp(min=1e-3)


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


def gather_offsets_2d(tensor: torch.Tensor, ox: torch.Tensor, oy: torch.Tensor) -> torch.Tensor:
    """单次融合 CUDA gather：从 [B, C, H, W] 按逐像素整数偏移 ox/oy [B, K, H, W] 采样 [B, C, K, H, W]。"""
    b, c, h, w = tensor.shape
    k = ox.shape[1]
    device = tensor.device
    ys = torch.arange(h, device=device, dtype=torch.long).view(1, 1, h, 1)
    xs = torch.arange(w, device=device, dtype=torch.long).view(1, 1, 1, w)
    qx = (xs + ox).clamp(0, w - 1)
    qy = (ys + oy).clamp(0, h - 1)
    flat_idx = (qy * w + qx).reshape(b, 1, k * h * w)
    gathered = torch.gather(tensor.reshape(b, c, h * w), 2, flat_idx.expand(b, c, k * h * w))
    return gathered.view(b, c, k, h, w)


def filter_raw_3x3(
    r_val: torch.Tensor,
    z0: torch.Tensor,
    n0: torch.Tensor,
    sigma_z: torch.Tensor,
    slope_per_px: torch.Tensor,
    n_pow: torch.Tensor | float,
) -> torch.Tensor:
    """对单帧原始光照做 3x3 致密双边过滤（含掠射平面斜率容差，仅在去遮挡死区门控激活时生效）。"""
    acc = r_val
    w_acc = torch.ones_like(z0)
    sig = sigma_z.clamp(min=1e-4)
    for dx, dy in DENSE_3X3_NEIGHBORS:
        zq = shift_tensor(z0, dx, dy)
        nq = shift_tensor(n0, dx, dy)
        rq = shift_tensor(r_val, dx, dy)
        tap_valid = (zq > 0.0).float()
        tap_dist = math.hypot(dx, dy)
        dz_eff = (torch.abs(zq - z0) - slope_per_px * tap_dist).clamp(min=0.0)
        dz = dz_eff / sig
        w_z = torch.exp(-0.5 * dz * dz)
        cos_n = (n0 * nq).sum(dim=1, keepdim=True).clamp(min=1e-4 if torch.is_tensor(n_pow) else 0.0)
        w_n = torch.pow(cos_n, n_pow)
        w = tap_valid * w_z * w_n
        acc = acc + rq * w
        w_acc = w_acc + w
    return acc / w_acc.clamp(min=1e-6)


def _broadcast_param(val: torch.Tensor | float | None, default: float, ref: torch.Tensor) -> torch.Tensor:
    b = ref.shape[0]
    if val is None:
        return torch.full((b, 1, 1, 1), default, device=ref.device, dtype=torch.float32)
    if not torch.is_tensor(val):
        return torch.full((b, 1, 1, 1), float(val), device=ref.device, dtype=torch.float32)
    return val.float().to(ref.device).view(b, 1, 1, 1)


class FlareRtKpnNet(nn.Module):
    """1/8 分辨率 24ch 融合深度可分离 ConvNeXt 间接光核预测网络（v4 / SENN4：4,180 参数，8.16 KiB FP16）。
    输出 28 通道无量纲核参数语义（等重度 13+13 物理半径 ReBLUR + 掠射平面斜率保边）：
      0..2  : GI PassA 3 环 logits（±1 十字、0.36R 对角、0.92R 外十字；13-way 等重度 Softmax）
      3..10 : GI PassB 13-tap logits（ch3..4 ±1 十字对、ch5..6 0.22R 内十字对、ch7..10 0.38R 外对角独立方向）
      11    : GI PassA 深度保边 gi_passA_edge_scale = 0.5 + 3.0 * sigmoid(ch11)
      12    : GI 有界去偏增益 gi_gain = 0.82 + 0.40 * sigmoid(ch12)
      13..15: Spec PassA 3 环 logits（13-way 等重度 Softmax）
      16..19: Spec PassB 13-tap logits（ch16 各向同性 ±1 十字、ch17 0.22R 环、ch18..19 0.38R 对角对）
      20    : Spec PassA 深度保边 spec_passA_edge_scale = 0.5 + 3.0 * sigmoid(ch20)
      21    : Spec 有界去偏增益 spec_gain = 0.82 + 0.45 * sigmoid(ch21)
      22    : GI PassB 深度保边 gi_edge_scale = 0.5 + 3.5 * sigmoid(ch22)
      23    : Spec PassB 深度保边 spec_edge_scale = 0.5 + 3.5 * sigmoid(ch23)
      24    : GI 死区去遮挡 Raw 门控 raw_mix_gi
      25    : Spec 死区去遮挡 Raw 门控 raw_mix_sp
      26    : GI PassB 温和亮度保边 gi_lum_edge = 0.45 + 2.55 * sigmoid(ch26)（Spec 彻底移除 dLumSp）
      27    : GI 可微径向包络倍率 gi_rad_boost = 0.75 + 0.65 * sigmoid(ch27)
    """

    def __init__(self, out_channels: int = 28) -> None:
        super().__init__()
        self.out_channels = out_channels
        self.conv_stem = nn.Conv2d(16, 24, kernel_size=2, stride=2, padding=0, bias=True)
        self.dw1 = nn.Conv2d(24, 24, kernel_size=3, stride=1, padding=1, groups=24, bias=True)
        self.pw1 = nn.Conv2d(24, 24, kernel_size=1, stride=1, padding=0, bias=True)
        self.dw2 = nn.Conv2d(24, 24, kernel_size=3, stride=1, padding=2, dilation=2, groups=24, bias=True)
        self.pw2 = nn.Conv2d(24, 24, kernel_size=1, stride=1, padding=0, bias=True)
        self.dw3 = nn.Conv2d(24, 24, kernel_size=3, stride=1, padding=1, groups=24, bias=True)
        self.head = nn.Conv2d(24, out_channels, kernel_size=1, stride=1, padding=0, bias=True)
        self.act = nn.LeakyReLU(negative_slope=0.1, inplace=False)

        nn.init.zeros_(self.head.bias)
        with torch.no_grad():
            self.head.weight.mul_(0.15)
            self.head.bias[0] = 0.15
            self.head.bias[1] = 0.05
            self.head.bias[2] = -0.05
            self.head.bias[3:5].fill_(0.10)
            self.head.bias[5:7].fill_(0.0)
            self.head.bias[7:11].fill_(-0.05)
            self.head.bias[11] = 0.0
            self.head.bias[12] = -0.2
            self.head.bias[13] = 0.15
            self.head.bias[14] = 0.0
            self.head.bias[15] = -0.10
            self.head.bias[16] = 0.15
            self.head.bias[17] = 0.0
            self.head.bias[18:20].fill_(-0.10)
            self.head.bias[20] = 0.0
            self.head.bias[21] = -0.4
            self.head.bias[22:24].fill_(0.0)
            self.head.bias[24:26].fill_(0.5)
            if out_channels >= 28:
                self.head.bias[26] = 1.2
                self.head.bias[27] = 0.0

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
        out28 = self.head(self.act(self.dw3(e)))
        return F.interpolate(out28, size=(h, w), mode="bilinear", align_corners=False)

    def apply_kernel(
        self,
        logits28: torch.Tensor,
        hist_gi: torch.Tensor,
        hist_spec: torch.Tensor,
        view_dist: torch.Tensor,
        view_normal: torch.Tensor,
        roughness: torch.Tensor,
        raw_gi: torch.Tensor | None = None,
        raw_spec: torch.Tensor | None = None,
        p_gi: torch.Tensor | None = None,
        p_spec: torch.Tensor | None = None,
        hist_norm: torch.Tensor | None = None,
        proj_y: torch.Tensor | float | None = None,
        frame_h: torch.Tensor | float | None = None,
        enable_aniso: bool = True,
        enable_temp_gate: bool = True,
    ) -> tuple[torch.Tensor, torch.Tensor]:
        """双趟等重度 13+13 物理命中距离 ReBLUR + 掠射斜率保边 + Karis 感知域 Specular 滤波（与 HLSL 逐行等价）。"""
        lg = logits28.float()
        gi = hist_gi.float()
        spec = hist_spec.float()
        r_gi = gi if raw_gi is None else raw_gi.float()
        r_spec = spec if raw_spec is None else raw_spec.float()
        z0 = view_dist.float()
        n0 = F.normalize(view_normal.float(), dim=1, eps=1e-5)
        rough = roughness.float()
        valid = (z0 > 0.0).float()

        _, _, img_h, _ = z0.shape
        device = z0.device

        p_gi_t = torch.full_like(z0, 0.5) if p_gi is None else p_gi.float().clamp(0.0, 1.0)
        p_sp_t = torch.full_like(z0, 0.5) if p_spec is None else p_spec.float().clamp(0.0, 1.0)
        h_norm = torch.full_like(z0, 0.5) if hist_norm is None else hist_norm.float().clamp(0.0, 1.0)
        py_t = _broadcast_param(proj_y, 2.1445, z0)
        fh_t = _broadcast_param(frame_h, float(img_h), z0)

        half_scale = fh_t * (1.0 / 540.0)
        half_focal = 0.5 * fh_t * py_t
        tan_slope = torch.sqrt(n0[:, 0:1] ** 2 + n0[:, 1:2] ** 2) / torch.abs(n0[:, 2:3]).clamp(min=0.14)
        slope_per_px = (z0 / half_focal.clamp(min=16.0)) * (tan_slope * 1.35 + 0.35)

        t_disocc = (1.0 - h_norm * 4.5).clamp(0.0, 1.0)
        t_disocc2 = t_disocc * t_disocc
        disocc_boost = 1.0 + 1.35 * (t_disocc2 * t_disocc2)
        max_gi_r = (15.0 + (22.0 - 15.0) * t_disocc) * half_scale
        max_sp_r = (14.0 + (20.0 - 14.0) * t_disocc) * half_scale

        r_gi_a = (
            p_gi_t.clamp(min=0.12) * 0.068 * half_focal * (1.45 + (0.90 - 1.45) * h_norm) * disocc_boost
        ).clamp(min=4.5 * half_scale, max=max_gi_r)

        lobe_tan = rough * (0.35 + 1.15 * rough)
        non_mirror = (rough >= 0.06).float()
        r_sp_a = (
            p_sp_t * lobe_tan * 0.28 * half_focal * (1.50 + (0.90 - 1.50) * h_norm) * disocc_boost
        ).clamp(min=1.5 * half_scale, max=max_sp_r) * non_mirror

        zero_c = torch.zeros_like(z0)
        one_l = torch.ones_like(z0, dtype=torch.long)
        zero_l = torch.zeros_like(z0, dtype=torch.long)

        gi_pass_a_edge = 0.5 + 3.0 * torch.sigmoid(lg[:, 11:12])
        gi_gain = 0.82 + 0.40 * torch.sigmoid(lg[:, 12:13])
        spec_pass_a_edge = 0.5 + 3.0 * torch.sigmoid(lg[:, 20:21])
        spec_gain = 0.82 + 0.45 * torch.sigmoid(lg[:, 21:22])
        gi_edge_scale = 0.5 + 3.5 * torch.sigmoid(lg[:, 22:23])
        spec_edge_scale = 0.5 + 3.5 * torch.sigmoid(lg[:, 23:24])
        gi_lum_edge = 0.45 + 2.55 * torch.sigmoid(lg[:, 26:27])
        gi_rad_boost = 0.75 + 0.65 * torch.sigmoid(lg[:, 27:28])
        r_gi_env = r_gi_a * gi_rad_boost

        sigma_z_gi_a = (z0 * 0.035 + 0.04) * gi_pass_a_edge
        sigma_z_gi_b = (z0 * 0.030 + 0.035) * gi_edge_scale
        sigma_z_sp_a = (z0 * 0.025 + 0.03) * spec_pass_a_edge
        sigma_z_sp_b = (z0 * 0.025 + 0.03) * spec_edge_scale
        spec_n_pow = 48.0 - 34.0 * rough.clamp(0.0, 1.0)

        # =====================================================================
        # Pass A: Equal-Multiplicity 13-tap GI + 13-tap Karis Specular + Deadzone Raw
        # =====================================================================
        with torch.no_grad():
            d_gi_a1 = torch.round(r_gi_a * 0.36).clamp(min=1.0).long()
            d_gi_a2 = torch.round(r_gi_a * 0.92).clamp(min=2.0).long()
            gi_ox_a = torch.cat([-one_l, one_l, zero_l, zero_l, -d_gi_a1, d_gi_a1, -d_gi_a1, d_gi_a1, -d_gi_a2, d_gi_a2, zero_l, zero_l], dim=1)
            gi_oy_a = torch.cat([zero_l, zero_l, -one_l, one_l, -d_gi_a1, -d_gi_a1, d_gi_a1, d_gi_a1, zero_l, zero_l, -d_gi_a2, d_gi_a2], dim=1)
            gi_dist_a = torch.cat([
                torch.ones_like(z0).expand(-1, 4, -1, -1),
                (d_gi_a1.float() * math.sqrt(2.0)).expand(-1, 4, -1, -1),
                d_gi_a2.float().expand(-1, 4, -1, -1),
            ], dim=1)
            g_gi_a = gather_offsets_2d(torch.cat([z0, n0, gi], dim=1), gi_ox_a, gi_oy_a)
            z_t_ga = g_gi_a[:, 0]
            n_t_ga = g_gi_a[:, 1:4]
            gi_t_ga = g_gi_a[:, 4:7]
            v_ga = (z_t_ga > 0.0).float()
            cos_ga = (n0.unsqueeze(2) * n_t_ga).sum(dim=1).clamp(min=0.0)
            eff_cross = torch.where(v_ga[:, :4] > 0.5, cos_ga[:, :4], torch.ones_like(cos_ga[:, :4]))
            min_cross_cos = eff_cross.amin(dim=1, keepdim=True)
            wn_ga = v_ga * torch.pow(cos_ga, 16.0)
            dz_eff_ga = (torch.abs(z_t_ga - z0) - slope_per_px * gi_dist_a).clamp(min=0.0)

        r_gi_l = lg[:, 0:3].clamp(-20.0, 20.0)
        gi_p_a = torch.softmax(torch.cat([
            zero_c,
            r_gi_l[:, 0:1].expand(-1, 4, -1, -1),
            r_gi_l[:, 1:2].expand(-1, 4, -1, -1),
            r_gi_l[:, 2:3].expand(-1, 4, -1, -1),
        ], dim=1), dim=1)

        dz_ga = dz_eff_ga / sigma_z_gi_a.clamp(min=1e-4)
        r_rat_ga = gi_dist_a / r_gi_env.clamp(min=0.5)
        w_ga = gi_p_a[:, 1:13] * (wn_ga * torch.exp(-0.5 * (dz_ga * dz_ga + r_rat_ga * r_rat_ga)))
        w0_ga = gi_p_a[:, 0:1] + 1e-4
        gi_pre = (gi * w0_ga + (gi_t_ga * w_ga.unsqueeze(1)).sum(dim=2)) / (w0_ga + w_ga.sum(dim=1, keepdim=True)).clamp(min=1e-6)

        if enable_temp_gate:
            disocc_allow = (1.0 - (h_norm - 0.16) * 4.0).clamp(0.0, 1.0)
            raw_mix_gi = disocc_allow * ((torch.sigmoid(-lg[:, 24:25] - 1.6) - 0.05) / 0.95).clamp(0.0, 1.0)
            r_gi_3x3 = filter_raw_3x3(r_gi, z0, n0, sigma_z_gi_a, slope_per_px, 16.0)
            gi_pre = gi_pre * (1.0 - raw_mix_gi) + r_gi_3x3 * raw_mix_gi
        gi_pre = gi_pre.clamp(0.0, 64.0) * valid

        # Specular Pass A (Equal-Multiplicity 13-tap Karis compressed space)
        c_sp_comp = compress_spec_hdr(spec)
        with torch.no_grad():
            d_sp_a1 = torch.round(r_sp_a * 0.36).clamp(min=1.0).long()
            d_sp_a2 = torch.round(r_sp_a * 0.92).clamp(min=2.0).long()
            sp_ox_a = torch.cat([-one_l, one_l, zero_l, zero_l, -d_sp_a1, d_sp_a1, -d_sp_a1, d_sp_a1, -d_sp_a2, d_sp_a2, zero_l, zero_l], dim=1)
            sp_oy_a = torch.cat([zero_l, zero_l, -one_l, one_l, -d_sp_a1, -d_sp_a1, d_sp_a1, d_sp_a1, zero_l, zero_l, -d_sp_a2, d_sp_a2], dim=1)
            sp_dist_a = torch.cat([
                torch.ones_like(z0).expand(-1, 4, -1, -1),
                (d_sp_a1.float() * math.sqrt(2.0)).expand(-1, 4, -1, -1),
                d_sp_a2.float().expand(-1, 4, -1, -1),
            ], dim=1)
            g_sp_a = gather_offsets_2d(torch.cat([z0, n0, c_sp_comp], dim=1), sp_ox_a, sp_oy_a)
            z_t_sa = g_sp_a[:, 0]
            n_t_sa = g_sp_a[:, 1:4]
            sp_t_sa = g_sp_a[:, 4:7]
            v_sa = (z_t_sa > 0.0).float()
            cos_sa = (n0.unsqueeze(2) * n_t_sa).sum(dim=1).clamp(min=1e-4)
            wn_sa = v_sa * torch.pow(cos_sa, spec_n_pow)
            dz_eff_sa = (torch.abs(z_t_sa - z0) - slope_per_px * sp_dist_a).clamp(min=0.0)
            r_rat_sa_sq = (sp_dist_a / r_sp_a.clamp(min=0.5)) ** 2

        r_sp_l = lg[:, 13:16].clamp(-20.0, 20.0)
        sp_p_a = torch.softmax(torch.cat([
            zero_c,
            r_sp_l[:, 0:1].expand(-1, 4, -1, -1),
            r_sp_l[:, 1:2].expand(-1, 4, -1, -1),
            r_sp_l[:, 2:3].expand(-1, 4, -1, -1),
        ], dim=1), dim=1)

        dz_sa = dz_eff_sa / sigma_z_sp_a.clamp(min=1e-4)
        w_sa = sp_p_a[:, 1:13] * (wn_sa * torch.exp(-0.5 * (dz_sa * dz_sa + r_rat_sa_sq)))
        w0_sa = sp_p_a[:, 0:1] + 1e-4
        sp_pre_comp = (c_sp_comp * w0_sa + (sp_t_sa * w_sa.unsqueeze(1)).sum(dim=2)) / (w0_sa + w_sa.sum(dim=1, keepdim=True)).clamp(min=1e-6)

        if enable_temp_gate:
            disocc_allow = (1.0 - (h_norm - 0.16) * 4.0).clamp(0.0, 1.0)
            raw_mix_sp = disocc_allow * ((torch.sigmoid(-lg[:, 25:26] - 1.6) - 0.05) / 0.95).clamp(0.0, 1.0)
            r_sp_3x3 = filter_raw_3x3(compress_spec_hdr(r_spec), z0, n0, sigma_z_sp_a, slope_per_px, spec_n_pow)
            sp_pre_comp = sp_pre_comp * (1.0 - raw_mix_sp) + r_sp_3x3 * raw_mix_sp
        sp_pre_comp = (non_mirror * sp_pre_comp + (1.0 - non_mirror) * c_sp_comp) * valid

        # =====================================================================
        # Pass B: Equal-Multiplicity 13-tap Complementary GI + 13-tap Aniso Karis Spec
        # =====================================================================
        with torch.no_grad():
            d_gi_b1 = torch.round(r_gi_a * 0.22).clamp(min=2.0).long()
            d_gi_b2 = torch.round(r_gi_a * 0.38).clamp(min=2.0).long()
            gi_ox_b = torch.cat([
                -one_l, one_l, zero_l, zero_l,
                -d_gi_b1, d_gi_b1, zero_l, zero_l,
                -d_gi_b2, d_gi_b2, -d_gi_b2, d_gi_b2,
            ], dim=1)
            gi_oy_b = torch.cat([
                zero_l, zero_l, -one_l, one_l,
                zero_l, zero_l, -d_gi_b1, d_gi_b1,
                -d_gi_b2, -d_gi_b2, d_gi_b2, d_gi_b2,
            ], dim=1)
            gi_dist_b = torch.cat([
                torch.ones_like(z0).expand(-1, 4, -1, -1),
                d_gi_b1.float().expand(-1, 4, -1, -1),
                (d_gi_b2.float() * math.sqrt(2.0)).expand(-1, 4, -1, -1),
            ], dim=1)
            geom_gb = gather_offsets_2d(torch.cat([z0, n0], dim=1), gi_ox_b, gi_oy_b)
            z_t_gb = geom_gb[:, 0]
            n_t_gb = geom_gb[:, 1:4]
            v_gb = (z_t_gb > 0.0).float()
            cos_gb = (n0.unsqueeze(2) * n_t_gb).sum(dim=1).clamp(min=0.0)
            wn_gb = v_gb * torch.pow(cos_gb, 16.0)
            dz_eff_gb = (torch.abs(z_t_gb - z0) - slope_per_px * gi_dist_b).clamp(min=0.0)

        gi_lb = lg[:, 3:11].clamp(-20.0, 20.0)
        gi_p_b = torch.softmax(torch.cat([
            zero_c,
            gi_lb[:, 0:1], gi_lb[:, 0:1],
            gi_lb[:, 1:2], gi_lb[:, 1:2],
            gi_lb[:, 2:3], gi_lb[:, 2:3],
            gi_lb[:, 3:4], gi_lb[:, 3:4],
            gi_lb[:, 4:8],
        ], dim=1), dim=1)
        lum_w = torch.tensor([0.2126, 0.7152, 0.0722], device=device, dtype=torch.float32).view(1, 3, 1, 1)
        c_gi_lum = (gi_pre * lum_w).sum(dim=1, keepdim=True)

        gi_t_gb = gather_offsets_2d(gi_pre, gi_ox_b, gi_oy_b)
        lum_t_gb = (gi_t_gb * lum_w.unsqueeze(2)).sum(dim=1)
        dz_gb = dz_eff_gb / sigma_z_gi_b.clamp(min=1e-4)
        r_rat_gb = gi_dist_b / (0.50 * r_gi_env).clamp(min=0.5)
        d_lum_gb = torch.abs(lum_t_gb - c_gi_lum) / (0.5 * (lum_t_gb + c_gi_lum) + 0.06)
        w_gb = gi_p_b[:, 1:13] * (wn_gb * torch.exp(-0.5 * (dz_gb * dz_gb + r_rat_gb * r_rat_gb) - d_lum_gb / gi_lum_edge))
        w0_gb = gi_p_b[:, 0:1] + 1e-4
        gi_filtered = (gi_pre * w0_gb + (gi_t_gb * w_gb.unsqueeze(1)).sum(dim=2)) / (w0_gb + w_gb.sum(dim=1, keepdim=True)).clamp(min=1e-6)
        out_gi = (gi_filtered * gi_gain).clamp(0.0, 64.0) * valid

        # Specular Pass B (13-tap: Isotropic ±1 cross + 8-tap GGX aniso in Karis space -> ExpandSpecHdr -> * spec_gain)
        with torch.no_grad():
            bx_t = torch.tensor([-0.22, 0.22, 0.0, 0.0, -0.38, 0.38, 0.38, -0.38], device=device, dtype=torch.float32).view(1, 8, 1, 1)
            by_t = torch.tensor([0.0, 0.0, -0.22, 0.22, -0.38, 0.38, -0.38, 0.38], device=device, dtype=torch.float32).view(1, 8, 1, 1)
            base_rat_sq_8 = torch.tensor([0.20, 0.20, 0.20, 0.20, 0.95, 0.95, 0.95, 0.95],
                                         device=device, dtype=torch.float32).view(1, 8, 1, 1)
            if enable_aniso:
                xy_len = torch.sqrt(n0[:, 0:1] ** 2 + n0[:, 1:2] ** 2 + 1e-12)
                has_xy = (xy_len > 0.08).float()
                u_maj_x = has_xy * (n0[:, 0:1] / xy_len)
                u_maj_y = has_xy * (n0[:, 1:2] / xy_len) + (1.0 - has_xy)
                u_min_x = has_xy * (-u_maj_y) + (1.0 - has_xy)
                u_min_y = has_xy * u_maj_x
                flatness = ((min_cross_cos - 0.92) / 0.07).clamp(0.0, 1.0)
                aniso_stretch = 1.0 + has_xy * flatness * (1.0 - torch.abs(n0[:, 2:3])) * (rough * 2.2).clamp(0.0, 1.0) * 1.15
                aniso_ox = torch.round(u_min_x * (bx_t * r_sp_a) + u_maj_x * (by_t * r_sp_a * aniso_stretch)).clamp(-32.0, 32.0).long()
                aniso_oy = torch.round(u_min_y * (bx_t * r_sp_a) + u_maj_y * (by_t * r_sp_a * aniso_stretch)).clamp(-32.0, 32.0).long()
            else:
                aniso_ox = torch.round(bx_t * r_sp_a).clamp(-32.0, 32.0).long()
                aniso_oy = torch.round(by_t * r_sp_a).clamp(-32.0, 32.0).long()

            sp_ox_b = torch.cat([-one_l, one_l, zero_l, zero_l, aniso_ox], dim=1)
            sp_oy_b = torch.cat([zero_l, zero_l, -one_l, one_l, aniso_oy], dim=1)
            sp_dist_b = torch.sqrt(sp_ox_b.float() ** 2 + sp_oy_b.float() ** 2)
            r_rat_sq_0 = (1.0 / (0.55 * r_sp_a).clamp(min=0.65)) ** 2
            sp_rat_sq_b = torch.cat([
                r_rat_sq_0.expand(-1, 4, -1, -1),
                base_rat_sq_8.expand(z0.shape[0], -1, z0.shape[2], z0.shape[3]),
            ], dim=1)

            geom_sb = gather_offsets_2d(torch.cat([z0, n0], dim=1), sp_ox_b, sp_oy_b)
            z_t_sb = geom_sb[:, 0]
            n_t_sb = geom_sb[:, 1:4]
            v_sb = (z_t_sb > 0.0).float()
            cos_sb = (n0.unsqueeze(2) * n_t_sb).sum(dim=1).clamp(min=1e-4)
            wn_sb = v_sb * torch.pow(cos_sb, spec_n_pow)
            dz_eff_sb = (torch.abs(z_t_sb - z0) - slope_per_px * sp_dist_b).clamp(min=0.0)

        sp_lb = lg[:, 16:20].clamp(-20.0, 20.0)
        sp_p_b = torch.softmax(torch.cat([
            zero_c,
            sp_lb[:, 0:1].expand(-1, 4, -1, -1),
            sp_lb[:, 1:2].expand(-1, 4, -1, -1),
            sp_lb[:, 2:3].expand(-1, 2, -1, -1),
            sp_lb[:, 3:4].expand(-1, 2, -1, -1),
        ], dim=1), dim=1)

        sp_t_sb = gather_offsets_2d(sp_pre_comp, sp_ox_b, sp_oy_b)
        dz_sb = dz_eff_sb / sigma_z_sp_b.clamp(min=1e-4)
        w_sb = sp_p_b[:, 1:13] * (wn_sb * torch.exp(-0.5 * (dz_sb * dz_sb + sp_rat_sq_b)))
        w0_sb = sp_p_b[:, 0:1] + 1e-4
        sp_comp_out = (sp_pre_comp * w0_sb + (sp_t_sb * w_sb.unsqueeze(1)).sum(dim=2)) / (w0_sb + w_sb.sum(dim=1, keepdim=True)).clamp(min=1e-6)
        filtered_spec = (expand_spec_hdr(sp_comp_out) * spec_gain).clamp(-32.0, 64.0)

        out_spec = (non_mirror * filtered_spec + (1.0 - non_mirror) * spec) * valid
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
        p_gi: torch.Tensor | None = None,
        p_spec: torch.Tensor | None = None,
        hist_norm: torch.Tensor | None = None,
        proj_y: torch.Tensor | float | None = None,
        frame_h: torch.Tensor | float | None = None,
    ) -> tuple[torch.Tensor, torch.Tensor]:
        logits28 = self.forward_raw_logits(x16)
        return self.apply_kernel(
            logits28, hist_gi, hist_spec, view_dist, view_normal, roughness,
            raw_gi, raw_spec, p_gi, p_spec, hist_norm, proj_y, frame_h
        )


def count_parameters(model: nn.Module) -> int:
    return sum(p.numel() for p in model.parameters())
