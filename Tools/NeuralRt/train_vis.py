"""Flare Engine 阶段 1 可见性（太阳软阴影 + RTAO）全场景通用核预测网络离线训练脚本（PyTorch CUDA）。
在 160 组多尺度程序化场景（方块+球体、百叶窗/立柱/开阔户外、随机太阳角半径与 AO 半径）上训练，
并在 3 类严格未见场景（IndoorGallery / Basic3D / OutdoorMonumentPlaza）上独立分家族验收！
"""
import argparse
import csv
import json
import math
from pathlib import Path
import struct
import time
import numpy as np
from PIL import Image
import torch
import torch.nn.functional as F
from torch.utils.data import Dataset, DataLoader

from model import count_parameters
from model_vis import FlareVisKpnNet

VIS_MAGIC = b"SERTVS01"
HEADER_SIZE = 64


def load_sevis(path: Path) -> dict:
    raw = path.read_bytes()
    if len(raw) < HEADER_SIZE or raw[:8] != VIS_MAGIC:
        raise ValueError(f"Invalid .sevis file: {path}")
    vw, vh, qw, qh, gt_spp = struct.unpack_from("<IIIII", raw, 8)
    q_px = qw * qh
    v_px = vw * vh
    expected = HEADER_SIZE + (8 * q_px + 12 * v_px) * 2
    if len(raw) != expected:
        raise ValueError(f"Size mismatch in {path}: {len(raw)} vs {expected}")
    arr = np.frombuffer(raw, dtype=np.float16, offset=HEADER_SIZE).astype(np.float32)
    arr = np.nan_to_num(arr, nan=0.0, posinf=1.0, neginf=0.0)
    off = 0
    x8 = arr[off:off + 8 * q_px].reshape(8, qh, qw).copy(); off += 8 * q_px
    vh4 = arr[off:off + 4 * v_px].reshape(4, vh, vw).copy(); off += 4 * v_px
    vm4 = arr[off:off + 4 * v_px].reshape(4, vh, vw).copy(); off += 4 * v_px
    svgf2 = arr[off:off + 2 * v_px].reshape(2, vh, vw).copy(); off += 2 * v_px
    gt2 = arr[off:off + 2 * v_px].reshape(2, vh, vw).copy()
    stem = path.stem.lower()
    if "indoor" in stem:
        family = "indoor"
    elif "basic" in stem:
        family = "basic"
    elif "outdoor" in stem:
        family = "outdoor"
    else:
        family = "other"
    return {
        "name": path.stem,
        "family": family,
        "x8": x8,
        "vh4": vh4,
        "vm4": vm4,
        "svgf": svgf2,
        "gt": gt2,
    }


