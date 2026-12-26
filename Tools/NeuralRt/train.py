"""Flare Engine 四期（Route A / SENN4）阶段 2 通用间接光（GI + Specular）物理半径 ReBLUR 训练脚本。
核心升级：
  - 物理命中距离投影半径（360p == 1080p == 4K 严格分辨率无关）；
  - Signed Karis 感知域 Specular 双趟滤波（彻底消除光滑地板台灯反射白点萤火虫）；
  - 多尺度梯度平滑损失（stride=1 + stride=3）+ 光泽地板 Karis 感知平滑项 + 25% 2x 多分辨率增强与独立 2x 验收。
"""
import argparse
import csv
import gc
import json
import math
from pathlib import Path
import time
import numpy as np
from PIL import Image
import torch
import torch.nn.functional as F
from torch.utils.data import DataLoader

from dataset import RtDenoiseDataset
from model import FlareRtKpnNet, compress_spec_hdr, count_parameters, signed_log1p


def ssim_single(pred: torch.Tensor, target: torch.Tensor, mask: torch.Tensor) -> torch.Tensor:
    """在有符号对数域计算窗口 7x7 结构相似度（返回 [0, 1] 均值）。"""
    c1 = 0.01 ** 2
    c2 = 0.03 ** 2
    mu_x = F.avg_pool2d(pred, 7, stride=1, padding=3)
    mu_y = F.avg_pool2d(target, 7, stride=1, padding=3)
    sigma_x = F.avg_pool2d(pred * pred, 7, stride=1, padding=3) - mu_x * mu_x
    sigma_y = F.avg_pool2d(target * target, 7, stride=1, padding=3) - mu_y * mu_y
    sigma_xy = F.avg_pool2d(pred * target, 7, stride=1, padding=3) - mu_x * mu_y
    num = (2.0 * mu_x * mu_y + c1) * (2.0 * sigma_xy + c2)
    den = (mu_x * mu_x + mu_y * mu_y + c1) * (sigma_x.clamp(min=0.0) + sigma_y.clamp(min=0.0) + c2)
    ssim_map = (num / den.clamp(min=1e-6)).clamp(-1.0, 1.0)
    m = mask.expand_as(ssim_map)
    return (ssim_map * m).sum() / m.sum().clamp(min=1.0)


def grad_l1(pred: torch.Tensor, target: torch.Tensor, mask: torch.Tensor, stride: int = 1) -> torch.Tensor:
    dx_p = pred[:, :, :, stride:] - pred[:, :, :, :-stride]
    dx_t = target[:, :, :, stride:] - target[:, :, :, :-stride]
    mx = (mask[:, :, :, stride:] * mask[:, :, :, :-stride]).expand_as(dx_p)
    dy_p = pred[:, :, stride:, :] - pred[:, :, :-stride, :]
    dy_t = target[:, :, stride:, :] - target[:, :, :-stride, :]
    my = (mask[:, :, stride:, :] * mask[:, :, :-stride, :]).expand_as(dy_p)
    lx = (torch.abs(dx_p - dx_t) * mx).sum() / mx.sum().clamp(min=1.0)
    ly = (torch.abs(dy_p - dy_t) * my).sum() / my.sum().clamp(min=1.0)
    return 0.5 * (lx + ly)


