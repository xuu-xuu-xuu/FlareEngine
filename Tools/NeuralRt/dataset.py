"""Flare Engine 四期光追神经网络数据集加载器（支持 SERTDS02 动态多帧序列 + 相机 projY 元数据 & 兼容 SERTDS01）。

SERTDS02 二进制格式（由 Tests/RtDatasetCapture.cpp --mode indirect-motion 写出）：
  Header (64 bytes):
    char magic[8]        = "SERTDS02"
    uint32 width         = 半分辨率宽（偶整数，例如 320）
    uint32 height        = 半分辨率高（偶整数，例如 180）
    uint32 version       = 2
    uint32 gt_spp        = 双帧无偏真值采样数（例如 192）
    float  proj_y        = abs(clipFromView(1,1)) 垂直焦距系数（offset 24；旧文件 0 时回退 2.1445）
    uint32 reserved[9]   = 0
"""
import math
from pathlib import Path
import struct
import numpy as np
import torch
from torch.utils.data import Dataset

MAGIC_V1 = b"SERTDS01"
MAGIC_V2 = b"SERTDS02"
HEADER_SIZE = 64


def detect_family(path: Path) -> str:
    stem = path.stem.lower()
    if "indoor" in stem:
        return "indoor"
    if "basic" in stem:
        return "basic"
    if "outdoor" in stem:
        return "outdoor"
    return "other"


def load_sedata(path: Path) -> dict:
    file_size = path.stat().st_size
    if file_size < HEADER_SIZE:
        raise ValueError(f"Truncated .sedata file: {path}")
    with path.open("rb") as fh:
        header = fh.read(HEADER_SIZE)
    magic = header[:8]
    width, height, version, _flags = struct.unpack_from("<IIII", header, 8)
    if width == 0 or height == 0:
        raise ValueError(f"Invalid dims in {path}: w={width} h={height}")
    (proj_y_raw,) = struct.unpack_from("<f", header, 24)
    proj_y = float(proj_y_raw) if (math.isfinite(proj_y_raw) and proj_y_raw > 0.05) else 2.1445
    pixels = width * height

    if magic == MAGIC_V2 and version == 2:
        total_ch = 78
        expected = HEADER_SIZE + total_ch * pixels * 2
        if file_size != expected:
            raise ValueError(f"SERTDS02 size mismatch in {path}: got {file_size}, expected {expected}")
        # 只读内存映射，避免把 1.45 GiB 样本常驻私有堆内存导致 Windows 物理内存不足
        arr = np.memmap(path, dtype=np.float16, mode="r", offset=HEADER_SIZE, shape=(total_ch, height, width))
        return {
            "version": 2,
            "family": detect_family(path),
            "name": path.name,
            "proj_y": proj_y,
            "frame_h": float(height),
            "cold": arr[0:16],
            "prev": arr[16:32],
            "prev_raw": arr[32:38],
            "prev_gt": arr[38:44],
            "curr": arr[44:60],
            "curr_raw": arr[60:66],
            "svgf": arr[66:72],
            "gt": arr[72:78],
        }

    if magic == MAGIC_V1 and version == 1:
        raw = path.read_bytes()
        total_ch = 54
        expected = HEADER_SIZE + total_ch * pixels * 2
        if len(raw) != expected:
            raise ValueError(f"SERTDS01 size mismatch in {path}: got {len(raw)}, expected {expected}")
        arr = np.frombuffer(raw, dtype=np.float16, offset=HEADER_SIZE).astype(np.float32)
        arr = np.nan_to_num(arr, nan=0.0, posinf=64.0, neginf=-32.0).reshape(total_ch, height, width)

        def pad16(f14: np.ndarray) -> np.ndarray:
            out = np.zeros((16, height, width), dtype=np.float32)
            out[0:14] = f14
            return out

        return {
            "version": 1,
            "family": detect_family(path),
            "name": path.name,
            "proj_y": proj_y,
            "frame_h": float(height),
            "cold": pad16(arr[0:14]),
            "prev": pad16(arr[14:28]),
            "prev_raw": None,
            "prev_gt": arr[48:54].copy(),
            "curr": pad16(arr[28:42]),
            "curr_raw": None,
            "svgf": arr[42:48].copy(),
            "gt": arr[48:54].copy(),
        }

    raise ValueError(f"Unsupported .sedata file: {path} (magic={magic!r}, v={version})")


