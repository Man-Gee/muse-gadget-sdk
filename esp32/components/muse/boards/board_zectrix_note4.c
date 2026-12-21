/*
 * ZecTrix NOTE4 Devkit (PCB 1.0, Monochrome 4.2" 400x300 SSD2683) Board Port
 * for Meta's Muse Gadget SDK (esp32/).
 *
 * WARNING: Targets ONLY the monochrome ZecTrix NOTE4 Devkit (PCB 1.0).
 * NEVER flash to the four-color NOTE4C.
 *
 * Hardware & Driver Sources:
 * - SSD2683 400x300 1bpp full/partial e-paper, GPIO17 battery power latch,
 *   GPIO4 2x battery ADC curve, GPIO3 active-low green LED, GPIO42 audio rail,
 *   GPIO46 speaker PA, ES8311 I2S0 pins, PCF8563 RTC (0x51), NT3H NFC (0x55),
 *   and GPIO0/39/18 buttons from Zectrix Lab's MIT-licensed reference project
 *   (https://github.com/itopinion/zectrix-note4-epd-demo).
 * - LVGL 9.6 400x300 monochrome flush architecture and duplex I2S0 live audio
 *   DMA integration adapted from Meta's Muse Gadget SDK (Apache-2.0).
 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "driver/rtc_io.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_check.h"
#include "esp_codec_dev_defaults.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "muse_audio.h"
#include "muse_audio_dma.h"
#include "muse_board.h"
#include "muse_mem.h"

#include "note4/note4_canvas_rot.h"
#include "note4/note4_companion.h"
#include "note4/note4_epd_ssd2683.h"
#include "note4/note4_http_server.h"
#include "note4/note4_nfc_nt3h.h"
#include "note4/note4_pins.h"
#include "note4/note4_rtc_pcf8563.h"

#if defined(__has_include)
#if __has_include("note4/note4_sdk_autogen.h")
#include "note4/note4_sdk_autogen.h"
#endif
#endif

#ifndef NOTE4_FILL_MUSE_POWER
#define NOTE4_FILL_MUSE_POWER(out_ptr, pct_v, mv_v, chg_v, usb_v, full_v) \
    do {                                                                   \
        memset((out_ptr), 0, sizeof(*(out_ptr)));                          \
        (out_ptr)->battery = (pct_v);                                      \
        (out_ptr)->battery_mv = (mv_v);                                    \
        (out_ptr)->charging = (chg_v);                                     \
        (out_ptr)->usb = (usb_v);                                          \
        (void)(full_v);                                                    \
    } while (0)
#endif

#ifndef CONFIG_NOTE4_MUSE_COALESCE_MS
#define CONFIG_NOTE4_MUSE_COALESCE_MS 450
#endif

#ifndef CONFIG_NOTE4_PARTIAL_REFRESH_LIMIT
#define CONFIG_NOTE4_PARTIAL_REFRESH_LIMIT 12
#endif

static const char *TAG = "board_note4";

#define LVGL_DRAW_ROWS          30
#define BTN_DEBOUNCE_MS         35
#define BTN_LONG_UP_MS          1200
#define BTN_LONG_OK_MS          1000
#define BTN_MED_DOWN_MS         1100
#define BTN_SHUTDOWN_DOWN_MS    3000

static note4_epd_handle_t s_epd = NULL;
static i2c_master_bus_handle_t s_i2c = NULL;
static SemaphoreHandle_t s_i2c_lock = NULL;

static adc_oneshot_unit_handle_t s_adc = NULL;
static adc_cali_handle_t s_adc_cali = NULL;

static SemaphoreHandle_t s_lv_lock = NULL;
static SemaphoreHandle_t s_fb_lock = NULL;
static SemaphoreHandle_t s_started = NULL;
static TaskHandle_t s_epd_worker = NULL;
static lv_display_t *s_display = NULL;

static note4_canvas_t s_lvgl_staging;
static note4_canvas_t s_epd_pending;
static volatile bool s_frame_dirty = false;
static volatile bool s_force_full_next = true;
static volatile bool s_display_paused = false;
static volatile bool s_shutdown_requested = false;

void note4_early_power_hold(void)
{
    const gpio_config_t out = {
        .pin_bit_mask = (1ULL << NOTE4_PIN_VBAT_LATCH) | (1ULL << NOTE4_PIN_POWER_LED),
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&out));
    gpio_hold_dis(NOTE4_PIN_VBAT_LATCH);
    ESP_ERROR_CHECK(gpio_set_level(NOTE4_PIN_VBAT_LATCH, 1));
    gpio_hold_en(NOTE4_PIN_VBAT_LATCH);
    ESP_ERROR_CHECK(gpio_set_level(NOTE4_PIN_POWER_LED, 1));
}

static void hold_pin(gpio_num_t pin, int level)
{
    gpio_hold_dis(pin);
    gpio_set_level(pin, level);
    gpio_hold_en(pin);
}

static void set_status_led(bool on)
{
    /* NOTE4 green LED on GPIO3 is active LOW */
    hold_pin(NOTE4_PIN_POWER_LED, on ? 0 : 1);
}

