#!/usr/bin/env python3
"""Generate deterministic 16-gray 4-bit indexed PNG User Guide pages (684x1040).

Usage:
    python tools/generate_guide_images.py

Embeds real COM21 Bloom UI captures from assets/guide/captures/{zh,en}_*.png
with E-Ink ink-darkening optimization, rasterizes authentic MingCute / RemixIcon
SVG assets directly from the repository using PyMuPDF (fitz) at 2x supersampled
resolution, and renders high-contrast large typography tailored for a 4.7" 297 PPI
reflective E-Ink display.

Outputs 16 pure-ASCII PNG files into assets/guide/:
    zh_01.png .. zh_08.png
    en_01.png .. en_08.png
"""

from __future__ import annotations

import math
import struct
import sys
import zlib
from pathlib import Path
from typing import Callable, Sequence

import fitz
from PIL import Image, ImageChops, ImageDraw, ImageFilter, ImageFont, ImageOps

REPO_ROOT = Path(__file__).resolve().parent.parent
FONT_PATH = REPO_ROOT / "font" / "MiSans-Normal.ttf"
CAPTURES_DIR = REPO_ROOT / "assets" / "guide" / "captures"
OUT_DIR = REPO_ROOT / "assets" / "guide"

WIDTH = 684
HEIGHT = 1040
SS = 2  # 2x supersampling for crisp anti-aliased geometry & optical weights

# Bloom Mobile 16-gray zero-dither high-contrast E-Ink palette (exact multiples of 0x11).
PAPER = 0xFF
SURFACE_LOW = 0xEE
SURFACE_MID = 0xDD
DIVIDER = 0x88      # Clearly visible divider on reflective E-Ink
INNER_FRAME = 0x66  # Crisp hairline inner screen boundary
BORDER = 0x33       # Strong card border
INK_DARK = 0x22     # High-contrast dark ink for secondary diagram marks
INK_BODY = 0x11     # Near-black solid ink for ALL body descriptions
INK = 0x00          # Pure solid black for headings, icons, frames & key labels

# Layout grid constants (1x logical pixels on 684x1040 native viewport).
MARGIN_X = 36
CONTENT_W = WIDTH - 2 * MARGIN_X  # 612px
STAGE_X = MARGIN_X
STAGE_Y = 90
STAGE_W = CONTENT_W
STAGE_H = 440       # y = 90..530
LIST_TOP_Y = 548
LIST_BOTTOM_Y = 1024

# Strict size budgets (16 pages combined).
MAX_TOTAL_RAW_BYTES = 650 * 1024
MAX_TOTAL_LFS_BYTES = 700 * 1024
LFS_BLOCK_SIZE = 4096

# Punctuation rules for clean CJK line wrapping (keep ASCII words/URLs atomic).
NO_LINE_START = set("，。、；：！？》」】）·—…")
NO_LINE_END = set("《「【（")

# Authentic repository MingCute, RemixIcon & official Bloom control SVG paths.
ICON_UNLOCK = "assets/icons/mingcute/system/unlock.svg"
ICON_STORAGE = "assets/icons/remix/sd_card_mini.svg"
ICON_USB = "assets/icons/mingcute/devices/usb.svg"
ICON_WIFI_FILLED = "assets/icons/mingcute/filled/devices/wifi.svg"
ICON_BT = "assets/icons/mingcute/devices/bluetooth.svg"
ICON_HEADSET = "assets/icons/mingcute/media/headphone.svg"
ICON_FLASH_FILLED = "assets/icons/mingcute/filled/devices/flash.svg"
ICON_NAV_BACK = "assets/icons/mingcute/arrow/left.svg"
ICON_NAV_HOME = "assets/icons/mingcute/buildings/home_1.svg"
ICON_NAV_RECENT = "assets/icons/mingcute/files/copy_2.svg"
ICON_BOOK = "assets/icons/mingcute/education/book_2.svg"
ICON_MUSIC = "assets/icons/mingcute/media/music.svg"
ICON_PHOTO = "assets/icons/mingcute/files/photo_album.svg"
ICON_UPLOAD = "assets/portal/icons/upload.svg"
ICON_TRANSFER = "assets/icons/mingcute/arrow/transfer.svg"
ICON_SETTINGS_6 = "assets/icons/mingcute/system/settings_6.svg"
ICON_MIC = "assets/icons/mingcute/media/mic.svg"
ICON_WEATHER = "assets/icons/mingcute/weather/sun_cloudy.svg"
ICON_AI_ASSISTANT = "modules/ai_demo/assets/controls/assistant.svg"
ICON_AI_MIC = "modules/ai_demo/assets/controls/microphone.svg"
ICON_AI_GLOBE = "modules/ai_demo/assets/controls/globe.svg"
ICON_AI_SPEAKER = "modules/ai_demo/assets/controls/speaker.svg"

# E-Ink screenshot darkening LUT: preserves pure white (#FF) & light card fills (#EE),
# while strengthening thin scaled-down borders, icons, and text strokes for E-Ink.
SCREEN_INK_LUT = [min(255, int(round(255.0 * ((v / 255.0) ** 1.55)))) for v in range(256)]


class FontCache:
    def __init__(self, path: Path) -> None:
        if not path.is_file():
            raise FileNotFoundError(f"Missing repository font: {path}")
        self._path = str(path)
        self._cache: dict[int, ImageFont.FreeTypeFont] = {}

    def get(self, size_1x: float) -> ImageFont.FreeTypeFont:
        px = max(1, int(round(size_1x * SS)))
        if px not in self._cache:
            self._cache[px] = ImageFont.truetype(self._path, px)
        return self._cache[px]


class IconBank:
    """Deterministic rasterizer & optical-centering cache for repo SVG icons."""

    def __init__(self, repo_root: Path) -> None:
        self._root = repo_root
        self._cache: dict[tuple[str, int, bool, float, bool], Image.Image] = {}

    @staticmethod
    def _rasterize_svg_alpha(svg_bytes: bytes, render_px: int) -> Image.Image:
        doc = fitz.open(stream=svg_bytes, filetype="svg")
        try:
            page = doc[0]
            dim = max(page.rect.width, page.rect.height, 1.0)
            scale = render_px / dim
            pm = page.get_pixmap(matrix=fitz.Matrix(scale, scale), alpha=True)
            rgba = Image.frombytes("RGBA", (pm.width, pm.height), pm.samples)
            return rgba.getchannel("A")
        finally:
            doc.close()

    def get_mask(
        self,
        rel_path: str,
        size_1x: float,
        *,
        slash: bool = False,
        rotate: float = 0.0,
        from_luma: bool = False,
    ) -> Image.Image:
        target_px = max(8, int(round(size_1x * SS)))
        key = (rel_path, target_px, slash, round(rotate, 2), from_luma)
        cached = self._cache.get(key)
        if cached is not None:
            return cached

        full_path = self._root / rel_path
        if not full_path.is_file():
            raise FileNotFoundError(f"Missing repository icon asset: {full_path}")

        if from_luma or full_path.suffix.lower() == ".png":
            with Image.open(full_path) as raw_im:
                if from_luma:
                    alpha = ImageOps.invert(raw_im.convert("L"))
                else:
                    alpha = raw_im.convert("RGBA").getchannel("A")
        else:
            render_px = max(64, target_px * 2)
            alpha = self._rasterize_svg_alpha(full_path.read_bytes(), render_px)
            if slash:
                def mk_slash(w: float) -> bytes:
                    return (
                        '<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" '
                        'viewBox="0 0 24 24" fill="none">'
                        f'<line x1="3.4" y1="3.4" x2="20.6" y2="20.6" stroke="#000" '
                        f'stroke-width="{w}" stroke-linecap="round"/></svg>'
                    ).encode("ascii")

                gap = self._rasterize_svg_alpha(mk_slash(4.6), render_px).resize(
                    alpha.size, Image.Resampling.BILINEAR
                )
                sl = self._rasterize_svg_alpha(mk_slash(2.1), render_px).resize(
                    alpha.size, Image.Resampling.BILINEAR
                )
                inv_gap = ImageOps.invert(gap)
                cut = ImageChops.multiply(alpha, inv_gap)
                alpha = ImageChops.screen(cut, sl)

        if abs(rotate) > 1e-3:
            alpha = alpha.rotate(rotate, resample=Image.Resampling.BICUBIC, expand=True)

        bbox = alpha.getbbox()
        if bbox is None:
            raise ValueError(f"Icon rendered empty: {rel_path}")
        trimmed = alpha.crop(bbox)
        tw, th = trimmed.size
        scale = target_px / max(tw, th)
        nw = max(1, int(round(tw * scale)))
        nh = max(1, int(round(th * scale)))
        mask = trimmed.resize((nw, nh), Image.Resampling.LANCZOS)
        self._cache[key] = mask
        return mask


