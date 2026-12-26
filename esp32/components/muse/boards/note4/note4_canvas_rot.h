/*
 * Logical-Coordinate Dual-Plane 1bpp & 2bpp (4-Grayscale HD) Canvas with 0/90/180/270 deg Rotation,
 * Anti-Aliased 2-bpp Inter / Roboto Mono / 4-Gray Emoji Typography + CJK Fallback, and Vector UI Primitives
 */
#ifndef NOTE4_CANVAS_ROT_H_
#define NOTE4_CANVAS_ROT_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NOTE4_PHYS_W            400
#define NOTE4_PHYS_H            300
#define NOTE4_PHYS_STRIDE       (NOTE4_PHYS_W / 8)
#define NOTE4_PHYS_BYTES        (NOTE4_PHYS_STRIDE * NOTE4_PHYS_H)

#define NOTE4_PHYS_2BPP_STRIDE  (NOTE4_PHYS_W / 4)
#define NOTE4_PHYS_2BPP_BYTES   (NOTE4_PHYS_2BPP_STRIDE * NOTE4_PHYS_H)

/* Bezel-safe inset padding so UI elements never collide with recessed bezel shadows */
#define NOTE4_SAFE_PAD_X        12
#define NOTE4_SAFE_PAD_Y        8

typedef enum {
    NOTE4_ROT_0   = 0, /* 400x300 Landscape (side buttons on right) */
    NOTE4_ROT_90  = 1, /* 300x400 Portrait  (side buttons on top: L=GPIO39, R=GPIO18) */
    NOTE4_ROT_180 = 2, /* 400x300 Flipped   (side buttons on left: Top=GPIO18, Bot=GPIO39) */
    NOTE4_ROT_270 = 3, /* 300x400 Portrait  (side buttons on bottom: L=GPIO18, R=GPIO39) */
} note4_rotation_t;

typedef enum {
    NOTE4_FONT_UI_SMALL = 0, /* Inter 14 2-bpp (captions, footer hints, pill badges) */
    NOTE4_FONT_UI_BODY  = 1, /* Inter 16 2-bpp (menus, chat, reader 1x, body prose) */
    NOTE4_FONT_UI_TITLE = 2, /* Inter 20 2-bpp (H1/H2 headings, section & modal titles) */
    NOTE4_FONT_UI_HERO  = 3, /* Inter 28 2-bpp (reader 2x, big clock/volume numerals) */
    NOTE4_FONT_UI_MONO  = 4, /* Roboto Mono 15 2-bpp (inline `code` pills & fenced blocks) */
} note4_font_role_t;

typedef struct {
    note4_rotation_t rotation;
    uint8_t phys[NOTE4_PHYS_BYTES];           /* 1 = white, 0 = black (fast 1bpp partial plane) */
    uint8_t phys_2bpp[NOTE4_PHYS_2BPP_BYTES]; /* 00 = black, 01 = dark gray, 10 = light gray, 11 = white */
} note4_canvas_t;

typedef struct {
    note4_rotation_t rotation;
    /* 4 pixels/byte MSB-first: 00 = black, 01 = dark gray, 10 = light gray, 11 = white */
    uint8_t phys_2bpp[NOTE4_PHYS_2BPP_BYTES];
} note4_gray4_canvas_t;

void note4_canvas_init(note4_canvas_t *c, note4_rotation_t rot);
void note4_canvas_set_rotation(note4_canvas_t *c, note4_rotation_t rot);
note4_rotation_t note4_canvas_cycle_rotation(note4_rotation_t rot);
int note4_rotation_degrees(note4_rotation_t rot);

int note4_canvas_width(const note4_canvas_t *c);
int note4_canvas_height(const note4_canvas_t *c);

void note4_canvas_clear(note4_canvas_t *c, bool white);
void note4_canvas_set_pixel(note4_canvas_t *c, int lx, int ly, bool black);
bool note4_canvas_get_pixel(const note4_canvas_t *c, int lx, int ly);
void note4_canvas_set_gray4(note4_canvas_t *c, int lx, int ly, uint8_t level_0_to_3);
uint8_t note4_canvas_get_gray4(const note4_canvas_t *c, int lx, int ly);
void note4_canvas_dither_rgb565(note4_canvas_t *c, int lx, int ly, uint16_t rgb565);
void note4_canvas_threshold_rgb565(note4_canvas_t *c, int lx, int ly, uint16_t rgb565);

