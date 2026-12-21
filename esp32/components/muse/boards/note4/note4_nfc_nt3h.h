/*
 * NT3H2111 / NT3H2211 NFC Tag Driver (I2C 0x55 on ZecTrix NOTE4 PCB 1.0)
 *
 * Writes a Type 2 NDEF URI record (`http://<lan-ip>/`) into the onboard NFC
 * tag whenever Wi-Fi connects, so tapping a phone opens the NOTE4 Book & Desk
 * Web Portal immediately.
 */
#ifndef NOTE4_NFC_NT3H_H_
#define NOTE4_NFC_NT3H_H_

#include <stdbool.h>
#include "driver/i2c_master.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t note4_nfc_init(i2c_master_bus_handle_t bus, SemaphoreHandle_t bus_lock);

/**
 * Write an `http://...` URL (without or with `http://` prefix) as an NDEF URI
 * record into NT3H user blocks 1..4. Safe no-op if NFC chip is absent.
 */
esp_err_t note4_nfc_write_http_url(const char *http_url);

#ifdef __cplusplus
}
#endif

#endif  /* NOTE4_NFC_NT3H_H_ */