class Canvas:
    """2x supersampled grayscale drawing surface with 1x logical coordinates."""

    def __init__(self, fonts: FontCache, icons: IconBank) -> None:
        self.img = Image.new("L", (WIDTH * SS, HEIGHT * SS), PAPER)
        self.draw = ImageDraw.Draw(self.img)
        self.fonts = fonts
        self.icons = icons

    @staticmethod
    def s(v: float) -> int:
        return int(round(v * SS))

    @staticmethod
    def sw(w: float) -> int:
        return max(1, int(round(w * SS)))

    def icon(
        self,
        rel_path: str,
        cx: float,
        cy: float,
        size: float,
        color: int = INK,
        *,
        slash: bool = False,
        rotate: float = 0.0,
        from_luma: bool = False,
    ) -> None:
        """Composite an optically centered repository SVG icon."""
        mask = self.icons.get_mask(
            rel_path, size, slash=slash, rotate=rotate, from_luma=from_luma
        )
        mw, mh = mask.size
        px = int(round(cx * SS - mw / 2))
        py = int(round(cy * SS - mh / 2))
        self.img.paste(color, (px, py), mask)

    def rect(
        self,
        x0: float,
        y0: float,
        x1: float,
        y1: float,
        fill: int | None = None,
        outline: int | None = None,
        width: float = 1.0,
    ) -> None:
        self.draw.rectangle(
            [self.s(x0), self.s(y0), self.s(x1), self.s(y1)],
            fill=fill,
            outline=outline,
            width=self.sw(width) if outline is not None else 0,
        )

    def rrect(
        self,
        x0: float,
        y0: float,
        x1: float,
        y1: float,
        radius: float,
        fill: int | None = None,
        outline: int | None = None,
        width: float = 1.0,
    ) -> None:
        self.draw.rounded_rectangle(
            [self.s(x0), self.s(y0), self.s(x1), self.s(y1)],
            radius=self.s(radius),
            fill=fill,
            outline=outline,
            width=self.sw(width) if outline is not None else 0,
        )

    def circle(
        self,
        cx: float,
        cy: float,
        r: float,
        fill: int | None = None,
        outline: int | None = None,
        width: float = 1.0,
    ) -> None:
        self.draw.ellipse(
            [self.s(cx - r), self.s(cy - r), self.s(cx + r), self.s(cy + r)],
            fill=fill,
            outline=outline,
            width=self.sw(width) if outline is not None else 0,
        )

    def line(
        self,
        pts: Sequence[tuple[float, float]],
        fill: int = INK,
        width: float = 1.8,
    ) -> None:
        scaled = [(self.s(x), self.s(y)) for x, y in pts]
        self.draw.line(scaled, fill=fill, width=self.sw(width), joint="curve")

    def dashed_line(
        self,
        x0: float,
        y0: float,
        x1: float,
        y1: float,
        fill: int = BORDER,
        width: float = 1.8,
        dash: float = 6.0,
        gap: float = 4.5,
    ) -> None:
        dx, dy = x1 - x0, y1 - y0
        dist = math.hypot(dx, dy)
        if dist < 1e-3:
            return
        ux, uy = dx / dist, dy / dist
        pos = 0.0
        while pos < dist:
            seg_end = min(pos + dash, dist)
            self.line(
                [(x0 + ux * pos, y0 + uy * pos), (x0 + ux * seg_end, y0 + uy * seg_end)],
                fill=fill,
                width=width,
            )
            pos += dash + gap

    def text_width(self, text: str, size: float, bold: bool = False, bold_w: int = 1) -> float:
        font = self.fonts.get(size)
        sw = bold_w if bold else 0
        bbox = self.draw.textbbox((0, 0), text, font=font, stroke_width=sw)
        return (bbox[2] - bbox[0]) / SS

    def text(
        self,
        x: float,
        y: float,
        text: str,
        size: float,
        fill: int = INK,
        bold: bool = False,
        anchor: str = "la",
        bold_w: int = 1,
    ) -> None:
        font = self.fonts.get(size)
        sw = bold_w if bold else 0
        self.draw.text(
            (self.s(x), self.s(y)),
            text,
            font=font,
            fill=fill,
            anchor=anchor,
            stroke_width=sw,
            stroke_fill=fill if sw else None,
        )

    def text_centered(
        self,
        cx: float,
        cy: float,
        text: str,
        size: float,
        fill: int = INK,
        bold: bool = False,
        bold_w: int = 1,
    ) -> None:
        font = self.fonts.get(size)
        sw = bold_w if bold else 0
        bbox = self.draw.textbbox((0, 0), text, font=font, stroke_width=sw)
        tw = bbox[2] - bbox[0]
        th = bbox[3] - bbox[1]
        tx = self.s(cx) - tw / 2 - bbox[0]
        ty = self.s(cy) - th / 2 - bbox[1]
        self.draw.text(
            (round(tx), round(ty)),
            text,
            font=font,
            fill=fill,
            stroke_width=sw,
            stroke_fill=fill if sw else None,
        )

    def wrap_text(self, text: str, size: float, max_w: float, bold: bool = False) -> list[str]:
        """Wrap CJK and Latin text cleanly inside max_w (logical 1x px)."""
        if self.text_width(text, size, bold) <= max_w:
            return [text]

        tokens: list[str] = []
        buf = ""
        for ch in text:
            if ord(ch) > 0x2E80 or ch in NO_LINE_START or ch in NO_LINE_END:
                if buf:
                    tokens.append(buf)
                    buf = ""
                tokens.append(ch)
            elif ch == " ":
                if buf:
                    tokens.append(buf)
                    buf = ""
                tokens.append(" ")
            else:
                buf += ch
        if buf:
            tokens.append(buf)

        lines: list[str] = []
        current = ""
        for tok in tokens:
            if not current and tok == " ":
                continue
            candidate = current + tok
            if self.text_width(candidate.rstrip(), size, bold) <= max_w:
                current = candidate
            else:
                if current and tok in NO_LINE_START:
                    if len(current) > 1 and current[-1] != " ":
                        moved = current[-1]
                        lines.append(current[:-1].rstrip())
                        current = moved + tok
                        continue
                if current and current[-1] in NO_LINE_END and len(current) > 1:
                    moved = current[-1]
                    lines.append(current[:-1].rstrip())
                    current = moved + ("" if tok == " " else tok)
                    continue
                if current.strip():
                    lines.append(current.rstrip())
                current = "" if tok == " " else tok
        if current.strip():
            lines.append(current.rstrip())
        return lines

    def export_4bit_png(self, path: Path) -> None:
        # Exact 2x2 BOX downsampling eliminates LANCZOS ringing halos on E-Ink.
        down = self.img.resize((WIDTH, HEIGHT), Image.Resampling.BOX)
        # Quantize strictly to 16 gray indices 0..15 (exact multiples of 0x11).
        lut = [min(15, (v + 8) // 17) for v in range(256)]
        idx_bytes = down.point(lut).tobytes()

        # Pack 2 pixels per byte (MSB first) with PNG filter=0 (NONE) for
        # optimal 4-bit indexed compression and bit-for-bit determinism.
        stride = (WIDTH + 1) // 2
        raw = bytearray((stride + 1) * HEIGHT)
        dst = 0
        for y in range(HEIGHT):
            raw[dst] = 0
            dst += 1
            base = y * WIDTH
            for x in range(0, WIDTH, 2):
                hi = idx_bytes[base + x] & 0x0F
                lo = idx_bytes[base + x + 1] & 0x0F if x + 1 < WIDTH else 0
                raw[dst] = (hi << 4) | lo
                dst += 1

        def png_chunk(tag: bytes, payload: bytes) -> bytes:
            crc = zlib.crc32(tag + payload) & 0xFFFFFFFF
            return struct.pack(">I", len(payload)) + tag + payload + struct.pack(">I", crc)

        ihdr = struct.pack(">IIBBBBB", WIDTH, HEIGHT, 4, 3, 0, 0, 0)
        plte = bytes(g for i in range(16) for g in (i * 17, i * 17, i * 17))
        idat = zlib.compress(bytes(raw), level=9)
        png_data = (
            b"\x89PNG\r\n\x1a\n"
            + png_chunk(b"IHDR", ihdr)
            + png_chunk(b"PLTE", plte)
            + png_chunk(b"IDAT", idat)
            + png_chunk(b"IEND", b"")
        )
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(png_data)


# ---------------------------------------------------------------------------
# Real Screenshot Embedding & High-Contrast E-Ink Structural Helpers
# ---------------------------------------------------------------------------

def capture_file(lang: str, screen: str) -> Path:
    path = CAPTURES_DIR / f"{lang}_{screen}.png"
    if not path.is_file():
        raise FileNotFoundError(f"Missing real COM21 UI capture: {path}")
    return path


def draw_real_screen(
    c: Canvas,
    capture_path: Path,
    x: float,
    y: float,
    w: float,
    h: float,
    radius: float = 18.0,
    bezel: float = 7.0,
    show_keys: bool = False,
) -> tuple[float, float, float, float]:
    """Composite a real 684x1216 Bloom UI screenshot inside a crisp device frame.

    Applies high-resolution 2x LANCZOS scaling, mild unsharp detail retention,
    and an E-Ink ink-darkening curve so thin 1px dark strokes stay unmistakably
    black and crisp on a reflective E-Ink display.
    """
    # Outer Bloom device body with solid black outline and white bezel.
    c.rrect(x, y, x + w, y + h, radius, fill=PAPER, outline=INK, width=2.2)

    sx0, sy0 = x + bezel, y + bezel
    sx1, sy1 = x + w - bezel, y + h - bezel
    inner_r = max(6.0, radius - bezel)

    px0, py0 = c.s(sx0), c.s(sy0)
    px1, py1 = c.s(sx1), c.s(sy1)
    iw, ih = max(2, px1 - px0), max(2, py1 - py0)

    with Image.open(capture_path) as raw_im:
        gray = raw_im.convert("L")
        scaled = gray.resize((iw, ih), Image.Resampling.LANCZOS)
        # Preserve thin 1px UI lines & typography before darkening mid-tones.
        crisp = scaled.filter(ImageFilter.UnsharpMask(radius=0.8, percent=105, threshold=4))
        inked = crisp.point(SCREEN_INK_LUT)

    mask = Image.new("L", (iw, ih), 0)
    mdraw = ImageDraw.Draw(mask)
    mdraw.rounded_rectangle([0, 0, iw - 1, ih - 1], radius=c.s(inner_r), fill=255)
    c.img.paste(inked, (px0, py0), mask)

    # Crisp subtle inner screen boundary (frames white-background UI cleanly).
    c.rrect(sx0, sy0, sx1, sy1, inner_r, fill=None, outline=INNER_FRAME, width=1.1)

    if show_keys:
        kx = x + w
        c.rrect(kx, y + h * 0.16, kx + 6.0, y + h * 0.255, 2.5, fill=INK)
        c.rrect(kx, y + h * 0.34, kx + 6.0, y + h * 0.465, 2.5, fill=INK)
        c.rrect(kx, y + h * 0.50, kx + 6.0, y + h * 0.625, 2.5, fill=INK)

    return sx0, sy0, sx1, sy1


def draw_callout(
    c: Canvas,
    cx: float,
    cy: float,
    num: int,
    r: float = 15.0,
    halo: int = SURFACE_LOW,
) -> None:
    """High-contrast numbered black circle callout with crisp separation halo."""
    c.circle(cx, cy, r + 3.0, fill=halo)
    c.circle(cx, cy, r, fill=INK)
    c.text_centered(cx, cy - 0.5, str(num), 18.0, fill=PAPER, bold=True)


def draw_leader(
    c: Canvas,
    pts: Sequence[tuple[float, float]],
    dot_start: bool = True,
    color: int = INK,
    width: float = 2.0,
) -> None:
    c.line(pts, fill=color, width=width)
    if dot_start and pts:
        x0, y0 = pts[0]
        c.circle(x0, y0, 3.4, fill=INK)


def draw_arrow(
    c: Canvas,
    x0: float,
    y0: float,
    x1: float,
    y1: float,
    color: int = INK,
    width: float = 2.6,
    head: float = 8.5,
) -> None:
    c.line([(x0, y0), (x1, y1)], fill=color, width=width)
    angle = math.atan2(y1 - y0, x1 - x0)
    a1 = angle + math.radians(146)
    a2 = angle - math.radians(146)
    c.line(
        [
            (x1 + math.cos(a1) * head, y1 + math.sin(a1) * head),
            (x1, y1),
            (x1 + math.cos(a2) * head, y1 + math.sin(a2) * head),
        ],
        fill=color,
        width=width,
    )


def draw_bloom_battery(
    c: Canvas,
    cx: float,
    cy: float,
    w: float = 34.0,
    h: float = 18.0,
    level: float = 0.78,
    charging: bool = False,
) -> None:
    """Authentic Bloom status-bar battery shell paired with MingCute flash bolt."""
    x0, y0 = cx - w / 2, cy - h / 2
    c.rrect(x0, y0, x0 + w - 4, y0 + h, 3.5, fill=PAPER, outline=INK, width=2.0)
    c.rrect(x0 + w - 3.5, cy - h * 0.24, x0 + w + 0.5, cy + h * 0.24, 1.2, fill=INK)
    if charging:
        c.icon(ICON_FLASH_FILLED, cx - 2.0, cy, size=h * 0.72, color=INK)
    else:
        fill_w = max(3.0, (w - 11) * level)
        c.rrect(x0 + 3.5, y0 + 3.5, x0 + 3.5 + fill_w, y0 + h - 3.5, 1.5, fill=INK)


# ---------------------------------------------------------------------------
# Hero Stage Illustrations (8 Chapters, Real COM21 UI Captures + MingCute SVGs)
# ---------------------------------------------------------------------------

def draw_hero_01_keys(c: Canvas, lang: str) -> None:
    zh = lang == "zh"

    # Center Bloom device showing REAL lock screen (exact 9:16 inner screen 171x304)
    dx, dy, dw, dh = 248, 102, 185, 318
    draw_real_screen(c, capture_file(lang, "lock"), dx, dy, dw, dh, radius=20, bezel=7)

    # Right-edge tactile physical keys
    kx = dx + dw
    pwr_y0, pwr_y1 = dy + 54, dy + 90
    up_y0, up_y1 = dy + 124, dy + 168
    dn_y0, dn_y1 = dy + 182, dy + 226
    c.rrect(kx, pwr_y0, kx + 8, pwr_y1, 3, fill=INK)
    c.rrect(kx, up_y0, kx + 8, up_y1, 3, fill=INK)
    c.rrect(kx, dn_y0, kx + 8, dn_y1, 3, fill=INK)

    # Callout 1: Power key
    pwr_mid = (pwr_y0 + pwr_y1) / 2
    draw_leader(c, [(kx + 11, pwr_mid), (470, pwr_mid)], dot_start=True)
    draw_callout(c, 488, pwr_mid, 1)
    c.text(512, pwr_mid, "电源键" if zh else "Power key", 21.0 if zh else 20.0, fill=INK, bold=True, anchor="lm")

    # Callout 2: Upper & Lower Side keys with crisp bracket
    bx = kx + 20
    c.line([(kx + 11, up_y0 + 10), (bx, up_y0 + 10), (bx, dn_y1 - 10), (kx + 11, dn_y1 - 10)], fill=INK, width=2.0)
    side_mid = (up_y0 + dn_y1) / 2
    c.line([(bx, side_mid), (470, side_mid)], fill=INK, width=2.0)
    draw_callout(c, 488, side_mid, 2)
    c.text(512, side_mid, "上下侧键" if zh else "Side keys", 21.0 if zh else 20.0, fill=INK, bold=True, anchor="lm")

    # Callout 3: Left card showing Hold Upper side key 1.5s to unlock Touch Guard
    cx0, cy0, cx1, cy1 = 50, 178, 224, 336
    card_cx = (cx0 + cx1) / 2
    c.rrect(cx0, cy0, cx1, cy1, 16, fill=PAPER, outline=INK, width=1.9)
    draw_callout(c, cx0 + 14, cy0 + 14, 3, r=15.0, halo=SURFACE_LOW)
    c.icon(ICON_UNLOCK, card_cx, cy0 + 54, size=34, color=INK)
    c.text_centered(card_cx, cy0 + 100, "长按上侧键" if zh else "Upper key", 19.5, fill=INK, bold=True)
    c.text_centered(card_cx, cy0 + 130, "1.5s 解锁" if zh else "Hold 1.5s", 18.0, fill=INK_BODY, bold=True)
    c.dashed_line(cx1 + 4, (up_y0 + up_y1) / 2, dx - 4, (up_y0 + up_y1) / 2, fill=BORDER, width=1.8)

    # Bottom edge ports (front view):
    # Dead-center USB-C (dx + dw / 2) and bottom-left TF card slot
    bot_y = dy + dh
    tf_notch_x = dx + 42
    usb_x = dx + dw / 2
    tf_icon_x = 246
    icon_y = bot_y + 50

    # TF slot notch + stepped leader + RemixIcon sd_card_mini.svg
    c.rrect(tf_notch_x - 14, bot_y - 3, tf_notch_x + 14, bot_y + 4, 2, fill=INK)
    c.line(
        [(tf_notch_x, bot_y + 7), (tf_notch_x, bot_y + 20), (tf_icon_x, bot_y + 20), (tf_icon_x, bot_y + 30)],
        fill=INK,
        width=2.0,
    )
    c.circle(tf_notch_x, bot_y + 7, 3.0, fill=INK)
    c.rrect(tf_icon_x - 20, icon_y - 18, tf_icon_x + 20, icon_y + 18, 9, fill=PAPER, outline=INK, width=1.8)
    c.icon(ICON_STORAGE, tf_icon_x, icon_y, size=24, color=INK)
    c.text(tf_icon_x - 28, icon_y, "TF", 20.0, fill=INK, bold=True, anchor="rm")

    # USB-C port notch (exact center) + vertical leader + MingCute usb.svg
    c.rrect(usb_x - 16, bot_y - 3, usb_x + 16, bot_y + 4, 3, fill=INK)
    c.line([(usb_x, bot_y + 7), (usb_x, bot_y + 30)], fill=INK, width=2.0)
    c.circle(usb_x, bot_y + 7, 3.0, fill=INK)
    c.rrect(usb_x - 20, icon_y - 18, usb_x + 20, icon_y + 18, 9, fill=PAPER, outline=INK, width=1.8)
    c.icon(ICON_USB, usb_x, icon_y, size=25, color=INK)
    c.text(usb_x + 28, icon_y, "USB-C", 20.0, fill=INK, bold=True, anchor="lm")

    # Callout 4 bracketing TF slot & USB-C port
    by = bot_y + 88
    c.line([(tf_icon_x, icon_y + 19), (tf_icon_x, by), (usb_x, by), (usb_x, icon_y + 19)], fill=INK, width=2.0)
    draw_callout(c, (tf_icon_x + usb_x) / 2, by, 4)


def draw_hero_02_control_nav(c: Canvas, lang: str) -> None:
    zh = lang == "zh"

    # Left: Real Control Center screenshot (9:16 inner screen 216x384, outer 230x398)
    lx, ly, lw, lh = 62, 111, 230, 398
    draw_real_screen(c, capture_file(lang, "control_center"), lx, ly, lw, lh, radius=18, bezel=7)
    draw_callout(c, lx + lw / 2, ly + 1, 1, r=14.5)
    draw_callout(c, lx + lw + 3, ly + 184, 2)

    # Right Top Card (3): Gesture Navigation
    rx0, ry0, rx1, ry1 = 322, 111, 626, 348
    rmid = (rx0 + rx1) / 2
    c.rrect(rx0, ry0, rx1, ry1, 18, fill=PAPER, outline=INK, width=1.9)
    draw_callout(c, rx0 + 24, ry0 + 26, 3, r=15.0, halo=PAPER)
    c.text(rx0 + 48, ry0 + 26, "手势导航" if zh else "Gestures", 21.0, fill=INK, bold=True, anchor="lm")
    c.line([(rx0 + 18, ry0 + 52), (rx1 - 18, ry0 + 52)], fill=DIVIDER, width=1.5)

    # High-contrast gesture screen schematic
    gx0, gy0, gx1, gy1 = rx0 + 24, ry0 + 66, rx1 - 24, ry1 - 16
    c.rrect(gx0, gy0, gx1, gy1, 14, fill=SURFACE_LOW, outline=INK, width=1.8)

    # Edge swipe back arrows
    ey = gy0 + 44
    c.rrect(gx0 + 2, ey - 20, gx0 + 7, ey + 20, 2.5, fill=INK)
    draw_arrow(c, gx0 + 11, ey, gx0 + 60, ey, color=INK, width=2.8, head=8.5)
    c.rrect(gx1 - 7, ey - 20, gx1 - 2, ey + 20, 2.5, fill=INK)
    draw_arrow(c, gx1 - 11, ey, gx1 - 60, ey, color=INK, width=2.8, head=8.5)
    c.text_centered(rmid, ey, "返回" if zh else "Back", 20.0, fill=INK, bold=True)

    # Bottom swipe up home/recents arrow
    c.rrect(rmid - 42, gy1 - 14, rmid + 42, gy1 - 8, 3, fill=INK)
    draw_arrow(c, rmid, gy1 - 20, rmid, gy1 - 54, color=INK, width=2.8, head=8.5)
    c.text_centered(rmid, gy1 - 72, "桌面 / 最近" if zh else "Home / Recents", 19.5 if zh else 18.5, fill=INK, bold=True)

    # Right Bottom Card (4): 3-Button Navigation Bar
    bx0, by0, bx1, by1 = 322, 368, 626, 509
    c.rrect(bx0, by0, bx1, by1, 18, fill=PAPER, outline=INK, width=1.9)
    draw_callout(c, bx0 + 24, by0 + 26, 4, r=15.0, halo=PAPER)
    c.text(bx0 + 48, by0 + 26, "三键导航栏" if zh else "3-Button Bar", 21.0, fill=INK, bold=True, anchor="lm")

    px0, py0, px1, py1 = bx0 + 22, by0 + 58, bx1 - 22, by1 - 18
    c.rrect(px0, py0, px1, py1, 32, fill=SURFACE_LOW, outline=INK, width=1.9)
    bcy = (py0 + py1) / 2
    c.icon(ICON_NAV_BACK, px0 + 52, bcy, size=26, color=INK)
    c.icon(ICON_NAV_HOME, (px0 + px1) / 2, bcy, size=28, color=INK)
    c.icon(ICON_NAV_RECENT, px1 - 52, bcy, size=28, color=INK)


def draw_hero_03_home_widgets(c: Canvas, lang: str) -> None:
    zh = lang == "zh"

    # Left: Real Bloom Home Screen (9:16 inner screen 216x384, outer 230x398)
    lx, ly, lw, lh = 64, 111, 230, 398
    draw_real_screen(c, capture_file(lang, "home"), lx, ly, lw, lh, radius=18, bezel=7)
    draw_callout(c, lx - 3, ly + 92, 2)
    draw_callout(c, lx + lw + 3, ly + 206, 3)
    draw_callout(c, lx - 3, ly + 356, 1)

    # Right: Status Bar Icons Legend Card (4) — large crisp MingCute icons + 21px bold labels ONLY
    cx0, cy0, cx1, cy1 = 322, 111, 626, 509
    c.rrect(cx0, cy0, cx1, cy1, 18, fill=PAPER, outline=INK, width=1.9)
    c.dashed_line(lx + lw + 4, ly + 22, cx0 - 6, cy0 + 30, fill=BORDER, width=1.8)

    draw_callout(c, cx0 + 26, cy0 + 30, 4, r=15.0, halo=PAPER)
    c.text(cx0 + 50, cy0 + 30, "状态栏图标" if zh else "Status Icons", 21.5, fill=INK, bold=True, anchor="lm")
    c.line([(cx0 + 20, cy0 + 60), (cx1 - 20, cy0 + 60)], fill=DIVIDER, width=1.5)

    items = [
        ("wifi", "Wi-Fi"),
        ("bt", "蓝牙" if zh else "Bluetooth"),
        ("headset", "蓝牙耳机" if zh else "Headset"),
        ("battery", "电池电量" if zh else "Battery"),
    ]
    for idx, (kind, title) in enumerate(items):
        iy = cy0 + 104 + idx * 80
        c.rrect(cx0 + 22, iy - 26, cx0 + 74, iy + 26, 12, fill=SURFACE_LOW, outline=BORDER, width=1.4)
        icx = cx0 + 48
        if kind == "wifi":
            c.icon(ICON_WIFI_FILLED, icx, iy, size=28, color=INK)
        elif kind == "bt":
            c.icon(ICON_BT, icx, iy, size=27, color=INK)
        elif kind == "headset":
            c.icon(ICON_HEADSET, icx, iy, size=28, color=INK)
        else:
            draw_bloom_battery(c, icx, iy, w=32, h=17, charging=True)
        c.text(cx0 + 94, iy, title, 21.0, fill=INK, bold=True, anchor="lm")
        if idx < 3:
            c.line([(cx0 + 94, iy + 40), (cx1 - 20, iy + 40)], fill=DIVIDER, width=1.2)


def draw_hero_04_wifi_portal(c: Canvas, lang: str) -> None:
    zh = lang == "zh"

    # Left: Real Wireless Transfer screen (9:16 inner screen 216x384, outer 230x398)
    lx, ly, lw, lh = 62, 111, 230, 398
    draw_real_screen(c, capture_file(lang, "portal"), lx, ly, lw, lh, radius=18, bezel=7)
    draw_callout(c, lx + lw + 3, ly + 74, 1)
    draw_callout(c, lx - 3, ly + 356, 2)

    # Crisp transfer arrow linking device -> phone browser
    draw_arrow(c, lx + lw + 6, 310, 322, 310, color=INK, width=2.8, head=8.5)

    # Right: Phone Browser Workflow Card (3 & 4)
    rx0, ry0, rx1, ry1 = 328, 111, 628, 509
    rmid = (rx0 + rx1) / 2
    c.rrect(rx0, ry0, rx1, ry1, 20, fill=PAPER, outline=INK, width=2.0)

    # Browser URL pill + title
    c.rrect(rx0 + 16, ry0 + 16, rx1 - 16, ry0 + 50, 17, fill=SURFACE_LOW, outline=INK, width=1.6)
    c.text_centered(rmid, ry0 + 33, "http://<ip>/", 19.0, fill=INK, bold=True)
    c.text_centered(rmid, ry0 + 72, "手机浏览器管理" if zh else "Phone Browser", 21.0, fill=INK, bold=True)

    # Sub-card 3: 8-digit pairing code
    p0, p1 = ry0 + 95, ry0 + 195
    c.rrect(rx0 + 16, p0, rx1 - 16, p1, 14, fill=SURFACE_LOW, outline=INK, width=1.8)
    draw_callout(c, rx0 + 40, p0 + 24, 3, r=14.5, halo=SURFACE_LOW)
    c.text(rx0 + 62, p0 + 24, "8 位首次配对码" if zh else "8-Digit Pairing", 19.5 if zh else 19.0, fill=INK, bold=True, anchor="lm")
    c.rrect(rx0 + 30, p0 + 47, rx1 - 30, p1 - 12, 10, fill=PAPER, outline=INK, width=1.6)
    c.text_centered(rmid, p0 + 67.5, "4829 1057", 22.0, fill=INK, bold=True)

    # Sub-card 4: Upload Books & Paste AI / Speech / Weather Keys
    f0, f1 = ry0 + 209, ry1 - 14
    c.rrect(rx0 + 16, f0, rx1 - 16, f1, 14, fill=PAPER, outline=INK, width=1.8)
    draw_callout(c, rx0 + 40, f0 + 24, 4, r=14.5, halo=PAPER)
    c.text(rx0 + 62, f0 + 24, "传书 / 粘贴密钥" if zh else "Files & API Keys", 19.5 if zh else 19.0, fill=INK, bold=True, anchor="lm")
    c.line([(rx0 + 30, f0 + 48), (rx1 - 30, f0 + 48)], fill=DIVIDER, width=1.3)

    # Row A: upload.svg + book_2.svg
    ra_y = f0 + 70
    c.icon(ICON_UPLOAD, rx0 + 50, ra_y, size=24, color=INK)
    c.icon(ICON_BOOK, rx0 + 84, ra_y, size=24, color=INK)
    c.text(rx0 + 112, ra_y, "传书与字体" if zh else "Books & Fonts", 19.0, fill=INK, bold=True, anchor="lm")

    c.line([(rx0 + 30, f0 + 92), (rx1 - 30, f0 + 92)], fill=DIVIDER, width=1.2)

    # Row B: AI · Speech · Weather unified keys with genuine MingCute icons
    rb_icon_y = f0 + 119
    c.icon(ICON_AI_ASSISTANT, rmid - 58, rb_icon_y, size=26, color=INK)
    c.icon(ICON_MIC, rmid, rb_icon_y, size=25, color=INK)
    c.icon(ICON_WEATHER, rmid + 58, rb_icon_y, size=27, color=INK)
    c.text_centered(
        rmid,
        f0 + 154,
        "AI · 语音 · 天气密钥" if zh else "AI · Speech · Weather",
        18.5 if zh else 18.0,
        fill=INK,
        bold=True,
    )


def draw_hero_05_books_notes(c: Canvas, lang: str) -> None:
    zh = lang == "zh"

    # Left: Real Bookshelf screen with physical side keys + vertical transfer indicator
    lx, ly, lw, lh = 68, 111, 230, 398
    draw_real_screen(c, capture_file(lang, "books"), lx, ly, lw, lh, radius=18, bezel=7, show_keys=True)

    # Vertical Side-key page-turn pill right beside physical Upper & Lower Side Keys
    bx0, by0, bx1, by1 = 313, 248, 375, 342
    bcx = (bx0 + bx1) / 2
    c.rrect(bx0, by0, bx1, by1, 14, fill=PAPER, outline=INK, width=1.9)
    c.icon(ICON_TRANSFER, bcx, by0 + 32, size=28, color=INK, rotate=90)
    c.text_centered(bcx, by0 + 70, "翻页" if zh else "Page", 18.5, fill=INK, bold=True)

    draw_callout(c, bcx, by0 - 20, 1)
    draw_callout(c, lx - 3, ly + 86, 2)
    draw_callout(c, lx - 3, ly + 362, 3)

    # Right: Real Notes screen
    rx, ry, rw, rh = 392, 111, 230, 398
    draw_real_screen(c, capture_file(lang, "notes"), rx, ry, rw, rh, radius=18, bezel=7)
    draw_callout(c, rx - 3, ry + 362, 4)


def draw_hero_06_ai_voice(c: Canvas, lang: str) -> None:
    zh = lang == "zh"

    # Left: Real AI Chat screen (9:16 inner screen 216x384, outer 230x398)
    lx, ly, lw, lh = 58, 111, 230, 398
    draw_real_screen(c, capture_file(lang, "ai_demo"), lx, ly, lw, lh, radius=18, bezel=7)

    # Right: Clean High-Contrast Feature Callout Cards (1..4, uniform 89px height + 14px gap)
    cx0, cx1 = 316, 628
    cards = [
        (
            1,
            ICON_AI_MIC,
            "按住麦克风说话" if zh else "Hold Mic to speak",
            "松开自动转写发送" if zh else "Release to send",
        ),
        (
            2,
            ICON_AI_GLOBE,
            "联网搜索与本地工具" if zh else "Web search & tools",
            "天气 · 前光 · 音量" if zh else "Weather, light & vol",
        ),
        (
            3,
            ICON_AI_SPEAKER,
            "语音朗读与模型切换" if zh else "TTS & model switch",
            "朗读回复 · 切模型" if zh else "Read aloud & models",
        ),
        (
            4,
            ICON_SETTINGS_6,
            "手机网页配密钥" if zh else "Paste keys on phone",
            "AI · 语音 · 和风天气" if zh else "AI · Speech · QWeather",
        ),
    ]

    for idx, (num, icon_path, heading, sub) in enumerate(cards):
        y0 = 111 + idx * 103
        y1 = y0 + 89
        ymid = (y0 + y1) / 2
        c.rrect(cx0, y0, cx1, y1, 16, fill=PAPER, outline=INK, width=1.9)
        c.rrect(cx0 + 20, ymid - 25, cx0 + 70, ymid + 25, 12, fill=SURFACE_LOW, outline=BORDER, width=1.5)
        c.icon(icon_path, cx0 + 45, ymid, size=28, color=INK)
        draw_callout(c, cx0 + 7, y0 + 9, num, r=14.5, halo=SURFACE_LOW)
        c.text(cx0 + 84, ymid - 14.5, heading, 20.0 if zh else 19.0, fill=INK, bold=True, anchor="lm")
        c.text(cx0 + 84, ymid + 16.5, sub, 18.0, fill=INK_BODY, anchor="lm")


def draw_hero_07_files_display(c: Canvas, lang: str) -> None:
    zh = lang == "zh"

    # Top-Left Card (1): USB-C <-> TF Card Reader
    ux0, uy0, ux1, uy1 = 58, 111, 362, 237
    c.rrect(ux0, uy0, ux1, uy1, 18, fill=PAPER, outline=INK, width=1.9)
    draw_callout(c, ux0 + 24, uy0 + 26, 1, r=15.0, halo=PAPER)
    c.text(ux0 + 48, uy0 + 26, "USB 读卡器" if zh else "USB Card Reader", 20.5, fill=INK, bold=True, anchor="lm")

    mid_y = uy0 + 84
    umx = (ux0 + ux1) / 2
    # Left USB-C pill
    c.rrect(ux0 + 16, mid_y - 23, umx - 24, mid_y + 23, 12, fill=SURFACE_LOW, outline=INK, width=1.6)
    c.icon(ICON_USB, ux0 + 38, mid_y, size=24, color=INK)
    c.text(ux0 + 56, mid_y, "USB-C", 18.0, fill=INK, bold=True, anchor="lm")

    # Bidirectional transfer icon
    c.icon(ICON_TRANSFER, umx, mid_y, size=24, color=INK)

    # Right TF pill
    c.rrect(umx + 24, mid_y - 23, ux1 - 16, mid_y + 23, 12, fill=SURFACE_LOW, outline=INK, width=1.6)
    c.icon(ICON_STORAGE, umx + 54, mid_y, size=24, color=INK)
    c.text(umx + 76, mid_y, "TF", 19.0, fill=INK, bold=True, anchor="lm")

    # Bottom-Left Card (2): TF Card Directory Tree
    fx0, fy0, fx1, fy1 = 58, 255, 362, 509
    c.rrect(fx0, fy0, fx1, fy1, 18, fill=PAPER, outline=INK, width=1.9)
    draw_callout(c, fx0 + 24, fy0 + 26, 2, r=15.0, halo=PAPER)
    c.text(fx0 + 48, fy0 + 26, "TF 卡目录" if zh else "TF Folders", 20.5, fill=INK, bold=True, anchor="lm")
    c.line([(fx0 + 18, fy0 + 52), (fx1 - 18, fy0 + 52)], fill=DIVIDER, width=1.5)

    folders = [
        (ICON_BOOK, "/Books", "电子书" if zh else "Books"),
        (ICON_MUSIC, "/Music", "音频" if zh else "Audio"),
        (ICON_PHOTO, "/Pictures", "图片" if zh else "Images"),
        (None, "/Fonts", "字体" if zh else ".ttf"),
    ]
    for idx, (icon_path, path_lbl, desc) in enumerate(folders):
        ry = fy0 + 80 + idx * 49
        c.rrect(fx0 + 18, ry - 17, fx0 + 54, ry + 17, 8, fill=SURFACE_LOW, outline=BORDER, width=1.3)
        icx = fx0 + 36
        if icon_path is not None:
            c.icon(icon_path, icx, ry, size=22, color=INK)
        else:
            c.text_centered(icx, ry, "Aa", 18.5, fill=INK, bold=True)
        c.text(fx0 + 66, ry, path_lbl, 19.5, fill=INK, bold=True, anchor="lm")
        c.text(fx1 - 18, ry, desc, 18.0, fill=INK_BODY, anchor="rm")
        if idx < 3:
            c.line([(fx0 + 66, ry + 24.5), (fx1 - 18, ry + 24.5)], fill=DIVIDER, width=1.1)

    # Right: Real Display & Brightness Settings Screen (showing Frontlight, Font, Scale, Refresh, Nav, Side keys!)
    rx, ry, rw, rh = 388, 111, 230, 398
    draw_real_screen(c, capture_file(lang, "settings_display"), rx, ry, rw, rh, radius=18, bezel=7)
    draw_callout(c, rx + rw + 4, ry + 146, 3)
    draw_callout(c, rx + rw + 4, ry + 226, 4)


def draw_hero_08_store_system(c: Canvas, lang: str) -> None:
    # Side-by-side TWO Bloom devices: Real App Store (Left) + Real Firmware Update (Right)
    lx, ly, lw, lh = 72, 111, 230, 398
    draw_real_screen(c, capture_file(lang, "store"), lx, ly, lw, lh, radius=18, bezel=7)
    draw_callout(c, lx - 3, ly + 86, 1)

    rx, ry, rw, rh = 382, 111, 230, 398
    draw_real_screen(c, capture_file(lang, "fw_update"), rx, ry, rw, rh, radius=18, bezel=7)
    draw_callout(c, rx - 3, ry + 344, 2)
    draw_callout(c, rx + rw + 4, ry + 374, 3)
    draw_callout(c, rx + rw + 4, ry + 100, 4)


# ---------------------------------------------------------------------------
# Chapter Definitions (Bilingual ZH + EN, Ultra-Concise for 24px E-Ink Readability)
# ---------------------------------------------------------------------------

CHAPTERS: list[dict] = [
    {
        "num": 1,
        "hero": draw_hero_01_keys,
        "zh": {
            "title": "机身按键",
            "items": [
                ("电源键", "短按锁屏或唤醒前光；长按 3 秒打开关机与重启电源菜单。"),
                ("上下侧键", "默认调音量，可在「设置 → 显示与前光 → 上下侧键」自定义。"),
                ("长按上侧键解除防误触", "开启触控防误触后，长按上侧键 1.5 秒即可恢复触控操作。"),
                ("USB-C 接口与 TF 卡槽", "底部居中 USB-C 充电传文件，左侧 TF 卡槽可扩展存储空间。"),
            ],
        },
        "en": {
            "title": "Hardware Keys",
            "items": [
                ("Power key", "Press to lock or wake frontlight; hold 3s for power menu."),
                ("Side keys", "Adjust volume; customize in Settings → Display & Light → Side keys."),
                ("Unlock Touch Guard", "Hold the Upper side key for 1.5s to restore touch control."),
                ("USB-C & TF card slot", "Center USB-C for power and data; left TF slot expands storage."),
            ],
        },
    },
    {
        "num": 2,
        "hero": draw_hero_02_control_nav,
        "zh": {
            "title": "控制中心与导航",
            "items": [
                ("下拉打开控制中心", "从屏幕顶部或桌面空白区下拉，快速打开控制与通知中心。"),
                ("快捷开关与滑块", "一键开关 Wi-Fi、蓝牙、全刷与防误触，拖动调前光和音量。"),
                ("手势导航", "左右边缘内滑返回；底部上滑回桌面，停顿切换最近应用。"),
                ("三键导航栏", "可在「设置 → 显示与前光 → 系统导航」切换三键导航栏。"),
            ],
        },
        "en": {
            "title": "Control Center & Navigation",
            "items": [
                ("Pull down Control Center", "Swipe down from the top edge or home screen for quick controls."),
                ("Quick tiles & sliders", "Toggle Wi-Fi, Bluetooth, Refresh, Guard; drag Light & Volume."),
                ("Gesture navigation", "Swipe edges to go back; swipe up for Home or hold for Recents."),
                ("3-button navigation", "Switch in Settings → Display & Light → System navigation."),
            ],
        },
    },
    {
        "num": 3,
        "hero": draw_hero_03_home_widgets,
        "zh": {
            "title": "桌面与小组件",
            "items": [
                ("翻页与底部程序坞", "左右滑动切换桌面分页，底部程序坞可常驻 4 个常用应用。"),
                ("桌面小组件", "长按空白处进入编辑，添加时钟、天气、继续阅读等组件。"),
                ("图标整理与文件夹", "长按图标可移动位置或创建文件夹，支持 1×1 与 2×2 尺寸。"),
                ("顶部状态栏图标", "右上角实时显示 Wi-Fi、蓝牙、蓝牙耳机连接与电池电量。"),
            ],
        },
        "en": {
            "title": "Home & Widgets",
            "items": [
                ("Home pages & dock", "Swipe between home pages; pin 4 frequent apps to the dock."),
                ("Desktop widgets", "Long-press blank space to add Clock, Weather, or Reading widgets."),
                ("Apps & folders", "Long-press icons to move them or group into 1×1 / 2×2 folders."),
                ("Status bar icons", "Top right shows Wi-Fi, Bluetooth, headset audio, and battery."),
            ],
        },
    },
    {
        "num": 4,
        "hero": draw_hero_04_wifi_portal,
        "zh": {
            "title": "Wi-Fi 与手机网页管理",
            "items": [
                ("连接同一 Wi-Fi", "在「设置 → 无线与连接 → WLAN」联网，或手动开启设备热点。"),
                ("手机打开网页后台", "打开「无线传输」，连网后手机扫码或访问 http://<ip>/。"),
                ("首次 8 位配对码", "在「网页账户管理」生成 8 位一次性码，手机端输入配对。"),
                ("传书与粘贴服务密钥", "手机浏览器上传电子书和字体，并一站配置 AI、语音与天气。"),
            ],
        },
        "en": {
            "title": "Wi-Fi & Web Portal",
            "items": [
                ("Connect to Wi-Fi", "Join WLAN in Settings → Wireless & connections, or start hotspot."),
                ("Open Web Portal", "Open Wireless transfer, then scan QR or visit http://<ip>/."),
                ("8-digit pairing code", "Generate an 8-digit code in Web accounts and enter it on phone."),
                ("Upload files & paste API keys", "Upload books and fonts, or set up AI, Speech, and Weather."),
            ],
        },
    },
    {
        "num": 5,
        "hero": draw_hero_05_books_notes,
        "zh": {
            "title": "电子书阅读与笔记",
            "items": [
                ("触控与上下侧键翻页", "点划左右区域或按上下侧键翻页，阅读菜单可对调侧键方向。"),
                ("目录、字体与划线", "点击正文中央呼出菜单，换字体查目录，长按正文划线批注。"),
                ("语音朗读听书", "在阅读菜单开启朗读，自动翻页播报，支持扬声器与蓝牙耳机。"),
                ("笔记与语音速记", "在「笔记」记录图文与待办，点「语音速记」录音转写保存。"),
            ],
        },
        "en": {
            "title": "Books & Notes",
            "items": [
                ("Tap & Side key turns", "Tap, swipe, or press Side keys to turn pages; swap in menu."),
                ("TOC, fonts & highlights", "Tap center for contents and fonts; long-press text to highlight."),
                ("Read-aloud TTS", "Start TTS from reader menu for speaker or Bluetooth listening."),
                ("Notes & voice memos", "Write notes in Notes, or tap Voice to record and transcribe."),
            ],
        },
    },
    {
        "num": 6,
        "hero": draw_hero_06_ai_voice,
        "zh": {
            "title": "AI 对话与语音输入",
            "items": [
                ("按住麦克风说话", "按住底部麦克风按钮说话，松开自动识别转写文字并发送。"),
                ("联网搜索与本地工具", "开启「联网搜索」查实时信息，也可语音查天气调前光音量。"),
                ("语音朗读与模型切换", "点顶部喇叭朗读回复，点底部「选择模型」随时切换模型。"),
                ("配置 AI、语音与天气", "打开和风天气控制台获取 Host 与 Key，在手机网页后台粘贴生效。"),
            ],
        },
        "en": {
            "title": "AI Chat & Voice Input",
            "items": [
                ("Hold Mic to speak", "Hold bottom mic button to speak; release to transcribe & send."),
                ("Web search & tools", "Enable Web search for live answers, or adjust light and volume."),
                ("Read-aloud & models", "Tap top speaker to read replies aloud; pick models at bottom left."),
                ("Set up AI, Speech & Weather", "Get Host & Key from QWeather console and paste in Web Portal."),
            ],
        },
    },
    {
        "num": 7,
        "hero": draw_hero_07_files_display,
        "zh": {
            "title": "传书、TF 卡与显示",
            "items": [
                ("USB 读卡器模式", "连电脑后在「设置 → 无线与连接 → USB」开启，拔线前先弹出。"),
                ("TF 卡目录结构", "按 /Books、/Music、/Pictures、/Fonts 分类存放书音图与字体。"),
                ("系统字体与界面缩放", "将 .ttf 字体放入 /Fonts 即可切换，并支持 5 档全局界面缩放。"),
                ("全刷周期与按键设置", "可设自动全刷间隔去残影，或在「上下侧键」自定义功能。"),
            ],
        },
        "en": {
            "title": "Files, TF Card & Display",
            "items": [
                ("USB Card Reader", "Enable in Settings → Wireless & connections → USB; eject safely."),
                ("TF card folders", "Place files in /Books, /Music, /Pictures, and /Fonts on TF card."),
                ("Fonts & UI scale", "Copy .ttf files to /Fonts for custom fonts; pick your UI scale."),
                ("Full refresh & keys", "Set full-refresh cycle to clear ghosting, or remap Side keys here."),
            ],
        },
    },
    {
        "num": 8,
        "hero": draw_hero_08_store_system,
        "zh": {
            "title": "应用商店与系统维护",
            "items": [
                ("应用商店安装更新", "联网浏览官方应用，一键下载安装或原地更新，保留数据。"),
                ("在线 OTA 与 TF 卡升级", "在「设置 → 固件更新」点检查更新，或选 TF 卡 ZIP 包升级。"),
                ("安全恢复模式", "异常应用影响启动时，进入固件恢复模式跳过加载并卸载。"),
                ("网络重置与恢复出厂", "在「设置 → 通用与时间 → 重置」可单独重置网络或恢复出厂。"),
            ],
        },
        "en": {
            "title": "App Store & System",
            "items": [
                ("App Store install", "Browse official apps online; install or update while keeping data."),
                ("OTA & TF card update", "Tap Check for update in Firmware update, or pick a TF ZIP file."),
                ("Firmware recovery", "Enter recovery mode to skip faulty apps and uninstall safely."),
                ("Network & factory reset", "Reset wireless or restore defaults in Settings → General → Reset."),
            ],
        },
    },
]

# Forbidden terminology check (enforce 100% unified terminology).
FORBIDDEN_TERMS = ("上翻页键", "下翻页键", "Page Up", "Page Down", "KEY1", "KEY2", "KEY3", "温馨提示", "官网")


def render_page(chapter: dict, lang: str, fonts: FontCache, icons: IconBank, out_path: Path) -> None:
    content = chapter[lang]
    title: str = content["title"]
    items: list[tuple[str, str]] = content["items"]

    full_text = title + " " + " ".join(h + " " + b for h, b in items)
    for bad in FORBIDDEN_TERMS:
        if bad in full_text:
            raise ValueError(f"Forbidden term {bad!r} found in {out_path.name}")

    c = Canvas(fonts, icons)

    # 1. Editorial Header (38-40px Bold #000000, thick 4px accent bar + #888888 divider)
    title_size = 39.0 if lang == "zh" else 37.0
    if c.text_width(title, title_size, bold=True, bold_w=2) > CONTENT_W:
        raise ValueError(f"Title overflows width in {out_path.name}: {title!r}")
    c.text(MARGIN_X, 44, title, title_size, fill=INK, bold=True, anchor="lm", bold_w=2)
    c.line([(MARGIN_X, 76), (MARGIN_X + CONTENT_W, 76)], fill=DIVIDER, width=1.5)
    c.rect(MARGIN_X, 74.0, MARGIN_X + 64, 78.0, fill=INK)

    # 2. Hero Illustration Stage (y = 90..530, height = 440px)
    c.rrect(STAGE_X, STAGE_Y, STAGE_X + STAGE_W, STAGE_Y + STAGE_H, 22, fill=SURFACE_LOW, outline=DIVIDER, width=1.6)
    hero_fn: Callable[[Canvas, str], None] = chapter["hero"]
    hero_fn(c, lang)

    # 3. Bottom Numbered Points — Large High-Contrast E-Ink Typography
    head_size = 26.0
    body_size = 24.0
    line_h = 31.5
    badge_r = 16.0
    text_x = MARGIN_X + 46
    text_w = MARGIN_X + CONTENT_W - text_x  # 566px

    wrapped_items: list[tuple[str, list[str]]] = []
    block_heights: list[float] = []
    for idx, (heading, body) in enumerate(items):
        if c.text_width(heading, head_size, bold=True) > text_w:
            raise ValueError(f"Heading overflows width in {out_path.name}: {heading!r}")
        wrapped = c.wrap_text(body, body_size, text_w, bold=False)
        if len(wrapped) > 2:
            raise ValueError(
                f"Body exceeds 2 lines in {out_path.name} item {idx + 1}: {wrapped}"
            )
        if lang == "zh" and len(wrapped) == 2 and len(wrapped[1].rstrip("。")) < 2:
            raise ValueError(
                f"Single-char CJK orphan in {out_path.name} item {idx + 1}: {wrapped}"
            )
        wrapped_items.append((heading, wrapped))
        # Exact vertical content span: 32px heading row + 10px gap + lines
        content_h = 32.0 + 10.0 + (24.0 if len(wrapped) == 1 else 24.0 + line_h)
        block_heights.append(content_h)

    # Distribute vertical breathing room evenly inside y = LIST_TOP_Y .. LIST_BOTTOM_Y
    avail_h = LIST_BOTTOM_Y - LIST_TOP_Y
    total_content = sum(block_heights)
    gaps = len(items) - 1
    if total_content + gaps * 18.0 > avail_h:
        raise ValueError(f"Vertical overflow in {out_path.name}: content={total_content:.1f} > {avail_h}")
    gap_h = (avail_h - total_content) / max(1, gaps + 0.5)

    cursor_y = float(LIST_TOP_Y)
    for idx, ((heading, wrapped), content_h) in enumerate(zip(wrapped_items, block_heights)):
        badge_cy = cursor_y + badge_r
        c.circle(MARGIN_X + badge_r, badge_cy, badge_r, fill=INK)
        c.text_centered(MARGIN_X + badge_r, badge_cy - 0.5, str(idx + 1), 18.0, fill=PAPER, bold=True)
        c.text(text_x, badge_cy, heading, head_size, fill=INK, bold=True, anchor="lm")

        for li, line_txt in enumerate(wrapped):
            ly = cursor_y + 54.0 + li * line_h
            if ly + body_size * 0.55 > HEIGHT - 10:
                raise ValueError(f"Vertical clip in {out_path.name} item {idx + 1}: ly={ly:.1f}")
            c.text(text_x, ly, line_txt, body_size, fill=INK_BODY, bold=False, anchor="lm")

        if idx < len(items) - 1:
            div_y = cursor_y + content_h + gap_h * 0.5
            c.line([(text_x, div_y), (MARGIN_X + CONTENT_W, div_y)], fill=DIVIDER, width=1.4)

        cursor_y += content_h + gap_h

    c.export_4bit_png(out_path)


def verify_png(path: Path) -> int:
    if not path.name.isascii():
        raise ValueError(f"Non-ASCII guide filename: {path.name}")
    data = path.read_bytes()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError(f"Not a PNG file: {path}")
    w, h, bit_depth, color_type = struct.unpack(">IIBB", data[16:26])
    if (w, h) != (WIDTH, HEIGHT):
        raise ValueError(f"Unexpected dimensions in {path.name}: {w}x{h}")
    if bit_depth != 4 or color_type != 3:
        raise ValueError(f"Expected 4-bit indexed PNG in {path.name}, got depth={bit_depth}, type={color_type}")
    with Image.open(path) as im:
        im.load()
        pal = im.getpalette()
        expected = []
        for i in range(16):
            expected.extend([i * 17, i * 17, i * 17])
        if not pal or pal[:48] != expected:
            raise ValueError(f"Palette mismatch in {path.name}")
    return len(data)


def main() -> int:
    fonts = FontCache(FONT_PATH)
    icons = IconBank(REPO_ROOT)
    OUT_DIR.mkdir(parents=True, exist_ok=True)

    total_raw = 0
    total_lfs = 0
    results: list[tuple[str, int, int]] = []

    for lang in ("zh", "en"):
        for ch in CHAPTERS:
            filename = f"{lang}_{ch['num']:02d}.png"
            out_path = OUT_DIR / filename
            render_page(ch, lang, fonts, icons, out_path)
            raw_size = verify_png(out_path)
            lfs_size = ((raw_size + LFS_BLOCK_SIZE - 1) // LFS_BLOCK_SIZE) * LFS_BLOCK_SIZE
            total_raw += raw_size
            total_lfs += lfs_size
            results.append((filename, raw_size, lfs_size))

    for name, raw_sz, lfs_sz in results:
        print(f"  {name}: {raw_sz:6d} B ({raw_sz / 1024:5.1f} KiB) | LFS: {lfs_sz / 1024:5.1f} KiB")
    print(
        f"Total ({len(results)} PNGs): {total_raw} B ({total_raw / 1024:.1f} KiB raw) | "
        f"LFS 4KiB-rounded: {total_lfs} B ({total_lfs / 1024:.1f} KiB)"
    )

    if total_raw > MAX_TOTAL_RAW_BYTES:
        raise RuntimeError(f"Total raw size {total_raw} exceeds budget {MAX_TOTAL_RAW_BYTES}")
    if total_lfs > MAX_TOTAL_LFS_BYTES:
        raise RuntimeError(f"Total LFS size {total_lfs} exceeds budget {MAX_TOTAL_LFS_BYTES}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
