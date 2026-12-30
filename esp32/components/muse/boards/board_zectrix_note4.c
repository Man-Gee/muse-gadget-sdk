/*
 * ZecTrix NOTE4 Devkit (PCB 1.0, Monochrome 4.2" 400x300 SSD2683) Board Port
 * for Meta's Muse Gadget SDK (esp32/).
 *
 * WARNING: Targets ONLY the monochrome ZecTrix NOTE4 Devkit (PCB 1.0).
 * NEVER flash to the four-color NOTE4C.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "driver/rtc_io.h"
#include "driver/usb_serial_jtag.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_codec_dev_defaults.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_gpio.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "muse_audio.h"
#include "muse_audio_dma.h"
#include "muse_board.h"
#include "muse_link.h"
#include "muse_mem.h"
#include "muse_menu.h"
#include "muse_input.h"
#include "muse_settings.h"
#include "muse_state.h"
#include "muse_pixel.h"
#include "muse_ui.h"
#include "muse_wifi.h"
#if CONFIG_MUSE_GADGET_BLE_AUDIO
#include "mg_voice.h"
#endif

#include "note4/note4_canvas_rot.h"
#include "note4/note4_companion.h"
#include "note4/note4_epd_ssd2683.h"
#include "note4/note4_http_server.h"
#include "note4/note4_nfc_nt3h.h"
#include "note4/note4_pins.h"
#include "note4/note4_rtc_pcf8563.h"

extern void muse_ui_note4_on_resize(int new_w, int new_h);
extern bool muse_ui_note4_avatar_dither_box(int *x0, int *y0, int *x1, int *y1);
extern void muse_pixel_set_sleeping(bool sleeping);
extern void muse_menu_note4_on_resize(int w, int h);
#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
extern void muse_subs_note4_on_resize(int new_w, int new_h);
#endif

#ifndef CONFIG_NOTE4_LVGL_COALESCE_MS
#define CONFIG_NOTE4_LVGL_COALESCE_MS 130
#endif

#define NOTE4_HUD_FAST_COALESCE_MS      75
#define NOTE4_EPD_IDLE_POWEROFF_MS      450
#define NOTE4_STANDBY_CLEAN_LIMIT       180

#ifndef CONFIG_NOTE4_PARTIAL_REFRESH_LIMIT
#define CONFIG_NOTE4_PARTIAL_REFRESH_LIMIT 30
#endif

static const char *TAG = "board_note4";

#define LVGL_DRAW_ROWS          30
#define BTN_DEBOUNCE_MS         30
#define BTN_PTT_HOLD_MS         240
#define BTN_DBLCLICK_GAP_MS     340
#define BTN_CHORD_MENU_MS       450
#define BTN_CHORD_RESET_MS      650
#define BTN_REPEAT_DELAY_MS     360
#define BTN_REPEAT_VOL_MS       180
#define BTN_REPEAT_PAGE_MS      420
#define PA_IDLE_SHUTOFF_MS      160

#define CODEC_POWER_UP_MS       15
#define CODEC_MIN_OFF_US        200000
#define CODEC_ARM_MS            25
#define ES8311_REG_SYSTEM       0x0D

static note4_epd_handle_t s_epd = NULL;
static i2c_master_bus_handle_t s_i2c = NULL;
static SemaphoreHandle_t s_i2c_lock = NULL;
static esp_timer_handle_t s_reset_watch_timer = NULL;
static bool s_reset_watch_running = false;

static adc_oneshot_unit_handle_t s_adc = NULL;
static adc_cali_handle_t s_adc_cali = NULL;

static SemaphoreHandle_t s_lv_lock = NULL;
static SemaphoreHandle_t s_fb_lock = NULL;
static SemaphoreHandle_t s_started = NULL;
static TaskHandle_t s_epd_worker = NULL;
static TaskHandle_t s_lvgl_task = NULL;
static TaskHandle_t s_btn_waiter = NULL;
static bool s_btn_isr_ready = false;
static lv_display_t *s_display = NULL;
static int s_lvgl_w = NOTE4_EPD_WIDTH;
static int s_lvgl_h = NOTE4_EPD_HEIGHT;
static volatile int s_pending_lvgl_rot = -1;

/* PSRAM-allocated 1bpp (15 KB) & 2bpp 4-gray (30 KB) staging buffers */
static note4_canvas_t *s_lvgl_staging = NULL;
static note4_canvas_t *s_epd_pending = NULL;
static note4_gray4_canvas_t *s_epd_gray4_pending = NULL;
EXT_RAM_BSS_ATTR static uint8_t s_committed_2bpp[NOTE4_EPD_2BPP_BYTES];
static volatile bool s_has_committed_2bpp = false;

static volatile int s_diag_raw_adc = -1;
static volatile int s_diag_raw_mv = 0;
static volatile int s_diag_filt_mv = 0;
static volatile int s_diag_pct = -1;
static volatile bool s_diag_efuse_cal = false;
static volatile int64_t s_diag_sample_ms = 0;

void note4_board_get_power_diag(int *out_raw_adc,
                                int *out_raw_mv,
                                int *out_filt_mv,
                                int *out_pct,
                                bool *out_efuse_cal,
                                int64_t *out_sample_age_ms)
{
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    if (out_raw_adc) *out_raw_adc = s_diag_raw_adc;
    if (out_raw_mv) *out_raw_mv = s_diag_raw_mv;
    if (out_filt_mv) *out_filt_mv = s_diag_filt_mv;
    if (out_pct) *out_pct = s_diag_pct;
    if (out_efuse_cal) *out_efuse_cal = s_diag_efuse_cal;
    if (out_sample_age_ms) {
        *out_sample_age_ms = (s_diag_sample_ms > 0 && now_ms >= s_diag_sample_ms)
                                 ? (now_ms - s_diag_sample_ms)
                                 : -1;
    }
}

bool note4_board_copy_committed_2bpp(uint8_t *out_2bpp, size_t cap)
{
    if (!out_2bpp || cap < NOTE4_EPD_2BPP_BYTES || !s_has_committed_2bpp) {
        return false;
    }
    if (s_fb_lock) xSemaphoreTake(s_fb_lock, portMAX_DELAY);
    memcpy(out_2bpp, s_committed_2bpp, NOTE4_EPD_2BPP_BYTES);
    if (s_fb_lock) xSemaphoreGive(s_fb_lock);
    return true;
}

static void record_committed_2bpp(const uint8_t *src_2bpp_or_null)
{
    if (s_fb_lock) xSemaphoreTake(s_fb_lock, portMAX_DELAY);
    if (src_2bpp_or_null) {
        memcpy(s_committed_2bpp, src_2bpp_or_null, NOTE4_EPD_2BPP_BYTES);
    } else if (s_epd) {
        note4_epd_copy_shadow_as_2bpp(s_epd, s_committed_2bpp, sizeof(s_committed_2bpp));
    }
    s_has_committed_2bpp = true;
    if (s_fb_lock) xSemaphoreGive(s_fb_lock);
}

static volatile bool s_frame_dirty = false;
static volatile bool s_gray4_dirty = false;
static volatile bool s_gray4_on_panel = false;
static volatile int s_dirty_min_y = 9999;
static volatile int s_dirty_max_y = -1;
static volatile bool s_force_full_next = true;
static volatile bool s_display_paused = false;
static volatile bool s_sleep_panel_armed = false;
static volatile bool s_sleep_settled = false;
static volatile bool s_shutdown_requested = false;
static int64_t s_last_epd_activity_ms = 0;
static volatile bool s_hd_settle_pending = false;
static volatile int64_t s_hd_settle_due_ms = 0;
static volatile int64_t s_last_btn_touch_ms = 0;
static volatile bool s_any_btn_held = false;

/* ES8311 + GPIO42 Audio/I2C Rail Power Gating & I2S Pin Parking */
static const audio_codec_if_t *s_es8311_if = NULL;
static es8311_codec_cfg_t s_es_cfg;
static bool s_codec_off = false;
static bool s_codec_arm = false;
static int64_t s_codec_off_at_us = 0;
static int s_i2c_lock_depth = 0;
static bool s_i2c_temp_rail_on = false;

static const gpio_num_t s_i2s_pins[5] = {
    NOTE4_PIN_I2S_MCLK,
    NOTE4_PIN_I2S_BCLK,
    NOTE4_PIN_I2S_WS,
    NOTE4_PIN_I2S_DOUT,
    NOTE4_PIN_I2S_DIN,
};
static gpio_io_config_t s_i2s_saved[5];
static bool s_i2s_parked = false;

/* Hardware Speaker PA (GPIO46) zero-hiss gate */
static volatile bool s_pa_enabled = false;
static volatile bool s_codec_want_pa = false;
static volatile int64_t s_pa_hold_until_ms = 0;

static void hold_pin(gpio_num_t pin, int level)
{
    gpio_hold_dis(pin);
    gpio_set_level(pin, level);
    gpio_hold_en(pin);
}

void note4_early_power_hold(void)
{
    const gpio_config_t out = {
        .pin_bit_mask = (1ULL << NOTE4_PIN_VBAT_LATCH) |
                        (1ULL << NOTE4_PIN_POWER_LED)  |
                        (1ULL << NOTE4_PIN_AUDIO_PA),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&out));
    gpio_sleep_sel_dis(NOTE4_PIN_VBAT_LATCH);
    hold_pin(NOTE4_PIN_VBAT_LATCH, 1);
    /* LED off (active low) & Speaker PA strictly OFF at boot (no hiss) */
    hold_pin(NOTE4_PIN_POWER_LED, 1);
    hold_pin(NOTE4_PIN_AUDIO_PA, 0);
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

static void set_speaker_pa_hw(bool on)
{
    if (s_pa_enabled != on) {
        s_pa_enabled = on;
        hold_pin(NOTE4_PIN_AUDIO_PA, on ? 1 : 0);
    }
}