static void set_audio_rail(bool on)
{
    hold_pin(NOTE4_PIN_AUDIO_POWER, on ? 1 : 0);
}

static uint32_t epd_scans(void)
{
    return note4_epd_get_refresh_count(s_epd);
}

static esp_err_t perform_hardware_power_off(void)
{
    ESP_LOGI(TAG, "Shutting down NOTE4: clearing e-paper and cutting GPIO17 latch");
    s_display_paused = true;

    note4_http_server_stop();
    /* Clean white full refresh + SSD2683 rail shutdown */
    if (s_epd) {
        (void)note4_epd_clear_and_power_off(s_epd);
    }

    /* Shut down audio amplifier, codec rail, NFC rail, and LED */
    gpio_set_level(NOTE4_PIN_AUDIO_PA, 0);
    set_audio_rail(false);
    gpio_set_level(NOTE4_PIN_NFC_POWER, 0);
    set_status_led(false);

    /* Release GPIO17 battery latch (cuts main power when running on battery) */
    hold_pin(NOTE4_PIN_VBAT_LATCH, 0);
    vTaskDelay(pdMS_TO_TICKS(180));

    /*
     * When USB-C is plugged in, VBUS keeps the 3.3V rail alive even with the
     * battery latch released (matching official ZecTrix reference firmware).
     * Configure BOOT/OK (GPIO0, active low) wake and enter deep sleep.
     */
    ESP_LOGI(TAG, "USB power present; entering deep sleep (press OK/BOOT to wake)");
    while (gpio_get_level(NOTE4_PIN_BTN_DOWN) == 0 ||
           gpio_get_level(NOTE4_PIN_BTN_OK) == 0) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    (void)esp_sleep_enable_ext0_wakeup(NOTE4_PIN_BTN_OK, 0);
    esp_deep_sleep_start();
    return ESP_OK;
}

/*
 * Background EPD refresh worker:
 * Decouples ~450-1500 ms SSD2683 SPI refreshes from LVGL, button polling,
 * BLE audio, and Wi-Fi Noise transport.
 */
static void epd_worker_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (s_shutdown_requested) {
            (void)perform_hardware_power_off();
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(200));

        if (s_shutdown_requested) {
            continue;
        }
        if (s_display_paused || note4_companion_is_active() || !s_frame_dirty) {
            continue;
        }

        /* Coalesce burst of LVGL animation updates into one crisp e-paper frame */
        vTaskDelay(pdMS_TO_TICKS(CONFIG_NOTE4_MUSE_COALESCE_MS));
        if (s_display_paused || note4_companion_is_active() || s_shutdown_requested) {
            continue;
        }

        bool force_full = false;
        xSemaphoreTake(s_fb_lock, portMAX_DELAY);
        memcpy(&s_epd_pending, &s_lvgl_staging, sizeof(note4_canvas_t));
        force_full = s_force_full_next;
        s_force_full_next = false;
        s_frame_dirty = false;
        xSemaphoreGive(s_fb_lock);

        note4_companion_record_muse_canvas(&s_epd_pending);

        bool did_refresh = false;
        esp_err_t err = note4_epd_refresh_smart_1bpp(
            s_epd,
            s_epd_pending.phys,
            sizeof(s_epd_pending.phys),
            force_full,
            CONFIG_NOTE4_PARTIAL_REFRESH_LIMIT,
            &did_refresh);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "SSD2683 refresh error: %s", esp_err_to_name(err));
            muse_display_fault();
        }
    }
}

