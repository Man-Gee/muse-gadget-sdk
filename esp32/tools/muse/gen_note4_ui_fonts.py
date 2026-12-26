#!/usr/bin/env python3
"""Generate 2-bpp (4-Grayscale Anti-Aliased) HD UI, Mono & Emoji LVGL fonts for ZecTrix NOTE4.

Uses FreeType (`FT_LOAD_FORCE_AUTOHINT | FT_LOAD_TARGET_NORMAL` crisp axis-aligned stem
grid-fitting + parallel stem-overhang de-haloing + calibrated SSD2683 4-gray LUT stops
`[0.000, 0.394, 0.789, 1.000]`) on Inter (Regular, Medium, Bold), Roboto Mono (Regular, Bold),
Noto Sans, DejaVu Sans, DroidSansFallbackFull (CJK punctuation), NotoSansSymbols2,
and 4-grayscale dimensional conversion of `muse_font_emoji_16.c` Twemoji sprites.

Outputs:
  - esp32/components/muse/boards/note4/note4_ui_fonts.h
  - esp32/components/muse/boards/note4/note4_ui_fonts.c
"""

from __future__ import annotations

import ctypes
import re
from pathlib import Path

REPO_ESP32 = Path(__file__).resolve().parents[2]
OUT_DIR = REPO_ESP32 / "components" / "muse" / "boards" / "note4"
EMOJI_H = REPO_ESP32 / "components" / "muse" / "fonts" / "muse_emoji.h"
EMOJI_C = REPO_ESP32 / "components" / "muse" / "fonts" / "muse_font_emoji_16.c"

INTER_REG = "/usr/share/fonts/opentype/inter/Inter-Regular.otf"
INTER_MED = "/usr/share/fonts/opentype/inter/Inter-Medium.otf"
INTER_BOLD = "/usr/share/fonts/opentype/inter/Inter-Bold.otf"

MONO_REG = "/usr/share/fonts/truetype/remy-style-packs/RobotoMono-Regular.ttf"
MONO_BOLD = "/usr/share/fonts/truetype/remy-style-packs/RobotoMono-Bold.ttf"
DEJAVU_MONO_REG = "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf"
DEJAVU_MONO_BOLD = "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf"

NOTO_REG = "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf"
NOTO_BOLD = "/usr/share/fonts/truetype/noto/NotoSans-Bold.ttf"
NOTO_MATH = "/usr/share/fonts/truetype/noto/NotoSansMath-Regular.ttf"
DEJAVU_REG = "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"
DEJAVU_BOLD = "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"
DROID_CJK = "/usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf"
NOTO_SYM2 = "/usr/share/fonts/truetype/noto/NotoSansSymbols2-Regular.ttf"
NOTO_SYM1 = "/usr/share/fonts/truetype/noto/NotoSansSymbols-Regular.ttf"
NOTO_SYM1_BOLD = "/usr/share/fonts/truetype/noto/NotoSansSymbols-Bold.ttf"

ft = ctypes.CDLL("/usr/lib/x86_64-linux-gnu/libfreetype.so.6")


class FT_Vector(ctypes.Structure):
    _fields_ = [("x", ctypes.c_long), ("y", ctypes.c_long)]


class FT_BBox(ctypes.Structure):
    _fields_ = [
        ("xMin", ctypes.c_long),
        ("yMin", ctypes.c_long),
        ("xMax", ctypes.c_long),
        ("yMax", ctypes.c_long),
    ]


class FT_Bitmap(ctypes.Structure):
    _fields_ = [
        ("rows", ctypes.c_uint),
        ("width", ctypes.c_uint),
        ("pitch", ctypes.c_int),
        ("buffer", ctypes.POINTER(ctypes.c_ubyte)),
        ("num_grays", ctypes.c_ushort),
        ("pixel_mode", ctypes.c_ubyte),
        ("palette_mode", ctypes.c_ubyte),
        ("palette", ctypes.c_void_p),
    ]


class FT_Glyph_Metrics(ctypes.Structure):
    _fields_ = [
        ("width", ctypes.c_long),
        ("height", ctypes.c_long),
        ("horiBearingX", ctypes.c_long),
        ("horiBearingY", ctypes.c_long),
        ("horiAdvance", ctypes.c_long),
        ("vertBearingX", ctypes.c_long),
        ("vertBearingY", ctypes.c_long),
        ("vertAdvance", ctypes.c_long),
    ]


class FT_GlyphSlotRec(ctypes.Structure):
    pass


FT_GlyphSlotRec._fields_ = [
    ("library", ctypes.c_void_p),
    ("face", ctypes.c_void_p),
    ("next", ctypes.c_void_p),
    ("glyph_index", ctypes.c_uint),
    ("generic_data", ctypes.c_void_p),
    ("generic_finalizer", ctypes.c_void_p),
    ("metrics", FT_Glyph_Metrics),
    ("linearHoriAdvance", ctypes.c_long),
    ("linearVertAdvance", ctypes.c_long),
    ("advance", FT_Vector),
    ("format", ctypes.c_int),
    ("bitmap", FT_Bitmap),
    ("bitmap_left", ctypes.c_int),
    ("bitmap_top", ctypes.c_int),
]


class FT_Size_Metrics(ctypes.Structure):
    _fields_ = [
        ("x_ppem", ctypes.c_ushort),
        ("y_ppem", ctypes.c_ushort),
        ("x_scale", ctypes.c_long),
        ("y_scale", ctypes.c_long),
        ("ascender", ctypes.c_long),
        ("descender", ctypes.c_long),
        ("height", ctypes.c_long),
        ("max_advance", ctypes.c_long),
    ]