static void i2s_park(bool park)
{
    if (park == s_i2s_parked) {
        return;
    }
    for (int i = 0; i < 5; ++i) {
        const gpio_num_t pin = s_i2s_pins[i];
        const bool is_input = (pin == NOTE4_PIN_I2S_DIN);
        if (park) {
            gpio_get_io_config(pin, &s_i2s_saved[i]);
            if (!is_input) {
                gpio_set_level(pin, 0);
            }
            gpio_set_direction(pin, is_input ? GPIO_MODE_INPUT : GPIO_MODE_OUTPUT);
            gpio_set_pull_mode(pin, GPIO_FLOATING);
        } else {
            const gpio_io_config_t *io = &s_i2s_saved[i];
            gpio_set_pull_mode(pin, io->pu && io->pd ? GPIO_PULLUP_PULLDOWN
                                    : io->pu         ? GPIO_PULLUP_ONLY
                                    : io->pd         ? GPIO_PULLDOWN_ONLY
                                                     : GPIO_FLOATING);
            if (!is_input) {
                gpio_set_direction(pin, io->ie ? GPIO_MODE_INPUT_OUTPUT : GPIO_MODE_OUTPUT);
                esp_rom_gpio_connect_out_signal(pin, io->sig_out, false, false);
            }
        }
    }
    s_i2s_parked = park;
}

/*
 * Shared I2C0 (GPIO47/48) bus lock + GPIO42 pull-up rail guard:
 * When the ES8311 audio rail (`GPIO42`) is powered down during battery sleep,
 * any rare I2C access to `PCF8563` or `NT3H2111` temporarily powers `GPIO42`
 * for the transaction and powers it right back off on unlock.
 */
void note4_board_i2c_lock(void)
{
    if (s_i2c_lock) {
        xSemaphoreTakeRecursive(s_i2c_lock, portMAX_DELAY);
    }
    if (s_i2c_lock_depth++ == 0 && s_codec_off) {
        gpio_pullup_en(NOTE4_PIN_I2C_SDA);
        gpio_pullup_en(NOTE4_PIN_I2C_SCL);
        set_audio_rail(true);
        vTaskDelay(pdMS_TO_TICKS(8));
        s_i2c_temp_rail_on = true;
    }
}

void note4_board_i2c_unlock(void)
{
    if (s_i2c_lock_depth > 0 && --s_i2c_lock_depth == 0) {
        if (s_i2c_temp_rail_on) {
            s_i2c_temp_rail_on = false;
            if (s_codec_off) {
                set_audio_rail(false);
                gpio_pullup_dis(NOTE4_PIN_I2C_SDA);
                gpio_pullup_dis(NOTE4_PIN_I2C_SCL);
            }
        }
    }
    if (s_i2c_lock) {
        xSemaphoreGiveRecursive(s_i2c_lock);
    }
}

static void check_speaker_pa_idle_gate(int64_t now_ms)
{
    if (!s_pa_enabled) return;
    if (!s_codec_want_pa ||
        note4_companion_should_mute_pa() ||
        !muse_settings_speaker_on() ||
        muse_settings_volume() <= 0 ||
        now_ms >= s_pa_hold_until_ms) {
        set_speaker_pa_hw(false);
    }
}

/*
 * Called from `muse_audio_write_chained()` in `muse_audio.c`:
 * Gates GPIO46 strictly during non-silent playback (+ 160 ms tail).
 * Allows spoken answers during eBook Push-to-Talk while keeping normal quiet
 * reading and idle Muse mode 100% hiss-free.
 */
void note4_audio_notify_tx_frames(const int16_t *mono, size_t frames, bool muted)
{
    if (muted || !mono || frames == 0 ||
        note4_companion_should_mute_pa() ||
        !muse_settings_speaker_on() ||
        muse_settings_volume() <= 0) {
        if (s_pa_enabled) {
            set_speaker_pa_hw(false);
        }
        return;
    }

    bool has_signal = false;
    const size_t step = frames > 64 ? 4 : 1;
    for (size_t i = 0; i < frames; i += step) {
        const int v = (int)mono[i];
        if (v > 6 || v < -6) {
            has_signal = true;
            break;
        }
    }
    if (!has_signal) {
        return;
    }

    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    const bool was_pa = s_pa_enabled;
    s_pa_hold_until_ms = now_ms + PA_IDLE_SHUTOFF_MS;
    s_codec_want_pa = true;
    if (!was_pa) {
        set_speaker_pa_hw(true);
        if (s_epd_worker) {
            xTaskNotifyGive(s_epd_worker);
        }
    }
}

/*
 * `muse_board_t.codec_power`: powers down `GPIO42` (ES8311 + analog mic bias
 * rail) and parks all 5 I2S lines when `muse_voice` rests on battery; restores
 * `GPIO42`, I2C pull-ups, I2S GPIO routing, and ES8311 register setup on wake.
 */
static void board_codec_power(bool on)
{
    if (!s_i2c_lock) {
        if (on) set_audio_rail(true);
        return;
    }
    xSemaphoreTakeRecursive(s_i2c_lock, portMAX_DELAY);
    if (!on) {
        if (!s_codec_off) {
            set_speaker_pa_hw(false);
            i2s_park(true);
            if (s_i2c_lock_depth == 0) {
                set_audio_rail(false);
                gpio_pullup_dis(NOTE4_PIN_I2C_SDA);
                gpio_pullup_dis(NOTE4_PIN_I2C_SCL);
            } else {
                s_i2c_temp_rail_on = true;
            }
            s_codec_off = true;
            s_codec_off_at_us = esp_timer_get_time();
            ESP_LOGI(TAG, "audio rail off (GPIO42=0, I2S parked)");
        }
        xSemaphoreGiveRecursive(s_i2c_lock);
        return;
    }

    if (!s_codec_off) {
        xSemaphoreGiveRecursive(s_i2c_lock);
        return;
    }

    const int64_t off_us = esp_timer_get_time() - s_codec_off_at_us;
    if (off_us < CODEC_MIN_OFF_US) {
        vTaskDelay(pdMS_TO_TICKS((CODEC_MIN_OFF_US - off_us) / 1000 + 1));
    }
    s_i2c_temp_rail_on = false;
    gpio_pullup_en(NOTE4_PIN_I2C_SDA);
    gpio_pullup_en(NOTE4_PIN_I2C_SCL);
    set_audio_rail(true);
    vTaskDelay(pdMS_TO_TICKS(CODEC_POWER_UP_MS));
    i2s_park(false);
    s_codec_off = false;
    s_codec_arm = true;

    if (s_es8311_if && s_es8311_if->open(s_es8311_if, &s_es_cfg, sizeof(s_es_cfg)) != ESP_CODEC_DEV_OK) {
        ESP_LOGW(TAG, "ES8311 setup after power-up failed");
    }
    ESP_LOGI(TAG, "audio rail on (GPIO42=1)");
    xSemaphoreGiveRecursive(s_i2c_lock);
}

static void board_audio_power(bool on)
{
    s_codec_want_pa = on;
    if (!on) {
        set_speaker_pa_hw(false);
        return;
    }
    if (s_codec_arm && s_es8311_if) {
        bool ok = false;
        for (int i = 0; i < 2; ++i) {
            vTaskDelay(pdMS_TO_TICKS(CODEC_ARM_MS));
            note4_board_i2c_lock();
            ok = (s_es8311_if->set_reg(s_es8311_if, ES8311_REG_SYSTEM, 0x01) == ESP_CODEC_DEV_OK);
            note4_board_i2c_unlock();
        }
        s_codec_arm = !ok;
    }
}

static uint32_t epd_scans(void)
{
    return note4_epd_get_refresh_count(s_epd);
}

void note4_board_notify_epd(void)
{
    if (s_epd_worker) {
        xTaskNotifyGive(s_epd_worker);
    }
}

void note4_board_notify_epd_from_isr(void)
{
    BaseType_t woken = pdFALSE;
    if (s_epd_worker) {
        vTaskNotifyGiveFromISR(s_epd_worker, &woken);
    }
    portYIELD_FROM_ISR(woken);
}

void note4_board_notify_sleep_state(bool sleeping_drawn)
{
    s_sleep_panel_armed = sleeping_drawn;
    if (!sleeping_drawn) {
        s_sleep_settled = false;
        if (s_lvgl_task) {
            xTaskNotifyGive(s_lvgl_task);
        }
    }
    if (s_epd_worker) {
        xTaskNotifyGive(s_epd_worker);
    }
}

bool note4_board_is_sleep_settled(void)
{
    if (!muse_state_asleep()) {
        return false;
    }
    return s_sleep_settled;
}

/*
 * Called from `muse_ui_image_done()` after 4-level Floyd-Steinberg dithering:
 * stages the logical w*h RGB565 buffer into the 30 KB 2bpp 4-grayscale buffer
 * for hardware LUT rendering on `epd_worker_task`.
 */
void note4_board_submit_gray4_rgb565(const uint16_t *rgb565, int w, int h)
{
    if (!rgb565 || !s_epd_gray4_pending || !s_fb_lock || w <= 0 || h <= 0) {
        return;
    }
    s_display_paused = false;
    s_sleep_panel_armed = false;
    s_sleep_settled = false;
    const note4_rotation_t cur_rot = note4_companion_get_rotation();
    xSemaphoreTake(s_fb_lock, portMAX_DELAY);
    note4_gray4_from_rgb565_buffer(s_epd_gray4_pending, cur_rot, rgb565, w, h);
    s_gray4_dirty = true;
    s_gray4_on_panel = false;
    xSemaphoreGive(s_fb_lock);
    if (s_epd_worker) {
        xTaskNotifyGive(s_epd_worker);
    }
}

static bool display_lock(int timeout_ms);
static void display_unlock(void);

EXT_RAM_BSS_ATTR static uint16_t s_sleep_cells_565[MUSE_PX_W * MUSE_PX_H];
static volatile bool s_sleep_cells_ready = false;

static uint16_t dim_rgb565_grid_edge(uint16_t rgb)
{
    if (rgb == 0xFFFFU) {
        return 0xFFFFU;
    }
    const int r = (int)((rgb >> 11) & 0x1FU);
    const int g = (int)((rgb >> 5)  & 0x3FU);
    const int b = (int)( rgb        & 0x1FU);
    const int dr = (r * 72 + 50) / 100;
    const int dg = (g * 72 + 50) / 100;
    const int db = (b * 72 + 50) / 100;
    return (uint16_t)(((dr & 0x1F) << 11) | ((dg & 0x3F) << 5) | (db & 0x1F));
}

