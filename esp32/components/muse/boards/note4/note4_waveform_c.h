/*
 * C-Callable Accessor for Calibrated SSD2683 4-Grayscale External Waveform
 */
#ifndef NOTE4_WAVEFORM_C_H_
#define NOTE4_WAVEFORM_C_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Returns pointer to the 535-byte calibrated vendor 4-gray SSD2683 waveform:
 *   bytes 0..4   : PWR (0x01) = 00 14 78 78 14
 *   byte  5      : VCOM (0x82) = 0x85
 *   byte  6      : PLL (0x30) = 0x08
 *   bytes 7..534 : 6 x 88-byte LUT tables for 0x20..0x25 (LUTC, codes 00..11, border)
 */
const uint8_t *note4_ssd2683_vendor_gray4_waveform(size_t *out_len);

#ifdef __cplusplus
}
#endif

#endif  /* NOTE4_WAVEFORM_C_H_ */
