/*
 * ZecTrix NOTE4 v5 Home Link Command Router, Envelope/Idempotency Handler,
 * Async Render-Commit Responder, Framebuffer Readback, Card/Prompt/Event APIs,
 * Notification Policy, eBook Library Management & Truthful Presence/Battery Diagnostics.
 */
#include "note4_companion.h"
#include "note4_companion_bridge.h"
#include "note4_http_server.h"
#include "note4_store.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "sdkconfig.h"

extern "C" {
#include "muse_ble.h"
#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
#include "muse_call.h"
#endif
#include "muse_input.h"
#include "muse_link.h"
#include "muse_settings.h"
#include "muse_state.h"
#include "muse_voice.h"
#include "muse_wifi.h"

/* noise_control.h public C hooks */
typedef uint64_t noise_ctrl_session_generation_t;
bool noise_ctrl_is_connected(void);
bool noise_ctrl_is_running(void);
uint32_t noise_ctrl_session_live(void);
void noise_ctrl_send_command_result(noise_ctrl_session_generation_t session_generation,
                                    const char *request_id,
                                    cJSON *result);
cJSON *noise_ctrl_device_health_json(bool for_bug_report);

/* board_zectrix_note4.c & muse_input.c helpers */
bool note4_input_is_wifi_napping(void);
bool note4_board_copy_committed_2bpp(uint8_t *out_2bpp, size_t cap);
void note4_board_get_power_diag(int *out_raw_adc,
                                int *out_raw_mv,
                                int *out_filt_mv,
                                int *out_pct,
                                bool *out_efuse_cal,
                                int64_t *out_sample_age_ms);
void note4_board_notify_epd(void);
}

namespace {

const char *TAG = "note4_cmd";

bool s_cb_registered = false;
uint32_t s_last_seen_session_live = 0;
uint32_t s_session_transitions = 0;
int64_t s_last_session_connected_ms = 0;
int64_t s_last_cmd_received_ms = 0;
int64_t s_last_cmd_acked_ms = 0;

void CopyStr(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    const size_t n = std::min(std::strlen(src), cap - 1);
    std::memcpy(dst, src, n);
    dst[n] = '\0';
}

const char *ResetReasonStr(esp_reset_reason_t r)
{
    switch (r) {
        case ESP_RST_POWERON:   return "power_on";
        case ESP_RST_SW:        return "software_reset";
        case ESP_RST_PANIC:     return "exception_panic";
        case ESP_RST_INT_WDT:   return "interrupt_watchdog";
        case ESP_RST_TASK_WDT:  return "task_watchdog";
        case ESP_RST_WDT:       return "other_watchdog";
        case ESP_RST_DEEPSLEEP: return "deep_sleep_wake";
        case ESP_RST_BROWNOUT:  return "brownout";
        case ESP_RST_USB:       return "usb_peripheral";
        default:                return "other";
    }
}

const char *MuseModeStr(muse_mode_t m)
{
    switch (m) {
        case MUSE_MODE_BOOT:      return "boot";
        case MUSE_MODE_IDLE:      return "idle";
        case MUSE_MODE_LISTENING: return "listening";
        case MUSE_MODE_THINKING:  return "thinking";
        case MUSE_MODE_SPEAKING:  return "speaking";
        case MUSE_MODE_ERROR:     return "error";
        default:                  return "idle";
    }
}

void RefreshSessionTelemetry()
{
    const uint32_t live = noise_ctrl_session_live();
    if (live != s_last_seen_session_live) {
        s_last_seen_session_live = live;
        ++s_session_transitions;
        if (live != 0) {
            s_last_session_connected_ms = note4::CurrentUptimeMs();
        }
    }
}

cJSON *MakeOkPayload(cJSON *payload)
{
    cJSON *res = cJSON_CreateObject();
    if (!payload) payload = cJSON_CreateObject();
    cJSON_AddBoolToObject(res, "ok", true);
    cJSON_AddItemToObject(res, "payload", payload);
    return res;
}

cJSON *MakeStructuredError(const char *code, const char *message, cJSON *extra_payload = nullptr)
{
    cJSON *res = cJSON_CreateObject();
    cJSON_AddBoolToObject(res, "ok", false);
    cJSON *payload = extra_payload ? extra_payload : cJSON_CreateObject();
    cJSON_AddStringToObject(payload, "error_code", code ? code : "error");
    cJSON_AddStringToObject(payload, "error_message", message ? message : "command failed");
    cJSON_AddItemToObject(res, "payload", payload);

    cJSON *err = cJSON_CreateObject();
    char combined[160];
    std::snprintf(combined, sizeof(combined), "[%s] %s",
                  code ? code : "error",
                  message ? message : "command failed");
    cJSON_AddStringToObject(err, "code", code ? code : "error");
    cJSON_AddStringToObject(err, "message", combined);
    cJSON_AddItemToObject(res, "error", err);
    return res;
}

cJSON *MakeAsyncPlaceholder()
{
    cJSON *res = cJSON_CreateObject();
    cJSON_AddBoolToObject(res, "_async", true);
    return res;
}

const cJSON *UnwrapParamsObject(const cJSON *params)
{
    if (!cJSON_IsObject(params)) return params;
    const cJSON *sub = cJSON_GetObjectItem(params, "params");
    if (cJSON_IsObject(sub)) return sub;
    sub = cJSON_GetObjectItem(params, "arguments");
    if (cJSON_IsObject(sub)) return sub;
    return params;
}

const char *GetStrOpt(const cJSON *obj, const char *k1, const char *k2 = nullptr)
{
    if (!cJSON_IsObject(obj)) return nullptr;
    const char *v = cJSON_GetStringValue(cJSON_GetObjectItem(obj, k1));
    if (!v && k2) v = cJSON_GetStringValue(cJSON_GetObjectItem(obj, k2));
    return (v && v[0] != '\0') ? v : nullptr;
}

int64_t GetInt64Opt(const cJSON *obj, const char *key, int64_t def_val)
{
    if (!cJSON_IsObject(obj)) return def_val;
    const cJSON *it = cJSON_GetObjectItem(obj, key);
    if (cJSON_IsNumber(it)) return static_cast<int64_t>(it->valuedouble);
    return def_val;
}

bool GetBoolOpt(const cJSON *obj, const char *key, bool def_val)
{
    if (!cJSON_IsObject(obj)) return def_val;
    const cJSON *it = cJSON_GetObjectItem(obj, key);
    if (cJSON_IsBool(it)) return cJSON_IsTrue(it);
    return def_val;
}

note4::CommandEnvelope ParseEnvelope(const cJSON *raw_params,
                                     const char *request_id,
                                     uint64_t session_generation,
                                     const char *default_prefix)
{
    const cJSON *p = UnwrapParamsObject(raw_params);
    const cJSON *env_obj = cJSON_IsObject(p) ? cJSON_GetObjectItem(p, "envelope") : nullptr;
    auto pick_str = [&](const char *k1, const char *k2 = nullptr) -> const char * {
        const char *v = GetStrOpt(env_obj, k1, k2);
        if (!v) v = GetStrOpt(p, k1, k2);
        if (!v && raw_params != p) v = GetStrOpt(raw_params, k1, k2);
        return v;
    };
    auto pick_i64 = [&](const char *k) -> int64_t {
        int64_t v = GetInt64Opt(env_obj, k, -1);
        if (v < 0) v = GetInt64Opt(p, k, -1);
        if (v < 0 && raw_params != p) v = GetInt64Opt(raw_params, k, -1);
        return v < 0 ? 0 : v;
    };

    note4::CommandEnvelope env{};
    CopyStr(env.request_id, sizeof(env.request_id), request_id ? request_id : "");
    env.session_generation = session_generation;

    const char *cid = pick_str("command_id", "cmd_id");
    const char *idem = pick_str("idempotency_key", "idem_key");
    const char *cnt = pick_str("content_id", "card_id");

    if (cid && note4::ValidateSafeId(cid, 47)) {
        CopyStr(env.command_id, sizeof(env.command_id), cid);
        env.caller_supplied_id = true;
    } else {
        const std::string gen = note4::GetStore().NextGeneratedId(default_prefix ? default_prefix : "cmd");
        CopyStr(env.command_id, sizeof(env.command_id), gen.c_str());
    }

    if (idem && note4::ValidateSafeId(idem, 47)) {
        CopyStr(env.idempotency_key, sizeof(env.idempotency_key), idem);
        env.caller_supplied_id = true;
    } else if (env.caller_supplied_id) {
        CopyStr(env.idempotency_key, sizeof(env.idempotency_key), env.command_id);
    }

    if (cnt && note4::ValidateSafeId(cnt, 47)) {
        CopyStr(env.content_id, sizeof(env.content_id), cnt);
    }

    env.issued_at = pick_i64("issued_at");
    env.expires_at = pick_i64("expires_at");
    const int64_t ttl_s = pick_i64("ttl_s");
    const int64_t now_ep = note4::CurrentEpochSec();
    if (env.expires_at == 0 && ttl_s > 0 && now_ep > 0) {
        env.expires_at = now_ep + ttl_s;
    }
    env.queued_store_forward = GetBoolOpt(env_obj, "queued", GetBoolOpt(p, "queued", false));
    return env;
}

cJSON *TransactionToJson(const note4::DisplayTransaction &tx)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "transaction_id", tx.transaction_id);
    cJSON_AddStringToObject(o, "command_id", tx.command_id);
    cJSON_AddStringToObject(o, "content_id", tx.content_id);
    cJSON_AddStringToObject(o, "source_command", tx.source_command);
    if (tx.title[0]) cJSON_AddStringToObject(o, "title", tx.title);
    cJSON_AddStringToObject(o, "stage", note4::RenderStageName(tx.stage));
    cJSON_AddBoolToObject(o, "displayed", tx.stage == note4::RenderStage::kDisplayed);
    cJSON_AddStringToObject(o, "refresh_type", tx.refresh_type);
    cJSON_AddStringToObject(o, "policy_disposition", tx.policy_disposition);
    if (tx.canonical_hash[0]) cJSON_AddStringToObject(o, "canonical_hash", tx.canonical_hash);
    if (tx.framebuffer_hash[0]) cJSON_AddStringToObject(o, "framebuffer_hash", tx.framebuffer_hash);
    cJSON_AddNumberToObject(o, "page", tx.page);
    cJSON_AddNumberToObject(o, "page_count", tx.page_count);
    cJSON_AddNumberToObject(o, "boot_id", tx.boot_id);
    cJSON_AddNumberToObject(o, "started_at", static_cast<double>(tx.started_at));
    cJSON_AddNumberToObject(o, "completed_at", static_cast<double>(tx.completed_at));
    cJSON_AddNumberToObject(o, "duration_ms",
                            static_cast<double>(tx.completed_ms >= tx.started_ms
                                                    ? (tx.completed_ms - tx.started_ms)
                                                    : 0));
    if (tx.superseded_by[0]) cJSON_AddStringToObject(o, "superseded_by", tx.superseded_by);
    if (tx.blocked_by[0]) cJSON_AddStringToObject(o, "blocked_by", tx.blocked_by);
    if (tx.error_code[0]) cJSON_AddStringToObject(o, "error_code", tx.error_code);
    if (tx.error_message[0]) cJSON_AddStringToObject(o, "error_message", tx.error_message);
    return o;
}

