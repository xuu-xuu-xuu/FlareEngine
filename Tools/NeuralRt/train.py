"""Flare Engine 二期阶段 2 通用间接光（GI + Specular）核预测网络训练脚本（PyTorch CUDA）。
同时训练：
  - 升级 ③：GGX 掠射角各向异性椭圆反射核 + 曲率安全锁；
  - 升级 ④：动态去遮挡自适应 5-tap Raw/历史门控（c14 运动速度 + c15 命中深度跳变，双帧 GT 监督 + 静态门控时域一致性）。
并在 3 个严格未见场景族（IndoorGallery / Basic3D / OutdoorMonumentPlaza）上输出分族画质、掠射反射与动态去残影量化验收报告。
"""
import argparse
import csv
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
from model import FlareRtKpnNet, count_parameters, signed_log1p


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


def grad_l1(pred: torch.Tensor, target: torch.Tensor, mask: torch.Tensor) -> torch.Tensor:
    dx_p = pred[:, :, :, 1:] - pred[:, :, :, :-1]
    dx_t = target[:, :, :, 1:] - target[:, :, :, :-1]
    mx = (mask[:, :, :, 1:] * mask[:, :, :, :-1]).expand_as(dx_p)
    dy_p = pred[:, :, 1:, :] - pred[:, :, :-1, :]
    dy_t = target[:, :, 1:, :] - target[:, :, :-1, :]
    my = (mask[:, :, 1:, :] * mask[:, :, :-1, :]).expand_as(dy_p)
    lx = (torch.abs(dx_p - dx_t) * mx).sum() / mx.sum().clamp(min=1.0)
    ly = (torch.abs(dy_p - dy_t) * my).sum() / my.sum().clamp(min=1.0)
    return 0.5 * (lx + ly)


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

    # 运动 / 去遮挡区域加权 1.6x（histLen 重置 c13<0.13、快运动 c14>0.25 或深度跳变，促使 gi/spec_hist_trust 主动清洗残影）
    c13 = x16[:, 13:14]
    c14 = x16[:, 14:15]
    rel_dz = torch.abs(z - z_prev) / (z + 0.1)
    motion_mask = ((c13 < 0.13) | (c14 > 0.25) | (rel_dz > 0.08)).float() * mask
    w_gi = (1.0 + 0.6 * motion_mask) * mask
    # 掠射角非镜面光泽反射区域额外加权 0.35x（强化 GGX 各向异性椭圆核收益）
    grazing_mask = ((torch.abs(n[:, 2:3]) < 0.42) & (rough >= 0.06)).float() * mask
    w_sp = (1.0 + 0.6 * motion_mask + 0.35 * grazing_mask) * mask

    w_gi3 = w_gi.expand_as(p_gi_l)
    w_sp3 = w_sp.expand_as(p_sp_l)
    l1_gi = (torch.abs(p_gi_l - g_gi_l) * w_gi3).sum() / w_gi3.sum().clamp(min=1.0)
    l1_sp = (torch.abs(p_sp_l - g_sp_l) * w_sp3).sum() / w_sp3.sum().clamp(min=1.0)

    ssim_gi = 1.0 - ssim_single(p_gi_l, g_gi_l, mask)
    ssim_sp = 1.0 - ssim_single(p_sp_l, g_sp_l, mask)
    gr_gi = grad_l1(p_gi_l, g_gi_l, mask)
    gr_sp = grad_l1(p_sp_l, g_sp_l, mask)

    # 双帧真值监督（prev 帧同样对齐其真实 t-1 GT，避免运动序列只看单帧）
    mp3 = mask_p.expand_as(pp_gi_l)
    denom_p = mp3.sum().clamp(min=1.0)
    l1_gi_p = (torch.abs(pp_gi_l - gp_gi_l) * mp3).sum() / denom_p
    l1_sp_p = (torch.abs(pp_sp_l - gp_sp_l) * mp3).sum() / denom_p
    ssim_gi_p = 1.0 - ssim_single(pp_gi_l, gp_gi_l, mask_p)
    ssim_sp_p = 1.0 - ssim_single(pp_sp_l, gp_sp_l, mask_p)
    prev_loss = 0.55 * (0.75 * l1_gi_p + 0.25 * ssim_gi_p) + 0.45 * (0.75 * l1_sp_p + 0.25 * ssim_sp_p)

    # 静态门控时域一致性：仅在静止且深度未跳变像素抑制闪烁，绝不惩罚运动去遮挡像素
    static_mask = (
        (c14 < 0.015) & (z > 0.0) & (z_prev > 0.0) & (rel_dz < 0.02)
    ).float()
    sm3 = static_mask.expand_as(p_gi_l)
    sm_sum = sm3.sum()
    if float(sm_sum.item()) > 16.0:
        t_gi = (torch.abs(p_gi_l - pp_gi_l) * sm3).sum() / sm_sum
        t_sp = (torch.abs(p_sp_l - pp_sp_l) * sm3).sum() / sm_sum
        temp_loss = 0.55 * t_gi + 0.45 * t_sp
    else:
        temp_loss = torch.zeros((), device=pred_gi.device, dtype=pred_gi.dtype)

    loss_gi = 0.52 * l1_gi + 0.34 * ssim_gi + 0.14 * gr_gi
    loss_sp = 0.58 * l1_sp + 0.24 * ssim_sp + 0.18 * gr_sp
    curr_loss = 0.55 * loss_gi + 0.45 * loss_sp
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
    """保存上下两行四宫格（上行 GI，下行 Specular，左→右：Hist/Raw | SVGF | Neural v2 | GT）。"""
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
             preview_dir: Path | None = None, tag: str = "") -> dict:
    model.eval()
    overall = _new_bucket()
    by_fam: dict[str, dict[str, list[float]]] = {}
    saved_fams: set[str] = set()

    for batch in loader:
        fam = batch["family"][0]
        b = {k: v.to(device, non_blocking=True) for k, v in batch.items() if torch.is_tensor(v)}
        mask = (b["z"] > 0.0).float()

        logits_c = model.forward_raw_logits(b["x16"])
        logits_p = model.forward_raw_logits(b["x16_prev"])
        pred_gi, pred_sp = model.apply_kernel(
            logits_c, b["gi_in"], b["spec_in"], b["z"], b["n"], b["rough"], b["raw_gi"], b["raw_spec"],
            enable_aniso=True, enable_temp_gate=True
        )
        _, pred_sp_iso = model.apply_kernel(
            logits_c, b["gi_in"], b["spec_in"], b["z"], b["n"], b["rough"], b["raw_gi"], b["raw_spec"],
            enable_aniso=False, enable_temp_gate=True
        )
        pred_gi_p, pred_sp_p = model.apply_kernel(
            logits_p, b["gi_prev"], b["spec_prev"], b["z_prev"], b["n_prev"], b["rough_prev"],
            b["raw_gi_prev"], b["raw_spec_prev"], enable_aniso=True, enable_temp_gate=True
        )
        loss = compute_loss(
            pred_gi, pred_sp, b["gt_gi"], b["gt_spec"],
            pred_gi_p, pred_sp_p, b["gt_gi_prev"], b["gt_spec_prev"],
            b["x16"], b["z"], b["z_prev"], b["n"], b["rough"]
        )

        graz_mask = ((torch.abs(b["n"][:, 2:3]) < 0.40) & (b["rough"] >= 0.06)).float() * mask
        rel_dz = torch.abs(b["z"] - b["z_prev"]) / (b["z"] + 0.1)
        mot_mask = ((b["x16"][:, 13:14] < 0.13) | (b["x16"][:, 14:15] > 0.25) | (rel_dz > 0.08)).float() * mask

        # 传统无去遮挡法线拒绝/无神经门控的固定时域混合基线（供量化对比升级 ④ 去残影幅度）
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
            "grazing_psnr_iso_sp": log_psnr(pred_sp_iso, b["gt_spec"], graz_mask),
            "grazing_psnr_neural_sp": log_psnr(pred_sp, b["gt_spec"], graz_mask),
        }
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
    return res


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--data", type=Path, default=Path("NeuralTraining/dataset_temporal"))
    parser.add_argument("--out", type=Path, default=Path("NeuralTraining"))
    parser.add_argument("--epochs", type=int, default=60)
    parser.add_argument("--batch-size", type=int, default=16)
    parser.add_argument("--lr", type=float, default=1.2e-3)
    parser.add_argument("--seed", type=int, default=42)
    args = parser.parse_args()

    torch.manual_seed(args.seed)
    np.random.seed(args.seed)
    device = torch.device("cuda" if torch.cuda.is_available() else "cpu")
    print(f"[NeuralRt:v2] Device={device}, CUDA={torch.cuda.is_available()}")

    train_ds = RtDenoiseDataset(args.data / "train", crop_size=128, training=True)
    val_ds = RtDenoiseDataset(args.data / "val", crop_size=128, training=False)
    train_loader = DataLoader(train_ds, batch_size=args.batch_size, shuffle=True, num_workers=0, pin_memory=True)
    val_loader = DataLoader(val_ds, batch_size=1, shuffle=False, num_workers=0, pin_memory=True)

    model = FlareRtKpnNet().to(device)
    print(f"[NeuralRt:v2] Model params={count_parameters(model):,} (~{count_parameters(model)*2/1024:.2f} KiB FP16), "
          f"train_files={len(train_ds.files)}, val_files={len(val_ds.files)}")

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

    for epoch in range(1, args.epochs + 1):
        model.train()
        train_loss_sum = 0.0
        steps = 0
        for batch in train_loader:
            b = {k: v.to(device, non_blocking=True) for k, v in batch.items() if torch.is_tensor(v)}
            optimizer.zero_grad(set_to_none=True)
            with torch.amp.autocast("cuda", dtype=torch.float16, enabled=(device.type == "cuda")):
                logits_c = model.forward_raw_logits(b["x16"])
                logits_p = model.forward_raw_logits(b["x16_prev"])
            pred_gi, pred_sp = model.apply_kernel(
                logits_c, b["gi_in"], b["spec_in"], b["z"], b["n"], b["rough"], b["raw_gi"], b["raw_spec"]
            )
            pred_gi_p, pred_sp_p = model.apply_kernel(
                logits_p, b["gi_prev"], b["spec_prev"], b["z_prev"], b["n_prev"], b["rough_prev"],
                b["raw_gi_prev"], b["raw_spec_prev"]
            )
            loss = compute_loss(
                pred_gi, pred_sp, b["gt_gi"], b["gt_spec"],
                pred_gi_p, pred_sp_p, b["gt_gi_prev"], b["gt_spec_prev"],
                b["x16"], b["z"], b["z_prev"], b["n"], b["rough"]
            )
            if not torch.isfinite(loss):
                raise RuntimeError(f"Non-finite loss detected at epoch {epoch}")
            scaler.scale(loss).backward()
            scaler.unscale_(optimizer)
            torch.nn.utils.clip_grad_norm_(model.parameters(), 1.0)
            scaler.step(optimizer)
            scaler.update()
            train_loss_sum += float(loss.item())
            steps += 1
        scheduler.step()
        train_loss = train_loss_sum / max(1, steps)

        save_img = (epoch == 1 or epoch % 15 == 0 or epoch == args.epochs)
        val_m = evaluate(model, val_loader, device, prev_dir if save_img else None, f"v2_ep{epoch:02d}")
        val_m["epoch"] = epoch
        val_m["train_loss"] = train_loss
        flat_row = {k: v for k, v in val_m.items() if not isinstance(v, dict)}
        history.append(flat_row)

        if val_m["val_loss"] < best_val:
            best_val = val_m["val_loss"]
            best_metrics = dict(val_m)
            torch.save({"epoch": epoch, "model": model.state_dict(), "metrics": best_metrics}, ckpt_dir / "best.pt")

        if epoch == 1 or epoch % 5 == 0 or epoch == args.epochs:
            print(
                f"Epoch {epoch:02d}/{args.epochs} | train={train_loss:.4f} val={val_m['val_loss']:.4f} | "
                f"GI: {val_m['psnr_svgf_gi']:.2f}->{val_m['psnr_neural_gi']:.2f} dB (SSIM {val_m['ssim_svgf_gi']:.4f}->{val_m['ssim_neural_gi']:.4f}) | "
                f"Spec: {val_m['psnr_svgf_sp']:.2f}->{val_m['psnr_neural_sp']:.2f} dB | "
                f"Graz(svgf/iso/nn): {val_m['grazing_psnr_svgf_sp']:.2f}/{val_m['grazing_psnr_iso_sp']:.2f}/{val_m['grazing_psnr_neural_sp']:.2f} dB | "
                f"MotRMSE(leg/svgf/nn): {val_m['motion_rmse_legacy_fixed']:.4f}/{val_m['motion_rmse_svgf']:.4f}/{val_m['motion_rmse_neural']:.4f} "
                f"(vsLeg {val_m['motion_rmse_vs_legacy_pct']:+.1f}%, vsSvgf {val_m['motion_rmse_reduction_pct']:+.1f}%)"
            )

    torch.save({"epoch": args.epochs, "model": model.state_dict(), "metrics": val_m}, ckpt_dir / "last.pt")
    elapsed = time.time() - t0
    best_metrics["elapsed_seconds"] = round(elapsed, 2)
    best_metrics["params"] = count_parameters(model)
    (ckpt_dir / "metrics.json").write_text(json.dumps(best_metrics, indent=2), encoding="utf-8")

    with (ckpt_dir / "loss_curve.csv").open("w", newline="", encoding="utf-8") as f:
        writer = csv.DictWriter(f, fieldnames=list(history[0].keys()))
        writer.writeheader()
        writer.writerows(history)

    print(f"\n[NeuralRt:v2] Done in {elapsed:.1f}s. Best epoch={best_metrics['epoch']}")
    print("  Per-family strictly unseen cross-scene breakdown (Best checkpoint):")
    for fam, fm in best_metrics.get("families", {}).items():
        print(
            f"    [{fam:7s} n={int(fm['count']):2d}] "
            f"GI: {fm['psnr_svgf_gi']:.2f}->{fm['psnr_neural_gi']:.2f} dB (SSIM {fm['ssim_svgf_gi']:.4f}->{fm['ssim_neural_gi']:.4f}) | "
            f"Spec: {fm['psnr_svgf_sp']:.2f}->{fm['psnr_neural_sp']:.2f} dB | "
            f"Graz(svgf/iso/nn): {fm['grazing_psnr_svgf_sp']:.2f}/{fm['grazing_psnr_iso_sp']:.2f}/{fm['grazing_psnr_neural_sp']:.2f} dB | "
            f"MotRMSE: leg={fm['motion_rmse_legacy_fixed']:.4f} svgf={fm['motion_rmse_svgf']:.4f} nn={fm['motion_rmse_neural']:.4f} "
            f"(vsLeg {fm['motion_rmse_vs_legacy_pct']:+.1f}%, vsSvgf {fm['motion_rmse_reduction_pct']:+.1f}%)"
        )


if __name__ == "__main__":
    main()
