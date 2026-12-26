#!/usr/bin/env python3
"""Generate 2-bpp (4-Grayscale Anti-Aliased) Noto Sans CJK HK 16px LVGL font for ZecTrix NOTE4.

Replaces 1-bpp GNU Unifont (`fonts/muse_font_cjk_16.c`, 1,205 KB pixel art) on NOTE4 with
high-definition 2-bpp (`LV_FONT_GLYPH_FORMAT_A2`) `Noto Sans CJK HK` Regular (SIL OFL 1.1)
using native Adobe CFF stem/zone hinting (`FT_LOAD_RENDER | FT_LOAD_NO_BITMAP`), parallel
stem-overhang de-haloing, and dark-boosted 4-gray quantization calibrated to NOTE4's
SSD2683 UI waveform (`[0.000, 0.394, 0.789, 1.000]`).

Splits the ~18,150-glyph set across two chained LVGL font descriptors
(`muse_font_cjk_16` -> `.fallback = &note4_font_cjk_16_ext`) so each `glyph_bitmap[]`
stays well under LVGL's 20-bit `bitmap_index` ceiling (1,048,575 bytes) without requiring
`CONFIG_LV_FONT_FMT_TXT_LARGE`, while fitting comfortably inside the 4 MB dual-OTA slot.

Coverage:
  - 100% of Standard Big5 Level 1 + Level 2 & CP950 Traditional Chinese
  - 100% of Hong Kong HKSCS BMP Traditional/Cantonese characters + curated Ext-A/Ext-B Cantonese
  - 100% of GB2312 Simplified Chinese + common modern Simplified characters
  - Full CJK Symbols & Punctuation, Fullwidth/Halfwidth forms, Bopomofo, Hiragana, Katakana,
    and JIS X 0208 Level 1 Japanese Kanji

Output:
  - esp32/components/muse/boards/note4/note4_cjk_font.c
"""

from __future__ import annotations

import ctypes
from pathlib import Path

import gen_note4_ui_fonts as base

REPO_ESP32 = Path(__file__).resolve().parents[2]
OUT_C = REPO_ESP32 / "components" / "muse" / "boards" / "note4" / "note4_cjk_font.c"

NOTO_CJK_TTC = "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc"
NOTO_CJK_HK_FACE_INDEX = 4  # "Noto Sans CJK HK Regular"

FT_LOAD_RENDER = 1 << 2
FT_LOAD_NO_BITMAP = 1 << 3
CJK_FT_LOAD_FLAGS = FT_LOAD_RENDER | FT_LOAD_NO_BITMAP

# Keep each part's glyph_bitmap well below LVGL's 20-bit bitmap_index (1,048,575 B)
MAX_PART_BITMAP_BYTES = 720_000

# Curated Cantonese Ext-A (U+3400..U+4DBF), Ext-B (U+20000..U+2A6DF), & modern colloquial Hanzi
EXTRA_CANTONESE_AND_MODERN_CHARS = (
    "𠵱𠺢𠹌𡃁𡁵𢳂𣲷𤓓𤷪𥄫𥅈𧨾𨋢𨳒𨳊𨶙㗎𩶘𪘲"
    "𠜎𠝹𠱂𠲖𠳏𠴕𠵼𠶧𠸏𠹺𠺘𠻗𠼮𠽌𠾍𠿪"
    "𡀔𡁯𡂡𡃇𡄯𡅏𡇙𡈼𡋾𡌺𡍵𢆡𢛴𢞵𢠃𢤹𢥞𢫏𢬿𢭃𢯎𢱕𢱑𢲡𢴈𢵌𢶍"
    "𣁽𣄽𣇸𣈴𣊬𣍐𣏹𣐀𣑯𣓿𣗳𣘚𣛮𣜭𣝕𤆥𤇼𤊕𤌍𤎌𤏸𤐵𤑕𤒼𤓖𤔡𤘪𤙴𤚥𤛮"
    "𥀬𥁒𥂝𥇍𥈲𥊙𥌎𥎝𥐥𥑮𥔿𥕛𥖁𦂥𦅛𦆲𦈏𦉘𦊓𦋐𦌵𦍑𦎾𦏸𦐒"
    "𧊅𧋦𧌇𧍒𧎚𧏿𧐢𧑐𧒄𧔠𧕴𧖣𧗠𧘹𧙗𨂽𨃩𨄮𨅝𨆯𨇁𨈇𨉖𨊰𨌆𨍭𨎮𨐌"
    "㓤㔆㕷㖡㗾㘉㚷㛦㜺㞾㟲㠀㡳㣇㤙㥸㦒㧻㨘㩧㪐㫻㬹㭎㮾㯋"
    "嘅嗰啲咗喺咁噉嚟揾搵畀俾冇係唔咩吖呀喎囉啫嘛㗎喇晒嘥唞喐嗌啱啩"
    "靚正勁掂搞掂傾偈食飯飲茶搭車返工放工收工買嘢睇戲聽歌瞓覺沖涼行街"
    "镕喆淼鑫焱垚犇骉羴鱻龘囧槑兲奣尛玊嘦勥巭嫑恏氼忈炛啰嗦嗯啥咋呗咧哟噢喔喽"
)


