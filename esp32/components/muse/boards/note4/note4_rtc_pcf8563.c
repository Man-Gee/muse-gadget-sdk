/*
 * PCF8563 Hardware Real-Time Clock Driver (I2C 0x51)
 */
#include "note4_rtc_pcf8563.h"

#include <string.h>
#include <sys/time.h>

#include "esp_check.h"
#include "esp_log.h"
#include "note4_pins.h"

static const char *TAG = "note4_rtc";

static i2c_master_dev_handle_t s_rtc_dev = NULL;
static SemaphoreHandle_t s_bus_lock = NULL;
static bool s_rtc_ready = false;
static time_t s_last_synced_epoch = 0;

static inline uint8_t bcd_to_bin(uint8_t val)
{
    return (uint8_t)(((val >> 4) * 10U) + (val & 0x0FU));
}

static inline uint8_t bin_to_bcd(uint8_t val)
{
    return (uint8_t)(((val / 10U) << 4) | (val % 10U));
}

static void lock_bus(void)
{
    if (s_bus_lock) {
        xSemaphoreTakeRecursive(s_bus_lock, portMAX_DELAY);
    }
}

static void unlock_bus(void)
{
    if (s_bus_lock) {
        xSemaphoreGiveRecursive(s_bus_lock);
    }
}

/* Convert broken-down UTC struct tm to Unix epoch without touching TZ env. */
static time_t utc_tm_to_epoch(const struct tm *t)
{
    int year = t->tm_year + 1900;
    int month = t->tm_mon + 1; /* 1..12 */
    if (month <= 2) {
        year -= 1;
        month += 12;
    }
    const int64_t era = (year >= 0 ? year : year - 399) / 400;
    const unsigned yoe = (unsigned)(year - era * 400);
    const unsigned doy = (153U * (unsigned)(month - 3) + 2U) / 5U + (unsigned)t->tm_mday - 1U;
    const unsigned doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
    const int64_t days = era * 146097LL + (int64_t)doe - 719468LL;
    return (time_t)(days * 86400LL + t->tm_hour * 3600LL + t->tm_min * 60LL + t->tm_sec);
}

esp_err_t note4_rtc_init(i2c_master_bus_handle_t bus, SemaphoreHandle_t bus_lock)
{
    ESP_RETURN_ON_FALSE(bus != NULL, ESP_ERR_INVALID_ARG, TAG, "null i2c bus");
    s_bus_lock = bus_lock;

    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = NOTE4_RTC_PCF8563_ADDR,
        .scl_speed_hz = NOTE4_I2C_HZ,
    };

    lock_bus();
    esp_err_t err = i2c_master_bus_add_device(bus, &cfg, &s_rtc_dev);
    if (err == ESP_OK) {
        /* Clear TEST1 / STOP bits in Control_status_1 (0x00). */
        const uint8_t init_cmd[2] = { 0x00, 0x00 };
        err = i2c_master_transmit(s_rtc_dev, init_cmd, sizeof(init_cmd), 50);
    }
    unlock_bus();

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "PCF8563 probe failed (%s)", esp_err_to_name(err));
        s_rtc_ready = false;
        return err;
    }

    s_rtc_ready = true;
    (void)note4_rtc_restore_system_time();
    return ESP_OK;
}

bool note4_rtc_is_ready(void)
{
    return s_rtc_ready;
}

