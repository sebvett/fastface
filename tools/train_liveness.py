#!/usr/bin/env python3
"""Train and export a compact temporal + cross-spectral liveness model (FastFacePAD).

Expected dataset layout (produced by `fastface record`):
    data/<label>/<clip_id>/
        meta.json
        <ir/rgb frame files>  (.npy, .raw uint8, .pgm, or .ppm)

where `<label>` is one of: live, print, screen, replay.
Binary training target: live -> 1, {print, screen, replay} -> 0.

`meta.json` may be either a JSON list of frame dicts or a dict with a `"frames"` key:
    [
      {
        "ts_ms": 0.0,
        "has_rgb": true,
        "ir_file": "0000_ir.raw",
        "rgb_file": "0000_rgb.raw",
        "bbox": [x, y, w, h],
        "kps": [[x0, y0], ...]
      },
      ...
    ]

Model contract:
    Input:  clip   [B, 8, 2, 64, 64] float32 in [0, 1]  (channel 0 = IR gray, channel 1 = RGB Y)
    Output: logits [B, 2]            float32            ([spoof, live])
"""

from __future__ import annotations

import argparse
import json
import math
import os
import random
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Tuple

try:
    import numpy as np
except ImportError:  # pragma: no cover - optional in environments without numpy
    np = None  # type: ignore[assignment]

try:
    import torch
    import torch.nn as nn
    import torch.nn.functional as F
    from torch.utils.data import DataLoader, Dataset
except ImportError:  # pragma: no cover - optional in environments without torch
    torch = None  # type: ignore[assignment]
    nn = None  # type: ignore[assignment]
    F = None  # type: ignore[assignment]
    DataLoader = object  # type: ignore[assignment,misc]
    Dataset = object  # type: ignore[assignment,misc]

LABELS = ("live", "print", "screen", "replay")
LABEL_TO_TARGET = {
    "live": 1,
    "print": 0,
    "screen": 0,
    "replay": 0,
}

CLIP_LEN = 8
IMG_SIZE = 64
IN_CHANNELS = 2
NUM_CLASSES = 2


# ---------------------------------------------------------------------------
# Lightweight image/frame loaders (.npy, .raw uint8, .pgm, .ppm)
# ---------------------------------------------------------------------------

def _read_pnm(path: Path) -> "np.ndarray":
    """Read binary PGM (P5) or PPM (P6) into a uint8 numpy array."""
    data = path.read_bytes()
    idx = 0
    n = len(data)
    tokens: List[bytes] = []

    while len(tokens) < 4:
        while idx < n and data[idx] in b" \t\r\n":
            idx += 1
        if idx < n and data[idx : idx + 1] == b"#":
            while idx < n and data[idx] not in b"\r\n":
                idx += 1
            continue
        start = idx
        while idx < n and data[idx] not in b" \t\r\n#":
            idx += 1
        if start == idx:
            raise ValueError(f"Malformed PNM header in {path}")
        tokens.append(data[start:idx])

    magic = tokens[0]
    w, h, maxval = int(tokens[1]), int(tokens[2]), int(tokens[3])
    if maxval != 255:
        raise ValueError(f"Unsupported PNM maxval={maxval} in {path}")
    # Skip single whitespace delimiter after header.
    if idx < n and data[idx] in b" \t\r\n":
        idx += 1
    payload = np.frombuffer(data, dtype=np.uint8, offset=idx)
    if magic == b"P5":
        if payload.size < w * h:
            raise ValueError(f"Truncated PGM {path}")
        return payload[: w * h].reshape(h, w).copy()
    if magic == b"P6":
        if payload.size < w * h * 3:
            raise ValueError(f"Truncated PPM {path}")
        return payload[: w * h * 3].reshape(h, w, 3).copy()
    raise ValueError(f"Unsupported PNM magic {magic!r} in {path}")


