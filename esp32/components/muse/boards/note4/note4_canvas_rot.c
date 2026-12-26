/*
 * Logical-Coordinate 1bpp & 2bpp (4-Gray) Canvas with 0/90/180/270 deg Rotation,
 * Proportional LVGL Montserrat Typography + CJK Fallback, and Vector UI Primitives
 */
#include "note4_canvas_rot.h"

#include <stdlib.h>
#include <string.h>

#ifndef NOTE4_HOST_TEST
#include "sdkconfig.h"
#include "lvgl.h"
#include "note4_ui_fonts.h"
#if CONFIG_MUSE_CJK_FONT || CONFIG_MUSE_CJK_FONT_NOTO
#if CONFIG_MUSE_CJK_FONT_NOTO
extern const lv_font_t muse_font_cjk_noto_16;
#define NOTE4_CJK_LV_FONT (&muse_font_cjk_noto_16)
#else
extern const lv_font_t muse_font_cjk_16;
#define NOTE4_CJK_LV_FONT (&muse_font_cjk_16)
#endif
#endif
/* note4_font_ui_16_reg natively covers all Latin-1/Extended-A/B & Vietnamese glyphs in 2-bpp */
#elif defined(NOTE4_LVGL_FONT_SHIM)
#include "note4_ui_fonts.h"
extern const lv_font_t muse_font_cjk_16;
extern const lv_font_t muse_font_latin_16;
#define NOTE4_CJK_LV_FONT (&muse_font_cjk_16)
#define NOTE4_LATIN_LV_FONT (&muse_font_latin_16)
#endif /* !NOTE4_HOST_TEST */

#if defined(NOTE4_HOST_TEST) && !defined(NOTE4_LVGL_FONT_SHIM)
#if defined(__has_include)
#if __has_include("zectrix_ascii_font_8x16.h")
#define NOTE4_USE_VENDOR_TRMNL16 1
#include "zectrix_ascii_font_8x16.h"
#endif
#endif

#ifndef NOTE4_USE_VENDOR_TRMNL16
#include "note4_font_8x16.h"
#endif
#endif /* NOTE4_HOST_TEST */

#include "note4_font_mono_8x16.h"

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
            if (lx < 0 || lx >= NOTE4_PHYS_H || ly < 0 || ly >= NOTE4_PHYS_W) return false;
            *px = ly;
            *py = NOTE4_PHYS_H - 1 - lx;
            return true;
        default:
            return false;
    }
}

static inline void set_phys_1bpp_raw(note4_canvas_t *c, int px, int py, bool black)
{
    const size_t byte_idx = (size_t)py * NOTE4_PHYS_STRIDE + (size_t)(px >> 3);
    const uint8_t mask = (uint8_t)(1U << (7 - (px & 7)));
    if (black) {
        c->phys[byte_idx] &= (uint8_t)~mask; /* 0 = black */
    } else {
        c->phys[byte_idx] |= mask;           /* 1 = white */
    }
}

static inline void set_phys_2bpp_raw(note4_canvas_t *c, int px, int py, uint8_t lv)
{
    const size_t byte_idx = (size_t)py * NOTE4_PHYS_2BPP_STRIDE + (size_t)(px >> 2);
    const int shift = (3 - (px & 3)) * 2;
    const uint8_t clear_mask = (uint8_t)~(0x03U << shift);
    c->phys_2bpp[byte_idx] = (uint8_t)((c->phys_2bpp[byte_idx] & clear_mask) |
                                       ((lv & 0x03U) << shift));
}

static inline uint8_t get_phys_2bpp_raw(const note4_canvas_t *c, int px, int py)
{
    const size_t byte_idx = (size_t)py * NOTE4_PHYS_2BPP_STRIDE + (size_t)(px >> 2);
    const int shift = (3 - (px & 3)) * 2;
    return (uint8_t)((c->phys_2bpp[byte_idx] >> shift) & 0x03U);
}

void note4_canvas_init(note4_canvas_t *c, note4_rotation_t rot)
{
    if (!c) return;
    c->rotation = (note4_rotation_t)(rot & 3);
    memset(c->phys, 0xFF, sizeof(c->phys));
    memset(c->phys_2bpp, 0xFF, sizeof(c->phys_2bpp));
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
    memset(c->phys_2bpp, white ? 0xFF : 0x00, sizeof(c->phys_2bpp));
}

void note4_canvas_set_pixel(note4_canvas_t *c, int lx, int ly, bool black)
{
    if (!c) return;
    int px = 0, py = 0;
    if (!map_logical_to_phys(c->rotation, lx, ly, &px, &py)) {
        return;
    }
    set_phys_1bpp_raw(c, px, py, black);
    set_phys_2bpp_raw(c, px, py, black ? 0U : 3U);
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
    return (c->phys[byte_idx] & mask) == 0;
}

void note4_canvas_set_gray4(note4_canvas_t *c, int lx, int ly, uint8_t level_0_to_3)
{
    if (!c) return;
    int px = 0, py = 0;
    if (!map_logical_to_phys(c->rotation, lx, ly, &px, &py)) {
        return;
    }
    const uint8_t lv = (uint8_t)(level_0_to_3 & 0x03U);
    set_phys_2bpp_raw(c, px, py, lv);
    set_phys_1bpp_raw(c, px, py, lv <= 1U);
}

uint8_t note4_canvas_get_gray4(const note4_canvas_t *c, int lx, int ly)
{
    if (!c) return 3U;
    int px = 0, py = 0;
    if (!map_logical_to_phys(c->rotation, lx, ly, &px, &py)) {
        return 3U;
    }
    return get_phys_2bpp_raw(c, px, py);
}

static inline void blend_ink_alpha2(note4_canvas_t *c, int lx, int ly, uint8_t a2, bool inverted)
{
    if (!c || a2 == 0) return;
    int px = 0, py = 0;
    if (!map_logical_to_phys(c->rotation, lx, ly, &px, &py)) {
        return;
    }
    const uint8_t cur = get_phys_2bpp_raw(c, px, py);
    if (!inverted) {
        const uint8_t target = (uint8_t)(3U - (a2 & 0x03U));
        if (target < cur) {
            set_phys_2bpp_raw(c, px, py, target);
        }
        if (a2 >= 2U) {
            set_phys_1bpp_raw(c, px, py, true);
        }
    } else {
        const uint8_t target = (uint8_t)(a2 & 0x03U);
        if (target > cur) {
            set_phys_2bpp_raw(c, px, py, target);
        }
        if (a2 >= 2U) {
            set_phys_1bpp_raw(c, px, py, false);
        }
    }
}

void note4_canvas_dither_rgb565(note4_canvas_t *c, int lx, int ly, uint16_t rgb565)
{
    if (!c) return;
    int px = 0, py = 0;
    if (!map_logical_to_phys(c->rotation, lx, ly, &px, &py)) {
        return;
    }
    const int r5 = (rgb565 >> 11) & 0x1F;
    const int g6 = (rgb565 >> 5)  & 0x3F;
    const int b5 =  rgb565        & 0x1F;
    const int r8 = (r5 * 255) / 31;
    const int g8 = (g6 * 255) / 63;
    const int b8 = (b5 * 255) / 31;
    const int lum = (r8 * 299 + g8 * 587 + b8 * 114) / 1000;

    bool black;
    const int bayer = (int)kBayer8x8[((ly & 7) << 3) | (lx & 7)];
    if (lum < 36) {
        black = true;
    } else if (lum > 220) {
        black = false;
    } else {
        black = lum < (bayer * 4 + 2);
    }
    set_phys_1bpp_raw(c, px, py, black);

    /* Smooth 4-grayscale shading for Pixel Muse avatar with gentle micro-dither between 4 stops */
    uint8_t lv4;
    if (lum <= 24) {
        lv4 = 0U;
    } else if (lum >= 234) {
        lv4 = 3U;
    } else {
        const int jitter = ((bayer * 52) / 64) - 26;
        const int jl = lum + jitter;
        lv4 = (jl < 64) ? 0U : (jl < 138) ? 1U : (jl < 208) ? 2U : 3U;
    }
    set_phys_2bpp_raw(c, px, py, lv4);
}

