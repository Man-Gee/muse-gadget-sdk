/*
 * NT3H2111 / NT3H2211 NFC Tag NDEF URL Writer (I2C 0x55)
 */
#include "note4_nfc_nt3h.h"

#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/task.h"
#include "note4_pins.h"

static const char *TAG = "note4_nfc";

static i2c_master_dev_handle_t s_nfc_dev = NULL;
static SemaphoreHandle_t s_bus_lock = NULL;
static bool s_nfc_ready = false;
static char s_last_url[64] = {0};

esp_err_t note4_nfc_init(i2c_master_bus_handle_t bus, SemaphoreHandle_t bus_lock)
{
    ESP_RETURN_ON_FALSE(bus != NULL, ESP_ERR_INVALID_ARG, TAG, "null bus");
    s_bus_lock = bus_lock;

    const gpio_config_t pwr_cfg = {
        .pin_bit_mask = (1ULL << NOTE4_PIN_NFC_POWER),
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&pwr_cfg), TAG, "nfc pwr gpio");
    gpio_set_level(NOTE4_PIN_NFC_POWER, 1);
    vTaskDelay(pdMS_TO_TICKS(10));

    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = NOTE4_NFC_NT3H_ADDR,
        .scl_speed_hz = NOTE4_I2C_HZ,
    };

    if (s_bus_lock) xSemaphoreTakeRecursive(s_bus_lock, portMAX_DELAY);
    esp_err_t err = i2c_master_bus_add_device(bus, &dev_cfg, &s_nfc_dev);
    if (err == ESP_OK) {
        uint8_t blk0_reg = 0x00;
        uint8_t blk0[16] = {0};
        err = i2c_master_transmit_receive(s_nfc_dev, &blk0_reg, 1, blk0, sizeof(blk0), 50);
    }
    if (s_bus_lock) xSemaphoreGiveRecursive(s_bus_lock);

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NT3H NFC tag not detected (%s)", esp_err_to_name(err));
        gpio_set_level(NOTE4_PIN_NFC_POWER, 0);
        s_nfc_ready = false;
        return err;
    }

    s_nfc_ready = true;
    ESP_LOGI(TAG, "NT3H NFC tag initialized at 0x%02X", NOTE4_NFC_NT3H_ADDR);
    return ESP_OK;
}

esp_err_t note4_nfc_write_http_url(const char *http_url)
{
    if (!s_nfc_ready || !s_nfc_dev || !http_url || http_url[0] == '\0') {
        return ESP_ERR_INVALID_STATE;
    }
    if (strncmp(s_last_url, http_url, sizeof(s_last_url) - 1) == 0) {
        return ESP_OK;
    }

    /* Strip leading http:// or https:// and select NFC Forum URI prefix code. */
    uint8_t uri_code = 0x00;
    const char *body = http_url;
    if (strncmp(http_url, "http://", 7) == 0) {
        uri_code = 0x03; /* "http://" */
        body = http_url + 7;
    } else if (strncmp(http_url, "https://", 8) == 0) {
        uri_code = 0x04; /* "https://" */
        body = http_url + 8;
    }

    const size_t body_len = strlen(body);
    if (body_len == 0 || body_len > 40) {
        return ESP_ERR_INVALID_SIZE;
    }

    /*
     * Build Type 2 Tag TLV in User Memory (blocks 1..3 = 48 bytes):
     *   0x03 <ndef_len>
     *     0xD1 (MB=1, ME=1, SR=1, TNF=0x01 Well-Known)
     *     0x01 (Type Length = 1)
     *     <payload_len = 1 + body_len>
     *     'U'  (URI Record)
     *     <uri_code>
     *     <body bytes...>
     *   0xFE (Terminator TLV)
     */
    uint8_t mem[48];
    memset(mem, 0, sizeof(mem));
    const uint8_t payload_len = (uint8_t)(1U + body_len);
    const uint8_t ndef_len = (uint8_t)(4U + payload_len);

    size_t pos = 0;
    mem[pos++] = 0x03;        /* NDEF Message TLV */
    mem[pos++] = ndef_len;
    mem[pos++] = 0xD1;        /* Short Record, Well-Known */
    mem[pos++] = 0x01;        /* Type len */
    mem[pos++] = payload_len;
    mem[pos++] = 'U';
    mem[pos++] = uri_code;
    memcpy(mem + pos, body, body_len);
    pos += body_len;
    mem[pos++] = 0xFE;        /* Terminator TLV */

    if (s_bus_lock) xSemaphoreTakeRecursive(s_bus_lock, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    for (uint8_t blk = 0; blk < 3 && err == ESP_OK; ++blk) {
        uint8_t frame[17];
        frame[0] = (uint8_t)(1U + blk); /* User blocks start at block 1 */
        memcpy(frame + 1, mem + blk * 16, 16);
        err = i2c_master_transmit(s_nfc_dev, frame, sizeof(frame), 50);
        /* NT3H EEPROM block write takes ~4.5 ms internally. */
        vTaskDelay(pdMS_TO_TICKS(8));
    }
    if (s_bus_lock) xSemaphoreGiveRecursive(s_bus_lock);

    if (err == ESP_OK) {
        snprintf(s_last_url, sizeof(s_last_url), "%s", http_url);
        ESP_LOGI(TAG, "Programmed NFC tag with portal URL: %s", http_url);
    }
    return err;
}