class FT_SizeRec(ctypes.Structure):
    _fields_ = [
        ("face", ctypes.c_void_p),
        ("generic_data", ctypes.c_void_p),
        ("generic_finalizer", ctypes.c_void_p),
        ("metrics", FT_Size_Metrics),
    ]


class FT_FaceRec(ctypes.Structure):
    _fields_ = [
        ("num_faces", ctypes.c_long),
        ("face_index", ctypes.c_long),
        ("face_flags", ctypes.c_long),
        ("style_flags", ctypes.c_long),
        ("num_glyphs", ctypes.c_long),
        ("family_name", ctypes.c_char_p),
        ("style_name", ctypes.c_char_p),
        ("num_fixed_sizes", ctypes.c_int),
        ("available_sizes", ctypes.c_void_p),
        ("num_charmaps", ctypes.c_int),
        ("charmaps", ctypes.c_void_p),
        ("generic_data", ctypes.c_void_p),
        ("generic_finalizer", ctypes.c_void_p),
        ("bbox", FT_BBox),
        ("units_per_EM", ctypes.c_ushort),
        ("ascender", ctypes.c_short),
        ("descender", ctypes.c_short),
        ("height", ctypes.c_short),
        ("max_advance_width", ctypes.c_short),
        ("max_advance_height", ctypes.c_short),
        ("underline_position", ctypes.c_short),
        ("underline_thickness", ctypes.c_short),
        ("glyph", ctypes.POINTER(FT_GlyphSlotRec)),
        ("size", ctypes.POINTER(FT_SizeRec)),
    ]


FT_LOAD_RENDER = 1 << 2
FT_LOAD_FORCE_AUTOHINT = 1 << 5
FT_LOAD_TARGET_NORMAL = 0
FT_LOAD_FLAGS = FT_LOAD_RENDER | FT_LOAD_FORCE_AUTOHINT | FT_LOAD_TARGET_NORMAL

ft.FT_Init_FreeType.argtypes = [ctypes.POINTER(ctypes.c_void_p)]
ft.FT_New_Face.argtypes = [
    ctypes.c_void_p,
    ctypes.c_char_p,
    ctypes.c_long,
    ctypes.POINTER(ctypes.POINTER(FT_FaceRec)),
]
ft.FT_Set_Pixel_Sizes.argtypes = [ctypes.POINTER(FT_FaceRec), ctypes.c_uint, ctypes.c_uint]
ft.FT_Get_Char_Index.argtypes = [ctypes.POINTER(FT_FaceRec), ctypes.c_ulong]
ft.FT_Get_Char_Index.restype = ctypes.c_uint
ft.FT_Load_Glyph.argtypes = [ctypes.POINTER(FT_FaceRec), ctypes.c_uint, ctypes.c_int32]
ft.FT_Done_Face.argtypes = [ctypes.POINTER(FT_FaceRec)]

lib = ctypes.c_void_p()
assert ft.FT_Init_FreeType(ctypes.byref(lib)) == 0


def expand_ranges(ranges: list[tuple[int, int] | int]) -> list[int]:
    s: set[int] = set()
    for item in ranges:
        if isinstance(item, int):
            s.add(item)
        else:
            lo, hi = item
            for cp in range(lo, hi + 1):
                s.add(cp)
    for zw in (0x00AD, 0x200B, 0x200C, 0x200D, 0x200E, 0x200F, 0x2060, 0xFEFF):
        s.discard(zw)
    return sorted(s)


COMMON_RANGES: list[tuple[int, int] | int] = [
    (0x0020, 0x007E),  # ASCII
    (0x00A0, 0x024F),  # Latin-1 + Latin Extended-A + Latin Extended-B
    (0x02BC, 0x02BC),  # Modifier apostrophe
    (0x02C6, 0x02C7),
    (0x02DC, 0x02DC),
    (0x0370, 0x03FF),  # Greek
    (0x0400, 0x045F),  # Cyrillic
    (0x0490, 0x0491),  # Ukrainian Ghe with upturn
    (0x1E00, 0x1EFF),  # Latin Extended Additional + Full Vietnamese
    (0x2010, 0x2027),  # Hyphens, en/em dashes, smart quotes, bullets, ellipsis
    (0x2030, 0x203A),  # Per mille, primes, guillemets
    (0x203C, 0x203C),
    (0x2044, 0x2044),
    (0x2070, 0x209C),  # Superscripts & subscripts
    (0x20A0, 0x20BF),  # Currency symbols (€, ₹, ₽, ₩, ₫, ₱, ₴, ₿, etc.)
    0x2103, 0x2109, 0x2116, 0x2122, 0x2126,  # ℃, ℉, №, ™, Ω
    (0x2150, 0x215E),  # Fractions
    (0x2190, 0x2199),  # Arrows
    (0x21D0, 0x21D4),  # Double arrows
    0x2200, 0x2202, 0x2203, 0x2205, 0x2206, 0x2207, 0x2208, 0x2209,
    0x220F, 0x2211, 0x2212, 0x2213, 0x2215, 0x2217, 0x221A, 0x221E,
    0x2220, 0x2227, 0x2228, 0x2229, 0x222A, 0x222B, 0x2248,
    (0x2260, 0x2265),  # ≠ ≡ ≤ ≥
    0x2295, 0x2297, 0x22C5,
    0x25A0, 0x25A1, 0x25AA, 0x25AB, 0x25B2, 0x25B3, 0x25B6, 0x25B7,
    0x25BC, 0x25BD, 0x25C0, 0x25C1, 0x25C6, 0x25C7, 0x25CB, 0x25CF,
    0x2605, 0x2606, 0x2660, 0x2663, 0x2665, 0x2666, 0x266A, 0x266B,
    0x2713, 0x2714, 0x2717, 0x2718,
    # Common CJK & Fullwidth punctuation in 2-bpp HD anti-aliased quality
    0x3001, 0x3002, (0x3008, 0x3011), 0x3014, 0x3015, 0x30FB, 0x30FC,
    0xFF01, 0xFF08, 0xFF09, 0xFF0C, 0xFF0E, 0xFF1A, 0xFF1B, 0xFF1F,
]