esp_err_t note4_rtc_read_utc(struct tm *out_utc)
{
    ESP_RETURN_ON_FALSE(s_rtc_ready && s_rtc_dev && out_utc,
                        ESP_ERR_INVALID_STATE, TAG, "rtc not ready");

    const uint8_t reg = 0x02;
    uint8_t raw[7] = {0};

    lock_bus();
    esp_err_t err = i2c_master_transmit_receive(s_rtc_dev, &reg, 1, raw, sizeof(raw), 50);
    unlock_bus();
    if (err != ESP_OK) {
        return err;
    }

    /* Bit 7 of VL_seconds (0x02) indicates oscillator voltage drop / uninitialized clock. */
    if ((raw[0] & 0x80U) != 0) {
        return ESP_ERR_INVALID_STATE;
    }

    memset(out_utc, 0, sizeof(*out_utc));
    out_utc->tm_sec  = bcd_to_bin(raw[0] & 0x7FU);
    out_utc->tm_min  = bcd_to_bin(raw[1] & 0x7FU);
    out_utc->tm_hour = bcd_to_bin(raw[2] & 0x3FU);
    out_utc->tm_mday = bcd_to_bin(raw[3] & 0x3FU);
    out_utc->tm_wday = raw[4] & 0x07U;
    out_utc->tm_mon  = (int)bcd_to_bin(raw[5] & 0x1FU) - 1;
    const int century_1900 = (raw[5] & 0x80U) != 0;
    out_utc->tm_year = (century_1900 ? 0 : 100) + (int)bcd_to_bin(raw[6]);

    if (out_utc->tm_mon < 0 || out_utc->tm_mon > 11 ||
        out_utc->tm_mday < 1 || out_utc->tm_mday > 31 ||
        out_utc->tm_year < 125) { /* Reject < 2025 as uninitialized */
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

esp_err_t note4_rtc_write_utc(const struct tm *utc)
{
    ESP_RETURN_ON_FALSE(s_rtc_ready && s_rtc_dev && utc,
                        ESP_ERR_INVALID_STATE, TAG, "rtc not ready");

    const int full_year = utc->tm_year + 1900;
    const uint8_t yr = (uint8_t)(full_year >= 2000 ? (full_year - 2000) : (full_year - 1900));
    const uint8_t century_bit = full_year < 2000 ? 0x80U : 0x00U;

    const uint8_t payload[8] = {
        0x02, /* Start at VL_seconds */
        (uint8_t)(bin_to_bcd((uint8_t)utc->tm_sec) & 0x7FU), /* Clears VL */
        bin_to_bcd((uint8_t)utc->tm_min),
        bin_to_bcd((uint8_t)utc->tm_hour),
        bin_to_bcd((uint8_t)utc->tm_mday),
        (uint8_t)(utc->tm_wday & 0x07),
        (uint8_t)(bin_to_bcd((uint8_t)(utc->tm_mon + 1)) | century_bit),
        bin_to_bcd(yr),
    };

    lock_bus();
    esp_err_t err = i2c_master_transmit(s_rtc_dev, payload, sizeof(payload), 50);
    unlock_bus();
    return err;
}

esp_err_t note4_rtc_restore_system_time(void)
{
    struct tm rtc_utc;
    esp_err_t err = note4_rtc_read_utc(&rtc_utc);
    if (err != ESP_OK) {
        return err;
    }
    time_t now = time(NULL);
    const time_t rtc_epoch = utc_tm_to_epoch(&rtc_utc);
    if (now < 1735689600 && rtc_epoch >= 1735689600) { /* 2025-01-01 UTC */
        struct timeval tv = { .tv_sec = rtc_epoch, .tv_usec = 0 };
        settimeofday(&tv, NULL);
        ESP_LOGI(TAG, "Restored system clock from PCF8563 (%04d-%02d-%02d %02d:%02d UTC)",
                 rtc_utc.tm_year + 1900, rtc_utc.tm_mon + 1, rtc_utc.tm_mday,
                 rtc_utc.tm_hour, rtc_utc.tm_min);
    }
    return ESP_OK;
}

esp_err_t note4_rtc_sync_from_system_time(void)
{
    if (!s_rtc_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    const time_t now = time(NULL);
    if (now < 1735689600) { /* System clock not synced via SNTP yet */
        return ESP_ERR_INVALID_STATE;
    }
    if (s_last_synced_epoch != 0 && (now - s_last_synced_epoch) < 600) {
        return ESP_OK;
    }

    struct tm sys_utc;
    gmtime_r(&now, &sys_utc);

    struct tm rtc_utc;
    if (note4_rtc_read_utc(&rtc_utc) == ESP_OK) {
        const time_t rtc_epoch = utc_tm_to_epoch(&rtc_utc);
        const time_t diff = now > rtc_epoch ? (now - rtc_epoch) : (rtc_epoch - now);
        if (diff <= 2) {
            s_last_synced_epoch = now;
            return ESP_OK;
        }
    }

    esp_err_t err = note4_rtc_write_utc(&sys_utc);
    if (err == ESP_OK) {
        s_last_synced_epoch = now;
        ESP_LOGI(TAG, "Synced PCF8563 RTC to system UTC (%04d-%02d-%02d %02d:%02d:%02d)",
                 sys_utc.tm_year + 1900, sys_utc.tm_mon + 1, sys_utc.tm_mday,
                 sys_utc.tm_hour, sys_utc.tm_min, sys_utc.tm_sec);
    }
    return err;
}
