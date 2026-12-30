/*
 * SSD2683 4.2" 400x300 Monochrome E-Paper Driver for ZecTrix NOTE4 (PCB 1.0)
 *
 * Command sequences, OTP temperature compensation, calibrated vendor 4-gray
 * external LUT loading, 2bpp expansion, and partial transition framing derived
 * from Zectrix Lab's MIT-licensed reference driver
 * (https://github.com/itopinion/zectrix-note4-epd-demo).
 */
#include "note4_epd_ssd2683.h"
#include "note4_waveform_c.h"

#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_rom_gpio.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#if CONFIG_PM_ENABLE
#include "esp_pm.h"
#endif

static const char *TAG = "note4_epd";

#define EPD_MAX_XFER_BYTES      1024
#define EPD_BUSY_TIMEOUT_MS     4500
#define EPD_EXT_BUSY_TIMEOUT_MS 5000
#define EPD_LINE_2BPP_BYTES     (NOTE4_EPD_WIDTH / 4) /* 100 bytes per 400px row */
#define EPD_LUT_TABLE_COUNT     6
#define EPD_LUT_TABLE_BYTES     88
#define EPD_ANALOG_CFG_BYTES    7
#define EPD_WAVEFORM_TOTAL      (EPD_ANALOG_CFG_BYTES + EPD_LUT_TABLE_COUNT * EPD_LUT_TABLE_BYTES)

struct note4_epd_s {
    spi_device_handle_t spi;
    SemaphoreHandle_t lock;
#if CONFIG_PM_ENABLE
    esp_pm_lock_handle_t pm_lock;
    bool pm_held;
#endif
    uint8_t *shadow;      /* 15,000-byte committed 1bpp frame (1=white, 0=black) */
    uint8_t *dma_buf;     /* 1,024-byte internal DMA transfer buffer */
    volatile bool powered;
    bool internal_power_on;
    bool has_base_frame;
    bool pending_clean;
    int partial_since_full;
    volatile uint32_t refresh_count;
    gpio_io_config_t spi_saved[2];
    bool spi_parked;
};

static void epd_spi_park(note4_epd_handle_t h, bool park)
{
    static const gpio_num_t kSpiPins[2] = { NOTE4_EPD_PIN_SCLK, NOTE4_EPD_PIN_MOSI };
    if (!h || park == h->spi_parked) {
        return;
    }
    for (int i = 0; i < 2; ++i) {
        const gpio_num_t pin = kSpiPins[i];
        if (park) {
            gpio_get_io_config(pin, &h->spi_saved[i]);
            gpio_set_level(pin, 0);
            gpio_set_direction(pin, GPIO_MODE_OUTPUT);
            gpio_set_pull_mode(pin, GPIO_FLOATING);
        } else {
            const gpio_io_config_t *io = &h->spi_saved[i];
            gpio_set_pull_mode(pin, io->pu && io->pd ? GPIO_PULLUP_PULLDOWN
                                    : io->pu         ? GPIO_PULLUP_ONLY
                                    : io->pd         ? GPIO_PULLDOWN_ONLY
                                                     : GPIO_FLOATING);
            gpio_set_direction(pin, io->ie ? GPIO_MODE_INPUT_OUTPUT : GPIO_MODE_OUTPUT);
            esp_rom_gpio_connect_out_signal(pin, io->sig_out, false, false);
        }
    }
    h->spi_parked = park;
}

static void pin_hold_level(gpio_num_t pin, int level)
{
    gpio_hold_dis(pin);
    gpio_set_level(pin, level);
    gpio_hold_en(pin);
}

static void epd_pm_hold(note4_epd_handle_t h, bool hold)
{
#if CONFIG_PM_ENABLE
    if (!h->pm_lock || hold == h->pm_held) {
        return;
    }
    if (hold) {
        if (esp_pm_lock_acquire(h->pm_lock) == ESP_OK) {
            h->pm_held = true;
        }
    } else {
        if (esp_pm_lock_release(h->pm_lock) == ESP_OK) {
            h->pm_held = false;
        }
    }
#else
    (void)h;
    (void)hold;
#endif
}

