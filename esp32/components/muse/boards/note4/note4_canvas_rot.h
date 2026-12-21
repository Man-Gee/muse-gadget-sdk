/*
 * Logical-Coordinate 1bpp Canvas with 0/90/180/270° Rotation Transform
 *
 * All UI and EPUB reader drawing functions operate in logical coordinates:
 *   - 0° / 180° (Landscape): width = 400, height = 300
 *   - 90° / 270° (Portrait): width = 300, height = 400
 *
 * Pixels map directly onto the physical 400x300 MSB-first 1bpp SSD2683 frame
 * (1 = white, 0 = black; 15,000 bytes).
 */
#ifndef NOTE4_CANVAS_ROT_H_
#define NOTE4_CANVAS_ROT_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NOTE4_PHYS_W        400
#define NOTE4_PHYS_H        300
#define NOTE4_PHYS_STRIDE   (NOTE4_PHYS_W / 8)
#define NOTE4_PHYS_BYTES    (NOTE4_PHYS_STRIDE * NOTE4_PHYS_H) /* 15,000 */

typedef enum {
    NOTE4_ROT_0   = 0, /* 400x300 normal landscape */
    NOTE4_ROT_90  = 1, /* 300x400 portrait (90 deg CW) */
    NOTE4_ROT_180 = 2, /* 400x300 inverted landscape */
    NOTE4_ROT_270 = 3, /* 300x400 portrait (270 deg CW) */
} note4_rotation_t;

typedef struct {
    uint8_t phys[NOTE4_PHYS_BYTES];
    note4_rotation_t rotation;
} note4_canvas_t;

void note4_canvas_init(note4_canvas_t *c, note4_rotation_t rot);
void note4_canvas_set_rotation(note4_canvas_t *c, note4_rotation_t rot);
note4_rotation_t note4_canvas_cycle_rotation(note4_rotation_t rot);
int note4_rotation_degrees(note4_rotation_t rot);

int note4_canvas_width(const note4_canvas_t *c);
int note4_canvas_height(const note4_canvas_t *c);

void note4_canvas_clear(note4_canvas_t *c, bool white);
void note4_canvas_set_pixel(note4_canvas_t *c, int lx, int ly, bool black);
bool note4_canvas_get_pixel(const note4_canvas_t *c, int lx, int ly);

/**
 * Dither an RGB565 pixel into the rotated logical coordinate (lx, ly) using
 * an 8x8 Bayer matrix with contrast boost for crisp text & icons on e-paper.
 */
void note4_canvas_dither_rgb565(note4_canvas_t *c, int lx, int ly, uint16_t rgb565);

void note4_canvas_fill_rect(note4_canvas_t *c, int x, int y, int w, int h, bool black);
void note4_canvas_rect(note4_canvas_t *c, int x, int y, int w, int h, bool black);
void note4_canvas_hline(note4_canvas_t *c, int x, int y, int w, bool black);
void note4_canvas_vline(note4_canvas_t *c, int x, int y, int h, bool black);
void note4_canvas_line(note4_canvas_t *c, int x0, int y0, int x1, int y1, bool black);
void note4_canvas_progress_bar(note4_canvas_t *c, int x, int y, int w, int h,
                               int permille);

/**
 * Proportional 16px ASCII bitmap font metrics & rendering.
 * Any byte outside printable ASCII 0x20..0x7E renders visibly as '?' so loss is
 * never silent. Supports scale = 1 (16px tall) or scale = 2 (32px tall).
 */
int note4_font_char_width(char ch, int scale);
int note4_font_text_width(const char *text, int scale);
int note4_font_text_n_width(const char *text, size_t len, int scale);
int note4_font_line_height(int scale);

void note4_canvas_draw_char(note4_canvas_t *c, int x, int y, char ch,
                            int scale, bool inverted);
void note4_canvas_draw_text(note4_canvas_t *c, int x, int y, const char *text,
                            int scale, bool inverted);
void note4_canvas_draw_text_n(note4_canvas_t *c, int x, int y, const char *text,
                              size_t len, int scale, bool inverted);
void note4_canvas_draw_text_centered(note4_canvas_t *c, int y, const char *text,
                                     int scale, bool inverted);

/**
 * Encode the canvas in its current logical orientation as a standard 1-bit BMP
 * file into caller-supplied buffer `out_bmp` (requires <= 16,500 bytes).
 * Useful for live browser screenshots (`GET /api/screen.bmp`) and debugging.
 */
size_t note4_canvas_encode_bmp(const note4_canvas_t *c,
                               uint8_t *out_bmp,
                               size_t out_capacity);

#ifdef __cplusplus
}
#endif

#endif  /* NOTE4_CANVAS_ROT_H_ */
