/*
 * Logical-Coordinate 1bpp Canvas with 0/90/180/270° Rotation Transform
 */
#include "note4_canvas_rot.h"

#include <stdlib.h>
#include <string.h>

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
            /* Logical 300x400 -> Physical 400x300 (90 deg clockwise) */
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
            /* Logical 300x400 -> Physical 400x300 (270 deg clockwise) */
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
    int lum = (r8 * 299 + g8 * 587 + b8 * 114) / 1000;

    /* Crisp contrast clamp so dark/light UI backgrounds stay solid without speckle. */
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
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = (x + w > cw) ? cw : (x + w);
    int y1 = (y + h > ch) ? ch : (y + h);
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
    int dx = abs(x1 - x0);
    int sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0);
    int sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;

    for (;;) {
        note4_canvas_set_pixel(c, x0, y0, black);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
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

static inline int glyph_index_for_char(char ch)
{
    const unsigned char u = (unsigned char)ch;
    if (u >= 0x20U && u <= 0x7EU) {
        return (int)(u - 0x20U);
    }
    return (int)('?' - 0x20); /* Visible '?' fallback for non-ASCII */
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

int note4_font_char_width(char ch, int scale)
{
    if (scale < 1) scale = 1;
    const int idx = glyph_index_for_char(ch);
    return (int)raw_glyph_width(idx) * scale;
}

int note4_font_text_n_width(const char *text, size_t len, int scale)
{
    if (!text || len == 0) return 0;
    if (scale < 1) scale = 1;
    int total = 0;
    for (size_t i = 0; i < len && text[i] != '\0'; ++i) {
        total += note4_font_char_width(text[i], scale);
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

void note4_canvas_draw_char(note4_canvas_t *c, int x, int y, char ch,
                            int scale, bool inverted)
{
    if (!c) return;
    if (scale < 1) scale = 1;
    const int idx = glyph_index_for_char(ch);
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
}

void note4_canvas_draw_text_n(note4_canvas_t *c, int x, int y, const char *text,
                              size_t len, int scale, bool inverted)
{
    if (!c || !text || len == 0) return;
    if (scale < 1) scale = 1;
    int cursor_x = x;
    for (size_t i = 0; i < len && text[i] != '\0'; ++i) {
        note4_canvas_draw_char(c, cursor_x, y, text[i], scale, inverted);
        cursor_x += note4_font_char_width(text[i], scale);
    }
}

void note4_canvas_draw_text(note4_canvas_t *c, int x, int y, const char *text,
                            int scale, bool inverted)
{
    if (!text) return;
    note4_canvas_draw_text_n(c, x, y, text, strlen(text), scale, inverted);
}

void note4_canvas_draw_text_centered(note4_canvas_t *c, int y, const char *text,
                                     int scale, bool inverted)
{
    if (!c || !text) return;
    const int tw = note4_font_text_width(text, scale);
    const int cw = note4_canvas_width(c);
    int x = (cw - tw) / 2;
    if (x < 0) x = 0;
    if (inverted) {
        note4_canvas_fill_rect(c, x - 4, y - 1, tw + 8, 16 * (scale < 1 ? 1 : scale) + 2, true);
    }
    note4_canvas_draw_text(c, x, y, text, scale, inverted);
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
    /* BMP rows are padded to 4-byte multiples. */
    const size_t row_bytes = (size_t)(((w + 31) / 32) * 4);
    const size_t pixel_bytes = row_bytes * (size_t)h;
    const size_t header_bytes = 14 + 40 + 8; /* FileHdr + BITMAPINFOHEADER + 2-color palette */
    const size_t total = header_bytes + pixel_bytes;
    if (out_capacity < total) {
        return 0;
    }

    memset(out_bmp, 0, total);
    /* BITMAPFILEHEADER */
    out_bmp[0] = 'B';
    out_bmp[1] = 'M';
    write_le32(out_bmp + 2, (uint32_t)total);
    write_le32(out_bmp + 10, (uint32_t)header_bytes);

    /* BITMAPINFOHEADER */
    write_le32(out_bmp + 14, 40);
    write_le32(out_bmp + 18, (uint32_t)w);
    write_le32(out_bmp + 22, (uint32_t)h); /* Bottom-up positive height */
    write_le16(out_bmp + 26, 1);           /* Planes */
    write_le16(out_bmp + 28, 1);           /* 1 bpp */
    write_le32(out_bmp + 34, (uint32_t)pixel_bytes);
    write_le32(out_bmp + 38, 4724);        /* ~120 DPI */
    write_le32(out_bmp + 42, 4724);
    write_le32(out_bmp + 46, 2);

    /* Color table: index 0 = black (0,0,0,0), index 1 = white (255,255,255,0) */
    out_bmp[58] = 0xFF;
    out_bmp[59] = 0xFF;
    out_bmp[60] = 0xFF;

    uint8_t *dst = out_bmp + header_bytes;
    for (int row = 0; row < h; ++row) {
        const int ly = h - 1 - row; /* Bottom-up scanline */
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