static void lvgl_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    const uint16_t *pixels = (const uint16_t *)px_map;
    const uint32_t stride =
        lv_draw_buf_width_to_stride(lv_area_get_width(area), LV_COLOR_FORMAT_RGB565) /
        sizeof(uint16_t);

    xSemaphoreTake(s_fb_lock, portMAX_DELAY);
    note4_canvas_set_rotation(&s_lvgl_staging, note4_companion_get_rotation());
    for (int y = area->y1; y <= area->y2; ++y) {
        for (int x = area->x1; x <= area->x2; ++x) {
            note4_canvas_dither_rgb565(&s_lvgl_staging, x, y, pixels[x - area->x1]);
        }
        pixels += stride;
    }

    if (lv_display_flush_is_last(disp)) {
        s_frame_dirty = true;
        if (s_epd_worker && !note4_companion_is_active() && !s_display_paused) {
            xTaskNotifyGive(s_epd_worker);
        }
    }
    xSemaphoreGive(s_fb_lock);

    lv_display_flush_ready(disp);
}

static uint32_t lvgl_tick_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000LL);
}

static void apply_lvgl_logical_resolution(note4_rotation_t rot)
{
    if (!s_display) return;
    const bool portrait = (rot == NOTE4_ROT_90 || rot == NOTE4_ROT_270);
    const int lw = portrait ? NOTE4_EPD_HEIGHT : NOTE4_EPD_WIDTH;
    const int lh = portrait ? NOTE4_EPD_WIDTH  : NOTE4_EPD_HEIGHT;
    lv_display_set_resolution(s_display, lw, lh);
    lv_obj_invalidate(lv_screen_active());
}