static void ensure_sleeping_muse_cache(void)
{
    if (s_sleep_cells_ready || !s_lv_lock) {
        return;
    }
    if (!display_lock(100)) {
        return;
    }
    if (!s_sleep_cells_ready) {
        muse_pixel_set_background(0xFFFFFFU);
        muse_pixel_set_sleeping(true);
        const muse_pose_t sleep_pose = {
            .mode = MUSE_MODE_IDLE,
            .t = 12.0f,
            .mode_t = 4.0f,
            .level = 0.0f,
            .happy = 0.0f,
            .working = 0.0f,
        };
        muse_pixel_render(&sleep_pose);
        for (int cy = 0; cy < MUSE_PX_H; ++cy) {
            for (int cx = 0; cx < MUSE_PX_W; ++cx) {
                s_sleep_cells_565[cy * MUSE_PX_W + cx] = muse_pixel_cell_rgb565(cx, cy);
            }
        }
        const bool keep_px_asleep = muse_state_asleep() && !note4_companion_is_standby();
        muse_pixel_set_sleeping(keep_px_asleep);
        if (!keep_px_asleep && s_display) {
            lv_obj_invalidate(lv_screen_active());
        }
        s_sleep_cells_ready = true;
    }
    display_unlock();
}

void note4_board_draw_sleeping_muse(note4_canvas_t *c, int dst_x, int dst_y, int scale)
{
    if (!c || !s_sleep_cells_ready) {
        return;
    }
    if (scale < 1) scale = 1;
    for (int cy = 0; cy < MUSE_PX_H; ++cy) {
        for (int cx = 0; cx < MUSE_PX_W; ++cx) {
            const uint16_t base_rgb = s_sleep_cells_565[cy * MUSE_PX_W + cx];
            if (base_rgb == 0xFFFFU) {
                continue;
            }
            const uint16_t edge_rgb = dim_rgb565_grid_edge(base_rgb);
            const int px0 = dst_x + cx * scale;
            const int py0 = dst_y + cy * scale;
            for (int sy = 0; sy < scale; ++sy) {
                for (int sx = 0; sx < scale; ++sx) {
                    const bool is_grid_edge = (scale >= 2) && (sx == scale - 1 || sy == scale - 1);
                    note4_canvas_dither_rgb565(c, px0 + sx, py0 + sy,
                                               is_grid_edge ? edge_rgb : base_rgb);
                }
            }
        }
    }
}

void note4_board_request_lvgl_full_refresh(void)
{
    s_display_paused = false;
    s_sleep_panel_armed = false;
    s_sleep_settled = false;
    s_gray4_dirty = false;
    s_gray4_on_panel = false;
    s_hd_settle_pending = false;
    s_force_full_next = true;
    const note4_rotation_t rot = note4_companion_get_rotation();
    if (!s_lvgl_staging || s_lvgl_staging->rotation != rot) {
        s_pending_lvgl_rot = (int)rot;
    }
    if (display_lock(200)) {
        if (s_display) {
            lv_obj_invalidate(lv_screen_active());
            lv_obj_invalidate(lv_layer_top());
            lv_obj_invalidate(lv_layer_sys());
        }
        display_unlock();
    }
    if (s_lvgl_task) {
        xTaskNotifyGive(s_lvgl_task);
    }
}

static esp_err_t perform_hardware_power_off(void)
{
    ESP_LOGI(TAG, "Shutting down NOTE4: clearing e-paper and cutting GPIO17 latch");
    s_display_paused = true;

    set_speaker_pa_hw(false);
    note4_http_server_stop();
    if (s_epd) {
        (void)note4_epd_clear_and_power_off(s_epd);
    }

    note4_nfc_set_power(false);
    set_audio_rail(false);
    set_status_led(false);

    /* Release GPIO17 battery latch (cuts main power when running on battery) */
    hold_pin(NOTE4_PIN_VBAT_LATCH, 0);
    vTaskDelay(pdMS_TO_TICKS(180));

    /* If USB-C is plugged in, VBUS keeps 3.3V alive: enter GPIO0-wake deep sleep */
    ESP_LOGI(TAG, "USB power present; entering deep sleep (press front OK to wake)");
    while (gpio_get_level(NOTE4_PIN_BTN_OK) == 0 ||
           gpio_get_level(NOTE4_PIN_BTN_UP) == 0 ||
           gpio_get_level(NOTE4_PIN_BTN_DOWN) == 0) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    (void)esp_sleep_enable_ext0_wakeup(NOTE4_PIN_BTN_OK, 0);
    esp_deep_sleep_start();
    return ESP_OK;
}

static void request_board_power_off(void)
{
    s_shutdown_requested = true;
    if (s_epd_worker) {
        xTaskNotifyGive(s_epd_worker);
    }
}

void note4_board_arm_hd_settle(uint32_t delay_ms)
{
    if (!note4_companion_is_hd_gray4_enabled() ||
        note4_companion_is_standby() ||
        muse_state_asleep()) {
        s_hd_settle_pending = false;
        return;
    }
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    s_hd_settle_due_ms = now_ms + (int64_t)(delay_ms < 250U ? 250U : delay_ms);
    s_hd_settle_pending = true;
    if (s_epd_worker) {
        xTaskNotifyGive(s_epd_worker);
    }
}

static void flush_companion_canvas(bool comp_force_full,
                                   bool enter_standby_poweroff,
                                   bool turn_busy,
                                   bool sys_asleep)
{
    s_gray4_on_panel = false;
    const bool in_standby = note4_companion_is_standby();
    const bool hd_on = note4_companion_is_hd_gray4_enabled();
    const bool need_clean = !turn_busy && !in_standby && note4_epd_needs_clean(s_epd);
    const bool want_full = comp_force_full || need_clean;

    const char *rtype = "partial_1bpp";
    bool used_gray4 = false;
    note4_companion_on_epd_refresh_begin(want_full ? (hd_on ? "gray4_ui_full" : "otp_full_1bpp") : "partial_1bpp");

    esp_err_t err = ESP_OK;
    if (hd_on && want_full && !turn_busy && !in_standby &&
        !enter_standby_poweroff && !sys_asleep) {
        s_hd_settle_pending = false;
        used_gray4 = true;
        rtype = "gray4_ui_full";
        err = note4_epd_refresh_gray4_ui_2bpp(
            s_epd,
            s_epd_pending->phys_2bpp,
            sizeof(s_epd_pending->phys_2bpp),
            true);
    } else {
        const int part_limit = in_standby ? NOTE4_STANDBY_CLEAN_LIMIT
                                          : CONFIG_NOTE4_PARTIAL_REFRESH_LIMIT;
        bool did_refresh = false;
        err = note4_epd_refresh_smart_1bpp_ex(
            s_epd,
            s_epd_pending->phys,
            sizeof(s_epd_pending->phys),
            want_full,
            !turn_busy,
            part_limit,
            &did_refresh);
        rtype = want_full ? "otp_full_1bpp" : (did_refresh ? "partial_1bpp" : "no_change");
        if (in_standby || sys_asleep || !hd_on) {
            s_hd_settle_pending = false;
        }
    }

    s_last_epd_activity_ms = esp_timer_get_time() / 1000LL;
    if (err == ESP_OK) {
        record_committed_2bpp(used_gray4 ? s_epd_pending->phys_2bpp : NULL);
        note4_companion_on_epd_refresh_committed(true, rtype, s_committed_2bpp, sizeof(s_committed_2bpp), NULL);
    } else {
        ESP_LOGW(TAG, "SSD2683 companion refresh error: %s", esp_err_to_name(err));
        note4_companion_on_epd_refresh_committed(false, rtype, NULL, 0, esp_err_to_name(err));
        muse_display_fault();
    }
    if (enter_standby_poweroff || sys_asleep) {
        s_hd_settle_pending = false;
        (void)note4_epd_power_off(s_epd);
        if (sys_asleep) {
            s_sleep_settled = true;
        }
    }
}

static void on_companion_rotation_changed(note4_rotation_t rot)
{
    s_gray4_dirty = false;
    s_gray4_on_panel = false;
    s_hd_settle_pending = false;
    s_pending_lvgl_rot = (int)rot;
    s_force_full_next = true;
    if (s_lvgl_task) {
        xTaskNotifyGive(s_lvgl_task);
    }
    if (s_epd_worker) {
        xTaskNotifyGive(s_epd_worker);
    }
}

static TickType_t compute_epd_worker_wait_ticks(int64_t now_ms)
{
    if (s_shutdown_requested || note4_companion_has_pending_work()) {
        return 0;
    }
    if (!note4_companion_owns_screen() && (!s_display_paused || s_sleep_panel_armed)) {
        if (s_gray4_dirty || (s_frame_dirty && s_pending_lvgl_rot < 0)) {
            return 0;
        }
    }
    if (s_pa_enabled) {
        return pdMS_TO_TICKS(60);
    }
    if (s_display_paused || note4_companion_is_standby() || (muse_state_asleep() && s_sleep_settled)) {
        return portMAX_DELAY;
    }
#if CONFIG_NOTE4_FEATURE_NFC_PORTAL
    if (note4_nfc_has_pending_field_activity()) {
        return pdMS_TO_TICKS(120);
    }
#endif
    uint32_t wait_ms = note4_companion_recommended_worker_wait_ms();
    if (s_hd_settle_pending &&
        note4_companion_is_hd_gray4_enabled() &&
        !note4_companion_is_turn_busy() &&
        !note4_companion_is_image_shown()) {
        int64_t due = s_hd_settle_due_ms;
        const int64_t btn_due = s_last_btn_touch_ms + 420;
        if (btn_due > due) due = btn_due;
        const int64_t rem_hd = due - now_ms;
        const uint32_t hd_wait = (rem_hd <= 25) ? 25U : (uint32_t)rem_hd;
        if (hd_wait < wait_ms) {
            wait_ms = hd_wait;
        }
    }
    if (s_epd && note4_epd_is_powered(s_epd)) {
        const int64_t elapsed = now_ms - s_last_epd_activity_ms;
        const uint32_t rem = (elapsed >= NOTE4_EPD_IDLE_POWEROFF_MS)
                                 ? 50U
                                 : (uint32_t)(NOTE4_EPD_IDLE_POWEROFF_MS - elapsed);
        if (rem < wait_ms) {
            wait_ms = rem;
        }
    }
    if (wait_ms == UINT32_MAX) {
        return portMAX_DELAY;
    }
    return pdMS_TO_TICKS(wait_ms);
}

