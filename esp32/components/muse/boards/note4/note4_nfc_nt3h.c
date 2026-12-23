/*
 * NT3H2111 / NT3H2211 Two-Way NFC Tag Driver (I2C 0x55 + GPIO7 Field Detect)
 */
#include "note4_nfc_nt3h.h"

#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "muse_board.h"
#include "note4_pins.h"

extern void note4_board_i2c_lock(void);
extern void note4_board_i2c_unlock(void);
extern void note4_board_notify_epd_from_isr(void);

static const char *TAG = "note4_nfc";

static i2c_master_dev_handle_t s_nfc_dev = NULL;
static bool s_nfc_ready = false;
static bool s_nfc_powered = false;
static bool s_fd_isr_added = false;
static char s_last_url[64] = {0};
static char s_last_beamed[192] = {0};
static volatile bool s_field_was_present = false;
static int64_t s_field_released_ms = 0;

static void hold_nfc_power_pin(int level)
{
    gpio_hold_dis(NOTE4_PIN_NFC_POWER);
    gpio_set_level(NOTE4_PIN_NFC_POWER, level);
    gpio_hold_en(NOTE4_PIN_NFC_POWER);
}

static void on_nfc_fd_isr(void *arg)
{
    (void)arg;
    s_field_was_present = true;
    note4_board_notify_epd_from_isr();
}

static const char *uri_prefix_for_code(uint8_t code)
{
    switch (code) {
        case 0x01: return "http://www.";
        case 0x02: return "https://www.";
        case 0x03: return "http://";
        case 0x04: return "https://";
        default:   return "";
    }
}

esp_err_t note4_nfc_init(i2c_master_bus_handle_t bus, SemaphoreHandle_t bus_lock)
{
    (void)bus_lock;
    ESP_RETURN_ON_FALSE(bus != NULL, ESP_ERR_INVALID_ARG, TAG, "null bus");

    const gpio_config_t pwr_cfg = {
        .pin_bit_mask = (1ULL << NOTE4_PIN_NFC_POWER),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&pwr_cfg), TAG, "nfc pwr gpio");

    const gpio_config_t fd_cfg = {
        .pin_bit_mask = (1ULL << NOTE4_PIN_NFC_FD),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_NEGEDGE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&fd_cfg), TAG, "nfc fd gpio");

    hold_nfc_power_pin(1);
    s_nfc_powered = true;
    vTaskDelay(pdMS_TO_TICKS(10));

    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = NOTE4_NFC_NT3H_ADDR,
        .scl_speed_hz = NOTE4_I2C_HZ,
    };

    note4_board_i2c_lock();
    esp_err_t err = i2c_master_bus_add_device(bus, &dev_cfg, &s_nfc_dev);
    if (err == ESP_OK) {
        uint8_t blk0_reg = 0x00;
        uint8_t blk0[16] = {0};
        err = i2c_master_transmit_receive(s_nfc_dev, &blk0_reg, 1, blk0, sizeof(blk0), 50);
    }
    note4_board_i2c_unlock();

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NT3H NFC tag not detected (%s)", esp_err_to_name(err));
        gpio_intr_disable(NOTE4_PIN_NFC_FD);
        gpio_pullup_dis(NOTE4_PIN_NFC_FD);
        hold_nfc_power_pin(0);
        s_nfc_powered = false;
        s_nfc_ready = false;
        return err;
    }

    if (muse_gpio_isr_service() == ESP_OK &&
        gpio_isr_handler_add(NOTE4_PIN_NFC_FD, on_nfc_fd_isr, NULL) == ESP_OK) {
        s_fd_isr_added = true;
        gpio_intr_enable(NOTE4_PIN_NFC_FD);
    }

    s_nfc_ready = true;
    ESP_LOGI(TAG, "NT3H2111 two-way NFC ready at 0x%02X (FD=GPIO%d IRQ)",
             NOTE4_NFC_NT3H_ADDR, (int)NOTE4_PIN_NFC_FD);
    return ESP_OK;
}

