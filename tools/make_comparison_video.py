#!/usr/bin/env python3
"""Render a razor-sharp 1280x720@24fps H.264 head-to-head comparison video
between fastface and irlume using real measured data from build/bench_comparison.json.

Pure Python 3 + Pillow + ffmpeg (no numpy, cv2, matplotlib).

Outputs:
  build/fastface_vs_irlume.mp4  (~12.0 s, 288 frames)
  build/comp_race_mid.png       (frame 78, t ≈ 1.58 s — fastface unlocked, irlume still voting)
  build/comp_metrics.png        (frame 250 — full metrics & security card)
"""

from __future__ import annotations

import json
import math
import os
import subprocess
import sys
from pathlib import Path

from PIL import Image, ImageDraw, ImageFilter, ImageFont

# ---------------------------------------------------------------------------
# Paths & constants
# ---------------------------------------------------------------------------
REPO_ROOT = Path(__file__).resolve().parent.parent
BUILD_DIR = REPO_ROOT / "build"
BENCH_PATH = BUILD_DIR / "bench_comparison.json"
CLIP_DIR = REPO_ROOT / "data" / "calibration" / "clip_1797888857"
META_PATH = CLIP_DIR / "meta.json"

WIDTH, HEIGHT = 1280, 720
FPS = 24
SRC_W, SRC_H = 64, 64

INTRO_FRAMES = 40     # frames 0..39    (~1.67 s)
ACT1_START = 40       # frames 40..183  (6.00 s)
ACT1_FRAMES = 144
ACT2_START = 184      # frames 184..287 (~4.33 s)
ACT2_FRAMES = 104
TOTAL_FRAMES = INTRO_FRAMES + ACT1_FRAMES + ACT2_FRAMES  # 288 (12.00 s)

RACE_MAX_S = 4.50     # 1x real-time stopwatch runs 0.00 -> 4.50 s over 108 frames, then holds

KEYFRAME_RACE_MID = 78    # 40 + 38 -> t = 1.58 s
KEYFRAME_METRICS = 250

# Breeze-dark palette
BG = (15, 20, 27)
BAR_BG = (19, 26, 35)
CARD_BG = (26, 34, 45)
WELL_BG = (16, 22, 30)
BORDER = (43, 56, 74)
BORDER_SOFT = (34, 45, 60)
GRID = (35, 47, 63)
TEXT = (237, 242, 247)
MUTED = (139, 155, 176)
DIM = (90, 108, 130)

EMERALD = (52, 211, 153)   # #34d399 — fastface primary / unlocked
CYAN = (56, 189, 248)      # #38bdf8 — accent / secondary
AMBER = (251, 191, 36)     # #fbbf24 — irlume primary
CORAL = (249, 115, 82)     # #f97352 — irlume accent / failure
VIOLET = (129, 140, 248)   # #818cf8 — model disk / TPM
WHITE = (248, 250, 252)

HEADER_H = 64
FOOTER_H = 48
PROGRESS_H = 4


# ---------------------------------------------------------------------------
# Font discovery
# ---------------------------------------------------------------------------
def _fc_match(pattern: str) -> str | None:
    try:
        out = subprocess.check_output(
            ["fc-match", "-f", "%{file}\n", pattern],
            stderr=subprocess.DEVNULL,
            text=True,
        ).strip()
        if out and os.path.isfile(out):
            return out
    except (OSError, subprocess.SubprocessError):
        pass
    return None


def _find_font_file(fc_pattern: str, fallbacks: list[str]) -> str | None:
    p = _fc_match(fc_pattern)
    if p:
        return p
    for fb in fallbacks:
        if os.path.isfile(fb):
            return fb
    return None


class Fonts:
    def __init__(self) -> None:
        self.sans_reg = _find_font_file(
            "Sans:style=Regular",
            [
                "/usr/share/fonts/google-noto/NotoSans-Regular.ttf",
                "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf",
            ],
        )
        self.sans_bold = _find_font_file(
            "Sans:style=Bold",
            [
                "/usr/share/fonts/google-noto/NotoSans-Bold.ttf",
                "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
                "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans-Bold.ttf",
            ],
        )
        self.mono_reg = _find_font_file(
            "Monospace:style=Regular",
            [
                "/usr/share/fonts/google-noto/NotoSansMono-Regular.ttf",
                "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
                "/usr/share/fonts/dejavu-sans-mono-fonts/DejaVuSansMono.ttf",
            ],
        )
        self.mono_bold = _find_font_file(
            "Monospace:style=Bold",
            [
                "/usr/share/fonts/google-noto/NotoSansMono-Bold.ttf",
                "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf",
                "/usr/share/fonts/dejavu-sans-mono-fonts/DejaVuSansMono-Bold.ttf",
            ],
        )
        self._cache: dict[tuple[str, int], ImageFont.FreeTypeFont | ImageFont.ImageFont] = {}

    def get(self, kind: str, size: int) -> ImageFont.FreeTypeFont | ImageFont.ImageFont:
        key = (kind, size)
        if key not in self._cache:
            path = getattr(self, kind, None) or self.sans_reg
            self._cache[key] = ImageFont.truetype(path, size) if path else ImageFont.load_default()
        return self._cache[key]


FONTS = Fonts()


# ---------------------------------------------------------------------------
# Helpers: math, vector arrows, rich text, shapes
# ---------------------------------------------------------------------------
def clamp(v: float, lo: float, hi: float) -> float:
    return lo if v < lo else (hi if v > hi else v)


def lerp(a: float, b: float, t: float) -> float:
    return a + (b - a) * t


def ease_out_cubic(t: float) -> float:
    t = clamp(t, 0.0, 1.0)
    return 1.0 - (1.0 - t) ** 3


def ease_in_out_cubic(t: float) -> float:
    t = clamp(t, 0.0, 1.0)
    return 4.0 * t * t * t if t < 0.5 else 1.0 - ((-2.0 * t + 2.0) ** 3) / 2.0


def _draw_vector_right_arrow(draw: ImageDraw.ImageDraw, x0: float, x1: float, cy: float, color, width: int = 2, head: float = 4.5) -> None:
    draw.line((x0, cy, x1 - head * 0.55, cy), fill=color, width=width)
    draw.polygon([(x1, cy), (x1 - head, cy - head * 0.72), (x1 - head, cy + head * 0.72)], fill=color)


def measure_rich(draw: ImageDraw.ImageDraw, text: str, font, arrow_w: float = 20.0) -> float:
    parts = text.split("→")
    tot = 0.0
    for i, p in enumerate(parts):
        if p:
            tot += draw.textlength(p, font=font)
        if i < len(parts) - 1:
            tot += arrow_w
    return tot


