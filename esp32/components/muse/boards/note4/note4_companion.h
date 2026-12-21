/*
 * ZecTrix NOTE4 Companion Mode Controller
 * (EPUB/TXT/MD Reader, Bookmarks, TOC, Library, Desk Clock/Memo, Focus Timer)
 */
#ifndef NOTE4_COMPANION_H_
#define NOTE4_COMPANION_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "note4_canvas_rot.h"
#include "note4_epd_ssd2683.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NOTE4_INPUT_UP_SHORT = 0,
    NOTE4_INPUT_DOWN_SHORT,
    NOTE4_INPUT_OK_SHORT,
    NOTE4_INPUT_UP_LONG,     /* Global 0/90/180/270° rotation cycle */
    NOTE4_INPUT_DOWN_MEDIUM, /* 1.1..2.8s hold: toggle 1x/2x font scale or back */
    NOTE4_INPUT_OK_LONG,     /* 1.0s hold: open Reader / Desk Quick Menu */
} note4_input_event_t;

typedef struct {
    bool companion_active;
    int battery_pct;
    int battery_mv;
    bool charging;
    bool charge_full;
    int rotation_deg;
    char active_book_path[96];
    char book_title[64];
    int chapter_index;
    int chapter_total;
    char memo_preview[256];
} note4_companion_status_t;

/**
 * Initialize NVS preferences, LittleFS `/files` mount, saved rotation/font/book
 * state, and periodic background timer (for Desk Clock & Pomodoro updates).
 */
esp_err_t note4_companion_init(note4_epd_handle_t epd);

/**
 * Ensure LittleFS `"files"` partition is mounted at `"/files"`.
 */
esp_err_t note4_companion_ensure_storage(void);

/**
 * Update cached battery telemetry from `board_zectrix_note4.c`.
 */
void note4_companion_update_power_cache(int pct, int mv, bool charging, bool full);

/**
 * Current persisted rotation (`0..3` -> `0/90/180/270°`).
 */
note4_rotation_t note4_companion_get_rotation(void);
void note4_companion_set_rotation(note4_rotation_t rot, bool refresh_screen);
note4_rotation_t note4_companion_cycle_rotation(bool refresh_screen);

/**
 * Enter or exit Companion/Reader mode. While active, Muse LVGL flushes are
 * paused so the Reader/Desk canvas owns the SSD2683 panel cleanly.
 */
void note4_companion_enter_reader(void);
void note4_companion_exit_to_muse(void);
bool note4_companion_is_active(void);

/**
 * Dispatch a decoded button gesture while Companion mode is active.
 * Returns `false` if the user exited back to Muse mode.
 */
bool note4_companion_handle_input(note4_input_event_t ev);

/**
 * HTTP Portal & CLI hooks (thread-safe).
 */
void note4_companion_select_book(const char *path, bool reset_to_start);
void note4_companion_notify_book_deleted(const char *path);
void note4_companion_set_memo(const char *utf8_memo, bool switch_to_desk_view);
void note4_companion_notify_network_change(void);
void note4_companion_get_status(note4_companion_status_t *out_status);

/**
 * Record the latest Muse LVGL logical canvas (when Muse mode is active) and
 * encode whichever canvas is currently visible on the SSD2683 as a 1bpp BMP.
 */
void note4_companion_record_muse_canvas(const note4_canvas_t *muse_canvas);
size_t note4_companion_capture_bmp(uint8_t *out_bmp, size_t capacity);

#ifdef __cplusplus
}
#endif

#endif  /* NOTE4_COMPANION_H_ */