void note4_nfc_set_power(bool on)
{
    if (!s_nfc_ready || s_nfc_powered == on) {
        return;
    }
    if (!on) {
        if (s_fd_isr_added) {
            gpio_intr_disable(NOTE4_PIN_NFC_FD);
        }
        gpio_pullup_dis(NOTE4_PIN_NFC_FD);
        hold_nfc_power_pin(0);
        s_nfc_powered = false;
        s_field_was_present = false;
        s_field_released_ms = 0;
    } else {
        hold_nfc_power_pin(1);
        gpio_pullup_en(NOTE4_PIN_NFC_FD);
        s_nfc_powered = true;
        vTaskDelay(pdMS_TO_TICKS(8));
        if (s_fd_isr_added) {
            gpio_intr_enable(NOTE4_PIN_NFC_FD);
        }
    }
}

bool note4_nfc_has_pending_field_activity(void)
{
    if (!s_nfc_ready || !s_nfc_powered) {
        return false;
    }
    return s_field_was_present || (gpio_get_level(NOTE4_PIN_NFC_FD) == 0);
}

esp_err_t note4_nfc_write_http_url(const char *http_url)
{
    if (!s_nfc_ready || !s_nfc_dev || !http_url || http_url[0] == '\0') {
        return ESP_ERR_INVALID_STATE;
    }
    if (strncmp(s_last_url, http_url, sizeof(s_last_url) - 1) == 0) {
        return ESP_OK;
    }
    const bool was_powered = s_nfc_powered;
    if (!was_powered) {
        note4_nfc_set_power(true);
    }

    uint8_t uri_code = 0x00;
    const char *body = http_url;
    if (strncmp(http_url, "http://", 7) == 0) {
        uri_code = 0x03;
        body = http_url + 7;
    } else if (strncmp(http_url, "https://", 8) == 0) {
        uri_code = 0x04;
        body = http_url + 8;
    }

    const size_t body_len = strlen(body);
    if (body_len == 0 || body_len > 40) {
        if (!was_powered) note4_nfc_set_power(false);
        return ESP_ERR_INVALID_SIZE;
    }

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

    note4_board_i2c_lock();
    esp_err_t err = ESP_OK;
    for (uint8_t blk = 0; blk < 3 && err == ESP_OK; ++blk) {
        uint8_t frame[17];
        frame[0] = (uint8_t)(1U + blk);
        memcpy(frame + 1, mem + blk * 16, 16);
        err = i2c_master_transmit(s_nfc_dev, frame, sizeof(frame), 50);
        vTaskDelay(pdMS_TO_TICKS(8));
    }
    note4_board_i2c_unlock();

    if (!was_powered) {
        note4_nfc_set_power(false);
    }

    if (err == ESP_OK) {
        snprintf(s_last_url, sizeof(s_last_url), "%s", http_url);
        s_last_beamed[0] = '\0';
        ESP_LOGI(TAG, "Programmed NFC tag with portal URL: %s", http_url);
    }
    return err;
}