def draw_rich_left(draw: ImageDraw.ImageDraw, lx: float, cy: float, text: str, font, fill, arrow_w: float = 20.0, head: float = 4.5) -> float:
    sample = text.replace("→", "H") or "H"
    bbox = draw.textbbox((0, 0), sample, font=font)
    ty = cy - (bbox[1] + bbox[3]) / 2.0
    x = lx
    parts = text.split("→")
    for i, p in enumerate(parts):
        if p:
            draw.text((x, ty), p, font=font, fill=fill)
            x += draw.textlength(p, font=font)
        if i < len(parts) - 1:
            pad = 4.0
            _draw_vector_right_arrow(draw, x + pad, x + arrow_w - pad, cy + 0.5, fill, width=2, head=head)
            x += arrow_w
    return x - lx


def draw_text_left(draw: ImageDraw.ImageDraw, lx: float, cy: float, text: str, font, fill) -> None:
    if "→" in text:
        draw_rich_left(draw, lx, cy, text, font, fill)
        return
    bbox = draw.textbbox((0, 0), text, font=font)
    draw.text((lx - bbox[0], cy - (bbox[1] + bbox[3]) / 2.0), text, font=font, fill=fill)


def draw_text_centered(draw: ImageDraw.ImageDraw, cx: float, cy: float, text: str, font, fill) -> None:
    if "→" in text:
        tw = measure_rich(draw, text, font)
        draw_rich_left(draw, cx - tw / 2.0, cy, text, font, fill)
        return
    bbox = draw.textbbox((0, 0), text, font=font)
    tw = bbox[2] - bbox[0]
    draw.text((cx - tw / 2.0 - bbox[0], cy - (bbox[1] + bbox[3]) / 2.0), text, font=font, fill=fill)


def draw_text_right(draw: ImageDraw.ImageDraw, rx: float, cy: float, text: str, font, fill) -> None:
    if "→" in text:
        tw = measure_rich(draw, text, font)
        draw_rich_left(draw, rx - tw, cy, text, font, fill)
        return
    bbox = draw.textbbox((0, 0), text, font=font)
    tw = bbox[2] - bbox[0]
    draw.text((rx - tw - bbox[0], cy - (bbox[1] + bbox[3]) / 2.0), text, font=font, fill=fill)


