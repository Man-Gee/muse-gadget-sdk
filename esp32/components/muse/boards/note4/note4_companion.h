/*
 * ZecTrix NOTE4 Unified Mode, Menu, Transcript & EPUB Companion Controller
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
    NOTE4_MODE_MUSE = 0,
    NOTE4_MODE_EBOOK = 1,
} note4_primary_mode_t;

typedef enum {
    NOTE4_EV_UP_STEP = 0,   /* Orientation-mapped UP (or LEFT in vertical 90/270) */
    NOTE4_EV_DOWN_STEP,     /* Orientation-mapped DOWN (or RIGHT in vertical 90/270) */
    NOTE4_EV_OK_CLICK,      /* Single click of front OK button */
    NOTE4_EV_OK_DOUBLE,     /* Double click of front OK button -> toggle Muse <-> eBook */
    NOTE4_EV_MENU_CHORD,    /* Hold UP + OK chord -> open / close Unified Menu */
} note4_ui_event_t;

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

/* Callback registered by board_zectrix_note4.c for rotation & power-off hardware hooks */
typedef void (*note4_rotation_apply_cb_t)(note4_rotation_t rot);
typedef void (*note4_power_off_cb_t)(void);

void note4_companion_sync_boot_rotation(void);
esp_err_t note4_companion_init(note4_epd_handle_t epd,
                               note4_rotation_apply_cb_t rot_cb,
                               note4_power_off_cb_t power_off_cb);
esp_err_t note4_companion_ensure_storage(void);

void note4_companion_update_power_cache(int pct, int mv, bool charging, bool full);

note4_rotation_t note4_companion_get_rotation(void);
void note4_companion_set_rotation(note4_rotation_t rot, bool refresh_screen);
note4_rotation_t note4_companion_cycle_rotation(bool refresh_screen);

/* Mode & screen ownership queries */
note4_primary_mode_t note4_companion_get_mode(void);
void note4_companion_set_mode(note4_primary_mode_t mode, bool force_full_refresh);
void note4_companion_toggle_mode(void);

/* True whenever eBook mode is active (used to silence speaker PA in eBook mode) */
bool note4_companion_is_active(void);

/* True whenever our 1bpp canvas (eBook, Unified Menu, Info Card, or Muse Transcript view)
 * currently owns the SSD2683 panel instead of raw LVGL flushes. */
bool note4_companion_owns_screen(void);

/* True when a discrete menu/dialog is open where single OK confirms immediately */
bool note4_companion_wants_immediate_ok(void);
/* True when a menu/dialog is open where UP/DOWN must step 1 item without hold auto-repeat */
bool note4_companion_is_menu_open(void);
/* True when UP/DOWN currently scrolls eBook/Conversation/InfoCard pages (420 ms repeat) */
bool note4_companion_is_page_scroll_mode(void);
bool note4_companion_is_native_menu_active(void);

/* Transcript visibility queries (for FACE and TEXT layouts & BLE subtitles) */
bool note4_companion_should_show_user_transcript(void);
bool note4_companion_should_show_agent_transcript(void);

/* Agent image state queries & dismissal helper */
bool note4_companion_is_image_shown(void);
void note4_companion_dismiss_image(void);

/* Unified button event handler (non-blocking; renders & refreshes on epd_worker_task).
 * Returns true if consumed by NOTE4 UI; false to pass to Muse LVGL. */
bool note4_companion_dispatch_event(note4_ui_event_t ev);

/* Worker service called strictly on epd_worker_task (internal SRAM stack):
 * flushes deferred NVS/LittleFS writes, polls live Muse state, and
 * populates `out_canvas` + `out_force_full` when a 1bpp companion frame is due. */
bool note4_companion_service_worker(note4_canvas_t *out_canvas, bool *out_force_full);
void note4_companion_poll_muse_transcript(void);

/* Volume adjust helper for Muse mode UP/DOWN taps & holds (`delta_pct` e.g. +5 or -5) */
void note4_companion_adjust_volume(int delta_pct);

/* Live hooks called from patched Muse SDK files */
void note4_companion_on_user_transcript(const char *utf8_text, bool is_final);
void note4_companion_on_agent_transcript(const char *utf8_text);
void note4_companion_on_agent_message(const char *msg_id, const char *utf8_text, bool is_final);
void note4_companion_on_ble_subs_words(uint16_t reply_id,
                                       uint8_t flags,
                                       uint32_t char_offset,
                                       const char *chunk_utf8);
void note4_companion_notify_muse_image(bool active, int duration_ms);

/* Muse Agent gadget command handlers (`display.show_markdown`, `display.show_text`, `device.set_mode`) */
bool note4_agent_show_markdown(const char *title, const char *markdown_utf8, bool save_memo);
bool note4_agent_show_text(const char *title, const char *text, bool save_memo);
void note4_agent_clear_overlay(void);
bool note4_agent_set_mode(const char *mode_str);

/* Legacy / HTTP Portal & CLI hooks (thread-safe) */
void note4_companion_enter_reader(void);
void note4_companion_exit_to_muse(void);
void note4_companion_select_book(const char *path, bool reset_to_start);
void note4_companion_notify_book_deleted(const char *path);
void note4_companion_set_memo(const char *utf8_memo, bool switch_to_desk_view);
void note4_companion_notify_network_change(void);
void note4_companion_get_status(note4_companion_status_t *out_status);

void note4_companion_record_muse_canvas(const note4_canvas_t *muse_canvas);
size_t note4_companion_capture_bmp(uint8_t *out_bmp, size_t capacity);

#ifdef __cplusplus
}
#endif

#endif  /* NOTE4_COMPANION_H_ */