static bool decode_ndef_from_user_mem(const uint8_t *mem, size_t mem_len,
                                      char *out_text, size_t max_len)
{
    if (!mem || !out_text || max_len < 4) return false;
    out_text[0] = '\0';

    size_t i = 0;
    while (i < mem_len) {
        const uint8_t tag = mem[i++];
        if (tag == 0x00) continue; /* NULL TLV */
        if (tag == 0xFE) break;    /* Terminator TLV */
        if (i >= mem_len) break;

        size_t tlv_len = mem[i++];
        if (tlv_len == 0xFF) {
            if (i + 2 > mem_len) break;
            tlv_len = ((size_t)mem[i] << 8) | (size_t)mem[i + 1];
            i += 2;
        }
        if (i + tlv_len > mem_len) {
            tlv_len = mem_len - i;
        }
        if (tag != 0x03) { /* Skip non-NDEF TLV */
            i += tlv_len;
            continue;
        }

        /* Parse first NDEF record inside TLV */
        if (tlv_len < 4) return false;
        const uint8_t hdr = mem[i];
        const bool sr = (hdr & 0x10U) != 0;
        const bool il = (hdr & 0x08U) != 0;
        const uint8_t tnf = hdr & 0x07U;
        size_t p = i + 1;
        if (p >= i + tlv_len) return false;
        const uint8_t type_len = mem[p++];

        uint32_t payload_len = 0;
        if (sr) {
            if (p >= i + tlv_len) return false;
            payload_len = mem[p++];
        } else {
            if (p + 4 > i + tlv_len) return false;
            payload_len = ((uint32_t)mem[p] << 24) | ((uint32_t)mem[p + 1] << 16) |
                          ((uint32_t)mem[p + 2] << 8) | (uint32_t)mem[p + 3];
            p += 4;
        }
        uint8_t id_len = 0;
        if (il) {
            if (p >= i + tlv_len) return false;
            id_len = mem[p++];
        }
        if (p + type_len + id_len + payload_len > i + tlv_len) {
            return false;
        }
        const uint8_t *rec_type = mem + p;
        const uint8_t *payload = mem + p + type_len + id_len;

        if (tnf == 0x01 && type_len == 1 && rec_type[0] == 'T' && payload_len >= 1) {
            const uint8_t lang_len = payload[0] & 0x3FU;
            if ((size_t)(1U + lang_len) <= payload_len) {
                const size_t txt_len = payload_len - 1U - lang_len;
                const size_t copy_n = txt_len < (max_len - 1) ? txt_len : (max_len - 1);
                memcpy(out_text, payload + 1U + lang_len, copy_n);
                out_text[copy_n] = '\0';
                return copy_n > 0;
            }
        } else if (tnf == 0x01 && type_len == 1 && rec_type[0] == 'U' && payload_len >= 1) {
            const char *pfx = uri_prefix_for_code(payload[0]);
            const size_t pfx_len = strlen(pfx);
            const size_t body_len = payload_len - 1U;
            const size_t pcopy = pfx_len < (max_len - 1) ? pfx_len : (max_len - 1);
            if (pcopy > 0) memcpy(out_text, pfx, pcopy);
            const size_t avail = (max_len - 1) - pcopy;
            const size_t copy_n = body_len < avail ? body_len : avail;
            if (copy_n > 0) memcpy(out_text + pcopy, payload + 1U, copy_n);
            out_text[pcopy + copy_n] = '\0';
            return (pcopy + copy_n) > pfx_len;
        } else if (tnf == 0x02 && payload_len > 0) {
            const size_t copy_n = payload_len < (max_len - 1) ? payload_len : (max_len - 1);
            memcpy(out_text, payload, copy_n);
            out_text[copy_n] = '\0';
            return copy_n > 0;
        }
        return false;
    }
    return false;
}

bool note4_nfc_poll_incoming_ndef(char *out_text, size_t max_len)
{
    if (!s_nfc_ready || !s_nfc_powered || !s_nfc_dev || !out_text || max_len < 8) {
        return false;
    }

    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    /* GPIO7 FD is active LOW while an RF reader/phone field is coupled to the antenna */
    const bool field_now = (gpio_get_level(NOTE4_PIN_NFC_FD) == 0);
    if (field_now) {
        s_field_was_present = true;
        s_field_released_ms = 0;
        return false; /* Wait until phone finishes writing & leaves RF field */
    }
    if (!s_field_was_present) {
        return false;
    }
    if (s_field_released_ms == 0) {
        s_field_released_ms = now_ms;
        return false;
    }
    if ((now_ms - s_field_released_ms) < 220) {
        return false;
    }
    s_field_was_present = false;
    s_field_released_ms = 0;

    /* Read NT3H user memory blocks 1..12 (192 bytes) over I2C */
    uint8_t user_mem[192];
    memset(user_mem, 0, sizeof(user_mem));
    esp_err_t err = ESP_OK;

    note4_board_i2c_lock();
    for (uint8_t blk = 0; blk < 12 && err == ESP_OK; ++blk) {
        const uint8_t reg = (uint8_t)(1U + blk);
        err = i2c_master_transmit_receive(s_nfc_dev, &reg, 1, user_mem + blk * 16, 16, 40);
    }
    note4_board_i2c_unlock();

    if (err != ESP_OK) {
        return false;
    }

    if (!decode_ndef_from_user_mem(user_mem, sizeof(user_mem), out_text, max_len)) {
        return false;
    }

    /* Ignore our own portal URL or an unchanged payload already beamed */
    if ((s_last_url[0] != '\0' && strcmp(out_text, s_last_url) == 0) ||
        (s_last_beamed[0] != '\0' && strcmp(out_text, s_last_beamed) == 0)) {
        return false;
    }

    snprintf(s_last_beamed, sizeof(s_last_beamed), "%s", out_text);
    ESP_LOGI(TAG, "Received NFC NDEF beam (%u bytes)", (unsigned)strlen(out_text));
    return true;
}