def unpack_sample(feat16: np.ndarray, raw6: np.ndarray | None = None,
                  exposure_scale: float = 1.0, synthesize_cold: bool = False):
    """解码 16 通道无量纲特征、历史光照、原始光照、几何与命中视差比；支持随机曝光与同姿态冷启动合成。"""
    f = np.nan_to_num(feat16.astype(np.float32, copy=True), copy=False, nan=0.0, posinf=64.0, neginf=-32.0)
    gi_lin = np.expm1(np.clip(f[0:3], 0.0, 6.0)) * exposure_scale
    spec_lin = np.sign(f[3:6]) * np.expm1(np.clip(np.abs(f[3:6]), 0.0, 6.0)) * exposure_scale

    if raw6 is not None:
        r6 = np.nan_to_num(raw6.astype(np.float32, copy=True), copy=False, nan=0.0, posinf=64.0, neginf=-32.0)
        raw_gi = np.clip(r6[0:3], 0.0, 64.0) * exposure_scale
        raw_spec = np.clip(r6[3:6], -32.0, 64.0) * exposure_scale
    else:
        raw_gi = gi_lin.copy()
        raw_spec = spec_lin.copy()

    if synthesize_cold and raw6 is not None:
        gi_lin = raw_gi.copy()
        spec_lin = raw_spec.copy()
        f[0:3] = np.log1p(np.maximum(gi_lin, 0.0))
        f[3:6] = np.sign(spec_lin) * np.log1p(np.abs(spec_lin))
        f[13:14] = np.where(f[6:7] > 0.0, 1.0 / 24.0, 0.0)
        f[15:16] = 0.0
    elif exposure_scale != 1.0:
        f[0:3] = np.log1p(np.maximum(gi_lin, 0.0))
        f[3:6] = np.sign(spec_lin) * np.log1p(np.abs(spec_lin))

    view_dist = np.expm1(np.clip(f[6:7], 0.0, 9.0))
    view_normal = f[7:10]
    p_gi = np.clip(f[10:11], 0.0, 1.0)
    p_spec = np.clip(f[11:12], 0.0, 1.0)
    roughness = np.clip(f[12:13], 0.045, 1.0)
    hist_norm = np.clip(f[13:14], 0.0, 1.0)
    return f, gi_lin, spec_lin, raw_gi, raw_spec, view_dist, view_normal, roughness, p_gi, p_spec, hist_norm


