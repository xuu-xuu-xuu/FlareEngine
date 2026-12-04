"""将 PyTorch 检查点（间接光 FlareRtKpnNet + 可选可见性 FlareVisKpnNet）统一导出为 Flare Engine SENN4 紧凑二进制权重包。"""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import numpy as np
import torch

from model import FlareRtKpnNet
from model_vis import FlareVisKpnNet

MAGIC_V4 = b"SENN4\x00\x00\x00"

IND_TENSORS = (
    ("conv_stem.weight", (24, 16, 2, 2)),
    ("conv_stem.bias",   (1, 24, 1, 1)),
    ("dw1.weight",       (24, 1, 3, 3)),
    ("dw1.bias",         (1, 24, 1, 1)),
    ("pw1.weight",       (24, 24, 1, 1)),
    ("pw1.bias",         (1, 24, 1, 1)),
    ("dw2.weight",       (24, 1, 3, 3)),
    ("dw2.bias",         (1, 24, 1, 1)),
    ("pw2.weight",       (24, 24, 1, 1)),
    ("pw2.bias",         (1, 24, 1, 1)),
    ("dw3.weight",       (24, 1, 3, 3)),
    ("dw3.bias",         (1, 24, 1, 1)),
    ("head.weight",      (28, 24, 1, 1)),
    ("head.bias",        (1, 28, 1, 1)),
)

VIS_TENSORS = (
    ("vis.stem.weight", (16, 8, 2, 2)),
    ("vis.stem.bias",   (1, 16, 1, 1)),
    ("vis.dw1.weight",  (16, 1, 3, 3)),
    ("vis.dw1.bias",    (1, 16, 1, 1)),
    ("vis.pw1.weight",  (16, 16, 1, 1)),
    ("vis.pw1.bias",    (1, 16, 1, 1)),
    ("vis.dw2.weight",  (16, 1, 3, 3)),
    ("vis.dw2.bias",    (1, 16, 1, 1)),
    ("vis.head.weight", (16, 16, 1, 1)),
    ("vis.head.bias",   (1, 16, 1, 1)),
)


def align_up(v: int, a: int) -> int:
    return (v + a - 1) & ~(a - 1)


def append_tensor(payload: bytearray, tensor_meta: list, name: str, arr: np.ndarray, expected_shape: tuple[int, ...]) -> None:
    if arr.ndim == 1:
        arr = arr.reshape(1, arr.shape[0], 1, 1)
    if tuple(arr.shape) != expected_shape:
        raise ValueError(f"Tensor {name} shape mismatch: {arr.shape} vs {expected_shape}")
    if not np.all(np.isfinite(arr)):
        raise ValueError(f"Non-finite values in tensor {name}")
    fp16 = np.ascontiguousarray(arr.astype(np.float16))
    raw_bytes = fp16.tobytes()
    offset = align_up(len(payload), 256)
    if offset > len(payload):
        payload.extend(b"\x00" * (offset - len(payload)))
    payload.extend(raw_bytes)
    tensor_meta.append({
        "name": name,
        "shape": list(expected_shape),
        "dtype": "float16",
        "offset": offset,
        "bytes": len(raw_bytes),
        "sha256": hashlib.sha256(raw_bytes).hexdigest(),
    })


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--ckpt", type=Path, default=None, help="阶段 2 间接光检查点 best.pt（省略且指定 --init-smoke 时导出初始化验证权重）")
    parser.add_argument("--vis-ckpt", type=Path, default=None, help="阶段 1 可见性检查点 best_vis.pt")
    parser.add_argument("--init-smoke", action="store_true", help="导出初始化验证权重包，仅用于纯 HLSL 性能/管线冒烟测试")
    parser.add_argument("--out", type=Path, default=Path("Resources/Lighting/rt-reconstruction.senn"))
    args = parser.parse_args()

    ind_model = FlareRtKpnNet()
    if args.ckpt is not None:
        state = torch.load(args.ckpt, map_location="cpu", weights_only=True)
        sd_ind = state["model"] if "model" in state else state
        ind_model.load_state_dict(sd_ind, strict=True)
    elif not args.init_smoke:
        raise SystemExit("Must pass --ckpt <best.pt> or --init-smoke")
    sd_ind = ind_model.state_dict()

    sd_vis = None
    if args.vis_ckpt is not None:
        vis_model = FlareVisKpnNet()
        vstate = torch.load(args.vis_ckpt, map_location="cpu", weights_only=True)
        sd_vis_raw = vstate["model"] if "model" in vstate else vstate
        vis_model.load_state_dict(sd_vis_raw, strict=True)
        sd_vis = vis_model.state_dict()
    elif args.init_smoke:
        sd_vis = FlareVisKpnNet().state_dict()

    payload = bytearray()
    tensor_meta = []
    for name, expected_shape in IND_TENSORS:
        append_tensor(payload, tensor_meta, name, sd_ind[name].detach().cpu().float().numpy(), expected_shape)

    has_vis = sd_vis is not None
    if has_vis:
        for export_name, expected_shape in VIS_TENSORS:
            local_name = export_name[4:]  # strip "vis."
            append_tensor(payload, tensor_meta, export_name, sd_vis[local_name].detach().cpu().float().numpy(), expected_shape)

    meta = {
        "schema": 4,
        "arch": "flare-rt-reblur-kpn-v4",
        "dtype": "float16",
        "ind_out_channels": 28,
        "vis_out_taps": 9,
        "enable_aniso": True,
        "enable_temp_gate": True,
        "enable_luma_edge": True,
        "has_vis": has_vis,
        "payload_bytes": len(payload),
        "payload_sha256": hashlib.sha256(payload).hexdigest(),
        "tensors": tensor_meta,
    }
    meta_bytes = json.dumps(meta, indent=2).encode("utf-8")

    out_bytes = bytearray(MAGIC_V4)
    out_bytes.extend(struct.pack("<II", len(meta_bytes), len(tensor_meta)))
    out_bytes.extend(meta_bytes)
    pad = align_up(len(out_bytes), 256) - len(out_bytes)
    out_bytes.extend(b"\x00" * pad)
    out_bytes.extend(payload)

    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(out_bytes)

    verify = args.out.read_bytes()
    assert verify[:8] == MAGIC_V4
    jlen, tcnt = struct.unpack_from("<II", verify, 8)
    vmeta = json.loads(verify[16:16 + jlen].decode("utf-8"))
    pstart = align_up(16 + jlen, 256)
    vpayload = verify[pstart:]
    assert tcnt == len(tensor_meta)
    assert len(vpayload) == vmeta["payload_bytes"]
    assert hashlib.sha256(vpayload).hexdigest() == vmeta["payload_sha256"]
    print(f"[NeuralRt] Exported & verified SENN4 {args.out} ({len(verify):,} bytes, tensors={tcnt}, has_vis={has_vis}, sha256={vmeta['payload_sha256'][:16]}...)")


if __name__ == "__main__":
    main()