def _to_luma_2d(arr: "np.ndarray", path: Path) -> "np.ndarray":
    """Convert 2D gray or 3D RGB/BGR/YUYV crop array to 2D float32 in [0, 1]."""
    arr = np.asarray(arr)
    if arr.ndim == 2:
        gray = arr
    elif arr.ndim == 3 and arr.shape[2] == 1:
        gray = arr[:, :, 0]
    elif arr.ndim == 3 and arr.shape[2] == 2:
        # Packed YUYV -> Y channel.
        gray = arr[:, :, 0]
    elif arr.ndim == 3 and arr.shape[2] >= 3:
        # RGB/BGR approximation (Rec.601 luma).
        f = arr[:, :, :3].astype(np.float32)
        gray = 0.299 * f[:, :, 0] + 0.587 * f[:, :, 1] + 0.114 * f[:, :, 2]
    else:
        raise ValueError(f"Unexpected array shape {arr.shape} in {path}")

    gray = gray.astype(np.float32)
    if gray.max(initial=0.0) > 1.5:
        gray /= 255.0
    return np.clip(gray, 0.0, 1.0)


def _resize_bilinear(img: "np.ndarray", size: int) -> "np.ndarray":
    """Pure-numpy bilinear resize for a 2D float32 array to (size, size)."""
    h, w = img.shape
    if h == size and w == size:
        return img
    ys = np.linspace(0.0, max(h - 1, 0), size, dtype=np.float32)
    xs = np.linspace(0.0, max(w - 1, 0), size, dtype=np.float32)
    y0 = np.floor(ys).astype(np.int32)
    x0 = np.floor(xs).astype(np.int32)
    y1 = np.minimum(y0 + 1, h - 1)
    x1 = np.minimum(x0 + 1, w - 1)
    wy = (ys - y0)[:, None]
    wx = (xs - x0)[None, :]
    top = (1.0 - wx) * img[y0[:, None], x0[None, :]] + wx * img[y0[:, None], x1[None, :]]
    bot = (1.0 - wx) * img[y1[:, None], x0[None, :]] + wx * img[y1[:, None], x1[None, :]]
    return ((1.0 - wy) * top + wy * bot).astype(np.float32)