static esp_err_t start_epd_and_lvgl(void)
{
    ESP_RETURN_ON_ERROR(note4_epd_init(&s_epd), TAG, "epd init");
    ESP_RETURN_ON_ERROR(note4_companion_init(s_epd), TAG, "companion init");

    const note4_rotation_t boot_rot = note4_companion_get_rotation();
    note4_canvas_init(&s_lvgl_staging, boot_rot);
    note4_canvas_init(&s_epd_pending, boot_rot);

    /* Draw buffer sized for max dimension (400 px) * LVGL_DRAW_ROWS in PSRAM */
    const uint32_t draw_bytes = 400U * LVGL_DRAW_ROWS * sizeof(uint16_t);
    void *draw_buf = heap_caps_malloc(draw_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ESP_RETURN_ON_FALSE(draw_buf != NULL, ESP_ERR_NO_MEM, TAG, "lvgl draw buf");

    muse_display_set_scans(epd_scans);

    lv_init();
    lv_tick_set_cb(lvgl_tick_ms);

    const bool portrait = (boot_rot == NOTE4_ROT_90 || boot_rot == NOTE4_ROT_270);
    s_display = lv_display_create(portrait ? NOTE4_EPD_HEIGHT : NOTE4_EPD_WIDTH,
                                  portrait ? NOTE4_EPD_WIDTH  : NOTE4_EPD_HEIGHT);
    ESP_RETURN_ON_FALSE(s_display != NULL, ESP_ERR_NO_MEM, TAG, "lv_display_create");

    lv_display_set_color_format(s_display, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(s_display, draw_buf, NULL, draw_bytes,
                           LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(s_display, lvgl_flush_cb);

    if (xTaskCreatePinnedToCoreWithCaps(epd_worker_task, "note4_epd", 6144,
                                        NULL, 3, &s_epd_worker, 0,
                                        MUSE_BIG_CAPS) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "NOTE4 SSD2683 400x300 LVGL + Companion display ready (rot=%d deg)",
             note4_rotation_degrees(boot_rot));
    return ESP_OK;
}

static void lvgl_loop_task(void *arg)
{
    (void)arg;
    const esp_err_t err = start_epd_and_lvgl();
    xSemaphoreGive(s_started);
    if (err != ESP_OK) {
        vTaskDelete(NULL);
        return;
    }

    for (;;) {
        if (!s_display_paused && !note4_companion_is_active()) {
            xSemaphoreTakeRecursive(s_lv_lock, portMAX_DELAY);
            uint32_t ms = lv_timer_handler();
            xSemaphoreGiveRecursive(s_lv_lock);
            ms = ms < 15 ? 15 : (ms > 80 ? 80 : ms);
            vTaskDelay(pdMS_TO_TICKS(ms));
        } else {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
}

static lv_display_t *display_start(lv_indev_t **touch)
{
    if (touch) *touch = NULL;
    s_lv_lock = xSemaphoreCreateRecursiveMutex();
    s_fb_lock = xSemaphoreCreateMutex();
    s_started = xSemaphoreCreateBinary();
    if (!s_lv_lock || !s_fb_lock || !s_started) {
        return NULL;
    }
    if (xTaskCreatePinnedToCoreWithCaps(lvgl_loop_task, "lvgl", 8192, NULL,
                                        MUSE_UI_PRIORITY, NULL, MUSE_UI_CORE,
                                        MUSE_BIG_CAPS) != pdPASS) {
        return NULL;
    }
    xSemaphoreTake(s_started, portMAX_DELAY);
    return s_display;
}

static bool display_lock(int timeout_ms)
{
    if (!s_lv_lock) return false;
    const TickType_t ticks = (timeout_ms < 0) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    return xSemaphoreTakeRecursive(s_lv_lock, ticks) == pdTRUE;
}

static void display_unlock(void)
{
    if (s_lv_lock) {
        xSemaphoreGiveRecursive(s_lv_lock);
    }
}

static void display_pause(bool pause)
{
    s_display_paused = pause;
    if (!pause) {
        s_force_full_next = true;
        s_frame_dirty = true;
        if (s_epd_worker) xTaskNotifyGive(s_epd_worker);
    }
}

static bool set_rotation(int quarter_turns)
{
    const note4_rotation_t rot = (note4_rotation_t)(quarter_turns & 3);
    note4_companion_set_rotation(rot, true);
    if (display_lock(500)) {
        apply_lvgl_logical_resolution(rot);
        display_unlock();
    }
    s_force_full_next = true;
    s_frame_dirty = true;
    if (s_epd_worker) xTaskNotifyGive(s_epd_worker);
    return true;
}

static void set_brightness(int pct)
{
    /* Monochrome e-paper has no backlight */
    (void)pct;
}

static void init_battery_adc(void)
{
    const adc_oneshot_unit_init_cfg_t ucfg = {
        .unit_id = NOTE4_BAT_ADC_UNIT,
        .ulp_mode = ADC_ULP_MODE_DISABLE,
    };
    if (adc_oneshot_new_unit(&ucfg, &s_adc) != ESP_OK) {
        s_adc = NULL;
        return;
    }
    const adc_oneshot_chan_cfg_t ccfg = {
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_12,
    };
    if (adc_oneshot_config_channel(s_adc, NOTE4_BAT_ADC_CHANNEL, &ccfg) != ESP_OK) {
        adc_oneshot_del_unit(s_adc);
        s_adc = NULL;
        return;
    }

#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    const adc_cali_curve_fitting_config_t cal_cfg = {
        .unit_id = NOTE4_BAT_ADC_UNIT,
        .chan = NOTE4_BAT_ADC_CHANNEL,
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_12,
    };
    (void)adc_cali_create_scheme_curve_fitting(&cal_cfg, &s_adc_cali);
#endif
}

/*
 * Exact ZecTrix NOTE4 battery measurement from zectrix_board.cc:
 * 10-sample average on ADC1_CH3 (GPIO4), 2x voltage divider, and Zectrix Lab's
 * calibrated quadratic SOC polynomial.
 */
static esp_err_t read_power(muse_power_t *out)
{
    ESP_RETURN_ON_FALSE(out != NULL, ESP_ERR_INVALID_ARG, TAG, "null power out");
    if (!s_adc) {
        return ESP_ERR_INVALID_STATE;
    }

    int32_t mv_sum = 0;
    int valid_samples = 0;
    for (int i = 0; i < 10; ++i) {
        int raw = 0;
        if (adc_oneshot_read(s_adc, NOTE4_BAT_ADC_CHANNEL, &raw) == ESP_OK) {
            int pin_mv = 0;
            if (s_adc_cali && adc_cali_raw_to_voltage(s_adc_cali, raw, &pin_mv) == ESP_OK) {
                mv_sum += pin_mv * 2;
                valid_samples++;
            } else {
                /* Linear 12-bit 12dB fallback (~3300 mV full scale) */
                mv_sum += ((raw * 3300) / 4095) * 2;
                valid_samples++;
            }
        }
    }
    if (valid_samples == 0) {
        return ESP_FAIL;
    }

    const int64_t avg_mv = mv_sum / valid_samples;
    int64_t calc_pct = (-avg_mv * avg_mv + 9016LL * avg_mv - 19189000LL) / 10000LL;
    if (calc_pct < 0) calc_pct = 0;
    if (calc_pct > 100) calc_pct = 100;

    const bool charging = (gpio_get_level(NOTE4_PIN_CHG_DETECT) == 0);
    const bool chg_full = (gpio_get_level(NOTE4_PIN_CHG_FULL) == 1);
    const bool usb_present = charging || chg_full;
    const int final_pct = chg_full ? 100 : (int)calc_pct;

    note4_companion_update_power_cache(final_pct, (int)avg_mv, charging, chg_full);
    NOTE4_FILL_MUSE_POWER(out, final_pct, (int)avg_mv, charging, usb_present, chg_full);
    return ESP_OK;
}

static esp_err_t board_init(void)
{
    /* Assert GPIO17 battery rail latch first */
    const gpio_config_t out_pins = {
        .pin_bit_mask = (1ULL << NOTE4_PIN_VBAT_LATCH) |
                        (1ULL << NOTE4_PIN_POWER_LED)  |
                        (1ULL << NOTE4_PIN_AUDIO_POWER),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&out_pins), TAG, "power gpio");
    hold_pin(NOTE4_PIN_VBAT_LATCH, 1);
    set_status_led(false);

    /* Enable audio rail early so ES8311 I2C pull-ups/bus are powered before probe */
    set_audio_rail(true);
    vTaskDelay(pdMS_TO_TICKS(20));

    /* Buttons (OK=0, UP=39, DOWN=18) & Charger inputs (CHG=2, FULL=1) */
    const gpio_config_t btn_pins = {
        .pin_bit_mask = (1ULL << NOTE4_PIN_BTN_OK)   |
                        (1ULL << NOTE4_PIN_BTN_UP)   |
                        (1ULL << NOTE4_PIN_BTN_DOWN) |
                        (1ULL << NOTE4_PIN_CHG_DETECT) |
                        (1ULL << NOTE4_PIN_CHG_FULL),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&btn_pins), TAG, "button gpio");

    init_battery_adc();

    /* Shared I2C0 master bus on SDA=GPIO47, SCL=GPIO48 */
    s_i2c_lock = xSemaphoreCreateRecursiveMutex();
    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port = NOTE4_I2C_PORT,
        .sda_io_num = NOTE4_PIN_I2C_SDA,
        .scl_io_num = NOTE4_PIN_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_cfg, &s_i2c), TAG, "i2c master");

    (void)note4_rtc_init(s_i2c, s_i2c_lock);
#if CONFIG_NOTE4_FEATURE_NFC_PORTAL
    (void)note4_nfc_init(s_i2c, s_i2c_lock);
#endif

    return ESP_OK;
}