TITLE_RANGES: list[tuple[int, int] | int] = [
    (0x0020, 0x007E),  # ASCII
    (0x00A0, 0x017F),  # Latin-1 + Latin Extended-A
    (0x01A0, 0x01B0),  # Horned O/U
    (0x0370, 0x03FF),  # Greek
    (0x0400, 0x045F),  # Cyrillic
    0x0490, 0x0491,
    (0x1EA0, 0x1EF9),  # Full Vietnamese
    (0x2010, 0x2026),  # Dashes, quotes, bullets, ellipsis
    0x2039, 0x203A,
    (0x20A0, 0x20BF),  # Currencies
    0x2103, 0x2109, 0x2116, 0x2122,
    (0x2190, 0x2193),
    0x2212, 0x2248, (0x2260, 0x2265),
    0x25B6, 0x25C0, 0x25CF, 0x2605, 0x2665, 0x2713, 0x2714, 0x2717,
    0x3001, 0x3002, 0x300C, 0x300D, 0x3010, 0x3011, 0x30FB,
    0xFF01, 0xFF08, 0xFF09, 0xFF0C, 0xFF1A, 0xFF1F,
]

HERO_RANGES: list[tuple[int, int] | int] = [
    (0x0020, 0x007E),
    (0x00A0, 0x017F),
    (0x01A0, 0x01B0),
    (0x1EA0, 0x1EF9),
    (0x2010, 0x2026),
    0x2039, 0x203A, 0x20AC, 0x2103, 0x2109, 0x2122,
    (0x2190, 0x2193),
    0x2212, 0x2248, 0x2260, 0x2264, 0x2265,
    0x25B6, 0x25C0, 0x25CF, 0x2605, 0x2665, 0x2713, 0x2714, 0x2717,
]

AUX_LATIN_RANGES: list[tuple[int, int] | int] = [
    (0x0020, 0x007E),
    (0x00A0, 0x00FF),
    (0x2010, 0x2026),
    0x2039, 0x203A, 0x20AC, 0x2103, 0x2109, 0x2122,
    (0x2190, 0x2193),
    0x2212, 0x2248, 0x2260, 0x2264, 0x2265,
    0x25B6, 0x25C0, 0x25CF, 0x2605, 0x2665, 0x2713, 0x2714, 0x2717,
]

MONO_RANGES: list[tuple[int, int] | int] = [
    (0x0020, 0x007E),
]

EXTRA_SYMBOL_EMOJI_CANDIDATES: list[tuple[int, int] | int] = [
    (0x231A, 0x231B), (0x23E9, 0x23FA),
    (0x2460, 0x2473),  # ①..⑳
    (0x2600, 0x26FF),  # Weather, stars, checkboxes, warning, lightning ⚡, gear ⚙, music, cards
    (0x2702, 0x27BF),  # Dingbats, scissors, checkmarks, crosses, sparkles, arrows
    (0x2B05, 0x2B07), 0x2B1B, 0x2B1C, 0x2B50, 0x2B55,
    0x1F300, 0x1F304, 0x1F305, 0x1F307, 0x1F30C, 0x1F30E, 0x1F30F,
    0x1F310, 0x1F311, 0x1F315, 0x1F320, 0x1F331, 0x1F332, 0x1F333,
    0x1F334, 0x1F335, 0x1F337, 0x1F33C, 0x1F33F, 0x1F341, 0x1F342,
    0x1F343, 0x1F34E, 0x1F353, 0x1F35C, 0x1F363, 0x1F369, 0x1F375,
    0x1F379, 0x1F37F, 0x1F393, 0x1F3A4, 0x1F3A7, 0x1F3A8, 0x1F3AC,
    0x1F3AE, 0x1F3B2, 0x1F3B8, 0x1F3B9, 0x1F3C0, 0x1F3C3, 0x1F3D6,
    0x1F408, 0x1F415, 0x1F419, 0x1F41D, 0x1F422, 0x1F426, 0x1F427,
    0x1F43B, 0x1F43C, 0x1F442, 0x1F451, 0x1F453, 0x1F464, 0x1F465,
    0x1F47D, 0x1F47E, 0x1F48E, 0x1F4A2, 0x1F4A3, 0x1F4A6, 0x1F4A8,
    0x1F4AD, 0x1F4B2, 0x1F4B3, 0x1F4B5, 0x1F4BC, 0x1F4BF, 0x1F4C1,
    0x1F4C2, 0x1F4C4, 0x1F4CB, 0x1F4CE, 0x1F4CF, 0x1F4D3, 0x1F4D6,
    0x1F4E1, 0x1F4E2, 0x1F4E6, 0x1F4E7, 0x1F4F0, 0x1F4F6, 0x1F4FA,
    0x1F4FB, 0x1F500, 0x1F501, 0x1F502, 0x1F504, 0x1F506, 0x1F507,
    0x1F508, 0x1F509, 0x1F50A, 0x1F50B, 0x1F50C, 0x1F50E, 0x1F513,
    0x1F515, 0x1F516, 0x1F517, 0x1F527, 0x1F528, 0x1F52C, 0x1F52D,
    0x1F550, 0x1F552, 0x1F5A5, 0x1F5A8, 0x1F5B1, 0x1F5C2, 0x1F5D1,
    0x1F5D3, 0x1F5DC, 0x1F5E3, 0x1F5FA, 0x1F682, 0x1F68C, 0x1F695,
    0x1F6B2, 0x1F6B6, 0x1F6AA, 0x1F6CC, 0x1F6CD, 0x1F6D2, 0x1F6E0,
    0x1F6E1, 0x1F6F0, 0x1F6F8, 0x1F9E9, 0x1F9ED, 0x1F9EE, 0x1F9F0,
    0x1F9F2, 0x1F9EA, 0x1FA79, 0x1FA7A, 0x1FA91, 0x1FA99,
]


