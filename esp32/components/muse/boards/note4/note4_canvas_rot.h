/*
 * Logical-Coordinate 1bpp Canvas with 0/90/180/270 deg Rotation Transform
 * & UTF-8 + Chinese (CJK 16x16 LVGL Unifont) Glyph Renderer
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
#define NOTE4_PHYS_BYTES    (NOTE4_PHYS_STRIDE * NOTE4_PHYS_H)

typedef enum {
    NOTE4_ROT_0   = 0, /* 400x300 Landscape (side buttons on right) */
    NOTE4_ROT_90  = 1, /* 300x400 Portrait  (side buttons on top: L=GPIO39, R=GPIO18) */
    NOTE4_ROT_180 = 2, /* 400x300 Flipped   (side buttons on left: Top=GPIO18, Bot=GPIO39) */
    NOTE4_ROT_270 = 3, /* 300x400 Portrait  (side buttons on bottom: L=GPIO18, R=GPIO39) */
} note4_rotation_t;

typedef struct {
    note4_rotation_t rotation;
    uint8_t phys[NOTE4_PHYS_BYTES]; /* 1 = white, 0 = black (SSD2683 native) */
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
void note4_canvas_dither_rgb565(note4_canvas_t *c, int lx, int ly, uint16_t rgb565);

void note4_canvas_fill_rect(note4_canvas_t *c, int x, int y, int w, int h, bool black);
void note4_canvas_hline(note4_canvas_t *c, int x, int y, int w, bool black);
void note4_canvas_vline(note4_canvas_t *c, int x, int y, int h, bool black);
void note4_canvas_rect(note4_canvas_t *c, int x, int y, int w, int h, bool black);
void note4_canvas_line(note4_canvas_t *c, int x0, int y0, int x1, int y1, bool black);
void note4_canvas_progress_bar(note4_canvas_t *c, int x, int y, int w, int h, int permille);

/* UTF-8 decoding & glyph width / drawing (ASCII + CJK via muse_font_cjk_16) */
uint32_t note4_utf8_next(const char *s, size_t rem, size_t *out_consumed);
int note4_font_codepoint_width(uint32_t cp, int scale);
int note4_font_codepoint_styled_width(uint32_t cp, int scale, bool bold);
int note4_font_char_width(char ch, int scale);
int note4_font_text_n_width(const char *text, size_t len, int scale);
int note4_font_text_n_styled_width(const char *text, size_t len, int scale, bool bold);
int note4_font_text_width(const char *text, int scale);
int note4_font_line_height(int scale);

int note4_canvas_draw_codepoint(note4_canvas_t *c, int x, int y, uint32_t cp,
                                int scale, bool inverted);
int note4_canvas_draw_codepoint_styled(note4_canvas_t *c, int x, int y, uint32_t cp,
                                       int scale, bool bold, bool inverted);
void note4_canvas_draw_char(note4_canvas_t *c, int x, int y, char ch,
                            int scale, bool inverted);
void note4_canvas_draw_text_n(note4_canvas_t *c, int x, int y, const char *text,
                              size_t len, int scale, bool inverted);
int note4_canvas_draw_text_n_styled(note4_canvas_t *c, int x, int y, const char *text,
                                    size_t len, int scale, bool bold, bool inverted);
void note4_canvas_draw_text(note4_canvas_t *c, int x, int y, const char *text,
                            int scale, bool inverted);
void note4_canvas_draw_text_clipped(note4_canvas_t *c, int x, int y,
                                    const char *text, int max_px,
                                    int scale, bool inverted);
void note4_canvas_draw_text_centered(note4_canvas_t *c, int y, const char *text,
                                     int scale, bool inverted);

/* Orientation-aware physical button labels for ZecTrix NOTE4 */
const char *note4_orient_menu_hint(note4_rotation_t rot);
const char *note4_orient_muse_hint(note4_rotation_t rot);
const char *note4_orient_reader_hint(note4_rotation_t rot);

/* Encode current logical view as a 1-bit monochrome Windows BMP image */
size_t note4_canvas_encode_bmp(const note4_canvas_t *c,
                               uint8_t *out_bmp,
                               size_t out_capacity);

#ifdef __cplusplus
}
#endif

#endif  /* NOTE4_CANVAS_ROT_H_ */