/*
 * ES8311 full-duplex codec (speaker DAC + microphone ADC) on I2S_NUM_0.
 * Configured in 16-bit stereo @ MUSE_AUDIO_RATE (16 kHz) with Muse's 30 ms
 * live DMA geometry (MUSE_AUDIO_DMA_LIVE_DESC x MUSE_AUDIO_DMA_LIVE_FRAMES).
 */
static esp_err_t audio_init(esp_codec_dev_handle_t *spk, esp_codec_dev_handle_t *mic)
{
    set_audio_rail(true);
    vTaskDelay(pdMS_TO_TICKS(10));

    i2s_chan_handle_t tx = NULL, rx = NULL;
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    chan_cfg.dma_desc_num = MUSE_AUDIO_DMA_LIVE_DESC;
    chan_cfg.dma_frame_num = MUSE_AUDIO_DMA_LIVE_FRAMES;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &tx, &rx), TAG, "i2s_new_channel");

    const i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(MUSE_AUDIO_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                        I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = NOTE4_PIN_I2S_MCLK,
            .bclk = NOTE4_PIN_I2S_BCLK,
            .ws   = NOTE4_PIN_I2S_WS,
            .dout = NOTE4_PIN_I2S_DOUT,
            .din  = NOTE4_PIN_I2S_DIN,
        },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(tx, &std_cfg), TAG, "i2s tx init");
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(rx, &std_cfg), TAG, "i2s rx init");
    muse_audio_attach_tx(tx);
    ESP_RETURN_ON_ERROR(i2s_channel_enable(tx), TAG, "i2s tx enable");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(rx), TAG, "i2s rx enable");

    audio_codec_i2s_cfg_t i2s_cfg = {
        .port = I2S_NUM_0,
        .rx_handle = rx,
        .tx_handle = tx,
    };
    const audio_codec_data_if_t *data_if = audio_codec_new_i2s_data(&i2s_cfg);

    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = NOTE4_I2C_PORT,
        .addr = ES8311_CODEC_DEFAULT_ADDR, /* 0x30 8-bit shifted */
        .bus_handle = s_i2c,
    };
    const audio_codec_ctrl_if_t *ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    const audio_codec_gpio_if_t *gpio_if = audio_codec_new_gpio();
    ESP_RETURN_ON_FALSE(data_if && ctrl_if && gpio_if, ESP_ERR_NO_MEM,
                        TAG, "codec interfaces");

    es8311_codec_cfg_t es_cfg = {
        .ctrl_if = ctrl_if,
        .gpio_if = gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH,
        .pa_pin = NOTE4_PIN_AUDIO_PA,
        .use_mclk = true,
        .hw_gain = {
            .pa_voltage = 5.0f,
            .codec_dac_voltage = 3.3f,
        },
    };
    const audio_codec_if_t *es8311 = es8311_codec_new(&es_cfg);
    ESP_RETURN_ON_FALSE(es8311 != NULL, ESP_FAIL, TAG, "ES8311 not responding");

    esp_codec_dev_cfg_t out_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = es8311,
        .data_if = data_if,
    };
    esp_codec_dev_cfg_t in_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN,
        .codec_if = es8311,
        .data_if = data_if,
    };
    *spk = esp_codec_dev_new(&out_cfg);
    *mic = esp_codec_dev_new(&in_cfg);
    return (*spk && *mic) ? ESP_OK : ESP_FAIL;
}