def rgb565_to_lum(lo: int, hi: int) -> int:
    v = lo | (hi << 8)
    r = ((v >> 11) & 0x1F) * 255 // 31
    g = ((v >> 5) & 0x3F) * 255 // 63
    b = (v & 0x1F) * 255 // 31
    return (r * 77 + g * 150 + b * 29) >> 8


def convert_twemoji_2bpp(cp: int, raw768: list[int]) -> list[list[int]]:
    """Convert 16x16 RGB565A8 Twemoji sprite into 4-level (0..3) dimensional shading."""
    del cp
    lum = [[255] * 16 for _ in range(16)]
    alp = [[0] * 16 for _ in range(16)]
    opaque: list[int] = []
    for y in range(16):
        for x in range(16):
            idx = (y * 16 + x) * 2
            l = rgb565_to_lum(raw768[idx], raw768[idx + 1])
            a = raw768[512 + y * 16 + x]
            lum[y][x] = l
            alp[y][x] = a
            if a >= 96:
                opaque.append(l)
    if not opaque:
        return [[0] * 16 for _ in range(16)]

    so = sorted(opaque)
    lo_l = so[len(so) // 12]
    hi_l = so[(len(so) * 11) // 12]
    span = max(45, hi_l - lo_l)
    out = [[0] * 16 for _ in range(16)]

    for y in range(16):
        for x in range(16):
            a = alp[y][x]
            if a < 36:
                continue
            is_edge = False
            for dx, dy in ((-1, 0), (1, 0), (0, -1), (0, 1)):
                nx, ny = x + dx, y + dy
                if nx < 0 or nx >= 16 or ny < 0 or ny >= 16 or alp[ny][nx] < 55:
                    is_edge = True
                    break
            l = lum[y][x]
            if hi_l < 110:
                dark = 1.0 - (l / 220.0)
            else:
                dark = (hi_l + 28 - l) / (span + 38.0)
            dark = max(0.0, min(1.0, dark))
            if is_edge:
                dark = max(dark, 0.58)
            eff = dark * (a / 255.0)
            if eff >= 0.70:
                out[y][x] = 3
            elif eff >= 0.38:
                out[y][x] = 2
            elif eff >= 0.14:
                out[y][x] = 1
    return out


def quantize_grid_2bpp(raw: list[list[int]]) -> list[list[int]]:
    """Quantize an A8 FreeType bitmap onto calibrated SSD2683 4-gray UI levels.

    Calibrated SSD2683 UI LUT reflectances (measured in sRGB counts on NOTE4):
      a2=0 -> 1.000 (0% ink, OTP white paper)
      a2=1 -> 0.789 (21.1% ink, light anti-aliasing fringe)
      a2=2 -> 0.394 (60.6% ink, medium-dark curve/diagonal shoulder)
      a2=3 -> 0.000 (100% ink, razor-sharp solid black stem)

    Also strips uniform faint subpixel overhang (< 82) running parallel to a
    saturated (>= 225) straight vertical or horizontal stem so straight stems
    stay 100% crisp while curves and diagonals keep full 4-gray anti-aliasing.
    """
    rows = len(raw)
    cols = len(raw[0]) if rows else 0
    out = [[0] * cols for _ in range(rows)]
    for r in range(rows):
        for c in range(cols):
            a = raw[r][c]
            if a < 34:
                continue
            if a < 82:
                suppress = False
                for dc in (-1, 1):
                    nc = c + dc
                    if 0 <= nc < cols and raw[r][nc] >= 225:
                        same_up = r > 0 and abs(raw[r - 1][c] - a) <= 6 and raw[r - 1][nc] >= 225
                        same_dn = r + 1 < rows and abs(raw[r + 1][c] - a) <= 6 and raw[r + 1][nc] >= 225
                        if same_up or same_dn:
                            suppress = True
                            break
                if not suppress:
                    for dr in (-1, 1):
                        nr = r + dr
                        if 0 <= nr < rows and raw[nr][c] >= 225:
                            same_lt = c > 0 and abs(raw[r][c - 1] - a) <= 6 and raw[nr][c - 1] >= 225
                            same_rt = c + 1 < cols and abs(raw[r][c + 1] - a) <= 6 and raw[nr][c + 1] >= 225
                            if same_lt or same_rt:
                                suppress = True
                                break
                if suppress:
                    continue
            if a < 108:
                out[r][c] = 1
            elif a < 186:
                out[r][c] = 2
            else:
                out[r][c] = 3
    return out


def pack_2bpp_box(grid: list[list[int]]) -> tuple[bytes, int, int, int, int]:
    """Crop tight bounding box from a 2D 0..3 grid and pack MSB-first continuous 2-bpp bits."""
    h = len(grid)
    w = len(grid[0]) if h else 0
    min_x, min_y = w, h
    max_x, max_y = -1, -1
    for y in range(h):
        for x in range(w):
            if grid[y][x] > 0:
                if x < min_x:
                    min_x = x
                if x > max_x:
                    max_x = x
                if y < min_y:
                    min_y = y
                if y > max_y:
                    max_y = y
    if max_x < min_x or max_y < min_y:
        return b"", 0, 0, 0, 0

    bw = max_x - min_x + 1
    bh = max_y - min_y + 1
    total_px = bw * bh
    out = bytearray((total_px * 2 + 7) // 8)
    px_i = 0
    for y in range(min_y, max_y + 1):
        for x in range(min_x, max_x + 1):
            v = grid[y][x] & 0x03
            if v:
                byte_idx = px_i >> 2
                shift = 6 - ((px_i & 3) * 2)
                out[byte_idx] |= v << shift
            px_i += 1
    return bytes(out), bw, bh, min_x, min_y


def open_face(path: str, px_size: int) -> ctypes.POINTER(FT_FaceRec):
    face = ctypes.POINTER(FT_FaceRec)()
    assert ft.FT_New_Face(lib, path.encode(), 0, ctypes.byref(face)) == 0, f"Failed to open {path}"
    assert ft.FT_Set_Pixel_Sizes(face, 0, px_size) == 0
    return face


def rasterize_ft_2bpp(faces: list[ctypes.POINTER(FT_FaceRec)], cp: int) -> dict | None:
    if cp == 0x00A0:
        g0 = ft.FT_Get_Char_Index(faces[0], 0x0020)
        ft.FT_Load_Glyph(faces[0], g0, FT_LOAD_FLAGS)
        adv16 = max(48, (faces[0].contents.glyph.contents.advance.x + 2) >> 2)
        return {"cp": cp, "adv_w16": adv16, "box_w": 0, "box_h": 0, "ofs_x": 0, "ofs_y": 0, "bits": b""}

    for face in faces:
        gidx = ft.FT_Get_Char_Index(face, cp)
        if gidx == 0:
            continue
        if ft.FT_Load_Glyph(face, gidx, FT_LOAD_FLAGS) != 0:
            continue
        slot = face.contents.glyph.contents
        bm = slot.bitmap
        adv_w16 = max(16 if cp != 0x0020 else 48, (slot.advance.x + 2) >> 2)
        if bm.rows == 0 or bm.width == 0:
            if cp == 0x0020:
                return {"cp": cp, "adv_w16": adv_w16, "box_w": 0, "box_h": 0, "ofs_x": 0, "ofs_y": 0, "bits": b""}
            continue
        pitch = abs(bm.pitch)
        raw = [[bm.buffer[r * pitch + c] for c in range(bm.width)] for r in range(bm.rows)]
        grid = quantize_grid_2bpp(raw)
        has_ink = any(v > 0 for row in grid for v in row)
        if not has_ink and cp != 0x0020:
            continue
        bits, bw, bh, crop_x, crop_y = pack_2bpp_box(grid)
        ofs_x = max(-128, min(127, slot.bitmap_left + crop_x))
        ofs_y = max(-128, min(127, slot.bitmap_top - crop_y - bh))
        min_adv_px = ofs_x + bw
        if min_adv_px * 16 > adv_w16:
            adv_w16 = min_adv_px * 16
        return {
            "cp": cp,
            "adv_w16": adv_w16,
            "box_w": bw,
            "box_h": bh,
            "ofs_x": ofs_x,
            "ofs_y": ofs_y,
            "bits": bits,
        }
    return None


def build_cmaps(cps: list[int]) -> list[dict]:
    cmaps: list[dict] = []
    i = 0
    n = len(cps)
    while i < n:
        start_cp = cps[i]
        j = i + 1
        while j < n and cps[j] == cps[j - 1] + 1 and (cps[j] - start_cp + 1) <= 65535:
            j += 1
        contig_len = j - i
        if contig_len >= 16:
            cmaps.append({
                "type": "LV_FONT_FMT_TXT_CMAP_FORMAT0_TINY",
                "range_start": start_cp,
                "range_length": contig_len,
                "glyph_id_start": i + 1,
                "unicode_list": None,
            })
            i = j
            continue

        k = i + 1
        while k < n and (cps[k] - start_cp) <= 65534:
            run = 1
            while k + run < n and cps[k + run] == cps[k + run - 1] + 1:
                run += 1
            if run >= 32:
                break
            k += 1
        ulist = [cps[m] - start_cp for m in range(i, k)]
        cmaps.append({
            "type": "LV_FONT_FMT_TXT_CMAP_SPARSE_TINY",
            "range_start": start_cp,
            "range_length": (cps[k - 1] - start_cp) + 1,
            "glyph_id_start": i + 1,
            "unicode_list": ulist,
        })
        i = k
    return cmaps


def emit_lvgl_font_c(name: str, glyphs: list[dict], line_height: int, base_line: int, bpp: int = 2) -> tuple[str, int]:
    glyphs = sorted(glyphs, key=lambda g: g["cp"])
    cps = [g["cp"] for g in glyphs]
    cmaps = build_cmaps(cps)

    bm_chunks: list[str] = []
    dsc_lines: list[str] = [
        "    {.bitmap_index = 0, .adv_w = 0, .box_w = 0, .box_h = 0, .ofs_x = 0, .ofs_y = 0},"
    ]
    bm_offset = 0
    for g in glyphs:
        b = g["bits"]
        if b:
            hex_str = ", ".join(f"0x{x:02x}" for x in b)
            bm_chunks.append(f"    /* U+{g['cp']:04X} */ {hex_str},")
        dsc_lines.append(
            f"    {{.bitmap_index = {bm_offset}, .adv_w = {g['adv_w16']}, "
            f".box_w = {g['box_w']}, .box_h = {g['box_h']}, "
            f".ofs_x = {g['ofs_x']}, .ofs_y = {g['ofs_y']}}},"
        )
        bm_offset += len(b)

    if bm_offset == 0:
        bm_chunks.append("    0x00")
        bm_offset = 1

    ulist_defs: list[str] = []
    cmap_lines: list[str] = []
    ulist_bytes = 0
    for idx, cm in enumerate(cmaps):
        if cm["unicode_list"] is not None:
            uname = f"{name}_ulist_{idx}"
            vals = ", ".join(str(v) for v in cm["unicode_list"])
            ulist_defs.append(f"static const uint16_t {uname}[] = {{ {vals} }};")
            ulist_bytes += len(cm["unicode_list"]) * 2
            cmap_lines.append(
                f"    {{ .range_start = {cm['range_start']}, .range_length = {cm['range_length']}, "
                f".glyph_id_start = {cm['glyph_id_start']}, .unicode_list = {uname}, "
                f".glyph_id_ofs_list = NULL, .list_length = {len(cm['unicode_list'])}, "
                f".type = {cm['type']} }},"
            )
        else:
            cmap_lines.append(
                f"    {{ .range_start = {cm['range_start']}, .range_length = {cm['range_length']}, "
                f".glyph_id_start = {cm['glyph_id_start']}, .unicode_list = NULL, "
                f".glyph_id_ofs_list = NULL, .list_length = 0, "
                f".type = {cm['type']} }},"
            )

    est_flash = bm_offset + (len(glyphs) + 1) * 8 + ulist_bytes + len(cmaps) * 24 + 64
    lines = [
        f"/* ==== {name} ({len(glyphs)} glyphs, {bpp}-bpp, ~{est_flash} B flash) ==== */",
        f"static LV_ATTRIBUTE_LARGE_CONST const uint8_t {name}_glyph_bitmap[] = {{",
        *bm_chunks,
        "};",
        "",
        f"static const lv_font_fmt_txt_glyph_dsc_t {name}_glyph_dsc[] = {{",
        *dsc_lines,
        "};",
        "",
        *ulist_defs,
        f"static const lv_font_fmt_txt_cmap_t {name}_cmaps[] = {{",
        *cmap_lines,
        "};",
        "",
        f"static const lv_font_fmt_txt_dsc_t {name}_dsc = {{",
        f"    .glyph_bitmap = {name}_glyph_bitmap,",
        f"    .glyph_dsc = {name}_glyph_dsc,",
        f"    .cmaps = {name}_cmaps,",
        "    .kern_dsc = NULL,",
        "    .kern_scale = 0,",
        f"    .cmap_num = {len(cmaps)},",
        f"    .bpp = {bpp},",
        "    .kern_classes = 0,",
        "    .bitmap_format = 0,",
        "};",
        "",
        f"const lv_font_t {name} = {{",
        "#ifndef NOTE4_LVGL_FONT_SHIM",
        "    .get_glyph_dsc = lv_font_get_glyph_dsc_fmt_txt,",
        "    .get_glyph_bitmap = lv_font_get_bitmap_fmt_txt,",
        "#endif",
        f"    .line_height = {line_height},",
        f"    .base_line = {base_line},",
        "#ifndef NOTE4_LVGL_FONT_SHIM",
        "    .subpx = LV_FONT_SUBPX_NONE,",
        "    .underline_position = -1,",
        "    .underline_thickness = 1,",
        "#endif",
        f"    .dsc = &{name}_dsc,",
        "#ifndef NOTE4_LVGL_FONT_SHIM",
        "    .fallback = NULL,",
        "    .user_data = NULL,",
        "#endif",
        "};",
        "",
    ]
    return "\n".join(lines), est_flash


def build_ui_font(
    name: str,
    face_paths: list[str],
    px_size: int,
    line_height: int,
    base_line: int,
    cps: list[int],
) -> tuple[str, int, set[int]]:
    faces = [open_face(p, px_size) for p in face_paths]
    glyphs: list[dict] = []
    covered: set[int] = set()
    for cp in cps:
        g = rasterize_ft_2bpp(faces, cp)
        if g is not None:
            glyphs.append(g)
            covered.add(cp)
    for fc in faces:
        ft.FT_Done_Face(fc)
    code, sz = emit_lvgl_font_c(name, glyphs, line_height, base_line, bpp=2)
    print(f"Generated {name}: {len(glyphs)} glyphs, ~{sz / 1024:.1f} KB flash")
    return code, sz, covered


def build_emoji_2bpp_font(exclude_cps: set[int]) -> tuple[str, int, set[int]]:
    codes = [int(x, 16) for x in re.findall(r"0x[0-9A-Fa-f]+", EMOJI_H.read_text())]
    src = EMOJI_C.read_text()
    m_pix = re.search(r"PIXELS\[MUSE_EMOJI_COUNT\]\[PX \* PX \* 3\] = \{(.*?)\n\};", src, re.S)
    assert m_pix is not None
    blocks = re.findall(r"\{([^}]+)\}", m_pix.group(1))
    assert len(codes) == len(blocks)

    glyph_map: dict[int, dict] = {}
    for cp, blk in zip(codes, blocks):
        vals = [int(x, 16) for x in re.findall(r"0x[0-9A-Fa-f]+", blk)]
        grid = convert_twemoji_2bpp(cp, vals)
        bits, bw, bh, min_x, min_y = pack_2bpp_box(grid)
        if bw == 0 or bh == 0:
            continue
        ofs_y = 14 - (min_y + bh)
        glyph_map[cp] = {
            "cp": cp,
            "adv_w16": 17 * 16,
            "box_w": bw,
            "box_h": bh,
            "ofs_x": min_x,
            "ofs_y": ofs_y,
            "bits": bits,
        }

    f_sym2 = open_face(NOTO_SYM2, 15)
    f_sym1 = open_face(NOTO_SYM1, 15)
    f_djv = open_face(DEJAVU_REG, 15)
    extra_cps = expand_ranges(EXTRA_SYMBOL_EMOJI_CANDIDATES)
    for cp in extra_cps:
        if cp in glyph_map or cp in exclude_cps:
            continue
        g = rasterize_ft_2bpp([f_sym2, f_sym1, f_djv], cp)
        if g is not None and g["box_w"] > 0 and g["box_h"] > 0 and g["box_w"] <= 20 and g["box_h"] <= 18:
            adv_px = max((g["adv_w16"] + 8) >> 4, g["box_w"] + 2, 14 if cp >= 0x2600 else ((g["adv_w16"] + 8) >> 4))
            adv_px = min(18, adv_px)
            ofs_x = max(0, (adv_px - g["box_w"]) // 2)
            g["adv_w16"] = adv_px * 16
            g["ofs_x"] = ofs_x
            glyph_map[cp] = g

    ft.FT_Done_Face(f_sym2)
    ft.FT_Done_Face(f_sym1)
    ft.FT_Done_Face(f_djv)

    glyphs = [glyph_map[k] for k in sorted(glyph_map)]
    code, sz = emit_lvgl_font_c("note4_font_emoji_mono_16", glyphs, 16, 2, bpp=2)
    print(f"Generated note4_font_emoji_mono_16: {len(glyphs)} glyphs, ~{sz / 1024:.1f} KB flash")
    return code, sz, set(glyph_map.keys())


def main() -> None:
    common_cps = expand_ranges(COMMON_RANGES)
    title_cps = expand_ranges(TITLE_RANGES)
    hero_cps = expand_ranges(HERO_RANGES)
    aux_latin_cps = expand_ranges(AUX_LATIN_RANGES)
    mono_cps = expand_ranges(MONO_RANGES)

    reg_stack = [INTER_REG, NOTO_REG, DEJAVU_REG, NOTO_MATH, DROID_CJK, NOTO_SYM1, NOTO_SYM2]
    med_stack = [INTER_MED, NOTO_REG, DEJAVU_REG, NOTO_MATH, DROID_CJK, NOTO_SYM1, NOTO_SYM2]
    bold_stack = [INTER_BOLD, NOTO_BOLD, DEJAVU_BOLD, NOTO_MATH, DROID_CJK, NOTO_SYM1_BOLD, NOTO_SYM2]
    mono_reg_stack = [MONO_REG, DEJAVU_MONO_REG]
    mono_bold_stack = [MONO_BOLD, DEJAVU_MONO_BOLD]

    sections: list[str] = []
    total_bytes = 0

    c14r, s14r, _ = build_ui_font("note4_font_ui_14_reg", reg_stack, 14, 17, 3, common_cps)
    c14b, s14b, _ = build_ui_font("note4_font_ui_14_bold", bold_stack, 14, 17, 3, aux_latin_cps)
    c16r, s16r, cov16 = build_ui_font("note4_font_ui_16_reg", reg_stack, 16, 20, 4, common_cps)
    c16b, s16b, _ = build_ui_font("note4_font_ui_16_bold", bold_stack, 16, 20, 4, common_cps)
    c20r, s20r, _ = build_ui_font("note4_font_ui_20_reg", med_stack, 20, 24, 5, aux_latin_cps)
    c20b, s20b, _ = build_ui_font("note4_font_ui_20_bold", bold_stack, 20, 24, 5, title_cps)
    c28r, s28r, _ = build_ui_font("note4_font_ui_28_reg", reg_stack, 27, 32, 6, hero_cps)
    c28b, s28b, _ = build_ui_font("note4_font_ui_28_bold", bold_stack, 27, 32, 6, aux_latin_cps)
    cmr, smr, _ = build_ui_font("note4_font_mono_16_reg", mono_reg_stack, 15, 18, 3, mono_cps)
    cmb, smb, _ = build_ui_font("note4_font_mono_16_bold", mono_bold_stack, 15, 18, 3, mono_cps)

    twemoji_set = set(int(x, 16) for x in re.findall(r"0x[0-9A-Fa-f]+", EMOJI_H.read_text()))
    c_em, s_em, cov_em = build_emoji_2bpp_font(cov16 - twemoji_set)

    for c, s in [
        (c14r, s14r), (c14b, s14b),
        (c16r, s16r), (c16b, s16b),
        (c20r, s20r), (c20b, s20b),
        (c28r, s28r), (c28b, s28b),
        (cmr, smr), (cmb, smb),
        (c_em, s_em),
    ]:
        sections.append(c)
        total_bytes += s

    all_non_ascii_16 = sorted(cp for cp in (cov16 | cov_em) if cp >= 0x80)
    intervals: list[tuple[int, int]] = []
    for cp in all_non_ascii_16:
        if intervals and cp == intervals[-1][1] + 1:
            intervals[-1] = (intervals[-1][0], cp)
        else:
            intervals.append((cp, cp))

    emoji_intervals: list[tuple[int, int]] = []
    for cp in sorted(cov_em):
        if emoji_intervals and cp == emoji_intervals[-1][1] + 1:
            emoji_intervals[-1] = (emoji_intervals[-1][0], cp)
        else:
            emoji_intervals.append((cp, cp))

    hdr = """/*
 * Auto-generated by tools/muse/gen_note4_ui_fonts.py — DO NOT EDIT MANUALLY.
 *
 * High-Definition 2-bpp (4-Grayscale Anti-Aliased, LV_FONT_GLYPH_FORMAT_A2)
 * Inter + Roboto Mono + Multilingual + 4-Grayscale Emoji font family for ZecTrix NOTE4.
 */
#ifndef NOTE4_UI_FONTS_H_
#define NOTE4_UI_FONTS_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef NOTE4_LVGL_FONT_SHIM
#include "../../eink/lvgl_font/lvgl.h"
#else
#include "lvgl.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

extern const lv_font_t note4_font_ui_14_reg;
extern const lv_font_t note4_font_ui_14_bold;
extern const lv_font_t note4_font_ui_16_reg;
extern const lv_font_t note4_font_ui_16_bold;
extern const lv_font_t note4_font_ui_20_reg;
extern const lv_font_t note4_font_ui_20_bold;
extern const lv_font_t note4_font_ui_28_reg;
extern const lv_font_t note4_font_ui_28_bold;
extern const lv_font_t note4_font_mono_16_reg;
extern const lv_font_t note4_font_mono_16_bold;
extern const lv_font_t note4_font_emoji_mono_16;

bool note4_ui_has_native_glyph(uint32_t cp);
bool note4_ui_has_emoji_glyph(uint32_t cp);

#ifdef __cplusplus
}
#endif

#endif /* NOTE4_UI_FONTS_H_ */
"""
    (OUT_DIR / "note4_ui_fonts.h").write_text(hdr)

    iv_lines = [f"    {{ 0x{lo:05X}U, 0x{hi:05X}U }}," for lo, hi in intervals]
    em_lines = [f"    {{ 0x{lo:05X}U, 0x{hi:05X}U }}," for lo, hi in emoji_intervals]

    c_body = "\n".join([
        "/*",
        " * Auto-generated by tools/muse/gen_note4_ui_fonts.py — DO NOT EDIT MANUALLY.",
        " * Licenses: Inter (SIL OFL 1.1), Roboto Mono (Apache 2.0), Noto Sans & Symbols (SIL OFL 1.1),",
        " * DejaVu Sans (Bitstream Vera / Arev license), Twemoji (CC-BY 4.0).",
        " */",
        '#include "note4_ui_fonts.h"',
        "",
        "#ifndef LV_ATTRIBUTE_LARGE_CONST",
        "#define LV_ATTRIBUTE_LARGE_CONST",
        "#endif",
        "",
        *sections,
        "typedef struct { uint32_t lo; uint32_t hi; } note4_cp_range_t;",
        "",
        f"static const note4_cp_range_t kNote4NativeRanges[{len(intervals)}] = {{",
        *iv_lines,
        "};",
        "",
        f"static const note4_cp_range_t kNote4EmojiRanges[{len(emoji_intervals)}] = {{",
        *em_lines,
        "};",
        "",
        "static bool range_contains(const note4_cp_range_t *arr, uint32_t count, uint32_t cp)",
        "{",
        "    uint32_t lo = 0, hi = count;",
        "    while (lo < hi) {",
        "        uint32_t mid = lo + ((hi - lo) >> 1);",
        "        if (cp < arr[mid].lo) {",
        "            hi = mid;",
        "        } else if (cp > arr[mid].hi) {",
        "            lo = mid + 1;",
        "        } else {",
        "            return true;",
        "        }",
        "    }",
        "    return false;",
        "}",
        "",
        "bool note4_ui_has_native_glyph(uint32_t cp)",
        "{",
        "    if (cp >= 0x20U && cp <= 0x7EU) return true;",
        f"    return range_contains(kNote4NativeRanges, {len(intervals)}U, cp);",
        "}",
        "",
        "bool note4_ui_has_emoji_glyph(uint32_t cp)",
        "{",
        f"    return range_contains(kNote4EmojiRanges, {len(emoji_intervals)}U, cp);",
        "}",
        "",
        "/* Zero-cost 32-byte alias so upstream muse_ui.c / muse_lang.c accented-Latin fallback",
        " * uses 2-bpp anti-aliased Inter 16 directly without linking 1-bpp muse_font_latin_16.c */",
        "#if !defined(NOTE4_HOST_TEST)",
        "const lv_font_t muse_font_latin_16 = {",
        "#ifndef NOTE4_LVGL_FONT_SHIM",
        "    .get_glyph_dsc = lv_font_get_glyph_dsc_fmt_txt,",
        "    .get_glyph_bitmap = lv_font_get_bitmap_fmt_txt,",
        "#endif",
        "    .line_height = 20,",
        "    .base_line = 4,",
        "#ifndef NOTE4_LVGL_FONT_SHIM",
        "    .subpx = LV_FONT_SUBPX_NONE,",
        "    .underline_position = -1,",
        "    .underline_thickness = 1,",
        "#endif",
        "    .dsc = &note4_font_ui_16_reg_dsc,",
        "#ifndef NOTE4_LVGL_FONT_SHIM",
        "    .fallback = NULL,",
        "    .user_data = NULL,",
        "#endif",
        "};",
        "#endif",
        "",
    ])
    (OUT_DIR / "note4_ui_fonts.c").write_text(c_body)
    print(f"Total estimated flash across all 11 2-bpp HD fonts: {total_bytes / 1024:.1f} KB")


if __name__ == "__main__":
    main()