cJSON *OutcomeToJson(const note4::CommandOutcomeRecord &r, bool deduplicated = false)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "found", true);
    cJSON_AddStringToObject(o, "command_id", r.command_id);
    if (r.idempotency_key[0]) cJSON_AddStringToObject(o, "idempotency_key", r.idempotency_key);
    cJSON_AddStringToObject(o, "command", r.command);
    if (r.content_id[0]) cJSON_AddStringToObject(o, "content_id", r.content_id);
    if (r.transaction_id[0]) cJSON_AddStringToObject(o, "transaction_id", r.transaction_id);
    if (r.content_hash[0]) cJSON_AddStringToObject(o, "canonical_hash", r.content_hash);
    cJSON_AddStringToObject(o, "delivery_state", note4::DeliveryStateName(r.delivery_state));
    cJSON_AddStringToObject(o, "stage", note4::RenderStageName(r.render_stage));
    cJSON_AddStringToObject(o, "ack_state", note4::AckStateName(r.ack_state));
    cJSON_AddBoolToObject(o, "displayed", r.delivery_state == note4::DeliveryState::kDisplayed);
    cJSON_AddBoolToObject(o, "arrived_late", r.arrived_late);
    cJSON_AddBoolToObject(o, "queued_store_forward", r.queued_store_forward);
    cJSON_AddBoolToObject(o, "deduplicated", deduplicated);
    cJSON_AddNumberToObject(o, "retry_hits", r.retry_hits);
    cJSON_AddNumberToObject(o, "boot_id", r.boot_id);
    cJSON_AddNumberToObject(o, "received_at", static_cast<double>(r.received_at));
    cJSON_AddNumberToObject(o, "completed_at", static_cast<double>(r.completed_at));
    if (r.error_code[0]) cJSON_AddStringToObject(o, "error_code", r.error_code);
    if (r.error_message[0]) cJSON_AddStringToObject(o, "error_message", r.error_message);
    return o;
}

cJSON *CardToJson(const note4::InfoCard &c, const std::string &visible_card_id)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "card_id", c.card_id);
    if (c.source[0]) cJSON_AddStringToObject(o, "source", c.source);
    if (c.title[0]) cJSON_AddStringToObject(o, "title", c.title);
    cJSON_AddStringToObject(o, "priority", note4::CardPriorityName(c.priority));
    cJSON_AddBoolToObject(o, "pinned", c.pinned);
    cJSON_AddBoolToObject(o, "quiet_override", c.quiet_override);
    cJSON_AddBoolToObject(o, "visible", !visible_card_id.empty() && visible_card_id == c.card_id);
    cJSON_AddStringToObject(o, "content_hash", c.content_hash);
    cJSON_AddStringToObject(o, "render_state", note4::RenderStageName(c.render_state));
    cJSON_AddNumberToObject(o, "created_at", static_cast<double>(c.created_at));
    cJSON_AddNumberToObject(o, "updated_at", static_cast<double>(c.updated_at));
    cJSON_AddNumberToObject(o, "expires_at", static_cast<double>(c.expires_at));
    cJSON_AddNumberToObject(o, "page", c.page_index + 1);
    cJSON_AddNumberToObject(o, "page_count", c.page_count);
    cJSON_AddNumberToObject(o, "markdown_bytes", static_cast<double>(c.markdown.size()));
    if (c.prompt_id[0]) cJSON_AddStringToObject(o, "prompt_id", c.prompt_id);
    return o;
}

void OnDisplayTxComplete(const note4::DisplayTransaction &tx, void *ctx)
{
    (void)ctx;
    if (!tx.request_id[0] || tx.session_generation == 0) {
        return;
    }
    cJSON *payload = TransactionToJson(tx);
    cJSON *res = nullptr;
    if (tx.stage == note4::RenderStage::kFailed) {
        res = MakeStructuredError(
            tx.error_code[0] ? tx.error_code : "panel_refresh_failed",
            tx.error_message[0] ? tx.error_message : "e-paper refresh failed",
            payload);
    } else {
        /* Note: displayed, blocked, and superseded all succeeded at transport/command level
         * and carry explicit stage + blocked_by / superseded_by fields inside payload! */
        res = MakeOkPayload(payload);
    }
    note4::GetStore().MarkRequestAckState(tx.request_id, note4::AckState::kQueued);
    noise_ctrl_send_command_result(tx.session_generation, tx.request_id, res);
}

void EnsureCallbackRegistered()
{
    if (!s_cb_registered) {
        note4::GetStore().SetTxCompletionCallback(&OnDisplayTxComplete, nullptr);
        s_cb_registered = true;
    }
}