/*
 * 3-Button Debounced & Multi-Gesture Poll Engine (OK=GPIO0, UP=GPIO39, DOWN=GPIO18)
 */
typedef struct {
    gpio_num_t pin;
    bool stable_pressed;
    bool raw_last;
    int64_t raw_changed_ms;
    int64_t pressed_at_ms;
    bool long_fired;
    bool med_cue_fired;
} btn_tracker_t;

static btn_tracker_t s_btn_ok   = { NOTE4_PIN_BTN_OK,   false, false, 0, 0, false, false };
static btn_tracker_t s_btn_up   = { NOTE4_PIN_BTN_UP,   false, false, 0, 0, false, false };
static btn_tracker_t s_btn_down = { NOTE4_PIN_BTN_DOWN, false, false, 0, 0, false, false };
static bool s_pending_aux_release = false;

static void sample_button(btn_tracker_t *b, int64_t now_ms,
                          bool *out_just_pressed, bool *out_just_released,
                          int64_t *out_held_ms)
{
    *out_just_pressed = false;
    *out_just_released = false;
    *out_held_ms = 0;

    const bool raw_pressed = (gpio_get_level(b->pin) == 0);
    if (raw_pressed != b->raw_last) {
        b->raw_last = raw_pressed;
        b->raw_changed_ms = now_ms;
    }

    if ((now_ms - b->raw_changed_ms) >= BTN_DEBOUNCE_MS &&
        raw_pressed != b->stable_pressed) {
        b->stable_pressed = raw_pressed;
        if (raw_pressed) {
            b->pressed_at_ms = now_ms;
            b->long_fired = false;
            b->med_cue_fired = false;
            *out_just_pressed = true;
        } else {
            *out_just_released = true;
            *out_held_ms = now_ms - b->pressed_at_ms;
        }
    } else if (b->stable_pressed) {
        *out_held_ms = now_ms - b->pressed_at_ms;
    }
}

