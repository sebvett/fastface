#!/usr/bin/env python3
"""Render a crisp 1280x720@24fps H.264 visualization of fastface's dual-camera
stereo parallax calibration (with Intro, live maneuver callouts, and Outro
runtime pipeline card) using pure Python 3 + Pillow + ffmpeg.

Outputs:
  build/fastface_parallax_demo.mp4  (~14.8 s, 355 frames)
  build/demo_intro.png              (intro frame 24)
  build/demo_act1_sidebyside.png    (clip frame 35)
  build/demo_act2_overlap.png       (clip frame 95)
  build/demo_act3_parallax.png      (clip frame 210, far_to_near callout)
  build/demo_outro_pipeline.png     (outro frame 40)
"""

from __future__ import annotations

import json
import math
import os
import subprocess
import sys
from pathlib import Path

from PIL import Image, ImageChops, ImageDraw, ImageFilter, ImageFont

# ---------------------------------------------------------------------------
# Paths & constants
# ---------------------------------------------------------------------------
REPO_ROOT = Path(__file__).resolve().parent.parent
CLIP_DIR = REPO_ROOT / "data" / "calibration" / "clip_1797888857"
META_PATH = CLIP_DIR / "meta.json"
BUILD_DIR = REPO_ROOT / "build"

WIDTH, HEIGHT = 1280, 720
FPS = 24
SRC_W, SRC_H = 64, 64

INTRO_FRAMES = 48   # 2.0 s
OUTRO_FRAMES = 72   # 3.0 s
ACT1_END = 75       # clip frames 0..74   (~3.1 s)
ACT2_END = 115      # clip frames 75..114 (~1.7 s)
# Act 3: clip frames 115..234 (~5.0 s)

INTRO_KEYFRAME = 24
OUTRO_KEYFRAME = 40
CLIP_KEYFRAMES = {
    35: "demo_act1_sidebyside.png",
    95: "demo_act2_overlap.png",
    210: "demo_act3_parallax.png",
}

# OLS calibration model parameters (verified against meta.json)
DX_INTERCEPT, DX_SLOPE = 0.0026, 0.0559
DY_INTERCEPT, DY_SLOPE = 0.0036, -0.1189
BAND_HALF = 0.06

# Exaggeration scale for visible parallax offset in the overlay viewport
PARALLAX_SCALE_PX = 900.0
PARALLAX_CLAMP_PX = 30

# Dark slate Breeze-inspired palette
BG = (15, 20, 27)
BAR_BG = (19, 26, 35)
CARD_BG = (26, 34, 45)
CARD_ALT = (22, 30, 40)
WELL_BG = (16, 22, 30)
BORDER = (43, 56, 74)
BORDER_SOFT = (34, 45, 60)
GRID = (35, 47, 63)
TEXT = (237, 242, 247)
MUTED = (139, 155, 176)
DIM = (90, 108, 130)

CYAN = (56, 189, 248)      # #38bdf8 — 850nm IR / dy
CORAL = (249, 115, 82)     # #f97352 — RGB / dx
WHITE = (248, 250, 252)    # #f8fafc — aligned features
VIOLET = (129, 140, 248)   # #818cf8 — transition accent
GREEN = (52, 211, 153)     # #34d399 — sync / genuine
AMBER = (251, 191, 36)     # #fbbf24 — look_down
PINK = (244, 114, 182)     # #f472b6 — far_to_near emphasis

PHASE_STYLE = {
    "center":      ("CENTER",     CYAN,   "Baseline",            "looking straight ahead to lock initial RGB/IR alignment"),
    "look_up":     ("LOOK UP",    VIOLET, "Tilting UP",          "vertical bezel parallax & pitch shift"),
    "look_right":  ("LOOK RIGHT", CORAL,  "Turning RIGHT",       "horizontal stereo offset & 3D yaw"),
    "look_down":   ("LOOK DOWN",  AMBER,  "Tilting DOWN",        "checking lower-angle reflectance & pitch"),
    "look_left":   ("LOOK LEFT",  GREEN,  "Turning LEFT",        "opposite yaw baseline check"),
    "far_to_near": ("FAR → NEAR", PINK,   "Moving FAR → NEAR",   "watch RGB/IR parallax shift with inverse depth (1/z)"),
}

HEADER_H = 64
CALLOUT_Y = 75
CALLOUT_H = 38
FOOTER_H = 54
PROGRESS_H = 4
CONTENT_TOP = 124
CONTENT_BOTTOM = HEIGHT - FOOTER_H - 14  # 652
CARD_TOP = 126
CARD_H = 516
CARD_CY = CARD_TOP + CARD_H // 2         # 384

# Act 1 card geometry (two symmetric cards around x=640)
A1_VP = 368
A1_CARD_W, A1_CARD_H = 424, 466
A1_GAP = 56
A1_LEFT_CX = WIDTH // 2 - A1_GAP // 2 - A1_CARD_W // 2    # 400
A1_RIGHT_CX = WIDTH // 2 + A1_GAP // 2 + A1_CARD_W // 2   # 880
A1_CARD_Y = CARD_CY - A1_CARD_H // 2                      # 151
A1_VP_CY = A1_CARD_Y + 52 + A1_VP // 2                    # 387

# Act 3 card geometry (left overlay + right OLS plot)
A3_LEFT_X, A3_LEFT_Y = 56, CARD_TOP
A3_LEFT_W, A3_LEFT_H = 500, CARD_H
A3_VP = 420
A3_VP_CX = A3_LEFT_X + A3_LEFT_W // 2                     # 306
A3_VP_CY = A3_LEFT_Y + 52 + A3_VP // 2                    # 388

A3_RIGHT_X, A3_RIGHT_Y = 582, CARD_TOP
A3_RIGHT_W, A3_RIGHT_H = 642, CARD_H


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
            if path:
                self._cache[key] = ImageFont.truetype(path, size)
            else:
                self._cache[key] = ImageFont.load_default()
        return self._cache[key]


FONTS = Fonts()


# ---------------------------------------------------------------------------
# Easing & math helpers
# ---------------------------------------------------------------------------
def clamp(v: float, lo: float, hi: float) -> float:
    return lo if v < lo else (hi if v > hi else v)


def lerp(a: float, b: float, t: float) -> float:
    return a + (b - a) * t


def ease_in_out_cubic(t: float) -> float:
    t = clamp(t, 0.0, 1.0)
    if t < 0.5:
        return 4.0 * t * t * t
    return 1.0 - ((-2.0 * t + 2.0) ** 3) / 2.0


def ease_out_cubic(t: float) -> float:
    t = clamp(t, 0.0, 1.0)
    return 1.0 - (1.0 - t) ** 3


def parallax_offset_px(dx: float, dy: float) -> tuple[int, int]:
    ox = int(round(clamp(dx * PARALLAX_SCALE_PX, -PARALLAX_CLAMP_PX, PARALLAX_CLAMP_PX)))
    oy = int(round(clamp(dy * PARALLAX_SCALE_PX, -PARALLAX_CLAMP_PX, PARALLAX_CLAMP_PX)))
    return ox, oy


# ---------------------------------------------------------------------------
# LUTs for color mapping
# ---------------------------------------------------------------------------
def _build_channel_lut(r_fn, g_fn, b_fn) -> list[int]:
    r_lut = [int(clamp(round(r_fn(i)), 0, 255)) for i in range(256)]
    g_lut = [int(clamp(round(g_fn(i)), 0, 255)) for i in range(256)]
    b_lut = [int(clamp(round(b_fn(i)), 0, 255)) for i in range(256)]
    return r_lut + g_lut + b_lut


LUT_A1_RGB = _build_channel_lut(
    lambda v: v * 1.04 + (v / 255.0) * 8,
    lambda v: v * 0.90 + 4,
    lambda v: v * 0.80 + 8,
)
LUT_A1_IR = _build_channel_lut(
    lambda v: v * 0.72 + 4,
    lambda v: v * 0.93 + 8,
    lambda v: v * 1.03 + 12,
)
LUT_FC_RGB = _build_channel_lut(
    lambda v: v,
    lambda v: 0.48 * v,
    lambda v: 0.22 * v,
)
LUT_FC_IR = _build_channel_lut(
    lambda v: 0.10 * v,
    lambda v: 0.82 * v,
    lambda v: v,
)


def make_stretch_lut(lo: float, hi: float, gamma: float = 0.88) -> list[int]:
    span = max(hi - lo, 28.0)
    out = []
    for v in range(256):
        n = clamp((v - lo) / span, 0.0, 1.0)
        if n > 0.0:
            n = n ** gamma
        out.append(int(clamp(round(n * 255.0), 0, 255)))
    return out


def percentile_bounds(raw: bytes, p_lo: float = 0.02, p_hi: float = 0.985) -> tuple[float, float]:
    hist = [0] * 256
    for b in raw:
        hist[b] += 1
    total = len(raw)
    t_lo = int(total * p_lo)
    t_hi = int(total * p_hi)
    acc = 0
    lo, hi = 0, 255
    found_lo = False
    for i, c in enumerate(hist):
        acc += c
        if not found_lo and acc >= t_lo:
            lo = i
            found_lo = True
        if acc >= t_hi:
            hi = i
            break
    return float(lo), float(hi)


def load_frame_gray(path: Path, lo: float, hi: float, gamma: float) -> Image.Image:
    raw = path.read_bytes()
    img = Image.frombytes("L", (SRC_W, SRC_H), raw)
    return img.point(make_stretch_lut(lo, hi, gamma=gamma))


def upscale_feed(gray_64: Image.Image, size: int) -> Image.Image:
    return gray_64.resize((size, size), resample=Image.Resampling.BICUBIC)


