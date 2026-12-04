"""Flare Engine 四期（Route A / SENN4）阶段 1 可见性（太阳软阴影 + RTAO）双趟物理半径神经滤波训练脚本。
核心升级：
  - 物理屏幕投影半径（读取 SERTVS01 头 proj_y 与 ao_radius，360p -> 720p -> 1080p 严格分辨率无关）；
  - 阴影半影过渡区精准加权 + 多尺度梯度平滑损失（stride=1 + stride=4），根治平坦石砖地面 10-20px 云状斑驳；
  - 30% 多分辨率 2x 训练增强 + 独立 val_multiscale_2x 跨尺度验收门禁。
"""
import argparse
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

VIS_MAGIC_V1 = b"SERTVS01"
VIS_MAGIC_V2 = b"SERTVS02"
HEADER_SIZE = 64


def load_sevis(path: Path) -> dict:
    raw = path.read_bytes()
    if len(raw) < HEADER_SIZE:
        raise ValueError(f"Truncated .sevis file: {path}")
    magic = raw[:8]
    stem = path.stem.lower()
    if "indoor" in stem:
        family = "indoor"
    elif "basic" in stem:
        family = "basic"
    elif "outdoor" in stem:
        family = "outdoor"
    elif "slit" in stem or "thin" in stem:
        family = "thin_slit"
    else:
        family = "other"

    if magic == VIS_MAGIC_V1:
        vw, vh, qw, qh, gt_spp = struct.unpack_from("<IIIII", raw, 8)
        proj_y_raw, ao_rad_raw = struct.unpack_from("<ff", raw, 28)
        proj_y = float(proj_y_raw) if (math.isfinite(proj_y_raw) and proj_y_raw > 0.05) else 2.1445
        ao_radius = float(ao_rad_raw) if (math.isfinite(ao_rad_raw) and ao_rad_raw > 0.05) else 2.5
        q_px, v_px = qw * qh, vw * vh
        expected = HEADER_SIZE + (8 * q_px + 12 * v_px) * 2
        if len(raw) != expected:
            raise ValueError(f"SERTVS01 size mismatch in {path}: {len(raw)} vs {expected}")
        arr = np.frombuffer(raw, dtype=np.float16, offset=HEADER_SIZE).astype(np.float32)
        arr = np.nan_to_num(arr, nan=0.0, posinf=1.0, neginf=0.0)
        off = 0
        x8 = arr[off:off + 8 * q_px].reshape(8, qh, qw).copy(); off += 8 * q_px
        vh4 = arr[off:off + 4 * v_px].reshape(4, vh, vw).copy(); off += 4 * v_px
        vm4 = arr[off:off + 4 * v_px].reshape(4, vh, vw).copy(); off += 4 * v_px
        svgf2 = arr[off:off + 2 * v_px].reshape(2, vh, vw).copy(); off += 2 * v_px
        gt2 = arr[off:off + 2 * v_px].reshape(2, vh, vw).copy()
        return {
            "name": path.stem,
            "family": family,
            "proj_y": proj_y,
            "ao_radius": ao_radius,
            "frame_h": float(vh),
            "x8": x8,
            "vh4": vh4,
            "vm4": vm4,
            "svgf": svgf2,
            "gt": gt2,
        }

    raise ValueError(f"Unsupported .sevis file: {path} (magic={magic!r})")