static unsigned poll_buttons(void)
{
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    unsigned muse_edges = 0;

    if (s_pending_aux_release) {
        muse_edges |= MUSE_BTN_AUX_RELEASE;
        s_pending_aux_release = false;
    }

    bool ok_dn = false, ok_up = false;
    bool up_dn = false, up_up = false;
    bool dn_dn = false, dn_up = false;
    int64_t ok_held = 0, up_held = 0, dn_held = 0;

    sample_button(&s_btn_ok,   now_ms, &ok_dn, &ok_up, &ok_held);
    sample_button(&s_btn_up,   now_ms, &up_dn, &up_up, &up_held);
    sample_button(&s_btn_down, now_ms, &dn_dn, &dn_up, &dn_held);

    /* 1. Global 3-second DOWN hold -> hardware shutdown */
    if (s_btn_down.stable_pressed && dn_held >= BTN_SHUTDOWN_DOWN_MS &&
        !s_btn_down.long_fired) {
        s_btn_down.long_fired = true;
        s_shutdown_requested = true;
        if (s_epd_worker) xTaskNotifyGive(s_epd_worker);
        return MUSE_BTN_POWER_LONG;
    }

    /* Visual LED cue at 1.1s DOWN hold so user knows medium-hold armed */
    if (s_btn_down.stable_pressed && dn_held >= BTN_MED_DOWN_MS &&
        !s_btn_down.med_cue_fired) {
        s_btn_down.med_cue_fired = true;
        set_status_led(true);
    }
    if (dn_up && s_btn_down.med_cue_fired) {
        set_status_led(false);
    }

    /* 2. Global 1.2-second UP hold -> cycle 0/90/180/270 deg rotation */
    if (s_btn_up.stable_pressed && up_held >= BTN_LONG_UP_MS &&
        !s_btn_up.long_fired) {
        s_btn_up.long_fired = true;
        const note4_rotation_t next_rot = note4_canvas_cycle_rotation(
            note4_companion_get_rotation());
        (void)set_rotation((int)next_rot);
        return 0;
    }

    /* 3. Companion / EPUB Reader mode input routing */
#if CONFIG_NOTE4_COMPANION_ENABLED
    if (note4_companion_is_active()) {
        bool stay_in_companion = true;

        if (s_btn_ok.stable_pressed && ok_held >= BTN_LONG_OK_MS &&
            !s_btn_ok.long_fired) {
            s_btn_ok.long_fired = true;
            stay_in_companion = note4_companion_handle_input(NOTE4_INPUT_OK_LONG);
        } else if (ok_up && !s_btn_ok.long_fired) {
            stay_in_companion = note4_companion_handle_input(NOTE4_INPUT_OK_SHORT);
        }

        if (stay_in_companion && up_up && !s_btn_up.long_fired) {
            stay_in_companion = note4_companion_handle_input(NOTE4_INPUT_UP_SHORT);
        }

        if (stay_in_companion && dn_up && !s_btn_down.long_fired) {
            const note4_input_event_t dev =
                (dn_held >= BTN_MED_DOWN_MS) ? NOTE4_INPUT_DOWN_MEDIUM
                                             : NOTE4_INPUT_DOWN_SHORT;
            stay_in_companion = note4_companion_handle_input(dev);
        }

        if (!stay_in_companion) {
            /* Returned to Muse UI: force a full 1bpp refresh of LVGL canvas */
            if (display_lock(300)) {
                lv_obj_invalidate(lv_screen_active());
                display_unlock();
            }
            s_force_full_next = true;
            s_frame_dirty = true;
            if (s_epd_worker) xTaskNotifyGive(s_epd_worker);
        }
        return 0;
    }
#endif

    /* 4. Muse Voice / UI Mode routing */
    if (ok_dn) {
        muse_edges |= MUSE_BTN_TALK_PRESS;
        set_status_led(true);
    }
    if (s_btn_ok.stable_pressed) {
        muse_edges |= MUSE_BTN_TALK_HELD;
    }
    if (ok_up) {
        muse_edges |= MUSE_BTN_TALK_RELEASE;
        set_status_led(false);
    }

    if (up_up && !s_btn_up.long_fired) {
#if CONFIG_NOTE4_COMPANION_ENABLED
        /* Short UP click from Muse mode opens the EPUB Reader unless recording */
        if (!s_btn_ok.stable_pressed) {
            note4_companion_enter_reader();
            return 0;
        }
#endif
        muse_edges |= MUSE_BTN_UP;
    }

    if (dn_up && !s_btn_down.long_fired) {
        if (dn_held >= BTN_MED_DOWN_MS) {
            muse_edges |= MUSE_BTN_ESCAPE;
        } else {
            muse_edges |= MUSE_BTN_AUX_PRESS | MUSE_BTN_DOWN;
            s_pending_aux_release = true;
        }
    }

    return muse_edges;
}

