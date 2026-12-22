/*
 * Logical-Coordinate 1bpp Canvas with 0/90/180/270 deg Rotation Transform
 * & UTF-8 + Chinese (CJK 16x16 LVGL Unifont) Glyph Renderer
 */
#include "note4_canvas_rot.h"

#include <stdlib.h>
#include <string.h>

#ifndef NOTE4_HOST_TEST
#include "sdkconfig.h"
#if CONFIG_MUSE_CJK_FONT || CONFIG_MUSE_CJK_FONT_NOTO
#include "lvgl.h"
#if CONFIG_MUSE_CJK_FONT_NOTO
extern const lv_font_t muse_font_cjk_noto_16;
#define NOTE4_CJK_LV_FONT (&muse_font_cjk_noto_16)
#else
extern const lv_font_t muse_font_cjk_16;
#define NOTE4_CJK_LV_FONT (&muse_font_cjk_16)
#endif
#endif
#endif

#if defined(__has_include)
#if __has_include("zectrix_ascii_font_8x16.h")
#define NOTE4_USE_VENDOR_TRMNL16 1
#include "zectrix_ascii_font_8x16.h"
#endif
#endif

#ifndef NOTE4_USE_VENDOR_TRMNL16
#include "note4_font_8x16.h"
#endif

static const uint8_t kBayer8x8[64] = {
     0, 32,  8, 40,  2, 34, 10, 42,
    48, 16, 56, 24, 50, 18, 58, 26,
    12, 44,  4, 36, 14, 46,  6, 38,
    60, 28, 52, 20, 62, 30, 54, 22,
     3, 35, 11, 43,  1, 33,  9, 41,
    51, 19, 59, 27, 49, 17, 57, 25,
    15, 47,  7, 39, 13, 45,  5, 37,
    63, 31, 55, 23, 61, 29, 53, 21,
};

static inline bool map_logical_to_phys(note4_rotation_t rot,
                                       int lx, int ly,
                                       int *px, int *py)
{
    switch (rot) {
        case NOTE4_ROT_0:
            if (lx < 0 || lx >= NOTE4_PHYS_W || ly < 0 || ly >= NOTE4_PHYS_H) return false;
            *px = lx;
            *py = ly;
            return true;
        case NOTE4_ROT_90:
            /* Logical 300x400 -> Physical 400x300 (side buttons on top edge) */
            if (lx < 0 || lx >= NOTE4_PHYS_H || ly < 0 || ly >= NOTE4_PHYS_W) return false;
            *px = NOTE4_PHYS_W - 1 - ly;
            *py = lx;
            return true;
        case NOTE4_ROT_180:
            if (lx < 0 || lx >= NOTE4_PHYS_W || ly < 0 || ly >= NOTE4_PHYS_H) return false;
            *px = NOTE4_PHYS_W - 1 - lx;
            *py = NOTE4_PHYS_H - 1 - ly;
            return true;
        case NOTE4_ROT_270:
            /* Logical 300x400 -> Physical 400x300 (side buttons on bottom edge) */
            if (lx < 0 || lx >= NOTE4_PHYS_H || ly < 0 || ly >= NOTE4_PHYS_W) return false;
            *px = ly;
            *py = NOTE4_PHYS_H - 1 - lx;
            return true;
        default:
            return false;
    }
}

void note4_canvas_init(note4_canvas_t *c, note4_rotation_t rot)
{
    if (!c) return;
    c->rotation = (note4_rotation_t)(rot & 3);
    memset(c->phys, 0xFF, sizeof(c->phys));
}

void note4_canvas_set_rotation(note4_canvas_t *c, note4_rotation_t rot)
{
    if (!c) return;
    c->rotation = (note4_rotation_t)(rot & 3);
}

note4_rotation_t note4_canvas_cycle_rotation(note4_rotation_t rot)
{
    return (note4_rotation_t)(((int)rot + 1) & 3);
}

int note4_rotation_degrees(note4_rotation_t rot)
{
    return ((int)rot & 3) * 90;
}

int note4_canvas_width(const note4_canvas_t *c)
{
    if (!c) return NOTE4_PHYS_W;
    return (c->rotation == NOTE4_ROT_90 || c->rotation == NOTE4_ROT_270)
               ? NOTE4_PHYS_H
               : NOTE4_PHYS_W;
}