def load_frame_gray(path: Path, target_size: int = IMG_SIZE, is_rgb: bool = False) -> "np.ndarray":
    """Load a 64x64 or 112x112 crop (.npy, .raw uint8, .pgm, .ppm) as [H, W] float32 in [0, 1]."""
    suffix = path.suffix.lower()
    if suffix == ".npy":
        arr = np.load(str(path))
    elif suffix in (".pgm", ".ppm"):
        arr = _read_pnm(path)
    elif suffix == ".raw":
        raw = np.fromfile(str(path), dtype=np.uint8)
        n = raw.size
        if n == 64 * 64:
            arr = raw.reshape(64, 64)
        elif n == 112 * 112:
            arr = raw.reshape(112, 112)
        elif n == 64 * 64 * 2:
            arr = raw.reshape(64, 64, 2)
        elif n == 112 * 112 * 2:
            arr = raw.reshape(112, 112, 2)
        elif n == 64 * 64 * 3:
            arr = raw.reshape(64, 64, 3)
        elif n == 112 * 112 * 3:
            arr = raw.reshape(112, 112, 3)
        else:
            side = int(round(math.sqrt(n)))
            if side * side == n:
                arr = raw.reshape(side, side)
            elif is_rgb and n % 3 == 0:
                side = int(round(math.sqrt(n // 3)))
                if side * side * 3 == n:
                    arr = raw.reshape(side, side, 3)
                else:
                    raise ValueError(f"Cannot infer shape of raw RGB file {path} ({n} bytes)")
            else:
                raise ValueError(f"Cannot infer shape of raw file {path} ({n} bytes)")
    else:
        raise ValueError(f"Unsupported frame format: {path}")

    gray = _to_luma_2d(arr, path)
    return _resize_bilinear(gray, target_size)


# ---------------------------------------------------------------------------
# Dataset discovery & clip sampling
# ---------------------------------------------------------------------------

@dataclass
class ClipRecord:
    clip_dir: Path
    label_name: str
    target: int
    frames: List[Dict]


def discover_clips(data_dir: Path) -> List[ClipRecord]:
    """Scan `data/<label>/<clip_id>/meta.json` and return valid clip records."""
    records: List[ClipRecord] = []
    for label in LABELS:
        label_dir = data_dir / label
        if not label_dir.is_dir():
            continue
        target = LABEL_TO_TARGET[label]
        for clip_dir in sorted(label_dir.iterdir()):
            if not clip_dir.is_dir():
                continue
            meta_path = clip_dir / "meta.json"
            if not meta_path.is_file():
                continue
            with meta_path.open("r", encoding="utf-8") as f:
                meta = json.load(f)
            frames = meta.get("frames", []) if isinstance(meta, dict) else meta
            if not isinstance(frames, list) or len(frames) == 0:
                continue
            records.append(
                ClipRecord(
                    clip_dir=clip_dir,
                    label_name=label,
                    target=target,
                    frames=frames,
                )
            )
    return records


def _sample_indices(num_frames: int, clip_len: int, train: bool, rng: random.Random) -> List[int]:
    """Select `clip_len` frame indices with optional temporal jitter."""
    if num_frames <= 0:
        raise ValueError("Clip has no frames")
    if num_frames == 1:
        return [0] * clip_len

    if train:
        # Random stride (1 or 2 when long enough) and start offset.
        max_stride = 2 if num_frames >= clip_len * 2 else 1
        stride = rng.randint(1, max_stride)
        span = (clip_len - 1) * stride + 1
        if num_frames >= span:
            start = rng.randint(0, num_frames - span)
            idxs = [start + i * stride for i in range(clip_len)]
        else:
            idxs = [min(num_frames - 1, int(round(i * (num_frames - 1) / (clip_len - 1)))) for i in range(clip_len)]
            # Mild per-frame index jitter.
            idxs = [min(num_frames - 1, max(0, idx + rng.randint(-1, 1))) for idx in idxs]
        # Occasional duplicate frame to mimic brief stall / frame drop.
        if rng.random() < 0.25:
            pos = rng.randint(1, clip_len - 1)
            idxs[pos] = idxs[pos - 1]
        return idxs

    # Deterministic evenly spaced sampling for eval.
    return [min(num_frames - 1, int(round(i * (num_frames - 1) / (clip_len - 1)))) for i in range(clip_len)]


class FastFaceClipDataset(Dataset):
    """Loads [T, 2, H, W] clips of aligned [IR_gray, RGB_Y] face crops."""

    def __init__(
        self,
        records: Sequence[ClipRecord],
        clip_len: int = CLIP_LEN,
        img_size: int = IMG_SIZE,
        train: bool = True,
        rgb_dropout: float = 0.35,
        seed: int = 42,
    ) -> None:
        self.records = list(records)
        self.clip_len = clip_len
        self.img_size = img_size
        self.train = train
        self.rgb_dropout = rgb_dropout
        self.rng = random.Random(seed)

    def __len__(self) -> int:
        return len(self.records)

    def _augment_clip(self, clip: "np.ndarray") -> "np.ndarray":
        # Consistent horizontal flip across the entire clip.
        if self.rng.random() < 0.5:
            clip = clip[:, :, :, ::-1].copy()

        # Random brightness & gamma jitter independently per modality.
        for c in range(clip.shape[1]):
            if c == 1 and clip[:, c].max(initial=0.0) <= 0.0:
                continue
            gamma = self.rng.uniform(0.75, 1.30)
            gain = self.rng.uniform(0.80, 1.20)
            bias = self.rng.uniform(-0.08, 0.08)
            ch = np.power(np.clip(clip[:, c], 1e-6, 1.0), gamma) * gain + bias
            clip[:, c] = np.clip(ch, 0.0, 1.0)

        # Random RGB dropout to train graceful dark IR-only fallback.
        if self.rng.random() < self.rgb_dropout:
            clip[:, 1, :, :] = 0.0

        return clip

    def __getitem__(self, index: int):
        rec = self.records[index]
        idxs = _sample_indices(len(rec.frames), self.clip_len, self.train, self.rng)
        clip = np.zeros((self.clip_len, IN_CHANNELS, self.img_size, self.img_size), dtype=np.float32)

        for t, fi in enumerate(idxs):
            meta = rec.frames[fi]
            ir_rel = meta.get("ir_file")
            if ir_rel:
                ir_path = rec.clip_dir / ir_rel
                if ir_path.is_file():
                    clip[t, 0] = load_frame_gray(ir_path, self.img_size, is_rgb=False)

            has_rgb = bool(meta.get("has_rgb", False))
            rgb_rel = meta.get("rgb_file")
            if has_rgb and rgb_rel:
                rgb_path = rec.clip_dir / rgb_rel
                if rgb_path.is_file():
                    clip[t, 1] = load_frame_gray(rgb_path, self.img_size, is_rgb=True)

        if self.train:
            clip = self._augment_clip(clip)

        return torch.from_numpy(clip), torch.tensor(rec.target, dtype=torch.long)


# ---------------------------------------------------------------------------
# Compact model architecture (< 500 KB FP32 ONNX)
# ---------------------------------------------------------------------------

if nn is not None:

    class DWSepConv(nn.Module):
        """Depthwise-separable 3x3 conv + BatchNorm + ReLU6."""

        def __init__(self, in_ch: int, out_ch: int, stride: int = 1) -> None:
            super().__init__()
            self.dw = nn.Conv2d(
                in_ch, in_ch, kernel_size=3, stride=stride, padding=1, groups=in_ch, bias=False
            )
            self.dw_bn = nn.BatchNorm2d(in_ch)
            self.pw = nn.Conv2d(in_ch, out_ch, kernel_size=1, stride=1, padding=0, bias=False)
            self.pw_bn = nn.BatchNorm2d(out_ch)
            self.act = nn.ReLU6(inplace=True)

        def forward(self, x: "torch.Tensor") -> "torch.Tensor":
            x = self.act(self.dw_bn(self.dw(x)))
            x = self.act(self.pw_bn(self.pw(x)))
            return x


    class FastFacePAD(nn.Module):
        """Compact depthwise-separable CNN + 1-layer GRU cross-spectral PAD model.

        Input:  [B, T, 2, 64, 64] ([IR_gray, RGB_Y])
        Output: [B, 2]            ([spoof, live] logits)
        """

        def __init__(
            self,
            in_ch: int = IN_CHANNELS,
            emb_dim: int = 128,
            hidden_dim: int = 64,
            num_classes: int = NUM_CLASSES,
        ) -> None:
            super().__init__()
            self.in_ch = in_ch
            self.emb_dim = emb_dim
            self.hidden_dim = hidden_dim

            self.encoder = nn.Sequential(
                nn.Conv2d(in_ch, 16, kernel_size=3, stride=2, padding=1, bias=False),  # 32x32
                nn.BatchNorm2d(16),
                nn.ReLU6(inplace=True),
                DWSepConv(16, 32, stride=2),      # 16x16
                DWSepConv(32, 32, stride=1),      # 16x16
                DWSepConv(32, 64, stride=2),      # 8x8
                DWSepConv(64, 64, stride=1),      # 8x8
                DWSepConv(64, emb_dim, stride=2), # 4x4
                nn.AdaptiveAvgPool2d(1),
            )
            self.gru = nn.GRU(
                input_size=emb_dim,
                hidden_size=hidden_dim,
                num_layers=1,
                batch_first=True,
            )
            self.head = nn.Linear(hidden_dim, num_classes)

        def forward(self, clip: "torch.Tensor") -> "torch.Tensor":
            b, t, c, h, w = clip.shape
            x = clip.reshape(b * t, c, h, w)
            feat = self.encoder(x).reshape(b, t, self.emb_dim)
            seq_out, _ = self.gru(feat)
            last = seq_out[:, -1, :]
            return self.head(last)


def count_parameters(model: "nn.Module") -> int:
    return sum(p.numel() for p in model.parameters())


def estimate_macs_and_flops(
    model: "FastFacePAD",
    clip_len: int = CLIP_LEN,
    img_size: int = IMG_SIZE,
) -> Tuple[int, int]:
    """Estimate total MACs and FLOPs (2 * MACs) for a single [1, T, C, H, W] clip."""
    macs = 0
    h = w = img_size

    def conv2d_macs(layer: "nn.Conv2d", in_h: int, in_w: int) -> Tuple[int, int, int]:
        out_h = (in_h + 2 * layer.padding[0] - layer.dilation[0] * (layer.kernel_size[0] - 1) - 1) // layer.stride[0] + 1
        out_w = (in_w + 2 * layer.padding[1] - layer.dilation[1] * (layer.kernel_size[1] - 1) - 1) // layer.stride[1] + 1
        k_ops = (layer.in_channels // layer.groups) * layer.kernel_size[0] * layer.kernel_size[1]
        return out_h * out_w * layer.out_channels * k_ops, out_h, out_w

    for mod in model.encoder:
        if isinstance(mod, nn.Conv2d):
            m, h, w = conv2d_macs(mod, h, w)
            macs += m
        elif isinstance(mod, DWSepConv):
            m1, h, w = conv2d_macs(mod.dw, h, w)
            m2, h, w = conv2d_macs(mod.pw, h, w)
            macs += m1 + m2

    # Scale per-frame CNN MACs across T frames.
    macs *= clip_len

    # 1-layer GRU: 3 gates * (input*hidden + hidden*hidden) per timestep.
    gru_macs = clip_len * 3 * (model.emb_dim * model.hidden_dim + model.hidden_dim * model.hidden_dim)
    head_macs = model.hidden_dim * model.head.out_features
    macs += gru_macs + head_macs
    return macs, 2 * macs


def export_onnx(
    model: "FastFacePAD",
    onnx_path: Path,
    clip_len: int = CLIP_LEN,
    img_size: int = IMG_SIZE,
    opset: int = 17,
) -> int:
    """Export model to ONNX (opset 17, dynamic batch) and return file size in bytes."""
    model.eval()
    onnx_path.parent.mkdir(parents=True, exist_ok=True)
    dummy = torch.zeros(1, clip_len, IN_CHANNELS, img_size, img_size, dtype=torch.float32)
    cpu_model = model.to("cpu")
    torch.onnx.export(
        cpu_model,
        dummy,
        str(onnx_path),
        input_names=["clip"],
        output_names=["logits"],
        dynamic_axes={"clip": {0: "batch"}, "logits": {0: "batch"}},
        opset_version=opset,
        do_constant_folding=True,
    )
    return onnx_path.stat().st_size


# ---------------------------------------------------------------------------
# Training & synthetic smoke test
# ---------------------------------------------------------------------------

def report_model_stats(model: "FastFacePAD", onnx_path: Optional[Path] = None) -> None:
    params = count_parameters(model)
    macs, flops = estimate_macs_and_flops(model)
    print(f"Model: FastFacePAD")
    print(f"  Parameters : {params:,}")
    print(f"  Est. MACs  : {macs / 1e6:.2f} M / clip ({CLIP_LEN}x{IN_CHANNELS}x{IMG_SIZE}x{IMG_SIZE})")
    print(f"  Est. FLOPs : {flops / 1e6:.2f} M / clip")
    if onnx_path is not None and onnx_path.is_file():
        size_b = onnx_path.stat().st_size
        print(f"  ONNX size  : {size_b / 1024.0:.1f} KB ({size_b:,} bytes) -> {onnx_path}")
        if size_b >= 500 * 1024:
            print("  WARNING: ONNX size exceeds 500 KB budget!", file=sys.stderr)


def run_synthetic_smoke(output_path: Optional[Path], opset: int = 17) -> int:
    """Create a tiny in-memory synthetic dataset, run 1 train step, and verify ONNX export."""
    if torch is None:
        print("SKIP: torch is not installed in this environment; synthetic smoke skipped.")
        return 0

    torch.manual_seed(0)
    model = FastFacePAD()
    model.train()

    opt = torch.optim.AdamW(model.parameters(), lr=1e-3, weight_decay=1e-4)
    criterion = nn.CrossEntropyLoss()

    # Tiny batch: 2 live (with RGB) + 2 spoof (one dark IR-only).
    x = torch.rand(4, CLIP_LEN, IN_CHANNELS, IMG_SIZE, IMG_SIZE, dtype=torch.float32)
    x[3, :, 1, :, :] = 0.0  # dark IR-only sample
    y = torch.tensor([1, 1, 0, 0], dtype=torch.long)

    opt.zero_grad()
    logits = model(x)
    assert logits.shape == (4, NUM_CLASSES), f"Unexpected logits shape: {logits.shape}"
    loss = criterion(logits, y)
    loss.backward()
    opt.step()

    print(f"Smoke train step OK: logits={tuple(logits.shape)} loss={loss.item():.4f}")

    def _do_export(target: Path) -> None:
        try:
            export_onnx(model, target, opset=opset)
        except Exception as exc:  # e.g. missing `onnx` package
            print(f"SKIP: ONNX export unavailable ({type(exc).__name__}: {exc})")
            report_model_stats(model, onnx_path=None)
            return
        report_model_stats(model, onnx_path=target)

    if output_path is not None:
        _do_export(output_path)
    else:
        with tempfile.TemporaryDirectory() as tmp:
            _do_export(Path(tmp) / "fastface_pad_smoke.onnx")
    return 0


def evaluate(
    model: "FastFacePAD",
    loader: "DataLoader",
    device: "torch.device",
) -> Tuple[float, float]:
    model.eval()
    total_loss = 0.0
    correct = 0
    total = 0
    with torch.no_grad():
        for clips, targets in loader:
            clips = clips.to(device)
            targets = targets.to(device)
            logits = model(clips)
            loss = F.cross_entropy(logits, targets)
            total_loss += loss.item() * targets.size(0)
            preds = logits.argmax(dim=1)
            correct += int((preds == targets).sum().item())
            total += int(targets.size(0))
    if total == 0:
        return 0.0, 0.0
    return total_loss / total, correct / total


def split_records(
    records: Sequence[ClipRecord], val_ratio: float, seed: int
) -> Tuple[List[ClipRecord], List[ClipRecord]]:
    rng = random.Random(seed)
    items = list(records)
    rng.shuffle(items)
    if len(items) < 2 or val_ratio <= 0.0:
        return items, items
    n_val = max(1, int(round(len(items) * val_ratio)))
    n_val = min(n_val, len(items) - 1)
    return items[n_val:], items[:n_val]


def parse_args(argv: Optional[Sequence[str]] = None) -> argparse.Namespace:
    p = argparse.ArgumentParser(
        description="Train and export FastFacePAD (compact cross-spectral temporal liveness ONNX)."
    )
    p.add_argument("--data", type=Path, default=Path("data"), help="Dataset root directory.")
    p.add_argument("--out", type=Path, default=Path("models/fastface_pad.onnx"), help="Output ONNX path.")
    p.add_argument("--ckpt", type=Path, default=Path("models/fastface_pad_best.pt"), help="Best checkpoint path.")
    p.add_argument("--epochs", type=int, default=30, help="Number of training epochs.")
    p.add_argument("--batch-size", type=int, default=16, help="Mini-batch size.")
    p.add_argument("--lr", type=float, default=1e-3, help="Peak learning rate.")
    p.add_argument("--weight-decay", type=float, default=1e-4, help="AdamW weight decay.")
    p.add_argument("--val-ratio", type=float, default=0.2, help="Validation split fraction.")
    p.add_argument("--rgb-dropout", type=float, default=0.35, help="Probability of zeroing RGB_Y channel.")
    p.add_argument("--workers", type=int, default=2, help="DataLoader worker processes.")
    p.add_argument("--opset", type=int, default=17, help="ONNX opset version.")
    p.add_argument("--seed", type=int, default=42, help="Random seed.")
    p.add_argument("--device", type=str, default="auto", help="Device: auto, cpu, or cuda.")
    p.add_argument(
        "--synthetic-smoke",
        action="store_true",
        help="Run a 1-step in-memory synthetic training + ONNX export check and exit.",
    )
    return p.parse_args(argv)


def main(argv: Optional[Sequence[str]] = None) -> int:
    args = parse_args(argv)

    if args.synthetic_smoke:
        return run_synthetic_smoke(output_path=None, opset=args.opset)

    if torch is None or np is None:
        print(
            "ERROR: PyTorch and NumPy are required for training. "
            "Install them (e.g. `pip install torch numpy onnx`) or run with --synthetic-smoke.",
            file=sys.stderr,
        )
        return 1

    random.seed(args.seed)
    np.random.seed(args.seed)
    torch.manual_seed(args.seed)

    if args.device == "auto":
        device = torch.device("cuda" if torch.cuda.is_available() else "cpu")
    else:
        device = torch.device(args.device)

    records = discover_clips(args.data)
    if not records:
        print(f"ERROR: No valid clips found under {args.data}/<label>/<clip_id>/meta.json", file=sys.stderr)
        return 1

    train_recs, val_recs = split_records(records, args.val_ratio, args.seed)
    print(f"Found {len(records)} clips ({len(train_recs)} train / {len(val_recs)} val) on {device}")

    train_ds = FastFaceClipDataset(
        train_recs, train=True, rgb_dropout=args.rgb_dropout, seed=args.seed
    )
    val_ds = FastFaceClipDataset(val_recs, train=False, rgb_dropout=0.0, seed=args.seed + 1)

    train_loader = DataLoader(
        train_ds,
        batch_size=args.batch_size,
        shuffle=True,
        num_workers=args.workers,
        pin_memory=(device.type == "cuda"),
    )
    val_loader = DataLoader(
        val_ds,
        batch_size=args.batch_size,
        shuffle=False,
        num_workers=args.workers,
        pin_memory=(device.type == "cuda"),
    )

    model = FastFacePAD().to(device)
    optimizer = torch.optim.AdamW(model.parameters(), lr=args.lr, weight_decay=args.weight_decay)
    scheduler = torch.optim.lr_scheduler.CosineAnnealingLR(optimizer, T_max=max(args.epochs, 1))

    best_val_loss = float("inf")
    args.ckpt.parent.mkdir(parents=True, exist_ok=True)

    for epoch in range(1, args.epochs + 1):
        model.train()
        tr_loss = 0.0
        tr_correct = 0
        tr_total = 0

        for clips, targets in train_loader:
            clips = clips.to(device)
            targets = targets.to(device)
            optimizer.zero_grad()
            logits = model(clips)
            loss = F.cross_entropy(logits, targets)
            loss.backward()
            torch.nn.utils.clip_grad_norm_(model.parameters(), max_norm=2.0)
            optimizer.step()

            tr_loss += loss.item() * targets.size(0)
            tr_correct += int((logits.argmax(dim=1) == targets).sum().item())
            tr_total += int(targets.size(0))

        scheduler.step()
        val_loss, val_acc = evaluate(model, val_loader, device)
        tr_loss /= max(tr_total, 1)
        tr_acc = tr_correct / max(tr_total, 1)

        marker = ""
        if val_loss <= best_val_loss:
            best_val_loss = val_loss
            torch.save(model.state_dict(), str(args.ckpt))
            marker = " *"

        print(
            f"Epoch {epoch:03d}/{args.epochs:03d} | "
            f"train loss={tr_loss:.4f} acc={tr_acc:.3f} | "
            f"val loss={val_loss:.4f} acc={val_acc:.3f}{marker}"
        )

    model.load_state_dict(torch.load(str(args.ckpt), map_location="cpu"))
    export_onnx(model, args.out, opset=args.opset)
    report_model_stats(model, onnx_path=args.out)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