static bool safe_key(void)
{
    return muse_gpio_safe_key(NOTE4_PIN_BTN_OK, true);
}

static const muse_board_t s_board = {
    .name = "ZecTrix NOTE4",
    .width = NOTE4_EPD_WIDTH,
    .height = NOTE4_EPD_HEIGHT,
    .epaper = true,
    .no_ring = true,
    .touch = false,
    .diagonal_in = 4.2f,
    .talk_button = "OK (front)",
    .aux_button = "DOWN",
    .wake_button = "OK (front)",
    .power_button = "DOWN (3s)",
    .talk_hint = { LV_ALIGN_BOTTOM_MID, 0, -8 },
    .frame_ms = 100,
    .init = board_init,
    .safe_key = safe_key,
    .display_start = display_start,
    .display_lock = display_lock,
    .display_unlock = display_unlock,
    .set_brightness = set_brightness,
    .set_rotation = set_rotation,
    .display_pause = display_pause,
    .audio_init = audio_init,
    .i2s_dma_desc = MUSE_AUDIO_DMA_LIVE_DESC,
    .i2s_dma_frames = MUSE_AUDIO_DMA_LIVE_FRAMES,
    .i2s_ready_at_init = true,
    .mic_slot = 0,
    .poll_buttons = poll_buttons,
    .read_power = read_power,
    .charged = MUSE_CHARGED_DONE,
    .power_off = perform_hardware_power_off,
    .battery_shutdown_mv = 3300,
};

const muse_board_t *muse_board_get(void)
{
    return &s_board;
}