int note4_canvas_height(const note4_canvas_t *c)
{
    if (!c) return NOTE4_PHYS_H;
    return (c->rotation == NOTE4_ROT_90 || c->rotation == NOTE4_ROT_270)
               ? NOTE4_PHYS_W
               : NOTE4_PHYS_H;
}

void note4_canvas_clear(note4_canvas_t *c, bool white)
{
    if (!c) return;
    memset(c->phys, white ? 0xFF : 0x00, sizeof(c->phys));
}

void note4_canvas_set_pixel(note4_canvas_t *c, int lx, int ly, bool black)
{
    if (!c) return;
    int px = 0, py = 0;
    if (!map_logical_to_phys(c->rotation, lx, ly, &px, &py)) {
        return;
    }
    const size_t byte_idx = (size_t)py * NOTE4_PHYS_STRIDE + (size_t)(px >> 3);
    const uint8_t mask = (uint8_t)(1U << (7 - (px & 7)));
    if (black) {
        c->phys[byte_idx] &= (uint8_t)~mask; /* 0 = black */
    } else {
        c->phys[byte_idx] |= mask;           /* 1 = white */
    }
}

bool note4_canvas_get_pixel(const note4_canvas_t *c, int lx, int ly)
{
    if (!c) return false;
    int px = 0, py = 0;
    if (!map_logical_to_phys(c->rotation, lx, ly, &px, &py)) {
        return false;
    }
    const size_t byte_idx = (size_t)py * NOTE4_PHYS_STRIDE + (size_t)(px >> 3);
    const uint8_t mask = (uint8_t)(1U << (7 - (px & 7)));
    return (c->phys[byte_idx] & mask) == 0; /* true when black */
}

void note4_canvas_dither_rgb565(note4_canvas_t *c, int lx, int ly, uint16_t rgb565)
{
    const int r5 = (rgb565 >> 11) & 0x1F;
    const int g6 = (rgb565 >> 5)  & 0x3F;
    const int b5 =  rgb565        & 0x1F;
    const int r8 = (r5 * 255) / 31;
    const int g8 = (g6 * 255) / 63;
    const int b8 = (b5 * 255) / 31;
    const int lum = (r8 * 299 + g8 * 587 + b8 * 114) / 1000;

    bool black;
    if (lum < 36) {
        black = true;
    } else if (lum > 220) {
        black = false;
    } else {
        const int thresh = (int)kBayer8x8[((ly & 7) << 3) | (lx & 7)] * 4 + 2;
        black = lum < thresh;
    }
    note4_canvas_set_pixel(c, lx, ly, black);
}

void note4_canvas_fill_rect(note4_canvas_t *c, int x, int y, int w, int h, bool black)
{
    if (!c || w <= 0 || h <= 0) return;
    const int cw = note4_canvas_width(c);
    const int ch = note4_canvas_height(c);
    const int x0 = x < 0 ? 0 : x;
    const int y0 = y < 0 ? 0 : y;
    const int x1 = (x + w > cw) ? cw : (x + w);
    const int y1 = (y + h > ch) ? ch : (y + h);
    for (int yy = y0; yy < y1; ++yy) {
        for (int xx = x0; xx < x1; ++xx) {
            note4_canvas_set_pixel(c, xx, yy, black);
        }
    }
}

void note4_canvas_hline(note4_canvas_t *c, int x, int y, int w, bool black)
{
    note4_canvas_fill_rect(c, x, y, w, 1, black);
}

void note4_canvas_vline(note4_canvas_t *c, int x, int y, int h, bool black)
{
    note4_canvas_fill_rect(c, x, y, 1, h, black);
}

void note4_canvas_rect(note4_canvas_t *c, int x, int y, int w, int h, bool black)
{
    if (w <= 0 || h <= 0) return;
    note4_canvas_hline(c, x, y, w, black);
    note4_canvas_hline(c, x, y + h - 1, w, black);
    note4_canvas_vline(c, x, y, h, black);
    note4_canvas_vline(c, x + w - 1, y, h, black);
}