def build_false_color_overlay(
    ir_gray: Image.Image,
    rgb_gray: Image.Image,
    ox: int,
    oy: int,
) -> Image.Image:
    ir_fc = ir_gray.convert("RGB").point(LUT_FC_IR)
    rgb_fc = rgb_gray.convert("RGB").point(LUT_FC_RGB)
    if ox != 0 or oy != 0:
        shifted = Image.new("RGB", rgb_fc.size, (0, 0, 0))
        shifted.paste(rgb_fc, (ox, oy))
        rgb_fc = shifted
    return ImageChops.screen(ir_fc, rgb_fc)


# ---------------------------------------------------------------------------
# Vector text & shape helpers (zero tofu arrow glyphs!)
# ---------------------------------------------------------------------------
def _draw_vector_right_arrow(
    draw: ImageDraw.ImageDraw,
    x0: float,
    x1: float,
    cy: float,
    color,
    width: int = 2,
    head: float = 4.5,
) -> None:
    draw.line((x0, cy, x1 - head * 0.55, cy), fill=color, width=width)
    draw.polygon(
        [(x1, cy), (x1 - head, cy - head * 0.72), (x1 - head, cy + head * 0.72)],
        fill=color,
    )


def measure_rich_text(draw: ImageDraw.ImageDraw, text: str, font, arrow_w: float = 20.0) -> float:
    parts = text.split("→")
    total = 0.0
    for i, part in enumerate(parts):
        if part:
            total += draw.textlength(part, font=font)
        if i < len(parts) - 1:
            total += arrow_w
    return total


def draw_rich_text_left(
    draw: ImageDraw.ImageDraw,
    lx: float,
    cy: float,
    text: str,
    font,
    fill,
    arrow_w: float = 20.0,
    arrow_head: float = 4.5,
    arrow_stroke: int = 2,
) -> float:
    """Draw single-line text left-aligned, vertically centered on cy, replacing '→' with a crisp vector arrow."""
    sample = text.replace("→", "H") or "H"
    bbox = draw.textbbox((0, 0), sample, font=font)
    ty = cy - (bbox[1] + bbox[3]) / 2.0
    x = lx
    parts = text.split("→")
    for i, part in enumerate(parts):
        if part:
            draw.text((x, ty), part, font=font, fill=fill)
            x += draw.textlength(part, font=font)
        if i < len(parts) - 1:
            pad = 4.0
            _draw_vector_right_arrow(
                draw, x + pad, x + arrow_w - pad, cy + 0.5, fill,
                width=arrow_stroke, head=arrow_head,
            )
            x += arrow_w
    return x - lx


def draw_rich_text_centered(
    draw: ImageDraw.ImageDraw,
    cx: float,
    cy: float,
    text: str,
    font,
    fill,
    arrow_w: float = 20.0,
    arrow_head: float = 4.5,
    arrow_stroke: int = 2,
) -> None:
    tw = measure_rich_text(draw, text, font, arrow_w=arrow_w)
    draw_rich_text_left(draw, cx - tw / 2.0, cy, text, font, fill, arrow_w, arrow_head, arrow_stroke)


def draw_text_centered(draw: ImageDraw.ImageDraw, cx: float, cy: float, text: str, font, fill) -> None:
    if "→" in text:
        draw_rich_text_centered(draw, cx, cy, text, font, fill)
        return
    bbox = draw.textbbox((0, 0), text, font=font)
    tw, th = bbox[2] - bbox[0], bbox[3] - bbox[1]
    draw.text((cx - tw / 2 - bbox[0], cy - th / 2 - bbox[1]), text, font=font, fill=fill)


def draw_text_right(draw: ImageDraw.ImageDraw, rx: float, cy: float, text: str, font, fill) -> None:
    if "→" in text:
        tw = measure_rich_text(draw, text, font)
        draw_rich_text_left(draw, rx - tw, cy, text, font, fill)
        return
    bbox = draw.textbbox((0, 0), text, font=font)
    tw, th = bbox[2] - bbox[0], bbox[3] - bbox[1]
    draw.text((rx - tw - bbox[0], cy - th / 2 - bbox[1]), text, font=font, fill=fill)


def draw_text_left(draw: ImageDraw.ImageDraw, lx: float, cy: float, text: str, font, fill) -> None:
    if "→" in text:
        draw_rich_text_left(draw, lx, cy, text, font, fill)
        return
    bbox = draw.textbbox((0, 0), text, font=font)
    th = bbox[3] - bbox[1]
    draw.text((lx - bbox[0], cy - th / 2 - bbox[1]), text, font=font, fill=fill)


def wrap_text_lines(draw: ImageDraw.ImageDraw, text: str, font, max_width: float) -> list[str]:
    words = text.split(" ")
    lines: list[str] = []
    cur = ""
    for w in words:
        cand = w if not cur else f"{cur} {w}"
        if measure_rich_text(draw, cand, font, arrow_w=17.0) <= max_width:
            cur = cand
        else:
            if cur:
                lines.append(cur)
            cur = w
    if cur:
        lines.append(cur)
    return lines


def draw_pill(
    draw: ImageDraw.ImageDraw,
    rx: float,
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
    arrow_w: float = 18.0,
) -> int:
    tw = measure_rich_text(draw, text, font, arrow_w=arrow_w)
    dot_space = 15 if dot_rgb is not None else 0
    pw = int(round(tw + pad_x * 2 + dot_space))
    y0 = int(cy - height / 2)
    y1 = y0 + height
    if align == "right":
        x1 = int(rx)
        x0 = x1 - pw
    elif align == "left":
        x0 = int(rx)
        x1 = x0 + pw
    else:
        x0 = int(rx - pw / 2)
        x1 = x0 + pw
    draw.rounded_rectangle((x0, y0, x1, y1), radius=height // 2, fill=bg_rgba, outline=border_rgba, width=1)
    tx = x0 + pad_x
    if dot_rgb is not None:
        r = 4
        draw.ellipse((tx, cy - r, tx + 2 * r, cy + r), fill=(*dot_rgb, 255))
        tx += dot_space
    draw_rich_text_left(draw, tx, cy, text, font, text_rgb, arrow_w=arrow_w, arrow_head=4.2, arrow_stroke=2)
    return pw


def make_background() -> Image.Image:
    bg = Image.new("RGB", (WIDTH, HEIGHT), BG)
    glow = Image.new("RGBA", (WIDTH, HEIGHT), (0, 0, 0, 0))
    gd = ImageDraw.Draw(glow)
    gd.ellipse((-80, 90, 620, 690), fill=(249, 115, 82, 16))
    gd.ellipse((640, 80, 1340, 680), fill=(56, 189, 248, 18))
    glow = glow.filter(ImageFilter.GaussianBlur(95))
    return Image.alpha_composite(bg.convert("RGBA"), glow).convert("RGB")


def make_intro_background() -> Image.Image:
    bg = Image.new("RGB", (WIDTH, HEIGHT), BG)
    glow = Image.new("RGBA", (WIDTH, HEIGHT), (0, 0, 0, 0))
    gd = ImageDraw.Draw(glow)
    gd.ellipse((240, -60, 1040, 440), fill=(56, 189, 248, 22))
    gd.ellipse((740, 320, 1360, 780), fill=(129, 140, 248, 14))
    gd.ellipse((-80, 360, 520, 780), fill=(249, 115, 82, 12))
    glow = glow.filter(ImageFilter.GaussianBlur(105))
    return Image.alpha_composite(bg.convert("RGBA"), glow).convert("RGB")


def make_rounded_mask(size: int, radius: int) -> Image.Image:
    ss = 2
    mask = Image.new("L", (size * ss, size * ss), 0)
    d = ImageDraw.Draw(mask)
    d.rounded_rectangle((0, 0, size * ss - 1, size * ss - 1), radius=radius * ss, fill=255)
    return mask.resize((size, size), resample=Image.Resampling.LANCZOS)


def paste_rounded(
    canvas: Image.Image,
    img: Image.Image,
    x: int,
    y: int,
    radius: int,
    border_color: tuple[int, int, int] | None = None,
    border_width: int = 1,
    alpha: float = 1.0,
) -> None:
    size = img.size[0]
    mask = make_rounded_mask(size, radius)
    if alpha < 0.999:
        mask = mask.point(lambda v: int(v * alpha))
    canvas.paste(img, (x, y), mask)
    if border_color is not None and alpha > 0.05:
        ov = Image.new("RGBA", (size, size), (0, 0, 0, 0))
        od = ImageDraw.Draw(ov)
        od.rounded_rectangle(
            (0, 0, size - 1, size - 1),
            radius=radius,
            outline=(*border_color, int(255 * alpha)),
            width=border_width,
        )
        canvas.paste(ov, (x, y), ov)


def draw_reticle_brackets(
    draw: ImageDraw.ImageDraw,
    x: int,
    y: int,
    w: int,
    h: int,
    color,
    length: int = 18,
    pad: int = 10,
    width: int = 2,
) -> None:
    x0, y0 = x + pad, y + pad
    x1, y1 = x + w - pad, y + h - pad
    segs = [
        ((x0, y0 + length), (x0, y0), (x0 + length, y0)),
        ((x1 - length, y0), (x1, y0), (x1, y0 + length)),
        ((x0, y1 - length), (x0, y1), (x0 + length, y1)),
        ((x1 - length, y1), (x1, y1), (x1, y1 - length)),
    ]
    for p0, p1, p2 in segs:
        draw.line((p0, p1, p2), fill=color, width=width, joint="curve")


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
) -> None:
    ov = Image.new("RGBA", (w + 16, h + 16), (0, 0, 0, 0))
    od = ImageDraw.Draw(ov)
    od.rounded_rectangle((8, 10, 8 + w, 10 + h), radius=radius, fill=(0, 0, 0, int(92 * alpha)))
    ov = ov.filter(ImageFilter.GaussianBlur(7))
    od = ImageDraw.Draw(ov)
    od.rounded_rectangle(
        (8, 6, 8 + w - 1, 6 + h - 1),
        radius=radius,
        fill=(*fill_color, int(244 * alpha)),
        outline=(*border_color, int(255 * alpha)),
        width=1,
    )
    canvas.paste(ov, (x - 8, y - 6), ov)


