/*
 * NT3H2111 / NT3H2211 Two-Way NFC Tag Driver (I2C 0x55 + GPIO7 Field Detect)
 *
 * 1. Programs a Type 2 NDEF URI record (`http://<lan-ip>/`) on Wi-Fi connect
 *    so tapping a phone opens the NOTE4 Web Portal immediately.
 * 2. Monitors GPIO7 (`NOTE4_PIN_NFC_FD`, active-LOW RF field detect) via edge
 *    interrupt: when a phone writes an NDEF Text or URI record to the tag,
 *    decodes and beams it straight onto the NOTE4 Desk Sticky Memo / e-paper.
 */
#ifndef NOTE4_NFC_NT3H_H_
#define NOTE4_NFC_NT3H_H_

#include <stdbool.h>
#include <stddef.h>
#include "driver/i2c_master.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t note4_nfc_init(i2c_master_bus_handle_t bus, SemaphoreHandle_t bus_lock);

/**
 * Enable or disable NT3H2111 VCC rail (`GPIO21`) and `GPIO7` field-detect pull-up
 * for zero-mW standby sleep (passive RF tag EEPROM reads still work unpowered).
 */
void note4_nfc_set_power(bool on);

/**
 * True while an RF reader/phone field was detected on GPIO7 and is still
 * active or within the 220 ms post-release I2C readback window.
 */
bool note4_nfc_has_pending_field_activity(void);

/**
 * Write an `http://...` URL as an NDEF URI record into NT3H user blocks 1..3.
 */
esp_err_t note4_nfc_write_http_url(const char *http_url);

/**
 * Poll GPIO7 (`NOTE4_PIN_NFC_FD`) and NT3H user blocks for any phone-written
 * NDEF Text or URI payload that differs from the device's own portal URL.
 * Returns true and writes NUL-terminated UTF-8 into `out_text` when a new
 * phone-beamed note arrives.
 */
bool note4_nfc_poll_incoming_ndef(char *out_text, size_t max_len);

#ifdef __cplusplus
}
#endif

#endif  /* NOTE4_NFC_NT3H_H_ */
