/*
 * C-Callable Accessor for Calibrated SSD2683 4-Grayscale External Waveform
 */
#include "note4_waveform_c.h"
#include "ssd2683_waveform.h"

extern "C" const uint8_t *note4_ssd2683_vendor_gray4_waveform(size_t *out_len)
{
    if (out_len) {
        *out_len = ssd2683_waveform::kVendorGray4Waveform.size();
    }
    return ssd2683_waveform::kVendorGray4Waveform.data();
}