static esp_err_t wait_busy(uint32_t timeout_ms)
{
    /* SSD2683 BUSY on NOTE4 is active LOW (0 = busy, 1 = ready). */
    const int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000LL;
    while (gpio_get_level(NOTE4_EPD_PIN_BUSY) == 0) {
        if (esp_timer_get_time() >= deadline) {
            ESP_LOGE(TAG, "SSD2683 BUSY timeout after %u ms", (unsigned)timeout_ms);
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    return ESP_OK;
}

static esp_err_t spi_send_chunk(note4_epd_handle_t h, int dc_level,
                                const uint8_t *data, size_t len)
{
    size_t offset = 0;
    while (offset < len) {
        const size_t chunk = (len - offset > EPD_MAX_XFER_BYTES)
                                 ? EPD_MAX_XFER_BYTES
                                 : (len - offset);
        memcpy(h->dma_buf, data + offset, chunk);

        spi_transaction_t t;
        memset(&t, 0, sizeof(t));
        t.length = chunk * 8;
        t.tx_buffer = h->dma_buf;

        gpio_set_level(NOTE4_EPD_PIN_DC, dc_level);
        gpio_set_level(NOTE4_EPD_PIN_CS, 0);
        esp_err_t err = spi_device_polling_transmit(h->spi, &t);
        gpio_set_level(NOTE4_EPD_PIN_CS, 1);
        if (err != ESP_OK) {
            return err;
        }
        offset += chunk;
    }
    return ESP_OK;
}

static esp_err_t send_cmd(note4_epd_handle_t h, uint8_t cmd)
{
    return spi_send_chunk(h, 0, &cmd, 1);
}

static esp_err_t send_data(note4_epd_handle_t h, const uint8_t *data, size_t len)
{
    if (len == 0) {
        return ESP_OK;
    }
    return spi_send_chunk(h, 1, data, len);
}

static esp_err_t send_cmd_data(note4_epd_handle_t h, uint8_t cmd,
                               const uint8_t *data, size_t len)
{
    ESP_RETURN_ON_ERROR(send_cmd(h, cmd), TAG, "cmd 0x%02X", cmd);
    return send_data(h, data, len);
}

static esp_err_t send_cmd_u8(note4_epd_handle_t h, uint8_t cmd, uint8_t val)
{
    return send_cmd_data(h, cmd, &val, 1);
}

static esp_err_t hardware_reset(void)
{
    gpio_set_level(NOTE4_EPD_PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(NOTE4_EPD_PIN_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(NOTE4_EPD_PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    return wait_busy(EPD_BUSY_TIMEOUT_MS);
}

static esp_err_t select_otp(note4_epd_handle_t h)
{
    static const uint8_t psr[] = { 0x2F, 0x0E };
    ESP_RETURN_ON_ERROR(send_cmd_data(h, 0x00, psr, sizeof(psr)), TAG, "PSR 0x00");
    ESP_RETURN_ON_ERROR(send_cmd_u8(h, 0xE9, 0x01), TAG, "0xE9");
    return wait_busy(EPD_BUSY_TIMEOUT_MS);
}

static esp_err_t prepare_otp_refresh(note4_epd_handle_t h)
{
    /* SSD2683 requires a fresh hardware reset + PSR setup after 0x02 power-off. */
    ESP_RETURN_ON_ERROR(hardware_reset(), TAG, "hw reset");
    return select_otp(h);
}

static uint8_t encode_otp_temperature(int temp_c)
{
    if (temp_c <= 5)  return 232;
    if (temp_c <= 10) return 235;
    if (temp_c <= 20) return 238;
    if (temp_c <= 30) return 241;
    return 244;
}

static esp_err_t set_temperature_for_otp(note4_epd_handle_t h)
{
    ESP_RETURN_ON_ERROR(send_cmd(h, 0x40), TAG, "temp sense 0x40");
    ESP_RETURN_ON_ERROR(wait_busy(EPD_BUSY_TIMEOUT_MS), TAG, "temp busy");
    /* 4-wire TX-only SPI uses calibrated room-temperature OTP bucket (25 C -> 241). */
    const uint8_t encoded = encode_otp_temperature(25);
    ESP_RETURN_ON_ERROR(send_cmd_u8(h, 0xE0, 0x02), TAG, "0xE0");
    ESP_RETURN_ON_ERROR(send_cmd_u8(h, 0xE6, encoded), TAG, "0xE6");
    ESP_RETURN_ON_ERROR(send_cmd(h, 0xA5), TAG, "0xA5");
    ESP_RETURN_ON_ERROR(wait_busy(EPD_BUSY_TIMEOUT_MS), TAG, "0xA5 busy");
    vTaskDelay(pdMS_TO_TICKS(10));
    return ESP_OK;
}

static esp_err_t trigger_panel_refresh(note4_epd_handle_t h)
{
    ESP_RETURN_ON_ERROR(send_cmd(h, 0x04), TAG, "PON 0x04");
    ESP_RETURN_ON_ERROR(wait_busy(EPD_BUSY_TIMEOUT_MS), TAG, "PON busy");
    h->internal_power_on = true;

    ESP_RETURN_ON_ERROR(send_cmd_u8(h, 0x12, 0x00), TAG, "DRF 0x12");
    ESP_RETURN_ON_ERROR(wait_busy(EPD_BUSY_TIMEOUT_MS), TAG, "DRF busy");

    ESP_RETURN_ON_ERROR(send_cmd_u8(h, 0x02, 0x00), TAG, "POF 0x02");
    ESP_RETURN_ON_ERROR(wait_busy(EPD_BUSY_TIMEOUT_MS), TAG, "POF busy");
    h->internal_power_on = false;
    return ESP_OK;
}

static esp_err_t power_on_locked(note4_epd_handle_t h)
{
    if (h->powered) {
        return ESP_OK;
    }
    epd_pm_hold(h, true);
    epd_spi_park(h, false);
    gpio_pullup_en(NOTE4_EPD_PIN_BUSY);
    pin_hold_level(NOTE4_EPD_PIN_POWER, 1);
    gpio_set_level(NOTE4_EPD_PIN_CS, 1);
    gpio_set_level(NOTE4_EPD_PIN_DC, 1);
    gpio_set_level(NOTE4_EPD_PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(12));
    h->powered = true;
    return ESP_OK;
}

static esp_err_t power_off_locked(note4_epd_handle_t h)
{
    if (!h->powered) {
        epd_pm_hold(h, false);
        return ESP_OK;
    }
    if (h->internal_power_on) {
        (void)send_cmd_u8(h, 0x02, 0x00);
        (void)wait_busy(EPD_BUSY_TIMEOUT_MS);
        h->internal_power_on = false;
    }
    gpio_set_level(NOTE4_EPD_PIN_RST, 0);
    gpio_set_level(NOTE4_EPD_PIN_CS, 0);
    gpio_set_level(NOTE4_EPD_PIN_DC, 0);
    /* Disable GPIO8 internal pull-up while GPIO6 is cut so zero current
     * back-feeds through SSD2683's BUSY ESD diode into unpowered VDD. */
    /* Park SCLK (GPIO12) & MOSI (GPIO13) strictly LOW and disable BUSY (GPIO8) pull-up
     * while GPIO6 VDD rail is cut so zero microamps back-feed through SSD2683 ESD diodes. */
    epd_spi_park(h, true);
    gpio_pullup_dis(NOTE4_EPD_PIN_BUSY);
    gpio_pulldown_dis(NOTE4_EPD_PIN_BUSY);
    pin_hold_level(NOTE4_EPD_PIN_POWER, 0);
    h->powered = false;
    epd_pm_hold(h, false);
    return ESP_OK;
}

static esp_err_t refresh_full_white_otp_locked(note4_epd_handle_t h)
{
    ESP_RETURN_ON_ERROR(power_on_locked(h), TAG, "power on white");
    ESP_RETURN_ON_ERROR(prepare_otp_refresh(h), TAG, "prepare otp white");
    ESP_RETURN_ON_ERROR(set_temperature_for_otp(h), TAG, "set temp white");
    ESP_RETURN_ON_ERROR(send_cmd(h, 0x10), TAG, "DTM 0x10 white");

    uint8_t white_row[EPD_LINE_2BPP_BYTES];
    memset(white_row, 0x55, sizeof(white_row)); /* 1bpp bit=1 -> 2bpp code 01 across 4 pixels */
    for (int y = 0; y < NOTE4_EPD_HEIGHT; ++y) {
        ESP_RETURN_ON_ERROR(send_data(h, white_row, sizeof(white_row)), TAG, "white row %d", y);
    }
    ESP_RETURN_ON_ERROR(trigger_panel_refresh(h), TAG, "trigger white");
    memset(h->shadow, 0xFF, NOTE4_EPD_1BPP_BYTES);
    h->has_base_frame = true;
    h->partial_since_full = 0;
    h->pending_clean = false;
    h->refresh_count++;
    return ESP_OK;
}

static esp_err_t refresh_full_locked(note4_epd_handle_t h, const uint8_t *fb)
{
    ESP_RETURN_ON_ERROR(power_on_locked(h), TAG, "power on");
    ESP_RETURN_ON_ERROR(prepare_otp_refresh(h), TAG, "prepare otp");
    ESP_RETURN_ON_ERROR(set_temperature_for_otp(h), TAG, "set temp");

    ESP_RETURN_ON_ERROR(send_cmd(h, 0x10), TAG, "DTM 0x10");

    uint8_t row_2bpp[EPD_LINE_2BPP_BYTES];
    const int src_stride = NOTE4_EPD_WIDTH / 8; /* 50 bytes */

    for (int y = 0; y < NOTE4_EPD_HEIGHT; ++y) {
        const uint8_t *src_row = fb + y * src_stride;
        for (int b = 0; b < src_stride; ++b) {
            const uint8_t in_byte = src_row[b];
            uint8_t first = 0;
            uint8_t second = 0;
            /* Expand 8 1bpp pixels (MSB first, 1=white, 0=black) into two 2bpp bytes. */
            for (int bit = 0; bit < 4; ++bit) {
                const uint8_t p0 = (in_byte >> (7 - bit)) & 1U;
                const uint8_t p1 = (in_byte >> (3 - bit)) & 1U;
                first  |= (uint8_t)(p0 << (6 - bit * 2));
                second |= (uint8_t)(p1 << (6 - bit * 2));
            }
            row_2bpp[b * 2]     = first;
            row_2bpp[b * 2 + 1] = second;
        }
        ESP_RETURN_ON_ERROR(send_data(h, row_2bpp, sizeof(row_2bpp)), TAG, "full row %d", y);
    }

    ESP_RETURN_ON_ERROR(trigger_panel_refresh(h), TAG, "trigger full");
    memcpy(h->shadow, fb, NOTE4_EPD_1BPP_BYTES);
    h->has_base_frame = true;
    h->partial_since_full = 0;
    h->pending_clean = false;
    h->refresh_count++;
    return ESP_OK;
}

static esp_err_t init_external_waveform_locked(note4_epd_handle_t h,
                                               const uint8_t *wf,
                                               size_t wf_len)
{
    ESP_RETURN_ON_FALSE(wf && wf_len == EPD_WAVEFORM_TOTAL,
                        ESP_ERR_INVALID_SIZE, TAG, "bad waveform size");

    ESP_RETURN_ON_ERROR(hardware_reset(), TAG, "gray4 reset");

    /* Exact SSD2683 external waveform sequence from Zectrix Lab's zectrix_epd.cc:
     * R00H PSR = {0x2F, 0x8E} (REG=1 external LUT), R01H PWR = {0x07, wf[0..4]},
     * R30H PLL = wf[6], R82H VCOM = wf[5], R06H BTST, RE7H, R50H CDI = 0x37,
     * R61H TRES = 400x300, R62H, R65H, RE9H = 0x01, wait_busy, then full 535-byte R20H. */
    static const uint8_t psr[] = { 0x2F, 0x8E };
    const uint8_t pwr[] = { 0x07, wf[0], wf[1], wf[2], wf[3], wf[4] };
    static const uint8_t booster[] = { 0x0F, 0x8B, 0x9C, 0xAA };
    static const uint8_t tres[] = {
        (uint8_t)(NOTE4_EPD_WIDTH >> 8),  (uint8_t)(NOTE4_EPD_WIDTH & 0xFF),
        (uint8_t)(NOTE4_EPD_HEIGHT >> 8), (uint8_t)(NOTE4_EPD_HEIGHT & 0xFF),
    };
    static const uint8_t r62[] = { 0x64, 0x53 };
    static const uint8_t r65[] = { 0x00, 0x00, 0x00, 0x00 };

    ESP_RETURN_ON_ERROR(send_cmd_data(h, 0x00, psr, sizeof(psr)), TAG, "gray4 PSR 0x00");
    ESP_RETURN_ON_ERROR(send_cmd_data(h, 0x01, pwr, sizeof(pwr)), TAG, "gray4 PWR 0x01");
    ESP_RETURN_ON_ERROR(send_cmd_u8(h, 0x30, wf[6]), TAG, "gray4 PLL 0x30");
    ESP_RETURN_ON_ERROR(send_cmd_u8(h, 0x82, wf[5]), TAG, "gray4 VCOM 0x82");
    ESP_RETURN_ON_ERROR(send_cmd_data(h, 0x06, booster, sizeof(booster)), TAG, "gray4 BTST 0x06");
    ESP_RETURN_ON_ERROR(send_cmd_u8(h, 0xE7, 0x98), TAG, "gray4 0xE7");
    ESP_RETURN_ON_ERROR(send_cmd_u8(h, 0x50, 0x37), TAG, "gray4 CDI 0x50");
    ESP_RETURN_ON_ERROR(send_cmd_data(h, 0x61, tres, sizeof(tres)), TAG, "gray4 TRES 0x61");
    ESP_RETURN_ON_ERROR(send_cmd_data(h, 0x62, r62, sizeof(r62)), TAG, "gray4 0x62");
    ESP_RETURN_ON_ERROR(send_cmd_data(h, 0x65, r65, sizeof(r65)), TAG, "gray4 0x65");
    ESP_RETURN_ON_ERROR(send_cmd_u8(h, 0xE9, 0x01), TAG, "gray4 0xE9");
    ESP_RETURN_ON_ERROR(wait_busy(EPD_BUSY_TIMEOUT_MS), TAG, "gray4 cfg busy");

    /* SSD2683 loads the entire 535-byte waveform stream into command 0x20. */
    ESP_RETURN_ON_ERROR(send_cmd_data(h, 0x20, wf, wf_len), TAG, "gray4 LUT 0x20");
    return ESP_OK;
}

static esp_err_t trigger_external_refresh_locked(note4_epd_handle_t h)
{
    ESP_RETURN_ON_ERROR(send_cmd(h, 0x04), TAG, "gray4 PON 0x04");
    ESP_RETURN_ON_ERROR(wait_busy(EPD_BUSY_TIMEOUT_MS), TAG, "gray4 PON busy");
    h->internal_power_on = true;
    vTaskDelay(pdMS_TO_TICKS(10));

    ESP_RETURN_ON_ERROR(send_cmd_u8(h, 0x12, 0x00), TAG, "gray4 DRF 0x12");
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_RETURN_ON_ERROR(wait_busy(EPD_EXT_BUSY_TIMEOUT_MS), TAG, "gray4 DRF busy");

    ESP_RETURN_ON_ERROR(send_cmd_u8(h, 0x02, 0x00), TAG, "gray4 POF 0x02");
    ESP_RETURN_ON_ERROR(wait_busy(EPD_BUSY_TIMEOUT_MS), TAG, "gray4 POF busy");
    h->internal_power_on = false;
    return ESP_OK;
}

static void sync_1bpp_shadow_from_2bpp(uint8_t *shadow_1bpp, const uint8_t *fb_2bpp)
{
    for (size_t i = 0; i < NOTE4_EPD_1BPP_BYTES; ++i) {
        const uint8_t b0 = fb_2bpp[i * 2];
        const uint8_t b1 = fb_2bpp[i * 2 + 1];
        uint8_t out = 0;
        if (((b0 >> 6) & 3U) >= 2U) out |= 0x80U;
        if (((b0 >> 4) & 3U) >= 2U) out |= 0x40U;
        if (((b0 >> 2) & 3U) >= 2U) out |= 0x20U;
        if (( b0       & 3U) >= 2U) out |= 0x10U;
        if (((b1 >> 6) & 3U) >= 2U) out |= 0x08U;
        if (((b1 >> 4) & 3U) >= 2U) out |= 0x04U;
        if (((b1 >> 2) & 3U) >= 2U) out |= 0x02U;
        if (( b1       & 3U) >= 2U) out |= 0x01U;
        shadow_1bpp[i] = out;
    }
}

static esp_err_t refresh_gray4_ex_locked(note4_epd_handle_t h,
                                         const uint8_t *fb_2bpp,
                                         bool pre_clear_white,
                                         bool keep_shadow_base)
{
    size_t wf_len = 0;
    /* UI typography mode uses our perceptually spaced 4-gray LUT (0.000 / 0.394 /
     * 0.789 / 1.000-hold) over a clean OTP-white base so anti-aliased light/mid
     * gray fringes never collapse to solid black or ghost over prior 1-bpp ink,
     * while code 11 holds white paper steady with zero second background flash! */
    const uint8_t *wf = keep_shadow_base
                            ? note4_ssd2683_ui_gray4_waveform(&wf_len)
                            : note4_ssd2683_vendor_gray4_waveform(&wf_len);
    const bool need_white_base = pre_clear_white || keep_shadow_base;

    if (need_white_base) {
        ESP_RETURN_ON_ERROR(refresh_full_white_otp_locked(h), TAG, "gray4 white base");
    } else {
        ESP_RETURN_ON_ERROR(power_on_locked(h), TAG, "gray4 power on");
    }

    esp_err_t err = init_external_waveform_locked(h, wf, wf_len);
    if (err == ESP_OK) {
        err = send_cmd(h, 0x10);
    }
    if (err == ESP_OK) {
        err = wait_busy(EPD_BUSY_TIMEOUT_MS);
    }
    if (err == ESP_OK) {
        err = send_data(h, fb_2bpp, NOTE4_EPD_2BPP_BYTES);
    }
    if (err == ESP_OK) {
        err = trigger_external_refresh_locked(h);
    }
    if (h->internal_power_on) {
        (void)send_cmd_u8(h, 0x02, 0x00);
        (void)wait_busy(EPD_BUSY_TIMEOUT_MS);
        h->internal_power_on = false;
    }

    const esp_err_t restore_err = prepare_otp_refresh(h);
    if (err == ESP_OK) {
        err = restore_err;
    }
    if (err == ESP_OK && keep_shadow_base) {
        sync_1bpp_shadow_from_2bpp(h->shadow, fb_2bpp);
        h->has_base_frame = true;
    } else {
        h->has_base_frame = false;
    }
    h->partial_since_full = 0;
    h->pending_clean = false;
    if (err == ESP_OK) {
        h->refresh_count++;
    }
    return err;
}

static esp_err_t set_partial_window(note4_epd_handle_t h,
                                    int x0, int y0, int x1, int y1)
{
    const uint8_t win[9] = {
        (uint8_t)((x0 >> 8) & 0xFF),
        (uint8_t)(x0 & 0xFF),
        (uint8_t)((x1 >> 8) & 0xFF),
        (uint8_t)(x1 & 0xFF),
        (uint8_t)((y0 >> 8) & 0xFF),
        (uint8_t)(y0 & 0xFF),
        (uint8_t)((y1 >> 8) & 0xFF),
        (uint8_t)(y1 & 0xFF),
        0x01,
    };
    return send_cmd_data(h, 0x83, win, sizeof(win));
}

static esp_err_t refresh_region_locked(note4_epd_handle_t h,
                                       const note4_epd_rect_t *rect,
                                       const uint8_t *fb)
{
    if (!h->has_base_frame) {
        return refresh_full_locked(h, fb);
    }

    int x0 = rect->x < 0 ? 0 : rect->x;
    int y0 = rect->y < 0 ? 0 : rect->y;
    int x1_excl = rect->x + rect->width;
    int y1_excl = rect->y + rect->height;
    if (x1_excl > NOTE4_EPD_WIDTH)  x1_excl = NOTE4_EPD_WIDTH;
    if (y1_excl > NOTE4_EPD_HEIGHT) y1_excl = NOTE4_EPD_HEIGHT;
    if (x0 >= x1_excl || y0 >= y1_excl) {
        return ESP_OK;
    }

    x0 &= ~7;
    x1_excl = (x1_excl + 7) & ~7;
    if (x1_excl > NOTE4_EPD_WIDTH) {
        x1_excl = NOTE4_EPD_WIDTH;
    }

    const int win_w = x1_excl - x0;
    const int x1_incl = x1_excl - 1;
    const int y1_incl = y1_excl - 1;

    ESP_RETURN_ON_ERROR(power_on_locked(h), TAG, "power on");
    ESP_RETURN_ON_ERROR(prepare_otp_refresh(h), TAG, "prepare partial");
    ESP_RETURN_ON_ERROR(send_cmd_u8(h, 0x50, 0x77), TAG, "CDI 0x50");
    ESP_RETURN_ON_ERROR(send_cmd_u8(h, 0xE0, 0x00), TAG, "0xE0 0");
    ESP_RETURN_ON_ERROR(send_cmd(h, 0xA5), TAG, "0xA5");
    ESP_RETURN_ON_ERROR(wait_busy(EPD_BUSY_TIMEOUT_MS), TAG, "0xA5 partial busy");
    vTaskDelay(pdMS_TO_TICKS(10));

    ESP_RETURN_ON_ERROR(set_partial_window(h, x0, y0, x1_incl, y1_incl), TAG, "win 0x83");
    ESP_RETURN_ON_ERROR(send_cmd(h, 0x10), TAG, "partial 0x10");
    ESP_RETURN_ON_ERROR(wait_busy(EPD_BUSY_TIMEOUT_MS), TAG, "partial 0x10 busy");

    uint8_t row_2bpp[EPD_LINE_2BPP_BYTES];
    const int src_stride = NOTE4_EPD_WIDTH / 8;
    const int byte_start = x0 / 8;
    const int byte_count = win_w / 8;

    for (int y = y0; y <= y1_incl; ++y) {
        const uint8_t *old_row = h->shadow + y * src_stride + byte_start;
        const uint8_t *new_row = fb + y * src_stride + byte_start;
        for (int b = 0; b < byte_count; ++b) {
            const uint8_t old_b = old_row[b];
            const uint8_t new_b = new_row[b];
            uint8_t first = 0;
            uint8_t second = 0;
            for (int bit = 0; bit < 4; ++bit) {
                const uint8_t old0 = (old_b >> (7 - bit)) & 1U;
                const uint8_t new0 = (new_b >> (7 - bit)) & 1U;
                const uint8_t code0 = (uint8_t)((old0 << 1) | new0);

                const uint8_t old1 = (old_b >> (3 - bit)) & 1U;
                const uint8_t new1 = (new_b >> (3 - bit)) & 1U;
                const uint8_t code1 = (uint8_t)((old1 << 1) | new1);

                first  |= (uint8_t)(code0 << (6 - bit * 2));
                second |= (uint8_t)(code1 << (6 - bit * 2));
            }
            row_2bpp[b * 2]     = first;
            row_2bpp[b * 2 + 1] = second;
        }
        ESP_RETURN_ON_ERROR(send_data(h, row_2bpp, (size_t)(byte_count * 2)),
                            TAG, "partial row %d", y);
    }

    ESP_RETURN_ON_ERROR(trigger_panel_refresh(h), TAG, "trigger partial");

    for (int y = y0; y <= y1_incl; ++y) {
        memcpy(h->shadow + y * src_stride + byte_start,
               fb + y * src_stride + byte_start,
               (size_t)byte_count);
    }
    /* Micro status-bar updates (e.g. battery % or Wi-Fi icon) must not inflate
     * partial_since_full and trigger spontaneous full-screen anti-ghosting cleans. */
    if ((y1_incl - y0 + 1) > 32 || win_w > 176) {
        h->partial_since_full++;
    }
    h->refresh_count++;
    return ESP_OK;
}

esp_err_t note4_epd_init(note4_epd_handle_t *out_handle)
{
    ESP_RETURN_ON_FALSE(out_handle != NULL, ESP_ERR_INVALID_ARG, TAG, "null out_handle");

    note4_epd_handle_t h = (note4_epd_handle_t)calloc(1, sizeof(*h));
    ESP_RETURN_ON_FALSE(h != NULL, ESP_ERR_NO_MEM, TAG, "alloc handle");

    h->lock = xSemaphoreCreateMutex();
    h->shadow = (uint8_t *)heap_caps_malloc(NOTE4_EPD_1BPP_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!h->shadow) {
        h->shadow = (uint8_t *)heap_caps_malloc(NOTE4_EPD_1BPP_BYTES, MALLOC_CAP_8BIT);
    }
    h->dma_buf = (uint8_t *)heap_caps_malloc(EPD_MAX_XFER_BYTES,
                                             MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!h->lock || !h->shadow || !h->dma_buf) {
        if (h->lock) vSemaphoreDelete(h->lock);
        free(h->shadow);
        free(h->dma_buf);
        free(h);
        return ESP_ERR_NO_MEM;
    }
    memset(h->shadow, 0xFF, NOTE4_EPD_1BPP_BYTES);

#if CONFIG_PM_ENABLE
    (void)esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "note4_epd", &h->pm_lock);
#endif

    const gpio_config_t out_cfg = {
        .pin_bit_mask = (1ULL << NOTE4_EPD_PIN_POWER) |
                        (1ULL << NOTE4_EPD_PIN_RST)   |
                        (1ULL << NOTE4_EPD_PIN_DC)    |
                        (1ULL << NOTE4_EPD_PIN_CS),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&out_cfg), TAG, "epd out gpio");

    const gpio_config_t busy_cfg = {
        .pin_bit_mask = (1ULL << NOTE4_EPD_PIN_BUSY),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&busy_cfg), TAG, "epd busy gpio");

    gpio_set_level(NOTE4_EPD_PIN_CS, 1);
    gpio_set_level(NOTE4_EPD_PIN_DC, 1);
    gpio_set_level(NOTE4_EPD_PIN_RST, 1);

    const spi_bus_config_t bus_cfg = {
        .mosi_io_num = NOTE4_EPD_PIN_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = NOTE4_EPD_PIN_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = EPD_MAX_XFER_BYTES,
    };
    esp_err_t err = spi_bus_initialize(NOTE4_EPD_SPI_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }

    const spi_device_interface_config_t dev_cfg = {
        .clock_speed_hz = NOTE4_EPD_SPI_HZ,
        .mode = 0,
        .spics_io_num = -1,
        .queue_size = 1,
    };
    ESP_RETURN_ON_ERROR(spi_bus_add_device(NOTE4_EPD_SPI_HOST, &dev_cfg, &h->spi),
                        TAG, "spi add device");

    ESP_RETURN_ON_ERROR(power_on_locked(h), TAG, "initial power on");
    err = prepare_otp_refresh(h);
    (void)power_off_locked(h);
    if (err != ESP_OK) {
        return err;
    }
    *out_handle = h;
    ESP_LOGI(TAG, "SSD2683 400x300 e-paper (1bpp OTP + 4-gray vendor LUT) ready on SPI3");
    return ESP_OK;
}

esp_err_t note4_epd_power_on(note4_epd_handle_t handle)
{
    ESP_RETURN_ON_FALSE(handle != NULL, ESP_ERR_INVALID_ARG, TAG, "null handle");
    xSemaphoreTake(handle->lock, portMAX_DELAY);
    esp_err_t err = power_on_locked(handle);
    xSemaphoreGive(handle->lock);
    return err;
}

esp_err_t note4_epd_power_off(note4_epd_handle_t handle)
{
    ESP_RETURN_ON_FALSE(handle != NULL, ESP_ERR_INVALID_ARG, TAG, "null handle");
    xSemaphoreTake(handle->lock, portMAX_DELAY);
    esp_err_t err = power_off_locked(handle);
    xSemaphoreGive(handle->lock);
    return err;
}

bool note4_epd_is_powered(note4_epd_handle_t handle)
{
    return handle ? handle->powered : false;
}

esp_err_t note4_epd_refresh_full_1bpp(note4_epd_handle_t handle,
                                      const uint8_t *physical_fb,
                                      size_t fb_size)
{
    ESP_RETURN_ON_FALSE(handle && physical_fb && fb_size == NOTE4_EPD_1BPP_BYTES,
                        ESP_ERR_INVALID_ARG, TAG, "invalid full refresh args");
    xSemaphoreTake(handle->lock, portMAX_DELAY);
    esp_err_t err = refresh_full_locked(handle, physical_fb);
    xSemaphoreGive(handle->lock);
    return err;
}

esp_err_t note4_epd_refresh_gray4_2bpp(note4_epd_handle_t handle,
                                       const uint8_t *physical_2bpp,
                                       size_t fb_2bpp_size)
{
    ESP_RETURN_ON_FALSE(handle && physical_2bpp && fb_2bpp_size == NOTE4_EPD_2BPP_BYTES,
                        ESP_ERR_INVALID_ARG, TAG, "invalid gray4 refresh args");
    xSemaphoreTake(handle->lock, portMAX_DELAY);
    esp_err_t err = refresh_gray4_ex_locked(handle, physical_2bpp, true, false);
    xSemaphoreGive(handle->lock);
    return err;
}

esp_err_t note4_epd_refresh_gray4_ui_2bpp(note4_epd_handle_t handle,
                                          const uint8_t *physical_2bpp,
                                          size_t fb_2bpp_size,
                                          bool pre_clear_white)
{
    ESP_RETURN_ON_FALSE(handle && physical_2bpp && fb_2bpp_size == NOTE4_EPD_2BPP_BYTES,
                        ESP_ERR_INVALID_ARG, TAG, "invalid gray4 ui refresh args");
    xSemaphoreTake(handle->lock, portMAX_DELAY);
    esp_err_t err = refresh_gray4_ex_locked(handle, physical_2bpp, pre_clear_white, true);
    xSemaphoreGive(handle->lock);
    return err;
}

esp_err_t note4_epd_refresh_region_from_fb(note4_epd_handle_t handle,
                                           const note4_epd_rect_t *dirty_rect,
                                           const uint8_t *physical_fb,
                                           size_t fb_size)
{
    ESP_RETURN_ON_FALSE(handle && dirty_rect && physical_fb &&
                        fb_size == NOTE4_EPD_1BPP_BYTES,
                        ESP_ERR_INVALID_ARG, TAG, "invalid partial args");
    xSemaphoreTake(handle->lock, portMAX_DELAY);
    esp_err_t err = refresh_region_locked(handle, dirty_rect, physical_fb);
    xSemaphoreGive(handle->lock);
    return err;
}

esp_err_t note4_epd_refresh_smart_1bpp_ex(note4_epd_handle_t handle,
                                          const uint8_t *physical_fb,
                                          size_t fb_size,
                                          bool force_full,
                                          bool allow_auto_full,
                                          int partial_limit,
                                          bool *out_refreshed)
{
    if (out_refreshed) {
        *out_refreshed = false;
    }
    ESP_RETURN_ON_FALSE(handle && physical_fb && fb_size == NOTE4_EPD_1BPP_BYTES,
                        ESP_ERR_INVALID_ARG, TAG, "invalid smart refresh args");

    xSemaphoreTake(handle->lock, portMAX_DELAY);

    if (force_full || !handle->has_base_frame) {
        esp_err_t err = refresh_full_locked(handle, physical_fb);
        if (err == ESP_OK && out_refreshed) *out_refreshed = true;
        xSemaphoreGive(handle->lock);
        return err;
    }

    const int stride = NOTE4_EPD_WIDTH / 8;
    int min_bx = stride, max_bx = -1;
    int min_y = NOTE4_EPD_HEIGHT, max_y = -1;
    size_t changed_bytes = 0;

    /* Track largest clean horizontal band inside dirty Y span so top-bar + bottom-subtitle
     * updates can skip an untouched middle avatar instead of flashing the whole screen! */
    int prev_dirty_y = -1;
    int best_gap_len = 0;
    int best_gap_top_end = -1;
    int best_gap_bot_start = -1;

    for (int y = 0; y < NOTE4_EPD_HEIGHT; ++y) {
        const uint8_t *s_row = handle->shadow + y * stride;
        const uint8_t *n_row = physical_fb + y * stride;
        if (memcmp(s_row, n_row, (size_t)stride) == 0) {
            continue;
        }
        if (prev_dirty_y >= 0 && (y - prev_dirty_y - 1) > best_gap_len) {
            best_gap_len = y - prev_dirty_y - 1;
            best_gap_top_end = prev_dirty_y;
            best_gap_bot_start = y;
        }
        prev_dirty_y = y;
        if (y < min_y) min_y = y;
        if (y > max_y) max_y = y;

        for (int bx = 0; bx < stride; ++bx) {
            if (s_row[bx] != n_row[bx]) {
                changed_bytes++;
                if (bx < min_bx) min_bx = bx;
                if (bx > max_bx) max_bx = bx;
            }
        }
    }

    if (changed_bytes == 0) {
        /* If no pixels changed, flush a deferred anti-ghosting clean only when allowed */
        if (allow_auto_full && handle->pending_clean) {
            esp_err_t err = refresh_full_locked(handle, physical_fb);
            if (err == ESP_OK && out_refreshed) *out_refreshed = true;
            xSemaphoreGive(handle->lock);
            return err;
        }
        xSemaphoreGive(handle->lock);
        return ESP_OK;
    }

    const int limit = partial_limit > 0 ? partial_limit : 20;
    const int dirty_area_bytes = (max_bx - min_bx + 1) * (max_y - min_y + 1);
    const bool large_change = changed_bytes > (NOTE4_EPD_1BPP_BYTES * 62 / 100) ||
                              (dirty_area_bytes > (NOTE4_EPD_1BPP_BYTES * 78 / 100) && best_gap_len < 96);

    if (handle->partial_since_full >= limit) {
        handle->pending_clean = true;
    }

    esp_err_t err;
    if (allow_auto_full && (handle->pending_clean || large_change)) {
        err = refresh_full_locked(handle, physical_fb);
    } else if (best_gap_len >= 120 &&
               ((best_gap_top_end - min_y + 1) + (max_y - best_gap_bot_start + 1)) <= 110) {
        /* Two compact disjoint bands (e.g. top status bar + bottom transcript) leaving
         * the 120+ px middle avatar untouched -> refresh top & bottom sub-windows cleanly! */
        const note4_epd_rect_t top_r = {
            .x = min_bx * 8,
            .y = min_y,
            .width = (max_bx - min_bx + 1) * 8,
            .height = (best_gap_top_end - min_y + 1),
        };
        const note4_epd_rect_t bot_r = {
            .x = min_bx * 8,
            .y = best_gap_bot_start,
            .width = (max_bx - min_bx + 1) * 8,
            .height = (max_y - best_gap_bot_start + 1),
        };
        err = refresh_region_locked(handle, &top_r, physical_fb);
        if (err == ESP_OK) {
            err = refresh_region_locked(handle, &bot_r, physical_fb);
        }
    } else {
        const note4_epd_rect_t rect = {
            .x = min_bx * 8,
            .y = min_y,
            .width = (max_bx - min_bx + 1) * 8,
            .height = (max_y - min_y + 1),
        };
        err = refresh_region_locked(handle, &rect, physical_fb);
    }

    if (err == ESP_OK && out_refreshed) {
        *out_refreshed = true;
    }
    xSemaphoreGive(handle->lock);
    return err;
}

esp_err_t note4_epd_refresh_smart_1bpp(note4_epd_handle_t handle,
                                       const uint8_t *physical_fb,
                                       size_t fb_size,
                                       bool force_full,
                                       int partial_limit,
                                       bool *out_refreshed)
{
    return note4_epd_refresh_smart_1bpp_ex(handle, physical_fb, fb_size,
                                           force_full, true, partial_limit,
                                           out_refreshed);
}

bool note4_epd_needs_clean(note4_epd_handle_t handle)
{
    return handle ? handle->pending_clean : false;
}

esp_err_t note4_epd_clear_and_power_off(note4_epd_handle_t handle)
{
    ESP_RETURN_ON_FALSE(handle != NULL, ESP_ERR_INVALID_ARG, TAG, "null handle");
    uint8_t *white = (uint8_t *)heap_caps_malloc(NOTE4_EPD_1BPP_BYTES, MALLOC_CAP_8BIT);
    if (!white) {
        return note4_epd_power_off(handle);
    }
    memset(white, 0xFF, NOTE4_EPD_1BPP_BYTES);
    xSemaphoreTake(handle->lock, portMAX_DELAY);
    esp_err_t err = refresh_full_locked(handle, white);
    esp_err_t off_err = power_off_locked(handle);
    xSemaphoreGive(handle->lock);
    free(white);
    return err != ESP_OK ? err : off_err;
}

uint32_t note4_epd_get_refresh_count(note4_epd_handle_t handle)
{
    return handle ? handle->refresh_count : 0;
}

void note4_epd_copy_shadow_as_2bpp(note4_epd_handle_t handle, uint8_t *out_2bpp, size_t cap)
{
    if (!handle || !out_2bpp || cap < NOTE4_EPD_2BPP_BYTES) {
        return;
    }
    xSemaphoreTake(handle->lock, portMAX_DELAY);
    for (size_t i = 0; i < NOTE4_EPD_1BPP_BYTES; ++i) {
        const uint8_t b = handle->shadow[i];
        uint8_t o0 = 0, o1 = 0;
        for (int bit = 0; bit < 4; ++bit) {
            const uint8_t v0 = ((b >> (7 - bit)) & 1U) ? 0x03U : 0x00U;
            const uint8_t v1 = ((b >> (3 - bit)) & 1U) ? 0x03U : 0x00U;
            o0 |= (uint8_t)(v0 << (6 - bit * 2));
            o1 |= (uint8_t)(v1 << (6 - bit * 2));
        }
        out_2bpp[i * 2]     = o0;
        out_2bpp[i * 2 + 1] = o1;
    }
    xSemaphoreGive(handle->lock);
}