def collect_target_codepoints() -> list[int]:
    cps: set[int] = set()
    keep_ext = {ord(ch) for ch in EXTRA_CANTONESE_AND_MODERN_CHARS if ord(ch) >= 0x2E80}
    cps |= keep_ext

    # 1. Standard Big5 Level 1 + Level 2 + CP950 Traditional Chinese
    for b1 in range(0x81, 0xFF):
        for b2 in list(range(0x40, 0x7F)) + list(range(0xA1, 0xFF)):
            try:
                for ch in bytes([b1, b2]).decode("cp950"):
                    o = ord(ch)
                    if o >= 0x2E80:
                        cps.add(o)
            except Exception:
                pass

    # 2. GB2312 Simplified Chinese (all 6,763 Hanzi + symbols)
    for b1 in range(0xA1, 0xF8):
        for b2 in range(0xA1, 0xFF):
            try:
                for ch in bytes([b1, b2]).decode("gb2312"):
                    o = ord(ch)
                    if o >= 0x2E80:
                        cps.add(o)
            except Exception:
                pass

    # 3. Hong Kong HKSCS BMP Traditional & Cantonese characters
    for b1 in range(0x81, 0xFF):
        for b2 in list(range(0x40, 0x7F)) + list(range(0xA1, 0xFF)):
            try:
                for ch in bytes([b1, b2]).decode("big5hkscs"):
                    o = ord(ch)
                    if o < 0x2E80:
                        continue
                    if (0x4E00 <= o <= 0x9FFF) or (0x2E80 <= o < 0x3400) or (0xF900 <= o <= 0xFAFF) or (o in keep_ext):
                        cps.add(o)
            except Exception:
                pass

    # 4. JIS X 0208 Level 1 everyday Japanese Kanji (rows 16..47)
    for r in range(16, 48):
        for c in range(1, 95):
            try:
                for ch in bytes([0xA0 + r, 0xA0 + c]).decode("euc_jp"):
                    o = ord(ch)
                    if o >= 0x2E80:
                        cps.add(o)
            except Exception:
                pass

    # 5. CJK Punctuation, Hiragana, Katakana, Bopomofo, Compatibility & Fullwidth/Halfwidth forms
    explicit_ranges = [
        (0x3000, 0x303F),  # CJK Symbols and Punctuation
        (0x3040, 0x309F),  # Hiragana
        (0x30A0, 0x30FF),  # Katakana
        (0x3100, 0x312F),  # Bopomofo
        (0x31F0, 0x31FF),  # Katakana Phonetic Extensions
        (0xFE30, 0xFE6B),  # CJK Compatibility Forms & Small Form Variants
        (0xFF01, 0xFF65),  # Fullwidth ASCII & Halfwidth CJK Punctuation
        (0xFFE0, 0xFFE6),  # Fullwidth Currency & Symbols
    ]
    for lo, hi in explicit_ranges:
        for cp in range(lo, hi + 1):
            cps.add(cp)

    # Exclude Hangul fillers & BOM handled by muse_text.c
    for drop in (0x3164, 0xFEFF, 0xFFA0):
        cps.discard(drop)

    return sorted(cps)


