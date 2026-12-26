/*
 * C-Callable Accessors for Calibrated SSD2683 4-Grayscale External Waveforms
 */
#ifndef NOTE4_WAVEFORM_C_H_
#define NOTE4_WAVEFORM_C_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Returns pointer to the 535-byte vendor 4-gray SSD2683 waveform (0x54F54E58u):
 *   bytes 0..4   : PWR (0x01) = 00 14 78 78 14
 *   byte  5      : VCOM (0x82) = 0x85
 *   byte  6      : PLL (0x30) = 0x08
 *   bytes 7..534 : 6 x 88-byte LUT tables for 0x20..0x25 (LUTC, codes 00..11, border)
 * Measured panel sRGB reflectances: 0.000 / 0.152 / 0.512 / 1.000.
 */
const uint8_t *note4_ssd2683_vendor_gray4_waveform(size_t *out_len);

/**
 * Returns pointer to the 535-byte perceptually spaced 4-gray UI typography LUT
 * built via whole-record copying from kVendorGray4Waveform for rendering over
 * a clean OTP-white base:
 *   code 00 (lv=0): {1, 1, 0x00} -> 0.000 (100% solid black stems)
 *   code 01 (lv=1): {3, 4, 0x04} -> 0.394 (60.6% ink medium-dark edge)
 *   code 10 (lv=2): {3, 4, 0x40} -> 0.789 (21.1% ink light anti-aliased fringe)
 *   code 11 (lv=3): {5, 5, 0x00} -> 1.000 (zero-drive hold on OTP-white background)
 */
const uint8_t *note4_ssd2683_ui_gray4_waveform(size_t *out_len);

#ifdef __cplusplus
}
#endif

#endif  /* NOTE4_WAVEFORM_C_H_ */
