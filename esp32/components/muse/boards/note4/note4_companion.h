/*
 * ZecTrix NOTE4 Unified Mode, Proportional Companion UI, Rich Markdown Chat,
 * Persistent Card Stack, Interactive Prompts, Context-Aware eBook Reader,
 * Interactive Checklist, Two-Way NFC & Zero-Wake Battery-Saver Standby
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

struct cJSON;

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
    bool standby_active;
    int battery_pct;
    int battery_mv;
    bool charging;
    bool charge_full;
    int rotation_deg;
    int tz_offset_min;
    int standby_minutes;
    bool voice_boost_on;
    int chat_turn_count;
    char local_time_str[32];
    char active_book_path[96];
    char book_title[64];
    int chapter_index;
    int chapter_total;
    int page_index;
    int page_total;
    char memo_preview[384];
} note4_companion_status_t;

typedef void (*note4_rotation_apply_cb_t)(note4_rotation_t rot);
typedef void (*note4_power_off_cb_t)(void);

void note4_companion_sync_boot_rotation(void);
esp_err_t note4_companion_init(note4_epd_handle_t epd,
                               note4_rotation_apply_cb_t rot_cb,
                               note4_power_off_cb_t power_off_cb);
esp_err_t note4_companion_ensure_storage(void);
bool note4_companion_has_ext_book_storage(void);

void note4_companion_update_power_cache(int pct, int mv, bool charging, bool full);

note4_rotation_t note4_companion_get_rotation(void);
void note4_companion_set_rotation(note4_rotation_t rot, bool refresh_screen);
note4_rotation_t note4_companion_cycle_rotation(bool refresh_screen);

/* Mode, Standby & Audio Gating queries */
note4_primary_mode_t note4_companion_get_mode(void);
void note4_companion_set_mode(note4_primary_mode_t mode, bool force_full_refresh);
void note4_companion_toggle_mode(void);

bool note4_companion_is_active(void);
bool note4_companion_is_text_layout(void);
bool note4_companion_has_pending_render(void);
bool note4_companion_has_pending_work(void);
uint32_t note4_companion_recommended_worker_wait_ms(void);
bool note4_companion_is_agent_card_shown(void);
bool note4_companion_is_prompt_shown(void);
bool note4_companion_should_mute_pa(void);
bool note4_companion_owns_screen(void);
bool note4_companion_is_standby(void);
bool note4_companion_enter_sleep_standby(void);
void note4_companion_on_system_sleep_changed(bool asleep);
void note4_companion_note_user_activity(void);
bool note4_companion_wake_from_standby(void);
bool note4_companion_is_turn_busy(void);

bool note4_companion_wants_immediate_ok(void);
bool note4_companion_is_menu_open(void);
bool note4_companion_is_page_scroll_mode(void);
bool note4_companion_is_native_menu_active(void);
bool note4_companion_is_hd_gray4_enabled(void);

/* Hardware SSD2683 refresh stage & committed framebuffer hooks */
void note4_companion_on_epd_refresh_begin(const char *refresh_type);
void note4_companion_on_epd_refresh_committed(bool ok,
                                              const char *refresh_type,
                                              const uint8_t *committed_2bpp,
                                              size_t len,
                                              const char *err_name);

/* Transcript visibility & unified FACE caption provider */
bool note4_companion_should_show_user_transcript(void);
bool note4_companion_should_show_agent_transcript(void);
bool note4_companion_get_face_caption(const char *live_muse_caption,
                                      int muse_mode,
                                      bool activity_busy,
                                      const char *activity_text,
                                      int max_width_px,
                                      int max_lines,
                                      char *out_utf8,
                                      size_t out_cap);

/* Agent image state queries & dismissal helper */
bool note4_companion_is_image_shown(void);
void note4_companion_dismiss_image(void);

/* Context-Aware eBook Push-to-Talk helpers */
void note4_companion_notify_ebook_ptt_started(void);
size_t note4_companion_build_ebook_context(char *out_utf8, size_t cap);