void note4_canvas_threshold_rgb565(note4_canvas_t *c, int lx, int ly, uint16_t rgb565)
{
    if (!c) return;
    int px = 0, py = 0;
    if (!map_logical_to_phys(c->rotation, lx, ly, &px, &py)) {
        return;
    }
    const int r5 = (rgb565 >> 11) & 0x1F;
    const int g6 = (rgb565 >> 5)  & 0x3F;
    const int b5 =  rgb565        & 0x1F;
    const int r8 = (r5 * 255) / 31;
    const int g8 = (g6 * 255) / 63;
    const int b8 = (b5 * 255) / 31;
    const int lum = (r8 * 299 + g8 * 587 + b8 * 114) / 1000;
    /* 1-bpp fast preview threshold + exact LVGL opa2_table {0, 85, 170, 255} reconstruction */
    set_phys_1bpp_raw(c, px, py, lum < 128);
    const uint8_t lv4 = (lum < 43) ? 0U : (lum < 128) ? 1U : (lum < 213) ? 2U : 3U;
    set_phys_2bpp_raw(c, px, py, lv4);
}

/* ---------------- 4-Grayscale (2bpp) Physical Canvas ---------------- */

void note4_gray4_init(note4_gray4_canvas_t *g, note4_rotation_t rot)
{
    if (!g) return;
    g->rotation = (note4_rotation_t)(rot & 3);
    memset(g->phys_2bpp, 0xFF, sizeof(g->phys_2bpp));
}

void note4_gray4_clear(note4_gray4_canvas_t *g, uint8_t level_0_to_3)
{
    if (!g) return;
    const uint8_t lv = (uint8_t)(level_0_to_3 & 0x03U);
    const uint8_t packed = (uint8_t)((lv << 6) | (lv << 4) | (lv << 2) | lv);
    memset(g->phys_2bpp, packed, sizeof(g->phys_2bpp));
}

void note4_gray4_set_pixel(note4_gray4_canvas_t *g, int lx, int ly, uint8_t level_0_to_3)
{
    if (!g) return;
    int px = 0, py = 0;
    if (!map_logical_to_phys(g->rotation, lx, ly, &px, &py)) {
        return;
    }
    const size_t byte_idx = (size_t)py * NOTE4_PHYS_2BPP_STRIDE + (size_t)(px >> 2);
    const int shift = (3 - (px & 3)) * 2;
    const uint8_t clear_mask = (uint8_t)~(0x03U << shift);
    g->phys_2bpp[byte_idx] = (uint8_t)((g->phys_2bpp[byte_idx] & clear_mask) |
                                       ((level_0_to_3 & 0x03U) << shift));
}

uint8_t note4_gray4_get_pixel(const note4_gray4_canvas_t *g, int lx, int ly)
{
    if (!g) return 3;
    int px = 0, py = 0;
    if (!map_logical_to_phys(g->rotation, lx, ly, &px, &py)) {
        return 3;
    }
    const size_t byte_idx = (size_t)py * NOTE4_PHYS_2BPP_STRIDE + (size_t)(px >> 2);
    const int shift = (3 - (px & 3)) * 2;
    return (uint8_t)((g->phys_2bpp[byte_idx] >> shift) & 0x03U);
}

void note4_gray4_from_rgb565_buffer(note4_gray4_canvas_t *g,
                                    note4_rotation_t rot,
                                    const uint16_t *rgb565,
                                    int logical_w,
                                    int logical_h)
{
    if (!g || !rgb565 || logical_w <= 0 || logical_h <= 0) return;
    note4_gray4_init(g, rot);
    for (int ly = 0; ly < logical_h; ++ly) {
        const uint16_t *row = rgb565 + (size_t)ly * (size_t)logical_w;
        for (int lx = 0; lx < logical_w; ++lx) {
            const uint16_t p = row[lx];
            const int r8 = (((p >> 11) & 0x1F) * 255) / 31;
            const int g8 = (((p >> 5)  & 0x3F) * 255) / 63;
            const int b8 = (( p        & 0x1F) * 255) / 31;
            const int lum = (r8 * 77 + g8 * 150 + b8 * 29) >> 8;
            const uint8_t lv = (lum < 43) ? 0U : (lum < 128) ? 1U : (lum < 213) ? 2U : 3U;
            note4_gray4_set_pixel(g, lx, ly, lv);
        }
    }
}

/* ---------------- Geometric & Vector UI Primitives ---------------- */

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

