/*
 * PCF8563 Hardware Real-Time Clock Driver (I2C 0x51 on shared bus)
 *
 * Restores system clock offline at boot and syncs back automatically when
 * Wi-Fi / Muse SNTP updates the ESP32 system clock.
 */
#ifndef NOTE4_RTC_PCF8563_H_
#define NOTE4_RTC_PCF8563_H_

#include <stdbool.h>
#include <time.h>
#include "driver/i2c_master.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t note4_rtc_init(i2c_master_bus_handle_t bus, SemaphoreHandle_t bus_lock);
bool note4_rtc_is_ready(void);

/**
 * Read UTC time from PCF8563. Returns ESP_ERR_INVALID_STATE if VL (voltage-low)
 * integrity flag indicates the oscillator lost backup power.
 */
esp_err_t note4_rtc_read_utc(struct tm *out_utc);

/**
 * Write UTC time to PCF8563 and clear the VL flag.
 */
esp_err_t note4_rtc_write_utc(const struct tm *utc);

/**
 * Restore ESP32 system clock from PCF8563 if valid and current year < 2025.
 */
esp_err_t note4_rtc_restore_system_time(void);

/**
 * If ESP32 system clock is SNTP-synced (year >= 2025) and differs from PCF8563
 * by > 2 seconds, update PCF8563. Safe to call periodically.
 */
esp_err_t note4_rtc_sync_from_system_time(void);

#ifdef __cplusplus
}
#endif

#endif  /* NOTE4_RTC_PCF8563_H_ */