/*
 * Single-Owner EPD Refresh & Companion Worker Task (8 KB INTERNAL SRAM stack):
 * - Event-driven (`portMAX_DELAY` with zero polling wakeups during sleep/Standby)
 * - Drives 1bpp OTP full/partial/disjoint refreshes AND 2bpp 4-grayscale LUT images
 * - Executes deferred NVS/LittleFS writes safely off PSRAM-stack tasks
 * - Powers down SSD2683 GPIO6 rail to 0 mW during Standby AND after 1.5 s awake idle
 */
static void epd_worker_task(void *arg)
{
    (void)arg;
    s_last_epd_activity_ms = esp_timer_get_time() / 1000LL;

    for (;;) {
        if (s_shutdown_requested) {
            (void)perform_hardware_power_off();
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        const int64_t wait_check_ms = esp_timer_get_time() / 1000LL;
        const TickType_t wait_ticks = compute_epd_worker_wait_ticks(wait_check_ms);
        if (wait_ticks > 0) {
            ulTaskNotifyTake(pdTRUE, wait_ticks);
        }

        const int64_t now_ms = esp_timer_get_time() / 1000LL;
        check_speaker_pa_idle_gate(now_ms);

        if (s_shutdown_requested) {
            continue;
        }

        const bool sys_asleep = muse_state_asleep();
        if (!sys_asleep && s_sleep_settled) {
            s_sleep_settled = false;
        }

        const bool turn_busy = note4_companion_is_turn_busy();

        if (note4_companion_is_standby() && !s_sleep_cells_ready) {
            ensure_sleeping_muse_cache();
        }

        /* 1. Service companion (deferred saves, menus, Markdown, eBook, TEXT, and Standby clock) */
        bool comp_force_full = false;
        bool enter_standby_poweroff = false;
        if (note4_companion_service_worker_ex(s_epd_pending, &comp_force_full, &enter_standby_poweroff)) {
            flush_companion_canvas(comp_force_full, enter_standby_poweroff, turn_busy, sys_asleep);
            continue;
        }

        /* If asleep with companion owning a static screen (e.g. Standby=OFF in eBook/TEXT),
         * cut SSD2683 GPIO6 + NFC GPIO21 immediately and mark sleep settled for light sleep! */
        if (sys_asleep && note4_companion_owns_screen() && !note4_companion_has_pending_render()) {
            note4_nfc_set_power(false);
            (void)note4_epd_power_off(s_epd);
            s_sleep_settled = true;
            continue;
        }

        /* 2. Service 4-Grayscale (2bpp) Hardware LUT Agent Images when shown */
        if (!s_display_paused && !note4_companion_owns_screen() &&
            note4_companion_is_image_shown() && s_epd_gray4_pending) {
            if (s_gray4_dirty) {
                EXT_RAM_BSS_ATTR static uint8_t s_gray4_copy[NOTE4_EPD_2BPP_BYTES];
                xSemaphoreTake(s_fb_lock, portMAX_DELAY);
                memcpy(s_gray4_copy, s_epd_gray4_pending->phys_2bpp, sizeof(s_gray4_copy));
                s_gray4_dirty = false;
                s_frame_dirty = false;
                s_dirty_min_y = 9999;
                s_dirty_max_y = -1;
                note4_companion_record_muse_canvas(s_lvgl_staging);
                xSemaphoreGive(s_fb_lock);

                note4_companion_on_epd_refresh_begin("gray4_image_full");
                esp_err_t err = note4_epd_refresh_gray4_2bpp(s_epd, s_gray4_copy, sizeof(s_gray4_copy));
                s_last_epd_activity_ms = esp_timer_get_time() / 1000LL;
                if (err == ESP_OK) {
                    s_gray4_on_panel = true;
                    record_committed_2bpp(s_gray4_copy);
                    note4_companion_on_epd_refresh_committed(true, "gray4_image_full", s_committed_2bpp, sizeof(s_committed_2bpp), NULL);
                } else {
                    ESP_LOGW(TAG, "SSD2683 4-gray LUT refresh error: %s", esp_err_to_name(err));
                    note4_companion_on_epd_refresh_committed(false, "gray4_image_full", NULL, 0, esp_err_to_name(err));
                }
                continue;
            }
            /* Hold off intermediate 1bpp LVGL strip flushes while JPEG/PNG bands are still
             * downloading (before muse_ui_image_done() sets s_gray4_dirty) AND once the
             * 4-grayscale image is committed on the panel. */
            s_frame_dirty = false;
            if (s_gray4_on_panel && s_epd && note4_epd_is_powered(s_epd) &&
                (now_ms - s_last_epd_activity_ms) >= NOTE4_EPD_IDLE_POWEROFF_MS) {
                (void)note4_epd_power_off(s_epd);
            }
            continue;
        } else {
            s_gray4_on_panel = false;
        }

        /* 3. Explicit User Page-Skim / Turn-End 4-Grayscale Settle & Deferred Anti-Ghosting Clean */
        if (!s_display_paused && !sys_asleep && !turn_busy && !s_frame_dirty && !s_gray4_dirty &&
            !note4_companion_is_image_shown() && !note4_companion_is_standby() &&
            !note4_companion_has_pending_render()) {
            if (!note4_companion_is_hd_gray4_enabled()) {
                s_hd_settle_pending = false;
            } else if (s_hd_settle_pending &&
                       now_ms >= s_hd_settle_due_ms &&
                       (now_ms - s_last_btn_touch_ms) >= 480 &&
                       !s_any_btn_held) {
                s_hd_settle_pending = false;
                if (!note4_companion_owns_screen()) {
                    xSemaphoreTake(s_fb_lock, portMAX_DELAY);
                    memcpy(s_epd_pending, s_lvgl_staging, sizeof(note4_canvas_t));
                    xSemaphoreGive(s_fb_lock);
                }
                (void)note4_epd_refresh_gray4_ui_2bpp(
                    s_epd,
                    s_epd_pending->phys_2bpp,
                    sizeof(s_epd_pending->phys_2bpp),
                    true);
                s_last_epd_activity_ms = esp_timer_get_time() / 1000LL;
                continue;
            }
            if (note4_epd_needs_clean(s_epd)) {
                if (!note4_companion_owns_screen()) {
                    xSemaphoreTake(s_fb_lock, portMAX_DELAY);
                    memcpy(s_epd_pending, s_lvgl_staging, sizeof(note4_canvas_t));
                    xSemaphoreGive(s_fb_lock);
                }
                if (note4_companion_is_hd_gray4_enabled()) {
                    s_hd_settle_pending = false;
                    (void)note4_epd_refresh_gray4_ui_2bpp(
                        s_epd,
                        s_epd_pending->phys_2bpp,
                        sizeof(s_epd_pending->phys_2bpp),
                        true);
                } else {
                    (void)note4_epd_refresh_full_1bpp(s_epd, s_epd_pending->phys, NOTE4_PHYS_BYTES);
                }
                s_last_epd_activity_ms = esp_timer_get_time() / 1000LL;
                continue;
            }
        }

        /* 4. Service LVGL screen (FACE layout, Unpaired Sleeping Muse, Volume Bar, Transcripts, Pairing) */
        if (note4_companion_owns_screen() || !s_frame_dirty || s_pending_lvgl_rot >= 0 ||
            (s_display_paused && !s_sleep_panel_armed)) {
            if (sys_asleep && s_sleep_panel_armed && !s_frame_dirty) {
                s_sleep_panel_armed = false;
                note4_nfc_set_power(false);
                (void)note4_epd_power_off(s_epd);
                s_sleep_settled = true;
            } else if (!turn_busy && s_epd && note4_epd_is_powered(s_epd) &&
                       (now_ms - s_last_epd_activity_ms) >= NOTE4_EPD_IDLE_POWEROFF_MS) {
                /* Zero-mW awake retention: shut off GPIO6 rail whenever panel is idle >= 1.5 s */
                (void)note4_epd_power_off(s_epd);
            }
            continue;
        }

        /* Fast HUD Coalescing: 75 ms for compact <= 56-row status/volume/caption strips vs 130 ms */
        xSemaphoreTake(s_fb_lock, portMAX_DELAY);
        const int span_y = (s_dirty_max_y >= s_dirty_min_y) ? (s_dirty_max_y - s_dirty_min_y + 1) : 300;
        const bool fast_hud = !s_force_full_next && (span_y <= 56);
        xSemaphoreGive(s_fb_lock);

        vTaskDelay(pdMS_TO_TICKS(fast_hud ? NOTE4_HUD_FAST_COALESCE_MS : CONFIG_NOTE4_LVGL_COALESCE_MS));
        check_speaker_pa_idle_gate(esp_timer_get_time() / 1000LL);
        if (s_shutdown_requested || s_pending_lvgl_rot >= 0 || (s_display_paused && !s_sleep_panel_armed)) {
            continue;
        }

        /* Re-check companion & 4-gray image in case either became active during coalesce */
        if (note4_companion_service_worker_ex(s_epd_pending, &comp_force_full, &enter_standby_poweroff)) {
            flush_companion_canvas(comp_force_full, enter_standby_poweroff,
                                   note4_companion_is_turn_busy(), muse_state_asleep());
            continue;
        }
        if (note4_companion_is_image_shown()) {
            continue;
        }
        if (note4_companion_owns_screen() || !s_frame_dirty || s_pending_lvgl_rot >= 0) {
            continue;
        }

        bool force_full = false;
        xSemaphoreTake(s_fb_lock, portMAX_DELAY);
        memcpy(s_epd_pending, s_lvgl_staging, sizeof(note4_canvas_t));
        force_full = s_force_full_next;
        s_force_full_next = false;
        s_frame_dirty = false;
        s_dirty_min_y = 9999;
        s_dirty_max_y = -1;
        xSemaphoreGive(s_fb_lock);

        note4_companion_record_muse_canvas(s_epd_pending);

        const bool busy_now = note4_companion_is_turn_busy();
        const bool hd_on = note4_companion_is_hd_gray4_enabled();
        const bool need_clean = !busy_now && note4_epd_needs_clean(s_epd);
        const bool want_full = force_full || need_clean;
        esp_err_t err = ESP_OK;
        bool lv_gray4 = false;
        const char *lv_rtype = "partial_1bpp";
        if (hd_on && want_full && !busy_now && !muse_state_asleep() && !s_sleep_panel_armed) {
            s_hd_settle_pending = false;
            lv_gray4 = true;
            lv_rtype = "gray4_ui_full";
            err = note4_epd_refresh_gray4_ui_2bpp(
                s_epd,
                s_epd_pending->phys_2bpp,
                sizeof(s_epd_pending->phys_2bpp),
                true);
        } else {
            bool did_refresh = false;
            err = note4_epd_refresh_smart_1bpp_ex(
                s_epd,
                s_epd_pending->phys,
                sizeof(s_epd_pending->phys),
                want_full,
                !busy_now,
                CONFIG_NOTE4_PARTIAL_REFRESH_LIMIT,
                &did_refresh);
            lv_rtype = want_full ? "otp_full_1bpp" : (did_refresh ? "partial_1bpp" : "no_change");
        }
        s_last_epd_activity_ms = esp_timer_get_time() / 1000LL;
        if (err == ESP_OK) {
            record_committed_2bpp(lv_gray4 ? s_epd_pending->phys_2bpp : NULL);
            note4_companion_on_epd_refresh_committed(true, lv_rtype, s_committed_2bpp, sizeof(s_committed_2bpp), NULL);
        }
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "SSD2683 LVGL refresh error: %s", esp_err_to_name(err));
            muse_display_fault();
        } else if (muse_state_asleep() && s_sleep_panel_armed) {
            /* Unpaired fallback Sleeping Pixel Muse is now drawn: cut SSD2683 GPIO6 & NFC GPIO21! */
            s_sleep_panel_armed = false;
            note4_nfc_set_power(false);
            (void)note4_epd_power_off(s_epd);
            s_sleep_settled = true;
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
    const note4_rotation_t cur_rot = note4_companion_get_rotation();
    if (s_lvgl_staging->rotation != cur_rot) {
        note4_canvas_set_rotation(s_lvgl_staging, cur_rot);
        note4_canvas_clear(s_lvgl_staging, true);
    }

    const int cw = note4_canvas_width(s_lvgl_staging);
    const int ch = note4_canvas_height(s_lvgl_staging);

    if (area->y1 < s_dirty_min_y) s_dirty_min_y = area->y1;
    if (area->y2 > s_dirty_max_y) s_dirty_max_y = area->y2;

    int dx0 = -1, dy0 = -1, dx1 = -1, dy1 = -1;
    const bool has_dbox = muse_ui_note4_avatar_dither_box(&dx0, &dy0, &dx1, &dy1);

    for (int y = area->y1; y <= area->y2; ++y) {
        if (y >= 0 && y < ch) {
            const bool y_in_dbox = has_dbox && (y >= dy0 && y <= dy1);
            for (int x = area->x1; x <= area->x2; ++x) {
                if (x >= 0 && x < cw) {
                    const uint16_t px = pixels[x - area->x1];
                    if (y_in_dbox && x >= dx0 && x <= dx1) {
                        note4_canvas_dither_rgb565(s_lvgl_staging, x, y, px);
                    } else {
                        note4_canvas_threshold_rgb565(s_lvgl_staging, x, y, px);
                    }
                }
            }
        }
        pixels += stride;
    }

    if (lv_display_flush_is_last(disp)) {
        s_frame_dirty = true;
        if (s_epd_worker && !note4_companion_owns_screen() && (!s_display_paused || s_sleep_panel_armed)) {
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

static esp_err_t start_epd_and_lvgl(void)
{
    s_lvgl_staging = (note4_canvas_t *)heap_caps_calloc(
        1, sizeof(note4_canvas_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_epd_pending = (note4_canvas_t *)heap_caps_calloc(
        1, sizeof(note4_canvas_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_epd_gray4_pending = (note4_gray4_canvas_t *)heap_caps_calloc(
        1, sizeof(note4_gray4_canvas_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ESP_RETURN_ON_FALSE(s_lvgl_staging && s_epd_pending && s_epd_gray4_pending,
                        ESP_ERR_NO_MEM, TAG, "canvas psram");

    ESP_RETURN_ON_ERROR(note4_epd_init(&s_epd), TAG, "epd init");
    ESP_RETURN_ON_ERROR(note4_companion_init(s_epd,
                                             on_companion_rotation_changed,
                                             request_board_power_off),
                        TAG, "companion init");

    const note4_rotation_t boot_rot = note4_companion_get_rotation();
    note4_canvas_init(s_lvgl_staging, boot_rot);
    note4_canvas_init(s_epd_pending, boot_rot);
    note4_gray4_init(s_epd_gray4_pending, boot_rot);

    const uint32_t draw_bytes = 400U * LVGL_DRAW_ROWS * sizeof(uint16_t);
    void *draw_buf = heap_caps_malloc(draw_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ESP_RETURN_ON_FALSE(draw_buf != NULL, ESP_ERR_NO_MEM, TAG, "lvgl draw buf");

    muse_display_set_scans(epd_scans);

    lv_init();
    lv_tick_set_cb(lvgl_tick_ms);

    const bool portrait = (boot_rot == NOTE4_ROT_90 || boot_rot == NOTE4_ROT_270);
    s_lvgl_w = portrait ? NOTE4_EPD_HEIGHT : NOTE4_EPD_WIDTH;
    s_lvgl_h = portrait ? NOTE4_EPD_WIDTH  : NOTE4_EPD_HEIGHT;
    s_display = lv_display_create(s_lvgl_w, s_lvgl_h);
    ESP_RETURN_ON_FALSE(s_display != NULL, ESP_ERR_NO_MEM, TAG, "lv_display_create");

    lv_display_set_color_format(s_display, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(s_display, draw_buf, NULL, draw_bytes,
                           LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(s_display, lvgl_flush_cb);

    /* Internal SRAM stack (8 KB) so NVS & LittleFS flash writes never assert cache freeze */
    if (xTaskCreatePinnedToCore(epd_worker_task, "note4_epd", 8192,
                                NULL, 3, &s_epd_worker, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    set_status_led(false);
    ESP_LOGI(TAG, "NOTE4 SSD2683 400x300 LVGL + Companion v3.9 ready (rot=%d deg)",
             note4_rotation_degrees(boot_rot));
    return ESP_OK;
}

static void apply_pending_lvgl_rotation(void)
{
    const int req_rot = s_pending_lvgl_rot;
    if (req_rot < 0 || !s_display) {
        return;
    }
    s_pending_lvgl_rot = -1;

    const note4_rotation_t rot = (note4_rotation_t)(req_rot & 3);
    const bool portrait = (rot == NOTE4_ROT_90 || rot == NOTE4_ROT_270);
    const int target_w = portrait ? NOTE4_EPD_HEIGHT : NOTE4_EPD_WIDTH;
    const int target_h = portrait ? NOTE4_EPD_WIDTH  : NOTE4_EPD_HEIGHT;

    xSemaphoreTakeRecursive(s_lv_lock, portMAX_DELAY);
    xSemaphoreTake(s_fb_lock, portMAX_DELAY);
    note4_canvas_set_rotation(s_lvgl_staging, rot);
    note4_canvas_clear(s_lvgl_staging, true);
    xSemaphoreGive(s_fb_lock);

    if (target_w != s_lvgl_w || target_h != s_lvgl_h) {
        s_lvgl_w = target_w;
        s_lvgl_h = target_h;
        lv_display_set_resolution(s_display, s_lvgl_w, s_lvgl_h);
        muse_ui_note4_on_resize(s_lvgl_w, s_lvgl_h);
        muse_menu_note4_on_resize(s_lvgl_w, s_lvgl_h);
#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
        muse_subs_note4_on_resize(s_lvgl_w, s_lvgl_h);
#endif
    }

    lv_obj_invalidate(lv_screen_active());
    lv_obj_invalidate(lv_layer_top());
    lv_obj_invalidate(lv_layer_sys());
    s_force_full_next = true;
    xSemaphoreGiveRecursive(s_lv_lock);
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
        if (s_pending_lvgl_rot >= 0) {
            apply_pending_lvgl_rotation();
        }
        if (s_display_paused || note4_companion_is_standby() || note4_companion_owns_screen()) {
            /* Zero-wakeup suspend while companion owns the e-paper or display is paused;
             * every wake, mode flip, or rotation change notifies s_lvgl_task immediately. */
            (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }

        xSemaphoreTakeRecursive(s_lv_lock, portMAX_DELAY);
        uint32_t ms = lv_timer_handler();
        xSemaphoreGiveRecursive(s_lv_lock);

        if (muse_state_asleep() && (s_sleep_settled || s_sleep_panel_armed || note4_companion_is_standby())) {
            (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }

        /* Adaptive Idle Cadence: 500 ms when FACE is idle on e-paper (no animations needed
         * on static e-ink!), vs 20..100 ms during active voice turns, menus, or pairing. */
        const muse_link_state_t lst = muse_link_state();
        const bool quiet_idle =
            !muse_state_asleep() &&
            !s_frame_dirty &&
            !note4_companion_is_turn_busy() &&
            !muse_menu_is_open() &&
            lst != MUSE_LINK_PAIRING &&
            lst != MUSE_LINK_CONFIRM;
        if (quiet_idle) {
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1500));
        } else {
            ms = ms < 20 ? 20 : (ms > 100 ? 100 : ms);
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(ms));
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
    if (xTaskCreatePinnedToCore(lvgl_loop_task, "lvgl", 8192, NULL,
                                MUSE_UI_PRIORITY, &s_lvgl_task, MUSE_UI_CORE) != pdPASS) {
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

static void set_reset_watchdog_enabled(bool enable)
{
    if (!s_reset_watch_timer || enable == s_reset_watch_running) {
        return;
    }
    if (enable) {
        if (esp_timer_start_periodic(s_reset_watch_timer, 150ULL * 1000ULL) == ESP_OK) {
            s_reset_watch_running = true;
        }
    } else {
        (void)esp_timer_stop(s_reset_watch_timer);
        s_reset_watch_running = false;
    }
}

static void display_pause(bool pause)
{
    s_display_paused = pause;
    set_reset_watchdog_enabled(!pause);
    if (pause) {
        note4_nfc_set_power(false);
    } else {
        s_sleep_panel_armed = false;
        s_sleep_settled = false;
        muse_pixel_set_sleeping(false);
        note4_nfc_set_power(true);
        if (!muse_wifi_connected()) {
            muse_wifi_apply();
        }
        (void)note4_companion_wake_from_standby();
        s_force_full_next = true;
        if (!note4_companion_owns_screen() && display_lock(100)) {
            if (s_display) {
                lv_obj_invalidate(lv_screen_active());
                lv_obj_invalidate(lv_layer_top());
                lv_obj_invalidate(lv_layer_sys());
            }
            display_unlock();
        }
        if (s_lvgl_task) xTaskNotifyGive(s_lvgl_task);
        if (s_epd_worker) xTaskNotifyGive(s_epd_worker);
    }
}

static bool set_rotation(int quarter_turns)
{
    const note4_rotation_t rot = (note4_rotation_t)(quarter_turns & 3);
    note4_companion_set_rotation(rot, false);
    s_pending_lvgl_rot = (int)rot;
    s_force_full_next = true;
    if (s_lvgl_task) xTaskNotifyGive(s_lvgl_task);
    if (s_epd_worker) xTaskNotifyGive(s_epd_worker);
    return true;
}

static void set_brightness(int pct)
{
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

static int lipo_mv_to_calibrated_pct(int cell_mv, bool charging, bool chg_full)
{
    if (chg_full) return 100;
    /* Compensate ~65 mV TP4056/linear-charger CC terminal rise while actively charging */
    const int ocv_mv = (charging && cell_mv > 3550) ? (cell_mv - 65) : cell_mv;
    static const struct { int mv; int pct; } kCurve[11] = {
        { 4200, 100 },
        { 4120,  92 },
        { 4040,  82 },
        { 3960,  71 },
        { 3890,  60 },
        { 3830,  48 },
        { 3780,  36 },
        { 3730,  24 },
        { 3680,  13 },
        { 3580,   5 },
        { 3400,   0 },
    };
    if (ocv_mv >= kCurve[0].mv) return charging ? 99 : 100;
    if (ocv_mv <= kCurve[10].mv) return 0;
    for (int i = 0; i < 10; ++i) {
        if (ocv_mv >= kCurve[i + 1].mv) {
            const int span_mv = kCurve[i].mv - kCurve[i + 1].mv;
            const int span_pct = kCurve[i].pct - kCurve[i + 1].pct;
            return kCurve[i + 1].pct + ((ocv_mv - kCurve[i + 1].mv) * span_pct + span_mv / 2) / span_mv;
        }
    }
    return 0;
}

static esp_err_t read_power(muse_power_t *out)
{
    ESP_RETURN_ON_FALSE(out != NULL, ESP_ERR_INVALID_ARG, TAG, "null power out");
    if (!s_adc) {
        return ESP_ERR_INVALID_STATE;
    }

    const bool charging = (gpio_get_level(NOTE4_PIN_CHG_DETECT) == 0);
    const bool chg_full = (gpio_get_level(NOTE4_PIN_CHG_FULL) == 1);
    const bool usb_present = charging || chg_full || usb_serial_jtag_is_connected();
    const int64_t now_ms = esp_timer_get_time() / 1000LL;

    static bool s_bat_filt_init = false;
    static bool s_prev_charging = false;
    static bool s_prev_chg_full = false;
    static int s_filt_mv = 0;
    static int s_anchor_mv = 0;
    static int s_stable_pct = -1;

    /* Sleep battery optimization: while display is paused in light sleep and charger
     * status pins haven't changed, reuse ADC reading for 60 s to avoid SAR ADC wake spikes. */
    if (s_display_paused && s_bat_filt_init &&
        charging == s_prev_charging && chg_full == s_prev_chg_full &&
        s_diag_sample_ms > 0 && (now_ms - s_diag_sample_ms) < 60000LL) {
        memset(out, 0, sizeof(*out));
        out->battery_pct = s_stable_pct;
        out->battery_mv  = s_filt_mv;
        out->charging    = charging;
        out->usb         = usb_present;
        out->charge_done = chg_full;
        return ESP_OK;
    }

    int32_t mv_sum = 0;
    int32_t raw_sum = 0;
    int valid_samples = 0;
    bool used_efuse = false;
    const int n_samples = s_display_paused ? 2 : 6;
    for (int i = 0; i < n_samples; ++i) {
        int raw = 0;
        if (adc_oneshot_read(s_adc, NOTE4_BAT_ADC_CHANNEL, &raw) == ESP_OK) {
            int pin_mv = 0;
            raw_sum += raw;
            if (s_adc_cali && adc_cali_raw_to_voltage(s_adc_cali, raw, &pin_mv) == ESP_OK) {
                mv_sum += pin_mv * 2;
                used_efuse = true;
                valid_samples++;
            } else {
                mv_sum += ((raw * 3300) / 4095) * 2;
                valid_samples++;
            }
        }
    }
    if (valid_samples == 0) {
        return ESP_FAIL;
    }

    const int raw_adc_avg = (int)(raw_sum / valid_samples);
    const int raw_mv = (int)(mv_sum / valid_samples);

    if (!s_bat_filt_init ||
        charging != s_prev_charging ||
        chg_full != s_prev_chg_full ||
        abs(raw_mv - s_filt_mv) >= 120) {
        s_filt_mv = raw_mv;
    } else {
        s_filt_mv = (s_filt_mv * 3 + raw_mv + 2) / 4;
    }

    const int64_t avg_mv = s_filt_mv;
    const int raw_pct = lipo_mv_to_calibrated_pct((int)avg_mv, charging, chg_full);

    if (!s_bat_filt_init || charging != s_prev_charging || chg_full != s_prev_chg_full) {
        s_stable_pct = raw_pct;
        s_anchor_mv = s_filt_mv;
        s_bat_filt_init = true;
    } else if (chg_full) {
        s_stable_pct = 100;
        s_anchor_mv = s_filt_mv;
    } else {
        const int pct_diff = raw_pct - s_stable_pct;
        const int mv_diff = abs(s_filt_mv - s_anchor_mv);
        if (charging) {
            /* While charging, step upward cleanly; resist downward ADC ripple unless >= 3% & 45 mV */
            if ((pct_diff >= 1 && mv_diff >= 18) || pct_diff >= 2 || (pct_diff <= -3 && mv_diff >= 45)) {
                s_stable_pct = raw_pct;
                s_anchor_mv = s_filt_mv;
            }
        } else {
            /* While discharging, step downward cleanly; resist upward ADC bounce unless >= 3% & 45 mV */
            if ((pct_diff <= -1 && mv_diff >= 18) || pct_diff <= -2 || raw_pct == 0 ||
                (pct_diff >= 3 && mv_diff >= 45)) {
                s_stable_pct = raw_pct;
                s_anchor_mv = s_filt_mv;
            }
        }
    }
    s_prev_charging = charging;
    s_prev_chg_full = chg_full;
    const int final_pct = s_stable_pct;

    s_diag_raw_adc = raw_adc_avg;
    s_diag_raw_mv = raw_mv;
    s_diag_filt_mv = (int)avg_mv;
    s_diag_pct = final_pct;
    s_diag_efuse_cal = used_efuse;
    s_diag_sample_ms = now_ms;
    note4_companion_update_power_cache(final_pct, (int)avg_mv, charging, chg_full);

    memset(out, 0, sizeof(*out));
    out->battery_pct = final_pct;
    out->battery_mv  = (int)avg_mv;
    out->charging    = charging;
    out->usb         = usb_present;
    out->charge_done = chg_full;
    return ESP_OK;
}

static void note4_trigger_soft_reset(void)
{
    set_speaker_pa_hw(false);
    hold_pin(NOTE4_PIN_VBAT_LATCH, 1);
    set_status_led(true);
    ESP_LOGW(TAG, "UP+DOWN reset chord held -> restarting ZecTrix NOTE4");
    esp_restart();
}

static void note4_reset_chord_watchdog_cb(void *arg)
{
    (void)arg;
    static uint8_t s_up_dn_ticks = 0;
    const bool up_low = (gpio_get_level(NOTE4_PIN_BTN_UP) == 0);
    const bool dn_low = (gpio_get_level(NOTE4_PIN_BTN_DOWN) == 0);
    const bool ok_hi  = (gpio_get_level(NOTE4_PIN_BTN_OK) != 0);
    if (up_low && dn_low && ok_hi) {
        if (++s_up_dn_ticks >= 6) {
            note4_trigger_soft_reset();
        }
    } else {
        s_up_dn_ticks = 0;
    }
}

static void on_note4_btn_wake_isr(void *arg)
{
    gpio_intr_disable((gpio_num_t)(intptr_t)arg);
    BaseType_t woken = pdFALSE;
    if (s_btn_waiter) {
        vTaskNotifyGiveFromISR(s_btn_waiter, &woken);
    }
    portYIELD_FROM_ISR(woken);
}

static esp_err_t board_init(void)
{
    const gpio_config_t out_pins = {
        .pin_bit_mask = (1ULL << NOTE4_PIN_VBAT_LATCH) |
                        (1ULL << NOTE4_PIN_POWER_LED)  |
                        (1ULL << NOTE4_PIN_AUDIO_POWER) |
                        (1ULL << NOTE4_PIN_AUDIO_PA),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&out_pins), TAG, "power gpio");
    gpio_sleep_sel_dis(NOTE4_PIN_VBAT_LATCH);
    hold_pin(NOTE4_PIN_VBAT_LATCH, 1);
    set_status_led(true);
    hold_pin(NOTE4_PIN_AUDIO_PA, 0);
    s_pa_enabled = false;

    /* Power ES8311 & shared I2C0 pull-up rail during active boot */
    set_audio_rail(true);
    vTaskDelay(pdMS_TO_TICKS(20));

#if CONFIG_MUSE_UI_THEME
    muse_settings_set_theme_default(MUSE_THEME_LIGHT);
#endif

    /* Active-LOW buttons + active-LOW CHRG_L (GPIO2) need internal pull-up */
    const gpio_config_t pullup_in_pins = {
        .pin_bit_mask = (1ULL << NOTE4_PIN_BTN_OK)     |
                        (1ULL << NOTE4_PIN_BTN_UP)     |
                        (1ULL << NOTE4_PIN_BTN_DOWN)   |
                        (1ULL << NOTE4_PIN_CHG_DETECT),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&pullup_in_pins), TAG, "button gpio");

    /* Active-HIGH STDBY_H (GPIO1): no internal pull-up (prevents continuous 73 uA
     * pull-up leakage against the charger circuit's pull-down while on battery!) */
    const gpio_config_t chg_full_pin = {
        .pin_bit_mask = (1ULL << NOTE4_PIN_CHG_FULL),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&chg_full_pin), TAG, "chg_full gpio");

    /* Install GPIO wake ISRs for wait_buttons() light sleep (kept disabled until paused) */
    if (muse_gpio_isr_service() == ESP_OK) {
        static const gpio_num_t kBtnPins[3] = {
            NOTE4_PIN_BTN_OK, NOTE4_PIN_BTN_UP, NOTE4_PIN_BTN_DOWN
        };
        bool ok = true;
        for (int i = 0; i < 3; ++i) {
            if (gpio_isr_handler_add(kBtnPins[i], on_note4_btn_wake_isr,
                                     (void *)(intptr_t)kBtnPins[i]) != ESP_OK) {
                ok = false;
            }
            gpio_intr_disable(kBtnPins[i]);
        }
        s_btn_isr_ready = ok;
    }

    init_battery_adc();
    muse_power_t boot_pwr;
    (void)read_power(&boot_pwr);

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

    if (!s_reset_watch_timer) {
        const esp_timer_create_args_t rst_args = {
            .callback = note4_reset_chord_watchdog_cb,
            .arg = NULL,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "note4_rst_wd",
            .skip_unhandled_events = true,
        };
        if (esp_timer_create(&rst_args, &s_reset_watch_timer) == ESP_OK) {
            set_reset_watchdog_enabled(true);
        }
    }

    return ESP_OK;
}

static esp_err_t audio_init(esp_codec_dev_handle_t *spk, esp_codec_dev_handle_t *mic)
{
    set_audio_rail(true);
    set_speaker_pa_hw(false);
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
        .addr = ES8311_CODEC_DEFAULT_ADDR,
        .bus_handle = s_i2c,
    };
    const audio_codec_ctrl_if_t *ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    const audio_codec_gpio_if_t *gpio_if = audio_codec_new_gpio();
    ESP_RETURN_ON_FALSE(data_if && ctrl_if && gpio_if, ESP_ERR_NO_MEM,
                        TAG, "codec interfaces");

    s_es_cfg = (es8311_codec_cfg_t){
        .ctrl_if = ctrl_if,
        .gpio_if = gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH,
        .pa_pin = -1,
        .use_mclk = true,
        .hw_gain = {
            .pa_voltage = 5.0f,
            .codec_dac_voltage = 3.3f,
        },
    };
    s_es8311_if = es8311_codec_new(&s_es_cfg);
    ESP_RETURN_ON_FALSE(s_es8311_if != NULL, ESP_FAIL, TAG, "ES8311 not responding");

    esp_codec_dev_cfg_t out_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = s_es8311_if,
        .data_if = data_if,
    };
    esp_codec_dev_cfg_t in_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN,
        .codec_if = s_es8311_if,
        .data_if = data_if,
    };
    *spk = esp_codec_dev_new(&out_cfg);
    *mic = esp_codec_dev_new(&in_cfg);
    return (*spk && *mic) ? ESP_OK : ESP_FAIL;
}

typedef struct {
    gpio_num_t pin;
    bool stable_pressed;
    bool raw_last;
    int64_t raw_changed_ms;
    int64_t pressed_at_ms;
    int64_t last_repeat_ms;
    bool repeat_fired;
} btn_tracker_t;

static btn_tracker_t s_btn_ok     = { NOTE4_PIN_BTN_OK,   false, false, 0, 0, 0, false };
static btn_tracker_t s_btn_gpio39 = { NOTE4_PIN_BTN_UP,   false, false, 0, 0, 0, false };
static btn_tracker_t s_btn_gpio18 = { NOTE4_PIN_BTN_DOWN, false, false, 0, 0, 0, false };

static bool s_chord_active = false;
static bool s_chord_fired = false;
static int64_t s_chord_start_ms = 0;

static bool s_reset_chord_active = false;
static int64_t s_reset_chord_start_ms = 0;
static bool s_standby_wake_consuming = false;
static bool s_face_sleep_ok_woke = false;
static bool s_last_seen_asleep = false;

static bool s_ptt_active = false;
static bool s_ok_waiting_second = false;
static bool s_ok_double_armed = false;
static bool s_ok_armed_immediate = false;
static int64_t s_ok_first_release_ms = 0;
static bool s_pending_talk_release = false;
static int s_pending_native_menu_pulse = 0;

void note4_board_request_native_menu(void)
{
    s_pending_native_menu_pulse = 2;
}

static bool button_is_busy_or_settling(const btn_tracker_t *b, int64_t now_ms)
{
    const bool raw_pressed = (gpio_get_level(b->pin) == 0);
    if (raw_pressed || b->stable_pressed || b->raw_last != b->stable_pressed) {
        return true;
    }
    if (b->raw_changed_ms > 0 && (now_ms - b->raw_changed_ms) < (BTN_DEBOUNCE_MS + 20)) {
        return true;
    }
    return false;
}

/*
 * `muse_board_t.wait_buttons`: called by `input_task` when `paused == true`
 * (asleep on battery, display paused, codecs resting). Arms GPIO low-level
 * wakeup on `OK` (GPIO0), `UP` (GPIO39), and `DOWN` (GPIO18) so the ESP32-S3
 * enters Automatic Light Sleep for up to `1 s` (or `10 s` during Wi-Fi nap)
 * and wakes in `< 1 ms` on any button touch.
 */
static void wait_buttons(int timeout_ms)
{
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    if (!s_btn_isr_ready ||
        s_ok_waiting_second ||
        s_pending_talk_release ||
        s_pending_native_menu_pulse > 0 ||
        s_standby_wake_consuming ||
        button_is_busy_or_settling(&s_btn_ok, now_ms) ||
        button_is_busy_or_settling(&s_btn_gpio39, now_ms) ||
        button_is_busy_or_settling(&s_btn_gpio18, now_ms)) {
        vTaskDelay(pdMS_TO_TICKS(10));
        return;
    }

    static const gpio_num_t kBtnPins[3] = {
        NOTE4_PIN_BTN_OK, NOTE4_PIN_BTN_UP, NOTE4_PIN_BTN_DOWN
    };
    s_btn_waiter = xTaskGetCurrentTaskHandle();
    esp_sleep_enable_gpio_wakeup();
    for (int i = 0; i < 3; ++i) {
        gpio_wakeup_enable(kBtnPins[i], GPIO_INTR_LOW_LEVEL);
        gpio_intr_enable(kBtnPins[i]);
    }
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(timeout_ms));
    for (int i = 0; i < 3; ++i) {
        gpio_intr_disable(kBtnPins[i]);
        gpio_wakeup_disable(kBtnPins[i]);
    }
}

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
            b->last_repeat_ms = now_ms;
            b->repeat_fired = false;
            *out_just_pressed = true;
        } else {
            *out_just_released = true;
            *out_held_ms = now_ms - b->pressed_at_ms;
        }
    } else if (b->stable_pressed) {
        *out_held_ms = now_ms - b->pressed_at_ms;
    }
}

static unsigned route_step_event(bool is_up)
{
    const note4_ui_event_t ev = is_up ? NOTE4_EV_UP_STEP : NOTE4_EV_DOWN_STEP;
    if (note4_companion_dispatch_event(ev)) {
        if (s_epd_worker) xTaskNotifyGive(s_epd_worker);
        return 0;
    }
    return is_up ? MUSE_BTN_UP : MUSE_BTN_DOWN;
}

static unsigned poll_buttons(void)
{
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    check_speaker_pa_idle_gate(now_ms);

    /* Synchronize system sleep transitions across FACE, TEXT, eBook & overlays */
    const bool sys_asleep = muse_state_asleep();
    if (sys_asleep != s_last_seen_asleep) {
        s_last_seen_asleep = sys_asleep;
        if (!sys_asleep) {
            s_sleep_settled = false;
            s_sleep_panel_armed = false;
            muse_pixel_set_sleeping(false);
            note4_nfc_set_power(true);
            if (!muse_wifi_connected()) {
                muse_wifi_apply();
            }
        }
        note4_companion_on_system_sleep_changed(sys_asleep);
        if (s_lvgl_task) xTaskNotifyGive(s_lvgl_task);
        if (s_epd_worker) xTaskNotifyGive(s_epd_worker);
    }

    unsigned muse_edges = 0;
    if (s_pending_talk_release) {
        muse_edges |= MUSE_BTN_TALK_RELEASE;
        s_pending_talk_release = false;
    }
    if (s_pending_native_menu_pulse == 2) {
        muse_edges |= MUSE_BTN_AUX_PRESS;
        s_pending_native_menu_pulse = 1;
    } else if (s_pending_native_menu_pulse == 1) {
        muse_edges |= MUSE_BTN_AUX_RELEASE;
        s_pending_native_menu_pulse = 0;
    }

    bool ok_dn = false, ok_up = false;
    bool p39_dn = false, p39_up = false;
    bool p18_dn = false, p18_up = false;
    int64_t ok_held = 0, p39_held = 0, p18_held = 0;

    sample_button(&s_btn_ok,     now_ms, &ok_dn,  &ok_up,  &ok_held);
    sample_button(&s_btn_gpio39, now_ms, &p39_dn, &p39_up, &p39_held);
    sample_button(&s_btn_gpio18, now_ms, &p18_dn, &p18_up, &p18_held);

    s_any_btn_held = s_btn_ok.stable_pressed || s_btn_gpio39.stable_pressed || s_btn_gpio18.stable_pressed;
    if (s_any_btn_held) {
        s_last_btn_touch_ms = now_ms;
    }
    if (ok_dn || p39_dn || p18_dn) {
        s_last_btn_touch_ms = now_ms;
        const bool was_standby = note4_companion_is_standby();
        const bool was_asleep = was_standby || sys_asleep;
        s_sleep_settled = false;
        s_sleep_panel_armed = false;
        muse_pixel_set_sleeping(false);
        note4_nfc_set_power(true);
        note4_companion_note_user_activity();
        if (was_standby) {
            (void)note4_companion_wake_from_standby();
        }
        muse_input_wake("note4 button");
        if (!muse_wifi_connected()) {
            muse_wifi_apply();
        }
#if CONFIG_MUSE_GADGET_BLE_AUDIO
        mg_ble_link_user("key");
#endif
        s_last_seen_asleep = false;
        if (s_lvgl_task) xTaskNotifyGive(s_lvgl_task);
        if (was_asleep) {
            if (ok_dn) {
                /* Wake Standby / sleeping screen immediately: 1x OK returns to active screen
                 * without flipping FACE <-> TEXT, while Hold OK (PTT), 2x OK (eBook), and
                 * UP+OK (Menu) all work directly on the waking press! */
                s_face_sleep_ok_woke = true;
            } else {
                s_standby_wake_consuming = true;
                s_btn_gpio39.repeat_fired = true;
                s_btn_gpio18.repeat_fired = true;
                return muse_edges;
            }
        }
    }
    if (s_standby_wake_consuming) {
        s_btn_gpio39.repeat_fired = true;
        s_btn_gpio18.repeat_fired = true;
        if (!s_btn_ok.stable_pressed && !s_btn_gpio39.stable_pressed && !s_btn_gpio18.stable_pressed) {
            s_standby_wake_consuming = false;
        }
        return muse_edges;
    }

    const note4_rotation_t rot = note4_companion_get_rotation();
    const bool swap_side_btns = (rot == NOTE4_ROT_180 || rot == NOTE4_ROT_270);

    btn_tracker_t *btn_up = swap_side_btns ? &s_btn_gpio18 : &s_btn_gpio39;
    btn_tracker_t *btn_dn = swap_side_btns ? &s_btn_gpio39 : &s_btn_gpio18;
    const bool up_just_up = swap_side_btns ? p18_up : p39_up;
    const int64_t up_held = swap_side_btns ? p18_held : p39_held;
    const bool dn_just_dn = swap_side_btns ? p39_dn : p18_dn;
    const int64_t dn_held = swap_side_btns ? p39_held : p18_held;

    /* 0. Hold UP + DOWN Chord (without OK) -> Clean Device Reset (650 ms) */
    if (!s_btn_ok.stable_pressed && !s_btn_ok.raw_last &&
        s_btn_gpio39.stable_pressed && s_btn_gpio18.stable_pressed) {
        if (!s_reset_chord_active) {
            s_reset_chord_active = true;
            s_reset_chord_start_ms = now_ms;
            s_btn_gpio39.repeat_fired = true;
            s_btn_gpio18.repeat_fired = true;
            set_status_led(true);
        }
        if ((now_ms - s_reset_chord_start_ms) >= BTN_CHORD_RESET_MS) {
            note4_trigger_soft_reset();
        }
        return muse_edges;
    }
    if (s_reset_chord_active) {
        s_btn_gpio39.repeat_fired = true;
        s_btn_gpio18.repeat_fired = true;
        if (!s_btn_gpio39.stable_pressed && !s_btn_gpio18.stable_pressed) {
            s_reset_chord_active = false;
            set_status_led(false);
        }
        return muse_edges;
    }

    /* 1. Hold UP + OK Chord -> Unified Menu */
    if (s_btn_ok.stable_pressed && btn_up->stable_pressed) {
        if (!s_chord_active) {
            s_chord_active = true;
            s_chord_fired = false;
            s_chord_start_ms = now_ms;
            s_ok_waiting_second = false;
            s_ok_double_armed = false;
            s_ok_armed_immediate = false;
            s_btn_gpio39.repeat_fired = true;
            s_btn_gpio18.repeat_fired = true;
            if (s_ptt_active) {
                s_ptt_active = false;
                set_status_led(false);
                muse_edges |= MUSE_BTN_TALK_RELEASE;
            }
        }
        if (!s_chord_fired && (now_ms - s_chord_start_ms) >= BTN_CHORD_MENU_MS) {
            s_chord_fired = true;
            set_status_led(true);
            (void)note4_companion_dispatch_event(NOTE4_EV_MENU_CHORD);
        }
        return muse_edges;
    }

    if (s_chord_active) {
        s_btn_gpio39.repeat_fired = true;
        s_btn_gpio18.repeat_fired = true;
        s_ok_armed_immediate = false;
        if (!s_btn_ok.stable_pressed && !btn_up->stable_pressed && !btn_dn->stable_pressed) {
            s_chord_active = false;
            s_chord_fired = false;
            set_status_led(false);
        }
        return muse_edges;
    }

    /* 2. Front OK Button: Menu Confirm vs 2x Mode Toggle vs 1x Face/Text vs Hold Push-to-Talk */
    const bool native_menu = note4_companion_is_native_menu_active() || muse_menu_is_open();
    const bool immediate_ok = note4_companion_wants_immediate_ok();
    if (immediate_ok) {
        s_ok_waiting_second = false;
        s_ok_double_armed = false;
        if (ok_dn && !btn_up->raw_last && !btn_up->stable_pressed) {
            s_ok_armed_immediate = true;
        }
        if (ok_up) {
            if (s_ok_armed_immediate && ok_held < 1500) {
                s_ok_armed_immediate = false;
                (void)note4_companion_dispatch_event(NOTE4_EV_OK_CLICK);
            } else {
                s_ok_armed_immediate = false;
            }
        }
    } else {
        s_ok_armed_immediate = false;
        if (ok_dn) {
            if (s_ok_waiting_second && (now_ms - s_ok_first_release_ms) <= BTN_DBLCLICK_GAP_MS) {
                s_ok_double_armed = true;
                s_ok_waiting_second = false;
            }
        }

        if (s_btn_ok.stable_pressed && !s_ok_double_armed && !btn_up->stable_pressed) {
            if (!native_menu && ok_held >= BTN_PTT_HOLD_MS) {
                if (!s_ptt_active) {
                    if (note4_companion_get_mode() == NOTE4_MODE_EBOOK) {
                        note4_companion_notify_ebook_ptt_started();
                    } else {
                        if (note4_companion_is_image_shown()) {
                            note4_companion_dismiss_image();
                        }
                        if (note4_companion_is_agent_card_shown()) {
                            note4_agent_clear_overlay();
                        }
                    }
                    s_face_sleep_ok_woke = false;
                    s_ptt_active = true;
                    s_ok_waiting_second = false;
                    set_status_led(true);
                    muse_edges |= MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_HELD;
                    if (s_epd_worker) xTaskNotifyGive(s_epd_worker);
                } else {
                    muse_edges |= MUSE_BTN_TALK_HELD;
                }
            }
        }

        if (ok_up) {
            if (s_ptt_active) {
                s_ptt_active = false;
                set_status_led(false);
                muse_edges |= MUSE_BTN_TALK_RELEASE;
                if (s_epd_worker) xTaskNotifyGive(s_epd_worker);
            } else if (s_ok_double_armed) {
                s_face_sleep_ok_woke = false;
                s_ok_double_armed = false;
                (void)note4_companion_dispatch_event(NOTE4_EV_OK_DOUBLE);
            } else if (native_menu) {
                s_ok_waiting_second = false;
                muse_edges |= MUSE_BTN_ENTER;
            } else {
                s_ok_waiting_second = true;
                s_ok_first_release_ms = now_ms;
            }
        }

        if (s_ok_waiting_second && !s_btn_ok.stable_pressed &&
            (now_ms - s_ok_first_release_ms) > BTN_DBLCLICK_GAP_MS) {
            s_ok_waiting_second = false;
            if (s_face_sleep_ok_woke &&
                !note4_companion_is_image_shown() &&
                !note4_companion_is_agent_card_shown() &&
                !note4_companion_is_prompt_shown()) {
                /* 1x OK woke sleeping screen back to active view without flipping FACE <-> TEXT */
                s_face_sleep_ok_woke = false;
            } else {
                s_face_sleep_ok_woke = false;
                if (!note4_companion_dispatch_event(NOTE4_EV_OK_CLICK)) {
                    if (native_menu) {
                        muse_edges |= MUSE_BTN_ENTER;
                    } else {
                        muse_edges |= MUSE_BTN_TALK_PRESS | MUSE_BTN_ENTER;
                        s_pending_talk_release = true;
                    }
                }
            }
        }
    }

    /* 3. Side UP / DOWN Buttons */
    if (!s_btn_ok.stable_pressed && !s_btn_ok.raw_last) {
        const bool menu_mode = note4_companion_is_menu_open() || note4_companion_is_prompt_shown() || native_menu;
        const int64_t repeat_iv =
            (note4_companion_is_page_scroll_mode() && !immediate_ok)
                ? BTN_REPEAT_PAGE_MS
                : BTN_REPEAT_VOL_MS;

        if (!menu_mode && btn_up->stable_pressed && up_held >= BTN_REPEAT_DELAY_MS) {
            if (!btn_up->repeat_fired || (now_ms - btn_up->last_repeat_ms) >= repeat_iv) {
                btn_up->repeat_fired = true;
                btn_up->last_repeat_ms = now_ms;
                muse_edges |= route_step_event(true);
            }
        } else if (up_just_up && !btn_up->repeat_fired) {
            muse_edges |= route_step_event(true);
        }

        if (dn_just_dn) {
            btn_dn->last_repeat_ms = now_ms;
            muse_edges |= route_step_event(false);
        } else if (!menu_mode && btn_dn->stable_pressed && dn_held >= BTN_REPEAT_DELAY_MS &&
                   (now_ms - btn_dn->last_repeat_ms) >= repeat_iv) {
            btn_dn->repeat_fired = true;
            btn_dn->last_repeat_ms = now_ms;
            muse_edges |= route_step_event(false);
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
    .flat_menu_hints = true,
    .diagonal_in = 4.2f,
    .talk_button = "Front OK",
    .aux_button = "Side Up/Down",
    .wake_button = "Front OK",
    .power_button = "UP+DN:Reset | Menu:Power Off",
    .talk_hint = { LV_ALIGN_BOTTOM_MID, 0, -10 },
    .frame_ms = 100,
    .speaker_speech_chain = true,
    .init = board_init,
    .safe_key = safe_key,
    .display_start = display_start,
    .display_lock = display_lock,
    .display_unlock = display_unlock,
    .set_brightness = set_brightness,
    .set_rotation = set_rotation,
    .display_pause = display_pause,
    .audio_init = audio_init,
    .audio_power = board_audio_power,
    .codec_power = board_codec_power,
    .i2s_dma_desc = MUSE_AUDIO_DMA_LIVE_DESC,
    .i2s_dma_frames = MUSE_AUDIO_DMA_LIVE_FRAMES,
    .i2s_ready_at_init = true,
    .mic_slot = 0,
    .poll_buttons = poll_buttons,
    .wait_buttons = wait_buttons,
    .read_power = read_power,
    .charged = MUSE_CHARGED_DONE,
    .power_off = perform_hardware_power_off,
    .battery_shutdown_mv = 3300,
};

const muse_board_t *muse_board_get(void)
{
    return &s_board;
}