def draw_pill(
    draw: ImageDraw.ImageDraw,
    x: float,
    cy: float,
    text: str,
    font,
    bg_rgba: tuple[int, int, int, int],
    border_rgba: tuple[int, int, int, int],
    text_rgb: tuple[int, int, int],
    dot_rgb: tuple[int, int, int] | None = None,
    pad_x: int = 13,
    height: int = 30,
    align: str = "right",
    border_width: int = 1,
) -> int:
    tw = measure_rich(draw, text, font, arrow_w=18.0)
    dot_sp = 14 if dot_rgb is not None else 0
    pw = int(round(tw + pad_x * 2 + dot_sp))
    y0 = int(round(cy - height / 2.0))
    y1 = y0 + height
    if align == "right":
        x1 = int(round(x))
        x0 = x1 - pw
    elif align == "left":
        x0 = int(round(x))
        x1 = x0 + pw
    else:
        x0 = int(round(x - pw / 2.0))
        x1 = x0 + pw
    draw.rounded_rectangle((x0, y0, x1, y1), radius=height // 2, fill=bg_rgba, outline=border_rgba, width=border_width)
    tx = x0 + pad_x
    if dot_rgb is not None:
        r = 4
        draw.ellipse((tx, cy - r, tx + 2 * r, cy + r), fill=(*dot_rgb, 255))
        tx += dot_sp
    draw_rich_left(draw, tx, cy, text, font, text_rgb, arrow_w=18.0, head=4.2)
    return pw


def draw_checkmark_circle(draw: ImageDraw.ImageDraw, cx: float, cy: float, r: float, fill_rgb, check_rgb) -> None:
    draw.ellipse((cx - r - 5, cy - r - 5, cx + r + 5, cy + r + 5), fill=(*fill_rgb, 42))
    draw.ellipse((cx - r, cy - r, cx + r, cy + r), fill=(*fill_rgb, 255))
    pts = [
        (cx - r * 0.42, cy + r * 0.02),
        (cx - r * 0.12, cy + r * 0.34),
        (cx + r * 0.46, cy - r * 0.32),
    ]
    draw.line(pts, fill=(*check_rgb, 255), width=max(2, int(round(r * 0.22))), joint="curve")


def draw_card(
    canvas: Image.Image,
    x: int,
    y: int,
    w: int,
    h: int,
    radius: int = 16,
    border_color: tuple[int, int, int] = BORDER,
    fill_color: tuple[int, int, int] = CARD_BG,
    alpha: float = 1.0,
    border_width: int = 1,
) -> None:
    ov = Image.new("RGBA", (w + 18, h + 18), (0, 0, 0, 0))
    od = ImageDraw.Draw(ov)
    od.rounded_rectangle((9, 11, 9 + w, 11 + h), radius=radius, fill=(0, 0, 0, int(92 * alpha)))
    ov = ov.filter(ImageFilter.GaussianBlur(7))
    od = ImageDraw.Draw(ov)
    od.rounded_rectangle(
        (9, 7, 9 + w - 1, 7 + h - 1),
        radius=radius,
        fill=(*fill_color, int(244 * alpha)),
        outline=(*border_color, int(255 * alpha)),
        width=border_width,
    )
    canvas.paste(ov, (x - 9, y - 7), ov)


def make_rounded_mask(size: int, radius: int) -> Image.Image:
    ss = 2
    m = Image.new("L", (size * ss, size * ss), 0)
    d = ImageDraw.Draw(m)
    d.rounded_rectangle((0, 0, size * ss - 1, size * ss - 1), radius=radius * ss, fill=255)
    return m.resize((size, size), resample=Image.Resampling.LANCZOS)


def make_background(intro: bool = False) -> Image.Image:
    bg = Image.new("RGB", (WIDTH, HEIGHT), BG)
    glow = Image.new("RGBA", (WIDTH, HEIGHT), (0, 0, 0, 0))
    gd = ImageDraw.Draw(glow)
    if intro:
        gd.ellipse((-80, 120, 620, 660), fill=(52, 211, 153, 20))
        gd.ellipse((660, 120, 1360, 660), fill=(251, 191, 36, 18))
        gd.ellipse((340, -100, 940, 320), fill=(56, 189, 248, 16))
    else:
        gd.ellipse((-100, 80, 580, 680), fill=(52, 211, 153, 16))
        gd.ellipse((700, 80, 1380, 680), fill=(251, 191, 36, 15))
    glow = glow.filter(ImageFilter.GaussianBlur(100))
    return Image.alpha_composite(bg.convert("RGBA"), glow).convert("RGB")


# ---------------------------------------------------------------------------
# Load face frames (frames 0..10 of recorded clip, percentile-stretched)
# ---------------------------------------------------------------------------
def _make_tint_lut(r_fn, g_fn, b_fn) -> list[int]:
    return (
        [int(clamp(round(r_fn(i)), 0, 255)) for i in range(256)]
        + [int(clamp(round(g_fn(i)), 0, 255)) for i in range(256)]
        + [int(clamp(round(b_fn(i)), 0, 255)) for i in range(256)]
    )


LUT_IR_EMERALD = _make_tint_lut(
    lambda v: v * 0.72 + 4,
    lambda v: v * 0.98 + 8,
    lambda v: v * 0.92 + 10,
)
LUT_IR_AMBER = _make_tint_lut(
    lambda v: v * 1.02 + 8,
    lambda v: v * 0.88 + 4,
    lambda v: v * 0.66 + 4,
)


def _stretch_frame(raw: bytes, gamma: float = 0.85) -> Image.Image:
    hist = [0] * 256
    for b in raw:
        hist[b] += 1
    n = len(raw)
    t_lo, t_hi = int(n * 0.02), int(n * 0.985)
    acc = 0
    lo, hi = 0, 255
    got_lo = False
    for i, c in enumerate(hist):
        acc += c
        if not got_lo and acc >= t_lo:
            lo = i
            got_lo = True
        if acc >= t_hi:
            hi = i
            break
    span = max(hi - lo, 28.0)
    lut = [int(clamp(round((clamp((v - lo) / span, 0.0, 1.0) ** gamma) * 255.0), 0, 255)) for v in range(256)]
    return Image.frombytes("L", (SRC_W, SRC_H), raw).point(lut)


def load_clip_faces(vp_size: int) -> tuple[list[Image.Image], list[Image.Image]]:
    meta = json.loads(META_PATH.read_text(encoding="utf-8"))
    ff_faces: list[Image.Image] = []
    ir_faces: list[Image.Image] = []
    for f in meta["frames"][:11]:
        g = _stretch_frame((CLIP_DIR / f["ir_file"]).read_bytes(), gamma=0.84)
        up = g.resize((vp_size, vp_size), resample=Image.Resampling.BICUBIC).convert("RGB")
        ff_faces.append(up.point(LUT_IR_EMERALD))
        ir_faces.append(up.point(LUT_IR_AMBER))
    return ff_faces, ir_faces


# ---------------------------------------------------------------------------
# Chrome: Header & Footer
# ---------------------------------------------------------------------------
def draw_header(canvas: Image.Image, subtitle: str, right_badge: str, right_col, extra_pill: tuple[str, tuple[int, int, int]] | None = None) -> None:
    ov = Image.new("RGBA", (WIDTH, HEADER_H), (0, 0, 0, 0))
    d = ImageDraw.Draw(ov)
    d.rectangle((0, 0, WIDTH, HEADER_H - 1), fill=(*BAR_BG, 246))
    d.line((0, HEADER_H - 1, WIDTH, HEADER_H - 1), fill=(*BORDER_SOFT, 255), width=1)

    cy = HEADER_H // 2
    f_brand = FONTS.get("sans_bold", 23)
    draw_text_left(d, 32, cy - 1, "fastface", f_brand, TEXT)
    bw = d.textlength("fastface", font=f_brand)
    dx = 32 + bw + 10
    d.ellipse((dx - 4, cy - 4, dx + 4, cy + 4), fill=(*CYAN, 255))
    d.line((dx + 18, cy - 11, dx + 18, cy + 11), fill=(*BORDER, 255), width=1)
    draw_text_left(d, dx + 32, cy, subtitle, FONTS.get("sans_reg", 15), MUTED)

    pw = draw_pill(
        d,
        WIDTH - 32,
        cy,
        right_badge,
        FONTS.get("mono_bold", 13),
        bg_rgba=(right_col[0], right_col[1], right_col[2], 32),
        border_rgba=(right_col[0], right_col[1], right_col[2], 165),
        text_rgb=WHITE,
        dot_rgb=right_col,
        pad_x=14,
        height=32,
        align="right",
    )
    if extra_pill is not None:
        et, ec = extra_pill
        draw_pill(
            d,
            WIDTH - 32 - pw - 12,
            cy,
            et,
            FONTS.get("mono_reg", 11),
            bg_rgba=(24, 33, 45, 220),
            border_rgba=(*BORDER, 220),
            text_rgb=ec,
            pad_x=12,
            height=28,
            align="right",
        )
    canvas.paste(ov, (0, 0), ov)


def draw_footer(canvas: Image.Image, global_idx: int, label_left: str, label_right: str) -> None:
    y0 = HEIGHT - FOOTER_H
    ov = Image.new("RGBA", (WIDTH, FOOTER_H), (0, 0, 0, 0))
    d = ImageDraw.Draw(ov)
    d.rectangle((0, 0, WIDTH, FOOTER_H), fill=(*BAR_BG, 246))
    d.line((0, 0, WIDTH, 0), fill=(*BORDER_SOFT, 255), width=1)

    cy = (FOOTER_H - PROGRESS_H) // 2
    draw_text_left(d, 32, cy, label_left, FONTS.get("mono_reg", 12), DIM)
    draw_text_right(d, WIDTH - 32, cy, label_right, FONTS.get("mono_reg", 12), MUTED)

    py0 = FOOTER_H - PROGRESS_H
    d.rectangle((0, py0, WIDTH, FOOTER_H), fill=(26, 35, 48, 255))
    prog_w = int(round((global_idx + 1) / TOTAL_FRAMES * WIDTH))
    s1 = int(round(ACT1_START / TOTAL_FRAMES * WIDTH))
    s2 = int(round(ACT2_START / TOTAL_FRAMES * WIDTH))

    d.rectangle((0, py0, min(prog_w, s1), FOOTER_H), fill=(*CYAN, 255))
    if prog_w > s1:
        d.rectangle((s1, py0, min(prog_w, s2), FOOTER_H), fill=(*EMERALD, 255))
    if prog_w > s2:
        d.rectangle((s2, py0, prog_w, FOOTER_H), fill=(*VIOLET, 255))
    for sx in (s1, s2):
        d.rectangle((sx - 1, py0, sx + 1, FOOTER_H), fill=(*BG, 255))

    canvas.paste(ov, (0, y0), ov)


# ---------------------------------------------------------------------------
# Intro Card (frames 0..39)
# ---------------------------------------------------------------------------
def build_intro_static(bench: dict) -> Image.Image:
    canvas = make_background(intro=True)
    ov = Image.new("RGBA", (WIDTH, HEIGHT), (0, 0, 0, 0))
    d = ImageDraw.Draw(ov)

    draw_pill(
        d,
        WIDTH // 2,
        118,
        "HEAD-TO-HEAD BENCHMARK  •  REAL MEASURED DATA",
        FONTS.get("mono_bold", 11),
        bg_rgba=(56, 189, 248, 24),
        border_rgba=(56, 189, 248, 110),
        text_rgb=CYAN,
        dot_rgb=CYAN,
        pad_x=16,
        height=30,
        align="center",
    )

    # Big Hero: fastface vs irlume
    f_hero = FONTS.get("sans_bold", 68)
    f_vs = FONTS.get("sans_reg", 38)
    w_ff = d.textlength("fastface", font=f_hero)
    w_vs = d.textlength("vs", font=f_vs)
    w_ir = d.textlength("irlume", font=f_hero)
    gap = 28
    tot_w = w_ff + gap + w_vs + gap + w_ir
    hx = WIDTH / 2 - tot_w / 2
    hy = 228

    draw_text_left(d, hx, hy, "fastface", f_hero, EMERALD)
    draw_text_left(d, hx + w_ff + gap, hy + 6, "vs", f_vs, DIM)
    draw_text_left(d, hx + w_ff + gap + w_vs + gap, hy, "irlume", f_hero, AMBER)

    draw_text_centered(
        d,
        WIDTH // 2,
        308,
        "Live Head-to-Head Benchmark",
        FONTS.get("sans_bold", 28),
        WHITE,
    )

    d.line((WIDTH // 2 - 48, 348, WIDTH // 2 + 48, 348), fill=(*BORDER, 255), width=2)

    draw_text_centered(
        d,
        WIDTH // 2,
        388,
        "Same laptop (i7-1370P)  •  Same dual V4L2 camera  •  3 back-to-back warm daemon runs",
        FONTS.get("sans_reg", 19),
        MUTED,
    )

    canvas = Image.alpha_composite(canvas.convert("RGBA"), ov).convert("RGB")

    # 3 clean preview cards
    cards = [
        ("1× RACE", f"{bench['fastface']['mean_ms']:.0f} ms vs {bench['irlume']['mean_ms']:.0f} ms", "Real-time unlock stopwatch", EMERALD),
        ("FOOTPRINT", f"{bench['fastface']['rss_mib']:.0f} MiB vs {bench['irlume']['rss_mib']:.0f} MiB", f"{bench['fastface']['model_mb']:.1f} MB vs {bench['irlume']['model_mb']:.1f} MB models", CYAN),
        ("RELIABILITY", f"{bench['fastface']['successes']}/3 vs {bench['irlume']['successes']}/3", "Fail-closed liveness & TPM 2.0", VIOLET),
    ]
    cw, ch, cgap = 338, 128, 28
    x0 = (WIDTH - (cw * 3 + cgap * 2)) // 2
    y0 = 468
    for idx, (tag, val, sub, col) in enumerate(cards):
        cx = x0 + idx * (cw + cgap)
        draw_card(canvas, cx, y0, cw, ch, radius=14, border_color=BORDER)
        cov = Image.new("RGBA", (cw, ch), (0, 0, 0, 0))
        cd = ImageDraw.Draw(cov)
        cd.rounded_rectangle((22, 0, 82, 3), radius=2, fill=(*col, 230))
        draw_text_left(cd, 22, 28, tag, FONTS.get("mono_bold", 11), col)
        draw_text_left(cd, 22, 64, val, FONTS.get("mono_bold", 20), WHITE)
        draw_text_left(cd, 22, 98, sub, FONTS.get("sans_reg", 13), MUTED)
        canvas.paste(cov, (cx, y0), cov)

    return canvas


def render_intro(intro_static: Image.Image, local_idx: int) -> Image.Image:
    if local_idx < 10:
        a = ease_out_cubic(local_idx / 9.0)
    elif local_idx >= INTRO_FRAMES - 9:
        a = ease_in_out_cubic((INTRO_FRAMES - 1 - local_idx) / 8.0)
    else:
        a = 1.0
    bg_only = Image.new("RGB", (WIDTH, HEIGHT), BG)
    canvas = Image.blend(bg_only, intro_static, a)
    d = ImageDraw.Draw(canvas)
    py0 = HEIGHT - PROGRESS_H
    d.rectangle((0, py0, WIDTH, HEIGHT), fill=(26, 35, 48))
    pw = int(round((local_idx + 1) / TOTAL_FRAMES * WIDTH))
    d.rectangle((0, py0, pw, HEIGHT), fill=CYAN)
    return canvas


# ---------------------------------------------------------------------------
# Act 1 — Live Side-by-Side Unlock Race (frames 40..183)
# ---------------------------------------------------------------------------
def _draw_spinner_arc(vp_size: int, angle_deg: float, color, width: int = 4) -> Image.Image:
    ss = 2
    img = Image.new("RGBA", (vp_size * ss, vp_size * ss), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    pad = 14 * ss
    box = (pad, pad, vp_size * ss - pad, vp_size * ss - pad)
    d.arc(box, start=0, end=360, fill=(*color, 36), width=width * ss)
    d.arc(box, start=angle_deg, end=angle_deg + 108, fill=(*color, 235), width=width * ss)
    d.arc(box, start=angle_deg + 180, end=angle_deg + 224, fill=(*color, 130), width=width * ss)
    return img.resize((vp_size, vp_size), resample=Image.Resampling.LANCZOS)


def render_act1_race(
    base_bg: Image.Image,
    bench: dict,
    ff_faces: list[Image.Image],
    ir_faces: list[Image.Image],
    local_idx: int,
) -> Image.Image:
    canvas = base_bg.copy()

    ff_s = bench["fastface"]["mean_ms"] / 1000.0   # 0.4119 s
    ir_s = bench["irlume"]["mean_ms"] / 1000.0     # 3.7721 s
    speedup = bench["speedup_mean"]                # 9.2

    # True 1x real-time stopwatch (frames 0..108 => 0.00 -> 4.50 s), then hold
    t_race = min(local_idx / float(FPS), RACE_MAX_S)
    ff_done = t_race >= ff_s
    ir_done = t_race >= ir_s
    ff_t_disp = min(t_race, ff_s)
    ir_t_disp = min(t_race, ir_s)

    draw_header(
        canvas,
        "Live Side-by-Side Unlock Race",
        f"STOPWATCH  {t_race:0.2f} s",
        EMERALD if (ff_done and not ir_done) else (CYAN if not ir_done else WHITE),
        extra_pill=("1× REAL TIME  •  MEAN COLD-OPEN", MUTED),
    )

    # Card dimensions
    card_w, card_h = 548, 456
    card_y = 88
    left_x = 68
    right_x = WIDTH - 68 - card_w  # 664
    vp_size = 248
    vp_mask = make_rounded_mask(vp_size, 14)

    face_idx = min(int(t_race * 12) % len(ff_faces), len(ff_faces) - 1)

    # --- LEFT CARD: fastface ---
    draw_card(
        canvas,
        left_x,
        card_y,
        card_w,
        card_h,
        radius=16,
        border_color=EMERALD if ff_done else BORDER,
        fill_color=(21, 36, 36) if ff_done else CARD_BG,
        border_width=2 if ff_done else 1,
    )
    lov = Image.new("RGBA", (card_w, card_h), (0, 0, 0, 0))
    ld = ImageDraw.Draw(lov)

    # Sweeping top light bar -> solid emerald bar on unlock
    if ff_done:
        ld.rounded_rectangle((18, 0, card_w - 18, 5), radius=3, fill=(*EMERALD, 255))
    else:
        bar_w = 140
        pos = int((math.sin(t_race * 11.0) * 0.5 + 0.5) * (card_w - 36 - bar_w)) + 18
        ld.rounded_rectangle((18, 0, card_w - 18, 4), radius=2, fill=(*BORDER_SOFT, 180))
        ld.rounded_rectangle((pos, 0, pos + bar_w, 5), radius=3, fill=(*CYAN, 255))

    # Header row
    ld.ellipse((24, 29, 36, 41), fill=(*EMERALD, 255))
    draw_text_left(ld, 46, 35, "fastface", FONTS.get("sans_bold", 22), WHITE)
    draw_pill(
        ld,
        card_w - 22,
        35,
        "C11 • MobileFaceNet",
        FONTS.get("mono_reg", 11),
        bg_rgba=(52, 211, 153, 24),
        border_rgba=(52, 211, 153, 120),
        text_rgb=EMERALD,
        pad_x=11,
        height=24,
        align="right",
    )
    ld.line((22, 62, card_w - 22, 62), fill=(*BORDER_SOFT, 255), width=1)

    # Face feed
    ff_feed = ff_faces[face_idx].copy()
    if ff_done:
        # Crisp subtle emerald wash behind checkmark overlay
        tint = Image.new("RGB", (vp_size, vp_size), (14, 46, 38))
        ff_feed = Image.blend(ff_feed, tint, 0.34)
    lov.paste(ff_feed, (24, 84), vp_mask)
    ld.rounded_rectangle((24, 84, 24 + vp_size - 1, 84 + vp_size - 1), radius=14, outline=(*(EMERALD if ff_done else CYAN), 220), width=2)

    if ff_done:
        draw_checkmark_circle(ld, 24 + vp_size / 2, 84 + vp_size / 2, 42, EMERALD, (11, 22, 19))
    else:
        spin = _draw_spinner_arc(vp_size, (t_race * 520) % 360, CYAN, width=4)
        lov.alpha_composite(spin, (24, 84))

    # Right status column inside left card
    sx = 294
    if ff_done:
        draw_pill(
            ld, sx, 108, "UNLOCKED", FONTS.get("mono_bold", 12),
            bg_rgba=(52, 211, 153, 46), border_rgba=(52, 211, 153, 200),
            text_rgb=EMERALD, dot_rgb=EMERALD, pad_x=12, height=28, align="left",
        )
        draw_text_left(ld, sx, 166, f"{ff_t_disp:0.2f} s", FONTS.get("mono_bold", 48), EMERALD)
        draw_text_left(ld, sx, 208, "412 ms mean cold-open", FONTS.get("sans_reg", 14), TEXT)

        # Speedup hero pill
        draw_pill(
            ld, sx, 252, f"~{speedup:.1f}× faster", FONTS.get("mono_bold", 14),
            bg_rgba=(56, 189, 248, 34), border_rgba=(56, 189, 248, 175),
            text_rgb=WHITE, dot_rgb=CYAN, pad_x=14, height=34, align="left",
        )
        draw_text_left(ld, sx, 298, "3/3 granted  •  0 failures", FONTS.get("mono_bold", 13), EMERALD)
        draw_text_left(ld, sx, 322, "Runs: 455 / 390 / 390 ms", FONTS.get("mono_reg", 11), MUTED)
    else:
        draw_pill(
            ld, sx, 108, "VERIFYING", FONTS.get("mono_bold", 12),
            bg_rgba=(56, 189, 248, 30), border_rgba=(56, 189, 248, 150),
            text_rgb=CYAN, dot_rgb=CYAN, pad_x=12, height=28, align="left",
        )
        draw_text_left(ld, sx, 166, f"{ff_t_disp:0.2f} s", FONTS.get("mono_bold", 48), WHITE)
        draw_text_left(ld, sx, 208, "Dual V4L2 sync + YuNet", FONTS.get("sans_reg", 14), MUTED)
        draw_text_left(ld, sx, 234, "MobileFaceNet early-exit...", FONTS.get("mono_reg", 12), DIM)

    # Bottom info strip inside left card
    ld.rounded_rectangle((24, card_h - 86, card_w - 24, card_h - 22), radius=10, fill=(14, 21, 29, 210), outline=(*(EMERALD if ff_done else BORDER_SOFT), 120), width=1)
    draw_text_left(ld, 40, card_h - 65, "CAMERA FLOOR  360 ms", FONTS.get("mono_bold", 11), DIM)
    draw_text_left(ld, 40, card_h - 42, "Early-exit at 3–4 frames • cosine 0.63–0.74 • live 0.80–0.96", FONTS.get("mono_reg", 11), TEXT if ff_done else MUTED)

    canvas.paste(lov, (left_x, card_y), lov)

    # --- RIGHT CARD: irlume 0.16.0 ---
    draw_card(
        canvas,
        right_x,
        card_y,
        card_w,
        card_h,
        radius=16,
        border_color=EMERALD if ir_done else AMBER,
        fill_color=(28, 32, 34) if ir_done else CARD_BG,
        border_width=2 if not ir_done else 1,
    )
    rov = Image.new("RGBA", (card_w, card_h), (0, 0, 0, 0))
    rd = ImageDraw.Draw(rov)

    # Top bar: slow amber sweep while grinding -> solid muted green when finally done
    if ir_done:
        rd.rounded_rectangle((18, 0, card_w - 18, 5), radius=3, fill=(*AMBER, 220))
    else:
        bar_w = 120
        pos = int((math.sin(t_race * 3.1) * 0.5 + 0.5) * (card_w - 36 - bar_w)) + 18
        rd.rounded_rectangle((18, 0, card_w - 18, 4), radius=2, fill=(*BORDER_SOFT, 180))
        rd.rounded_rectangle((pos, 0, pos + bar_w, 5), radius=3, fill=(*AMBER, 255))

    rd.ellipse((24, 29, 36, 41), fill=(*AMBER, 255))
    draw_text_left(rd, 46, 35, "irlume 0.16.0", FONTS.get("sans_bold", 22), WHITE)
    draw_pill(
        rd,
        card_w - 22,
        35,
        "Rust • ViT PAD",
        FONTS.get("mono_reg", 11),
        bg_rgba=(251, 191, 36, 24),
        border_rgba=(251, 191, 36, 120),
        text_rgb=AMBER,
        pad_x=11,
        height=24,
        align="right",
    )
    rd.line((22, 62, card_w - 22, 62), fill=(*BORDER_SOFT, 255), width=1)

    ir_feed = ir_faces[face_idx].copy()
    if ir_done:
        tint = Image.new("RGB", (vp_size, vp_size), (46, 38, 16))
        ir_feed = Image.blend(ir_feed, tint, 0.30)
    rov.paste(ir_feed, (24, 84), vp_mask)
    rd.rounded_rectangle((24, 84, 24 + vp_size - 1, 84 + vp_size - 1), radius=14, outline=(*AMBER, 210), width=2)

    if ir_done:
        draw_checkmark_circle(rd, 24 + vp_size / 2, 84 + vp_size / 2, 42, AMBER, (22, 18, 10))
    else:
        # Slow amber ViT-scanning ring
        spin = _draw_spinner_arc(vp_size, (t_race * 135) % 360, AMBER, width=5)
        rov.alpha_composite(spin, (24, 84))
        # Subtle voting sample dots inside bottom of viewport
        dots_n = 5
        active_n = min(dots_n, int((t_race / ir_s) * dots_n) + 1)
        dx0 = 24 + vp_size / 2 - ((dots_n - 1) * 18) / 2
        for k in range(dots_n):
            col = AMBER if k < active_n else (70, 82, 98)
            rd.ellipse((dx0 + k * 18 - 5, 84 + vp_size - 32, dx0 + k * 18 + 5, 84 + vp_size - 22), fill=(*col, 235))

    if ir_done:
        draw_pill(
            rd, sx, 108, "UNLOCKED", FONTS.get("mono_bold", 12),
            bg_rgba=(251, 191, 36, 40), border_rgba=(251, 191, 36, 185),
            text_rgb=AMBER, dot_rgb=AMBER, pad_x=12, height=28, align="left",
        )
        draw_text_left(rd, sx, 166, f"{ir_t_disp:0.2f} s", FONTS.get("mono_bold", 48), AMBER)
        draw_text_left(rd, sx, 208, "3,772 ms mean (2 OK runs)", FONTS.get("sans_reg", 14), TEXT)
        draw_pill(
            rd, sx, 252, f"+{ir_s - ff_s:.2f} s slower", FONTS.get("mono_bold", 14),
            bg_rgba=(249, 115, 82, 32), border_rgba=(249, 115, 82, 165),
            text_rgb=CORAL, dot_rgb=CORAL, pad_x=14, height=34, align="left",
        )
        draw_text_left(rd, sx, 298, "run 1 failed rc=1 • 2/3 ok", FONTS.get("mono_bold", 13), CORAL)
        draw_text_left(rd, sx, 322, "Runs: 4,186 / 3,359 ms", FONTS.get("mono_reg", 11), MUTED)
    else:
        dots = "." * (int(t_race * 3) % 3 + 1)
        draw_pill(
            rd, sx, 108, "VOTING", FONTS.get("mono_bold", 12),
            bg_rgba=(251, 191, 36, 30), border_rgba=(251, 191, 36, 165),
            text_rgb=AMBER, dot_rgb=AMBER, pad_x=12, height=28, align="left",
        )
        draw_text_left(rd, sx, 166, f"{ir_t_disp:0.2f} s", FONTS.get("mono_bold", 48), WHITE)
        draw_text_left(rd, sx, 208, f"5-sample ViT PAD voting{dots}", FONTS.get("sans_reg", 14), AMBER)
        draw_text_left(rd, sx, 236, "24.2 G FLOPs/frame (CPU)", FONTS.get("mono_reg", 12), MUTED)
        # Subtle warning badge about run 1
        draw_pill(
            rd, sx, 294, "run 1 failed rc=1 • 2/3 ok", FONTS.get("mono_reg", 11),
            bg_rgba=(249, 115, 82, 26), border_rgba=(249, 115, 82, 130),
            text_rgb=CORAL, pad_x=11, height=25, align="left",
        )

    rd.rounded_rectangle((24, card_h - 86, card_w - 24, card_h - 22), radius=10, fill=(14, 21, 29, 210), outline=(*BORDER_SOFT, 180), width=1)
    draw_text_left(rd, 40, card_h - 65, "DAEMON FOOTPRINT", FONTS.get("mono_bold", 11), DIM)
    draw_text_left(rd, 40, card_h - 42, "1,171 MiB RSS • 604.1 MB models • ONNX ViT pipeline", FONTS.get("mono_reg", 11), MUTED)

    canvas.paste(rov, (right_x, card_y), rov)

    # --- BOTTOM REAL-TIME RACE TRACK ---
    tx, ty, tw, th = 68, 562, WIDTH - 136, 94
    draw_card(canvas, tx, ty, tw, th, radius=14, border_color=BORDER)
    tov = Image.new("RGBA", (tw, th), (0, 0, 0, 0))
    td = ImageDraw.Draw(tov)

    bar_x0 = 152
    bar_x1 = tw - 102
    bar_span = bar_x1 - bar_x0

    def rx(sec: float) -> float:
        return bar_x0 + clamp(sec / RACE_MAX_S, 0.0, 1.0) * bar_span

    # Grid ticks every 1.0 s + 0.36 s camera floor line
    for s in (0, 1, 2, 3, 4):
        gx = rx(s)
        td.line((gx, 14, gx, th - 20), fill=(*GRID, 255), width=1)
        draw_text_centered(td, gx, th - 11, f"{s:.0f}s", FONTS.get("mono_reg", 10), DIM)

    fx_floor = rx(0.36)
    for yy in range(14, th - 22, 6):
        td.line((fx_floor, yy, fx_floor, min(yy + 3, th - 22)), fill=(*CYAN, 110), width=1)

    # Track 1: fastface
    y1 = 30
    draw_text_left(td, 22, y1, "fastface", FONTS.get("sans_bold", 14), EMERALD)
    td.rounded_rectangle((bar_x0, y1 - 8, bar_x1, y1 + 8), radius=8, fill=(*WELL_BG, 255), outline=(*BORDER_SOFT, 255), width=1)
    ff_end = max(bar_x0 + 10, rx(ff_t_disp))
    td.rounded_rectangle((bar_x0, y1 - 8, ff_end, y1 + 8), radius=8, fill=(*EMERALD, 240))
    if ff_done:
        td.line((rx(ff_s), y1 - 12, rx(ff_s), y1 + 12), fill=(*WHITE, 235), width=2)
    draw_text_right(td, tw - 20, y1, f"{ff_t_disp:0.2f} s" + (" ✓" if False else ""), FONTS.get("mono_bold", 13), EMERALD)

    # Track 2: irlume
    y2 = 60
    draw_text_left(td, 22, y2, "irlume", FONTS.get("sans_bold", 14), AMBER)
    td.rounded_rectangle((bar_x0, y2 - 8, bar_x1, y2 + 8), radius=8, fill=(*WELL_BG, 255), outline=(*BORDER_SOFT, 255), width=1)
    ir_end = max(bar_x0 + 6, rx(ir_t_disp))
    td.rounded_rectangle((bar_x0, y2 - 8, ir_end, y2 + 8), radius=8, fill=(*AMBER, 235))
    if ir_done:
        td.line((rx(ir_s), y2 - 12, rx(ir_s), y2 + 12), fill=(*WHITE, 235), width=2)
    draw_text_right(td, tw - 20, y2, f"{ir_t_disp:0.2f} s", FONTS.get("mono_bold", 13), AMBER if not ir_done else WHITE)

    canvas.paste(tov, (tx, ty), tov)

    draw_footer(
        canvas,
        ACT1_START + local_idx,
        "ACT 1 / 2  •  LIVE UNLOCK RACE  (dashed line = 0.36 s camera hardware floor)",
        "build/bench_comparison.json",
    )
    return canvas


# ---------------------------------------------------------------------------
# Act 2 — Metrics & Security Comparison Card (frames 184..287)
# ---------------------------------------------------------------------------
def render_act2_metrics(base_bg: Image.Image, bench: dict, local_idx: int) -> Image.Image:
    canvas = base_bg.copy()
    anim_t = ease_out_cubic(clamp(local_idx / 28.0, 0.0, 1.0))

    ff = bench["fastface"]
    ir = bench["irlume"]

    draw_header(
        canvas,
        "Metrics & Security Comparison",
        f"fastface  {bench['speedup_mean']:.1f}× faster  •  {bench['ram_ratio']:.1f}× lighter",
        EMERALD,
        extra_pill=("i7-1370P • 3-run mean", MUTED),
    )

    cards_data = [
        {
            "title": "Cold-Open Mean Latency",
            "badge": f"{bench['speedup_mean']:.1f}× faster",
            "badge_col": EMERALD,
            "ff_lbl": f"{ff['mean_ms']:.0f} ms",
            "ir_lbl": f"{ir['mean_ms']:,.0f} ms",
            "ff_frac": ff["mean_ms"] / ir["mean_ms"],
            "ir_frac": 1.0,
            "ff_col": EMERALD,
            "ir_col": AMBER,
            "note": f"360 ms camera hardware floor  •  best: {ff['best_ms']:.0f} ms vs {ir['best_ms']:,.0f} ms",
        },
        {
            "title": "Daemon Peak RAM (RSS)",
            "badge": f"{bench['ram_ratio']:.1f}× lighter",
            "badge_col": CYAN,
            "ff_lbl": f"{ff['rss_mib']:.0f} MiB",
            "ir_lbl": f"{ir['rss_mib']:,.0f} MiB",
            "ff_frac": ff["rss_mib"] / ir["rss_mib"],
            "ir_frac": 1.0,
            "ff_col": CYAN,
            "ir_col": AMBER,
            "note": "Native C11 vs Rust ONNX Runtime / ViT daemon",
        },
        {
            "title": "Total Model Disk Size",
            "badge": f"{ir['model_mb'] / ff['model_mb']:.0f}× smaller",
            "badge_col": VIOLET,
            "ff_lbl": f"{ff['model_mb']:.1f} MB",
            "ir_lbl": f"{ir['model_mb']:.1f} MB",
            "ff_frac": ff["model_mb"] / ir["model_mb"],
            "ir_frac": 1.0,
            "ff_col": VIOLET,
            "ir_col": AMBER,
            "note": f"Compute: {ff['flops_g']:.2f} G vs {ir['flops_g']:.1f} G FLOPs/frame ({ir['flops_g'] / ff['flops_g']:.0f}× less)",
        },
        {
            "title": "Reliability (3-Run Bench)",
            "badge": "3/3 vs 2/3",
            "badge_col": EMERALD,
            "ff_lbl": f"{ff['successes']}/{ff['attempts']}  (100%)",
            "ir_lbl": f"{ir['successes']}/{ir['attempts']}  (run 1 rc=1)",
            "ff_frac": ff["successes"] / ff["attempts"],
            "ir_frac": ir["successes"] / ir["attempts"],
            "ff_col": EMERALD,
            "ir_col": CORAL,
            "note": "Back-to-back warm daemon invocations, identical camera & user",
        },
    ]

    cw, ch = 562, 214
    gap_x, gap_y = 24, 22
    x_start = (WIDTH - (cw * 2 + gap_x)) // 2  # 66
    y_start = 94

    for idx, cd in enumerate(cards_data):
        col = idx % 2
        row = idx // 2
        cx = x_start + col * (cw + gap_x)
        cy = y_start + row * (ch + gap_y)

        draw_card(canvas, cx, cy, cw, ch, radius=16, border_color=BORDER)
        ov = Image.new("RGBA", (cw, ch), (0, 0, 0, 0))
        d = ImageDraw.Draw(ov)

        bc = cd["badge_col"]
        d.rounded_rectangle((24, 0, 92, 3), radius=2, fill=(*bc, 235))
        draw_text_left(d, 24, 30, cd["title"], FONTS.get("sans_bold", 19), WHITE)
        draw_pill(
            d,
            cw - 22,
            30,
            cd["badge"],
            FONTS.get("mono_bold", 12),
            bg_rgba=(bc[0], bc[1], bc[2], 32),
            border_rgba=(bc[0], bc[1], bc[2], 165),
            text_rgb=bc,
            pad_x=12,
            height=26,
            align="right",
        )
        d.line((22, 54, cw - 22, 54), fill=(*BORDER_SOFT, 255), width=1)

        bx0, bx1 = 114, cw - 196
        bspan = bx1 - bx0

        # fastface bar row
        ry1 = 88
        draw_text_left(d, 24, ry1, "fastface", FONTS.get("sans_bold", 14), cd["ff_col"])
        d.rounded_rectangle((bx0, ry1 - 12, bx1, ry1 + 12), radius=8, fill=(*WELL_BG, 255), outline=(*BORDER_SOFT, 255), width=1)
        fw = max(14, int(round(bspan * cd["ff_frac"] * anim_t)))
        d.rounded_rectangle((bx0, ry1 - 12, bx0 + fw, ry1 + 12), radius=8, fill=(*cd["ff_col"], 245))
        draw_text_right(d, cw - 22, ry1, cd["ff_lbl"], FONTS.get("mono_bold", 15), WHITE)

        # irlume bar row
        ry2 = 136
        draw_text_left(d, 24, ry2, "irlume", FONTS.get("sans_bold", 14), cd["ir_col"])
        d.rounded_rectangle((bx0, ry2 - 12, bx1, ry2 + 12), radius=8, fill=(*WELL_BG, 255), outline=(*BORDER_SOFT, 255), width=1)
        iw = max(14, int(round(bspan * cd["ir_frac"] * anim_t)))
        d.rounded_rectangle((bx0, ry2 - 12, bx0 + iw, ry2 + 12), radius=8, fill=(*cd["ir_col"], 220))
        draw_text_right(d, cw - 22, ry2, cd["ir_lbl"], FONTS.get("mono_bold", 14), MUTED)

        # Subtle footnote
        d.line((22, ch - 44, cw - 22, ch - 44), fill=(*BORDER_SOFT, 220), width=1)
        draw_text_left(d, 24, ch - 23, cd["note"], FONTS.get("mono_reg", 11), DIM)

        canvas.paste(ov, (cx, cy), ov)

    # Bottom 4-pill security summary card
    sx, sy, sw, sh = x_start, y_start + ch * 2 + gap_y + 18, cw * 2 + gap_x, 82
    draw_card(canvas, sx, sy, sw, sh, radius=14, border_color=BORDER)
    sov = Image.new("RGBA", (sw, sh), (0, 0, 0, 0))
    sd = ImageDraw.Draw(sov)

    draw_text_centered(sd, sw / 2, 18, "SECURITY & FAIL-CLOSED HARDENING", FONTS.get("mono_bold", 10), DIM)

    sec_pills = [
        ("177/177 impostors rejected (max 0.23 vs 0.72)", EMERALD),
        ("Phone screen: 0 IR face hits", CYAN),
        ("TPM 2.0 sealing (systemd-creds)", VIOLET),
        ("HUD Enter confirm (sudo + pkexec)", AMBER),
    ]
    f_sp = FONTS.get("mono_bold", 11)
    pad_x = 12
    dot_sp = 13
    gap_p = 10
    pws = [int(round(measure_rich(sd, txt, f_sp, 16.0) + pad_x * 2 + dot_sp)) for txt, _ in sec_pills]
    tot_pw = sum(pws) + gap_p * (len(sec_pills) - 1)
    px = (sw - tot_pw) // 2
    for (txt, col), pw in zip(sec_pills, pws):
        draw_pill(
            sd, px, 50, txt, f_sp,
            bg_rgba=(col[0], col[1], col[2], 24),
            border_rgba=(col[0], col[1], col[2], 145),
            text_rgb=WHITE,
            dot_rgb=col,
            pad_x=pad_x,
            height=34,
            align="left",
        )
        px += pw + gap_p

    canvas.paste(sov, (sx, sy), sov)

    # Gentle fade-in over first 12 frames of Act 2
    if local_idx < 12:
        a = ease_out_cubic(local_idx / 11.0)
        canvas = Image.blend(Image.new("RGB", (WIDTH, HEIGHT), BG), canvas, a)

    draw_footer(
        canvas,
        ACT2_START + local_idx,
        "ACT 2 / 2  •  MEASURED BENCHMARK & SECURITY AUDIT",
        "fastface  •  Native C11  •  0 W idle cameras",
    )
    return canvas


# ---------------------------------------------------------------------------
# Video encoder selection
# ---------------------------------------------------------------------------
def pick_video_encoder() -> tuple[list[str], Path]:
    try:
        out = subprocess.check_output(["ffmpeg", "-hide_banner", "-encoders"], stderr=subprocess.DEVNULL, text=True)
    except (OSError, subprocess.SubprocessError):
        out = ""
    if " libx264 " in out:
        return (
            ["-c:v", "libx264", "-preset", "medium", "-crf", "19", "-pix_fmt", "yuv420p", "-movflags", "+faststart"],
            BUILD_DIR / "fastface_vs_irlume.mp4",
        )
    if " libopenh264 " in out:
        return (
            ["-c:v", "libopenh264", "-b:v", "3500k", "-pix_fmt", "yuv420p", "-movflags", "+faststart"],
            BUILD_DIR / "fastface_vs_irlume.mp4",
        )
    return (
        ["-c:v", "mpeg4", "-q:v", "3", "-pix_fmt", "yuv420p", "-movflags", "+faststart"],
        BUILD_DIR / "fastface_vs_irlume.mp4",
    )


# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------
def main() -> int:
    if not BENCH_PATH.is_file():
        print(f"error: benchmark JSON not found: {BENCH_PATH}", file=sys.stderr)
        return 1

    bench = json.loads(BENCH_PATH.read_text(encoding="utf-8"))
    BUILD_DIR.mkdir(parents=True, exist_ok=True)
    enc_args, out_path = pick_video_encoder()

    intro_static = build_intro_static(bench)
    base_bg = make_background(intro=False)
    ff_faces, ir_faces = load_clip_faces(248)

    cmd = [
        "ffmpeg", "-y", "-hide_banner", "-loglevel", "error",
        "-f", "rawvideo", "-pix_fmt", "rgb24",
        "-s", f"{WIDTH}x{HEIGHT}", "-r", str(FPS),
        "-i", "-",
        *enc_args,
        str(out_path),
    ]
    print(f"Rendering {TOTAL_FRAMES} frames ({WIDTH}x{HEIGHT}@{FPS}fps) -> {out_path.relative_to(REPO_ROOT)}")
    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE)
    assert proc.stdin is not None

    try:
        for i in range(TOTAL_FRAMES):
            if i < ACT1_START:
                canvas = render_intro(intro_static, i)
            elif i < ACT2_START:
                canvas = render_act1_race(base_bg, bench, ff_faces, ir_faces, i - ACT1_START)
            else:
                canvas = render_act2_metrics(base_bg, bench, i - ACT2_START)

            if i == KEYFRAME_RACE_MID:
                kf = BUILD_DIR / "comp_race_mid.png"
                canvas.save(kf, format="PNG")
                print(f"  saved keyframe {kf.relative_to(REPO_ROOT)} (frame {i}, t={(i - ACT1_START)/FPS:.2f}s)")
            elif i == KEYFRAME_METRICS:
                kf = BUILD_DIR / "comp_metrics.png"
                canvas.save(kf, format="PNG")
                print(f"  saved keyframe {kf.relative_to(REPO_ROOT)} (frame {i})")

            proc.stdin.write(canvas.tobytes())
    finally:
        proc.stdin.close()
        rc = proc.wait()

    if rc != 0:
        print(f"error: ffmpeg exited with code {rc}", file=sys.stderr)
        return rc

    print(f"Done: {out_path.relative_to(REPO_ROOT)} ({out_path.stat().st_size:,} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