# ---------------------------------------------------------------------------
# Intro & Outro cards
# ---------------------------------------------------------------------------
def build_intro_frame(base_bg: Image.Image) -> Image.Image:
    """Build the crisp full-opacity Intro frame."""
    canvas = base_bg.copy()
    ov = Image.new("RGBA", (WIDTH, HEIGHT), (0, 0, 0, 0))
    d = ImageDraw.Draw(ov)

    # Top badge pill
    draw_pill(
        d,
        WIDTH // 2,
        92,
        "CALIBRATION WALKTHROUGH  •  REAL DUAL-CAMERA CLIP",
        FONTS.get("mono_bold", 11),
        bg_rgba=(56, 189, 248, 22),
        border_rgba=(56, 189, 248, 105),
        text_rgb=CYAN,
        dot_rgb=CYAN,
        pad_x=15,
        height=28,
        align="center",
    )

    # Hero title: fastface + cyan dot
    f_hero = FONTS.get("sans_bold", 64)
    hw = d.textlength("fastface", font=f_hero)
    dot_gap = 22
    dot_r = 9
    total_hw = hw + dot_gap + dot_r
    hx = WIDTH / 2 - total_hw / 2
    hy = 166
    draw_text_left(d, hx, hy, "fastface", f_hero, WHITE)
    dot_cx = hx + hw + dot_gap
    d.ellipse((dot_cx - dot_r - 6, hy + 10 - dot_r - 6, dot_cx + dot_r + 6, hy + 10 + dot_r + 6), fill=(*CYAN, 42))
    d.ellipse((dot_cx - dot_r, hy + 10 - dot_r, dot_cx + dot_r, hy + 10 + dot_r), fill=(*CYAN, 255))

    # Subtitle
    draw_text_centered(
        d,
        WIDTH // 2,
        228,
        "Sub-500 ms Dual-Camera Face Auth for Linux",
        FONTS.get("sans_bold", 24),
        CYAN,
    )

    # Subtle accent divider
    d.line((WIDTH // 2 - 42, 260, WIDTH // 2 + 42, 260), fill=(*BORDER, 255), width=2)

    # Lead-in paragraph (cleanly wrapped)
    lead = (
        "Why calibrate across 360° poses and depth? Two side-by-side cameras see slightly "
        "different angles — parallax shifts with head pose and explodes as you move closer (1/z)."
    )
    f_lead = FONTS.get("sans_reg", 17)
    lines = wrap_text_lines(d, lead, f_lead, max_width=860)
    for li, line in enumerate(lines):
        draw_text_centered(d, WIDTH // 2, 292 + li * 27, line, f_lead, MUTED)

    canvas = Image.alpha_composite(canvas.convert("RGBA"), ov).convert("RGB")

    # 3 numbered feature cards across the middle
    cards_spec = [
        (
            "01",
            "360° + Depth Sweep",
            "Center, Up, Right, Down, Left, Far → Near",
            CYAN,
        ),
        (
            "02",
            "Parallax Fit",
            "OLS model maps RGB/IR offset dx, dy vs inverse depth d_norm",
            CORAL,
        ),
        (
            "03",
            "Early-Exit Unlock",
            "~490 ms cold-open, 0 W idle cameras, fail-closed liveness",
            GREEN,
        ),
    ]
    cw, ch, gap = 356, 200, 32
    total_w = cw * 3 + gap * 2
    x_start = (WIDTH - total_w) // 2
    y_card = 390

    for idx, (num, title, desc, accent) in enumerate(cards_spec):
        cx = x_start + idx * (cw + gap)
        draw_card(canvas, cx, y_card, cw, ch, radius=16, border_color=BORDER)

        cov = Image.new("RGBA", (cw, ch), (0, 0, 0, 0))
        cd = ImageDraw.Draw(cov)
        # Subtle top accent bar inside card
        cd.rounded_rectangle((24, 0, 88, 3), radius=2, fill=(*accent, 230))
        # Number badge pill
        cd.rounded_rectangle(
            (24, 24, 68, 56),
            radius=10,
            fill=(*accent, 28),
            outline=(*accent, 130),
            width=1,
        )
        draw_text_centered(cd, 46, 40, num, FONTS.get("mono_bold", 15), accent)
        # Title
        draw_text_left(cd, 24, 86, title, FONTS.get("sans_bold", 20), WHITE)
        # Wrapped description
        f_desc = FONTS.get("sans_reg", 15)
        dlines = wrap_text_lines(cd, desc, f_desc, max_width=cw - 48)
        for li, line in enumerate(dlines):
            draw_rich_text_left(cd, 24, 124 + li * 25, line, f_desc, MUTED, arrow_w=19.0, arrow_head=4.2)

        canvas.paste(cov, (cx, y_card), cov)

    # Bottom subtle footer caption & intro progress bar
    ov2 = Image.new("RGBA", (WIDTH, 76), (0, 0, 0, 0))
    d2 = ImageDraw.Draw(ov2)
    draw_text_centered(
        d2,
        WIDTH // 2,
        30,
        "RGB (YUYV 640×480)  +  850 nm IR (GREY 640×360)   •   Recorded Clip: 235 Frames   •   Δt ≈ 0.5 ms Sync",
        FONTS.get("mono_reg", 12),
        DIM,
    )
    canvas.paste(ov2, (0, HEIGHT - 76), ov2)
    return canvas


def render_intro(intro_static: Image.Image, local_idx: int, total_all: int) -> Image.Image:
    # Subtle fade-in (0..11) and fade-out (37..47)
    if local_idx < 12:
        a = ease_out_cubic(local_idx / 11.0)
    elif local_idx >= INTRO_FRAMES - 11:
        a = ease_in_out_cubic((INTRO_FRAMES - 1 - local_idx) / 10.0)
    else:
        a = 1.0

    bg_only = Image.new("RGB", (WIDTH, HEIGHT), BG)
    canvas = Image.blend(bg_only, intro_static, a)

    # Thin global progress bar along very bottom edge
    d = ImageDraw.Draw(canvas)
    py0 = HEIGHT - PROGRESS_H
    d.rectangle((0, py0, WIDTH, HEIGHT), fill=(26, 35, 48))
    pw = int(round((local_idx + 1) / total_all * WIDTH))
    d.rectangle((0, py0, pw, HEIGHT), fill=CYAN)
    return canvas


def build_outro_frame(base_bg: Image.Image) -> Image.Image:
    """Build the full-opacity Outro 'Full Runtime Pipeline' card."""
    canvas = base_bg.copy()
    ov = Image.new("RGBA", (WIDTH, HEIGHT), (0, 0, 0, 0))
    d = ImageDraw.Draw(ov)

    # Top pill
    draw_pill(
        d,
        WIDTH // 2,
        78,
        "END-TO-END RUNTIME ARCHITECTURE",
        FONTS.get("mono_bold", 11),
        bg_rgba=(52, 211, 153, 22),
        border_rgba=(52, 211, 153, 105),
        text_rgb=GREEN,
        dot_rgb=GREEN,
        pad_x=15,
        height=28,
        align="center",
    )

    # Header title
    draw_text_centered(
        d,
        WIDTH // 2,
        132,
        "What Happens Next — Runtime Unlock Pipeline",
        FONTS.get("sans_bold", 34),
        WHITE,
    )
    draw_text_centered(
        d,
        WIDTH // 2,
        172,
        "From cold camera open to fail-closed PAM unlock in under half a second",
        FONTS.get("sans_reg", 16),
        MUTED,
    )

    canvas = Image.alpha_composite(canvas.convert("RGBA"), ov).convert("RGB")

    # 5 sleek horizontal pipeline stage cards connected by crisp vector arrows
    stages = [
        (
            "01",
            "Dual V4L2 Sync",
            "134 ms",
            "parallel open",
            "Δt ≈ 0.5 ms  •  30 fps",
            CYAN,
        ),
        (
            "02",
            "YuNet 5-pt Align",
            "~5 ms",
            "per frame",
            "640×360 active IR",
            VIOLET,
        ),
        (
            "03",
            "MobileFaceNet",
            "~8 ms",
            "per frame",
            "w600k_mbf  •  13 MB",
            CORAL,
        ),
        (
            "04",
            "Parallax + Live",
            "0.03 ms",
            "per frame",
            "OLS + blink bonus",
            AMBER,
        ),
        (
            "05",
            "Early-Exit Gate",
            "~490 ms",
            "cold unlock",
            "0 W idle cameras",
            GREEN,
        ),
    ]

    sw, sh, arrow_gap = 204, 244, 34
    total_w = sw * 5 + arrow_gap * 4
    x0 = (WIDTH - total_w) // 2
    sy = 236

    for idx, (num, name, metric, unit, detail, accent) in enumerate(stages):
        sx = x0 + idx * (sw + arrow_gap)
        is_last = idx == len(stages) - 1
        draw_card(
            canvas,
            sx,
            sy,
            sw,
            sh,
            radius=16,
            border_color=accent if is_last else BORDER,
            fill_color=(24, 38, 36) if is_last else CARD_BG,
        )

        sov = Image.new("RGBA", (sw, sh), (0, 0, 0, 0))
        sd = ImageDraw.Draw(sov)
        # Accent bar along top of stage card
        sd.rounded_rectangle((20, 0, sw - 20, 3), radius=2, fill=(*accent, 235))
        # Stage number
        draw_text_left(sd, 18, 28, f"STAGE {num}", FONTS.get("mono_bold", 11), (*accent, 225))
        # Stage title
        draw_text_left(sd, 18, 56, name, FONTS.get("sans_bold", 17), WHITE)
        # Subtle divider
        sd.line((18, 78, sw - 18, 78), fill=(*BORDER_SOFT, 255), width=1)
        # Big hero timing metric
        draw_text_centered(sd, sw / 2, 126, metric, FONTS.get("mono_bold", 30), accent if is_last else WHITE)
        draw_text_centered(sd, sw / 2, 158, unit, FONTS.get("sans_reg", 12), MUTED)
        # Detail pill at bottom of card
        sd.rounded_rectangle(
            (14, sh - 46, sw - 14, sh - 16),
            radius=9,
            fill=(15, 21, 29, 215),
            outline=(*BORDER_SOFT, 255),
            width=1,
        )
        draw_text_centered(sd, sw / 2, sh - 31, detail, FONTS.get("mono_reg", 11), MUTED if not is_last else GREEN)
        canvas.paste(sov, (sx, sy), sov)

        # Vector connector arrow between cards
        if not is_last:
            ax0 = sx + sw + 5
            ax1 = sx + sw + arrow_gap - 5
            ay = sy + sh // 2
            aov = Image.new("RGBA", (arrow_gap, 30), (0, 0, 0, 0))
            ad = ImageDraw.Draw(aov)
            _draw_vector_right_arrow(ad, 5, arrow_gap - 5, 15, (*MUTED, 230), width=2, head=6.5)
            canvas.paste(aov, (sx + sw, ay - 15), aov)

    # Bottom metrics bar (3 crisp pill badges)
    ov2 = Image.new("RGBA", (WIDTH, 180), (0, 0, 0, 0))
    d2 = ImageDraw.Draw(ov2)
    f_badge = FONTS.get("mono_bold", 14)

    badges = [
        ("Genuine: 0.72 cosine", GREEN),
        ("Impostor: 0.12 peak (61/61 rejected)", CORAL),
        ("vs irlume: 3.37 s → 0.49 s (6.9× faster)", CYAN),
    ]
    pad_x = 20
    dot_sp = 15
    gap_b = 18
    b_widths = [int(round(measure_rich_text(d2, txt, f_badge, arrow_w=20.0) + pad_x * 2 + dot_sp)) for txt, _ in badges]
    tot_bw = sum(b_widths) + gap_b * (len(badges) - 1)
    bx = (WIDTH - tot_bw) // 2
    by = 62
    for (txt, col), bw in zip(badges, b_widths):
        draw_pill(
            d2,
            bx,
            by,
            txt,
            f_badge,
            bg_rgba=(col[0], col[1], col[2], 24),
            border_rgba=(col[0], col[1], col[2], 145),
            text_rgb=WHITE,
            dot_rgb=col,
            pad_x=pad_x,
            height=44,
            align="left",
            arrow_w=20.0,
        )
        bx += bw + gap_b

    # Brand sign-off
    draw_text_centered(
        d2,
        WIDTH // 2,
        128,
        "fastface  •  Native C11  •  Fail-Closed Stereo Liveness  •  Zero Cloud / Zero Telemetry",
        FONTS.get("sans_reg", 13),
        DIM,
    )
    canvas.paste(ov2, (0, 504), ov2)
    return canvas


def render_outro(outro_static: Image.Image, local_idx: int, total_all: int) -> Image.Image:
    # Subtle fade-in (0..13), then hold crisp
    a = ease_out_cubic(local_idx / 13.0) if local_idx < 14 else 1.0
    bg_only = Image.new("RGB", (WIDTH, HEIGHT), BG)
    canvas = Image.blend(bg_only, outro_static, a)

    # Full global progress bar at bottom edge
    d = ImageDraw.Draw(canvas)
    py0 = HEIGHT - PROGRESS_H
    d.rectangle((0, py0, WIDTH, HEIGHT), fill=(26, 35, 48))
    global_idx = INTRO_FRAMES + 235 + local_idx
    pw = int(round((global_idx + 1) / total_all * WIDTH))
    s_intro = int(round(INTRO_FRAMES / total_all * WIDTH))
    s_a1 = int(round((INTRO_FRAMES + ACT1_END) / total_all * WIDTH))
    s_a2 = int(round((INTRO_FRAMES + ACT2_END) / total_all * WIDTH))
    s_a3 = int(round((INTRO_FRAMES + 235) / total_all * WIDTH))
    d.rectangle((0, py0, s_intro, HEIGHT), fill=DIM)
    d.rectangle((s_intro, py0, s_a1, HEIGHT), fill=CYAN)
    d.rectangle((s_a1, py0, s_a2, HEIGHT), fill=VIOLET)
    d.rectangle((s_a2, py0, s_a3, HEIGHT), fill=CORAL)
    d.rectangle((s_a3, py0, pw, HEIGHT), fill=GREEN)
    for sx in (s_intro, s_a1, s_a2, s_a3):
        d.rectangle((sx - 1, py0, sx + 1, HEIGHT), fill=BG)
    return canvas


# ---------------------------------------------------------------------------
# Header, live maneuver callout strip, and footer chrome
# ---------------------------------------------------------------------------
def draw_header(canvas: Image.Image, meta: dict) -> None:
    ov = Image.new("RGBA", (WIDTH, HEADER_H), (0, 0, 0, 0))
    d = ImageDraw.Draw(ov)
    d.rectangle((0, 0, WIDTH, HEADER_H - 1), fill=(*BAR_BG, 246))
    d.line((0, HEADER_H - 1, WIDTH, HEADER_H - 1), fill=(*BORDER_SOFT, 255), width=1)

    cy = HEADER_H // 2
    f_brand = FONTS.get("sans_bold", 24)
    f_sub = FONTS.get("sans_reg", 15)
    f_badge = FONTS.get("mono_reg", 12)
    f_pill = FONTS.get("sans_bold", 12)

    bx = 32
    draw_text_left(d, bx, cy - 1, "fastface", f_brand, TEXT)
    brand_w = d.textlength("fastface", font=f_brand)
    dot_x = bx + brand_w + 10
    d.ellipse((dot_x - 4, cy - 4, dot_x + 4, cy + 4), fill=(*CYAN, 255))
    d.line((dot_x + 18, cy - 11, dot_x + 18, cy + 11), fill=(*BORDER, 255), width=1)
    draw_text_left(d, dot_x + 32, cy, "Dual-Camera Stereo Parallax Calibration", f_sub, MUTED)

    phase = meta.get("phase", "center")
    label, pcol, _, _ = PHASE_STYLE.get(phase, (phase.upper(), CYAN, phase, ""))
    pw = draw_pill(
        d,
        WIDTH - 32,
        cy,
        label,
        f_pill,
        bg_rgba=(pcol[0], pcol[1], pcol[2], 36),
        border_rgba=(pcol[0], pcol[1], pcol[2], 165),
        text_rgb=WHITE,
        dot_rgb=pcol,
        pad_x=14,
        height=30,
        align="right",
    )
    draw_pill(
        d,
        WIDTH - 32 - pw - 12,
        cy,
        "Δt ≈ 0.5 ms  •  30 fps",
        f_badge,
        bg_rgba=(24, 33, 45, 220),
        border_rgba=(*BORDER, 220),
        text_rgb=MUTED,
        dot_rgb=GREEN,
        pad_x=12,
        height=30,
        align="right",
    )

    canvas.paste(ov, (0, 0), ov)


def draw_maneuver_callout(canvas: Image.Image, meta: dict, frame_idx: int) -> None:
    """Clean callout strip between header and cards showing the live calibration instruction."""
    phase = meta.get("phase", "center")
    _, pcol, lead_title, desc = PHASE_STYLE.get(phase, (phase.upper(), CYAN, phase, ""))
    is_depth = phase == "far_to_near"

    ov = Image.new("RGBA", (WIDTH, CALLOUT_H), (0, 0, 0, 0))
    d = ImageDraw.Draw(ov)

    f_tag = FONTS.get("sans_bold", 13)
    f_desc = FONTS.get("sans_reg", 14)

    sep = "  —  "
    w_tag = measure_rich_text(d, lead_title, f_tag, arrow_w=19.0)
    w_sep = d.textlength(sep, font=f_desc)
    w_desc = measure_rich_text(d, desc, f_desc, arrow_w=19.0)

    badge_txt = "DEPTH SWEEP"
    f_b = FONTS.get("mono_bold", 10)
    extra_badge_w = (d.textlength(badge_txt, font=f_b) + 28) if is_depth else 0.0

    pad_x = 18
    dot_sp = 15
    bar_w = int(round(pad_x * 2 + dot_sp + extra_badge_w + w_tag + w_sep + w_desc))
    bar_w = min(bar_w, WIDTH - 96)
    x0 = (WIDTH - bar_w) // 2
    x1 = x0 + bar_w
    cy = CALLOUT_H // 2

    if is_depth:
        # Visually emphasized pill for the climactic far_to_near parallax sweep
        bg_rgba = (pcol[0], pcol[1], pcol[2], 38)
        br_rgba = (pcol[0], pcol[1], pcol[2], 215)
        br_w = 2
        # Soft outer glow
        d.rounded_rectangle((x0 - 2, 0, x1 + 2, CALLOUT_H - 1), radius=19, outline=(pcol[0], pcol[1], pcol[2], 55), width=3)
    else:
        bg_rgba = (22, 30, 40, 232)
        br_rgba = (pcol[0], pcol[1], pcol[2], 95)
        br_w = 1

    d.rounded_rectangle((x0, 2, x1, CALLOUT_H - 3), radius=17, fill=bg_rgba, outline=br_rgba, width=br_w)

    tx = x0 + pad_x
    r = 4
    d.ellipse((tx, cy - r, tx + 2 * r, cy + r), fill=(*pcol, 255))
    tx += dot_sp

    if is_depth:
        bpw = int(round(d.textlength(badge_txt, font=f_b) + 16))
        d.rounded_rectangle(
            (tx, cy - 10, tx + bpw, cy + 10),
            radius=10,
            fill=(pcol[0], pcol[1], pcol[2], 58),
            outline=(pcol[0], pcol[1], pcol[2], 180),
            width=1,
        )
        draw_text_centered(d, tx + bpw / 2, cy, badge_txt, f_b, WHITE)
        tx += bpw + 12

    draw_rich_text_left(d, tx, cy, lead_title, f_tag, WHITE if is_depth else pcol, arrow_w=19.0, arrow_head=4.4, arrow_stroke=2)
    tx += w_tag
    draw_text_left(d, tx, cy, sep, f_desc, DIM)
    tx += w_sep
    draw_rich_text_left(d, tx, cy, desc, f_desc, WHITE if is_depth else MUTED, arrow_w=19.0, arrow_head=4.2, arrow_stroke=2)

    canvas.paste(ov, (0, CALLOUT_Y), ov)


def draw_footer(canvas: Image.Image, frame_idx: int, clip_total: int, total_all: int, meta: dict, t0_ms: float) -> None:
    y0 = HEIGHT - FOOTER_H
    ov = Image.new("RGBA", (WIDTH, FOOTER_H), (0, 0, 0, 0))
    d = ImageDraw.Draw(ov)
    d.rectangle((0, 0, WIDTH, FOOTER_H), fill=(*BAR_BG, 246))
    d.line((0, 0, WIDTH, 0), fill=(*BORDER_SOFT, 255), width=1)

    cy = (FOOTER_H - PROGRESS_H) // 2
    f_lbl = FONTS.get("sans_bold", 11)
    f_val = FONTS.get("mono_bold", 14)

    metrics = [
        ("FRAME", f"{frame_idx + 1:03d}/{clip_total:03d}", TEXT, 146),
        ("d_norm", f"{meta['d_norm']:.4f}", WHITE, 146),
        ("dx", f"{meta['dx']:+.4f}", CORAL, 146),
        ("dy", f"{meta['dy']:+.4f}", CYAN, 146),
        ("SCALE", f"{meta['scale_ratio']:.3f}×", TEXT, 142),
    ]
    x = 32
    for i, (lbl, val, vcol, step_w) in enumerate(metrics):
        if i > 0:
            d.line((x - 16, cy - 10, x - 16, cy + 10), fill=(*BORDER_SOFT, 255), width=1)
        draw_text_left(d, x, cy, lbl, f_lbl, DIM)
        lw = d.textlength(lbl, font=f_lbl)
        draw_text_left(d, x + lw + 10, cy, val, f_val, vcol)
        x += step_w

    elapsed_s = (meta["ts_ms"] - t0_ms) / 1000.0
    if frame_idx < ACT1_END:
        act_lbl, act_col = "ACT 1 / 3  •  DUAL CAPTURE", CYAN
    elif frame_idx < ACT2_END:
        act_lbl, act_col = "ACT 2 / 3  •  ALIGNMENT", VIOLET
    else:
        act_lbl, act_col = "ACT 3 / 3  •  PARALLAX FIT", CORAL

    pw = draw_pill(
        d,
        WIDTH - 32,
        cy,
        act_lbl,
        FONTS.get("sans_bold", 11),
        bg_rgba=(act_col[0], act_col[1], act_col[2], 26),
        border_rgba=(act_col[0], act_col[1], act_col[2], 125),
        text_rgb=act_col,
        pad_x=12,
        height=24,
        align="right",
    )
    draw_text_right(d, WIDTH - 32 - pw - 18, cy, f"t = {elapsed_s:4.2f} s", FONTS.get("mono_reg", 13), MUTED)

    # Full-timeline bottom progress bar (Intro | Act 1 | Act 2 | Act 3 | Outro)
    py0 = FOOTER_H - PROGRESS_H
    d.rectangle((0, py0, WIDTH, FOOTER_H), fill=(26, 35, 48, 255))
    global_idx = INTRO_FRAMES + frame_idx
    prog_w = int(round((global_idx + 1) / total_all * WIDTH))
    s_intro = int(round(INTRO_FRAMES / total_all * WIDTH))
    s1 = int(round((INTRO_FRAMES + ACT1_END) / total_all * WIDTH))
    s2 = int(round((INTRO_FRAMES + ACT2_END) / total_all * WIDTH))
    s3 = int(round((INTRO_FRAMES + clip_total) / total_all * WIDTH))

    d.rectangle((0, py0, min(prog_w, s_intro), FOOTER_H), fill=(*DIM, 255))
    if prog_w > s_intro:
        d.rectangle((s_intro, py0, min(prog_w, s1), FOOTER_H), fill=(*CYAN, 255))
    if prog_w > s1:
        d.rectangle((s1, py0, min(prog_w, s2), FOOTER_H), fill=(*VIOLET, 255))
    if prog_w > s2:
        d.rectangle((s2, py0, min(prog_w, s3), FOOTER_H), fill=(*CORAL, 255))

    for sx in (s_intro, s1, s2, s3):
        d.rectangle((sx - 1, py0, sx + 1, FOOTER_H), fill=(*BG, 255))

    canvas.paste(ov, (0, y0), ov)


# ---------------------------------------------------------------------------
# OLS Calibration Plot renderer (2x supersampled)
# ---------------------------------------------------------------------------
def build_plot_card(
    frames: list[dict],
    frame_idx: int,
    width: int = A3_RIGHT_W,
    height: int = A3_RIGHT_H,
) -> Image.Image:
    ss = 2
    img = Image.new("RGBA", (width * ss, height * ss), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)

    d.rounded_rectangle(
        (0, 0, width * ss - 1, height * ss - 1),
        radius=16 * ss,
        fill=(*CARD_BG, 246),
        outline=(*BORDER, 255),
        width=ss,
    )

    f_title = FONTS.get("sans_bold", 17 * ss)
    f_sub = FONTS.get("sans_reg", 12 * ss)
    f_leg = FONTS.get("mono_reg", 11 * ss)
    f_tick = FONTS.get("mono_reg", 11 * ss)
    f_axis = FONTS.get("sans_bold", 12 * ss)
    f_stat = FONTS.get("mono_reg", 11 * ss)

    draw_text_left(d, 26 * ss, 26 * ss, "Stereo Parallax Model", f_title, TEXT)
    draw_text_left(d, 26 * ss, 46 * ss, "OLS displacement fit vs inverse depth (live)", f_sub, MUTED)

    leg_x = (width - 26) * ss
    dy_lbl = "dy = 0.0036 − 0.1189·d"
    dx_lbl = "dx = 0.0026 + 0.0559·d"
    lw_y = d.textlength(dy_lbl, font=f_leg)
    draw_text_right(d, leg_x, 46 * ss, dy_lbl, f_leg, CYAN)
    d.line((leg_x - lw_y - 22 * ss, 46 * ss, leg_x - lw_y - 8 * ss, 46 * ss), fill=CYAN, width=3 * ss)
    lw_x = d.textlength(dx_lbl, font=f_leg)
    draw_text_right(d, leg_x, 26 * ss, dx_lbl, f_leg, CORAL)
    d.line((leg_x - lw_x - 22 * ss, 26 * ss, leg_x - lw_x - 8 * ss, 26 * ss), fill=CORAL, width=3 * ss)

    px0, py0 = 76 * ss, 72 * ss
    px1, py1 = (width - 28) * ss, (height - 86) * ss
    pw, ph = px1 - px0, py1 - py0

    d_min, d_max = 0.036, 0.112
    y_min, y_max = -0.074, 0.074

    def tx(dv: float) -> float:
        return px0 + (dv - d_min) / (d_max - d_min) * pw

    def ty(yv: float) -> float:
        return py1 - (yv - y_min) / (y_max - y_min) * ph

    d.rounded_rectangle((px0, py0, px1, py1), radius=8 * ss, fill=(*WELL_BG, 255), outline=(*BORDER_SOFT, 255), width=ss)

    band_ov = Image.new("RGBA", img.size, (0, 0, 0, 0))
    bd = ImageDraw.Draw(band_ov)
    for intercept, slope, col in (
        (DX_INTERCEPT, DX_SLOPE, CORAL),
        (DY_INTERCEPT, DY_SLOPE, CYAN),
    ):
        pts_top = [
            (tx(d_min), clamp(ty(intercept + slope * d_min + BAND_HALF), py0, py1)),
            (tx(d_max), clamp(ty(intercept + slope * d_max + BAND_HALF), py0, py1)),
        ]
        pts_bot = [
            (tx(d_max), clamp(ty(intercept + slope * d_max - BAND_HALF), py0, py1)),
            (tx(d_min), clamp(ty(intercept + slope * d_min - BAND_HALF), py0, py1)),
        ]
        bd.polygon(pts_top + pts_bot, fill=(*col, 18))
        for seg_y_sign in (1.0, -1.0):
            ya = clamp(ty(intercept + slope * d_min + seg_y_sign * BAND_HALF), py0, py1)
            yb = clamp(ty(intercept + slope * d_max + seg_y_sign * BAND_HALF), py0, py1)
            steps = 22
            for s in range(0, steps, 2):
                t0, t1 = s / steps, (s + 1) / steps
                bd.line(
                    (lerp(px0, px1, t0), lerp(ya, yb, t0), lerp(px0, px1, t1), lerp(ya, yb, t1)),
                    fill=(*col, 72),
                    width=ss,
                )
    img = Image.alpha_composite(img, band_ov)
    d = ImageDraw.Draw(img)

    for dv in (0.04, 0.06, 0.08, 0.10):
        gx = tx(dv)
        d.line((gx, py0, gx, py1), fill=(*GRID, 255), width=ss)
        draw_text_centered(d, gx, py1 + 14 * ss, f"{dv:.2f}", f_tick, MUTED)

    for yv in (-0.06, -0.04, -0.02, 0.00, 0.02, 0.04, 0.06):
        gy = ty(yv)
        is_zero = abs(yv) < 1e-9
        d.line((px0, gy, px1, gy), fill=(62, 79, 102, 255) if is_zero else (*GRID, 255), width=2 * ss if is_zero else ss)
        lbl = " 0.00" if is_zero else f"{yv:+.2f}"
        draw_text_right(d, px0 - 10 * ss, gy, lbl, f_tick, TEXT if is_zero else MUTED)

    draw_text_right(d, px1 - 10 * ss, py0 + 13 * ss, "±0.06 tolerance band", FONTS.get("sans_reg", 10 * ss), DIM)
    draw_text_centered(d, (px0 + px1) / 2, py1 + 33 * ss, "Inverse Depth  d_norm", f_axis, MUTED)

    yt_img = Image.new("RGBA", (150 * ss, 24 * ss), (0, 0, 0, 0))
    yd = ImageDraw.Draw(yt_img)
    draw_text_centered(yd, 75 * ss, 12 * ss, "Parallax  dx, dy", f_axis, MUTED)
    yt_rot = yt_img.rotate(90, expand=True)
    img.paste(yt_rot, (8 * ss, int((py0 + py1) / 2 - yt_rot.size[1] / 2)), yt_rot)

    cur = frames[frame_idx]
    cur_x = clamp(tx(cur["d_norm"]), px0, px1)
    d.line((cur_x, py0 + 2 * ss, cur_x, py1 - 2 * ss), fill=(255, 255, 255, 34), width=ss)

    for intercept, slope, col in (
        (DX_INTERCEPT, DX_SLOPE, CORAL),
        (DY_INTERCEPT, DY_SLOPE, CYAN),
    ):
        d.line(
            (tx(d_min), ty(intercept + slope * d_min), tx(d_max), ty(intercept + slope * d_max)),
            fill=(*col, 235),
            width=int(2.5 * ss),
        )

    pts_ov = Image.new("RGBA", img.size, (0, 0, 0, 0))
    pd = ImageDraw.Draw(pts_ov)
    for i in range(frame_idx):
        f = frames[i]
        fx = clamp(tx(f["d_norm"]), px0 + 2 * ss, px1 - 2 * ss)
        fy_x = clamp(ty(f["dx"]), py0 + 2 * ss, py1 - 2 * ss)
        fy_y = clamp(ty(f["dy"]), py0 + 2 * ss, py1 - 2 * ss)
        age = frame_idx - i
        alpha = 185 if age < 14 else (120 if age < 45 else 82)
        r = 3.2 * ss if age < 14 else 2.5 * ss
        pd.ellipse((fx - r, fy_x - r, fx + r, fy_x + r), fill=(*CORAL, alpha))
        pd.ellipse((fx - r, fy_y - r, fx + r, fy_y + r), fill=(*CYAN, alpha))

    cy_dx = clamp(ty(cur["dx"]), py0 + 2 * ss, py1 - 2 * ss)
    cy_dy = clamp(ty(cur["dy"]), py0 + 2 * ss, py1 - 2 * ss)
    close_pts = abs(cy_dx - cy_dy) < 6 * ss
    for cy_pt, col, is_first in ((cy_dx, CORAL, True), (cy_dy, CYAN, False)):
        r_outer = (12 if (close_pts and not is_first) else 10) * ss
        r_mid = 7 * ss
        r_in = 4.2 * ss
        pd.ellipse((cur_x - r_outer, cy_pt - r_outer, cur_x + r_outer, cy_pt + r_outer), fill=(*col, 40))
        pd.ellipse((cur_x - r_mid, cy_pt - r_mid, cur_x + r_mid, cy_pt + r_mid), outline=(*WHITE, 230), width=int(1.6 * ss))
        if close_pts and not is_first:
            pd.pieslice((cur_x - r_in, cy_pt - r_in, cur_x + r_in, cy_pt + r_in), start=180, end=360, fill=(*CYAN, 255))
            pd.pieslice((cur_x - r_in, cy_pt - r_in, cur_x + r_in, cy_pt + r_in), start=0, end=180, fill=(*CORAL, 255))
        else:
            pd.ellipse((cur_x - r_in, cy_pt - r_in, cur_x + r_in, cy_pt + r_in), fill=(*col, 255))

    img = Image.alpha_composite(img, pts_ov)
    d = ImageDraw.Draw(img)

    sy = (height - 21) * ss
    d.line((26 * ss, (height - 39) * ss, (width - 26) * ss, (height - 39) * ss), fill=(*BORDER_SOFT, 255), width=ss)
    n_pts = frame_idx + 1
    inliers = sum(
        1 for i in range(n_pts)
        if abs(frames[i]["dx"] - (DX_INTERCEPT + DX_SLOPE * frames[i]["d_norm"])) <= BAND_HALF
        and abs(frames[i]["dy"] - (DY_INTERCEPT + DY_SLOPE * frames[i]["d_norm"])) <= BAND_HALF
    )
    inlier_pct = 100.0 * inliers / n_pts
    draw_text_left(d, 26 * ss, sy, f"SAMPLES  {n_pts:03d}/{len(frames)}", f_stat, MUTED)
    draw_text_centered(d, width * ss / 2, sy, f"LIVE  dx {cur['dx']:+.4f}   dy {cur['dy']:+.4f}", f_stat, TEXT)
    draw_text_right(d, (width - 26) * ss, sy, f"INLIERS  {inlier_pct:.0f}%", f_stat, GREEN)

    return img.resize((width, height), resample=Image.Resampling.LANCZOS)


# ---------------------------------------------------------------------------
# Overlay annotation helper
# ---------------------------------------------------------------------------
def draw_overlay_annotations(
    canvas: Image.Image,
    vp_x: int,
    vp_y: int,
    vp_size: int,
    meta: dict,
    ox: int,
    oy: int,
    alpha: float = 1.0,
) -> None:
    if alpha <= 0.02:
        return
    ov = Image.new("RGBA", (vp_size, vp_size), (0, 0, 0, 0))
    d = ImageDraw.Draw(ov)
    cx, cy = vp_size / 2.0, vp_size / 2.0

    a_grid = int(52 * alpha)
    d.line((cx, 18, cx, vp_size - 18), fill=(255, 255, 255, a_grid), width=1)
    d.line((18, cy, vp_size - 18, cy), fill=(255, 255, 255, a_grid), width=1)

    d_t = clamp((meta["d_norm"] - 0.04) / 0.07, 0.0, 1.0)
    ring_r = lerp(78.0, 146.0, d_t)
    d.ellipse(
        (cx - ring_r - 3, cy - ring_r - 3, cx + ring_r + 3, cy + ring_r + 3),
        outline=(*CYAN, int(38 * alpha)),
        width=5,
    )
    d.ellipse(
        (cx - ring_r, cy - ring_r, cx + ring_r, cy + ring_r),
        outline=(*CYAN, int(145 * alpha)),
        width=1,
    )

    draw_reticle_brackets(d, 0, 0, vp_size, vp_size, (*WHITE, int(175 * alpha)), length=20, pad=12, width=2)

    tx, ty = cx + ox, cy + oy
    mag = math.hypot(ox, oy)
    d.ellipse((cx - 5, cy - 5, cx + 5, cy + 5), fill=(*CYAN, int(240 * alpha)), outline=(*BG, int(230 * alpha)), width=1)

    if mag >= 1.5:
        ux, uy = ox / mag, oy / mag
        px, py = -uy, ux
        d.line((cx, cy, tx, ty), fill=(0, 0, 0, int(170 * alpha)), width=5)
        d.line((cx, cy, tx, ty), fill=(*WHITE, int(250 * alpha)), width=2)
        head_len = min(10.0, max(5.5, mag * 0.65))
        head_w = head_len * 0.55
        if mag > 5.0:
            base_x = tx - ux * head_len
            base_y = ty - uy * head_len
            d.polygon(
                [(tx, ty), (base_x + px * head_w, base_y + py * head_w), (base_x - px * head_w, base_y - py * head_w)],
                fill=(*CORAL, int(255 * alpha)),
                outline=(*BG, int(200 * alpha)),
            )
        else:
            d.ellipse((tx - 4.5, ty - 4.5, tx + 4.5, ty + 4.5), fill=(*CORAL, int(255 * alpha)), outline=(*WHITE, int(230 * alpha)), width=1)
    else:
        d.ellipse((tx - 4, ty - 4, tx + 4, ty + 4), fill=(*CORAL, int(220 * alpha)))

    f_vec = FONTS.get("mono_bold", 11)
    vec_lbl = f"Δx {meta['dx']:+.4f}   Δy {meta['dy']:+.4f}"
    vw = d.textlength(vec_lbl, font=f_vec) + 20
    d.rounded_rectangle(
        (20, 20, 20 + vw, 44),
        radius=12,
        fill=(14, 19, 27, int(214 * alpha)),
        outline=(*BORDER, int(215 * alpha)),
        width=1,
    )
    draw_text_left(d, 30, 32, vec_lbl, f_vec, (*WHITE, int(255 * alpha)))

    d_lbl = f"d {meta['d_norm']:.4f}"
    dw = d.textlength(d_lbl, font=f_vec) + 20
    d.rounded_rectangle(
        (vp_size - 20 - dw, 20, vp_size - 20, 44),
        radius=12,
        fill=(14, 19, 27, int(214 * alpha)),
        outline=(*CYAN, int(140 * alpha)),
        width=1,
    )
    draw_text_left(d, vp_size - 20 - dw + 10, 32, d_lbl, f_vec, (*CYAN, int(255 * alpha)))

    canvas.paste(ov, (vp_x, vp_y), ov)


# ---------------------------------------------------------------------------
# Act renderers
# ---------------------------------------------------------------------------
def render_act1(base_bg: Image.Image, rgb_64: Image.Image, ir_64: Image.Image) -> Image.Image:
    canvas = base_bg.copy()
    cards = [
        (A1_LEFT_CX,  "RGB CAMERA",       "YUYV 640×480", "Natural light reflectance", CORAL, LUT_A1_RGB, rgb_64),
        (A1_RIGHT_CX, "850 nm IR CAMERA", "GREY 640×360", "Active 850nm illumination", CYAN,  LUT_A1_IR,  ir_64),
    ]

    f_hdr = FONTS.get("sans_bold", 14)
    f_spec = FONTS.get("mono_reg", 11)
    f_cap = FONTS.get("sans_reg", 13)

    for cx, title, spec, caption, accent, lut, gray_img in cards:
        x0 = cx - A1_CARD_W // 2
        y0 = A1_CARD_Y
        draw_card(canvas, x0, y0, A1_CARD_W, A1_CARD_H, radius=18, border_color=BORDER)

        card_ov = Image.new("RGBA", (A1_CARD_W, A1_CARD_H), (0, 0, 0, 0))
        cd = ImageDraw.Draw(card_ov)
        dot_cy = 27
        cd.ellipse((24, dot_cy - 5, 34, dot_cy + 5), fill=(*accent, 255))
        draw_text_left(cd, 44, dot_cy, title, f_hdr, TEXT)
        draw_pill(
            cd,
            A1_CARD_W - 22,
            dot_cy,
            spec,
            f_spec,
            bg_rgba=(accent[0], accent[1], accent[2], 28),
            border_rgba=(accent[0], accent[1], accent[2], 125),
            text_rgb=accent,
            pad_x=10,
            height=24,
            align="right",
        )
        draw_text_centered(cd, A1_CARD_W // 2, A1_CARD_H - 23, caption, f_cap, MUTED)
        canvas.paste(card_ov, (x0, y0), card_ov)

        vx = cx - A1_VP // 2
        vy = A1_VP_CY - A1_VP // 2
        feed = upscale_feed(gray_img, A1_VP).convert("RGB").point(lut)
        paste_rounded(canvas, feed, vx, vy, radius=12, border_color=accent, border_width=2)

        ov = Image.new("RGBA", (A1_VP, A1_VP), (0, 0, 0, 0))
        od = ImageDraw.Draw(ov)
        draw_reticle_brackets(od, 0, 0, A1_VP, A1_VP, (*accent, 210), length=20, pad=12, width=2)
        canvas.paste(ov, (vx, vy), ov)

    mid_x = WIDTH // 2
    mid_y = A1_VP_CY
    ov = Image.new("RGBA", (60, 60), (0, 0, 0, 0))
    od = ImageDraw.Draw(ov)
    od.line((0, 30, 60, 30), fill=(*MUTED, 140), width=1)
    od.ellipse((14, 14, 46, 46), fill=(*CARD_BG, 248), outline=(*BORDER, 255), width=1)
    od.line((23, 30, 37, 30), fill=(*TEXT, 240), width=2)
    od.polygon([(20, 30), (25, 26.5), (25, 33.5)], fill=(*TEXT, 240))
    od.polygon([(40, 30), (35, 26.5), (35, 33.5)], fill=(*TEXT, 240))
    canvas.paste(ov, (mid_x - 30, mid_y - 30), ov)
    return canvas


def draw_overlay_card_chrome(canvas: Image.Image, alpha: float = 1.0) -> None:
    ov = Image.new("RGBA", (A3_LEFT_W, A3_LEFT_H), (0, 0, 0, 0))
    d = ImageDraw.Draw(ov)
    a255 = int(255 * alpha)

    draw_text_left(d, 24, 27, "Cross-Spectral Overlay", FONTS.get("sans_bold", 16), (*TEXT, a255))
    draw_pill(
        d,
        A3_LEFT_W - 24,
        27,
        "Parallax exaggerated",
        FONTS.get("sans_reg", 11),
        bg_rgba=(249, 115, 82, int(24 * alpha)),
        border_rgba=(249, 115, 82, int(105 * alpha)),
        text_rgb=CORAL,
        pad_x=10,
        height=23,
        align="right",
    )

    ly = A3_LEFT_H - 22
    items = [(CYAN, "850nm IR"), (CORAL, "RGB"), (WHITE, "Aligned")]
    f_leg = FONTS.get("sans_reg", 12)
    widths = [18 + d.textlength(lbl, font=f_leg) for _, lbl in items]
    sep_w = 24
    total_w = sum(widths) + sep_w * (len(items) - 1)
    x = (A3_LEFT_W - total_w) / 2.0
    for i, ((col, lbl), iw) in enumerate(zip(items, widths)):
        if i > 0:
            draw_text_centered(d, x - sep_w / 2.0, ly, "•", f_leg, (*DIM, a255))
        d.ellipse((x, ly - 5, x + 10, ly + 5), fill=(*col, a255))
        draw_text_left(d, x + 16, ly, lbl, f_leg, (*MUTED, a255))
        x += iw + sep_w

    canvas.paste(ov, (A3_LEFT_X, A3_LEFT_Y), ov)


def render_act2(
    base_bg: Image.Image,
    frames: list[dict],
    frame_idx: int,
    rgb_64: Image.Image,
    ir_64: Image.Image,
) -> Image.Image:
    canvas = base_bg.copy()
    raw_t = (frame_idx - ACT1_END) / float(ACT2_END - ACT1_END - 1)
    t = ease_in_out_cubic(raw_t)
    t_slide = ease_in_out_cubic(clamp(raw_t / 0.78, 0.0, 1.0))
    t_color = ease_in_out_cubic(clamp((raw_t - 0.08) / 0.72, 0.0, 1.0))
    meta = frames[frame_idx]

    vp = int(round(lerp(A1_VP, A3_VP, t_slide)))
    rgb_cx = lerp(A1_LEFT_CX, A3_VP_CX, t_slide)
    ir_cx = lerp(A1_RIGHT_CX, A3_VP_CX, t_slide)
    cy = lerp(A1_VP_CY, A3_VP_CY, t_slide)

    card_out_a = clamp(1.0 - t * 2.2, 0.0, 1.0)
    card_in_a = clamp((raw_t - 0.30) / 0.48, 0.0, 1.0)

    if card_out_a > 0.02:
        for cx0 in (A1_LEFT_CX, A1_RIGHT_CX):
            draw_card(
                canvas,
                int(round(lerp(cx0, A3_VP_CX, t_slide) - A1_CARD_W / 2)),
                int(round(cy - 52 - A1_VP / 2)),
                A1_CARD_W,
                A1_CARD_H,
                radius=18,
                border_color=BORDER,
                alpha=card_out_a,
            )

    if card_in_a > 0.02:
        draw_card(canvas, A3_LEFT_X, A3_LEFT_Y, A3_LEFT_W, A3_LEFT_H, radius=16, border_color=BORDER, alpha=card_in_a)

    plot_raw = clamp((raw_t - 0.56) / 0.44, 0.0, 1.0)
    plot_a = ease_out_cubic(plot_raw)
    if plot_a > 0.02:
        plot_card = build_plot_card(frames, frame_idx)
        dy_slide = int(round((1.0 - plot_a) * 18))
        r, g, b, a = plot_card.split()
        a = a.point(lambda v: int(v * plot_a))
        plot_card = Image.merge("RGBA", (r, g, b, a))
        canvas.paste(plot_card, (A3_RIGHT_X, A3_RIGHT_Y + dy_slide), plot_card)

    rgb_up = upscale_feed(rgb_64, vp).convert("RGB")
    ir_up = upscale_feed(ir_64, vp).convert("RGB")
    rgb_blend = Image.blend(rgb_up.point(LUT_A1_RGB), rgb_up.point(LUT_FC_RGB), t_color)
    ir_blend = Image.blend(ir_up.point(LUT_A1_IR), ir_up.point(LUT_FC_IR), t_color)

    ox_full, oy_full = parallax_offset_px(meta["dx"], meta["dy"])
    ox = int(round(ox_full * t_color))
    oy = int(round(oy_full * t_color))

    rx0 = int(round(rgb_cx - vp / 2 + ox))
    ry0 = int(round(cy - vp / 2 + oy))
    ix0 = int(round(ir_cx - vp / 2))
    iy0 = int(round(cy - vp / 2))

    if t_slide < 0.08:
        paste_rounded(canvas, rgb_blend, rx0, ry0, radius=12, border_color=CORAL, border_width=2)
        paste_rounded(canvas, ir_blend, ix0, iy0, radius=12, border_color=CYAN, border_width=2)
    else:
        mask = make_rounded_mask(vp, 12)
        layer_r = Image.new("RGB", (WIDTH, HEIGHT), (0, 0, 0))
        layer_i = Image.new("RGB", (WIDTH, HEIGHT), (0, 0, 0))
        layer_r.paste(rgb_blend, (rx0, ry0), mask)
        layer_i.paste(ir_blend, (ix0, iy0), mask)
        combined = ImageChops.screen(layer_r, layer_i)

        mask_union = Image.new("L", (WIDTH, HEIGHT), 0)
        mask_union.paste(mask, (rx0, ry0))
        tmp_m = Image.new("L", (WIDTH, HEIGHT), 0)
        tmp_m.paste(mask, (ix0, iy0))
        mask_union = ImageChops.lighter(mask_union, tmp_m)

        dark_well = Image.new("RGB", (WIDTH, HEIGHT), WELL_BG)
        canvas.paste(ImageChops.lighter(dark_well, combined), (0, 0), mask_union)

        ov = Image.new("RGBA", (WIDTH, HEIGHT), (0, 0, 0, 0))
        od = ImageDraw.Draw(ov)
        b_alpha = int(lerp(235, 95, t_slide))
        od.rounded_rectangle((rx0, ry0, rx0 + vp - 1, ry0 + vp - 1), radius=12, outline=(*CORAL, b_alpha), width=2)
        od.rounded_rectangle((ix0, iy0, ix0 + vp - 1, iy0 + vp - 1), radius=12, outline=(*CYAN, b_alpha), width=2)
        canvas = Image.alpha_composite(canvas.convert("RGBA"), ov).convert("RGB")

    ui_a = clamp((raw_t - 0.68) / 0.32, 0.0, 1.0)
    if ui_a > 0.02:
        draw_overlay_card_chrome(canvas, ui_a)
        draw_overlay_annotations(canvas, A3_VP_CX - A3_VP // 2, A3_VP_CY - A3_VP // 2, A3_VP, meta, ox, oy, alpha=ui_a)

    lbl_out_a = clamp(1.0 - raw_t * 3.0, 0.0, 1.0)
    if lbl_out_a > 0.03:
        ov = Image.new("RGBA", (WIDTH, HEIGHT), (0, 0, 0, 0))
        od = ImageDraw.Draw(ov)
        a_txt = int(235 * lbl_out_a)
        for cx0, label, accent in ((A1_LEFT_CX, "RGB CAMERA", CORAL), (A1_RIGHT_CX, "850 nm IR CAMERA", CYAN)):
            tx = int(round(lerp(cx0, A3_VP_CX, t_slide)))
            ty = int(round(cy - 52 - A1_VP / 2 + 27))
            draw_text_centered(od, tx, ty, label, FONTS.get("sans_bold", 13), (*accent, a_txt))
        canvas = Image.alpha_composite(canvas.convert("RGBA"), ov).convert("RGB")

    return canvas


def render_act3(
    base_bg: Image.Image,
    frames: list[dict],
    frame_idx: int,
    rgb_64: Image.Image,
    ir_64: Image.Image,
) -> Image.Image:
    canvas = base_bg.copy()
    meta = frames[frame_idx]

    draw_card(canvas, A3_LEFT_X, A3_LEFT_Y, A3_LEFT_W, A3_LEFT_H, radius=16, border_color=BORDER)
    draw_overlay_card_chrome(canvas, alpha=1.0)

    vp_x = A3_VP_CX - A3_VP // 2
    vp_y = A3_VP_CY - A3_VP // 2
    ir_up = upscale_feed(ir_64, A3_VP)
    rgb_up = upscale_feed(rgb_64, A3_VP)
    ox, oy = parallax_offset_px(meta["dx"], meta["dy"])
    overlay_img = build_false_color_overlay(ir_up, rgb_up, ox, oy)
    paste_rounded(canvas, overlay_img, vp_x, vp_y, radius=12, border_color=BORDER, border_width=1)
    draw_overlay_annotations(canvas, vp_x, vp_y, A3_VP, meta, ox, oy, alpha=1.0)

    plot_card = build_plot_card(frames, frame_idx)
    canvas.paste(plot_card, (A3_RIGHT_X, A3_RIGHT_Y), plot_card)
    return canvas


# ---------------------------------------------------------------------------
# Video encoder discovery
# ---------------------------------------------------------------------------
def pick_video_encoder() -> tuple[list[str], Path]:
    try:
        out = subprocess.check_output(
            ["ffmpeg", "-hide_banner", "-encoders"],
            stderr=subprocess.DEVNULL,
            text=True,
        )
    except (OSError, subprocess.SubprocessError):
        out = ""

    if " libx264 " in out:
        return (
            ["-c:v", "libx264", "-preset", "medium", "-crf", "19", "-pix_fmt", "yuv420p", "-movflags", "+faststart"],
            BUILD_DIR / "fastface_parallax_demo.mp4",
        )
    if " libopenh264 " in out:
        return (
            ["-c:v", "libopenh264", "-b:v", "3500k", "-pix_fmt", "yuv420p", "-movflags", "+faststart"],
            BUILD_DIR / "fastface_parallax_demo.mp4",
        )
    if " mpeg4 " in out:
        return (
            ["-c:v", "mpeg4", "-q:v", "3", "-pix_fmt", "yuv420p", "-movflags", "+faststart"],
            BUILD_DIR / "fastface_parallax_demo.mp4",
        )
    return (
        ["-c:v", "libvpx-vp9", "-crf", "28", "-b:v", "0", "-pix_fmt", "yuv420p"],
        BUILD_DIR / "fastface_parallax_demo.webm",
    )


# ---------------------------------------------------------------------------
# Main render loop
# ---------------------------------------------------------------------------
def main() -> int:
    if not META_PATH.is_file():
        print(f"error: metadata not found: {META_PATH}", file=sys.stderr)
        return 1

    data = json.loads(META_PATH.read_text(encoding="utf-8"))
    frames: list[dict] = data["frames"]
    clip_total = len(frames)
    total_all = INTRO_FRAMES + clip_total + OUTRO_FRAMES
    t0_ms = frames[0]["ts_ms"]

    BUILD_DIR.mkdir(parents=True, exist_ok=True)
    enc_args, out_path = pick_video_encoder()

    # Smooth EMA percentile bounds to prevent brightness flicker
    ir_lo_ema, ir_hi_ema = None, None
    rgb_lo_ema, rgb_hi_ema = None, None
    bounds: list[tuple[tuple[float, float], tuple[float, float]]] = []
    alpha_ema = 0.22
    for f in frames:
        ir_lo, ir_hi = percentile_bounds((CLIP_DIR / f["ir_file"]).read_bytes(), 0.02, 0.985)
        rgb_lo, rgb_hi = percentile_bounds((CLIP_DIR / f["rgb_file"]).read_bytes(), 0.015, 0.99)
        if ir_lo_ema is None:
            ir_lo_ema, ir_hi_ema = ir_lo, ir_hi
            rgb_lo_ema, rgb_hi_ema = rgb_lo, rgb_hi
        else:
            ir_lo_ema = lerp(ir_lo_ema, ir_lo, alpha_ema)
            ir_hi_ema = lerp(ir_hi_ema, ir_hi, alpha_ema)
            rgb_lo_ema = lerp(rgb_lo_ema, rgb_lo, alpha_ema)
            rgb_hi_ema = lerp(rgb_hi_ema, rgb_hi, alpha_ema)
        bounds.append(((ir_lo_ema, ir_hi_ema), (rgb_lo_ema, rgb_hi_ema)))

    base_bg = make_background()
    intro_static = build_intro_frame(make_intro_background())
    outro_static = build_outro_frame(make_intro_background())

    cmd = [
        "ffmpeg", "-y", "-hide_banner", "-loglevel", "error",
        "-f", "rawvideo", "-pix_fmt", "rgb24",
        "-s", f"{WIDTH}x{HEIGHT}", "-r", str(FPS),
        "-i", "-",
        *enc_args,
        str(out_path),
    ]
    print(
        f"Rendering {total_all} frames ({INTRO_FRAMES} intro + {clip_total} clip + {OUTRO_FRAMES} outro) "
        f"{WIDTH}x{HEIGHT}@{FPS}fps -> {out_path.relative_to(REPO_ROOT)}"
    )
    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE)
    assert proc.stdin is not None

    try:
        # 1. Intro Card (2.0 s)
        for i in range(INTRO_FRAMES):
            canvas = render_intro(intro_static, i, total_all)
            if i == INTRO_KEYFRAME:
                kf_path = BUILD_DIR / "demo_intro.png"
                canvas.save(kf_path, format="PNG")
                print(f"  saved keyframe {kf_path.relative_to(REPO_ROOT)} (intro frame {i})")
            proc.stdin.write(canvas.tobytes())

        # 2. Main Calibration Clip (Acts 1-3, 235 frames)
        for i, meta in enumerate(frames):
            (ir_lo, ir_hi), (rgb_lo, rgb_hi) = bounds[i]
            ir_64 = load_frame_gray(CLIP_DIR / meta["ir_file"], ir_lo, ir_hi, gamma=0.84)
            rgb_64 = load_frame_gray(CLIP_DIR / meta["rgb_file"], rgb_lo, rgb_hi, gamma=0.92)

            if i < ACT1_END:
                canvas = render_act1(base_bg, rgb_64, ir_64)
            elif i < ACT2_END:
                canvas = render_act2(base_bg, frames, i, rgb_64, ir_64)
            else:
                canvas = render_act3(base_bg, frames, i, rgb_64, ir_64)

            draw_header(canvas, meta)
            draw_maneuver_callout(canvas, meta, i)
            draw_footer(canvas, i, clip_total, total_all, meta, t0_ms)

            if i in CLIP_KEYFRAMES:
                kf_path = BUILD_DIR / CLIP_KEYFRAMES[i]
                canvas.save(kf_path, format="PNG")
                print(f"  saved keyframe {kf_path.relative_to(REPO_ROOT)} (clip frame {i})")

            proc.stdin.write(canvas.tobytes())

        # 3. Outro Runtime Pipeline Card (3.0 s)
        for i in range(OUTRO_FRAMES):
            canvas = render_outro(outro_static, i, total_all)
            if i == OUTRO_KEYFRAME:
                kf_path = BUILD_DIR / "demo_outro_pipeline.png"
                canvas.save(kf_path, format="PNG")
                print(f"  saved keyframe {kf_path.relative_to(REPO_ROOT)} (outro frame {i})")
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