void note4_canvas_line(note4_canvas_t *c, int x0, int y0, int x1, int y1, bool black)
{
    const int dx = abs(x1 - x0);
    const int sx = x0 < x1 ? 1 : -1;
    const int dy = -abs(y1 - y0);
    const int sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;

    for (;;) {
        note4_canvas_set_pixel(c, x0, y0, black);
        if (x0 == x1 && y0 == y1) break;
        const int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

void note4_canvas_progress_bar(note4_canvas_t *c, int x, int y, int w, int h,
                               int permille)
{
    if (!c || w < 4 || h < 3) return;
    if (permille < 0) permille = 0;
    if (permille > 1000) permille = 1000;
    note4_canvas_fill_rect(c, x, y, w, h, false);
    note4_canvas_rect(c, x, y, w, h, true);
    const int inner_w = ((w - 2) * permille) / 1000;
    if (inner_w > 0) {
        note4_canvas_fill_rect(c, x + 1, y + 1, inner_w, h - 2, true);
    }
}

uint32_t note4_utf8_next(const char *s, size_t rem, size_t *out_consumed)
{
    if (!s || rem == 0) {
        if (out_consumed) *out_consumed = 0;
        return 0;
    }
    const unsigned char *u = (const unsigned char *)s;
    const unsigned char b0 = u[0];
    if (b0 == 0) {
        if (out_consumed) *out_consumed = 0;
        return 0;
    }
    if (b0 < 0x80U) {
        if (out_consumed) *out_consumed = 1;
        return b0;
    }
    if ((b0 & 0xE0U) == 0xC0U && rem >= 2 && (u[1] & 0xC0U) == 0x80U) {
        const uint32_t cp = ((uint32_t)(b0 & 0x1FU) << 6) | (uint32_t)(u[1] & 0x3FU);
        if (cp >= 0x80U) {
            if (out_consumed) *out_consumed = 2;
            return cp;
        }
    } else if ((b0 & 0xF0U) == 0xE0U && rem >= 3 &&
               (u[1] & 0xC0U) == 0x80U && (u[2] & 0xC0U) == 0x80U) {
        const uint32_t cp = ((uint32_t)(b0 & 0x0FU) << 12) |
                            ((uint32_t)(u[1] & 0x3FU) << 6) |
                            (uint32_t)(u[2] & 0x3FU);
        if (cp >= 0x800U) {
            if (out_consumed) *out_consumed = 3;
            return cp;
        }
    } else if ((b0 & 0xF8U) == 0xF0U && rem >= 4 &&
               (u[1] & 0xC0U) == 0x80U && (u[2] & 0xC0U) == 0x80U &&
               (u[3] & 0xC0U) == 0x80U) {
        const uint32_t cp = ((uint32_t)(b0 & 0x07U) << 18) |
                            ((uint32_t)(u[1] & 0x3FU) << 12) |
                            ((uint32_t)(u[2] & 0x3FU) << 6) |
                            (uint32_t)(u[3] & 0x3FU);
        if (cp >= 0x10000U && cp <= 0x10FFFFU) {
            if (out_consumed) *out_consumed = 4;
            return cp;
        }
    }
    if (out_consumed) *out_consumed = 1;
    return (uint32_t)'?';
}

static inline bool is_mid_dot_codepoint(uint32_t cp)
{
    return cp == 0x00B7U || cp == 0x2022U || cp == 0x2027U || cp == 0x2219U;
}

static inline uint32_t fallback_ascii_codepoint(uint32_t cp)
{
    switch (cp) {
        case 0x00A0U: case 0x2009U: case 0x200AU: case 0x202FU: return ' ';
        case 0x2018U: case 0x2019U: case 0x201AU: case 0x2032U: return '\'';
        case 0x201CU: case 0x201DU: case 0x201EU: case 0x2033U: return '"';
        case 0x2010U: case 0x2011U: case 0x2012U: case 0x2013U:
        case 0x2014U: case 0x2015U: case 0x2212U:               return '-';
        case 0x2026U:                                           return '.';
        default:                                                return '?';
    }
}

static inline int glyph_index_for_ascii(uint32_t cp)
{
    if (cp >= 0x20U && cp <= 0x7EU) {
        return (int)(cp - 0x20U);
    }
    return (int)('?' - 0x20);
}

static inline uint8_t raw_glyph_width(int idx)
{
#ifdef NOTE4_USE_VENDOR_TRMNL16
    return kZectrixAsciiFontWidths[idx];
#else
    return kNote4AsciiFontWidths[idx];
#endif
}

static inline uint16_t raw_glyph_row(int idx, int row)
{
#ifdef NOTE4_USE_VENDOR_TRMNL16
    return kZectrixAsciiFont8x16[idx][row];
#else
    return kNote4AsciiFont16[idx][row];
#endif
}

int note4_font_codepoint_width(uint32_t cp, int scale)
{
    if (scale < 1) scale = 1;
    if (cp < 0x20U || cp == 0x7FU) {
        return 0;
    }
    if (cp <= 0x7EU) {
        return (int)raw_glyph_width(glyph_index_for_ascii(cp)) * scale;
    }
    if (is_mid_dot_codepoint(cp)) {
        return 6 * scale;
    }

#ifdef NOTE4_CJK_LV_FONT
    lv_font_glyph_dsc_t gdsc;
    memset(&gdsc, 0, sizeof(gdsc));
    if (lv_font_get_glyph_dsc(NOTE4_CJK_LV_FONT, &gdsc, cp, 0) && !gdsc.is_placeholder) {
        int adv = (int)gdsc.adv_w;
        if (adv <= 0) adv = (gdsc.box_w > 0) ? (int)gdsc.box_w : 16;
        return adv * scale;
    }
#else
    /* Host-test fallback width for CJK Unified Ideographs & fullwidth punctuation */
    if ((cp >= 0x2E80U && cp <= 0x9FFFU) ||
        (cp >= 0x3000U && cp <= 0x303FU) ||
        (cp >= 0xF900U && cp <= 0xFAFFU) ||
        (cp >= 0xFF01U && cp <= 0xFF60U)) {
        return 16 * scale;
    }
#endif
    const uint32_t fb = fallback_ascii_codepoint(cp);
    return (int)raw_glyph_width(glyph_index_for_ascii(fb)) * scale;
}

int note4_font_char_width(char ch, int scale)
{
    return note4_font_codepoint_width((unsigned char)ch, scale);
}

int note4_font_text_n_width(const char *text, size_t len, int scale)
{
    if (!text || len == 0) return 0;
    if (scale < 1) scale = 1;
    int total = 0;
    size_t pos = 0;
    while (pos < len && text[pos] != '\0') {
        size_t consumed = 0;
        const uint32_t cp = note4_utf8_next(text + pos, len - pos, &consumed);
        if (consumed == 0) break;
        total += note4_font_codepoint_width(cp, scale);
        pos += consumed;
    }
    return total;
}

int note4_font_text_width(const char *text, int scale)
{
    if (!text) return 0;
    return note4_font_text_n_width(text, strlen(text), scale);
}

int note4_font_line_height(int scale)
{
    if (scale < 1) scale = 1;
    return 18 * scale;
}

static int draw_ascii_glyph(note4_canvas_t *c, int x, int y, uint32_t cp,
                            int scale, bool inverted)
{
    const int idx = glyph_index_for_ascii(cp);
    const int gw = (int)raw_glyph_width(idx);

    if (inverted) {
        note4_canvas_fill_rect(c, x, y, gw * scale, 16 * scale, true);
    }

    for (int row = 0; row < 16; ++row) {
        const uint16_t bits = raw_glyph_row(idx, row);
        for (int col = 0; col < gw; ++col) {
            const bool ink = (bits & (uint16_t)(1U << (15 - col))) != 0;
            if (!ink) continue;
            const bool pixel_black = !inverted;
            if (scale == 1) {
                note4_canvas_set_pixel(c, x + col, y + row, pixel_black);
            } else {
                note4_canvas_fill_rect(c, x + col * scale, y + row * scale,
                                       scale, scale, pixel_black);
            }
        }
    }
    return gw * scale;
}

int note4_canvas_draw_codepoint(note4_canvas_t *c, int x, int y, uint32_t cp,
                                int scale, bool inverted)
{
    if (!c) return 0;
    if (scale < 1) scale = 1;
    if (cp < 0x20U || cp == 0x7FU) return 0;
    if (cp <= 0x7EU) {
        return draw_ascii_glyph(c, x, y, cp, scale, inverted);
    }
    if (is_mid_dot_codepoint(cp)) {
        if (inverted) {
            note4_canvas_fill_rect(c, x, y, 6 * scale, 16 * scale, true);
        }
        note4_canvas_fill_rect(c, x + 2 * scale, y + 7 * scale,
                               2 * scale, 2 * scale, !inverted);
        return 6 * scale;
    }

#ifdef NOTE4_CJK_LV_FONT
    const lv_font_t *font = NOTE4_CJK_LV_FONT;
    lv_font_glyph_dsc_t gdsc;
    memset(&gdsc, 0, sizeof(gdsc));
    if (lv_font_get_glyph_dsc(font, &gdsc, cp, 0) && !gdsc.is_placeholder) {
        int adv = (int)gdsc.adv_w;
        if (adv <= 0) adv = (gdsc.box_w > 0) ? (int)gdsc.box_w : 16;

        if (inverted) {
            note4_canvas_fill_rect(c, x, y, adv * scale, 16 * scale, true);
        }

        int bpp = 0;
        switch (gdsc.format) {
            case LV_FONT_GLYPH_FORMAT_A1: bpp = 1; break;
            case LV_FONT_GLYPH_FORMAT_A2: bpp = 2; break;
            case LV_FONT_GLYPH_FORMAT_A4: bpp = 4; break;
            case LV_FONT_GLYPH_FORMAT_A8: bpp = 8; break;
            default: bpp = 0; break;
        }
        if (bpp > 0 && gdsc.box_w > 0 && gdsc.box_h > 0 &&
            gdsc.resolved_font && gdsc.resolved_font->get_glyph_bitmap) {
            gdsc.req_raw_bitmap = 1;
            const uint8_t *bm = (const uint8_t *)gdsc.resolved_font->get_glyph_bitmap(&gdsc, NULL);
            if (bm) {
                const int top_off = ((int)font->line_height - (int)font->base_line) -
                                    (int)gdsc.box_h - (int)gdsc.ofs_y;
                const int stride_bits = gdsc.stride ? ((int)gdsc.stride * 8) : ((int)gdsc.box_w * bpp);
                const int maxv = (1 << bpp) - 1;
                const int thresh = (maxv + 1) / 2;
                const bool pixel_black = !inverted;

                for (int gy = 0; gy < (int)gdsc.box_h; ++gy) {
                    for (int gx = 0; gx < (int)gdsc.box_w; ++gx) {
                        const int bit = gy * stride_bits + gx * bpp;
                        const int v = (bm[bit >> 3] >> (8 - bpp - (bit & 7))) & maxv;
                        if (v >= thresh) {
                            const int dx = x + ((int)gdsc.ofs_x + gx) * scale;
                            const int dy = y + (top_off + gy) * scale;
                            if (scale == 1) {
                                note4_canvas_set_pixel(c, dx, dy, pixel_black);
                            } else {
                                note4_canvas_fill_rect(c, dx, dy, scale, scale, pixel_black);
                            }
                        }
                    }
                }
            }
        }
        return adv * scale;
    }
#endif

    return draw_ascii_glyph(c, x, y, fallback_ascii_codepoint(cp), scale, inverted);
}

void note4_canvas_draw_char(note4_canvas_t *c, int x, int y, char ch,
                            int scale, bool inverted)
{
    (void)note4_canvas_draw_codepoint(c, x, y, (unsigned char)ch, scale, inverted);
}

int note4_font_codepoint_styled_width(uint32_t cp, int scale, bool bold)
{
    const int base = note4_font_codepoint_width(cp, scale);
    if (!bold || base <= 0 || cp == ' ') {
        return base;
    }
    return base + 1;
}

int note4_font_text_n_styled_width(const char *text, size_t len, int scale, bool bold)
{
    if (!text || len == 0) return 0;
    if (!bold) return note4_font_text_n_width(text, len, scale);
    if (scale < 1) scale = 1;
    int total = 0;
    size_t pos = 0;
    while (pos < len && text[pos] != '\0') {
        size_t consumed = 0;
        const uint32_t cp = note4_utf8_next(text + pos, len - pos, &consumed);
        if (consumed == 0) break;
        total += note4_font_codepoint_styled_width(cp, scale, true);
        pos += consumed;
    }
    return total;
}

int note4_canvas_draw_codepoint_styled(note4_canvas_t *c, int x, int y, uint32_t cp,
                                       int scale, bool bold, bool inverted)
{
    if (!c) return 0;
    if (!bold || cp == ' ') {
        return note4_canvas_draw_codepoint(c, x, y, cp, scale, inverted);
    }
    if (scale < 1) scale = 1;
    const int adv = note4_font_codepoint_styled_width(cp, scale, true);
    if (inverted) {
        note4_canvas_fill_rect(c, x, y, adv, 16 * scale, true);
    }
    (void)note4_canvas_draw_codepoint(c, x, y, cp, scale, inverted);
    /* Second foreground strike shifted +1 px horizontally without re-filling background */
    if (!inverted) {
        (void)note4_canvas_draw_codepoint(c, x + 1, y, cp, scale, false);
    }
    return adv;
}

int note4_canvas_draw_text_n_styled(note4_canvas_t *c, int x, int y, const char *text,
                                    size_t len, int scale, bool bold, bool inverted)
{
    if (!c || !text || len == 0) return 0;
    if (scale < 1) scale = 1;
    int cursor_x = x;
    size_t pos = 0;
    while (pos < len && text[pos] != '\0') {
        size_t consumed = 0;
        const uint32_t cp = note4_utf8_next(text + pos, len - pos, &consumed);
        if (consumed == 0) break;
        cursor_x += note4_canvas_draw_codepoint_styled(c, cursor_x, y, cp, scale, bold, inverted);
        pos += consumed;
    }
    return cursor_x - x;
}

void note4_canvas_draw_text_n(note4_canvas_t *c, int x, int y, const char *text,
                              size_t len, int scale, bool inverted)
{
    (void)note4_canvas_draw_text_n_styled(c, x, y, text, len, scale, false, inverted);
}

void note4_canvas_draw_text(note4_canvas_t *c, int x, int y, const char *text,
                            int scale, bool inverted)
{
    if (!text) return;
    note4_canvas_draw_text_n(c, x, y, text, strlen(text), scale, inverted);
}

void note4_canvas_draw_text_clipped(note4_canvas_t *c, int x, int y,
                                    const char *text, int max_px,
                                    int scale, bool inverted)
{
    if (!c || !text || max_px <= 0) return;
    if (scale < 1) scale = 1;
    const size_t len = strlen(text);
    if (note4_font_text_n_width(text, len, scale) <= max_px) {
        note4_canvas_draw_text_n(c, x, y, text, len, scale, inverted);
        return;
    }

    const int ell_w = note4_font_text_width("..", scale);
    const int budget = max_px > ell_w ? (max_px - ell_w) : 0;
    int cursor_x = x;
    int used = 0;
    size_t pos = 0;
    while (pos < len && text[pos] != '\0') {
        size_t consumed = 0;
        const uint32_t cp = note4_utf8_next(text + pos, len - pos, &consumed);
        if (consumed == 0) break;
        const int gw = note4_font_codepoint_width(cp, scale);
        if (used + gw > budget) break;
        cursor_x += note4_canvas_draw_codepoint(c, cursor_x, y, cp, scale, inverted);
        used += gw;
        pos += consumed;
    }
    if (max_px >= ell_w) {
        note4_canvas_draw_text(c, cursor_x, y, "..", scale, inverted);
    }
}

void note4_canvas_draw_text_centered(note4_canvas_t *c, int y, const char *text,
                                     int scale, bool inverted)
{
    if (!c || !text) return;
    const int cw = note4_canvas_width(c);
    const int tw = note4_font_text_width(text, scale);
    if (tw > cw - 8) {
        if (inverted) {
            note4_canvas_fill_rect(c, 2, y - 1, cw - 4, 16 * (scale < 1 ? 1 : scale) + 2, true);
        }
        note4_canvas_draw_text_clipped(c, 4, y, text, cw - 8, scale, inverted);
        return;
    }
    int x = (cw - tw) / 2;
    if (x < 0) x = 0;
    if (inverted) {
        note4_canvas_fill_rect(c, x - 4, y - 1, tw + 8, 16 * (scale < 1 ? 1 : scale) + 2, true);
    }
    note4_canvas_draw_text(c, x, y, text, scale, inverted);
}

const char *note4_orient_menu_hint(note4_rotation_t rot)
{
    switch (rot & 3) {
        case NOTE4_ROT_90:  return "Top L/R: Move | Front OK: Sel";
        case NOTE4_ROT_180: return "Left Up/Dn: Move  |  Front OK: Select";
        case NOTE4_ROT_270: return "Bot L/R: Move | Front OK: Sel";
        case NOTE4_ROT_0:
        default:            return "Right Up/Dn: Move  |  Front OK: Select";
    }
}

const char *note4_orient_muse_hint(note4_rotation_t rot)
{
    switch (rot & 3) {
        case NOTE4_ROT_90:  return "OK:Face/Txt Hold:Talk 2x:Book";
        case NOTE4_ROT_180: return "OK:Face/Txt | Hold:Talk | 2x:Book";
        case NOTE4_ROT_270: return "OK:Face/Txt Hold:Talk 2x:Book";
        case NOTE4_ROT_0:
        default:            return "OK:Face/Txt | Hold:Talk | 2x:Book";
    }
}

const char *note4_orient_reader_hint(note4_rotation_t rot)
{
    switch (rot & 3) {
        case NOTE4_ROT_90:  return "Top L/R:Pg | 2xOK:Muse | L+OK:Menu";
        case NOTE4_ROT_180: return "L-Up/Dn:Page | 2xOK:Muse | L-Up+OK:Menu";
        case NOTE4_ROT_270: return "Bot L/R:Pg | 2xOK:Muse | L+OK:Menu";
        case NOTE4_ROT_0:
        default:            return "R-Up/Dn:Page | 2xOK:Muse | R-Up+OK:Menu";
    }
}

static void write_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static void write_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

size_t note4_canvas_encode_bmp(const note4_canvas_t *c,
                               uint8_t *out_bmp,
                               size_t out_capacity)
{
    if (!c || !out_bmp) return 0;
    const int w = note4_canvas_width(c);
    const int h = note4_canvas_height(c);
    const size_t row_bytes = (size_t)(((w + 31) / 32) * 4);
    const size_t pixel_bytes = row_bytes * (size_t)h;
    const size_t header_bytes = 14 + 40 + 8;
    const size_t total = header_bytes + pixel_bytes;
    if (out_capacity < total) {
        return 0;
    }

    memset(out_bmp, 0, total);
    out_bmp[0] = 'B';
    out_bmp[1] = 'M';
    write_le32(out_bmp + 2, (uint32_t)total);
    write_le32(out_bmp + 10, (uint32_t)header_bytes);

    write_le32(out_bmp + 14, 40);
    write_le32(out_bmp + 18, (uint32_t)w);
    write_le32(out_bmp + 22, (uint32_t)h);
    write_le16(out_bmp + 26, 1);
    write_le16(out_bmp + 28, 1);
    write_le32(out_bmp + 34, (uint32_t)pixel_bytes);
    write_le32(out_bmp + 38, 4724);
    write_le32(out_bmp + 42, 4724);
    write_le32(out_bmp + 46, 2);

    out_bmp[58] = 0xFF;
    out_bmp[59] = 0xFF;
    out_bmp[60] = 0xFF;

    uint8_t *dst = out_bmp + header_bytes;
    for (int row = 0; row < h; ++row) {
        const int ly = h - 1 - row;
        uint8_t *dst_row = dst + (size_t)row * row_bytes;
        for (int lx = 0; lx < w; ++lx) {
            const bool black = note4_canvas_get_pixel(c, lx, ly);
            if (!black) {
                dst_row[lx >> 3] |= (uint8_t)(1U << (7 - (lx & 7)));
            }
        }
    }
    return total;
}