class RtVisDataset(Dataset):
    def __init__(self, directory: Path, crop_full: int = 256, training: bool = True):
        self.files = sorted(directory.glob("*.sevis"))
        if not self.files:
            raise FileNotFoundError(f"No .sevis files found in {directory}")
        self.samples = [load_sevis(p) for p in self.files]
        self.crop_full = crop_full
        self.training = training

    def __len__(self) -> int:
        return len(self.samples) * (6 if self.training else 1)

    def __getitem__(self, idx: int):
        s = self.samples[idx % len(self.samples)]
        _, vh, vw = s["vh4"].shape
        _, qh, qw = s["x8"].shape
        q_to_v = max(1, round(vw / qw))

        if self.training:
            cqh = (min(self.crop_full // q_to_v, qh) // 2) * 2
            cqw = (min(self.crop_full // q_to_v, qw) // 2) * 2
            qy0 = int(np.random.randint(0, qh - cqh + 1)) if qh > cqh else 0
            qx0 = int(np.random.randint(0, qw - cqw + 1)) if qw > cqw else 0
            vy0, vx0 = qy0 * q_to_v, qx0 * q_to_v
            cvh, cvw = cqh * q_to_v, cqw * q_to_v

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
            "proj_y": torch.tensor(s["proj_y"], dtype=torch.float32),
            "ao_radius": torch.tensor(s["ao_radius"], dtype=torch.float32),
            "frame_h": torch.tensor(s["frame_h"], dtype=torch.float32),
            "family": s["family"],
            "name": s["name"],
        }


def grad_l1(pred: torch.Tensor, target: torch.Tensor, mask: torch.Tensor, stride: int = 1) -> torch.Tensor:
    dx_p = pred[:, :, :, stride:] - pred[:, :, :, :-stride]
    dx_t = target[:, :, :, stride:] - target[:, :, :, :-stride]
    mx = mask[:, :, :, stride:] * mask[:, :, :, :-stride]
    dy_p = pred[:, :, stride:, :] - pred[:, :, :-stride, :]
    dy_t = target[:, :, stride:, :] - target[:, :, :-stride, :]
    my = mask[:, :, stride:, :] * mask[:, :, :-stride, :]
    lx = (torch.abs(dx_p - dx_t) * mx).sum() / mx.sum().clamp(min=1.0)
    ly = (torch.abs(dy_p - dy_t) * my).sum() / my.sum().clamp(min=1.0)
    return 0.5 * (lx + ly)


def vis_psnr(pred: torch.Tensor, target: torch.Tensor, mask: torch.Tensor) -> float:
    mse = (((pred - target) ** 2) * mask).sum() / mask.sum().clamp(min=1.0)
    val = float(mse.item())
    return 70.0 if val < 1e-7 else min(70.0, 10.0 * math.log10(1.0 / val))


def upsample_vis_2x(
    x8: torch.Tensor, vh4: torch.Tensor, vm4: torch.Tensor, gt: torch.Tensor,
    svgf: torch.Tensor | None = None, crop_q: int | None = None,
):
    """构造 2x 高分辨率等价批次（深度与八面体法线使用最近邻，防止跨越轮廓插值伪深度）。"""
    if crop_q is not None:
        _, _, qh, qw = x8.shape
        cq = min(crop_q, qh, qw)
        cq = (cq // 2) * 2
        q_to_v = max(1, round(vh4.shape[3] / qw))
        qy0 = (qh - cq) // 2
        qx0 = (qw - cq) // 2
        vy0, vx0, cv = qy0 * q_to_v, qx0 * q_to_v, cq * q_to_v
        x8 = x8[:, :, qy0:qy0 + cq, qx0:qx0 + cq]
        vh4 = vh4[:, :, vy0:vy0 + cv, vx0:vx0 + cv]
        vm4 = vm4[:, :, vy0:vy0 + cv, vx0:vx0 + cv]
        gt = gt[:, :, vy0:vy0 + cv, vx0:vx0 + cv]
        if svgf is not None:
            svgf = svgf[:, :, vy0:vy0 + cv, vx0:vx0 + cv]

    x8_2 = F.interpolate(x8, scale_factor=2.0, mode="bilinear", align_corners=False)
    vh_ao_sh = F.interpolate(vh4[:, 0:2], scale_factor=2.0, mode="bilinear", align_corners=False)
    vh_z_len = F.interpolate(vh4[:, 2:4], scale_factor=2.0, mode="nearest")
    vh4_2 = torch.cat([vh_ao_sh, vh_z_len], dim=1)
    vm_vp = F.interpolate(vm4[:, 0:2], scale_factor=2.0, mode="bilinear", align_corners=False)
    vm_n = F.interpolate(vm4[:, 2:4], scale_factor=2.0, mode="nearest")
    vm4_2 = torch.cat([vm_vp, vm_n], dim=1)
    gt_2 = F.interpolate(gt, scale_factor=2.0, mode="bilinear", align_corners=False)
    svgf_2 = F.interpolate(svgf, scale_factor=2.0, mode="bilinear", align_corners=False) if svgf is not None else None
    return x8_2, vh4_2, vm4_2, gt_2, svgf_2


def compute_vis_loss(
    pred_ao: torch.Tensor, pred_sh: torch.Tensor,
    gt_ao: torch.Tensor, gt_sh: torch.Tensor,
    mask: torch.Tensor,
) -> torch.Tensor:
    denom = mask.sum().clamp(min=1.0)
    l1_ao = (torch.abs(pred_ao - gt_ao) * mask).sum() / denom

    # 精准加权真实阴影过渡/半影与锐利边缘区（不把 85% 纯亮地面误当接触区压垮半影平滑）
    gx = F.pad(torch.abs(gt_sh[:, :, :, 1:] - gt_sh[:, :, :, :-1]), (0, 1, 0, 0))
    gy = F.pad(torch.abs(gt_sh[:, :, 1:, :] - gt_sh[:, :, :-1, :]), (0, 0, 0, 1))
    edge_or_pen = (((gt_sh > 0.01) & (gt_sh < 0.99)) | (torch.maximum(gx, gy) > 0.04))
    sh_w = torch.where(edge_or_pen, torch.full_like(mask, 2.0), torch.ones_like(mask)) * mask
    l1_sh = (torch.abs(pred_sh - gt_sh) * sh_w).sum() / sh_w.sum().clamp(min=1.0)

    # 多尺度梯度损失（stride=1 保锐边 + stride=4 强力消除 10-20px 平坦石砖地面云状斑驳）
    g_ao = grad_l1(pred_ao, gt_ao, mask, 1) + 0.6 * grad_l1(pred_ao, gt_ao, mask, 4)
    g_sh = grad_l1(pred_sh, gt_sh, mask, 1) + 0.6 * grad_l1(pred_sh, gt_sh, mask, 4)
    return 0.45 * (l1_ao + 0.32 * g_ao) + 0.55 * (l1_sh + 0.36 * g_sh)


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
def evaluate(model: FlareVisKpnNet, loader: DataLoader, device: torch.device, preview_path: Path | None = None,
             check_multiscale: bool = True) -> dict:
    model.eval()
    fam_acc: dict[str, dict[str, float]] = {}
    fam_cnt: dict[str, int] = {}
    all_loss = 0.0
    n_total = 0
    saved_preview = False
    ms2x_acc = {"ao_svgf": 0.0, "ao_neural": 0.0, "sh_svgf": 0.0, "sh_neural": 0.0}
    ms2x_cnt = 0

    for batch in loader:
        x8 = batch["x8"].to(device, non_blocking=True)
        vh4 = batch["vh4"].to(device, non_blocking=True)
        vm4 = batch["vm4"].to(device, non_blocking=True)
        svgf = batch["svgf"].to(device, non_blocking=True)
        gt = batch["gt"].to(device, non_blocking=True)
        proj_y = batch["proj_y"].to(device, non_blocking=True)
        ao_rad = batch["ao_radius"].to(device, non_blocking=True)
        frame_h = batch["frame_h"].to(device, non_blocking=True)
        fam = batch["family"][0]

        mask = (vh4[:, 2:3] > 0.0).float()
        pred_ao, pred_sh = model(x8, vh4, vm4, proj_y, ao_rad, frame_h)
        loss = compute_vis_loss(pred_ao, pred_sh, gt[:, 0:1], gt[:, 1:2], mask)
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

        if check_multiscale and (n_total % 3 == 1):
            x8_2, vh4_2, vm4_2, gt_2, svgf_2 = upsample_vis_2x(x8, vh4, vm4, gt, svgf)
            m2 = (vh4_2[:, 2:3] > 0.0).float()
            p_ao2, p_sh2 = model(x8_2, vh4_2, vm4_2, proj_y, ao_rad, frame_h * 2.0)
            ms2x_acc["ao_svgf"] += vis_psnr(svgf_2[:, 0:1], gt_2[:, 0:1], m2)
            ms2x_acc["ao_neural"] += vis_psnr(p_ao2, gt_2[:, 0:1], m2)
            ms2x_acc["sh_svgf"] += vis_psnr(svgf_2[:, 1:2], gt_2[:, 1:2], m2)
            ms2x_acc["sh_neural"] += vis_psnr(p_sh2, gt_2[:, 1:2], m2)
            ms2x_cnt += 1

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
    ms2x = {k: v / max(1, ms2x_cnt) for k, v in ms2x_acc.items()} if ms2x_cnt > 0 else {}
    return {"val_loss": all_loss / max(1, n_total), "overall": overall, "families": families, "val_multiscale_2x": ms2x}


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--data", type=Path, default=Path("NeuralTraining/dataset_vis_v4"))
    parser.add_argument("--out", type=Path, default=Path("NeuralTraining"))
    parser.add_argument("--ckpt-name", type=str, default="best_vis_v4.pt")
    parser.add_argument("--metrics-name", type=str, default="metrics_vis_v4.json")
    parser.add_argument("--epochs", type=int, default=65)
    parser.add_argument("--batch-size", type=int, default=16)
    parser.add_argument("--lr", type=float, default=1.5e-3)
    parser.add_argument("--seed", type=int, default=2026)
    args = parser.parse_args()

    torch.manual_seed(args.seed)
    np.random.seed(args.seed)
    device = torch.device("cuda" if torch.cuda.is_available() else "cpu")
    print(f"[VisNet:v4-ReBLUR] Device={device}, CUDA={torch.cuda.is_available()}", flush=True)

    train_ds = RtVisDataset(args.data / "train", crop_full=256, training=True)
    val_ds = RtVisDataset(args.data / "val", crop_full=256, training=False)
    train_loader = DataLoader(train_ds, batch_size=args.batch_size, shuffle=True, num_workers=0, pin_memory=True)
    val_loader = DataLoader(val_ds, batch_size=1, shuffle=False, num_workers=0, pin_memory=True)

    model = FlareVisKpnNet().to(device)
    print(f"[VisNet:v4-ReBLUR] Params={count_parameters(model):,} (~{count_parameters(model)*2/1024:.2f} KiB FP16), "
          f"train={len(train_ds.samples)} views, val={len(val_ds.samples)} views", flush=True)

    optimizer = torch.optim.AdamW(model.parameters(), lr=args.lr, weight_decay=1e-4)
    scheduler = torch.optim.lr_scheduler.CosineAnnealingLR(optimizer, T_max=args.epochs, eta_min=args.lr * 0.04)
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
            proj_y = batch["proj_y"].to(device, non_blocking=True)
            ao_rad = batch["ao_radius"].to(device, non_blocking=True)
            frame_h = batch["frame_h"].to(device, non_blocking=True)

            # 30% 多分辨率 2x 训练增强（同步 2x 放大 frame_h -> 物理半径自动 2x 缩放）
            if np.random.rand() < 0.30:
                x8, vh4, vm4, gt, _ = upsample_vis_2x(x8, vh4, vm4, gt, crop_q=40)
                frame_h = frame_h * 2.0

            mask = (vh4[:, 2:3] > 0.0).float()

            optimizer.zero_grad(set_to_none=True)
            with torch.amp.autocast("cuda", dtype=torch.float16, enabled=(device.type == "cuda")):
                logits = model.forward_raw_logits(x8, vh4.shape[2], vh4.shape[3])
            pred_ao, pred_sh = model.apply_vis_kernel(logits, vh4, vm4, proj_y, ao_rad, frame_h)
            loss = compute_vis_loss(pred_ao, pred_sh, gt[:, 0:1], gt[:, 1:2], mask)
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

        save_img = (epoch == 1 or epoch % 20 == 0 or epoch == args.epochs)
        do_ms = (epoch == 1 or epoch % 10 == 0 or epoch == args.epochs)
        val_m = evaluate(model, val_loader, device,
                         prev_dir / f"val_vis_v4_epoch_{epoch:02d}.png" if save_img else None,
                         check_multiscale=do_ms)
        val_m["epoch"] = epoch
        val_m["train_loss"] = tr_loss
        if val_m["val_loss"] < best_val:
            best_val = val_m["val_loss"]
            best_metrics = val_m
            torch.save({"model": model.state_dict(), "metrics": val_m, "epoch": epoch}, ckpt_dir / args.ckpt_name)

        if epoch == 1 or epoch % 5 == 0 or epoch == args.epochs:
            ov = val_m["overall"]
            ms_str = ""
            if val_m["val_multiscale_2x"]:
                m2 = val_m["val_multiscale_2x"]
                ms_str = f" | 2x AO={m2['ao_neural']:.2f}/{m2['ao_svgf']:.2f} SH={m2['sh_neural']:.2f}/{m2['sh_svgf']:.2f}"
            print(
                f"Epoch {epoch:02d}/{args.epochs} ({time.time()-t0:5.1f}s) "
                f"tr={tr_loss:.4f} val={val_m['val_loss']:.4f} | "
                f"AO Raw={ov['ao_raw']:.2f} SVGF={ov['ao_svgf']:.2f} NN={ov['ao_neural']:.2f} | "
                f"SH Raw={ov['sh_raw']:.2f} SVGF={ov['sh_svgf']:.2f} NN={ov['sh_neural']:.2f}{ms_str}",
                flush=True,
            )

    # 用最优检查点做一次完整 1x + 2x 最终验收
    best_sd = torch.load(ckpt_dir / args.ckpt_name, map_location=device, weights_only=True)["model"]
    model.load_state_dict(best_sd)
    final_m = evaluate(model, val_loader, device, prev_dir / "val_vis_v4_best.png", check_multiscale=True)
    final_m["epoch"] = best_metrics.get("epoch", args.epochs)
    final_m["train_loss"] = best_metrics.get("train_loss", 0.0)
    (args.out / args.metrics_name).write_text(json.dumps(final_m, indent=2), encoding="utf-8")
    print("\n[VisNet:v4-ReBLUR] Best unseen validation breakdown:", flush=True)
    print(json.dumps(final_m, indent=2), flush=True)


if __name__ == "__main__":
    main()