class RtVisDataset(Dataset):
    def __init__(self, directory: Path, crop_vis: int = 256, training: bool = True):
        self.files = sorted(directory.glob("*.sevis"))
        if not self.files:
            raise FileNotFoundError(f"No .sevis files found in {directory}")
        self.samples = [load_sevis(p) for p in self.files]
        self.crop_vis = crop_vis
        self.training = training

    def __len__(self) -> int:
        return len(self.samples) * (6 if self.training else 1)

    def __getitem__(self, idx: int):
        s = self.samples[idx % len(self.samples)]
        _, vh, vw = s["vh4"].shape
        _, qh, qw = s["x8"].shape
        if self.training:
            # 对齐 8 像素步长（保证 vis 裁剪块与 quarter 特征块 4x 精准对齐且为偶数供 2x2 stem 下采样）
            cqh = min(self.crop_vis // 4, (qh // 2) * 2)
            cqw = min(self.crop_vis // 4, (qw // 2) * 2)
            cqh = (cqh // 2) * 2
            cqw = (cqw // 2) * 2
            qy0 = int(np.random.randint(0, qh - cqh + 1)) if qh > cqh else 0
            qx0 = int(np.random.randint(0, qw - cqw + 1)) if qw > cqw else 0
            vy0, vx0 = qy0 * 4, qx0 * 4
            cvh, cvw = cqh * 4, cqw * 4
            x8 = s["x8"][:, qy0:qy0 + cqh, qx0:qx0 + cqw]
            vh4 = s["vh4"][:, vy0:vy0 + cvh, vx0:vx0 + cvw]
            vm4 = s["vm4"][:, vy0:vy0 + cvh, vx0:vx0 + cvw]
            svgf = s["svgf"][:, vy0:vy0 + cvh, vx0:vx0 + cvw]
            gt = s["gt"][:, vy0:vy0 + cvh, vx0:vx0 + cvw]
        else:
            x8, vh4, vm4, svgf, gt = s["x8"], s["vh4"], s["vm4"], s["svgf"], s["gt"]
        return {
            "x8": torch.from_numpy(x8.copy()),
            "vh4": torch.from_numpy(vh4.copy()),
            "vm4": torch.from_numpy(vm4.copy()),
            "svgf": torch.from_numpy(svgf.copy()),
            "gt": torch.from_numpy(gt.copy()),
            "family": s["family"],
            "name": s["name"],
        }


def grad_l1(pred: torch.Tensor, target: torch.Tensor, mask: torch.Tensor) -> torch.Tensor:
    dx_p = pred[:, :, :, 1:] - pred[:, :, :, :-1]
    dx_t = target[:, :, :, 1:] - target[:, :, :, :-1]
    mx = mask[:, :, :, 1:] * mask[:, :, :, :-1]
    dy_p = pred[:, :, 1:, :] - pred[:, :, :-1, :]
    dy_t = target[:, :, 1:, :] - target[:, :, :-1, :]
    my = mask[:, :, 1:, :] * mask[:, :, :-1, :]
    lx = (torch.abs(dx_p - dx_t) * mx).sum() / mx.sum().clamp(min=1.0)
    ly = (torch.abs(dy_p - dy_t) * my).sum() / my.sum().clamp(min=1.0)
    return 0.5 * (lx + ly)


def vis_psnr(pred: torch.Tensor, target: torch.Tensor, mask: torch.Tensor) -> float:
    mse = (((pred - target) ** 2) * mask).sum() / mask.sum().clamp(min=1.0)
    val = float(mse.item())
    return 70.0 if val < 1e-7 else min(70.0, 10.0 * math.log10(1.0 / val))


def compute_vis_loss(
    pred_ao: torch.Tensor, pred_sh: torch.Tensor,
    gt_ao: torch.Tensor, gt_sh: torch.Tensor,
    penumbra: torch.Tensor, mask: torch.Tensor,
) -> torch.Tensor:
    denom = mask.sum().clamp(min=1.0)
    l1_ao = (torch.abs(pred_ao - gt_ao) * mask).sum() / denom
    # 接触阴影区（penumbra < 0.05）2.5x 加权，死锁根部阴影锐度
    contact_w = torch.where(penumbra < 0.05, torch.full_like(mask, 2.5), torch.ones_like(mask)) * mask
    l1_sh = (torch.abs(pred_sh - gt_sh) * contact_w).sum() / contact_w.sum().clamp(min=1.0)
    g_ao = grad_l1(pred_ao, gt_ao, mask)
    g_sh = grad_l1(pred_sh, gt_sh, mask)
    return 0.45 * (l1_ao + 0.30 * g_ao) + 0.55 * (l1_sh + 0.35 * g_sh)


def save_vis_preview(path: Path, raw_sh: np.ndarray, svgf_sh: np.ndarray, neural_sh: np.ndarray, gt_sh: np.ndarray,
                     raw_ao: np.ndarray, svgf_ao: np.ndarray, neural_ao: np.ndarray, gt_ao: np.ndarray) -> None:
    def to_u8(x: np.ndarray) -> np.ndarray:
        return (np.clip(x, 0.0, 1.0) * 255.0 + 0.5).astype(np.uint8)
    row1 = np.concatenate([to_u8(raw_sh), to_u8(svgf_sh), to_u8(neural_sh), to_u8(gt_sh)], axis=1)
    row2 = np.concatenate([to_u8(raw_ao), to_u8(svgf_ao), to_u8(neural_ao), to_u8(gt_ao)], axis=1)
    grid = np.concatenate([row1, row2], axis=0)
    path.parent.mkdir(parents=True, exist_ok=True)
    Image.fromarray(grid, mode="L").convert("RGB").save(path)


@torch.no_grad()
def evaluate(model: FlareVisKpnNet, loader: DataLoader, device: torch.device, preview_path: Path | None = None) -> dict:
    model.eval()
    fam_acc: dict[str, dict[str, float]] = {}
    fam_cnt: dict[str, int] = {}
    all_loss = 0.0
    n_total = 0
    saved_preview = False

    for batch in loader:
        x8 = batch["x8"].to(device, non_blocking=True)
        vh4 = batch["vh4"].to(device, non_blocking=True)
        vm4 = batch["vm4"].to(device, non_blocking=True)
        svgf = batch["svgf"].to(device, non_blocking=True)
        gt = batch["gt"].to(device, non_blocking=True)
        fam = batch["family"][0]

        mask = (vh4[:, 2:3] > 0.0).float()
        pred_ao, pred_sh = model(x8, vh4, vm4)
        loss = compute_vis_loss(pred_ao, pred_sh, gt[:, 0:1], gt[:, 1:2], vm4[:, 1:2], mask)
        all_loss += float(loss.item())
        n_total += 1

        row = {
            "ao_raw": vis_psnr(vh4[:, 0:1], gt[:, 0:1], mask),
            "ao_svgf": vis_psnr(svgf[:, 0:1], gt[:, 0:1], mask),
            "ao_neural": vis_psnr(pred_ao, gt[:, 0:1], mask),
            "sh_raw": vis_psnr(vh4[:, 1:2], gt[:, 1:2], mask),
            "sh_svgf": vis_psnr(svgf[:, 1:2], gt[:, 1:2], mask),
            "sh_neural": vis_psnr(pred_sh, gt[:, 1:2], mask),
        }
        if fam not in fam_acc:
            fam_acc[fam] = {k: 0.0 for k in row}
            fam_cnt[fam] = 0
        for k, v in row.items():
            fam_acc[fam][k] += v
        fam_cnt[fam] += 1

        if preview_path is not None and (fam == "outdoor" or not saved_preview):
            save_vis_preview(
                preview_path,
                vh4[0, 1].cpu().numpy(), svgf[0, 1].cpu().numpy(), pred_sh[0, 0].cpu().numpy(), gt[0, 1].cpu().numpy(),
                vh4[0, 0].cpu().numpy(), svgf[0, 0].cpu().numpy(), pred_ao[0, 0].cpu().numpy(), gt[0, 0].cpu().numpy(),
            )
            if fam == "outdoor":
                saved_preview = True

    families = {f: {k: v / max(1, fam_cnt[f]) for k, v in acc.items()} for f, acc in fam_acc.items()}
    overall = {}
    for k in ("ao_raw", "ao_svgf", "ao_neural", "sh_raw", "sh_svgf", "sh_neural"):
        overall[k] = sum(fam_acc[f][k] for f in fam_acc) / max(1, n_total)
    return {"val_loss": all_loss / max(1, n_total), "overall": overall, "families": families}


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--data", type=Path, default=Path("NeuralTraining/dataset_vis"))
    parser.add_argument("--out", type=Path, default=Path("NeuralTraining"))
    parser.add_argument("--epochs", type=int, default=60)
    parser.add_argument("--batch-size", type=int, default=16)
    parser.add_argument("--lr", type=float, default=1.5e-3)
    parser.add_argument("--seed", type=int, default=2026)
    args = parser.parse_args()

    torch.manual_seed(args.seed)
    np.random.seed(args.seed)
    device = torch.device("cuda" if torch.cuda.is_available() else "cpu")
    print(f"[VisNet] Device={device}, CUDA={torch.cuda.is_available()}", flush=True)

    train_ds = RtVisDataset(args.data / "train", crop_vis=256, training=True)
    val_ds = RtVisDataset(args.data / "val", crop_vis=256, training=False)
    train_loader = DataLoader(train_ds, batch_size=args.batch_size, shuffle=True, num_workers=0, pin_memory=True)
    val_loader = DataLoader(val_ds, batch_size=1, shuffle=False, num_workers=0, pin_memory=True)

    model = FlareVisKpnNet().to(device)
    print(f"[VisNet] Params={count_parameters(model):,} (~{count_parameters(model)*2/1024:.2f} KiB FP16), "
          f"train={len(train_ds.samples)} views, val={len(val_ds.samples)} views", flush=True)

    optimizer = torch.optim.AdamW(model.parameters(), lr=args.lr, weight_decay=1e-4)
    scheduler = torch.optim.lr_scheduler.CosineAnnealingLR(optimizer, T_max=args.epochs, eta_min=args.lr * 0.05)
    scaler = torch.amp.GradScaler("cuda", enabled=(device.type == "cuda"))

    ckpt_dir = args.out / "checkpoints"
    prev_dir = args.out / "previews"
    ckpt_dir.mkdir(parents=True, exist_ok=True)
    prev_dir.mkdir(parents=True, exist_ok=True)

    best_val = float("inf")
    best_metrics = {}
    t0 = time.time()

    for epoch in range(1, args.epochs + 1):
        model.train()
        tr_sum, steps = 0.0, 0
        for batch in train_loader:
            x8 = batch["x8"].to(device, non_blocking=True)
            vh4 = batch["vh4"].to(device, non_blocking=True)
            vm4 = batch["vm4"].to(device, non_blocking=True)
            gt = batch["gt"].to(device, non_blocking=True)
            mask = (vh4[:, 2:3] > 0.0).float()

            optimizer.zero_grad(set_to_none=True)
            with torch.amp.autocast("cuda", dtype=torch.float16, enabled=(device.type == "cuda")):
                logits = model.forward_raw_logits(x8, vh4.shape[2], vh4.shape[3])
            pred_ao, pred_sh = model.apply_vis_kernel(logits, vh4, vm4)
            loss = compute_vis_loss(pred_ao, pred_sh, gt[:, 0:1], gt[:, 1:2], vm4[:, 1:2], mask)
            if not torch.isfinite(loss):
                raise RuntimeError(f"Non-finite loss at epoch {epoch}")
            scaler.scale(loss).backward()
            scaler.unscale_(optimizer)
            torch.nn.utils.clip_grad_norm_(model.parameters(), 1.0)
            scaler.step(optimizer)
            scaler.update()
            tr_sum += float(loss.item())
            steps += 1
        scheduler.step()
        tr_loss = tr_sum / max(1, steps)

        save_img = (epoch == 1 or epoch % 15 == 0 or epoch == args.epochs)
        val_m = evaluate(model, val_loader, device, prev_dir / f"val_vis_epoch_{epoch:02d}.png" if save_img else None)
        val_m["epoch"] = epoch
        val_m["train_loss"] = tr_loss

        if val_m["val_loss"] < best_val:
            best_val = val_m["val_loss"]
            best_metrics = val_m
            torch.save({"epoch": epoch, "model": model.state_dict(), "metrics": best_metrics}, ckpt_dir / "best_vis.pt")

        if epoch == 1 or epoch % 10 == 0 or epoch == args.epochs:
            ov = val_m["overall"]
            fam_str = " | ".join(
                f"{f}:AO {d['ao_svgf']:.2f}->{d['ao_neural']:.2f},SH {d['sh_svgf']:.2f}->{d['sh_neural']:.2f}"
                for f, d in sorted(val_m["families"].items())
            )
            print(
                f"Epoch {epoch:02d}/{args.epochs} | tr={tr_loss:.4f} val={val_m['val_loss']:.4f} | "
                f"ALL AO {ov['ao_svgf']:.2f}->{ov['ao_neural']:.2f} dB, SH {ov['sh_svgf']:.2f}->{ov['sh_neural']:.2f} dB | {fam_str}",
                flush=True,
            )

    elapsed = time.time() - t0
    best_metrics["elapsed_seconds"] = round(elapsed, 2)
    best_metrics["params"] = count_parameters(model)
    (ckpt_dir / "metrics_vis.json").write_text(json.dumps(best_metrics, indent=2), encoding="utf-8")
    print(f"[VisNet] Done in {elapsed:.1f}s. Best epoch={best_metrics['epoch']}, saved {ckpt_dir / 'best_vis.pt'}", flush=True)


if __name__ == "__main__":
    main()