/* Unified button event handler (non-blocking) */
bool note4_companion_dispatch_event(note4_ui_event_t ev);

/* Worker service called strictly on epd_worker_task (internal SRAM stack).
 * Sets `*out_enter_standby_poweroff = true` when SSD2683 GPIO6 should power down after refresh. */
bool note4_companion_service_worker_ex(note4_canvas_t *out_canvas,
                                       bool *out_force_full,
                                       bool *out_enter_standby_poweroff);
bool note4_companion_service_worker(note4_canvas_t *out_canvas, bool *out_force_full);
void note4_companion_poll_muse_transcript(void);

void note4_companion_adjust_volume(int delta_pct);

/* Live hooks called from Muse SDK files */
void note4_companion_on_user_transcript(const char *utf8_text, bool is_final);
void note4_companion_on_agent_transcript(const char *utf8_text);
void note4_companion_on_agent_message(const char *msg_id, const char *utf8_text, bool is_final);
void note4_companion_on_ble_subs_words(uint16_t reply_id,
                                       uint8_t flags,
                                       uint32_t char_offset,
                                       const char *chunk_utf8);
void note4_companion_notify_muse_image(bool active, int duration_ms);

/* Muse Agent v5 structured command & telemetry interface */
bool note4_agent_handles_command(const char *command);
struct cJSON *note4_agent_handle_command(const char *command,
                                         struct cJSON *params,
                                         const char *request_id,
                                         uint64_t session_generation);
void note4_agent_augment_health_json(struct cJSON *health);
void note4_agent_on_result_ack(const char *request_id, bool sent_ok);
void note4_agent_notify_external_display(const char *source_cmd, const char *content_ref);
bool note4_agent_check_side_effect_envelope(const char *command,
                                            struct cJSON *params,
                                            const char *request_id,
                                            uint64_t session_generation,
                                            struct cJSON **out_early_reply);

/* Legacy direct C helpers preserved for HTTP portal & compatibility */
bool note4_agent_show_markdown(const char *title, const char *markdown_utf8, bool save_memo);
bool note4_agent_show_text(const char *title, const char *text, bool save_memo);
void note4_agent_clear_overlay(void);
bool note4_agent_set_mode(const char *mode_str);
bool note4_agent_get_ebook_page(char *out_title, size_t title_cap,
                                char *out_chapter, size_t chap_cap,
                                int *out_ch_idx, int *out_ch_total,
                                int *out_pg_idx, int *out_pg_total,
                                char *out_excerpt, size_t excerpt_cap);
bool note4_agent_save_ebook_note(const char *title,
                                 const char *markdown_utf8,
                                 bool open_in_reader,
                                 char *out_saved_path,
                                 size_t path_cap);
size_t note4_agent_get_memo(char *out_utf8, size_t cap);
bool note4_agent_update_memo(const char *markdown_utf8, bool append, bool show_on_screen);

/* HTTP Web Portal & RTC / Config hooks */
void note4_companion_enter_reader(void);
void note4_companion_exit_to_muse(void);
void note4_companion_select_book(const char *path, bool reset_to_start);
void note4_companion_notify_book_deleted(const char *path);
void note4_companion_set_memo(const char *utf8_memo, bool switch_to_desk_view);
void note4_companion_set_clock_config(int64_t unix_epoch_sec, int tz_offset_min, int standby_minutes);
size_t note4_companion_export_chat_markdown(char *out_utf8, size_t cap);
void note4_companion_notify_network_change(void);
void note4_companion_get_status(note4_companion_status_t *out_status);

void note4_companion_record_muse_canvas(const note4_canvas_t *muse_canvas);
size_t note4_companion_capture_bmp(uint8_t *out_bmp, size_t capacity);

#ifdef __cplusplus
}
#endif

#endif  /* NOTE4_COMPANION_H_ */
