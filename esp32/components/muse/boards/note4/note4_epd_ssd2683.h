/*
 * SSD2683 4.2" 400x300 Monochrome E-Paper Driver for ZecTrix NOTE4 (PCB 1.0)
 *
 * Implements the exact SSD2683 OTP 1bpp full refresh, 8-pixel-aligned windowed
 * 1bpp transition partial refresh, shadow buffer tracking, and deep power-down
 * sequence used by Zectrix Lab's MIT-licensed zectrix-note4-epd-demo.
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

typedef struct note4_epd_s *note4_epd_handle_t;

typedef struct {
    int x;
    int y;
    int width;
    int height;
} note4_epd_rect_t;

/**
 * Initialize GPIO/SPI3 resources for the SSD2683 panel and power on the rail.
 */
esp_err_t note4_epd_init(note4_epd_handle_t *out_handle);

/**
 * Ensure external rail is enabled and OTP mode is selected.
 */
esp_err_t note4_epd_power_on(note4_epd_handle_t handle);

/**
 * Send SSD2683 power-off (0x02, 0x00) and cut GPIO6 external panel rail.
 */
esp_err_t note4_epd_power_off(note4_epd_handle_t handle);

/**
 * Full-screen 1bpp OTP refresh.
 * Framebuffer: 400x300 physical, row-major, MSB first, 1 = white, 0 = black
 * (15,000 bytes). Resets partial refresh ghosting counter and updates shadow.
 */
esp_err_t note4_epd_refresh_full_1bpp(note4_epd_handle_t handle,
                                      const uint8_t *physical_fb,
                                      size_t fb_size);

/**
 * Partial 1bpp refresh over a sub-rectangle of a full 400x300 physical buffer.
 * Automatically aligns X boundaries outward to 8-pixel multiples and computes
 * 2-bit SSD2683 transition codes ((old_bit << 1) | new_bit) against shadow.
 * Falls back to full refresh automatically if no base full refresh occurred yet.
 */
esp_err_t note4_epd_refresh_region_from_fb(note4_epd_handle_t handle,
                                           const note4_epd_rect_t *dirty_rect,
                                           const uint8_t *physical_fb,
                                           size_t fb_size);

/**
 * Smart diff refresh: compares physical_fb against internal shadow buffer.
 * - If 0 bytes changed and !force_full: returns ESP_OK without flashing panel.
 * - If force_full, no valid base, >65% of screen changed, or partial count
 *   reached partial_limit: executes full 1bpp refresh.
 * - Otherwise computes minimal dirty bounding box and runs partial 1bpp refresh.
 * Sets *out_refreshed = true when a physical panel refresh actually ran.
 */
esp_err_t note4_epd_refresh_smart_1bpp(note4_epd_handle_t handle,
                                       const uint8_t *physical_fb,
                                       size_t fb_size,
                                       bool force_full,
                                       int partial_limit,
                                       bool *out_refreshed);

/**
 * Wipe display to clean white via full 1bpp refresh and power down SSD2683 rail.
 */
esp_err_t note4_epd_clear_and_power_off(note4_epd_handle_t handle);

/**
 * Total completed physical refreshes since boot (for Muse display scan sync).
 */
uint32_t note4_epd_get_refresh_count(note4_epd_handle_t handle);

#ifdef __cplusplus
}
#endif

#endif  /* NOTE4_EPD_SSD2683_H_ */