def quantize_cjk_2bpp(raw: list[list[int]]) -> list[list[int]]:
    """Quantize native CFF-hinted Noto Sans CJK HK 16px A8 bitmap to 2-bpp (0..3).

    Suppresses uniform faint parallel overhang (< 68) beside saturated (>= 210) straight
    horizontal/vertical strokes so box radicals (口, 日, 國, 門) stay razor-sharp 1-px black,
    while dark-boosted thresholds (30 / 86 / 156) preserve crisp stroke contrast and open
    internal counters in dense Traditional characters (繁體, 閱讀, 螢幕, 顯示) on NOTE4's
    calibrated SSD2683 UI 4-gray LUT `[0.000, 0.394, 0.789, 1.000]`.
    """
    rows = len(raw)
    cols = len(raw[0]) if rows else 0
    out = [[0] * cols for _ in range(rows)]
    for r in range(rows):
        for c in range(cols):
            a = raw[r][c]
            if a < 30:
                continue
            if a < 68:
                suppress = False
                for dc in (-1, 1):
                    nc = c + dc
                    if 0 <= nc < cols and raw[r][nc] >= 210:
                        same_up = r > 0 and abs(raw[r - 1][c] - a) <= 8 and raw[r - 1][nc] >= 210
                        same_dn = r + 1 < rows and abs(raw[r + 1][c] - a) <= 8 and raw[r + 1][nc] >= 210
                        if same_up or same_dn:
                            suppress = True
                            break
                if not suppress:
                    for dr in (-1, 1):
                        nr = r + dr
                        if 0 <= nr < rows and raw[nr][c] >= 210:
                            same_lt = c > 0 and abs(raw[r][c - 1] - a) <= 8 and raw[nr][c - 1] >= 210
                            same_rt = c + 1 < cols and abs(raw[r][c + 1] - a) <= 8 and raw[nr][c + 1] >= 210
                            if same_lt or same_rt:
                                suppress = True
                                break
                if suppress:
                    continue
            if a >= 156:
                out[r][c] = 3
            elif a >= 86:
                out[r][c] = 2
            else:
                out[r][c] = 1
    return out


def rasterize_cjk_glyph(face: ctypes.POINTER(base.FT_FaceRec), cp: int) -> dict | None:
    if cp == 0x3000:
        # Ideographic fullwidth space (16 px)
        return {
            "cp": cp,
            "adv_w16": 16 * 16,
            "box_w": 0,
            "box_h": 0,
            "ofs_x": 0,
            "ofs_y": 0,
            "bits": b"",
        }
    gidx = base.ft.FT_Get_Char_Index(face, cp)
    if gidx == 0:
        return None
    if base.ft.FT_Load_Glyph(face, gidx, CJK_FT_LOAD_FLAGS) != 0:
        return None
    slot = face.contents.glyph.contents
    bm = slot.bitmap
    adv_w16 = max(16, (slot.advance.x + 2) >> 2)
    if bm.rows == 0 or bm.width == 0:
        return None
    pitch = abs(bm.pitch)
    raw = [[bm.buffer[r * pitch + c] for c in range(bm.width)] for r in range(bm.rows)]
    grid = quantize_cjk_2bpp(raw)
    bits, bw, bh, crop_x, crop_y = base.pack_2bpp_box(grid)
    if bw == 0 or bh == 0:
        return None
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


