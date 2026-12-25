#!/usr/bin/env python3
"""Generate crisp 1-bpp mono-hinted UI & Emoji LVGL fonts for ZecTrix NOTE4.

Uses system FreeType (`FT_LOAD_TARGET_MONO | FT_LOAD_MONOCHROME`) on DejaVu Sans
Regular & Bold (which carry hand-authored TrueType 1-bit monochrome bytecode
hinting instructions) plus NotoSansSymbols2 and 1-bit feature-preserving
conversion of `muse_font_emoji_16.c` sprites.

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

DEJAVU_REG = "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"
DEJAVU_BOLD = "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"
NOTO_SYM2 = "/usr/share/fonts/truetype/noto/NotoSansSymbols2-Regular.ttf"
NOTO_SYM1 = "/usr/share/fonts/truetype/noto/NotoSansSymbols-Regular.ttf"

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
FT_LOAD_MONOCHROME = 1 << 12
FT_LOAD_TARGET_MONO = (2 & 15) << 16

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
    # Remove soft-hyphen and zero-width invisibles from visible glyph tables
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

EXTRA_SYMBOL_EMOJI_CANDIDATES: list[tuple[int, int] | int] = [
    (0x231A, 0x231B), (0x23E9, 0x23FA),
    (0x2460, 0x2473),  # ①..⑳
    (0x2600, 0x26FF),  # Weather, stars, checkboxes, warning, lightning ⚡, gear ⚙, music, cards
    (0x2702, 0x27BF),  # Dingbats, scissors, checkmarks, crosses, sparkles, arrows
    (0x2B05, 0x2B07), 0x2B1B, 0x2B1C, 0x2B50, 0x2B55,
    # High-frequency supplemental pictographs if present in NotoSansSymbols2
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


def convert_twemoji_1bpp(cp: int, raw768: list[int]) -> list[list[int]]:
    lum = [[255] * 16 for _ in range(16)]
    alp = [[0] * 16 for _ in range(16)]
    opaque_lums: list[int] = []
    for y in range(16):
        for x in range(16):
            idx = (y * 16 + x) * 2
            l = rgb565_to_lum(raw768[idx], raw768[idx + 1])
            a = raw768[512 + y * 16 + x]
            lum[y][x] = l
            alp[y][x] = a
            if a >= 105:
                opaque_lums.append(l)
    if not opaque_lums:
        return [[0] * 16 for _ in range(16)]

    s_lums = sorted(opaque_lums)
    n = len(s_lums)
    min_l = s_lums[0]
    p10 = s_lums[n // 10]
    p25 = s_lums[n // 4]
    med = s_lums[n // 2]
    p75 = s_lums[(3 * n) // 4]
    max_l = s_lums[-1]
    dyn = p75 - p25

    out = [[0] * 16 for _ in range(16)]
    has_bright_fg = (max_l >= 225) and (sum(1 for v in opaque_lums if v >= 210) >= 10)
    is_badge_bg = has_bright_fg and (med < 175) and (cp in (0x2705, 0x27A1, 0x26D4, 0x1F6AB, 0x1F6A8))
    has_dark_details = (min_l < med - 45) and (p10 < med - 25)
    dark_frac = sum(1 for v in opaque_lums if v < 145) / n
    is_solid_silhouette = (dark_frac > 0.72) and (dyn < 38) and (not has_dark_details)

    for y in range(16):
        for x in range(16):
            a = alp[y][x]
            if a < 96:
                continue
            is_edge = False
            for dx, dy in ((-1, 0), (1, 0), (0, -1), (0, 1)):
                nx, ny = x + dx, y + dy
                if nx < 0 or nx >= 16 or ny < 0 or ny >= 16 or alp[ny][nx] < 96:
                    is_edge = True
                    break
            l = lum[y][x]
            if is_badge_bg:
                out[y][x] = 0 if (l >= 195 and not is_edge) else 1
            elif is_solid_silhouette:
                if l < 205:
                    out[y][x] = 1
            else:
                nb_sum, nb_cnt = 0, 0
                for dy in (-1, 0, 1):
                    for dx in (-1, 0, 1):
                        if dx == 0 and dy == 0:
                            continue
                        nx, ny = x + dx, y + dy
                        if 0 <= nx < 16 and 0 <= ny < 16 and alp[ny][nx] >= 96:
                            nb_sum += lum[ny][nx]
                            nb_cnt += 1
                nb_avg = (nb_sum / nb_cnt) if nb_cnt else l
                dark_thresh = min(110, int(med * 0.68)) if med < 140 else 112
                is_dark_feature = (l < dark_thresh) or (l + 24 < nb_avg) or (med > 155 and l < med - 40)
                if is_edge or is_dark_feature:
                    out[y][x] = 0 if (l > 222 and not is_edge) else 1
    return out


def pack_1bpp_box(grid: list[list[int]]) -> tuple[bytes, int, int, int, int]:
    """Crop tight bounding box from a 2D 0/1 grid and pack MSB-first continuous bits."""
    h = len(grid)
    w = len(grid[0]) if h else 0
    min_x, min_y = w, h
    max_x, max_y = -1, -1
    for y in range(h):
        for x in range(w):
            if grid[y][x]:
                if x < min_x:
                    min_x = x
                if x > max_x:
                    max_x = x
                if y < min_y:
                    min_y = y
                if y > max_y:
                    max_y = y
    if max_x < min_x:
        return b"", 0, 0, 0, 0
    bw = max_x - min_x + 1
    bh = max_y - min_y + 1
    nbits = bw * bh
    out = bytearray((nbits + 7) // 8)
    bit_i = 0
    for y in range(min_y, max_y + 1):
        for x in range(min_x, max_x + 1):
            if grid[y][x]:
                out[bit_i >> 3] |= 0x80 >> (bit_i & 7)
            bit_i += 1
    return bytes(out), bw, bh, min_x, min_y


def open_face(path: str, px_size: int) -> ctypes.POINTER(FT_FaceRec):
    face = ctypes.POINTER(FT_FaceRec)()
    assert ft.FT_New_Face(lib, path.encode(), 0, ctypes.byref(face)) == 0
    assert ft.FT_Set_Pixel_Sizes(face, 0, px_size) == 0
    return face


def rasterize_ft_mono(faces: list[ctypes.POINTER(FT_FaceRec)], cp: int) -> dict | None:
    if cp == 0x00A0:  # NBSP uses space advance
        g0 = ft.FT_Get_Char_Index(faces[0], 0x0020)
        ft.FT_Load_Glyph(faces[0], g0, FT_LOAD_RENDER | FT_LOAD_MONOCHROME | FT_LOAD_TARGET_MONO)
        adv = max(3, faces[0].contents.glyph.contents.advance.x >> 6)
        return {"cp": cp, "adv_px": adv, "box_w": 0, "box_h": 0, "ofs_x": 0, "ofs_y": 0, "bits": b""}

    for face in faces:
        gidx = ft.FT_Get_Char_Index(face, cp)
        if gidx == 0:
            continue
        if ft.FT_Load_Glyph(face, gidx, FT_LOAD_RENDER | FT_LOAD_MONOCHROME | FT_LOAD_TARGET_MONO) != 0:
            continue
        slot = face.contents.glyph.contents
        bm = slot.bitmap
        adv_px = max(1 if cp != 0x0020 else 3, slot.advance.x >> 6)
        if bm.rows == 0 or bm.width == 0:
            if cp == 0x0020:
                return {"cp": cp, "adv_px": adv_px, "box_w": 0, "box_h": 0, "ofs_x": 0, "ofs_y": 0, "bits": b""}
            continue
        grid = [[0] * bm.width for _ in range(bm.rows)]
        has_ink = False
        for r in range(bm.rows):
            row_base = r * abs(bm.pitch)
            for c in range(bm.width):
                if bm.buffer[row_base + (c >> 3)] & (0x80 >> (c & 7)):
                    grid[r][c] = 1
                    has_ink = True
        if not has_ink and cp != 0x0020:
            continue
        bits, bw, bh, crop_x, crop_y = pack_1bpp_box(grid)
        # FreeType bitmap_top is y of row 0 above baseline.
        # After cropping top by crop_y and height bh, bottom row is at (bitmap_top - crop_y - bh) above baseline.
        ofs_x = max(-128, min(127, slot.bitmap_left + crop_x))
        ofs_y = max(-128, min(127, slot.bitmap_top - crop_y - bh))
        if ofs_x + bw > adv_px:
            adv_px = max(adv_px, ofs_x + bw)
        return {
            "cp": cp,
            "adv_px": adv_px,
            "box_w": bw,
            "box_h": bh,
            "ofs_x": ofs_x,
            "ofs_y": ofs_y,
            "bits": bits,
        }
    return None


def build_cmaps(cps: list[int]) -> list[dict]:
    """Partition sorted codepoints into LVGL FORMAT0_TINY or SPARSE_TINY cmaps (range_length <= 65535)."""
    cmaps: list[dict] = []
    i = 0
    n = len(cps)
    while i < n:
        start_cp = cps[i]
        # Greedily check contiguous run first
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

        # Otherwise pack sparse chunk up to span <= 65534 (or stop before a long contiguous run >= 32)
        k = i + 1
        while k < n and (cps[k] - start_cp) <= 65534:
            # Stop if a >=32 contiguous block begins at k
            run = 1
            while k + run < n and cps[k + run] == cps[k + run - 1] + 1 and run < 32:
                run += 1
            if run >= 32:
                break
            k += 1
        chunk = cps[i:k]
        if len(chunk) == (chunk[-1] - chunk[0] + 1):
            cmaps.append({
                "type": "LV_FONT_FMT_TXT_CMAP_FORMAT0_TINY",
                "range_start": chunk[0],
                "range_length": len(chunk),
                "glyph_id_start": i + 1,
                "unicode_list": None,
            })
        else:
            cmaps.append({
                "type": "LV_FONT_FMT_TXT_CMAP_SPARSE_TINY",
                "range_start": chunk[0],
                "range_length": chunk[-1] - chunk[0] + 1,
                "glyph_id_start": i + 1,
                "unicode_list": [cp - chunk[0] for cp in chunk],
            })
        i = k
    return cmaps


def emit_lvgl_font_c(name: str, glyphs: list[dict], line_height: int, base_line: int) -> tuple[str, int]:
    glyphs = sorted(glyphs, key=lambda g: g["cp"])
    cps = [g["cp"] for g in glyphs]
    bitmap = bytearray()
    dsc_lines = [
        "    {.bitmap_index = 0, .adv_w = 0, .box_w = 0, .box_h = 0, .ofs_x = 0, .ofs_y = 0}, /* id=0 */"
    ]
    for g in glyphs:
        b_idx = len(bitmap)
        bits = g["bits"]
        if not bits:
            # Keep 1 zero byte if bitmap empty so index stays valid
            if len(bitmap) == 0:
                bitmap.append(0)
                b_idx = 0
        else:
            bitmap.extend(bits)
        adv16 = min(4095, max(0, g["adv_px"] * 16))
        dsc_lines.append(
            f"    {{.bitmap_index = {b_idx}, .adv_w = {adv16}, .box_w = {g['box_w']}, "
            f".box_h = {g['box_h']}, .ofs_x = {g['ofs_x']}, .ofs_y = {g['ofs_y']}}}, /* U+{g['cp']:04X} */"
        )
    if len(bitmap) == 0:
        bitmap.append(0)
    assert len(bitmap) < (1 << 20), f"{name} bitmap exceeds 20-bit index"

    cmaps = build_cmaps(cps)
    assert len(cmaps) < 512

    out: list[str] = []
    out.append(f"/* ---- {name} ({len(glyphs)} glyphs, {len(bitmap)} bitmap bytes) ---- */")
    out.append(f"static LV_ATTRIBUTE_LARGE_CONST const uint8_t {name}_bitmap[] = {{")
    for i in range(0, len(bitmap), 16):
        row = ", ".join(f"0x{b:02x}" for b in bitmap[i : i + 16])
        out.append(f"    {row},")
    out.append("};\n")

    out.append(f"static const lv_font_fmt_txt_glyph_dsc_t {name}_glyph_dsc[] = {{")
    out.extend(dsc_lines)
    out.append("};\n")

    for ci, cm in enumerate(cmaps):
        if cm["unicode_list"] is not None:
            ulist = cm["unicode_list"]
            out.append(f"static const uint16_t {name}_ulist_{ci}[] = {{")
            for j in range(0, len(ulist), 12):
                row = ", ".join(f"0x{v:04x}" for v in ulist[j : j + 12])
                out.append(f"    {row},")
            out.append("};")

    out.append(f"static const lv_font_fmt_txt_cmap_t {name}_cmaps[] = {{")
    for ci, cm in enumerate(cmaps):
        ul_ptr = f"{name}_ulist_{ci}" if cm["unicode_list"] is not None else "NULL"
        ul_len = len(cm["unicode_list"]) if cm["unicode_list"] is not None else 0
        out.append(
            f"    {{ .range_start = {cm['range_start']}U, .range_length = {cm['range_length']}U, "
            f".glyph_id_start = {cm['glyph_id_start']}U, .unicode_list = {ul_ptr}, "
            f".glyph_id_ofs_list = NULL, .list_length = {ul_len}U, .type = {cm['type']} }},"
        )
    out.append("};\n")

    out.append(f"static const lv_font_fmt_txt_dsc_t {name}_dsc = {{")
    out.append(f"    .glyph_bitmap = {name}_bitmap,")
    out.append(f"    .glyph_dsc = {name}_glyph_dsc,")
    out.append(f"    .cmaps = {name}_cmaps,")
    out.append("    .kern_dsc = NULL,")
    out.append("    .kern_scale = 0,")
    out.append(f"    .cmap_num = {len(cmaps)},")
    out.append("    .bpp = 1,")
    out.append("    .kern_classes = 0,")
    out.append("    .bitmap_format = 0,")
    out.append("};\n")

    out.append(f"const lv_font_t {name} = {{")
    out.append("    .get_glyph_dsc = lv_font_get_glyph_dsc_fmt_txt,")
    out.append("    .get_glyph_bitmap = lv_font_get_bitmap_fmt_txt,")
    out.append(f"    .line_height = {line_height},")
    out.append(f"    .base_line = {base_line},")
    out.append("    .subpx = LV_FONT_SUBPX_NONE,")
    out.append("    .underline_position = -1,")
    out.append("    .underline_thickness = 1,")
    out.append(f"    .dsc = &{name}_dsc,")
    out.append("    .fallback = NULL,")
    out.append("    .user_data = NULL,")
    out.append("};\n")

    approx_flash = len(bitmap) + (len(glyphs) + 1) * 8 + len(cmaps) * 24 + sum(
        (len(cm["unicode_list"]) * 2 if cm["unicode_list"] else 0) for cm in cmaps
    )
    return "\n".join(out), approx_flash


def build_ui_font(name: str, primary_ttf: str, px_size: int, line_height: int, base_line: int, cps: list[int]) -> tuple[str, int, set[int]]:
    f_main = open_face(primary_ttf, px_size)
    f_sym1 = open_face(NOTO_SYM1, px_size)
    f_sym2 = open_face(NOTO_SYM2, px_size)
    faces = [f_main, f_sym1, f_sym2]
    glyphs: list[dict] = []
    covered: set[int] = set()
    for cp in cps:
        g = rasterize_ft_mono(faces, cp)
        if g is not None:
            glyphs.append(g)
            covered.add(cp)
    for fc in faces:
        ft.FT_Done_Face(fc)
    code, sz = emit_lvgl_font_c(name, glyphs, line_height, base_line)
    print(f"Generated {name}: {len(glyphs)} glyphs, ~{sz / 1024:.1f} KB flash")
    return code, sz, covered


def build_emoji_mono_font(exclude_cps: set[int]) -> tuple[str, int, set[int]]:
    codes = [int(x, 16) for x in re.findall(r"0x[0-9A-Fa-f]+", EMOJI_H.read_text())]
    src = EMOJI_C.read_text()
    m_pix = re.search(r"PIXELS\[MUSE_EMOJI_COUNT\]\[PX \* PX \* 3\] = \{(.*?)\n\};", src, re.S)
    assert m_pix is not None
    blocks = re.findall(r"\{([^}]+)\}", m_pix.group(1))
    assert len(codes) == len(blocks)

    glyph_map: dict[int, dict] = {}
    # Baseline for 16x16 emoji font: line_height=16, base_line=2 -> asc=14 (rows 0..15 => ofs_y = 14 - (min_y + bh))
    for cp, blk in zip(codes, blocks):
        vals = [int(x, 16) for x in re.findall(r"0x[0-9A-Fa-f]+", blk)]
        grid = convert_twemoji_1bpp(cp, vals)
        bits, bw, bh, min_x, min_y = pack_1bpp_box(grid)
        if bw == 0 or bh == 0:
            continue
        ofs_y = 14 - (min_y + bh)
        glyph_map[cp] = {
            "cp": cp,
            "adv_px": 17,
            "box_w": bw,
            "box_h": bh,
            "ofs_x": min_x,
            "ofs_y": ofs_y,
            "bits": bits,
        }

    # Add extra symbols & pictographs from NotoSansSymbols2 / NotoSansSymbols / DejaVuSans
    f_sym2 = open_face(NOTO_SYM2, 15)
    f_sym1 = open_face(NOTO_SYM1, 15)
    f_djv = open_face(DEJAVU_REG, 15)
    extra_cps = expand_ranges(EXTRA_SYMBOL_EMOJI_CANDIDATES)
    for cp in extra_cps:
        if cp in glyph_map or cp in exclude_cps:
            continue
        g = rasterize_ft_mono([f_sym2, f_sym1, f_djv], cp)
        if g is not None and g["box_w"] > 0 and g["box_h"] > 0 and g["box_w"] <= 20 and g["box_h"] <= 18:
            # Center nicely in a 16..17px cell if wide symbol
            adv = max(g["adv_px"], g["box_w"] + 2, 14 if cp >= 0x2600 else g["adv_px"])
            ofs_x = max(0, (adv - g["box_w"]) // 2)
            g["adv_px"] = min(18, adv)
            g["ofs_x"] = ofs_x
            glyph_map[cp] = g

    ft.FT_Done_Face(f_sym2)
    ft.FT_Done_Face(f_sym1)
    ft.FT_Done_Face(f_djv)

    glyphs = [glyph_map[k] for k in sorted(glyph_map)]
    code, sz = emit_lvgl_font_c("note4_font_emoji_mono_16", glyphs, 16, 2)
    print(f"Generated note4_font_emoji_mono_16: {len(glyphs)} glyphs, ~{sz / 1024:.1f} KB flash")
    return code, sz, set(glyph_map.keys())


def main() -> None:
    common_cps = expand_ranges(COMMON_RANGES)
    hero_cps = expand_ranges(HERO_RANGES)

    sections: list[str] = []
    total_bytes = 0

    c14r, s14r, _ = build_ui_font("note4_font_ui_14_reg", DEJAVU_REG, 13, 16, 3, common_cps)
    c14b, s14b, _ = build_ui_font("note4_font_ui_14_bold", DEJAVU_BOLD, 13, 16, 3, common_cps)
    c16r, s16r, cov16 = build_ui_font("note4_font_ui_16_reg", DEJAVU_REG, 15, 19, 4, common_cps)
    c16b, s16b, _ = build_ui_font("note4_font_ui_16_bold", DEJAVU_BOLD, 15, 19, 4, common_cps)
    c20r, s20r, _ = build_ui_font("note4_font_ui_20_reg", DEJAVU_REG, 19, 23, 5, common_cps)
    c20b, s20b, _ = build_ui_font("note4_font_ui_20_bold", DEJAVU_BOLD, 19, 23, 5, common_cps)
    c28r, s28r, _ = build_ui_font("note4_font_ui_28_reg", DEJAVU_REG, 25, 31, 6, hero_cps)
    c28b, s28b, _ = build_ui_font("note4_font_ui_28_bold", DEJAVU_BOLD, 25, 31, 6, hero_cps)

    # Keep Twemoji codepoints in emoji_mono_16 even if DejaVu had a small text dingbat (e.g. U+2665/U+2764/U+26A0),
    # while skipping non-emoji punctuation/math already in cov16.
    twemoji_set = set(int(x, 16) for x in re.findall(r"0x[0-9A-Fa-f]+", EMOJI_H.read_text()))
    c_em, s_em, cov_em = build_emoji_mono_font(cov16 - twemoji_set)

    for c, s in [
        (c14r, s14r), (c14b, s14b),
        (c16r, s16r), (c16b, s16b),
        (c20r, s20r), (c20b, s20b),
        (c28r, s28r), (c28b, s28b),
        (c_em, s_em),
    ]:
        sections.append(c)
        total_bytes += s

    all_non_ascii_16 = sorted(cp for cp in (cov16 | cov_em) if cp >= 0x80)
    # Coalesce into [lo, hi] intervals for fast O(log N) lookup in muse_text.c!
    intervals: list[tuple[int, int]] = []
    for cp in all_non_ascii_16:
        if intervals and cp == intervals[-1][1] + 1:
            intervals[-1] = (intervals[-1][0], cp)
        else:
            intervals.append((cp, cp))

    hdr = """/*
 * Auto-generated by tools/muse/gen_note4_ui_fonts.py
 *
 * Crisp 1-bpp (LV_FONT_GLYPH_FORMAT_A1) mono-hinted DejaVu Sans Regular/Bold
 * UI fonts (covering Latin, Vietnamese, Greek, Cyrillic, currency, math,
 * arrows, and typography) + 16x16 1-bpp monochrome emoji & symbol font for the
 * ZecTrix NOTE4 400x300 e-paper display.
 *
 * Font licenses:
 *   - Bitstream Vera / DejaVu Fonts License (freely redistributable)
 *   - SIL Open Font License 1.1 (Noto Sans Symbols)
 *   - CC-BY 4.0 (Twemoji v16.0.1 graphics via muse_font_emoji_16.c)
 */