void PopulateTruthfulPresenceAndDiagnostics(cJSON *target)
{
    RefreshSessionTelemetry();
    const int64_t now_ep = note4::CurrentEpochSec();
    const int64_t now_ms = note4::CurrentUptimeMs();

    /* 1. Separated Presence Block (P0.0) */
    cJSON *pres = cJSON_CreateObject();

    muse_wifi_status_t ws{};
    muse_wifi_status(&ws);
    int rssi = 0;
    wifi_ap_record_t ap{};
    const bool has_rssi = (ws.state == MUSE_WIFI_CONNECTED && esp_wifi_sta_get_ap_info(&ap) == ESP_OK);
    if (has_rssi) rssi = ap.rssi;

    cJSON *pwifi = cJSON_CreateObject();
    cJSON_AddBoolToObject(pwifi, "enabled", muse_settings_wifi_on());
    cJSON_AddBoolToObject(pwifi, "napping", note4_input_is_wifi_napping());
    const char *wstate = note4_input_is_wifi_napping() ? "napping"
                       : (ws.state == MUSE_WIFI_CONNECTED) ? "connected"
                       : (ws.state == MUSE_WIFI_CONNECTING) ? "connecting" : "disconnected";
    cJSON_AddStringToObject(pwifi, "state", wstate);
    if (ws.ip[0]) cJSON_AddStringToObject(pwifi, "lan_ip", ws.ip);
    if (has_rssi) cJSON_AddNumberToObject(pwifi, "rssi_dbm", rssi);
    cJSON_AddItemToObject(pres, "wifi", pwifi);

    cJSON *pcmd = cJSON_CreateObject();
    const bool ctrl_conn = noise_ctrl_is_connected();
    cJSON_AddBoolToObject(pcmd, "online", ctrl_conn);
    cJSON_AddBoolToObject(pcmd, "running", noise_ctrl_is_running());
    cJSON_AddBoolToObject(pcmd, "link_req_ready", muse_link_req_ready());
    cJSON_AddNumberToObject(pcmd, "session_id", s_last_seen_session_live);
    cJSON_AddNumberToObject(pcmd, "session_transitions", s_session_transitions);
    if (s_last_session_connected_ms > 0) {
        cJSON_AddNumberToObject(pcmd, "last_connected_age_s",
                                static_cast<double>((now_ms - s_last_session_connected_ms) / 1000LL));
    }
    cJSON_AddItemToObject(pres, "command_session", pcmd);

    float m_secs = 0.0f;
    const muse_mode_t mm = muse_state_mode(&m_secs);
    muse_ble_status_t bs{};
    muse_ble_status(&bs);
    cJSON *pvoice = cJSON_CreateObject();
    cJSON_AddStringToObject(pvoice, "muse_mode", MuseModeStr(mm));
    cJSON_AddBoolToObject(pvoice, "wifi_voice_resting", muse_voice_resting());
    cJSON_AddBoolToObject(pvoice, "ble_connected", bs.state == MUSE_BLE_CONNECTED);
#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
    cJSON_AddBoolToObject(pvoice, "ble_live_call_active", muse_call_active());
#else
    cJSON_AddBoolToObject(pvoice, "ble_live_call_active", false);
#endif
    cJSON_AddItemToObject(pres, "voice_session", pvoice);

    cJSON *plast = cJSON_CreateObject();
    const auto recent = note4::GetStore().ListRecentOutcomes(1);
    if (!recent.empty()) {
        const auto &lr = recent[0];
        cJSON_AddStringToObject(plast, "last_command_id", lr.command_id);
        cJSON_AddStringToObject(plast, "last_command", lr.command);
        cJSON_AddStringToObject(plast, "delivery_state", note4::DeliveryStateName(lr.delivery_state));
        cJSON_AddStringToObject(plast, "ack_state", note4::AckStateName(lr.ack_state));
        cJSON_AddNumberToObject(plast, "received_at", static_cast<double>(lr.received_at));
    }
    if (s_last_cmd_received_ms > 0) {
        cJSON_AddNumberToObject(plast, "last_received_age_s",
                                static_cast<double>((now_ms - s_last_cmd_received_ms) / 1000LL));
    }
    if (s_last_cmd_acked_ms > 0) {
        cJSON_AddNumberToObject(plast, "last_acked_age_s",
                                static_cast<double>((now_ms - s_last_cmd_acked_ms) / 1000LL));
    }
    cJSON_AddItemToObject(pres, "last_command", plast);

    cJSON *psleep = cJSON_CreateObject();
    cJSON_AddBoolToObject(psleep, "asleep", muse_state_asleep());
    cJSON_AddBoolToObject(psleep, "standby_active", note4_companion_is_standby());
    cJSON_AddBoolToObject(psleep, "cpu_low_power", muse_input_cpu_low());
    cJSON_AddBoolToObject(psleep, "wifi_napping", note4_input_is_wifi_napping());
    cJSON_AddBoolToObject(psleep, "remote_wakeup_supported", false);
    cJSON_AddItemToObject(pres, "sleep_state", psleep);

    cJSON_AddItemToObject(target, "presence", pres);

    /* 2. Calibrated Battery Diagnostics (P1.2) */
    int raw_adc = -1, raw_mv = 0, filt_mv = 0, pct = -1;
    bool efuse_cal = false;
    int64_t sample_age_ms = -1;
    note4_board_get_power_diag(&raw_adc, &raw_mv, &filt_mv, &pct, &efuse_cal, &sample_age_ms);
    const muse_power_t pwr = muse_state_power();

    cJSON *bat = cJSON_CreateObject();
    cJSON_AddNumberToObject(bat, "voltage_mv", filt_mv > 0 ? filt_mv : pwr.battery_mv);
    cJSON_AddNumberToObject(bat, "raw_voltage_mv", raw_mv);
    cJSON_AddNumberToObject(bat, "raw_adc", raw_adc);
    cJSON_AddNumberToObject(bat, "percentage", pct >= 0 ? pct : pwr.battery_pct);
    cJSON_AddBoolToObject(bat, "charging", pwr.charging);
    cJSON_AddBoolToObject(bat, "charge_full", pwr.charge_done);
    cJSON_AddBoolToObject(bat, "usb_power", pwr.usb);
    cJSON_AddStringToObject(bat, "calibration_method",
                            efuse_cal ? "efuse_curve_fitting_2x_divider_lipo_11pt"
                                      : "nominal_vref_2x_divider_lipo_11pt");
    const char *pct_status = (raw_adc < 0) ? "uncalibrated"
                           : (sample_age_ms > 120000LL) ? "stale"
                           : (pwr.charging && !pwr.charge_done) ? "estimated"
                           : (efuse_cal ? "measured" : "estimated");
    cJSON_AddStringToObject(bat, "percentage_status", pct_status);
    cJSON_AddNumberToObject(bat, "sample_age_ms", static_cast<double>(sample_age_ms));
    const int eff_pct = pct >= 0 ? pct : pwr.battery_pct;
    const int eff_mv = filt_mv > 0 ? filt_mv : pwr.battery_mv;
    cJSON_AddBoolToObject(bat, "low_battery", !pwr.charging && ((eff_pct >= 0 && eff_pct <= 15) || (eff_mv > 0 && eff_mv <= 3600)));
    cJSON_AddBoolToObject(bat, "critical_battery", !pwr.charging && ((eff_pct >= 0 && eff_pct <= 5) || (eff_mv > 0 && eff_mv <= 3450)));
    cJSON_AddItemToObject(target, "battery", bat);

    /* 3. Memory, Dual-LittleFS Storage & Persistent Store Stats (P1.2) */
    note4_companion_ensure_storage();
    size_t f_tot = 0, f_used = 0, e_tot = 0, e_used = 0;
    (void)esp_littlefs_info("files", &f_tot, &f_used);
    if (note4_companion_has_ext_book_storage()) {
        (void)esp_littlefs_info("apps", &e_tot, &e_used);
    }
    const size_t comb_tot = f_tot + e_tot;
    const size_t comb_used = f_used + e_used;
    const size_t comb_free = (comb_tot > comb_used) ? (comb_tot - comb_used) : 0;

    cJSON *mem = cJSON_CreateObject();
    cJSON_AddNumberToObject(mem, "internal_ram_free", heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(mem, "internal_ram_largest_block", heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(mem, "psram_free", heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    cJSON_AddNumberToObject(mem, "psram_largest_block", heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
    cJSON_AddNumberToObject(mem, "littlefs_files_total", f_tot);
    cJSON_AddNumberToObject(mem, "littlefs_files_used", f_used);
    cJSON_AddNumberToObject(mem, "littlefs_books_ext_total", e_tot);
    cJSON_AddNumberToObject(mem, "littlefs_books_ext_used", e_used);
    cJSON_AddNumberToObject(mem, "book_storage_total", comb_tot);
    cJSON_AddNumberToObject(mem, "book_storage_free", comb_free);
    cJSON_AddBoolToObject(mem, "storage_full", comb_tot > 0 && comb_free < 65536);
    cJSON_AddItemToObject(target, "memory_and_storage", mem);

    const note4::StoreStats st = note4::GetStore().GetStats(now_ep);
    cJSON *stores = cJSON_CreateObject();
    cJSON_AddNumberToObject(stores, "boot_id", st.boot_id);
    cJSON_AddStringToObject(stores, "reset_reason", ResetReasonStr(esp_reset_reason()));
    cJSON_AddStringToObject(stores, "idf_version", esp_get_idf_version());
    cJSON_AddNumberToObject(stores, "schema_version", st.schema_version);
    cJSON_AddStringToObject(stores, "panel_retention", note4::PanelRetentionName(st.panel_retention));
    cJSON_AddNumberToObject(stores, "cards_active", st.active_cards);
    cJSON_AddNumberToObject(stores, "cards_bytes_used", st.card_bytes_used);
    cJSON_AddNumberToObject(stores, "cards_bytes_max", st.card_bytes_max);
    cJSON_AddNumberToObject(stores, "events_unacked", st.pending_events_unacked);
    cJSON_AddNumberToObject(stores, "events_total", st.pending_events_total);
    cJSON_AddNumberToObject(stores, "events_dropped_overflow", st.events_dropped_overflow);
    cJSON_AddNumberToObject(stores, "outcomes_stored", st.outcomes_count);
    cJSON_AddNumberToObject(stores, "display_tx_failures", st.display_tx_failures);
    cJSON_AddNumberToObject(stores, "renderer_alloc_failures", st.renderer_alloc_failures);
    cJSON_AddNumberToObject(stores, "store_recoveries", st.store_recoveries);
    cJSON_AddNumberToObject(stores, "store_write_errors", st.store_write_errors);
    cJSON_AddItemToObject(target, "note4_stores", stores);
}

bool ExtractMarkdownArg(const cJSON *params, std::string *out_md)
{
    const cJSON *src = UnwrapParamsObject(params);
    if (cJSON_IsString(src) && src->valuestring) {
        *out_md = src->valuestring;
        return !out_md->empty();
    }
    static const char *const kMdKeys[] = {
        "markdown", "md", "text", "content", "message", "body", "value", "note"
    };
    for (const char *k : kMdKeys) {
        const char *v = GetStrOpt(src, k);
        if (v) {
            *out_md = v;
            return true;
        }
    }
    const cJSON *arr = cJSON_IsObject(src) ? cJSON_GetObjectItem(src, "lines") : nullptr;
    if (!cJSON_IsArray(arr) && cJSON_IsObject(src)) arr = cJSON_GetObjectItem(src, "items");
    if (cJSON_IsArray(arr)) {
        std::string joined;
        cJSON *el = nullptr;
        cJSON_ArrayForEach(el, arr) {
            const char *s = cJSON_GetStringValue(el);
            if (!s) continue;
            if (!joined.empty()) joined.push_back('\n');
            joined.append(s);
        }
        if (!joined.empty()) {
            *out_md = std::move(joined);
            return true;
        }
    }
    return false;
}

}  // namespace

extern "C" bool note4_agent_handles_command(const char *command)
{
    if (!command || !command[0]) return false;
    static const char *const kHandled[] = {
        "display.show_markdown",
        "display.show_text",
        "display.get_state",
        "display.get_transaction",
        "display.get_framebuffer",
        "display.prompt",
        "display.card_upsert",
        "display.card_list",
        "display.card_remove",
        "display.card_clear",
        "display.card_show",
        "command.get_outcome",
        "device.events.poll",
        "device.events.ack",
        "device.set_mode",
        "device.diagnostics",
        "notification.get_policy",
        "notification.set_policy",
        "ebook.get_current_page",
        "ebook.save_note",
        "ebook.list",
        "ebook.open",
        "ebook.delete",
        "ebook.get_progress",
        "ebook.set_progress",
        "ebook.bookmarks",
        "memo.get",
        "memo.update",
    };
    for (const char *c : kHandled) {
        if (std::strcmp(command, c) == 0) return true;
    }
    return false;
}

extern "C" void note4_agent_augment_health_json(struct cJSON *health)
{
    if (!health) return;
    PopulateTruthfulPresenceAndDiagnostics(health);
}

extern "C" void note4_agent_on_result_ack(const char *request_id, bool sent_ok)
{
    if (sent_ok) {
        s_last_cmd_acked_ms = note4::CurrentUptimeMs();
    }
    note4::GetStore().MarkRequestAckState(
        request_id,
        sent_ok ? note4::AckState::kSent : note4::AckState::kDroppedStaleSession);
    note4_board_notify_epd();
}

extern "C" void note4_agent_notify_external_display(const char *source_cmd, const char *content_ref)
{
    (void)source_cmd;
    (void)content_ref;
    const int64_t now_ep = note4::CurrentEpochSec();
    const int64_t now_ms = note4::CurrentUptimeMs();
    const std::string ext_tx = note4::GetStore().NextGeneratedId("tx-ext");
    note4::GetStore().SupersedeInFlightTransactions(ext_tx.c_str(), now_ep, now_ms);
    ESP_LOGI(TAG, "external display command %s superseded pending companion tx",
             source_cmd ? source_cmd : "external");
}

extern "C" bool note4_agent_check_side_effect_envelope(const char *command,
                                                       struct cJSON *params,
                                                       const char *request_id,
                                                       uint64_t session_generation,
                                                       struct cJSON **out_early_reply)
{
    if (out_early_reply) *out_early_reply = nullptr;
    EnsureCallbackRegistered();
    RefreshSessionTelemetry();
    const int64_t now_ep = note4::CurrentEpochSec();
    const int64_t now_ms = note4::CurrentUptimeMs();
    s_last_cmd_received_ms = now_ms;

    const note4::CommandEnvelope env = ParseEnvelope(params, request_id, session_generation, "sfx");
    note4::CommandOutcomeRecord dup{};
    if (note4::GetStore().CheckDuplicateCommand(env, now_ep, &dup)) {
        if (out_early_reply) *out_early_reply = MakeOkPayload(OutcomeToJson(dup, true));
        return true;
    }
    if (note4::GetStore().IsEnvelopeExpired(env, now_ep, true, 120)) {
        note4::CommandOutcomeRecord rec{};
        CopyStr(rec.command_id, sizeof(rec.command_id), env.command_id);
        CopyStr(rec.idempotency_key, sizeof(rec.idempotency_key), env.idempotency_key);
        CopyStr(rec.request_id, sizeof(rec.request_id), env.request_id);
        CopyStr(rec.command, sizeof(rec.command), command ? command : "side_effect");
        rec.delivery_state = note4::DeliveryState::kExpired;
        rec.ack_state = note4::AckState::kQueued;
        rec.issued_at = env.issued_at;
        rec.expires_at = env.expires_at;
        rec.received_at = now_ep;
        rec.completed_at = now_ep;
        rec.arrived_late = true;
        CopyStr(rec.error_code, sizeof(rec.error_code), "command_expired");
        CopyStr(rec.error_message, sizeof(rec.error_message), "side-effect command arrived past expiry/freshness window");
        note4::GetStore().RecordCommandOutcome(rec);
        note4_board_notify_epd();
        if (out_early_reply) {
            *out_early_reply = MakeStructuredError("command_expired", rec.error_message, OutcomeToJson(rec, false));
        }
        return true;
    }

    note4::CommandOutcomeRecord rec{};
    CopyStr(rec.command_id, sizeof(rec.command_id), env.command_id);
    CopyStr(rec.idempotency_key, sizeof(rec.idempotency_key), env.idempotency_key);
    CopyStr(rec.request_id, sizeof(rec.request_id), env.request_id);
    CopyStr(rec.command, sizeof(rec.command), command ? command : "side_effect");
    rec.delivery_state = note4::DeliveryState::kExecuted;
    rec.ack_state = note4::AckState::kQueued;
    rec.session_generation = session_generation;
    rec.issued_at = env.issued_at;
    rec.expires_at = env.expires_at;
    rec.received_at = now_ep;
    rec.completed_at = now_ep;
    note4::GetStore().RecordCommandOutcome(rec);
    note4_board_notify_epd();
    return false;
}

extern "C" struct cJSON *note4_agent_handle_command(const char *command,
                                                    struct cJSON *raw_params,
                                                    const char *request_id,
                                                    uint64_t session_generation)
{
    EnsureCallbackRegistered();
    RefreshSessionTelemetry();
    const int64_t now_ep = note4::CurrentEpochSec();
    const int64_t now_ms = note4::CurrentUptimeMs();
    s_last_cmd_received_ms = now_ms;

    const cJSON *params = UnwrapParamsObject(raw_params);
    note4::Note4Store &store = note4::GetStore();

    /* ---- P0.0: command.get_outcome ---- */
    if (std::strcmp(command, "command.get_outcome") == 0) {
        const char *cid = GetStrOpt(params, "command_id", "idempotency_key");
        if (cid) {
            note4::CommandOutcomeRecord rec{};
            if (store.GetCommandOutcome(cid, &rec)) {
                return MakeOkPayload(OutcomeToJson(rec, false));
            }
            cJSON *p = cJSON_CreateObject();
            cJSON_AddBoolToObject(p, "found", false);
            cJSON_AddStringToObject(p, "command_id", cid);
            cJSON_AddStringToObject(p, "delivery_state", "not_received");
            cJSON_AddNumberToObject(p, "boot_id", store.BootId());
            return MakeOkPayload(p);
        }
        const int lim = std::clamp(static_cast<int>(GetInt64Opt(params, "limit", 16)), 1, 64);
        const auto list = store.ListRecentOutcomes(static_cast<size_t>(lim));
        cJSON *p = cJSON_CreateObject();
        cJSON *arr = cJSON_CreateArray();
        for (const auto &r : list) {
            cJSON_AddItemToArray(arr, OutcomeToJson(r, false));
        }
        cJSON_AddNumberToObject(p, "count", static_cast<double>(list.size()));
        cJSON_AddItemToObject(p, "outcomes", arr);
        return MakeOkPayload(p);
    }

    /* ---- P0.1: display.get_state ---- */
    if (std::strcmp(command, "display.get_state") == 0) {
        const note4::ScreenStateSnapshot snap = note4::CaptureScreenState();
        const esp_app_desc_t *desc = esp_app_get_description();
        cJSON *p = cJSON_CreateObject();
        cJSON_AddStringToObject(p, "firmware_version", desc ? desc->version : "unknown");
        cJSON_AddNumberToObject(p, "boot_id", snap.boot_id);
        cJSON_AddStringToObject(p, "mode", snap.mode.c_str());
        cJSON_AddNumberToObject(p, "orientation_deg", snap.rotation_deg);
        cJSON_AddNumberToObject(p, "width", snap.width);
        cJSON_AddNumberToObject(p, "height", snap.height);
        cJSON_AddStringToObject(p, "visible_surface", snap.visible_surface.c_str());
        cJSON_AddStringToObject(p, "content_id", snap.content_id.c_str());
        if (!snap.visible_card_id.empty()) {
            cJSON_AddStringToObject(p, "visible_card_id", snap.visible_card_id.c_str());
        }
        if (!snap.title.empty()) cJSON_AddStringToObject(p, "title", snap.title.c_str());
        cJSON_AddStringToObject(p, "source_command", snap.source_command.c_str());
        cJSON_AddNumberToObject(p, "content_updated_at", static_cast<double>(snap.content_updated_at));
        cJSON_AddNumberToObject(p, "page", snap.page);
        cJSON_AddNumberToObject(p, "page_count", snap.page_count);
        cJSON_AddStringToObject(p, "canonical_hash", snap.canonical_hash.c_str());
        cJSON_AddStringToObject(p, "framebuffer_hash", snap.framebuffer_hash.c_str());
        cJSON_AddStringToObject(p, "panel_retention", note4::PanelRetentionName(snap.panel_retention));
        cJSON_AddStringToObject(p, "blocking_surface", snap.blocking_surface.c_str());
        cJSON_AddBoolToObject(p, "voice_active", snap.voice_active);
        cJSON_AddBoolToObject(p, "menu_open", snap.menu_open);
        cJSON_AddBoolToObject(p, "ebook_mode", snap.ebook_mode);
        cJSON_AddBoolToObject(p, "asleep", snap.asleep);
        cJSON_AddBoolToObject(p, "standby_active", snap.standby_active);

        note4::DisplayTransaction last_tx{};
        if (store.GetLastTransaction(&last_tx)) {
            cJSON_AddItemToObject(p, "last_transaction", TransactionToJson(last_tx));
        } else {
            cJSON_AddNullToObject(p, "last_transaction");
        }
        PopulateTruthfulPresenceAndDiagnostics(p);
        return MakeOkPayload(p);
    }

    /* ---- P0.1: display.get_transaction ---- */
    if (std::strcmp(command, "display.get_transaction") == 0) {
        const char *tx_id = GetStrOpt(params, "transaction_id", "tx_id");
        note4::DisplayTransaction tx{};
        if (tx_id) {
            if (!store.GetTransaction(tx_id, &tx)) {
                return MakeStructuredError("transaction_not_found", "unknown transaction_id");
            }
        } else if (!store.GetLastTransaction(&tx)) {
            return MakeStructuredError("no_transactions", "no display transactions recorded since boot");
        }
        return MakeOkPayload(TransactionToJson(tx));
    }

    /* ---- P0.1: display.get_framebuffer ---- */
    if (std::strcmp(command, "display.get_framebuffer") == 0) {
        uint8_t *fb = static_cast<uint8_t *>(
            heap_caps_malloc(NOTE4_EPD_2BPP_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!fb) fb = static_cast<uint8_t *>(heap_caps_malloc(NOTE4_EPD_2BPP_BYTES, MALLOC_CAP_8BIT));
        if (!fb) {
            store.NoteRendererAllocFailure();
            return MakeStructuredError("out_of_memory", "could not allocate 30 KB framebuffer readback buffer");
        }

        const note4::ScreenStateSnapshot snap = note4::CaptureScreenState();
        const bool have_committed = note4_board_copy_committed_2bpp(fb, NOTE4_EPD_2BPP_BYTES);
        if (!have_committed) {
            heap_caps_free(fb);
            return MakeStructuredError("framebuffer_not_committed",
                                       "panel retains pre-boot image; no framebuffer committed since boot");
        }

        char fb_hex[17];
        note4::FormatHash64Hex(note4::Hash64Fnv1a(fb, NOTE4_EPD_2BPP_BYTES), fb_hex);

        const char *enc = GetStrOpt(params, "encoding");
        const bool raw_mode = (enc && strcasecmp(enc, "raw_base64") == 0);

        cJSON *p = cJSON_CreateObject();
        cJSON_AddNumberToObject(p, "physical_width", NOTE4_EPD_WIDTH);
        cJSON_AddNumberToObject(p, "physical_height", NOTE4_EPD_HEIGHT);
        cJSON_AddNumberToObject(p, "logical_width", snap.width);
        cJSON_AddNumberToObject(p, "logical_height", snap.height);
        cJSON_AddNumberToObject(p, "orientation_deg", snap.rotation_deg);
        cJSON_AddStringToObject(p, "pixel_format", "gray4_2bpp_msb");
        cJSON_AddStringToObject(p, "content_id", snap.content_id.c_str());
        cJSON_AddStringToObject(p, "visible_surface", snap.visible_surface.c_str());
        cJSON_AddStringToObject(p, "framebuffer_hash", fb_hex);
        cJSON_AddStringToObject(p, "panel_retention", note4::PanelRetentionName(snap.panel_retention));
        cJSON_AddNumberToObject(p, "total_raw_bytes", NOTE4_EPD_2BPP_BYTES);

        if (raw_mode) {
            const size_t ofs = static_cast<size_t>(
                std::clamp<int64_t>(GetInt64Opt(params, "offset_bytes", 0), 0, NOTE4_EPD_2BPP_BYTES));
            const size_t max_b = static_cast<size_t>(
                std::clamp<int64_t>(GetInt64Opt(params, "max_bytes", 4096), 256, 8192));
            const size_t n = std::min(max_b, static_cast<size_t>(NOTE4_EPD_2BPP_BYTES) - ofs);
            const std::string b64 = note4::Base64Encode(fb + ofs, n);
            cJSON_AddStringToObject(p, "encoding", "raw_base64");
            cJSON_AddNumberToObject(p, "offset_bytes", static_cast<double>(ofs));
            cJSON_AddNumberToObject(p, "chunk_bytes", static_cast<double>(n));
            cJSON_AddBoolToObject(p, "eof", (ofs + n) >= NOTE4_EPD_2BPP_BYTES);
            cJSON_AddStringToObject(p, "data_b64", b64.c_str());
        } else {
            const std::vector<uint8_t> rle = note4::PackBitsRleEncode(fb, NOTE4_EPD_2BPP_BYTES);
            const size_t ofs = static_cast<size_t>(
                std::clamp<int64_t>(GetInt64Opt(params, "offset_bytes", 0), 0, static_cast<int64_t>(rle.size())));
            const size_t max_b = static_cast<size_t>(
                std::clamp<int64_t>(GetInt64Opt(params, "max_bytes", 12288), 512, 16384));
            const size_t n = std::min(max_b, rle.size() - ofs);
            const std::string b64 = note4::Base64Encode(rle.data() + ofs, n);
            cJSON_AddStringToObject(p, "encoding", "rle_base64");
            cJSON_AddNumberToObject(p, "total_encoded_bytes", static_cast<double>(rle.size()));
            cJSON_AddNumberToObject(p, "offset_bytes", static_cast<double>(ofs));
            cJSON_AddNumberToObject(p, "chunk_bytes", static_cast<double>(n));
            cJSON_AddBoolToObject(p, "eof", (ofs + n) >= rle.size());
            cJSON_AddStringToObject(p, "data_b64", b64.c_str());
        }

        heap_caps_free(fb);
        return MakeOkPayload(p);
    }

    /* ---- P1.2: device.diagnostics ---- */
    if (std::strcmp(command, "device.diagnostics") == 0) {
        cJSON *h = noise_ctrl_device_health_json(false);
        if (!h) return MakeStructuredError("out_of_memory", "could not build diagnostics");
        return MakeOkPayload(h);
    }

    /* ---- P0.2: device.events.poll & device.events.ack ---- */
    if (std::strcmp(command, "device.events.poll") == 0) {
        const size_t lim = static_cast<size_t>(
            std::clamp<int64_t>(GetInt64Opt(params, "limit", 16), 1, 32));
        const bool inc_ack = GetBoolOpt(params, "include_acked", false);
        const auto evs = store.PollEvents(lim, inc_ack);
        const note4::StoreStats st = store.GetStats(now_ep);
        note4_board_notify_epd();

        cJSON *p = cJSON_CreateObject();
        cJSON *arr = cJSON_CreateArray();
        for (const auto &e : evs) {
            cJSON *eo = cJSON_CreateObject();
            cJSON_AddStringToObject(eo, "event_id", e.event_id);
            cJSON_AddStringToObject(eo, "type", e.type);
            if (e.prompt_id[0]) cJSON_AddStringToObject(eo, "prompt_id", e.prompt_id);
            if (e.selected_option_id[0]) cJSON_AddStringToObject(eo, "selected_option_id", e.selected_option_id);
            if (e.selected_label[0]) cJSON_AddStringToObject(eo, "selected_label", e.selected_label);
            if (e.selected_index >= 0) cJSON_AddNumberToObject(eo, "selected_index", e.selected_index);
            cJSON_AddStringToObject(eo, "source", e.source);
            if (e.checkbox_index >= 0) {
                cJSON_AddNumberToObject(eo, "checkbox_index", e.checkbox_index);
                cJSON_AddBoolToObject(eo, "old_checked", e.old_checked);
                cJSON_AddBoolToObject(eo, "new_checked", e.new_checked);
                cJSON_AddStringToObject(eo, "item_hash", e.item_hash);
                if (e.item_preview[0]) cJSON_AddStringToObject(eo, "item_preview", e.item_preview);
            }
            cJSON_AddNumberToObject(eo, "timestamp", static_cast<double>(e.timestamp));
            cJSON_AddNumberToObject(eo, "boot_id", e.boot_id);
            cJSON_AddBoolToObject(eo, "acked", e.acked);
            cJSON_AddNumberToObject(eo, "delivery_count", e.delivery_count);
            cJSON_AddItemToArray(arr, eo);
        }
        cJSON_AddNumberToObject(p, "count", static_cast<double>(evs.size()));
        cJSON_AddNumberToObject(p, "unacked_remaining", static_cast<double>(st.pending_events_unacked));
        cJSON_AddNumberToObject(p, "dropped_overflow_total", st.events_dropped_overflow);
        cJSON_AddItemToObject(p, "events", arr);
        return MakeOkPayload(p);
    }

    if (std::strcmp(command, "device.events.ack") == 0) {
        std::vector<std::string> ids;
        bool up_to = false;
        const char *single = GetStrOpt(params, "event_id", "up_to_event_id");
        if (GetStrOpt(params, "up_to_event_id")) up_to = true;
        if (single) ids.emplace_back(single);
        const cJSON *arr = cJSON_IsObject(params) ? cJSON_GetObjectItem(params, "event_ids") : nullptr;
        if (cJSON_IsArray(arr)) {
            cJSON *el = nullptr;
            cJSON_ArrayForEach(el, arr) {
                const char *v = cJSON_GetStringValue(el);
                if (v && v[0]) ids.emplace_back(v);
            }
        }
        if (ids.empty()) {
            return MakeStructuredError("invalid_args", "missing event_id or event_ids");
        }
        const size_t acked = store.AckEvents(ids, up_to);
        const note4::StoreStats st = store.GetStats(now_ep);
        note4_board_notify_epd();
        cJSON *p = cJSON_CreateObject();
        cJSON_AddNumberToObject(p, "acknowledged_count", static_cast<double>(acked));
        cJSON_AddNumberToObject(p, "unacked_remaining", static_cast<double>(st.pending_events_unacked));
        return MakeOkPayload(p);
    }

    /* ---- P1.1: notification.get_policy & notification.set_policy ---- */
    if (std::strcmp(command, "notification.get_policy") == 0 ||
        std::strcmp(command, "notification.set_policy") == 0) {
        note4::NotificationPolicy pol = store.GetPolicy();
        if (std::strcmp(command, "notification.set_policy") == 0) {
            if (cJSON_IsObject(params)) {
                pol.quiet_enabled = GetBoolOpt(params, "quiet_enabled", pol.quiet_enabled);
                pol.hide_stale_cards = GetBoolOpt(params, "hide_stale_cards", pol.hide_stale_cards);
                const char *qs = GetStrOpt(params, "quiet_start");
                if (qs) {
                    int hh = 0, mm = 0;
                    if (std::sscanf(qs, "%d:%d", &hh, &mm) == 2 && hh >= 0 && hh < 24 && mm >= 0 && mm < 60) {
                        pol.quiet_start_min = static_cast<uint16_t>(hh * 60 + mm);
                    }
                } else if (cJSON_GetObjectItem(params, "quiet_start_min")) {
                    pol.quiet_start_min = static_cast<uint16_t>(
                        std::clamp<int64_t>(GetInt64Opt(params, "quiet_start_min", pol.quiet_start_min), 0, 1439));
                }
                const char *qe = GetStrOpt(params, "quiet_end");
                if (qe) {
                    int hh = 0, mm = 0;
                    if (std::sscanf(qe, "%d:%d", &hh, &mm) == 2 && hh >= 0 && hh < 24 && mm >= 0 && mm < 60) {
                        pol.quiet_end_min = static_cast<uint16_t>(hh * 60 + mm);
                    }
                } else if (cJSON_GetObjectItem(params, "quiet_end_min")) {
                    pol.quiet_end_min = static_cast<uint16_t>(
                        std::clamp<int64_t>(GetInt64Opt(params, "quiet_end_min", pol.quiet_end_min), 0, 1439));
                }
                const char *qmp = GetStrOpt(params, "quiet_min_priority");
                if (qmp && !note4::ParseCardPriority(qmp, &pol.quiet_min_priority)) {
                    return MakeStructuredError("invalid_args", "quiet_min_priority must be low|normal|high|urgent");
                }
                if (cJSON_GetObjectItem(params, "default_ttl_s")) {
                    pol.default_card_ttl_s = static_cast<uint32_t>(
                        std::clamp<int64_t>(GetInt64Opt(params, "default_ttl_s", 0), 0, 604800));
                }
                const char *snd = GetStrOpt(params, "sound_min_priority");
                if (snd) {
                    if (strcasecmp(snd, "none") == 0 || strcasecmp(snd, "off") == 0) {
                        pol.sound_priority_mask = 0;
                    } else {
                        note4::CardPriority sp = note4::CardPriority::kUrgent;
                        if (note4::ParseCardPriority(snd, &sp)) {
                            uint8_t mask = 0;
                            for (int pr = static_cast<int>(sp); pr <= 3; ++pr) mask |= static_cast<uint8_t>(1U << pr);
                            pol.sound_priority_mask = mask;
                        }
                    }
                }
                if (cJSON_GetObjectItem(params, "snooze_s")) {
                    const int64_t snz = GetInt64Opt(params, "snooze_s", 0);
                    pol.snooze_until_epoch = (snz > 0 && now_ep > 0) ? (now_ep + snz) : 0;
                }
            }
            store.SetPolicy(pol);
            note4_board_notify_epd();
        }

        const int tz = note4::CurrentTzOffsetMin();
        char qs_buf[8], qe_buf[8];
        std::snprintf(qs_buf, sizeof(qs_buf), "%02u:%02u", pol.quiet_start_min / 60, pol.quiet_start_min % 60);
        std::snprintf(qe_buf, sizeof(qe_buf), "%02u:%02u", pol.quiet_end_min / 60, pol.quiet_end_min % 60);
        cJSON *p = cJSON_CreateObject();
        cJSON_AddBoolToObject(p, "quiet_enabled", pol.quiet_enabled);
        cJSON_AddStringToObject(p, "quiet_start", qs_buf);
        cJSON_AddStringToObject(p, "quiet_end", qe_buf);
        cJSON_AddNumberToObject(p, "tz_offset_min", tz);
        cJSON_AddBoolToObject(p, "quiet_active_now", store.IsQuietHoursActive(now_ep, tz));
        cJSON_AddStringToObject(p, "quiet_min_priority", note4::CardPriorityName(pol.quiet_min_priority));
        cJSON_AddNumberToObject(p, "sound_priority_mask", pol.sound_priority_mask);
        cJSON_AddNumberToObject(p, "default_ttl_s", pol.default_card_ttl_s);
        cJSON_AddBoolToObject(p, "hide_stale_cards", pol.hide_stale_cards);
        cJSON_AddBoolToObject(p, "snoozed_now", store.IsSnoozed(now_ep));
        cJSON_AddNumberToObject(p, "snooze_until_epoch", static_cast<double>(pol.snooze_until_epoch));
        return MakeOkPayload(p);
    }

    /* ---- Envelope Deduplication & Expiry Gate for Mutating / Display Commands ---- */
    const bool is_mutating_or_display =
        std::strcmp(command, "display.show_markdown") == 0 ||
        std::strcmp(command, "display.show_text") == 0 ||
        std::strcmp(command, "display.prompt") == 0 ||
        std::strcmp(command, "display.card_upsert") == 0 ||
        std::strcmp(command, "display.card_show") == 0 ||
        std::strcmp(command, "display.card_remove") == 0 ||
        std::strcmp(command, "display.card_clear") == 0 ||
        std::strcmp(command, "memo.update") == 0 ||
        std::strcmp(command, "device.set_mode") == 0 ||
        std::strcmp(command, "ebook.save_note") == 0 ||
        std::strcmp(command, "ebook.open") == 0 ||
        std::strcmp(command, "ebook.delete") == 0 ||
        std::strcmp(command, "ebook.set_progress") == 0 ||
        std::strcmp(command, "ebook.bookmarks") == 0;

    note4::CommandEnvelope env{};
    if (is_mutating_or_display) {
        env = ParseEnvelope(raw_params, request_id, session_generation, "cmd");
        note4::CommandOutcomeRecord existing{};
        if (store.CheckDuplicateCommand(env, now_ep, &existing)) {
            note4_board_notify_epd();
            return MakeOkPayload(OutcomeToJson(existing, true));
        }
        const bool strict_sfx = (std::strcmp(command, "memo.update") == 0 && GetBoolOpt(params, "append", false));
        if (store.IsEnvelopeExpired(env, now_ep, strict_sfx, 180)) {
            note4::CommandOutcomeRecord exp_rec{};
            CopyStr(exp_rec.command_id, sizeof(exp_rec.command_id), env.command_id);
            CopyStr(exp_rec.idempotency_key, sizeof(exp_rec.idempotency_key), env.idempotency_key);
            CopyStr(exp_rec.request_id, sizeof(exp_rec.request_id), env.request_id);
            CopyStr(exp_rec.command, sizeof(exp_rec.command), command);
            CopyStr(exp_rec.content_id, sizeof(exp_rec.content_id), env.content_id);
            exp_rec.delivery_state = note4::DeliveryState::kExpired;
            exp_rec.ack_state = note4::AckState::kQueued;
            exp_rec.session_generation = session_generation;
            exp_rec.issued_at = env.issued_at;
            exp_rec.expires_at = env.expires_at;
            exp_rec.received_at = now_ep;
            exp_rec.completed_at = now_ep;
            exp_rec.arrived_late = true;
            exp_rec.queued_store_forward = env.queued_store_forward;
            CopyStr(exp_rec.error_code, sizeof(exp_rec.error_code), "command_expired");
            CopyStr(exp_rec.error_message, sizeof(exp_rec.error_message), "command expired before execution");
            store.RecordCommandOutcome(exp_rec);
            note4_board_notify_epd();
            return MakeStructuredError("command_expired", exp_rec.error_message, OutcomeToJson(exp_rec, false));
        }
    }

    auto record_initial_outcome = [&](note4::DeliveryState ds,
                                      note4::RenderStage rs = note4::RenderStage::kNone,
                                      const char *tx_id = "",
                                      const char *chash = "") {
        note4::CommandOutcomeRecord r{};
        CopyStr(r.command_id, sizeof(r.command_id), env.command_id);
        CopyStr(r.idempotency_key, sizeof(r.idempotency_key), env.idempotency_key);
        CopyStr(r.request_id, sizeof(r.request_id), env.request_id);
        CopyStr(r.command, sizeof(r.command), command);
        CopyStr(r.content_id, sizeof(r.content_id), env.content_id);
        CopyStr(r.transaction_id, sizeof(r.transaction_id), tx_id ? tx_id : "");
        CopyStr(r.content_hash, sizeof(r.content_hash), chash ? chash : "");
        r.delivery_state = ds;
        r.render_stage = rs;
        r.ack_state = note4::AckState::kQueued;
        r.session_generation = session_generation;
        r.issued_at = env.issued_at;
        r.expires_at = env.expires_at;
        r.received_at = now_ep;
        r.completed_at = now_ep;
        r.queued_store_forward = env.queued_store_forward;
        store.RecordCommandOutcome(r);
        note4_board_notify_epd();
    };

    /* ---- P0.2: display.prompt ---- */
    if (std::strcmp(command, "display.prompt") == 0) {
        const char *title = GetStrOpt(params, "title");
        const char *body = GetStrOpt(params, "body", "markdown");
        if (!body) body = GetStrOpt(params, "text", "message");
        const cJSON *opts_arr = cJSON_IsObject(params) ? cJSON_GetObjectItem(params, "options") : nullptr;
        if (!cJSON_IsArray(opts_arr)) {
            return MakeStructuredError("invalid_args", "options array (2..4 items) is required");
        }

        note4::ActivePrompt prm{};
        const char *pid = GetStrOpt(params, "prompt_id");
        if (pid) {
            if (!note4::ValidateSafeId(pid, 47)) {
                return MakeStructuredError("invalid_prompt_id", "prompt_id must be [A-Za-z0-9._:-]");
            }
            CopyStr(prm.prompt_id, sizeof(prm.prompt_id), pid);
        } else if (env.content_id[0]) {
            CopyStr(prm.prompt_id, sizeof(prm.prompt_id), env.content_id);
        } else {
            CopyStr(prm.prompt_id, sizeof(prm.prompt_id), store.NextGeneratedId("prm").c_str());
        }
        CopyStr(env.content_id, sizeof(env.content_id), prm.prompt_id);
        CopyStr(prm.command_id, sizeof(prm.command_id), env.command_id);
        CopyStr(prm.title, sizeof(prm.title), title ? title : "Muse Prompt");
        if (body) prm.body = body;
        prm.timeout_s = static_cast<int>(std::clamp<int64_t>(GetInt64Opt(params, "timeout_s", 120), 0, 3600));
        const char *ta = GetStrOpt(params, "timeout_action");
        if (ta && !note4::ParsePromptTimeoutAction(ta, &prm.timeout_action)) {
            return MakeStructuredError("invalid_args", "timeout_action must be select_default|dismiss|expire");
        }

        const char *def_opt_str = GetStrOpt(params, "default_option", "default_option_id");
        int def_idx = static_cast<int>(GetInt64Opt(params, "default_index", 0));

        cJSON *el = nullptr;
        int idx = 0;
        cJSON_ArrayForEach(el, opts_arr) {
            if (prm.options.size() >= note4::kMaxPromptOptions) break;
            note4::PromptOption po{};
            if (cJSON_IsString(el) && el->valuestring) {
                const std::string sid = note4::SanitizeSafeId(el->valuestring, "opt", static_cast<uint32_t>(idx + 1));
                CopyStr(po.id, sizeof(po.id), sid.c_str());
                CopyStr(po.label, sizeof(po.label), el->valuestring);
            } else if (cJSON_IsObject(el)) {
                const char *oid = GetStrOpt(el, "id", "value");
                const char *olbl = GetStrOpt(el, "label", "title");
                if (!olbl) olbl = oid;
                if (!olbl) continue;
                const std::string sid = oid && note4::ValidateSafeId(oid, 31)
                                            ? std::string(oid)
                                            : note4::SanitizeSafeId(olbl, "opt", static_cast<uint32_t>(idx + 1));
                CopyStr(po.id, sizeof(po.id), sid.c_str());
                CopyStr(po.label, sizeof(po.label), olbl);
            } else {
                continue;
            }
            if (def_opt_str && (std::strcmp(po.id, def_opt_str) == 0 || std::strcmp(po.label, def_opt_str) == 0)) {
                def_idx = idx;
            }
            prm.options.push_back(po);
            ++idx;
        }
        prm.default_index = def_idx;

        bool dedup = false;
        std::string err_c, err_m;
        if (!store.StartPrompt(prm, now_ep, now_ms, &dedup, &err_c, &err_m)) {
            return MakeStructuredError(err_c.c_str(), err_m.c_str());
        }
        if (dedup) {
            cJSON *p = cJSON_CreateObject();
            cJSON_AddStringToObject(p, "prompt_id", prm.prompt_id);
            cJSON_AddBoolToObject(p, "deduplicated", true);
            cJSON_AddStringToObject(p, "stage", "displayed");
            return MakeOkPayload(p);
        }

        const bool wait_disp = GetBoolOpt(params, "wait_for_display", true);
        char chash[17];
        uint64_t ph = note4::Hash64Fnv1a(prm.title, std::strlen(prm.title));
        ph = note4::Hash64Fnv1a(prm.body.data(), prm.body.size(), ph);
        note4::FormatHash64Hex(ph, chash);
        const note4::DisplayTransaction tx = store.BeginDisplayTransaction(
            env, "display.prompt", prm.title, chash, now_ep, now_ms, wait_disp);
        record_initial_outcome(note4::DeliveryState::kAccepted, note4::RenderStage::kAccepted,
                               tx.transaction_id, chash);

        std::string blocked_by;
        const bool force_show = GetBoolOpt(params, "force_show", false);
        if (!note4::SubmitPromptSurface(tx.transaction_id, store.GetActivePrompt(), force_show, &blocked_by)) {
            (void)store.CompleteBlockedTransaction(tx.transaction_id, blocked_by.c_str(),
                                                   "deferred", now_ep, now_ms);
            if (wait_disp) return MakeAsyncPlaceholder();
            note4::DisplayTransaction btx{};
            (void)store.GetTransaction(tx.transaction_id, &btx);
            return MakeOkPayload(TransactionToJson(btx));
        }
        if (wait_disp) return MakeAsyncPlaceholder();
        return MakeOkPayload(TransactionToJson(tx));
    }

    /* ---- P0.3: Persistent Card Stack (card_upsert, card_list, card_remove, card_clear, card_show) ---- */
    if (std::strcmp(command, "display.card_upsert") == 0) {
        const char *cid = GetStrOpt(params, "card_id", "id");
        if (!cid) cid = env.content_id[0] ? env.content_id : nullptr;
        if (!cid) {
            return MakeStructuredError("invalid_args", "missing required card_id");
        }
        std::string md;
        if (!ExtractMarkdownArg(params, &md)) {
            return MakeStructuredError("invalid_args", "missing required markdown/text body");
        }

        note4::InfoCard card{};
        CopyStr(card.card_id, sizeof(card.card_id), cid);
        CopyStr(env.content_id, sizeof(env.content_id), cid);
        CopyStr(card.source, sizeof(card.source), GetStrOpt(params, "source") ? GetStrOpt(params, "source") : "");
        CopyStr(card.title, sizeof(card.title), GetStrOpt(params, "title") ? GetStrOpt(params, "title") : "");
        card.markdown = std::move(md);
        const char *pstr = GetStrOpt(params, "priority");
        if (pstr && !note4::ParseCardPriority(pstr, &card.priority)) {
            return MakeStructuredError("invalid_args", "priority must be low|normal|high|urgent");
        }
        card.pinned = GetBoolOpt(params, "pinned", false);
        card.quiet_override = GetBoolOpt(params, "quiet_override", false);
        if (GetStrOpt(params, "prompt_id")) {
            CopyStr(card.prompt_id, sizeof(card.prompt_id), GetStrOpt(params, "prompt_id"));
        }
        card.expires_at = env.expires_at;

        bool created = false;
        note4::InfoCard stored{};
        std::string err_c, err_m;
        if (!store.UpsertCard(card, now_ep, &created, &stored, &err_c, &err_m)) {
            return MakeStructuredError(err_c.c_str(), err_m.c_str());
        }

        const bool explicit_show = GetBoolOpt(params, "show_now", false);
        const bool wait_disp = GetBoolOpt(params, "wait_for_display", true);
        const bool respect_ebook = !explicit_show && (stored.priority < note4::CardPriority::kUrgent);

        const note4::DisplayTransaction tx = store.BeginDisplayTransaction(
            env, "display.card_upsert", stored.title, stored.content_hash, now_ep, now_ms, wait_disp);
        record_initial_outcome(note4::DeliveryState::kAccepted, note4::RenderStage::kAccepted,
                               tx.transaction_id, stored.content_hash);

        std::string blocked_by, pol_disp;
        if (!note4::SubmitMarkdownSurface(tx.transaction_id, stored.card_id, stored.card_id,
                                          "display.card_upsert", stored.title, stored.markdown,
                                          false, explicit_show, respect_ebook,
                                          stored.priority, stored.pinned, stored.quiet_override,
                                          &blocked_by, &pol_disp)) {
            (void)store.CompleteBlockedTransaction(tx.transaction_id, blocked_by.c_str(),
                                                   pol_disp.c_str(), now_ep, now_ms);
            note4_board_notify_epd();
            if (wait_disp) return MakeAsyncPlaceholder();
            note4::DisplayTransaction btx{};
            (void)store.GetTransaction(tx.transaction_id, &btx);
            return MakeOkPayload(TransactionToJson(btx));
        }
        if (wait_disp) return MakeAsyncPlaceholder();
        return MakeOkPayload(TransactionToJson(tx));
    }

    if (std::strcmp(command, "display.card_list") == 0) {
        const char *src_filter = GetStrOpt(params, "source");
        const bool inc_exp = GetBoolOpt(params, "include_expired", true);
        const auto active = store.ListActiveCards(now_ep, src_filter);
        const note4::ScreenStateSnapshot snap = note4::CaptureScreenState();

        cJSON *p = cJSON_CreateObject();
        cJSON *arr = cJSON_CreateArray();
        for (const auto &c : active) {
            cJSON_AddItemToArray(arr, CardToJson(c, snap.visible_card_id));
        }
        cJSON_AddNumberToObject(p, "active_count", static_cast<double>(active.size()));
        if (!snap.visible_card_id.empty()) {
            cJSON_AddStringToObject(p, "visible_card_id", snap.visible_card_id.c_str());
        } else {
            cJSON_AddNullToObject(p, "visible_card_id");
        }
        cJSON_AddItemToObject(p, "cards", arr);

        if (inc_exp) {
            const auto exp = store.ListExpiredCards();
            cJSON *earr = cJSON_CreateArray();
            for (const auto &e : exp) {
                cJSON *eo = cJSON_CreateObject();
                cJSON_AddStringToObject(eo, "card_id", e.card_id);
                if (e.source[0]) cJSON_AddStringToObject(eo, "source", e.source);
                if (e.title[0]) cJSON_AddStringToObject(eo, "title", e.title);
                cJSON_AddStringToObject(eo, "priority", note4::CardPriorityName(e.priority));
                cJSON_AddNumberToObject(eo, "expired_at", static_cast<double>(e.expired_at));
                cJSON_AddItemToArray(earr, eo);
            }
            cJSON_AddItemToObject(p, "recently_expired", earr);
        }
        return MakeOkPayload(p);
    }

    if (std::strcmp(command, "display.card_remove") == 0) {
        const char *cid = GetStrOpt(params, "card_id", "id");
        if (!cid) return MakeStructuredError("invalid_args", "missing card_id");
        bool was_pinned = false;
        const bool removed = store.RemoveCard(cid, &was_pinned);
        CopyStr(env.content_id, sizeof(env.content_id), cid);
        record_initial_outcome(note4::DeliveryState::kExecuted);
        if (removed) {
            note4::RefreshVisibleCardAfterStackMutation();
        }
        cJSON *p = cJSON_CreateObject();
        cJSON_AddStringToObject(p, "card_id", cid);
        cJSON_AddBoolToObject(p, "removed", removed);
        cJSON_AddBoolToObject(p, "was_pinned", was_pinned);
        return MakeOkPayload(p);
    }

    if (std::strcmp(command, "display.card_clear") == 0) {
        const char *src_filter = GetStrOpt(params, "source");
        const bool inc_pinned = GetBoolOpt(params, "include_pinned", false);
        size_t skipped_pinned = 0;
        const size_t removed = store.ClearCards(src_filter, inc_pinned, &skipped_pinned);
        record_initial_outcome(note4::DeliveryState::kExecuted);
        if (removed > 0) {
            note4::RefreshVisibleCardAfterStackMutation();
        }
        cJSON *p = cJSON_CreateObject();
        cJSON_AddNumberToObject(p, "removed_count", static_cast<double>(removed));
        cJSON_AddNumberToObject(p, "skipped_pinned_count", static_cast<double>(skipped_pinned));
        return MakeOkPayload(p);
    }

    if (std::strcmp(command, "display.card_show") == 0) {
        const char *cid = GetStrOpt(params, "card_id", "id");
        if (!cid) return MakeStructuredError("invalid_args", "missing card_id");
        store.PurgeExpiredCards(now_ep);
        note4::InfoCard c{};
        if (!store.GetCard(cid, &c)) {
            return MakeStructuredError("card_not_found", "card_id not found or expired");
        }
        CopyStr(env.content_id, sizeof(env.content_id), c.card_id);
        const bool wait_disp = GetBoolOpt(params, "wait_for_display", true);
        const note4::DisplayTransaction tx = store.BeginDisplayTransaction(
            env, "display.card_show", c.title, c.content_hash, now_ep, now_ms, wait_disp);
        record_initial_outcome(note4::DeliveryState::kAccepted, note4::RenderStage::kAccepted,
                               tx.transaction_id, c.content_hash);
        std::string blocked_by, pol_disp;
        (void)note4::SubmitMarkdownSurface(tx.transaction_id, c.card_id, c.card_id,
                                           "display.card_show", c.title, c.markdown,
                                           false, true, false, c.priority, c.pinned, true,
                                           &blocked_by, &pol_disp);
        if (wait_disp) return MakeAsyncPlaceholder();
        return MakeOkPayload(TransactionToJson(tx));
    }

    /* ---- P0.1 / Legacy-Compatible display.show_markdown & display.show_text ---- */
    if (std::strcmp(command, "display.show_markdown") == 0 ||
        std::strcmp(command, "display.show_text") == 0) {
        std::string md;
        if (!ExtractMarkdownArg(raw_params, &md)) {
            return MakeStructuredError("invalid_args", "missing required parameter: markdown or text");
        }
        if (md.size() > 32768) {
            return MakeStructuredError("markdown_too_large", "markdown exceeds 32 KB display limit");
        }
        const char *title = GetStrOpt(params, "title");
        if (!title && raw_params != params) title = GetStrOpt(raw_params, "title");
        const bool save_m = GetBoolOpt(params, "save_memo", GetBoolOpt(raw_params, "save_memo", false));
        const bool force_show = GetBoolOpt(params, "force_show", false);
        const bool respect_ebook = GetBoolOpt(params, "respect_mode", false);
        const bool wait_disp = GetBoolOpt(params, "wait_for_display", true);
        const char *opt_card_id = GetStrOpt(params, "card_id");

        /* If card_id or persist=true is supplied, also persist into the card stack */
        if (opt_card_id || GetBoolOpt(params, "persist", false)) {
            note4::InfoCard c{};
            const std::string cid = opt_card_id ? std::string(opt_card_id) : store.NextGeneratedId("card");
            CopyStr(c.card_id, sizeof(c.card_id), cid.c_str());
            CopyStr(c.title, sizeof(c.title), title ? title : "");
            CopyStr(c.source, sizeof(c.source), command);
            c.markdown = md;
            c.expires_at = env.expires_at;
            c.pinned = GetBoolOpt(params, "pinned", false);
            const char *pstr = GetStrOpt(params, "priority");
            if (pstr) (void)note4::ParseCardPriority(pstr, &c.priority);
            note4::InfoCard stored{};
            std::string ec, em;
            if (store.UpsertCard(c, now_ep, nullptr, &stored, &ec, &em)) {
                CopyStr(env.content_id, sizeof(env.content_id), stored.card_id);
            }
        }
        if (!env.content_id[0]) {
            CopyStr(env.content_id, sizeof(env.content_id), store.NextGeneratedId("eph").c_str());
        }

        char chash[17];
        uint64_t h = note4::Hash64Fnv1a(title ? title : "", title ? std::strlen(title) : 0);
        h = note4::Hash64Fnv1a(md.data(), md.size(), h);
        note4::FormatHash64Hex(h, chash);

        const note4::DisplayTransaction tx = store.BeginDisplayTransaction(
            env, command, title ? title : "", chash, now_ep, now_ms, wait_disp);
        record_initial_outcome(note4::DeliveryState::kAccepted, note4::RenderStage::kAccepted,
                               tx.transaction_id, chash);

        std::string blocked_by, pol_disp;
        if (!note4::SubmitMarkdownSurface(tx.transaction_id, env.content_id,
                                          opt_card_id ? opt_card_id : "",
                                          command, title, md, save_m,
                                          force_show, respect_ebook,
                                          note4::CardPriority::kHigh, false, false,
                                          &blocked_by, &pol_disp)) {
            (void)store.CompleteBlockedTransaction(tx.transaction_id, blocked_by.c_str(),
                                                   pol_disp.c_str(), now_ep, now_ms);
            if (wait_disp) return MakeAsyncPlaceholder();
            note4::DisplayTransaction btx{};
            (void)store.GetTransaction(tx.transaction_id, &btx);
            return MakeOkPayload(TransactionToJson(btx));
        }
        if (wait_disp) return MakeAsyncPlaceholder();
        return MakeOkPayload(TransactionToJson(tx));
    }

    /* ---- device.set_mode ---- */
    if (std::strcmp(command, "device.set_mode") == 0) {
        const char *mode_v = GetStrOpt(params, "mode");
        if (!mode_v || !note4_agent_set_mode(mode_v)) {
            return MakeStructuredError("invalid_args", "mode must be 'ebook' or 'muse'");
        }
        record_initial_outcome(note4::DeliveryState::kExecuted);
        cJSON *p = cJSON_CreateObject();
        cJSON_AddStringToObject(p, "mode", mode_v);
        cJSON_AddStringToObject(p, "command_id", env.command_id);
        return MakeOkPayload(p);
    }

    /* ---- memo.get & memo.update ---- */
    if (std::strcmp(command, "memo.get") == 0) {
        char *mbuf = static_cast<char *>(calloc(1, 3200));
        if (!mbuf) return MakeStructuredError("out_of_memory", "no memory");
        (void)note4_agent_get_memo(mbuf, 3200);
        char mhash[17];
        note4::FormatHash64Hex(note4::Hash64Fnv1a(mbuf, std::strlen(mbuf)), mhash);
        cJSON *p = cJSON_CreateObject();
        cJSON_AddStringToObject(p, "markdown", mbuf);
        cJSON_AddStringToObject(p, "canonical_hash", mhash);
        free(mbuf);
        return MakeOkPayload(p);
    }

    if (std::strcmp(command, "memo.update") == 0) {
        const char *md_v = GetStrOpt(params, "markdown", "text");
        if (!md_v) return MakeStructuredError("invalid_args", "missing required parameter: markdown");
        const bool app = GetBoolOpt(params, "append", false);
        const bool shw = GetBoolOpt(params, "show", false);
        note4_agent_update_memo(md_v, app, shw);
        record_initial_outcome(shw ? note4::DeliveryState::kDisplayed : note4::DeliveryState::kExecuted);
        cJSON *p = cJSON_CreateObject();
        cJSON_AddStringToObject(p, "command_id", env.command_id);
        cJSON_AddBoolToObject(p, "appended", app);
        cJSON_AddBoolToObject(p, "shown", shw);
        return MakeOkPayload(p);
    }

    /* ---- P1.3: eBook Library Management + Existing ebook.get_current_page / ebook.save_note ---- */
    if (std::strcmp(command, "ebook.get_current_page") == 0) {
        char title[96] = {0}, chap[128] = {0};
        char *excerpt = static_cast<char *>(calloc(1, 1536));
        if (!excerpt) return MakeStructuredError("out_of_memory", "no memory");
        int ch_i = 0, ch_tot = 0, pg_i = 0, pg_tot = 0;
        const bool open = note4_agent_get_ebook_page(
            title, sizeof(title), chap, sizeof(chap), &ch_i, &ch_tot, &pg_i, &pg_tot, excerpt, 1536);
        cJSON *p = cJSON_CreateObject();
        cJSON_AddBoolToObject(p, "book_open", open);
        if (open) {
            note4::EbookLibraryEntry cur{};
            if (note4::GetEbookProgress(nullptr, &cur, nullptr)) {
                cJSON_AddStringToObject(p, "book_id", cur.book_id.c_str());
                cJSON_AddStringToObject(p, "format", cur.format.c_str());
                cJSON_AddNumberToObject(p, "progress_pct", cur.progress_pct);
            }
            cJSON_AddStringToObject(p, "title", title);
            cJSON_AddStringToObject(p, "chapter_title", chap);
            cJSON_AddNumberToObject(p, "chapter", ch_i);
            cJSON_AddNumberToObject(p, "chapter_total", ch_tot);
            cJSON_AddNumberToObject(p, "page", pg_i);
            cJSON_AddNumberToObject(p, "page_total", pg_tot);
            cJSON_AddStringToObject(p, "page_text", excerpt);
        }
        free(excerpt);
        return MakeOkPayload(p);
    }

    if (std::strcmp(command, "ebook.save_note") == 0) {
        const char *title_v = GetStrOpt(params, "title");
        const char *md_v = GetStrOpt(params, "markdown", "text");
        const bool open_now = GetBoolOpt(params, "open_now", false);
        if (!md_v) return MakeStructuredError("invalid_args", "missing required parameter: markdown");
        if (std::strlen(md_v) > 262144) {
            return MakeStructuredError("note_too_large", "note exceeds 256 KB command payload limit");
        }
        char saved_path[112] = {0};
        if (!note4_agent_save_ebook_note(title_v ? title_v : "Muse Note", md_v, open_now,
                                         saved_path, sizeof(saved_path))) {
            return MakeStructuredError("save_failed", "could not queue note save");
        }
        record_initial_outcome(note4::DeliveryState::kExecuted);
        cJSON *p = cJSON_CreateObject();
        cJSON_AddStringToObject(p, "command_id", env.command_id);
        cJSON_AddStringToObject(p, "path", saved_path);
        cJSON_AddBoolToObject(p, "opened", open_now);
        return MakeOkPayload(p);
    }

    auto book_entry_to_json = [](const note4::EbookLibraryEntry &b) -> cJSON * {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "book_id", b.book_id.c_str());
        cJSON_AddStringToObject(o, "filename", b.filename.c_str());
        cJSON_AddStringToObject(o, "title", b.title.c_str());
        cJSON_AddStringToObject(o, "format", b.format.c_str());
        cJSON_AddNumberToObject(o, "size_bytes", static_cast<double>(b.size_bytes));
        cJSON_AddNumberToObject(o, "chapter", static_cast<double>(b.chapter));
        cJSON_AddNumberToObject(o, "chapter_total", static_cast<double>(b.chapter_total));
        cJSON_AddNumberToObject(o, "char_offset", static_cast<double>(b.char_offset));
        cJSON_AddNumberToObject(o, "progress_pct", b.progress_pct);
        cJSON_AddNumberToObject(o, "last_opened_at", static_cast<double>(b.last_opened_at));
        cJSON_AddNumberToObject(o, "bookmark_count", static_cast<double>(b.bookmark_count));
        cJSON_AddBoolToObject(o, "active", b.is_active);
        return o;
    };

    if (std::strcmp(command, "ebook.list") == 0) {
        const auto books = note4::ListEbookLibrary();
        cJSON *p = cJSON_CreateObject();
        cJSON *arr = cJSON_CreateArray();
        for (const auto &b : books) {
            cJSON_AddItemToArray(arr, book_entry_to_json(b));
        }
        cJSON_AddNumberToObject(p, "count", static_cast<double>(books.size()));
        cJSON_AddItemToObject(p, "books", arr);
        return MakeOkPayload(p);
    }

    if (std::strcmp(command, "ebook.open") == 0) {
        const char *bid = GetStrOpt(params, "book_id", "filename");
        if (!bid) bid = GetStrOpt(params, "name", "title");
        if (!bid) return MakeStructuredError("invalid_args", "missing book_id or filename");
        const bool rst = GetBoolOpt(params, "reset_progress", false);
        const bool sw = GetBoolOpt(params, "switch_mode", true);
        note4::EbookLibraryEntry opened{};
        std::string err;
        if (!note4::OpenEbookById(bid, rst, sw, &opened, &err)) {
            return MakeStructuredError("book_open_failed", err.c_str());
        }
        record_initial_outcome(sw ? note4::DeliveryState::kDisplayed : note4::DeliveryState::kExecuted);
        return MakeOkPayload(book_entry_to_json(opened));
    }

    if (std::strcmp(command, "ebook.delete") == 0) {
        const char *bid = GetStrOpt(params, "book_id", "filename");
        if (!bid) bid = GetStrOpt(params, "name");
        if (!bid) return MakeStructuredError("invalid_args", "missing book_id");
        std::string del_id, err;
        if (!note4::DeleteEbookById(bid, &del_id, &err)) {
            return MakeStructuredError("book_delete_failed", err.c_str());
        }
        record_initial_outcome(note4::DeliveryState::kExecuted);
        cJSON *p = cJSON_CreateObject();
        cJSON_AddStringToObject(p, "deleted_book_id", del_id.c_str());
        return MakeOkPayload(p);
    }

    if (std::strcmp(command, "ebook.get_progress") == 0) {
        const char *bid = GetStrOpt(params, "book_id", "filename");
        note4::EbookLibraryEntry prog{};
        std::string err;
        if (!note4::GetEbookProgress(bid, &prog, &err)) {
            return MakeStructuredError("book_not_found", err.c_str());
        }
        return MakeOkPayload(book_entry_to_json(prog));
    }

    if (std::strcmp(command, "ebook.set_progress") == 0) {
        const char *bid = GetStrOpt(params, "book_id", "filename");
        const int ch = static_cast<int>(GetInt64Opt(params, "chapter", -1));
        const int pg = static_cast<int>(GetInt64Opt(params, "page", -1));
        const int ofs = static_cast<int>(GetInt64Opt(params, "char_offset", -1));
        const int pct = static_cast<int>(GetInt64Opt(params, "progress_pct", -1));
        if (ch < 0 && pg < 0 && ofs < 0 && pct < 0) {
            return MakeStructuredError("invalid_args", "specify chapter, page, char_offset, or progress_pct");
        }
        note4::EbookLibraryEntry prog{};
        std::string err;
        if (!note4::SetEbookProgress(bid, ch, pg, ofs, pct, &prog, &err)) {
            return MakeStructuredError("set_progress_failed", err.c_str());
        }
        record_initial_outcome(note4::DeliveryState::kExecuted);
        return MakeOkPayload(book_entry_to_json(prog));
    }

    if (std::strcmp(command, "ebook.bookmarks") == 0) {
        const char *act = GetStrOpt(params, "action");
        const char *bid = GetStrOpt(params, "book_id", "filename");
        const int idx = static_cast<int>(GetInt64Opt(params, "index", -1));
        const char *lbl = GetStrOpt(params, "label");
        std::vector<note4::EbookBookmarkItem> bms;
        std::string err;
        if (!note4::ManageEbookBookmarks(act ? act : "list", bid, idx, lbl, &bms, &err)) {
            return MakeStructuredError("bookmark_failed", err.c_str());
        }
        if (act && strcasecmp(act, "list") != 0) {
            record_initial_outcome(note4::DeliveryState::kExecuted);
        }
        cJSON *p = cJSON_CreateObject();
        cJSON *arr = cJSON_CreateArray();
        for (const auto &b : bms) {
            cJSON *bo = cJSON_CreateObject();
            cJSON_AddNumberToObject(bo, "index", static_cast<double>(b.index));
            cJSON_AddNumberToObject(bo, "chapter", static_cast<double>(b.chapter));
            cJSON_AddNumberToObject(bo, "char_offset", static_cast<double>(b.char_offset));
            cJSON_AddStringToObject(bo, "label", b.label.c_str());
            cJSON_AddItemToArray(arr, bo);
        }
        cJSON_AddNumberToObject(p, "count", static_cast<double>(bms.size()));
        cJSON_AddItemToObject(p, "bookmarks", arr);
        return MakeOkPayload(p);
    }

    return MakeStructuredError("unsupported", "unsupported NOTE4 command");
}