def upsample_ind_batch_2x(b: dict[str, torch.Tensor], crop_hw: int | None = None) -> dict[str, torch.Tensor]:
    """构造 2x 高分辨率等价间接光批次（几何深度/法线/粗糙度使用最近邻，不破坏轮廓）。"""
    out = {}
    h, w = b["z"].shape[2], b["z"].shape[3]
    if crop_hw is not None:
        ch = (min(crop_hw, h) // 4) * 4
        cw = (min(crop_hw, w) // 4) * 4
        y0 = (h - ch) // 2
        x0 = (w - cw) // 2
    else:
        y0, x0, ch, cw = 0, 0, h, w

    nearest_keys = {"z", "n", "rough", "z_prev", "n_prev", "rough_prev"}
    for k, v in b.items():
        if v.ndim == 4:
            sub = v[:, :, y0:y0 + ch, x0:x0 + cw]
            mode = "nearest" if k in nearest_keys else "bilinear"
            if mode == "nearest":
                out[k] = F.interpolate(sub, scale_factor=2.0, mode="nearest")
            else:
                out[k] = F.interpolate(sub, scale_factor=2.0, mode="bilinear", align_corners=False)
        else:
            out[k] = v * 2.0 if k == "frame_h" else v
    return out


def coplanar_laplacian_loss(
    pred_gi: torch.Tensor,
    pred_spec: torch.Tensor,
    gt_gi: torch.Tensor,
    gt_spec: torch.Tensor,
    z: torch.Tensor,
    n: torch.Tensor,
    rough: torch.Tensor,
    proj_y: torch.Tensor,
    frame_h: torch.Tensor,
) -> tuple[torch.Tensor, torch.Tensor]:
    """同平面 4 邻域拉普拉斯颗粒惩罚：直接压制 1x1 半分辨率（2x2 全屏）椒盐颗粒，不伤边缘与镜面。"""
    n_u = F.normalize(n.float(), dim=1, eps=1e-5)
    b = z.shape[0]
    py_t = proj_y.float().view(b, 1, 1, 1)
    fh_t = frame_h.float().view(b, 1, 1, 1)
    half_focal = (0.5 * fh_t * py_t).clamp(min=16.0)
    tan_slope = torch.sqrt(n_u[:, 0:1] ** 2 + n_u[:, 1:2] ** 2) / torch.abs(n_u[:, 2:3]).clamp(min=0.14)
    slope_per_px = (z / half_focal) * (tan_slope * 1.35 + 0.35)

    z_c = z[:, :, 1:-1, 1:-1]
    n_c = n_u[:, :, 1:-1, 1:-1]
    r_c = rough[:, :, 1:-1, 1:-1]
    tol = slope_per_px[:, :, 1:-1, 1:-1] * 1.2 + 0.02 * z_c + 0.01

    coplanar = (z_c > 0.0)
    slices = (
        (slice(1, -1), slice(0, -2)),
        (slice(1, -1), slice(2, None)),
        (slice(0, -2), slice(1, -1)),
        (slice(2, None), slice(1, -1)),
    )
    for sy, sx in slices:
        zn = z[:, :, sy, sx]
        nn = n_u[:, :, sy, sx]
        rn = rough[:, :, sy, sx]
        cos_n = (n_c * nn).sum(dim=1, keepdim=True)
        coplanar = coplanar & (zn > 0.0) & (cos_n > 0.97) & (torch.abs(zn - z_c) <= tol) & (torch.abs(rn - r_c) < 0.05)

    cm = coplanar.float()
    cm_sp = (coplanar & (r_c >= 0.10)).float()

    def _lap_term(p_map: torch.Tensor, g_map: torch.Tensor, m: torch.Tensor) -> torch.Tensor:
        p_c = p_map[:, :, 1:-1, 1:-1]
        p_avg = 0.25 * (p_map[:, :, 1:-1, :-2] + p_map[:, :, 1:-1, 2:] + p_map[:, :, :-2, 1:-1] + p_map[:, :, 2:, 1:-1])
        lap_p = p_c - p_avg
        g_c = g_map[:, :, 1:-1, 1:-1]
        g_avg = 0.25 * (g_map[:, :, 1:-1, :-2] + g_map[:, :, 1:-1, 2:] + g_map[:, :, :-2, 1:-1] + g_map[:, :, 2:, 1:-1])
        # 等价于对 4 邻域预平滑后的 GT 计算拉普拉斯，压制 192-SPP 微噪同时保留真实光照曲率
        lap_g = 0.5 * (g_c - g_avg)
        m3 = m.expand_as(lap_p)
        return (torch.abs(lap_p - lap_g) * m3).sum() / m3.sum().clamp(min=1.0)

    lap_gi = _lap_term(signed_log1p(pred_gi.clamp(min=0.0)), signed_log1p(gt_gi.clamp(min=0.0)), cm)
    lap_sp = _lap_term(compress_spec_hdr(pred_spec), compress_spec_hdr(gt_spec), cm_sp)
    return lap_gi, lap_sp


def compute_loss(
    pred_gi: torch.Tensor,
    pred_spec: torch.Tensor,
    gt_gi: torch.Tensor,
    gt_spec: torch.Tensor,
    pred_gi_prev: torch.Tensor,
    pred_spec_prev: torch.Tensor,
    gt_gi_prev: torch.Tensor,
    gt_spec_prev: torch.Tensor,
    x16: torch.Tensor,
    z: torch.Tensor,
    z_prev: torch.Tensor,
    n: torch.Tensor,
    rough: torch.Tensor,
    proj_y: torch.Tensor,
    frame_h: torch.Tensor,
) -> torch.Tensor:
    mask = (z > 0.0).float()
    mask_p = (z_prev > 0.0).float()

    p_gi_l = signed_log1p(pred_gi.clamp(min=0.0))
    g_gi_l = signed_log1p(gt_gi.clamp(min=0.0))
    p_sp_l = signed_log1p(pred_spec)
    g_sp_l = signed_log1p(gt_spec)

    pp_gi_l = signed_log1p(pred_gi_prev.clamp(min=0.0))
    gp_gi_l = signed_log1p(gt_gi_prev.clamp(min=0.0))
    pp_sp_l = signed_log1p(pred_spec_prev)
    gp_sp_l = signed_log1p(gt_spec_prev)

    c13 = x16[:, 13:14]
    c14 = x16[:, 14:15]
    rel_dz = torch.abs(z - z_prev) / (z + 0.1)
    motion_mask = ((c13 < 0.13) | (c14 > 0.25) | (rel_dz > 0.08)).float() * mask
    w_gi = (1.0 + 0.6 * motion_mask) * mask
    grazing_mask = ((torch.abs(n[:, 2:3]) < 0.42) & (rough >= 0.06)).float() * mask
    w_sp = (1.0 + 0.6 * motion_mask + 0.35 * grazing_mask) * mask

    w_gi3 = w_gi.expand_as(p_gi_l)
    w_sp3 = w_sp.expand_as(p_sp_l)
    l1_gi = (torch.abs(p_gi_l - g_gi_l) * w_gi3).sum() / w_gi3.sum().clamp(min=1.0)
    l1_sp = (torch.abs(p_sp_l - g_sp_l) * w_sp3).sum() / w_sp3.sum().clamp(min=1.0)

    # 光泽表面 Karis 感知平滑项（直接压制高光地板单点萤火虫颗粒）
    glossy_mask = ((rough >= 0.08) & (z > 0.0)).float()
    gm3 = glossy_mask.expand_as(pred_spec)
    karis_sp = (torch.abs(compress_spec_hdr(pred_spec) - compress_spec_hdr(gt_spec)) * gm3).sum() / gm3.sum().clamp(min=1.0)

    ssim_gi = 1.0 - ssim_single(p_gi_l, g_gi_l, mask)
    ssim_sp = 1.0 - ssim_single(p_sp_l, g_sp_l, mask)
    gr_gi = grad_l1(p_gi_l, g_gi_l, mask, 1) + 0.6 * grad_l1(p_gi_l, g_gi_l, mask, 3)
    gr_sp = grad_l1(p_sp_l, g_sp_l, mask, 1) + 0.6 * grad_l1(p_sp_l, g_sp_l, mask, 3)
    lap_gi, lap_sp = coplanar_laplacian_loss(pred_gi, pred_spec, gt_gi, gt_spec, z, n, rough, proj_y, frame_h)

    mp3 = mask_p.expand_as(pp_gi_l)
    denom_p = mp3.sum().clamp(min=1.0)
    l1_gi_p = (torch.abs(pp_gi_l - gp_gi_l) * mp3).sum() / denom_p
    l1_sp_p = (torch.abs(pp_sp_l - gp_sp_l) * mp3).sum() / denom_p
    ssim_gi_p = 1.0 - ssim_single(pp_gi_l, gp_gi_l, mask_p)
    ssim_sp_p = 1.0 - ssim_single(pp_sp_l, gp_sp_l, mask_p)
    prev_loss = 0.55 * (0.75 * l1_gi_p + 0.25 * ssim_gi_p) + 0.45 * (0.75 * l1_sp_p + 0.25 * ssim_sp_p)

    static_mask = ((c14 < 0.015) & (z > 0.0) & (z_prev > 0.0) & (rel_dz < 0.02)).float()
    sm3 = static_mask.expand_as(p_gi_l)
    sm_sum = sm3.sum()
    if float(sm_sum.item()) > 16.0:
        t_gi = (torch.abs(p_gi_l - pp_gi_l) * sm3).sum() / sm_sum
        t_sp = (torch.abs(p_sp_l - pp_sp_l) * sm3).sum() / sm_sum
        temp_loss = 0.55 * t_gi + 0.45 * t_sp
    else:
        temp_loss = torch.zeros((), device=pred_gi.device, dtype=pred_gi.dtype)

    loss_gi = 0.36 * l1_gi + 0.32 * ssim_gi + 0.14 * gr_gi + 0.18 * lap_gi
    loss_sp = 0.36 * l1_sp + 0.20 * ssim_sp + 0.12 * gr_sp + 0.12 * karis_sp + 0.20 * lap_sp
    curr_loss = 0.56 * loss_gi + 0.44 * loss_sp
    return 0.72 * curr_loss + 0.20 * prev_loss + 0.08 * temp_loss


def log_psnr(pred: torch.Tensor, target: torch.Tensor, mask: torch.Tensor) -> float | None:
    m = mask.expand_as(pred)
    cnt = float(m.sum().item())
    if cnt < 12.0:
        return None
    p = signed_log1p(pred)
    t = signed_log1p(target)
    mse = (((p - t) ** 2) * m).sum() / cnt
    peak = max(1.0, float(torch.abs(t * m).max().item()))
    val = float(mse.item())
    if val < 1e-10:
        return 60.0
    return 10.0 * math.log10((peak * peak) / val)


def log_rmse(pred: torch.Tensor, target: torch.Tensor, mask: torch.Tensor) -> float | None:
    m = mask.expand_as(pred)
    cnt = float(m.sum().item())
    if cnt < 12.0:
        return None
    p = signed_log1p(pred)
    t = signed_log1p(target)
    mse = (((p - t) ** 2) * m).sum() / cnt
    return math.sqrt(max(0.0, float(mse.item())))


def tonemap_preview(rgb: np.ndarray) -> np.ndarray:
    x = np.maximum(rgb, 0.0)
    x = x / (1.0 + x)
    x = np.power(np.clip(x, 0.0, 1.0), 1.0 / 2.2)
    return (x * 255.0 + 0.5).astype(np.uint8)


def save_four_panel(path: Path, raw_gi: np.ndarray, svgf_gi: np.ndarray, neural_gi: np.ndarray, gt_gi: np.ndarray,
                    raw_sp: np.ndarray, svgf_sp: np.ndarray, neural_sp: np.ndarray, gt_sp: np.ndarray) -> None:
    row1 = np.concatenate([
        tonemap_preview(np.transpose(raw_gi, (1, 2, 0))),
        tonemap_preview(np.transpose(svgf_gi, (1, 2, 0))),
        tonemap_preview(np.transpose(neural_gi, (1, 2, 0))),
        tonemap_preview(np.transpose(gt_gi, (1, 2, 0))),
    ], axis=1)
    row2 = np.concatenate([
        tonemap_preview(np.transpose(raw_sp, (1, 2, 0))),
        tonemap_preview(np.transpose(svgf_sp, (1, 2, 0))),
        tonemap_preview(np.transpose(neural_sp, (1, 2, 0))),
        tonemap_preview(np.transpose(gt_sp, (1, 2, 0))),
    ], axis=1)
    grid = np.concatenate([row1, row2], axis=0)
    path.parent.mkdir(parents=True, exist_ok=True)
    Image.fromarray(grid, mode="RGB").save(path)


def _new_bucket() -> dict[str, list[float]]:
    keys = (
        "val_loss",
        "psnr_raw_gi", "psnr_svgf_gi", "psnr_neural_gi",
        "psnr_raw_sp", "psnr_svgf_sp", "psnr_neural_sp",
        "ssim_svgf_gi", "ssim_neural_gi",
        "ssim_svgf_sp", "ssim_neural_sp",
        "grazing_psnr_svgf_sp", "grazing_psnr_iso_sp", "grazing_psnr_neural_sp",
        "motion_rmse_legacy_fixed", "motion_rmse_svgf", "motion_rmse_neural",
        "ms2x_psnr_svgf_gi", "ms2x_psnr_neural_gi", "ms2x_psnr_svgf_sp", "ms2x_psnr_neural_sp",
    )
    return {k: [] for k in keys}


def _avg_bucket(b: dict[str, list[float]]) -> dict[str, float]:
    out = {k: (sum(v) / len(v) if v else 0.0) for k, v in b.items()}
    out["count"] = len(b["val_loss"])
    if out["motion_rmse_svgf"] > 1e-6:
        out["motion_rmse_reduction_pct"] = (1.0 - out["motion_rmse_neural"] / out["motion_rmse_svgf"]) * 100.0
    else:
        out["motion_rmse_reduction_pct"] = 0.0
    if out["motion_rmse_legacy_fixed"] > 1e-6:
        out["motion_rmse_vs_legacy_pct"] = (1.0 - out["motion_rmse_neural"] / out["motion_rmse_legacy_fixed"]) * 100.0
    else:
        out["motion_rmse_vs_legacy_pct"] = 0.0
    return out


@torch.no_grad()
def evaluate(model: FlareRtKpnNet, loader: DataLoader, device: torch.device,
             preview_dir: Path | None = None, tag: str = "", check_multiscale: bool = True,
             compute_iso: bool = True) -> dict:
    model.eval()
    overall = _new_bucket()
    by_fam: dict[str, dict[str, list[float]]] = {}
    saved_fams: set[str] = set()
    idx_i = 0

    for batch in loader:
        idx_i += 1
        fam = batch["family"][0]
        b = {k: v.to(device, non_blocking=True) for k, v in batch.items() if torch.is_tensor(v)}
        mask = (b["z"] > 0.0).float()

        logits_c = model.forward_raw_logits(b["x16"])
        logits_p = model.forward_raw_logits(b["x16_prev"])
        pred_gi, pred_sp = model.apply_kernel(
            logits_c, b["gi_in"], b["spec_in"], b["z"], b["n"], b["rough"], b["raw_gi"], b["raw_spec"],
            b["p_gi"], b["p_spec"], b["hist_norm"], b["proj_y"], b["frame_h"],
            enable_aniso=True, enable_temp_gate=True
        )
        pred_sp_iso = None
        if compute_iso:
            _, pred_sp_iso = model.apply_kernel(
                logits_c, b["gi_in"], b["spec_in"], b["z"], b["n"], b["rough"], b["raw_gi"], b["raw_spec"],
                b["p_gi"], b["p_spec"], b["hist_norm"], b["proj_y"], b["frame_h"],
                enable_aniso=False, enable_temp_gate=True
            )
        pred_gi_p, pred_sp_p = model.apply_kernel(
            logits_p, b["gi_prev"], b["spec_prev"], b["z_prev"], b["n_prev"], b["rough_prev"],
            b["raw_gi_prev"], b["raw_spec_prev"], b["p_gi_prev"], b["p_spec_prev"], b["hist_norm_prev"],
            b["proj_y"], b["frame_h"], enable_aniso=True, enable_temp_gate=True
        )
        loss = compute_loss(
            pred_gi, pred_sp, b["gt_gi"], b["gt_spec"],
            pred_gi_p, pred_sp_p, b["gt_gi_prev"], b["gt_spec_prev"],
            b["x16"], b["z"], b["z_prev"], b["n"], b["rough"], b["proj_y"], b["frame_h"]
        )

        graz_mask = ((torch.abs(b["n"][:, 2:3]) < 0.40) & (b["rough"] >= 0.06)).float() * mask
        rel_dz = torch.abs(b["z"] - b["z_prev"]) / (b["z"] + 0.1)
        mot_mask = ((b["x16"][:, 13:14] < 0.13) | (b["x16"][:, 14:15] > 0.25) | (rel_dz > 0.08)).float() * mask

        legacy_gi = 0.88 * b["gi_prev"] + 0.12 * b["raw_gi"]
        legacy_sp = 0.85 * b["spec_prev"] + 0.15 * b["raw_spec"]

        rec = {
            "val_loss": float(loss.item()),
            "psnr_raw_gi": log_psnr(b["gi_in"], b["gt_gi"], mask),
            "psnr_svgf_gi": log_psnr(b["svgf_gi"], b["gt_gi"], mask),
            "psnr_neural_gi": log_psnr(pred_gi, b["gt_gi"], mask),
            "psnr_raw_sp": log_psnr(b["spec_in"], b["gt_spec"], mask),
            "psnr_svgf_sp": log_psnr(b["svgf_spec"], b["gt_spec"], mask),
            "psnr_neural_sp": log_psnr(pred_sp, b["gt_spec"], mask),
            "ssim_svgf_gi": float(ssim_single(signed_log1p(b["svgf_gi"].clamp(min=0.0)), signed_log1p(b["gt_gi"].clamp(min=0.0)), mask).item()),
            "ssim_neural_gi": float(ssim_single(signed_log1p(pred_gi.clamp(min=0.0)), signed_log1p(b["gt_gi"].clamp(min=0.0)), mask).item()),
            "ssim_svgf_sp": float(ssim_single(signed_log1p(b["svgf_spec"]), signed_log1p(b["gt_spec"]), mask).item()),
            "ssim_neural_sp": float(ssim_single(signed_log1p(pred_sp), signed_log1p(b["gt_spec"]), mask).item()),
            "grazing_psnr_svgf_sp": log_psnr(b["svgf_spec"], b["gt_spec"], graz_mask),
            "grazing_psnr_iso_sp": log_psnr(pred_sp_iso, b["gt_spec"], graz_mask) if pred_sp_iso is not None else None,
            "grazing_psnr_neural_sp": log_psnr(pred_sp, b["gt_spec"], graz_mask),
        }
        if check_multiscale and (idx_i % 3 == 1):
            b2 = upsample_ind_batch_2x(b)
            m2 = (b2["z"] > 0.0).float()
            lg2 = model.forward_raw_logits(b2["x16"])
            p_gi2, p_sp2 = model.apply_kernel(
                lg2, b2["gi_in"], b2["spec_in"], b2["z"], b2["n"], b2["rough"], b2["raw_gi"], b2["raw_spec"],
                b2["p_gi"], b2["p_spec"], b2["hist_norm"], b2["proj_y"], b2["frame_h"],
                enable_aniso=True, enable_temp_gate=True
            )
            rec["ms2x_psnr_svgf_gi"] = log_psnr(b2["svgf_gi"], b2["gt_gi"], m2)
            rec["ms2x_psnr_neural_gi"] = log_psnr(p_gi2, b2["gt_gi"], m2)
            rec["ms2x_psnr_svgf_sp"] = log_psnr(b2["svgf_spec"], b2["gt_spec"], m2)
            rec["ms2x_psnr_neural_sp"] = log_psnr(p_sp2, b2["gt_spec"], m2)

        r_lg_gi = log_rmse(legacy_gi, b["gt_gi"], mot_mask)
        r_lg_sp = log_rmse(legacy_sp, b["gt_spec"], mot_mask)
        r_sv_gi = log_rmse(b["svgf_gi"], b["gt_gi"], mot_mask)
        r_sv_sp = log_rmse(b["svgf_spec"], b["gt_spec"], mot_mask)
        r_nn_gi = log_rmse(pred_gi, b["gt_gi"], mot_mask)
        r_nn_sp = log_rmse(pred_sp, b["gt_spec"], mot_mask)
        rec["motion_rmse_legacy_fixed"] = 0.5 * (r_lg_gi + r_lg_sp) if (r_lg_gi is not None and r_lg_sp is not None) else None
        rec["motion_rmse_svgf"] = 0.5 * (r_sv_gi + r_sv_sp) if (r_sv_gi is not None and r_sv_sp is not None) else None
        rec["motion_rmse_neural"] = 0.5 * (r_nn_gi + r_nn_sp) if (r_nn_gi is not None and r_nn_sp is not None) else None

        fb = by_fam.setdefault(fam, _new_bucket())
        for k, v in rec.items():
            if v is not None:
                overall[k].append(v)
                fb[k].append(v)

        if preview_dir is not None and fam not in saved_fams:
            save_four_panel(
                preview_dir / f"val_{fam}_{tag}.png",
                b["gi_in"][0].cpu().numpy(), b["svgf_gi"][0].cpu().numpy(),
                pred_gi[0].cpu().numpy(), b["gt_gi"][0].cpu().numpy(),
                b["spec_in"][0].cpu().numpy(), b["svgf_spec"][0].cpu().numpy(),
                pred_sp[0].cpu().numpy(), b["gt_spec"][0].cpu().numpy(),
            )
            saved_fams.add(fam)

    res = _avg_bucket(overall)
    res["families"] = {fam: _avg_bucket(bkt) for fam, bkt in sorted(by_fam.items())}
    gc.collect()
    if device.type == "cuda":
        torch.cuda.empty_cache()
    return res


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--data", type=Path, default=Path("NeuralTraining/dataset_temporal_v4"))
    parser.add_argument("--out", type=Path, default=Path("NeuralTraining"))
    parser.add_argument("--init-ckpt", type=Path, default=None)
    parser.add_argument("--ckpt-name", type=str, default="best_v4.pt")
    parser.add_argument("--metrics-name", type=str, default="metrics_v4.json")
    parser.add_argument("--epochs", type=int, default=65)
    parser.add_argument("--batch-size", type=int, default=16)
    parser.add_argument("--lr", type=float, default=1.2e-3)
    parser.add_argument("--seed", type=int, default=42)
    args = parser.parse_args()

    torch.manual_seed(args.seed)
    np.random.seed(args.seed)
    device = torch.device("cuda" if torch.cuda.is_available() else "cpu")
    print(f"[NeuralRt:v4-ReBLUR] Device={device}, CUDA={torch.cuda.is_available()}", flush=True)

    train_ds = RtDenoiseDataset(args.data / "train", crop_size=128, training=True)
    val_ds = RtDenoiseDataset(args.data / "val", crop_size=128, training=False)
    train_loader = DataLoader(train_ds, batch_size=args.batch_size, shuffle=True, num_workers=0, pin_memory=False)
    val_loader = DataLoader(val_ds, batch_size=1, shuffle=False, num_workers=0, pin_memory=False)

    model = FlareRtKpnNet(out_channels=28).to(device)
    print(f"[NeuralRt:v4-ReBLUR] Model params={count_parameters(model):,} (~{count_parameters(model)*2/1024:.2f} KiB FP16), "
          f"train_files={len(train_ds.files)}, val_files={len(val_ds.files)}", flush=True)

    optimizer = torch.optim.AdamW(model.parameters(), lr=args.lr, weight_decay=1e-4)
    scheduler = torch.optim.lr_scheduler.CosineAnnealingLR(optimizer, T_max=args.epochs, eta_min=args.lr * 0.04)
    scaler = torch.amp.GradScaler("cuda", enabled=(device.type == "cuda"))

    ckpt_dir = args.out / "checkpoints"
    prev_dir = args.out / "previews"
    ckpt_dir.mkdir(parents=True, exist_ok=True)
    prev_dir.mkdir(parents=True, exist_ok=True)

    best_val = float("inf")
    best_metrics = {}
    history = []
    t0 = time.time()

    if args.init_ckpt is not None and args.init_ckpt.exists():
        init_obj = torch.load(args.init_ckpt, map_location=device, weights_only=True)
        init_sd = init_obj["model"] if isinstance(init_obj, dict) and "model" in init_obj else init_obj
        model.load_state_dict(init_sd, strict=True)
        init_m = evaluate(model, val_loader, device, None, "init_base", check_multiscale=True, compute_iso=True)
        best_val = init_m["val_loss"]
        best_metrics = init_m
        best_metrics["epoch"] = 0
        torch.save({"model": model.state_dict(), "metrics": init_m, "epoch": 0}, ckpt_dir / args.ckpt_name)
        print(
            f"[WarmStart] Loaded {args.init_ckpt.name}: init val={best_val:.4f} | "
            f"GI NN={init_m['psnr_neural_gi']:.2f} (SVGF={init_m['psnr_svgf_gi']:.2f}) | "
            f"SP NN={init_m['psnr_neural_sp']:.2f} (SVGF={init_m['psnr_svgf_sp']:.2f})",
            flush=True,
        )

    for epoch in range(1, args.epochs + 1):
        model.train()
        train_loss_sum = 0.0
        steps = 0
        for batch in train_loader:
            b = {k: v.to(device, non_blocking=True) for k, v in batch.items() if torch.is_tensor(v)}
            if np.random.rand() < 0.25:
                b = upsample_ind_batch_2x(b, crop_hw=96)

            optimizer.zero_grad(set_to_none=True)
            with torch.amp.autocast("cuda", dtype=torch.float16, enabled=(device.type == "cuda")):
                logits_c = model.forward_raw_logits(b["x16"])
                logits_p = model.forward_raw_logits(b["x16_prev"])
            pred_gi, pred_sp = model.apply_kernel(
                logits_c, b["gi_in"], b["spec_in"], b["z"], b["n"], b["rough"], b["raw_gi"], b["raw_spec"],
                b["p_gi"], b["p_spec"], b["hist_norm"], b["proj_y"], b["frame_h"]
            )
            pred_gi_p, pred_sp_p = model.apply_kernel(
                logits_p, b["gi_prev"], b["spec_prev"], b["z_prev"], b["n_prev"], b["rough_prev"],
                b["raw_gi_prev"], b["raw_spec_prev"], b["p_gi_prev"], b["p_spec_prev"], b["hist_norm_prev"],
                b["proj_y"], b["frame_h"]
            )
            loss = compute_loss(
                pred_gi, pred_sp, b["gt_gi"], b["gt_spec"],
                pred_gi_p, pred_sp_p, b["gt_gi_prev"], b["gt_spec_prev"],
                b["x16"], b["z"], b["z_prev"], b["n"], b["rough"], b["proj_y"], b["frame_h"]
            )
            if not torch.isfinite(loss):
                raise RuntimeError(f"Non-finite loss at epoch {epoch}")

            scaler.scale(loss).backward()
            scaler.unscale_(optimizer)
            torch.nn.utils.clip_grad_norm_(model.parameters(), 1.0)
            scaler.step(optimizer)
            scaler.update()

            train_loss_sum += float(loss.item())
            steps += 1

        scheduler.step()
        if device.type == "cuda":
            torch.cuda.empty_cache()
        train_loss = train_loss_sum / max(1, steps)
        save_prev = (epoch == 1 or epoch % 20 == 0 or epoch == args.epochs)
        do_ms = (epoch == 1 or epoch % 10 == 0 or epoch == args.epochs)
        do_iso = (epoch == 1 or epoch % 5 == 0 or epoch == args.epochs)
        val_m = evaluate(model, val_loader, device, prev_dir if save_prev else None, f"v4_ep{epoch:02d}",
                         check_multiscale=do_ms, compute_iso=do_iso)
        val_m["epoch"] = epoch
        val_m["train_loss"] = train_loss
        history.append({
            "epoch": epoch,
            "train_loss": train_loss,
            "val_loss": val_m["val_loss"],
            "psnr_neural_gi": val_m["psnr_neural_gi"],
            "psnr_svgf_gi": val_m["psnr_svgf_gi"],
            "psnr_neural_sp": val_m["psnr_neural_sp"],
            "psnr_svgf_sp": val_m["psnr_svgf_sp"],
            "ssim_neural_gi": val_m["ssim_neural_gi"],
            "ssim_neural_sp": val_m["ssim_neural_sp"],
        })

        if val_m["val_loss"] < best_val:
            best_val = val_m["val_loss"]
            best_metrics = val_m
            torch.save({"model": model.state_dict(), "metrics": val_m, "epoch": epoch}, ckpt_dir / args.ckpt_name)

        if epoch == 1 or epoch % 5 == 0 or epoch == args.epochs:
            ms_str = ""
            if val_m["ms2x_psnr_neural_gi"] > 0.0:
                ms_str = (f" | 2x GI={val_m['ms2x_psnr_neural_gi']:.2f}/{val_m['ms2x_psnr_svgf_gi']:.2f}"
                          f" SP={val_m['ms2x_psnr_neural_sp']:.2f}/{val_m['ms2x_psnr_svgf_sp']:.2f}")
            print(
                f"Epoch {epoch:02d}/{args.epochs} ({time.time()-t0:5.1f}s) "
                f"tr={train_loss:.4f} val={val_m['val_loss']:.4f} | "
                f"GI SVGF={val_m['psnr_svgf_gi']:.2f} NN={val_m['psnr_neural_gi']:.2f} (SSIM {val_m['ssim_svgf_gi']:.4f}->{val_m['ssim_neural_gi']:.4f}) | "
                f"SP SVGF={val_m['psnr_svgf_sp']:.2f} NN={val_m['psnr_neural_sp']:.2f} (SSIM {val_m['ssim_svgf_sp']:.4f}->{val_m['ssim_neural_sp']:.4f}){ms_str}",
                flush=True,
            )

    del train_loader, train_ds
    gc.collect()
    best_sd = torch.load(ckpt_dir / args.ckpt_name, map_location=device, weights_only=True)["model"]
    model.load_state_dict(best_sd)
    final_m = evaluate(model, val_loader, device, prev_dir, "v5_best", check_multiscale=True)
    final_m["epoch"] = best_metrics.get("epoch", args.epochs)
    final_m["train_loss"] = best_metrics.get("train_loss", 0.0)
    (args.out / args.metrics_name).write_text(json.dumps(final_m, indent=2), encoding="utf-8")
    csv_path = args.out / "loss_curve_v5.csv"
    with csv_path.open("w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=list(history[0].keys()))
        w.writeheader()
        w.writerows(history)
    print("\n[NeuralRt:v4-ReBLUR] Best unseen validation breakdown:", flush=True)
    print(json.dumps(final_m, indent=2), flush=True)


if __name__ == "__main__":
    main()
