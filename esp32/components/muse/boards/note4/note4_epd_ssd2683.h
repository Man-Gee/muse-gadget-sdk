/*
 * SSD2683 4.2" 400x300 Monochrome E-Paper Driver for ZecTrix NOTE4 (PCB 1.0)
 *
 * Implements:
 * - SSD2683 OTP 1bpp full refresh
 * - 8-pixel-aligned windowed 1bpp transition partial refresh (with disjoint
 *   top/bottom band split so top status + bottom subtitle updates never flash
 *   the middle avatar)
 * - Transition-aligned anti-ghosting full cleans (never flashes mid-reply)
 * - Calibrated vendor 4-grayscale (2bpp) external LUT refresh for agent images
 * - Zero-mW GPIO6 external rail deep power-down with GPIO8 pull-up isolation
 */
#ifndef NOTE4_EPD_SSD2683_H_
#define NOTE4_EPD_SSD2683_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "note4_pins.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NOTE4_EPD_2BPP_BYTES    ((NOTE4_EPD_WIDTH * NOTE4_EPD_HEIGHT) / 4) /* 30000 */

typedef struct note4_epd_s *note4_epd_handle_t;

typedef struct {
    int x;
    int y;
    int width;
    int height;
} note4_epd_rect_t;

esp_err_t note4_epd_init(note4_epd_handle_t *out_handle);
esp_err_t note4_epd_power_on(note4_epd_handle_t handle);
esp_err_t note4_epd_power_off(note4_epd_handle_t handle);
bool note4_epd_is_powered(note4_epd_handle_t handle);

/**
 * Full-screen 1bpp OTP refresh (15,000 bytes, 1 = white, 0 = black).
 */
esp_err_t note4_epd_refresh_full_1bpp(note4_epd_handle_t handle,
                                      const uint8_t *physical_fb,
                                      size_t fb_size);

/**
 * Full-screen 4-grayscale (2bpp) refresh using ZecTrix's calibrated vendor LUT.
 * `physical_2bpp` is 30,000 bytes (400x300, 100 bytes/row, 4 pixels/byte MSB-first:
 *   00 = black, 01 = dark gray, 10 = light gray, 11 = white).
 * Performs an OTP white base clear first and marks 1bpp shadow dirty so exiting
 * the image automatically restores clean 1bpp OTP mode.
 */
esp_err_t note4_epd_refresh_gray4_2bpp(note4_epd_handle_t handle,
                                       const uint8_t *physical_2bpp,
                                       size_t fb_2bpp_size);

/**
 * High-Definition 4-grayscale (2bpp) UI & typography refresh.
 * Uses ZecTrix's self-resetting absolute vendor 4-gray LUT directly in a single
 * pass when `pre_clear_white` is false, and synchronizes the 1bpp partial shadow
 * so subsequent button presses can immediately use fast 0.3s partial updates.
 */
esp_err_t note4_epd_refresh_gray4_ui_2bpp(note4_epd_handle_t handle,
                                          const uint8_t *physical_2bpp,
                                          size_t fb_2bpp_size,
                                          bool pre_clear_white);

/**
 * Partial 1bpp refresh over a sub-rectangle of a full 400x300 physical buffer.
 */
esp_err_t note4_epd_refresh_region_from_fb(note4_epd_handle_t handle,
                                           const note4_epd_rect_t *dirty_rect,
                                           const uint8_t *physical_fb,
                                           size_t fb_size);

/**
 * Smart diff refresh with transition-aligned anti-ghosting control:
 * - When `allow_auto_full` is false (e.g. during active voice turn / subtitle
 *   streaming), reaching `partial_limit` defers the anti-ghosting full clean
 *   instead of flashing black mid-sentence.
 */
esp_err_t note4_epd_refresh_smart_1bpp_ex(note4_epd_handle_t handle,
                                          const uint8_t *physical_fb,
                                          size_t fb_size,
                                          bool force_full,
                                          bool allow_auto_full,
                                          int partial_limit,
                                          bool *out_refreshed);

esp_err_t note4_epd_refresh_smart_1bpp(note4_epd_handle_t handle,
                                       const uint8_t *physical_fb,
                                       size_t fb_size,
                                       bool force_full,
                                       int partial_limit,
                                       bool *out_refreshed);

/**
 * True if partial refresh count exceeded limit while `allow_auto_full` was false
 * and a deferred anti-ghosting full clean is waiting for an idle transition.
 */
bool note4_epd_needs_clean(note4_epd_handle_t handle);

esp_err_t note4_epd_clear_and_power_off(note4_epd_handle_t handle);
uint32_t note4_epd_get_refresh_count(note4_epd_handle_t handle);
void note4_epd_copy_shadow_as_2bpp(note4_epd_handle_t handle, uint8_t *out_2bpp, size_t cap);

#ifdef __cplusplus
}
#endif

#endif  /* NOTE4_EPD_SSD2683_H_ */