#pragma once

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
extern const lv_font_t note4_font_emoji_mono_16;

/* True if cp (>= 0x80) has a native 1-bpp glyph in note4_font_ui_16_reg or note4_font_emoji_mono_16. */
bool note4_ui_has_native_glyph(uint32_t cp);

/* True if cp (>= 0x2300) has a native 1-bpp symbol/emoji glyph in note4_font_emoji_mono_16. */
bool note4_ui_has_emoji_glyph(uint32_t cp);

#ifdef __cplusplus
}
#endif
"""

    emoji_intervals: list[tuple[int, int]] = []
    for cp in sorted(cov_em):
        if emoji_intervals and cp == emoji_intervals[-1][1] + 1:
            emoji_intervals[-1] = (emoji_intervals[-1][0], cp)
        else:
            emoji_intervals.append((cp, cp))

    c_out: list[str] = [
        "/*",
        " * Auto-generated by tools/muse/gen_note4_ui_fonts.py — DO NOT EDIT MANUALLY.",
        " */",
        '#include "note4_ui_fonts.h"',
        "",
    ]
    c_out.extend(sections)

    c_out.append("typedef struct { uint32_t lo; uint32_t hi; } note4_cp_range_t;\n")
    c_out.append("static const note4_cp_range_t kNote4NativeRanges[] = {")
    for lo, hi in intervals:
        c_out.append(f"    {{ 0x{lo:05X}U, 0x{hi:05X}U }},")
    c_out.append("};\n")

    c_out.append("static const note4_cp_range_t kNote4EmojiRanges[] = {")
    for lo, hi in emoji_intervals:
        c_out.append(f"    {{ 0x{lo:05X}U, 0x{hi:05X}U }},")
    c_out.append("};\n")

    c_out.append("""static bool in_ranges(const note4_cp_range_t *arr, size_t n, uint32_t cp)
{
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (cp < arr[mid].lo) {
            hi = mid;
        } else if (cp > arr[mid].hi) {
            lo = mid + 1;
        } else {
            return true;
        }
    }
    return false;
}

bool note4_ui_has_native_glyph(uint32_t cp)
{
    if (cp >= 0x20U && cp <= 0x7EU) return true;
    return in_ranges(kNote4NativeRanges, sizeof(kNote4NativeRanges) / sizeof(kNote4NativeRanges[0]), cp);
}

bool note4_ui_has_emoji_glyph(uint32_t cp)
{
    return in_ranges(kNote4EmojiRanges, sizeof(kNote4EmojiRanges) / sizeof(kNote4EmojiRanges[0]), cp);
}
""")

    (OUT_DIR / "note4_ui_fonts.h").write_text(hdr)
    (OUT_DIR / "note4_ui_fonts.c").write_text("\n".join(c_out))
    print(f"Total estimated flash across all 9 1-bpp fonts: {total_bytes / 1024:.1f} KB "
          f"({len(intervals)} native intervals, {len(emoji_intervals)} emoji intervals)")


if __name__ == "__main__":
    main()