def emit_cjk_part(
    name: str,
    glyphs: list[dict],
    line_height: int,
    base_line: int,
    is_public: bool,
    fallback_symbol: str | None,
) -> tuple[str, int]:
    glyphs = sorted(glyphs, key=lambda g: g["cp"])
    cps = [g["cp"] for g in glyphs]
    cmaps = base.build_cmaps(cps)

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
        assert bm_offset <= 0xFFFFF, f"bitmap_index {bm_offset} exceeds 20-bit LVGL field!"
        dsc_lines.append(
            f"    {{.bitmap_index = {bm_offset}, .adv_w = {g['adv_w16']}, "
            f".box_w = {g['box_w']}, .box_h = {g['box_h']}, "
            f".ofs_x = {g['ofs_x']}, .ofs_y = {g['ofs_y']}}},"
        )
        bm_offset += len(b)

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
    storage = "const lv_font_t" if is_public else "static const lv_font_t"
    fb_expr = f"&{fallback_symbol}" if fallback_symbol else "NULL"

    lines = [
        f"/* ==== {name} ({len(glyphs)} glyphs, 2-bpp, bitmap={bm_offset} B, ~{est_flash} B flash) ==== */",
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
        "    .bpp = 2,",
        "    .kern_classes = 0,",
        "    .bitmap_format = 0,",
        "};",
        "",
        f"{storage} {name} = {{",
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
        f"    .fallback = {fb_expr},",
        "#ifndef NOTE4_LVGL_FONT_SHIM",
        "    .user_data = NULL,",
        "#endif",
        "};",
        "",
    ]
    return "\n".join(lines), est_flash


def main() -> None:
    face = ctypes.POINTER(base.FT_FaceRec)()
    assert (
        base.ft.FT_New_Face(
            base.lib,
            NOTO_CJK_TTC.encode(),
            NOTO_CJK_HK_FACE_INDEX,
            ctypes.byref(face),
        )
        == 0
    ), f"Failed to open {NOTO_CJK_TTC} face {NOTO_CJK_HK_FACE_INDEX}"
    fam = face.contents.family_name.decode()
    sty = face.contents.style_name.decode()
    assert "HK" in fam, f"Expected Noto Sans CJK HK face, got {fam} {sty}"
    assert base.ft.FT_Set_Pixel_Sizes(face, 0, 16) == 0

    target_cps = collect_target_codepoints()
    glyphs: list[dict] = []
    for cp in target_cps:
        g = rasterize_cjk_glyph(face, cp)
        if g is not None:
            glyphs.append(g)
    base.ft.FT_Done_Face(face)

    part1: list[dict] = []
    part2: list[dict] = []
    p1_bm = 0
    for g in glyphs:
        if p1_bm + len(g["bits"]) <= MAX_PART_BITMAP_BYTES and not part2:
            part1.append(g)
            p1_bm += len(g["bits"])
        else:
            part2.append(g)

    assert part1 and part2, "Expected two balanced CJK glyph partitions"
    code_p2, sz2 = emit_cjk_part(
        "note4_font_cjk_16_ext",
        part2,
        line_height=20,
        base_line=4,
        is_public=False,
        fallback_symbol=None,
    )
    code_p1, sz1 = emit_cjk_part(
        "muse_font_cjk_16",
        part1,
        line_height=20,
        base_line=4,
        is_public=True,
        fallback_symbol="note4_font_cjk_16_ext",
    )

    body = "\n".join([
        "/*",
        " * Auto-generated by tools/muse/gen_note4_cjk_font.py — DO NOT EDIT MANUALLY.",
        " *",
        f" * High-Definition 2-bpp (4-Grayscale Anti-Aliased) {fam} {sty} 16px",
        " * CJK font for ZecTrix NOTE4 (Traditional HK/TW + Cantonese + Simplified + Kana + Punctuation).",
        " * Copyright 2014-2021 Adobe (http://www.adobe.com/), licensed under SIL Open Font License 1.1",
        " * (see components/muse/fonts/LICENSE-noto-cjk.txt).",
        " */",
        "#ifdef NOTE4_LVGL_FONT_SHIM",
        '#include "../../eink/lvgl_font/lvgl.h"',
        "#else",
        '#include "lvgl.h"',
        "#endif",
        "",
        "#ifndef LV_ATTRIBUTE_LARGE_CONST",
        "#define LV_ATTRIBUTE_LARGE_CONST",
        "#endif",
        "",
        code_p2,
        code_p1,
    ])
    OUT_C.write_text(body)
    tot = sz1 + sz2
    print(
        f"Generated note4_cjk_font.c ({fam} {sty}): "
        f"{len(glyphs)} total glyphs ({len(part1)} + {len(part2)}), "
        f"~{tot / 1024:.1f} KB flash"
    )


if __name__ == "__main__":
    main()