void note4_canvas_dotted_hline(note4_canvas_t *c, int x, int y, int w, int step)
{
    if (!c || w <= 0) return;
    if (step < 2) step = 2;
    for (int xx = x; xx < x + w; xx += step) {
        note4_canvas_set_pixel(c, xx, y, true);
    }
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

static int round_inset_for_row(int r, int dist_from_edge)
{
    if (r <= 1 || dist_from_edge >= r) return 0;
    /* Clean integer circle chord inset without floating point */
    const int dy = r - dist_from_edge;
    int dx = 0;
    while ((dx + 1) < r && ((r - dx - 1) * (r - dx - 1) + dy * dy) > r * r + r) {
        ++dx;
    }
    if (dist_from_edge == 0 && dx < 1) dx = 1;
    return dx;
}

void note4_canvas_fill_round_rect(note4_canvas_t *c, int x, int y, int w, int h, int r, bool black)
{
    if (!c || w <= 0 || h <= 0) return;
    if (r <= 0) {
        note4_canvas_fill_rect(c, x, y, w, h, black);
        return;
    }
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    for (int row = 0; row < h; ++row) {
        int dist = row;
        if (h - 1 - row < dist) dist = h - 1 - row;
        const int inset = round_inset_for_row(r, dist);
        if (w - inset * 2 > 0) {
            note4_canvas_hline(c, x + inset, y + row, w - inset * 2, black);
            if (r >= 4 && inset > 0 && dist > 0) {
                blend_ink_alpha2(c, x + inset - 1, y + row, 1U, !black);
                blend_ink_alpha2(c, x + w - inset, y + row, 1U, !black);
            }
        }
    }
}

void note4_canvas_round_rect(note4_canvas_t *c, int x, int y, int w, int h, int r, bool black)
{
    if (!c || w <= 0 || h <= 0) return;
    if (r <= 0 || w < 4 || h < 4) {
        note4_canvas_rect(c, x, y, w, h, black);
        return;
    }
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    int prev_inset = w / 2;
    for (int row = 0; row < h; ++row) {
        int dist = row;
        if (h - 1 - row < dist) dist = h - 1 - row;
        const int inset = round_inset_for_row(r, dist);
        if (row == 0 || row == h - 1) {
            if (w - inset * 2 > 0) {
                note4_canvas_hline(c, x + inset, y + row, w - inset * 2, black);
            }
        } else {
            const int span = (row <= r) ? (prev_inset - inset) : 0;
            const int draw_n = span > 1 ? span : 1;
            note4_canvas_hline(c, x + inset, y + row, draw_n, black);
            note4_canvas_hline(c, x + w - inset - draw_n, y + row, draw_n, black);
        }
        prev_inset = inset;
    }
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
    if (!c || w < 4 || h < 2) return;
    if (permille < 0) permille = 0;
    if (permille > 1000) permille = 1000;
    if (h <= 3) {
        note4_canvas_fill_rect(c, x, y, w, h, false);
        note4_canvas_hline(c, x, y + h / 2, w, true);
        const int fw = (w * permille) / 1000;
        if (fw > 0) {
            note4_canvas_fill_rect(c, x, y, fw, h, true);
        }
        return;
    }
    note4_canvas_round_progress_bar(c, x, y, w, h, permille);
}

void note4_canvas_round_progress_bar(note4_canvas_t *c, int x, int y, int w, int h,
                                     int permille)
{
    if (!c || w < 6 || h < 4) return;
    if (permille < 0) permille = 0;
    if (permille > 1000) permille = 1000;
    const int r = h >= 8 ? (h / 2) : 2;
    note4_canvas_fill_round_rect(c, x, y, w, h, r, false);
    note4_canvas_round_rect(c, x, y, w, h, r, true);
    const int inner_max = w - 4;
    const int fill_w = (inner_max * permille) / 1000;
    if (fill_w > 0 && h > 4) {
        const int ir = (h - 4) >= 6 ? ((h - 4) / 2) : 1;
        note4_canvas_fill_round_rect(c, x + 2, y + 2, fill_w, h - 4, ir, true);
    }
}

void note4_canvas_draw_scrollbar(note4_canvas_t *c, int x, int y, int h,
                                 size_t first_idx, size_t visible_count, size_t total_count)
{
    if (!c || h < 16 || total_count <= visible_count || total_count == 0) return;
    /* Dotted vertical track rail + solid rounded thumb */
    for (int yy = y + 2; yy < y + h - 2; yy += 3) {
        note4_canvas_set_pixel(c, x + 1, yy, true);
    }
    int thumb_h = (int)((size_t)h * visible_count / total_count);
    if (thumb_h < 14) thumb_h = 14;
    if (thumb_h > h) thumb_h = h;
    const size_t max_first = total_count - visible_count;
    const int track_avail = h - thumb_h;
    const int thumb_y = y + (max_first > 0 ? (int)((size_t)track_avail * first_idx / max_first) : 0);
    note4_canvas_fill_round_rect(c, x, thumb_y, 4, thumb_h, 2, true);
}

int note4_canvas_draw_battery_icon(note4_canvas_t *c, int x, int y,
                                   int pct, bool charging, bool inverted)
{
    if (!c) return 0;
    const bool fg = !inverted;
    const bool bg = inverted;
    /* Body: 18x10 rounded outline + 2x4 terminal nub -> total width 21 px */
    note4_canvas_fill_round_rect(c, x, y, 18, 10, 2, bg);
    note4_canvas_round_rect(c, x, y, 18, 10, 2, fg);
    note4_canvas_fill_rect(c, x + 18, y + 3, 2, 4, fg);

    int clamped = pct < 0 ? 0 : (pct > 100 ? 100 : pct);
    const int fill_w = (14 * clamped + 50) / 100;
    if (fill_w > 0) {
        note4_canvas_fill_rect(c, x + 2, y + 2, fill_w, 6, fg);
    }
    if (charging) {
        /* Crisp '+' charging mark next to nub */
        note4_canvas_hline(c, x + 21, y + 4, 5, fg);
        note4_canvas_vline(c, x + 23, y + 2, 5, fg);
        return 27;
    }
    return 21;
}

int note4_canvas_draw_speaker_icon(note4_canvas_t *c, int x, int y,
                                   bool muted, int vol_pct, bool inverted)
{
    if (!c) return 0;
    const bool fg = !inverted;
    /* Speaker back + horn cone (height 11 px) */
    note4_canvas_fill_rect(c, x, y + 3, 3, 5, fg);
    for (int i = 0; i < 4; ++i) {
        note4_canvas_vline(c, x + 3 + i, y + 3 - i, 5 + i * 2, fg);
    }
    if (muted || vol_pct <= 0) {
        note4_canvas_line(c, x + 9,  y + 3, x + 13, y + 7, fg);
        note4_canvas_line(c, x + 13, y + 3, x + 9,  y + 7, fg);
        return 15;
    }
    /* Sound arcs */
    note4_canvas_vline(c, x + 9, y + 3, 5, fg);
    if (vol_pct >= 45) {
        note4_canvas_vline(c, x + 12, y + 1, 9, fg);
        note4_canvas_set_pixel(c, x + 11, y + 1, fg);
        note4_canvas_set_pixel(c, x + 11, y + 9, fg);
        return 14;
    }
    return 11;
}

int note4_canvas_draw_wifi_icon(note4_canvas_t *c, int x, int y,
                                bool connected, bool inverted)
{
    if (!c) return 0;
    const bool fg = !inverted;
    /* Base dot + two curved signal arcs (13x10) */
    note4_canvas_fill_rect(c, x + 5, y + 8, 3, 2, fg);
    note4_canvas_hline(c, x + 3, y + 5, 7, fg);
    note4_canvas_set_pixel(c, x + 2, y + 6, fg);
    note4_canvas_set_pixel(c, x + 10, y + 6, fg);
    note4_canvas_hline(c, x + 1, y + 2, 11, fg);
    note4_canvas_set_pixel(c, x, y + 3, fg);
    note4_canvas_set_pixel(c, x + 12, y + 3, fg);
    if (!connected) {
        note4_canvas_line(c, x + 1, y + 9, x + 11, y + 1, fg);
    }
    return 14;
}

/* ---------------- UTF-8 & Proportional LVGL Montserrat Font Engine ---------------- */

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
    return cp == 0x00B7U || cp == 0x2027U || cp == 0x2219U;
}