/* 4-grayscale (2bpp) canvas helpers */
void note4_gray4_init(note4_gray4_canvas_t *g, note4_rotation_t rot);
void note4_gray4_clear(note4_gray4_canvas_t *g, uint8_t level_0_to_3);
void note4_gray4_set_pixel(note4_gray4_canvas_t *g, int lx, int ly, uint8_t level_0_to_3);
uint8_t note4_gray4_get_pixel(const note4_gray4_canvas_t *g, int lx, int ly);
void note4_gray4_from_rgb565_buffer(note4_gray4_canvas_t *g,
                                    note4_rotation_t rot,
                                    const uint16_t *rgb565,
                                    int logical_w,
                                    int logical_h);

/* Geometric & Vector UI Primitives */
void note4_canvas_fill_rect(note4_canvas_t *c, int x, int y, int w, int h, bool black);
void note4_canvas_hline(note4_canvas_t *c, int x, int y, int w, bool black);
void note4_canvas_dotted_hline(note4_canvas_t *c, int x, int y, int w, int step);
void note4_canvas_vline(note4_canvas_t *c, int x, int y, int h, bool black);
void note4_canvas_rect(note4_canvas_t *c, int x, int y, int w, int h, bool black);
void note4_canvas_round_rect(note4_canvas_t *c, int x, int y, int w, int h, int r, bool black);
void note4_canvas_fill_round_rect(note4_canvas_t *c, int x, int y, int w, int h, int r, bool black);
void note4_canvas_line(note4_canvas_t *c, int x0, int y0, int x1, int y1, bool black);
void note4_canvas_progress_bar(note4_canvas_t *c, int x, int y, int w, int h, int permille);
void note4_canvas_round_progress_bar(note4_canvas_t *c, int x, int y, int w, int h, int permille);
void note4_canvas_draw_scrollbar(note4_canvas_t *c, int x, int y, int h,
                                 size_t first_idx, size_t visible_count, size_t total_count);

/* Vector Hardware Status Icons & Tactile Pill Badges */
int note4_canvas_draw_battery_icon(note4_canvas_t *c, int x, int y,
                                   int pct, bool charging, bool inverted);
int note4_canvas_draw_speaker_icon(note4_canvas_t *c, int x, int y,
                                   bool muted, int vol_pct, bool inverted);
int note4_canvas_draw_wifi_icon(note4_canvas_t *c, int x, int y,
                                bool connected, bool inverted);
int note4_canvas_draw_pill_badge(note4_canvas_t *c, int right_x, int y,
                                 const char *text, bool filled_active, bool row_selected);

/* Role-based Proportional Typography (Inter 14/16/20/28 + Roboto Mono + 4-Gray Emoji + CJK) */
uint32_t note4_utf8_next(const char *s, size_t rem, size_t *out_consumed);
int note4_font_role_line_height(note4_font_role_t role);
int note4_font_role_pair_width(note4_font_role_t role, uint32_t cp, uint32_t next_cp, bool bold);
int note4_font_role_codepoint_width(note4_font_role_t role, uint32_t cp, bool bold);
int note4_font_role_text_n_width(note4_font_role_t role, const char *text, size_t len, bool bold);
int note4_font_role_text_width(note4_font_role_t role, const char *text, bool bold);
int note4_font_role_text_width_scaled(note4_font_role_t role, int mult, const char *text, bool bold);

int note4_canvas_draw_role_codepoint_kern(note4_canvas_t *c, int x, int y,
                                          uint32_t cp, uint32_t next_cp,
                                          note4_font_role_t role, int mult,
                                          bool bold, bool inverted);
int note4_canvas_draw_role_codepoint(note4_canvas_t *c, int x, int y, uint32_t cp,
                                     note4_font_role_t role, int mult, bool bold, bool inverted);
int note4_canvas_draw_role_text_n(note4_canvas_t *c, int x, int y,
                                  const char *text, size_t len,
                                  note4_font_role_t role, bool bold, bool inverted);
int note4_canvas_draw_role_text(note4_canvas_t *c, int x, int y, const char *text,
                                note4_font_role_t role, bool bold, bool inverted);
int note4_canvas_draw_role_text_scaled(note4_canvas_t *c, int x, int y, const char *text,
                                       note4_font_role_t role, int mult, bool bold, bool inverted);
void note4_canvas_draw_role_text_clipped(note4_canvas_t *c, int x, int y,
                                         const char *text, int max_px,
                                         note4_font_role_t role, bool bold, bool inverted);
void note4_canvas_draw_role_text_centered(note4_canvas_t *c, int y, const char *text,
                                          note4_font_role_t role, bool bold, bool inverted);

/* Scale-based wrappers (scale 1 = NOTE4_FONT_UI_BODY Inter 16, scale 2 = NOTE4_FONT_UI_HERO Inter 28) */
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