class RtDenoiseDataset(Dataset):
    def __init__(self, directory: Path, crop_size: int = 128, training: bool = True):
        self.files = sorted(directory.glob("*.sedata"))
        if not self.files:
            raise FileNotFoundError(f"No .sedata files found in {directory}")
        self.samples = [load_sedata(p) for p in self.files]
        self.crop_size = crop_size
        self.training = training

    def __len__(self) -> int:
        return len(self.samples) * (8 if self.training else 1)

    def __getitem__(self, idx: int):
        sample = self.samples[idx % len(self.samples)]
        h, w = sample["curr"].shape[1], sample["curr"].shape[2]
        if self.training:
            ch = (min(self.crop_size, h) // 4) * 4
            cw = (min(self.crop_size, w) // 4) * 4
            y0 = int(np.random.randint(0, h - ch + 1)) if h > ch else 0
            x0 = int(np.random.randint(0, w - cw + 1)) if w > cw else 0

            def crop(a):
                return None if a is None else a[:, y0:y0 + ch, x0:x0 + cw]

            f_curr = crop(sample["curr"])
            f_prev = crop(sample["prev"])
            raw_curr = crop(sample["curr_raw"])
            raw_prev = crop(sample["prev_raw"])
            gt = crop(sample["gt"])
            gt_prev = crop(sample["prev_gt"])
            svgf = crop(sample["svgf"])

            exp_scale = float(np.exp(np.random.uniform(np.log(0.25), np.log(4.0))))
            synth_cold = (np.random.rand() < 0.20)
            do_flip = (np.random.rand() < 0.50)
            if do_flip:
                f_curr = np.ascontiguousarray(f_curr[:, :, ::-1])
                f_prev = np.ascontiguousarray(f_prev[:, :, ::-1])
                f_curr[7] = -f_curr[7]
                f_prev[7] = -f_prev[7]
                if raw_curr is not None:
                    raw_curr = np.ascontiguousarray(raw_curr[:, :, ::-1])
                if raw_prev is not None:
                    raw_prev = np.ascontiguousarray(raw_prev[:, :, ::-1])
                gt = np.ascontiguousarray(gt[:, :, ::-1])
                gt_prev = np.ascontiguousarray(gt_prev[:, :, ::-1])
                svgf = np.ascontiguousarray(svgf[:, :, ::-1])
        else:
            f_curr = sample["curr"]
            f_prev = sample["prev"]
            raw_curr = sample["curr_raw"]
            raw_prev = sample["prev_raw"]
            gt = sample["gt"]
            gt_prev = sample["prev_gt"]
            svgf = sample["svgf"]
            exp_scale = 1.0
            synth_cold = False

        x16, gi_in, spec_in, r_gi, r_sp, z, n, rough, p_gi, p_sp, h_norm = unpack_sample(
            f_curr, raw_curr, exp_scale, synthesize_cold=synth_cold)
        x16_p, gi_p, spec_p, r_gi_p, r_sp_p, z_p, n_p, rough_p, p_gi_p, p_sp_p, h_norm_p = unpack_sample(
            f_prev, raw_prev, exp_scale, synthesize_cold=False)

        gt_f = np.nan_to_num(gt.astype(np.float32, copy=True), copy=False, nan=0.0, posinf=64.0, neginf=-32.0)
        gt_p_f = np.nan_to_num(gt_prev.astype(np.float32, copy=True), copy=False, nan=0.0, posinf=64.0, neginf=-32.0)
        svgf_f = np.nan_to_num(svgf.astype(np.float32, copy=True), copy=False, nan=0.0, posinf=64.0, neginf=-32.0)
        gt_gi = np.clip(gt_f[0:3], 0.0, 64.0) * exp_scale
        gt_spec = np.clip(gt_f[3:6], -32.0, 64.0) * exp_scale
        gt_gi_p = np.clip(gt_p_f[0:3], 0.0, 64.0) * exp_scale
        gt_spec_p = np.clip(gt_p_f[3:6], -32.0, 64.0) * exp_scale
        svgf_gi = np.clip(svgf_f[0:3], 0.0, 64.0) * exp_scale
        svgf_spec = np.clip(svgf_f[3:6], -32.0, 64.0) * exp_scale

        return {
            "x16": torch.from_numpy(x16),
            "gi_in": torch.from_numpy(gi_in),
            "spec_in": torch.from_numpy(spec_in),
            "raw_gi": torch.from_numpy(r_gi),
            "raw_spec": torch.from_numpy(r_sp),
            "z": torch.from_numpy(z),
            "n": torch.from_numpy(n),
            "rough": torch.from_numpy(rough),
            "p_gi": torch.from_numpy(p_gi),
            "p_spec": torch.from_numpy(p_sp),
            "hist_norm": torch.from_numpy(h_norm),
            "x16_prev": torch.from_numpy(x16_p),
            "gi_prev": torch.from_numpy(gi_p),
            "spec_prev": torch.from_numpy(spec_p),
            "raw_gi_prev": torch.from_numpy(r_gi_p),
            "raw_spec_prev": torch.from_numpy(r_sp_p),
            "z_prev": torch.from_numpy(z_p),
            "n_prev": torch.from_numpy(n_p),
            "rough_prev": torch.from_numpy(rough_p),
            "p_gi_prev": torch.from_numpy(p_gi_p),
            "p_spec_prev": torch.from_numpy(p_sp_p),
            "hist_norm_prev": torch.from_numpy(h_norm_p),
            "gt_gi": torch.from_numpy(gt_gi),
            "gt_spec": torch.from_numpy(gt_spec),
            "gt_gi_prev": torch.from_numpy(gt_gi_p),
            "gt_spec_prev": torch.from_numpy(gt_spec_p),
            "svgf_gi": torch.from_numpy(svgf_gi),
            "svgf_spec": torch.from_numpy(svgf_spec),
            "proj_y": torch.tensor(sample["proj_y"], dtype=torch.float32),
            "frame_h": torch.tensor(sample["frame_h"], dtype=torch.float32),
            "family": sample["family"],
        }