static inline bool is_zero_width_codepoint(uint32_t cp)
{
    return cp == 0x00ADU ||
           (cp >= 0x0300U && cp <= 0x036FU) ||
           (cp >= 0x200BU && cp <= 0x200FU) ||
           (cp >= 0x202AU && cp <= 0x202EU) ||
           (cp >= 0x2060U && cp <= 0x2064U) ||
           cp == 0x20E3U ||
           (cp >= 0xFE00U && cp <= 0xFE0FU) ||
           cp == 0xFEFFU ||
           (cp >= 0x1F3FBU && cp <= 0x1F3FFU) ||
           (cp >= 0xE0020U && cp <= 0xE007FU);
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
        case 0x00B0U:                                           return 'o';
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

#if defined(NOTE4_HOST_TEST) && !defined(NOTE4_LVGL_FONT_SHIM)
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
#endif /* NOTE4_HOST_TEST */

static inline note4_font_role_t role_for_scale(int scale)
{
    return (scale >= 2) ? NOTE4_FONT_UI_HERO : NOTE4_FONT_UI_BODY;
}

int note4_font_role_line_height(note4_font_role_t role)
{
    switch (role) {
        case NOTE4_FONT_UI_SMALL: return 17;
        case NOTE4_FONT_UI_BODY:  return 20;
        case NOTE4_FONT_UI_TITLE: return 24;
        case NOTE4_FONT_UI_HERO:  return 32;
        case NOTE4_FONT_UI_MONO:  return 18;
        default:                  return 20;
    }
}

#if !defined(NOTE4_HOST_TEST) || defined(NOTE4_LVGL_FONT_SHIM)
#ifdef NOTE4_LVGL_FONT_SHIM
typedef struct {
    const lv_font_t *resolved_font;
    uint16_t adv_w;
    uint16_t box_w;
    uint16_t box_h;
    int16_t ofs_x;
    int16_t ofs_y;
    uint16_t stride;
    uint8_t format;
    uint8_t is_placeholder;
    uint8_t req_raw_bitmap;
    uint32_t gid_index;
} lv_font_glyph_dsc_t;
enum {
    LV_FONT_GLYPH_FORMAT_A1 = 1,
    LV_FONT_GLYPH_FORMAT_A2 = 2,
    LV_FONT_GLYPH_FORMAT_A4 = 4,
    LV_FONT_GLYPH_FORMAT_A8 = 8,
};
static bool shim_get_glyph_dsc(const lv_font_t *font_head, lv_font_glyph_dsc_t *out, uint32_t cp)
{
    for (const lv_font_t *f = font_head; f != NULL; f = f->fallback) {
        if (!f->dsc) continue;
        const lv_font_fmt_txt_dsc_t *fd = (const lv_font_fmt_txt_dsc_t *)f->dsc;
        for (uint16_t i = 0; i < fd->cmap_num; ++i) {
        const lv_font_fmt_txt_cmap_t *cm = &fd->cmaps[i];
        if (cp < cm->range_start || cp >= cm->range_start + cm->range_length) continue;
        uint32_t gid = 0;
        if (cm->type == LV_FONT_FMT_TXT_CMAP_FORMAT0_TINY) {
            gid = cm->glyph_id_start + (cp - cm->range_start);
        } else if (cm->type == LV_FONT_FMT_TXT_CMAP_SPARSE_TINY && cm->unicode_list) {
            const uint16_t rel = (uint16_t)(cp - cm->range_start);
            int lo = 0, hi = (int)cm->list_length - 1;
            while (lo <= hi) {
                int mid = (lo + hi) / 2;
                if (cm->unicode_list[mid] == rel) {
                    gid = cm->glyph_id_start + (uint32_t)mid;
                    break;
                }
                if (cm->unicode_list[mid] < rel) lo = mid + 1;
                else hi = mid - 1;
            }
        }
        if (gid == 0) continue;
        const lv_font_fmt_txt_glyph_dsc_t *gd = &fd->glyph_dsc[gid];
        memset(out, 0, sizeof(*out));
        out->resolved_font = f;
        out->adv_w = (uint16_t)((gd->adv_w + 8U) >> 4);
        out->box_w = gd->box_w;
        out->box_h = gd->box_h;
        out->ofs_x = gd->ofs_x;
        out->ofs_y = gd->ofs_y;
        out->format = (fd->bpp == 2) ? LV_FONT_GLYPH_FORMAT_A2
                    : (fd->bpp == 4) ? LV_FONT_GLYPH_FORMAT_A4
                    : (fd->bpp == 8) ? LV_FONT_GLYPH_FORMAT_A8
                                     : LV_FONT_GLYPH_FORMAT_A1;
        out->gid_index = gd->bitmap_index;
        return true;
        }
    }
    return false;
}
#define NOTE4_GET_GLYPH_DSC(f, out, cp, next) ((void)(next), shim_get_glyph_dsc((f), (out), (cp)))
#else
#define NOTE4_GET_GLYPH_DSC(f, out, cp, next) (lv_font_get_glyph_dsc((f), (out), (cp), (next)) && !(out)->is_placeholder)
#endif

static const lv_font_t *resolve_primary_lv_font(note4_font_role_t role, bool bold)
{
    switch (role) {
        case NOTE4_FONT_UI_SMALL:
            return bold ? &note4_font_ui_14_bold : &note4_font_ui_14_reg;
        case NOTE4_FONT_UI_BODY:
            return bold ? &note4_font_ui_16_bold : &note4_font_ui_16_reg;
        case NOTE4_FONT_UI_TITLE:
            return bold ? &note4_font_ui_20_bold : &note4_font_ui_20_reg;
        case NOTE4_FONT_UI_HERO:
            return bold ? &note4_font_ui_28_bold : &note4_font_ui_28_reg;
        case NOTE4_FONT_UI_MONO:
            return bold ? &note4_font_mono_16_bold : &note4_font_mono_16_reg;
        default:
            return NULL;
    }
}

static const lv_font_t *lookup_lv_glyph(note4_font_role_t role,
                                        bool bold,
                                        uint32_t cp,
                                        uint32_t next_cp,
                                        lv_font_glyph_dsc_t *out_gdsc,
                                        bool *out_native_bold)
{
    const uint32_t kern_next = (next_cp >= 0x20U && next_cp != 0x7FU) ? next_cp : 0;
    if (out_native_bold) *out_native_bold = false;

    const lv_font_t *primary = resolve_primary_lv_font(role, bold);
    if (primary) {
        memset(out_gdsc, 0, sizeof(*out_gdsc));
        if (NOTE4_GET_GLYPH_DSC(primary, out_gdsc, cp, kern_next)) {
            if (out_native_bold) *out_native_bold = bold;
            return primary;
        }
    }

    if (role == NOTE4_FONT_UI_SMALL && bold && cp >= 0x80U) {
        memset(out_gdsc, 0, sizeof(*out_gdsc));
        if (NOTE4_GET_GLYPH_DSC(&note4_font_ui_14_reg, out_gdsc, cp, kern_next)) {
            return &note4_font_ui_14_reg;
        }
    }
    if (role == NOTE4_FONT_UI_HERO && bold && cp >= 0x80U) {
        memset(out_gdsc, 0, sizeof(*out_gdsc));
        if (NOTE4_GET_GLYPH_DSC(&note4_font_ui_28_reg, out_gdsc, cp, kern_next)) {
            return &note4_font_ui_28_reg;
        }
    }

    /* Fall back to full 1,247-glyph 16px 2-bpp font for extended symbols in TITLE / HERO / MONO */
    if (cp >= 0x80U && (role == NOTE4_FONT_UI_TITLE || role == NOTE4_FONT_UI_HERO || role == NOTE4_FONT_UI_MONO)) {
        const lv_font_t *fb16 = bold ? &note4_font_ui_16_bold : &note4_font_ui_16_reg;
        memset(out_gdsc, 0, sizeof(*out_gdsc));
        if (NOTE4_GET_GLYPH_DSC(fb16, out_gdsc, cp, kern_next)) {
            if (out_native_bold) *out_native_bold = bold;
            return fb16;
        }
    }

    /* 16x16 1-bpp monochrome emojis & pictographs (never smear with synthetic bold) */
    if (cp >= 0x2300U) {
        memset(out_gdsc, 0, sizeof(*out_gdsc));
        if (NOTE4_GET_GLYPH_DSC(&note4_font_emoji_mono_16, out_gdsc, cp, 0)) {
            if (out_native_bold) *out_native_bold = true;
            return &note4_font_emoji_mono_16;
        }
    }

#ifdef NOTE4_LATIN_LV_FONT
    if (cp >= 0x80U && cp <= 0x1EFFU) {
        memset(out_gdsc, 0, sizeof(*out_gdsc));
        if (NOTE4_GET_GLYPH_DSC(NOTE4_LATIN_LV_FONT, out_gdsc, cp, kern_next)) {
            return NOTE4_LATIN_LV_FONT;
        }
    }
#endif
#ifdef NOTE4_CJK_LV_FONT
    if (cp >= 0x80U) {
        memset(out_gdsc, 0, sizeof(*out_gdsc));
        if (NOTE4_GET_GLYPH_DSC(NOTE4_CJK_LV_FONT, out_gdsc, cp, 0)) {
            /* Counter-preserving 4-gray stroke boost handles bold CJK without +1px smearing */
            if (out_native_bold) *out_native_bold = true;
            return NOTE4_CJK_LV_FONT;
        }
    }
#endif
    return NULL;
}
#endif /* !NOTE4_HOST_TEST || NOTE4_LVGL_FONT_SHIM */

static inline int true_mono_ascii_width(uint32_t cp, int mult, bool bold)
{
    if (mult < 1) mult = 1;
    return NOTE4_MONO_CELL_W * mult + ((bold && cp != ' ') ? 1 : 0);
}

static inline uint32_t peek_next_utf8(const char *text, size_t len, size_t next_pos)
{
    if (!text || next_pos >= len || text[next_pos] == '\0') {
        return 0;
    }
    size_t dummy = 0;
    return note4_utf8_next(text + next_pos, len - next_pos, &dummy);
}

int note4_font_role_pair_width(note4_font_role_t role, uint32_t cp, uint32_t next_cp, bool bold)
{
    if (cp < 0x20U || cp == 0x7FU || is_zero_width_codepoint(cp)) {
        return 0;
    }
    if (is_mid_dot_codepoint(cp)) {
        const int base = (role == NOTE4_FONT_UI_HERO) ? 10 : (role == NOTE4_FONT_UI_TITLE ? 8 : 6);
        return base + (bold ? 1 : 0);
    }
#if defined(NOTE4_HOST_TEST) && !defined(NOTE4_LVGL_FONT_SHIM)
    if (role == NOTE4_FONT_UI_MONO && cp <= 0x7EU) {
        return true_mono_ascii_width(cp, 1, bold);
    }
#endif

#if !defined(NOTE4_HOST_TEST) || defined(NOTE4_LVGL_FONT_SHIM)
    lv_font_glyph_dsc_t gdsc;
    bool native_bold = false;
    const lv_font_t *f = lookup_lv_glyph(role, bold, cp, next_cp, &gdsc, &native_bold);
    if (f) {
        int adv = (int)gdsc.adv_w;
        if (adv <= 0) adv = (gdsc.box_w > 0) ? (int)gdsc.box_w : 10;
        if (role == NOTE4_FONT_UI_HERO && f != &note4_font_ui_28_reg && f != &note4_font_ui_28_bold) {
            adv *= 2;
        }
        if (bold && !native_bold && cp != ' ' && cp != 0x00A0U) {
            adv += 1;
        }
        return adv;
    }
#else
    (void)next_cp;
    if ((cp >= 0x2E80U && cp <= 0x9FFFU) ||
        (cp >= 0x3000U && cp <= 0x303FU) ||
        (cp >= 0xF900U && cp <= 0xFAFFU) ||
        (cp >= 0xFF01U && cp <= 0xFF60U)) {
        const int cjk_w = (role == NOTE4_FONT_UI_HERO) ? 32 : 16;
        return cjk_w + (bold ? 1 : 0);
    }
    if (cp <= 0x7EU) {
        const int raw_w = (int)raw_glyph_width(glyph_index_for_ascii(cp));
        int scaled = raw_w;
        if (role == NOTE4_FONT_UI_SMALL) {
            scaled = (raw_w * 7 + 4) / 8;
        } else if (role == NOTE4_FONT_UI_TITLE) {
            scaled = (raw_w * 5 + 2) / 4;
        } else if (role == NOTE4_FONT_UI_HERO) {
            scaled = raw_w * 2 - 1;
        }
        if (scaled < 3) scaled = 3;
        return scaled + ((bold && cp != ' ') ? 1 : 0);
    }
#endif

    const uint32_t fb = fallback_ascii_codepoint(cp);
    if (fb != cp) {
        return note4_font_role_pair_width(role, fb, next_cp, bold);
    }
    return 8 + (bold ? 1 : 0);
}

int note4_font_role_codepoint_width(note4_font_role_t role, uint32_t cp, bool bold)
{
    return note4_font_role_pair_width(role, cp, 0, bold);
}

int note4_font_role_text_n_width(note4_font_role_t role, const char *text, size_t len, bool bold)
{
    if (!text || len == 0) return 0;
    int total = 0;
    size_t pos = 0;
    while (pos < len && text[pos] != '\0') {
        size_t consumed = 0;
        const uint32_t cp = note4_utf8_next(text + pos, len - pos, &consumed);
        if (consumed == 0) break;
        const uint32_t next_cp = peek_next_utf8(text, len, pos + consumed);
        total += note4_font_role_pair_width(role, cp, next_cp, bold);
        pos += consumed;
    }
    return total;
}

int note4_font_role_text_width(note4_font_role_t role, const char *text, bool bold)
{
    if (!text) return 0;
    return note4_font_role_text_n_width(role, text, strlen(text), bold);
}

int note4_font_role_text_width_scaled(note4_font_role_t role, int mult, const char *text, bool bold)
{
    if (mult < 1) mult = 1;
    if (!text) return 0;
    int total = 0;
    const size_t len = strlen(text);
    size_t pos = 0;
    while (pos < len && text[pos] != '\0') {
        size_t consumed = 0;
        const uint32_t cp = note4_utf8_next(text + pos, len - pos, &consumed);
        if (consumed == 0) break;
        const uint32_t next_cp = peek_next_utf8(text, len, pos + consumed);
        const int base = note4_font_role_pair_width(role, cp, next_cp, bold);
        total += base * mult;
        pos += consumed;
    }
    return total;
}

static int draw_true_mono_8x16_glyph(note4_canvas_t *c, int x, int y, uint32_t cp,
                                     int mult, bool bold, bool inverted)
{
    if (mult < 1) mult = 1;
    const int idx = glyph_index_for_ascii(cp);
    const int adv = true_mono_ascii_width(cp, mult, bold);

    if (inverted) {
        note4_canvas_fill_rect(c, x, y, adv, NOTE4_MONO_CELL_H * mult, true);
    }
    const bool pixel_black = !inverted;
    for (int row = 0; row < NOTE4_MONO_CELL_H; ++row) {
        const uint8_t bits = kNote4TrueMono8x16[idx][row];
        if (bits == 0) continue;
        for (int col = 0; col < NOTE4_MONO_CELL_W; ++col) {
            if ((bits & (uint8_t)(1U << (7 - col))) == 0) continue;
            const int dx = x + col * mult;
            const int dy = y + row * mult;
            if (mult == 1) {
                note4_canvas_set_pixel(c, dx, dy, pixel_black);
                if (bold && cp != ' ') {
                    note4_canvas_set_pixel(c, dx + 1, dy, pixel_black);
                }
            } else {
                note4_canvas_fill_rect(c, dx, dy, mult + (bold && cp != ' ' ? 1 : 0), mult, pixel_black);
            }
        }
    }
    return adv;
}

#if defined(NOTE4_HOST_TEST) && !defined(NOTE4_LVGL_FONT_SHIM)
static int draw_proportional_fallback_glyph(note4_canvas_t *c, int x, int y, uint32_t cp,
                                            int mult, bool bold, bool inverted)
{
    if (mult < 1) mult = 1;
    const int idx = glyph_index_for_ascii(cp);
    const int raw_w = (int)raw_glyph_width(idx);
    const int adv = raw_w * mult + ((bold && cp != ' ') ? 1 : 0);

    if (inverted) {
        note4_canvas_fill_rect(c, x, y, adv, 16 * mult, true);
    }
    const bool pixel_black = !inverted;
    for (int row = 0; row < 16; ++row) {
        const uint16_t bits = raw_glyph_row(idx, row);
        for (int col = 0; col < raw_w; ++col) {
            if ((bits & (uint16_t)(1U << (15 - col))) == 0) continue;
            const int dx = x + col * mult;
            const int dy = y + row * mult;
            if (mult == 1) {
                note4_canvas_set_pixel(c, dx, dy, pixel_black);
                if (bold && cp != ' ') {
                    note4_canvas_set_pixel(c, dx + 1, dy, pixel_black);
                }
            } else {
                note4_canvas_fill_rect(c, dx, dy, mult + (bold && cp != ' ' ? 1 : 0), mult, pixel_black);
            }
        }
    }
    return adv;
}
#endif /* NOTE4_HOST_TEST */

#if !defined(NOTE4_HOST_TEST) || defined(NOTE4_LVGL_FONT_SHIM)
static inline uint8_t raw_glyph_a2_at(const uint8_t *bm, int stride_bits,
                                      int box_w, int box_h, int bpp, int maxv,
                                      int gx, int gy)
{
    if (gx < 0 || gx >= box_w || gy < 0 || gy >= box_h) {
        return 0U;
    }
    const int bit = gy * stride_bits + gx * bpp;
    const int v = (bm[bit >> 3] >> (8 - bpp - (bit & 7))) & maxv;
    if (v <= 0) return 0U;
    if (bpp == 2) return (uint8_t)v;
    if (bpp == 1) return 3U;
    if (bpp == 4) return (uint8_t)((v * 3 + 7) / 15);
    return (uint8_t)((v * 3 + 127) / 255);
}

static inline uint8_t sample_glyph_a2(const uint8_t *bm, int stride_bits,
                                      int box_w, int box_h, int bpp, int maxv,
                                      int gx, int gy, bool cjk_bold)
{
    const uint8_t a2 = raw_glyph_a2_at(bm, stride_bits, box_w, box_h, bpp, maxv, gx, gy);
    if (!cjk_bold) {
        return a2;
    }
    if (a2 >= 2U) return 3U;
    if (a2 == 1U) return 2U;
    if (gy >= 0 && gy < box_h && gx > 0 && gx <= box_w) {
        const uint8_t left = raw_glyph_a2_at(bm, stride_bits, box_w, box_h, bpp, maxv, gx - 1, gy);
        if (left >= 2U &&
            raw_glyph_a2_at(bm, stride_bits, box_w, box_h, bpp, maxv, gx + 1, gy) == 0U &&
            raw_glyph_a2_at(bm, stride_bits, box_w, box_h, bpp, maxv, gx + 2, gy) == 0U) {
            return 1U;
        }
    }
    return 0U;
}

#endif

int note4_canvas_draw_role_codepoint_kern(note4_canvas_t *c, int x, int y,
                                          uint32_t cp, uint32_t next_cp,
                                          note4_font_role_t role, int mult,
                                          bool bold, bool inverted)
{
    if (!c) return 0;
    if (mult < 1) mult = 1;
    if (cp < 0x20U || cp == 0x7FU || is_zero_width_codepoint(cp)) return 0;

    const int role_lh = note4_font_role_line_height(role) * mult;

    if (is_mid_dot_codepoint(cp)) {
        const int adv = note4_font_role_pair_width(role, cp, next_cp, bold) * mult;
        if (inverted) {
            note4_canvas_fill_rect(c, x, y, adv, role_lh, true);
        }
        const int dot_sz = (role == NOTE4_FONT_UI_HERO ? 4 : 3) * mult;
        const int dx0 = x + (adv - dot_sz) / 2;
        const int dy0 = y + (role_lh - dot_sz) / 2;
        for (int ry = 0; ry < dot_sz; ++ry) {
            for (int rx = 0; rx < dot_sz; ++rx) {
                const bool corner = (dot_sz >= 3) &&
                    (rx == 0 || rx == dot_sz - 1) && (ry == 0 || ry == dot_sz - 1);
                blend_ink_alpha2(c, dx0 + rx, dy0 + ry, corner ? 1U : 3U, inverted);
            }
        }
        return adv;
    }

#if defined(NOTE4_HOST_TEST) && !defined(NOTE4_LVGL_FONT_SHIM)
    if (role == NOTE4_FONT_UI_MONO && cp <= 0x7EU) {
        return draw_true_mono_8x16_glyph(c, x, y + 1 * mult, cp, mult, bold, inverted);
    }
#endif

#if !defined(NOTE4_HOST_TEST) || defined(NOTE4_LVGL_FONT_SHIM)
    lv_font_glyph_dsc_t gdsc;
    bool native_bold = false;
    const lv_font_t *font = lookup_lv_glyph(role, bold, cp, next_cp, &gdsc, &native_bold);
    if (font) {
        int glyph_mult = mult;
        if (role == NOTE4_FONT_UI_HERO && font != &note4_font_ui_28_reg && font != &note4_font_ui_28_bold) {
            glyph_mult *= 2;
        }
        int base_adv = (int)gdsc.adv_w;
        if (base_adv <= 0) base_adv = (gdsc.box_w > 0) ? (int)gdsc.box_w : 10;
        const int extra_bold = (bold && !native_bold && cp != ' ' && cp != 0x00A0U) ? glyph_mult : 0;
        const int adv = base_adv * glyph_mult + extra_bold;

        if (inverted) {
            note4_canvas_fill_rect(c, x, y, adv, role_lh, true);
        }

        int bpp = 0;
        switch (gdsc.format) {
            case LV_FONT_GLYPH_FORMAT_A1: bpp = 1; break;
            case LV_FONT_GLYPH_FORMAT_A2: bpp = 2; break;
            case LV_FONT_GLYPH_FORMAT_A4: bpp = 4; break;
            case LV_FONT_GLYPH_FORMAT_A8: bpp = 8; break;
            default: bpp = 0; break;
        }
        if (bpp > 0 && gdsc.box_w > 0 && gdsc.box_h > 0 && gdsc.resolved_font) {
            const uint8_t *bm = NULL;
            bool direct_unpadded_fmt_txt = false;
#ifdef NOTE4_LVGL_FONT_SHIM
            const lv_font_fmt_txt_dsc_t *fd = (const lv_font_fmt_txt_dsc_t *)gdsc.resolved_font->dsc;
            if (fd && fd->glyph_bitmap) {
                bm = fd->glyph_bitmap + gdsc.gid_index;
                direct_unpadded_fmt_txt = true;
            }
#else
            const lv_font_fmt_txt_dsc_t *fd = (const lv_font_fmt_txt_dsc_t *)gdsc.resolved_font->dsc;
            if (gdsc.resolved_font->get_glyph_bitmap == lv_font_get_bitmap_fmt_txt &&
                fd && fd->bitmap_format == 0 && fd->glyph_bitmap && fd->glyph_dsc &&
                gdsc.gid.index > 0) {
                bm = fd->glyph_bitmap + fd->glyph_dsc[gdsc.gid.index].bitmap_index;
                direct_unpadded_fmt_txt = true;
            } else if (gdsc.resolved_font->get_glyph_bitmap) {
                gdsc.req_raw_bitmap = 1;
                bm = (const uint8_t *)gdsc.resolved_font->get_glyph_bitmap(&gdsc, NULL);
            }
#endif
            if (bm) {
                const int font_cell_h = (int)font->line_height * glyph_mult;
                const int v_center_pad = (role_lh != font_cell_h) ? ((role_lh - font_cell_h) / 2) : 0;
                const int top_off = ((int)font->line_height - (int)font->base_line) -
                                    (int)gdsc.box_h - (int)gdsc.ofs_y;
                const int stride_bits = (!direct_unpadded_fmt_txt && gdsc.stride)
                                            ? ((int)gdsc.stride * 8)
                                            : ((int)gdsc.box_w * bpp);
                const int maxv = (1 << bpp) - 1;
                const int bw = (int)gdsc.box_w;
                const int bh = (int)gdsc.box_h;
                bool is_cjk = false;
#ifdef NOTE4_CJK_LV_FONT
                is_cjk = (font == NOTE4_CJK_LV_FONT);
#endif
                const bool cjk_bold = bold && is_cjk && (bpp == 2);
                const int end_gx = bw + ((cjk_bold && ((int)gdsc.ofs_x + bw < base_adv)) ? 1 : 0);

                for (int gy = 0; gy < bh; ++gy) {
                    for (int gx = 0; gx < end_gx; ++gx) {
                        const uint8_t a2 = sample_glyph_a2(bm, stride_bits, bw, bh, bpp, maxv, gx, gy, cjk_bold);
                        const int dx = x + ((int)gdsc.ofs_x + gx) * glyph_mult;
                        const int dy = y + v_center_pad + (top_off + gy) * glyph_mult;
                        if (glyph_mult == 1) {
                            if (a2 == 0) continue;
                            blend_ink_alpha2(c, dx, dy, a2, inverted);
                            if (extra_bold > 0) {
                                blend_ink_alpha2(c, dx + 1, dy, a2, inverted);
                            }
                        } else if (glyph_mult == 2 && bpp == 2 && extra_bold == 0) {
                            /* 2x diagonal-smoothed 4-grayscale upscaling (preserves 90-deg box corners) */
                            for (int sy = 0; sy < 2; ++sy) {
                                const int dy_n = sy ? 1 : -1;
                                const uint8_t nv = sample_glyph_a2(bm, stride_bits, bw, bh, bpp, maxv, gx, gy + dy_n, cjk_bold);
                                for (int sx = 0; sx < 2; ++sx) {
                                    const int dx_n = sx ? 1 : -1;
                                    const uint8_t nh = sample_glyph_a2(bm, stride_bits, bw, bh, bpp, maxv, gx + dx_n, gy, cjk_bold);
                                    const uint8_t nd = sample_glyph_a2(bm, stride_bits, bw, bh, bpp, maxv, gx + dx_n, gy + dy_n, cjk_bold);
                                    uint8_t sub_a2;
                                    if (a2 == 0U) {
                                        if (nh >= 2U && nv >= 2U && nd <= 1U) {
                                            sub_a2 = (nh + nv >= 5U && nd == 0U) ? 2U : 1U;
                                        } else {
                                            sub_a2 = 0U;
                                        }
                                    } else if (nh == 0U && nv == 0U && nd == 0U) {
                                        sub_a2 = (uint8_t)(a2 - 1U);
                                    } else if (a2 < 3U) {
                                        const uint8_t nmax = (nh > nv) ? nh : nv;
                                        sub_a2 = (uint8_t)((3U * a2 + nmax + 1U) / 4U);
                                    } else {
                                        sub_a2 = 3U;
                                    }
                                    if (sub_a2 > 0U) {
                                        blend_ink_alpha2(c, dx + sx, dy + sy, sub_a2, inverted);
                                    }
                                }
                            }
                        } else {
                            if (a2 == 0) continue;
                            for (int sy = 0; sy < glyph_mult; ++sy) {
                                for (int sx = 0; sx < glyph_mult + extra_bold; ++sx) {
                                    blend_ink_alpha2(c, dx + sx, dy + sy, a2, inverted);
                                }
                            }
                        }
                    }
                }
            }
        }
        return adv;
    }
#else
    if (cp <= 0x7EU) {
        const int adv = note4_font_role_pair_width(role, cp, next_cp, bold) * mult;
        const int m = (role == NOTE4_FONT_UI_HERO) ? (2 * mult) : mult;
        (void)draw_proportional_fallback_glyph(c, x, y, cp, m, bold, inverted);
        return adv;
    }
    if ((cp >= 0x2E80U && cp <= 0x9FFFU) ||
        (cp >= 0x3000U && cp <= 0x303FU) ||
        (cp >= 0xF900U && cp <= 0xFAFFU) ||
        (cp >= 0xFF01U && cp <= 0xFF60U)) {
        const int adv = note4_font_role_pair_width(role, cp, next_cp, bold) * mult;
        if (inverted) {
            note4_canvas_fill_rect(c, x, y, adv, role_lh, true);
        }
        note4_canvas_rect(c, x + 1, y + 2, adv - 3, role_lh - 4, !inverted);
        return adv;
    }
#endif

    const uint32_t fb = fallback_ascii_codepoint(cp);
    if (fb != cp) {
        return note4_canvas_draw_role_codepoint_kern(c, x, y, fb, next_cp, role, mult, bold, inverted);
    }
    return draw_true_mono_8x16_glyph(c, x, y, '?', mult, bold, inverted);
}

int note4_canvas_draw_role_codepoint(note4_canvas_t *c, int x, int y, uint32_t cp,
                                     note4_font_role_t role, int mult, bool bold, bool inverted)
{
    return note4_canvas_draw_role_codepoint_kern(c, x, y, cp, 0, role, mult, bold, inverted);
}

int note4_canvas_draw_role_text_n(note4_canvas_t *c, int x, int y,
                                  const char *text, size_t len,
                                  note4_font_role_t role, bool bold, bool inverted)
{
    if (!c || !text || len == 0) return 0;
    int cursor_x = x;
    size_t pos = 0;
    while (pos < len && text[pos] != '\0') {
        size_t consumed = 0;
        const uint32_t cp = note4_utf8_next(text + pos, len - pos, &consumed);
        if (consumed == 0) break;
        const uint32_t next_cp = peek_next_utf8(text, len, pos + consumed);
        cursor_x += note4_canvas_draw_role_codepoint_kern(c, cursor_x, y, cp, next_cp, role, 1, bold, inverted);
        pos += consumed;
    }
    return cursor_x - x;
}

int note4_canvas_draw_role_text(note4_canvas_t *c, int x, int y, const char *text,
                                note4_font_role_t role, bool bold, bool inverted)
{
    if (!text) return 0;
    return note4_canvas_draw_role_text_n(c, x, y, text, strlen(text), role, bold, inverted);
}

int note4_canvas_draw_role_text_scaled(note4_canvas_t *c, int x, int y, const char *text,
                                       note4_font_role_t role, int mult, bool bold, bool inverted)
{
    if (!c || !text) return 0;
    if (mult < 1) mult = 1;
    int cursor_x = x;
    const size_t len = strlen(text);
    size_t pos = 0;
    while (pos < len && text[pos] != '\0') {
        size_t consumed = 0;
        const uint32_t cp = note4_utf8_next(text + pos, len - pos, &consumed);
        if (consumed == 0) break;
        const uint32_t next_cp = peek_next_utf8(text, len, pos + consumed);
        cursor_x += note4_canvas_draw_role_codepoint_kern(c, cursor_x, y, cp, next_cp, role, mult, bold, inverted);
        pos += consumed;
    }
    return cursor_x - x;
}

void note4_canvas_draw_role_text_clipped(note4_canvas_t *c, int x, int y,
                                         const char *text, int max_px,
                                         note4_font_role_t role, bool bold, bool inverted)
{
    if (!c || !text || max_px <= 0) return;
    const size_t len = strlen(text);
    if (note4_font_role_text_n_width(role, text, len, bold) <= max_px) {
        (void)note4_canvas_draw_role_text_n(c, x, y, text, len, role, bold, inverted);
        return;
    }

    const int ell_w = note4_font_role_text_width(role, "..", bold);
    const int budget = max_px > ell_w ? (max_px - ell_w) : 0;
    int cursor_x = x;
    int used = 0;
    size_t pos = 0;
    while (pos < len && text[pos] != '\0') {
        size_t consumed = 0;
        const uint32_t cp = note4_utf8_next(text + pos, len - pos, &consumed);
        if (consumed == 0) break;
        const uint32_t next_cp = peek_next_utf8(text, len, pos + consumed);
        const int gw = note4_font_role_pair_width(role, cp, next_cp, bold);
        if (used + gw > budget) break;
        cursor_x += note4_canvas_draw_role_codepoint_kern(c, cursor_x, y, cp, next_cp, role, 1, bold, inverted);
        used += gw;
        pos += consumed;
    }
    if (max_px >= ell_w) {
        (void)note4_canvas_draw_role_text(c, cursor_x, y, "..", role, bold, inverted);
    }
}

void note4_canvas_draw_role_text_centered(note4_canvas_t *c, int y, const char *text,
                                          note4_font_role_t role, bool bold, bool inverted)
{
    if (!c || !text) return;
    const int cw = note4_canvas_width(c);
    const int safe_w = cw - NOTE4_SAFE_PAD_X * 2;
    const int tw = note4_font_role_text_width(role, text, bold);
    const int lh = note4_font_role_line_height(role);
    if (tw > safe_w) {
        if (inverted) {
            note4_canvas_fill_round_rect(c, NOTE4_SAFE_PAD_X - 4, y - 2,
                                         safe_w + 8, lh + 4, 5, true);
        }
        note4_canvas_draw_role_text_clipped(c, NOTE4_SAFE_PAD_X, y, text, safe_w, role, bold, inverted);
        return;
    }
    int x = (cw - tw) / 2;
    if (x < NOTE4_SAFE_PAD_X) x = NOTE4_SAFE_PAD_X;
    if (inverted) {
        note4_canvas_fill_round_rect(c, x - 8, y - 2, tw + 16, lh + 4, 5, true);
    }
    (void)note4_canvas_draw_role_text(c, x, y, text, role, bold, inverted);
}

int note4_canvas_draw_pill_badge(note4_canvas_t *c, int right_x, int y,
                                 const char *text, bool filled_active, bool row_selected)
{
    if (!c || !text || text[0] == '\0') return 0;

    /* Simple submenu chevron '>' or back '<' renders as a crisp vector arrow */
    if ((text[0] == '>' || text[0] == '<') && text[1] == '\0') {
        const bool fg = !row_selected;
        const int cx = right_x - 9;
        const int cy = y + 9;
        if (text[0] == '>') {
            for (int i = 0; i < 4; ++i) {
                note4_canvas_set_pixel(c, cx + i, cy - 3 + i, fg);
                note4_canvas_set_pixel(c, cx + i + 1, cy - 3 + i, fg);
                note4_canvas_set_pixel(c, cx + i, cy + 3 - i, fg);
                note4_canvas_set_pixel(c, cx + i + 1, cy + 3 - i, fg);
            }
        } else {
            for (int i = 0; i < 4; ++i) {
                note4_canvas_set_pixel(c, cx + 3 - i, cy - 3 + i, fg);
                note4_canvas_set_pixel(c, cx + 4 - i, cy - 3 + i, fg);
                note4_canvas_set_pixel(c, cx + 3 - i, cy + 3 - i, fg);
                note4_canvas_set_pixel(c, cx + 4 - i, cy + 3 - i, fg);
            }
        }
        return 13;
    }

    const int tw = note4_font_role_text_width(NOTE4_FONT_UI_SMALL, text, filled_active);
    const int pill_w = tw + 12;
    const int pill_h = 18;
    const int px = right_x - pill_w;

    if (row_selected) {
        if (filled_active) {
            /* Bright white pill with bold black text inside black selected card */
            note4_canvas_fill_round_rect(c, px, y, pill_w, pill_h, 5, false);
            (void)note4_canvas_draw_role_text(c, px + 6, y + 1, text, NOTE4_FONT_UI_SMALL, true, false);
        } else {
            /* Outlined white pill with white text inside black selected card */
            note4_canvas_round_rect(c, px, y, pill_w, pill_h, 5, false);
            /* Transparent white-on-black text draw without overwriting rounded corners */
            size_t pos = 0;
            const size_t len = strlen(text);
            int tx = px + 6;
            while (pos < len) {
                size_t consumed = 0;
                const uint32_t cp = note4_utf8_next(text + pos, len - pos, &consumed);
                if (!consumed) break;
                tx += note4_canvas_draw_role_codepoint_kern(c, tx, y + 1, cp, peek_next_utf8(text, len, pos + consumed), NOTE4_FONT_UI_SMALL, 1, false, true);
                pos += consumed;
            }
            /* Re-stroke white border cleanly over glyph box fill */
            note4_canvas_round_rect(c, px, y, pill_w, pill_h, 5, false);
        }
    } else {
        if (filled_active) {
            /* Tactile solid black pill with white text */
            note4_canvas_fill_round_rect(c, px, y, pill_w, pill_h, 5, true);
            size_t pos = 0;
            const size_t len = strlen(text);
            int tx = px + 6;
            while (pos < len) {
                size_t consumed = 0;
                const uint32_t cp = note4_utf8_next(text + pos, len - pos, &consumed);
                if (!consumed) break;
                tx += note4_canvas_draw_role_codepoint_kern(c, tx, y + 1, cp, peek_next_utf8(text, len, pos + consumed), NOTE4_FONT_UI_SMALL, 1, true, true);
                pos += consumed;
            }
            /* Round white outer mask corners */
            note4_canvas_set_pixel(c, px, y, false);
            note4_canvas_set_pixel(c, px + pill_w - 1, y, false);
            note4_canvas_set_pixel(c, px, y + pill_h - 1, false);
            note4_canvas_set_pixel(c, px + pill_w - 1, y + pill_h - 1, false);
        } else {
            /* Clean outlined pill on white background */
            note4_canvas_fill_round_rect(c, px, y, pill_w, pill_h, 5, false);
            note4_canvas_round_rect(c, px, y, pill_w, pill_h, 5, true);
            (void)note4_canvas_draw_role_text(c, px + 6, y + 1, text, NOTE4_FONT_UI_SMALL, false, false);
        }
    }
    return pill_w;
}

/* ---------------- Scale-Based Compatibility Wrappers ---------------- */

int note4_font_codepoint_width(uint32_t cp, int scale)
{
    return note4_font_role_codepoint_width(role_for_scale(scale), cp, false);
}

int note4_font_codepoint_styled_width(uint32_t cp, int scale, bool bold)
{
    return note4_font_role_codepoint_width(role_for_scale(scale), cp, bold);
}

int note4_font_char_width(char ch, int scale)
{
    return note4_font_codepoint_width((unsigned char)ch, scale);
}

int note4_font_text_n_width(const char *text, size_t len, int scale)
{
    return note4_font_role_text_n_width(role_for_scale(scale), text, len, false);
}

int note4_font_text_n_styled_width(const char *text, size_t len, int scale, bool bold)
{
    return note4_font_role_text_n_width(role_for_scale(scale), text, len, bold);
}

int note4_font_text_width(const char *text, int scale)
{
    return note4_font_role_text_width(role_for_scale(scale), text, false);
}

int note4_font_line_height(int scale)
{
    return note4_font_role_line_height(role_for_scale(scale));
}

int note4_canvas_draw_codepoint(note4_canvas_t *c, int x, int y, uint32_t cp,
                                int scale, bool inverted)
{
    return note4_canvas_draw_role_codepoint(c, x, y, cp, role_for_scale(scale), 1, false, inverted);
}

int note4_canvas_draw_codepoint_styled(note4_canvas_t *c, int x, int y, uint32_t cp,
                                       int scale, bool bold, bool inverted)
{
    return note4_canvas_draw_role_codepoint(c, x, y, cp, role_for_scale(scale), 1, bold, inverted);
}

void note4_canvas_draw_char(note4_canvas_t *c, int x, int y, char ch,
                            int scale, bool inverted)
{
    (void)note4_canvas_draw_codepoint(c, x, y, (unsigned char)ch, scale, inverted);
}

int note4_canvas_draw_text_n_styled(note4_canvas_t *c, int x, int y, const char *text,
                                    size_t len, int scale, bool bold, bool inverted)
{
    return note4_canvas_draw_role_text_n(c, x, y, text, len, role_for_scale(scale), bold, inverted);
}

void note4_canvas_draw_text_n(note4_canvas_t *c, int x, int y, const char *text,
                              size_t len, int scale, bool inverted)
{
    (void)note4_canvas_draw_role_text_n(c, x, y, text, len, role_for_scale(scale), false, inverted);
}

void note4_canvas_draw_text(note4_canvas_t *c, int x, int y, const char *text,
                            int scale, bool inverted)
{
    (void)note4_canvas_draw_role_text(c, x, y, text, role_for_scale(scale), false, inverted);
}

void note4_canvas_draw_text_clipped(note4_canvas_t *c, int x, int y,
                                    const char *text, int max_px,
                                    int scale, bool inverted)
{
    note4_canvas_draw_role_text_clipped(c, x, y, text, max_px, role_for_scale(scale), false, inverted);
}

void note4_canvas_draw_text_centered(note4_canvas_t *c, int y, const char *text,
                                     int scale, bool inverted)
{
    note4_canvas_draw_role_text_centered(c, y, text, role_for_scale(scale), false, inverted);
}

const char *note4_orient_menu_hint(note4_rotation_t rot)
{
    switch (rot & 3) {
        case NOTE4_ROT_90:  return "Top L/R: Move  ·  OK: Select";
        case NOTE4_ROT_180: return "Left Up/Dn: Move  ·  OK: Select";
        case NOTE4_ROT_270: return "Bot L/R: Move  ·  OK: Select";
        case NOTE4_ROT_0:
        default:            return "Right Up/Dn: Move  ·  OK: Select";
    }
}

const char *note4_orient_muse_hint(note4_rotation_t rot)
{
    switch (rot & 3) {
        case NOTE4_ROT_90:
        case NOTE4_ROT_270: return "OK: Face/Text · Hold: Talk · 2x: Book";
        case NOTE4_ROT_180:
        case NOTE4_ROT_0:
        default:            return "OK: Face/Text  ·  Hold OK: Talk  ·  2xOK: eBook";
    }
}

const char *note4_orient_reader_hint(note4_rotation_t rot)
{
    switch (rot & 3) {
        case NOTE4_ROT_90:  return "L/R:Pg · Hold OK:Ask · 2xOK:Muse";
        case NOTE4_ROT_180: return "Up/Dn:Page · Hold OK:Ask · 2xOK:Muse";
        case NOTE4_ROT_270: return "L/R:Pg · Hold OK:Ask · 2xOK:Muse";
        case NOTE4_ROT_0:
        default:            return "Up/Dn:Page · Hold OK:Ask · 2xOK:Muse";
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
