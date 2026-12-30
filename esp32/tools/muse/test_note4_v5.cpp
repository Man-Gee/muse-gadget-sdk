/*
 * ZecTrix NOTE4 v5 End-to-End Automated Host Test Suite
 *
 * Compiles and executes the real NOTE4 firmware modules on the host:
 *   - note4_store.cpp
 *   - note4_epub.cpp
 *   - note4_text_layout.cpp
 *   - note4_companion.cpp
 *   - note4_commands.cpp
 *   - note4_canvas_rot.c, note4_ui_fonts.c, note4_cjk_font.c, cJSON.c
 *
 * Covers all 16 required acceptance scenarios + unlimited multi-MB Chinese EPUB
 * streaming compaction + power-loss CRC .bak recovery + quiet-hours policy.
 */
#include "note4_companion.h"
#include "note4_companion_bridge.h"
#include "note4_epub.h"
#include "note4_store.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>
#include <zlib.h>

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_littlefs.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs.h"

extern "C" {
#include "muse_audio.h"
#include "muse_battery.h"
#include "muse_ble.h"
#include "muse_call.h"
#include "muse_input.h"
#include "muse_link.h"
#include "muse_menu.h"
#include "muse_settings.h"
#include "muse_spk_dsp.h"
#include "muse_state.h"
#include "muse_ui.h"
#include "muse_voice.h"
#include "muse_wifi.h"

void note4_host_test_simulate_reboot(void);
}

namespace fs = std::filesystem;

/* ================= Controllable Host Hardware & SDK Fakes ================= */

namespace {

int64_t g_fake_uptime_us = 10'000'000LL;
bool g_fake_ctrl_connected = true;
bool g_fake_ctrl_running = true;
uint32_t g_fake_session_live = 101;
bool g_fake_wifi_on = true;
bool g_fake_wifi_connected = true;
bool g_fake_wifi_napping = false;
bool g_fake_ble_connected = true;
bool g_fake_ble_call_active = false;
bool g_fake_asleep = false;
bool g_fake_cpu_low = false;
muse_mode_t g_fake_muse_mode = MUSE_MODE_IDLE;
int g_fake_rot = 0;
int g_fake_sleep_s = 180;
int g_fake_vol = 65;
int g_fake_mic_gain = 100;
bool g_fake_spk_on = true;

int g_fake_raw_adc = 2460;
int g_fake_raw_mv = 3960;
int g_fake_filt_mv = 3960;
int g_fake_pct = 71;
bool g_fake_charging = false;
bool g_fake_charge_done = false;
bool g_fake_usb = false;

bool g_have_committed_fb = false;
uint8_t g_committed_2bpp[NOTE4_EPD_2BPP_BYTES];
uint32_t g_epd_refresh_commits = 0;

struct AsyncReply {
    uint64_t session_gen = 0;
    std::string request_id;
    std::string json_str;
};
std::vector<AsyncReply> g_async_replies;

/* Stateful in-RAM NVS surviving simulated reboots */
std::map<std::string, std::vector<uint8_t>> g_nvs_kv;

/* Periodic timer callback saved by esp_timer_create */
void (*g_periodic_cb)(void *) = nullptr;
void *g_periodic_arg = nullptr;

note4_canvas_t g_worker_canvas;

}  // namespace

extern "C" {

int64_t esp_timer_get_time(void) { return g_fake_uptime_us; }
esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out) {
    if (args) {
        g_periodic_cb = args->callback;
        g_periodic_arg = args->arg;
    }
    static int dummy;
    if (out) *out = reinterpret_cast<esp_timer_handle_t>(&dummy);
    return ESP_OK;
}
esp_err_t esp_timer_start_once(esp_timer_handle_t, uint64_t) { return ESP_OK; }
esp_err_t esp_timer_stop(esp_timer_handle_t) { return ESP_OK; }

esp_err_t esp_vfs_littlefs_register(const esp_vfs_littlefs_conf_t *conf) {
    if (conf && conf->base_path) {
        fs::create_directories(conf->base_path);
    }
    return ESP_OK;
}
esp_err_t esp_littlefs_info(const char *label, size_t *tot, size_t *used) {
    const bool is_apps = label && std::strcmp(label, "apps") == 0;
    if (tot) *tot = is_apps ? (2 * 1024 * 1024) : (4 * 1024 * 1024);
    if (used) *used = is_apps ? 32768 : 196608;
    return ESP_OK;
}

esp_reset_reason_t esp_reset_reason(void) { return ESP_RST_POWERON; }
void esp_restart(void) {}
esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap) {
    if (!g_fake_wifi_connected || !ap) return ESP_FAIL;
    ap->rssi = -54;
    return ESP_OK;
}
const esp_app_desc_t *esp_app_get_description(void) {
    static const esp_app_desc_t d = { "1.0.0+gnote4v5" };
    return &d;
}

/* NVS simulation */
esp_err_t nvs_open(const char *, nvs_open_mode_t, nvs_handle_t *out) {
    if (out) *out = 1;
    return ESP_OK;
}
void nvs_close(nvs_handle_t) {}
esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; }
esp_err_t nvs_erase_key(nvs_handle_t, const char *k) {
    g_nvs_kv.erase(k);
    return ESP_OK;
}
esp_err_t nvs_set_u8(nvs_handle_t, const char *k, uint8_t v) {
    g_nvs_kv[k] = {v};
    return ESP_OK;
}
esp_err_t nvs_get_u8(nvs_handle_t, const char *k, uint8_t *o) {
    auto it = g_nvs_kv.find(k);
    if (it == g_nvs_kv.end() || it->second.size() != 1) return ESP_ERR_NOT_FOUND;
    *o = it->second[0];
    return ESP_OK;
}
esp_err_t nvs_set_i16(nvs_handle_t, const char *k, int16_t v) {
    g_nvs_kv[k].resize(2);
    std::memcpy(g_nvs_kv[k].data(), &v, 2);
    return ESP_OK;
}
esp_err_t nvs_get_i16(nvs_handle_t, const char *k, int16_t *o) {
    auto it = g_nvs_kv.find(k);
    if (it == g_nvs_kv.end() || it->second.size() != 2) return ESP_ERR_NOT_FOUND;
    std::memcpy(o, it->second.data(), 2);
    return ESP_OK;
}
esp_err_t nvs_set_u32(nvs_handle_t, const char *k, uint32_t v) {
    g_nvs_kv[k].resize(4);
    std::memcpy(g_nvs_kv[k].data(), &v, 4);
    return ESP_OK;
}
esp_err_t nvs_get_u32(nvs_handle_t, const char *k, uint32_t *o) {
    auto it = g_nvs_kv.find(k);
    if (it == g_nvs_kv.end() || it->second.size() != 4) return ESP_ERR_NOT_FOUND;
    std::memcpy(o, it->second.data(), 4);
    return ESP_OK;
}
esp_err_t nvs_set_str(nvs_handle_t, const char *k, const char *v) {
    const size_t n = std::strlen(v) + 1;
    g_nvs_kv[k].assign(reinterpret_cast<const uint8_t *>(v), reinterpret_cast<const uint8_t *>(v) + n);
    return ESP_OK;
}
esp_err_t nvs_get_str(nvs_handle_t, const char *k, char *o, size_t *len) {
    auto it = g_nvs_kv.find(k);
    if (it == g_nvs_kv.end()) return ESP_ERR_NOT_FOUND;
    if (!o) { *len = it->second.size(); return ESP_OK; }
    if (*len < it->second.size()) return ESP_FAIL;
    std::memcpy(o, it->second.data(), it->second.size());
    *len = it->second.size();
    return ESP_OK;
}
esp_err_t nvs_set_blob(nvs_handle_t, const char *k, const void *v, size_t len) {
    g_nvs_kv[k].assign(static_cast<const uint8_t *>(v), static_cast<const uint8_t *>(v) + len);
    return ESP_OK;
}
esp_err_t nvs_get_blob(nvs_handle_t, const char *k, void *o, size_t *len) {
    auto it = g_nvs_kv.find(k);
    if (it == g_nvs_kv.end()) return ESP_ERR_NOT_FOUND;
    if (!o) { *len = it->second.size(); return ESP_OK; }
    if (*len < it->second.size()) return ESP_FAIL;
    std::memcpy(o, it->second.data(), it->second.size());
    *len = it->second.size();
    return ESP_OK;
}

/* Noise Control & Board Hooks */
bool noise_ctrl_is_connected(void) { return g_fake_ctrl_connected; }
bool noise_ctrl_is_running(void) { return g_fake_ctrl_running; }
uint32_t noise_ctrl_session_live(void) { return g_fake_ctrl_connected ? g_fake_session_live : 0; }

void noise_ctrl_send_command_result(uint64_t session_generation, const char *request_id, cJSON *result) {
    char *s = cJSON_PrintUnformatted(result);
    g_async_replies.push_back({session_generation, request_id ? request_id : "", s ? s : "{}"});
    if (s) cJSON_free(s);
    cJSON_Delete(result);
    if (g_fake_ctrl_connected) {
        note4_agent_on_result_ack(request_id, true);
    }
}

cJSON *noise_ctrl_device_health_json(bool) {
    cJSON *h = cJSON_CreateObject();
    cJSON_AddStringToObject(h, "overall", "ok");
    cJSON_AddStringToObject(h, "version", "1.0.0+gnote4v5");
    note4_agent_augment_health_json(h);
    return h;
}

bool note4_input_is_wifi_napping(void) { return g_fake_wifi_napping; }
bool note4_board_copy_committed_2bpp(uint8_t *out_2bpp, size_t cap) {
    if (!g_have_committed_fb || !out_2bpp || cap < NOTE4_EPD_2BPP_BYTES) return false;
    std::memcpy(out_2bpp, g_committed_2bpp, NOTE4_EPD_2BPP_BYTES);
    return true;
}
void note4_board_get_power_diag(int *raw_adc, int *raw_mv, int *filt_mv, int *pct, bool *efuse, int64_t *age_ms) {
    if (raw_adc) *raw_adc = g_fake_raw_adc;
    if (raw_mv) *raw_mv = g_fake_raw_mv;
    if (filt_mv) *filt_mv = g_fake_filt_mv;
    if (pct) *pct = g_fake_pct;
    if (efuse) *efuse = true;
    if (age_ms) *age_ms = 250;
}
void note4_board_notify_epd(void) {}
void note4_board_request_lvgl_full_refresh(void) {}
void note4_board_arm_hd_settle(uint32_t) {}
void note4_board_draw_sleeping_muse(note4_canvas_t *, int, int, int) {}

/* Hardware RTC / NFC / HTTP stubs */
bool note4_rtc_is_ready(void) { return true; }
esp_err_t note4_rtc_write_utc(time_t) { return ESP_OK; }
esp_err_t note4_rtc_sync_from_system_time(void) { return ESP_OK; }
bool note4_nfc_has_pending_field_activity(void) { return false; }
bool note4_nfc_poll_incoming_ndef(char *, size_t) { return false; }
esp_err_t note4_nfc_set_power(bool) { return ESP_OK; }
esp_err_t note4_http_server_register_events(void) { return ESP_OK; }
bool note4_http_get_lan_ip(char *out, size_t cap) {
    if (!g_fake_wifi_connected || !out || cap < 16) return false;
    std::snprintf(out, cap, "192.168.1.117");
    return true;
}

/* Muse SDK C stubs */
void muse_audio_set_volume(int v) { g_fake_vol = v; }
void muse_battery_read(muse_battery_t *b) {
    if (b) std::memset(b, 0, sizeof(*b));
}
bool muse_battery_drain(const muse_battery_t *, int *rate10, int *full_h) {
    if (rate10) *rate10 = 7;
    if (full_h) *full_h = 120;
    return true;
}
void muse_ble_status(muse_ble_status_t *o) {
    if (!o) return;
    std::memset(o, 0, sizeof(*o));
    o->state = g_fake_ble_connected ? MUSE_BLE_CONNECTED : MUSE_BLE_ADVERTISING;
}
void muse_ble_phone_setup(bool) {}
bool muse_call_supported(void) { return true; }
bool muse_call_available(void) { return g_fake_ble_connected; }
bool muse_call_active(void) { return g_fake_ble_call_active; }
void muse_call_start_from(const char *) { g_fake_ble_call_active = true; }
void muse_call_end_from(const char *) { g_fake_ble_call_active = false; }
bool muse_input_cpu_low(void) { return g_fake_cpu_low; }
void muse_input_wake(const char *) { g_fake_asleep = false; }
muse_link_state_t muse_link_state(void) { return g_fake_ctrl_connected ? MUSE_LINK_ONLINE : MUSE_LINK_OFFLINE; }
const char *muse_link_state_name(muse_link_state_t s) { return s == MUSE_LINK_ONLINE ? "online" : "offline"; }
bool muse_link_req_ready(void) { return g_fake_ctrl_connected; }
bool muse_link_token_stored(void) { return true; }
bool muse_link_vm_linked(void) { return true; }
void muse_link_reset_setup(void) {}
void muse_menu_close(void) {}
void muse_pixel_set_sleeping(bool) {}

bool muse_settings_wifi_on(void) { return g_fake_wifi_on; }
void muse_settings_set_wifi_on(bool on) { g_fake_wifi_on = on; }
bool muse_settings_ble_on(void) { return true; }
size_t muse_settings_device_token_len(void) { return 32; }
int muse_settings_volume(void) { return g_fake_vol; }
void muse_settings_set_volume(int v) { g_fake_vol = v; }
bool muse_settings_speaker_on(void) { return g_fake_spk_on; }
void muse_settings_set_speaker_on(bool on) { g_fake_spk_on = on; }
int muse_settings_mic_gain(void) { return g_fake_mic_gain; }
void muse_settings_set_mic_gain(int g) { g_fake_mic_gain = g; }
esp_err_t muse_settings_set_rotation(int deg) { g_fake_rot = deg; return ESP_OK; }
int muse_settings_sleep_s(void) { return g_fake_sleep_s; }
void muse_settings_set_sleep_s(int s) { g_fake_sleep_s = s; }

void muse_spk_dsp_defaults(muse_spk_dsp_cfg_t *c) { if (c) std::memset(c, 0, sizeof(*c)); }
void muse_spk_dsp_config(muse_spk_dsp_cfg_t *c, bool *en, uint32_t *gen) { if (c) std::memset(c, 0, sizeof(*c)); if (en) *en = true; if (gen) *gen = 1; }
void muse_spk_dsp_set(const muse_spk_dsp_cfg_t *) {}
void muse_spk_dsp_enable(bool) {}

muse_mode_t muse_state_mode(float *s) { if (s) *s = 1.0f; return g_fake_muse_mode; }
bool muse_state_asleep(void) { return g_fake_asleep; }
void muse_state_set_asleep(bool a) { g_fake_asleep = a; }
bool muse_state_on_battery(void) { return !g_fake_usb; }
muse_power_t muse_state_power(void) {
    muse_power_t p{};
    p.battery_pct = g_fake_pct;
    p.battery_mv = g_fake_filt_mv;
    p.charging = g_fake_charging;
    p.usb = g_fake_usb;
    p.charge_done = g_fake_charge_done;
    return p;
}
void muse_state_poke(void) {}
bool muse_state_caption(char *o, size_t c, uint32_t *ver) { if (o && c) o[0] = '\0'; if (ver) *ver = 0; return false; }
void muse_state_caption_shown(void) {}
bool muse_state_hint_pending(void) { return false; }
void muse_state_set_page(int, int) {}
void muse_state_set_cjk_page(int, int) {}
void muse_state_set_latin_page(int, int) {}
bool muse_subs_band_shown(void) { return false; }
void muse_ui_image_hide(void) {}
void muse_ui_note4_sync_caption_pager(void) {}
void muse_ui_show_volume_hint(int) {}
bool muse_voice_resting(void) { return true; }
void muse_wifi_apply(void) { g_fake_wifi_connected = g_fake_wifi_on; }
bool muse_wifi_connected(void) { return g_fake_wifi_connected; }
void muse_wifi_nap(bool n) { g_fake_wifi_napping = n; }
void muse_wifi_status(muse_wifi_status_t *o) {
    if (!o) return;
    std::memset(o, 0, sizeof(*o));
    o->state = g_fake_wifi_connected ? MUSE_WIFI_CONNECTED : MUSE_WIFI_OFF;
    std::snprintf(o->ssid, sizeof(o->ssid), "NOTE4-Lab");
    if (g_fake_wifi_connected) std::snprintf(o->ip, sizeof(o->ip), "192.168.1.117");
    o->rssi = -54;
}

}  // extern "C"

/* ================= Test Helpers ================= */

namespace {

void PumpEpdWorkerCycle(bool simulate_panel_error = false)
{
    bool force_full = false;
    bool enter_stby = false;
    if (note4_companion_service_worker_ex(&g_worker_canvas, &force_full, &enter_stby)) {
        const char *rtype = force_full ? "gray4_ui_full" : "partial_1bpp";
        note4_companion_on_epd_refresh_begin(rtype);
        g_fake_uptime_us += force_full ? 920'000LL : 380'000LL;
        if (simulate_panel_error) {
            note4_companion_on_epd_refresh_committed(false, rtype, nullptr, 0, "ESP_ERR_TIMEOUT");
        } else {
            std::memcpy(g_committed_2bpp, g_worker_canvas.phys_2bpp, NOTE4_EPD_2BPP_BYTES);
            g_have_committed_fb = true;
            ++g_epd_refresh_commits;
            note4_companion_on_epd_refresh_committed(true, rtype, g_committed_2bpp, NOTE4_EPD_2BPP_BYTES, nullptr);
        }
    }
    /* Flush dirty stores cleanly just as epd_worker_task does */
    note4::GetStore().FlushDirtyToDisk();
}

cJSON *InvokeSyncOrAsync(const char *cmd,
                         const char *params_json,
                         const char *req_id = "req-1",
                         uint64_t sess_gen = 1,
                         bool pump_worker = true,
                         bool *out_was_async = nullptr)
{
    cJSON *params = params_json ? cJSON_Parse(params_json) : cJSON_CreateObject();
    assert(params != nullptr);
    const size_t before_async = g_async_replies.size();
    cJSON *res = note4_agent_handle_command(cmd, params, req_id, sess_gen);
    cJSON_Delete(params);
    assert(res != nullptr);

    cJSON *async_flag = cJSON_GetObjectItem(res, "_async");
    if (cJSON_IsTrue(async_flag)) {
        cJSON_Delete(res);
        if (out_was_async) *out_was_async = true;
        if (!pump_worker) return nullptr;
        PumpEpdWorkerCycle(false);
        assert(g_async_replies.size() > before_async);
        cJSON *parsed = cJSON_Parse(g_async_replies.back().json_str.c_str());
        assert(parsed != nullptr);
        return parsed;
    }
    if (out_was_async) *out_was_async = false;
    if (pump_worker) {
        PumpEpdWorkerCycle(false);
    }
    return res;
}

/* Build a real multi-megabyte EPUB in memory containing:
 *  1. mimetype
 *  2. META-INF/container.xml
 *  3. OEBPS/Fonts/HugeFont.otf (multi-MB embedded font to verify streaming stripping!)
 *  4. OEBPS/Images/Cover.jpg (multi-MB cover image to verify streaming stripping!)
 *  5. OEBPS/content.opf (Traditional Chinese <dc:title>香港巴士路線指南</dc:title>)
 *  6. OEBPS/ch1.xhtml (encoded with ZIP general-purpose bit 3 streaming Data Descriptor + deflate!)
 */
void AppendLe16(std::vector<uint8_t> &v, uint16_t x) {
    v.push_back(static_cast<uint8_t>(x & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
}
void AppendLe32(std::vector<uint8_t> &v, uint32_t x) {
    for (int i = 0; i < 4; ++i) v.push_back(static_cast<uint8_t>((x >> (i * 8)) & 0xFF));
}

std::vector<uint8_t> DeflateRaw(const std::string &in) {
    z_stream zs{};
    assert(deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK);
    std::vector<uint8_t> out(in.size() + 256);
    zs.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(in.data()));
    zs.avail_in = static_cast<uInt>(in.size());
    zs.next_out = out.data();
    zs.avail_out = static_cast<uInt>(out.size());
    assert(deflate(&zs, Z_FINISH) == Z_STREAM_END);
    out.resize(zs.total_out);
    deflateEnd(&zs);
    return out;
}

struct ZipBuildEntry {
    std::string name;
    uint16_t flags;
    uint16_t method;
    uint32_t crc;
    uint32_t comp_size;
    uint32_t uncomp_size;
    uint32_t local_offset;
};

std::vector<uint8_t> BuildHugeChineseEpub(size_t huge_font_bytes, size_t huge_img_bytes)
{
    std::vector<uint8_t> zip;
    zip.reserve(huge_font_bytes + huge_img_bytes + 16384);
    std::vector<ZipBuildEntry> cd_entries;

    auto add_entry = [&](const std::string &name, const uint8_t *raw, size_t raw_len,
                         bool compress, bool use_bit3_dd) {
        const uint32_t crc = static_cast<uint32_t>(crc32(0L, raw, static_cast<uInt>(raw_len)));
        std::vector<uint8_t> comp_buf;
        const uint8_t *payload = raw;
        size_t payload_len = raw_len;
        uint16_t method = 0;
        if (compress) {
            comp_buf = DeflateRaw(std::string(reinterpret_cast<const char *>(raw), raw_len));
            payload = comp_buf.data();
            payload_len = comp_buf.size();
            method = 8;
        }
        const uint16_t flags = use_bit3_dd ? 0x0808U : 0x0800U;  /* UTF-8 + optional bit 3 */
        const uint32_t local_ofs = static_cast<uint32_t>(zip.size());

        AppendLe32(zip, 0x04034B50U);
        AppendLe16(zip, 20);
        AppendLe16(zip, flags);
        AppendLe16(zip, method);
        AppendLe16(zip, 0);
        AppendLe16(zip, 0);
        AppendLe32(zip, use_bit3_dd ? 0 : crc);
        AppendLe32(zip, use_bit3_dd ? 0 : static_cast<uint32_t>(payload_len));
        AppendLe32(zip, use_bit3_dd ? 0 : static_cast<uint32_t>(raw_len));
        AppendLe16(zip, static_cast<uint16_t>(name.size()));
        AppendLe16(zip, 0);
        zip.insert(zip.end(), name.begin(), name.end());
        zip.insert(zip.end(), payload, payload + payload_len);
        if (use_bit3_dd) {
            AppendLe32(zip, 0x08074B50U);
            AppendLe32(zip, crc);
            AppendLe32(zip, static_cast<uint32_t>(payload_len));
            AppendLe32(zip, static_cast<uint32_t>(raw_len));
        }

        cd_entries.push_back({name, flags, method, crc,
                              static_cast<uint32_t>(payload_len),
                              static_cast<uint32_t>(raw_len), local_ofs});
    };

    const std::string mime = "application/epub+zip";
    add_entry("mimetype", reinterpret_cast<const uint8_t *>(mime.data()), mime.size(), false, false);

    const std::string container =
        "<?xml version=\"1.0\"?><container version=\"1.0\" xmlns=\"urn:oasis:names:tc:opendocument:xmlns:container\">"
        "<rootfiles><rootfile full-path=\"OEBPS/content.opf\" media-type=\"application/oebps-package+xml\"/></rootfiles></container>";
    add_entry("META-INF/container.xml", reinterpret_cast<const uint8_t *>(container.data()), container.size(), true, false);

    std::vector<uint8_t> huge_font(huge_font_bytes, 0xA5);
    add_entry("OEBPS/Fonts/NotoSerifTC-Regular.otf", huge_font.data(), huge_font.size(), false, false);

    std::vector<uint8_t> huge_img(huge_img_bytes, 0x5A);
    add_entry("OEBPS/Images/HighResCover.jpg", huge_img.data(), huge_img.size(), false, true);

    const std::string opf =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<package xmlns=\"http://www.idpf.org/2007/opf\" version=\"3.0\">"
        "<metadata xmlns:dc=\"http://purl.org/dc/elements/1.1/\">"
        "<dc:title>香港巴士路線與深水埗散步指南</dc:title>"
        "</metadata>"
        "<manifest>"
        "<item id=\"c1\" href=\"ch1.xhtml\" media-type=\"application/xhtml+xml\"/>"
        "<item id=\"c2\" href=\"ch2.xhtml\" media-type=\"application/xhtml+xml\"/>"
        "</manifest>"
        "<spine><itemref idref=\"c1\"/><itemref idref=\"c2\"/></spine>"
        "</package>";
    add_entry("OEBPS/content.opf", reinterpret_cast<const uint8_t *>(opf.data()), opf.size(), true, false);

    const std::string ch1 =
        "<html><head><title>第一章：深水埗出發</title></head><body>"
        "<h1>第一章：深水埗出發</h1>"
        "<p>早上十點十八分，在深水埗欽州街等候九巴 6C 往九龍城碼頭。電子紙螢幕清晰顯示繁體中文字體與表格。</p>"
        "<p>第二段測試文字：支援書籤、章節進度百分比以及重啟後自動恢復閱讀位置。</p>"
        "</body></html>";
    add_entry("OEBPS/ch1.xhtml", reinterpret_cast<const uint8_t *>(ch1.data()), ch1.size(), true, true);

    const std::string ch2 =
        "<html><head><title>第二章：紅磡海濱</title></head><body>"
        "<h1>第二章：紅磡海濱</h1>"
        "<p>吹住海風睇書，零耗電待機電池可以用足成個禮拜。</p>"
        "</body></html>";
    add_entry("OEBPS/ch2.xhtml", reinterpret_cast<const uint8_t *>(ch2.data()), ch2.size(), true, false);

    const uint32_t cd_offset = static_cast<uint32_t>(zip.size());
    for (const auto &e : cd_entries) {
        AppendLe32(zip, 0x02014B50U);
        AppendLe16(zip, 20);
        AppendLe16(zip, 20);
        AppendLe16(zip, e.flags);
        AppendLe16(zip, e.method);
        AppendLe16(zip, 0);
        AppendLe16(zip, 0);
        AppendLe32(zip, e.crc);
        AppendLe32(zip, e.comp_size);
        AppendLe32(zip, e.uncomp_size);
        AppendLe16(zip, static_cast<uint16_t>(e.name.size()));
        AppendLe16(zip, 0);
        AppendLe16(zip, 0);
        AppendLe16(zip, 0);
        AppendLe16(zip, 0);
        AppendLe32(zip, 0);
        AppendLe32(zip, e.local_offset);
        zip.insert(zip.end(), e.name.begin(), e.name.end());
    }
    const uint32_t cd_size = static_cast<uint32_t>(zip.size()) - cd_offset;
    AppendLe32(zip, 0x06054B50U);
    AppendLe16(zip, 0);
    AppendLe16(zip, 0);
    AppendLe16(zip, static_cast<uint16_t>(cd_entries.size()));
    AppendLe16(zip, static_cast<uint16_t>(cd_entries.size()));
    AppendLe32(zip, cd_size);
    AppendLe32(zip, cd_offset);
    AppendLe16(zip, 0);
    return zip;
}

}  // namespace

int main()
{
    fs::remove_all(NOTE4_FILES_ROOT);
    fs::remove_all(NOTE4_BOOKS_EXT_ROOT);
    fs::create_directories(NOTE4_FILES_ROOT);
    fs::create_directories(NOTE4_BOOKS_EXT_ROOT);

    std::printf("[BOOT] Initializing NOTE4 Companion & v5 Store...\n");
    assert(note4_companion_init(nullptr, nullptr, nullptr) == ESP_OK);
    note4_companion_set_clock_config(1798509600LL, 480, 15); /* 2026-12-29 HKT (+08:00) */
    PumpEpdWorkerCycle();

    /* =========================================================================
     * SCENARIO 1: Chinese Markdown + display.get_state + display.get_framebuffer
     * ========================================================================= */
    std::printf("[1/16] Scenario 1: Chinese Markdown push, async stage=displayed, hashes & RLE/raw framebuffer readback...\n");
    {
        bool was_async = false;
        cJSON *res = InvokeSyncOrAsync(
            "display.show_markdown",
            R"({"title":"九巴 6C 班次","markdown":"# 深水埗巴士時間表\n\n| 路線 | 目的地 | 預計到站 |\n| --- | --- | --- |\n| 6C | 九龍城碼頭 | 3 分鐘 |\n| 112 | 北角 | 7 分鐘 |\n\n- [ ] 帶八達通","command_id":"cmd-zh-bus-1"})",
            "req-zh-1", 1, true, &was_async);
        assert(was_async);
        assert(cJSON_IsTrue(cJSON_GetObjectItem(res, "ok")));
        cJSON *pl = cJSON_GetObjectItem(res, "payload");
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(pl, "stage")), "displayed") == 0);
        assert(cJSON_IsTrue(cJSON_GetObjectItem(pl, "displayed")));
        const std::string content_id = cJSON_GetStringValue(cJSON_GetObjectItem(pl, "content_id"));
        const std::string canon_hash = cJSON_GetStringValue(cJSON_GetObjectItem(pl, "canonical_hash"));
        const std::string fb_hash = cJSON_GetStringValue(cJSON_GetObjectItem(pl, "framebuffer_hash"));
        assert(!content_id.empty() && canon_hash.size() == 16 && fb_hash.size() == 16);
        cJSON_Delete(res);

        cJSON *st = InvokeSyncOrAsync("display.get_state", "{}", "req-st-1", 1, false);
        cJSON *spl = cJSON_GetObjectItem(st, "payload");
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(spl, "visible_surface")), "markdown_card") == 0);
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(spl, "content_id")), content_id.c_str()) == 0);
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(spl, "canonical_hash")), canon_hash.c_str()) == 0);
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(spl, "framebuffer_hash")), fb_hash.c_str()) == 0);
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(spl, "panel_retention")), "redrawn") == 0);
        assert(cJSON_GetObjectItem(spl, "page_count")->valueint >= 1);
        cJSON_Delete(st);

        /* Read back full framebuffer via RLE Base64 and verify pixel-exact hash! */
        cJSON *fbr = InvokeSyncOrAsync("display.get_framebuffer", R"({"encoding":"rle_base64","max_bytes":16384})", "req-fb-1", 1, false);
        cJSON *fbp = cJSON_GetObjectItem(fbr, "payload");
        assert(cJSON_IsTrue(cJSON_GetObjectItem(fbp, "eof")));
        const char *b64 = cJSON_GetStringValue(cJSON_GetObjectItem(fbp, "data_b64"));
        auto b64_dec = [](const char *s) -> std::vector<uint8_t> {
            std::vector<uint8_t> out;
            int val = 0, valb = -8;
            for (const unsigned char *p = reinterpret_cast<const unsigned char *>(s); *p; ++p) {
                int d = -1;
                if (*p >= 'A' && *p <= 'Z') d = *p - 'A';
                else if (*p >= 'a' && *p <= 'z') d = *p - 'a' + 26;
                else if (*p >= '0' && *p <= '9') d = *p - '0' + 52;
                else if (*p == '+') d = 62;
                else if (*p == '/') d = 63;
                else if (*p == '=') break;
                if (d < 0) continue;
                val = (val << 6) + d;
                valb += 6;
                if (valb >= 0) {
                    out.push_back(static_cast<uint8_t>((val >> valb) & 0xFF));
                    valb -= 8;
                }
            }
            return out;
        };
        const std::vector<uint8_t> rle_bytes = b64_dec(b64);
        const std::vector<uint8_t> raw_fb = note4::PackBitsRleDecode(rle_bytes.data(), rle_bytes.size(), NOTE4_EPD_2BPP_BYTES);
        assert(raw_fb.size() == NOTE4_EPD_2BPP_BYTES);
        char decoded_hex[17];
        note4::FormatHash64Hex(note4::Hash64Fnv1a(raw_fb.data(), raw_fb.size()), decoded_hex);
        assert(fb_hash == decoded_hex);
        /* Confirm non-white ink pixels were actually rendered onto the 2-bpp canvas */
        size_t ink_bytes = 0;
        for (uint8_t b : raw_fb) if (b != 0xFF) ++ink_bytes;
        assert(ink_bytes > 500);
        cJSON_Delete(fbr);
    }

    /* =========================================================================
     * SCENARIO 2: Push in eBook mode, Menu mode, Voice call, and Standby/Quiet
     * ========================================================================= */
    std::printf("[2/16] Scenario 2: Mode blocking/deferral reporting (eBook, Menu, Voice call, Standby)...\n");
    {
        cJSON_Delete(InvokeSyncOrAsync("device.set_mode", R"({"mode":"ebook"})", "req-m1", 1, true));
        /* Non-urgent card_upsert in eBook mode without show_now -> stage=blocked, blocked_by=ebook_mode */
        cJSON *eb_res = InvokeSyncOrAsync(
            "display.card_upsert",
            R"({"card_id":"card-bg-1","title":"Background Weather","markdown":"22C Sunny","priority":"normal"})",
            "req-eb-1", 1, true);
        cJSON *eb_pl = cJSON_GetObjectItem(eb_res, "payload");
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(eb_pl, "stage")), "blocked") == 0);
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(eb_pl, "blocked_by")), "ebook_mode") == 0);
        assert(!cJSON_IsTrue(cJSON_GetObjectItem(eb_pl, "displayed")));
        cJSON_Delete(eb_res);

        /* Switch back to Muse mode, open Menu via chord, verify blocking_surface=menu */
        cJSON_Delete(InvokeSyncOrAsync("device.set_mode", R"({"mode":"muse"})", "req-m2", 1, true));
        note4_companion_dispatch_event(NOTE4_EV_MENU_CHORD);
        PumpEpdWorkerCycle();
        assert(note4_companion_is_menu_open());
        cJSON *m_res = InvokeSyncOrAsync(
            "display.card_upsert",
            R"({"card_id":"card-bg-2","title":"Normal Note","markdown":"While in menu","priority":"normal"})",
            "req-mn-1", 1, true);
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(m_res, "payload"), "blocked_by")), "menu_open") == 0);
        cJSON_Delete(m_res);
        note4_companion_dispatch_event(NOTE4_EV_MENU_CHORD); /* close menu */
        PumpEpdWorkerCycle();

        /* Enter Zero-Wake Standby, push explicit Markdown -> wakes and displays cleanly */
        assert(note4_companion_enter_sleep_standby());
        PumpEpdWorkerCycle();
        assert(note4_companion_is_standby());
        cJSON *sb_res = InvokeSyncOrAsync("display.show_markdown", R"({"markdown":"# Wake Card"})", "req-sb-1", 1, true);
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(sb_res, "payload"), "stage")), "displayed") == 0);
        cJSON_Delete(sb_res);
        assert(!note4_companion_is_standby());
    }

    /* =========================================================================
     * SCENARIO 3: Two rapid display requests -> older superseded, newer displayed
     * ========================================================================= */
    std::printf("[3/16] Scenario 3: Rapid display requests -> older transaction superseded, newer displayed...\n");
    {
        const size_t base_async = g_async_replies.size();
        bool a1 = false, a2 = false;
        assert(InvokeSyncOrAsync("display.show_markdown", R"({"title":"First","markdown":"Old body"})", "req-rapid-1", 1, false, &a1) == nullptr && a1);
        /* Issuing second request before worker refreshes immediately supersedes First! */
        assert(InvokeSyncOrAsync("display.show_markdown", R"({"title":"Second","markdown":"New body"})", "req-rapid-2", 1, false, &a2) == nullptr && a2);
        PumpEpdWorkerCycle();
        assert(g_async_replies.size() == base_async + 2);

        cJSON *r1 = cJSON_Parse(g_async_replies[base_async].json_str.c_str());
        cJSON *r2 = cJSON_Parse(g_async_replies[base_async + 1].json_str.c_str());
        cJSON *p1 = cJSON_GetObjectItem(r1, "payload");
        cJSON *p2 = cJSON_GetObjectItem(r2, "payload");
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(p1, "stage")), "superseded") == 0);
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(p2, "stage")), "displayed") == 0);
        const char *tx2_id = cJSON_GetStringValue(cJSON_GetObjectItem(p2, "transaction_id"));
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(p1, "superseded_by")), tx2_id) == 0);

        cJSON *st = InvokeSyncOrAsync("display.get_state", "{}", "req-st-rapid", 1, false);
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(st, "payload"), "title")), "Second") == 0);
        cJSON_Delete(st);
        cJSON_Delete(r1);
        cJSON_Delete(r2);
    }

    /* =========================================================================
     * SCENARIOS 4 & 14: Idempotency + Interrupted ACK + Retry without Redraw
     * ========================================================================= */
    std::printf("[4/16 & 14/16] Scenarios 4 & 14: Interrupted ACK, session drop, command.get_outcome & zero-redraw retry...\n");
    {
        g_fake_ctrl_connected = false; /* Simulate link drop right as device finishes refresh! */
        const uint32_t commits_before = g_epd_refresh_commits;
        cJSON *first = InvokeSyncOrAsync(
            "display.show_markdown",
            R"({"title":"Idempotent Bus","markdown":"Route 6C","command_id":"cmd-idem-42","idempotency_key":"idem-42"})",
            "req-drop-42", 10, true);
        cJSON_Delete(first);
        assert(g_epd_refresh_commits == commits_before + 1);
        /* Simulate noise_control dropping the queued result across session rotation */
        note4_agent_on_result_ack("req-drop-42", false);

        /* Reconnect on new session 11 and query outcome by command_id */
        g_fake_ctrl_connected = true;
        g_fake_session_live = 102;
        cJSON *outc = InvokeSyncOrAsync("command.get_outcome", R"({"command_id":"cmd-idem-42"})", "req-out-42", 11, false);
        cJSON *opl = cJSON_GetObjectItem(outc, "payload");
        assert(cJSON_IsTrue(cJSON_GetObjectItem(opl, "found")));
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(opl, "delivery_state")), "displayed") == 0);
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(opl, "ack_state")), "dropped_stale_session") == 0);
        cJSON_Delete(outc);

        /* Retry with the same idempotency_key -> must NOT redraw e-paper! */
        const uint32_t commits_retry = g_epd_refresh_commits;
        cJSON *retry = InvokeSyncOrAsync(
            "display.show_markdown",
            R"({"title":"Idempotent Bus","markdown":"Route 6C","command_id":"cmd-idem-42-retry","idempotency_key":"idem-42"})",
            "req-retry-42", 11, false);
        cJSON *rpl = cJSON_GetObjectItem(retry, "payload");
        assert(cJSON_IsTrue(cJSON_GetObjectItem(rpl, "deduplicated")));
        assert(cJSON_GetObjectItem(rpl, "retry_hits")->valueint == 1);
        assert(g_epd_refresh_commits == commits_retry); /* ZERO extra refresh! */
        cJSON_Delete(retry);

        /* Side-effect sound.play deduplication & expiry check */
        cJSON *sfx_params = cJSON_Parse(R"({"path":"workspace/chime.mp3","command_id":"sfx-1"})");
        cJSON *early = nullptr;
        assert(!note4_agent_check_side_effect_envelope("sound.play", sfx_params, "req-sfx-1", 11, &early));
        assert(early == nullptr);
        assert(note4_agent_check_side_effect_envelope("sound.play", sfx_params, "req-sfx-2", 11, &early));
        assert(early != nullptr);
        assert(cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetObjectItem(early, "payload"), "deduplicated")));
        cJSON_Delete(early);
        cJSON_Delete(sfx_params);
    }

    /* =========================================================================
     * SCENARIO 5: Rotate through 0 / 90 / 180 / 270 degrees
     * ========================================================================= */
    std::printf("[5/16] Scenario 5: Rotating through 0 / 90 / 180 / 270 degrees (layout, paging, state)...\n");
    {
        const note4_rotation_t rots[4] = {NOTE4_ROT_0, NOTE4_ROT_90, NOTE4_ROT_180, NOTE4_ROT_270};
        const int exp_deg[4] = {0, 90, 180, 270};
        const int exp_w[4] = {400, 300, 400, 300};
        const int exp_h[4] = {300, 400, 300, 400};
        for (int i = 0; i < 4; ++i) {
            note4_companion_set_rotation(rots[i], true);
            PumpEpdWorkerCycle();
            cJSON *st = InvokeSyncOrAsync("display.get_state", "{}", "req-rot", 11, false);
            cJSON *pl = cJSON_GetObjectItem(st, "payload");
            assert(cJSON_GetObjectItem(pl, "orientation_deg")->valueint == exp_deg[i]);
            assert(cJSON_GetObjectItem(pl, "width")->valueint == exp_w[i]);
            assert(cJSON_GetObjectItem(pl, "height")->valueint == exp_h[i]);
            cJSON_Delete(st);
        }
        note4_companion_set_rotation(NOTE4_ROT_0, true);
        PumpEpdWorkerCycle();
    }

    /* =========================================================================
     * SCENARIO 6: Interactive Prompts, Timeout, Reboot Persistence, Poll/Ack & Memo Toggle
     * ========================================================================= */
    std::printf("[6/16] Scenario 6: display.prompt button selection, timeout, reboot recovery, poll/ack & memo checkbox events...\n");
    {
        /* 6a. Show 3-option bilingual prompt, move DOWN once, press OK */
        cJSON *pr = InvokeSyncOrAsync(
            "display.prompt",
            R"({"prompt_id":"prm-tea-1","title":"下午茶選擇 Tea","body":"要飲乜嘢？","options":[{"id":"milk_tea","label":"港式奶茶"},{"id":"lemon_tea","label":"凍檸茶"},{"id":"coffee","label":"齋啡"}],"timeout_s":60})",
            "req-prm-1", 11, true);
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(pr, "payload"), "stage")), "displayed") == 0);
        cJSON_Delete(pr);
        assert(note4_companion_is_prompt_shown());

        note4_companion_dispatch_event(NOTE4_EV_DOWN_STEP); /* index 0 -> 1 (凍檸茶) */
        PumpEpdWorkerCycle();
        note4_companion_dispatch_event(NOTE4_EV_OK_CLICK);  /* confirm! */
        PumpEpdWorkerCycle();
        assert(!note4_companion_is_prompt_shown());

        /* 6b. Show prompt with timeout_s=5, timeout_action="select_default", default_option="later" */
        cJSON_Delete(InvokeSyncOrAsync(
            "display.prompt",
            R"({"prompt_id":"prm-tmo-2","title":"Reminder","options":[{"id":"now","label":"Now"},{"id":"later","label":"15m Later"}],"default_option":"later","timeout_s":5,"timeout_action":"select_default"})",
            "req-prm-2", 11, true));
        assert(note4_companion_is_prompt_shown());
        g_fake_uptime_us += 6'000'000LL; /* advance 6 seconds past timeout */
        PumpEpdWorkerCycle();
        assert(!note4_companion_is_prompt_shown());

        /* 6c. Show prompt and simulate unexpected reboot BEFORE user answers OR Muse polls! */
        cJSON_Delete(InvokeSyncOrAsync(
            "display.prompt",
            R"({"prompt_id":"prm-reboot-3","title":"Before Reboot","options":["Yes","No"],"timeout_s":120})",
            "req-prm-3", 11, true));
        assert(note4_companion_is_prompt_shown());

        /* Simulate cold reboot! */
        note4_host_test_simulate_reboot();

        /* Immediately after reboot, panel_retention MUST be retained_from_before_reboot (not redrawn!) */
        cJSON *boot_st = InvokeSyncOrAsync("display.get_state", "{}", "req-boot-st", 12, false);
        cJSON *bs_pl = cJSON_GetObjectItem(boot_st, "payload");
        assert(cJSON_GetObjectItem(bs_pl, "boot_id")->valueint == 2);
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(bs_pl, "panel_retention")),
                           "retained_from_before_reboot") == 0);
        cJSON_Delete(boot_st);

        /* Poll events TWICE without acking (simulating disconnect mid-poll) -> zero loss or duplication */
        cJSON *poll1 = InvokeSyncOrAsync("device.events.poll", "{}", "req-poll-1", 12, false);
        cJSON *poll2 = InvokeSyncOrAsync("device.events.poll", "{}", "req-poll-2", 12, false);
        cJSON *evs1 = cJSON_GetObjectItem(cJSON_GetObjectItem(poll1, "payload"), "events");
        cJSON *evs2 = cJSON_GetObjectItem(cJSON_GetObjectItem(poll2, "payload"), "events");
        assert(cJSON_GetArraySize(evs1) == 3);
        assert(cJSON_GetArraySize(evs2) == 3);

        cJSON *e0 = cJSON_GetArrayItem(evs2, 0);
        cJSON *e1 = cJSON_GetArrayItem(evs2, 1);
        cJSON *e2 = cJSON_GetArrayItem(evs2, 2);
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(e0, "prompt_id")), "prm-tea-1") == 0);
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(e0, "selected_option_id")), "lemon_tea") == 0);
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(e0, "source")), "button_ok") == 0);
        assert(cJSON_GetObjectItem(e0, "delivery_count")->valueint == 2);

        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(e1, "prompt_id")), "prm-tmo-2") == 0);
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(e1, "selected_option_id")), "later") == 0);
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(e1, "source")), "timeout_default") == 0);

        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(e2, "prompt_id")), "prm-reboot-3") == 0);
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(e2, "source")), "reboot_interrupted") == 0);

        const std::string last_ev_id = cJSON_GetStringValue(cJSON_GetObjectItem(e2, "event_id"));
        cJSON_Delete(poll1);
        cJSON_Delete(poll2);

        /* Acknowledge all 3 events */
        char ack_req[96];
        std::snprintf(ack_req, sizeof(ack_req), R"({"up_to_event_id":"%s"})", last_ev_id.c_str());
        cJSON *ack = InvokeSyncOrAsync("device.events.ack", ack_req, "req-ack-1", 12, false);
        assert(cJSON_GetObjectItem(cJSON_GetObjectItem(ack, "payload"), "acknowledged_count")->valueint == 3);
        assert(cJSON_GetObjectItem(cJSON_GetObjectItem(ack, "payload"), "unacked_remaining")->valueint == 0);
        cJSON_Delete(ack);

        /* 6d. Desk Memo - [ ] checkbox toggle emits memo_checkbox_toggled event! */
        cJSON_Delete(InvokeSyncOrAsync(
            "memo.update",
            R"({"markdown":"# Desk Tasks\n- [ ] 買牛奶 Buy milk\n- [ ] 寄信 Post letter","show":true})",
            "req-memo-up", 12, true));
        PumpEpdWorkerCycle();
        note4_companion_dispatch_event(NOTE4_EV_OK_CLICK); /* Toggle item 0 (- [ ] -> - [x]) */
        PumpEpdWorkerCycle();

        cJSON *mpoll = InvokeSyncOrAsync("device.events.poll", "{}", "req-mpoll", 12, false);
        cJSON *mevs = cJSON_GetObjectItem(cJSON_GetObjectItem(mpoll, "payload"), "events");
        assert(cJSON_GetArraySize(mevs) == 1);
        cJSON *me0 = cJSON_GetArrayItem(mevs, 0);
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(me0, "type")), "memo_checkbox_toggled") == 0);
        assert(cJSON_GetObjectItem(me0, "checkbox_index")->valueint == 0);
        assert(!cJSON_IsTrue(cJSON_GetObjectItem(me0, "old_checked")));
        assert(cJSON_IsTrue(cJSON_GetObjectItem(me0, "new_checked")));
        const std::string mev_id = cJSON_GetStringValue(cJSON_GetObjectItem(me0, "event_id"));
        cJSON_Delete(mpoll);

        char mack_req[96];
        std::snprintf(mack_req, sizeof(mack_req), R"({"event_id":"%s"})", mev_id.c_str());
        cJSON_Delete(InvokeSyncOrAsync("device.events.ack", mack_req, "req-mack", 12, false));
        note4_agent_clear_overlay();
        PumpEpdWorkerCycle();
    }

    /* =========================================================================
     * SCENARIOS 7 & 8: Persistent Card Stack, Ordering, Pin Protection, CRC .bak Recovery & Limits
     * ========================================================================= */
    std::printf("[7/16 & 8/16] Scenarios 7 & 8: Persistent card stack priority/pin/TTL, power-loss .bak CRC recovery & capacity limits...\n");
    {
        cJSON_Delete(InvokeSyncOrAsync("display.card_clear", R"({"include_pinned":true})", "req-clr-0", 12, false));

        /* Create normal, high, pinned, and short-TTL cards */
        cJSON_Delete(InvokeSyncOrAsync("display.card_upsert",
            R"({"card_id":"c-norm","title":"Normal Card","markdown":"Normal","priority":"normal","show_now":true})", "req-c1", 12, true));
        cJSON_Delete(InvokeSyncOrAsync("display.card_upsert",
            R"({"card_id":"c-pin","title":"Pinned Schedule","markdown":"Pinned Timetable","priority":"high","pinned":true,"show_now":true})", "req-c2", 12, true));

        /* Low-priority update MUST NOT replace visible pinned card! */
        cJSON *low_res = InvokeSyncOrAsync("display.card_upsert",
            R"({"card_id":"c-low","title":"Low Trivia","markdown":"Do not hide pinned","priority":"low"})", "req-c3", 12, true);
        cJSON *low_pl = cJSON_GetObjectItem(low_res, "payload");
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(low_pl, "stage")), "blocked") == 0);
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(low_pl, "blocked_by")), "higher_priority_pinned_card") == 0);
        cJSON_Delete(low_res);

        /* Verify pinned card is STILL the visible surface! */
        cJSON *st_pin = InvokeSyncOrAsync("display.get_state", "{}", "req-st-pin", 12, false);
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(st_pin, "payload"), "visible_card_id")), "c-pin") == 0);
        cJSON_Delete(st_pin);

        /* Short-TTL card expires and is garbage-collected into recently_expired */
        cJSON_Delete(InvokeSyncOrAsync("display.card_upsert",
            R"({"card_id":"c-ttl","title":"Short Bus","markdown":"Arriving","priority":"normal","ttl_s":3})", "req-c4", 12, true));
        g_fake_uptime_us += 5'000'000LL;
        /* g_fake_uptime_us += 5s already advanced CurrentEpochNow() +5s past ttl_s=3! */

        /* Update c-pin in place -> must not duplicate, creates .bak on second save */
        cJSON_Delete(InvokeSyncOrAsync("display.card_upsert",
            R"({"card_id":"c-pin","title":"Pinned Schedule v2","markdown":"Updated Timetable","priority":"high","pinned":true,"show_now":true})", "req-c5", 12, true));

        cJSON *cl = InvokeSyncOrAsync("display.card_list", R"({"include_expired":true})", "req-cl-1", 12, false);
        cJSON *clp = cJSON_GetObjectItem(cl, "payload");
        assert(cJSON_GetObjectItem(clp, "active_count")->valueint == 3); /* c-pin, c-norm, c-low */
        cJSON *cards_arr = cJSON_GetObjectItem(clp, "cards");
        /* Deterministic order: c-pin first, then c-norm, then c-low */
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(cards_arr, 0), "card_id")), "c-pin") == 0);
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(cards_arr, 1), "card_id")), "c-norm") == 0);
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(cards_arr, 2), "card_id")), "c-low") == 0);
        assert(cJSON_GetArraySize(cJSON_GetObjectItem(clp, "recently_expired")) >= 1);
        cJSON_Delete(cl);

        /* Simulate power-loss flash corruption of cards_v1.bin and reboot -> .bak CRC recovery! */
        const std::string cards_bin = std::string(NOTE4_FILES_ROOT) + "/state/cards_v1.bin";
        {
            std::fstream f(cards_bin, std::ios::in | std::ios::out | std::ios::binary);
            assert(f.is_open());
            f.seekp(16);
            const char garbage[8] = {'C', 'O', 'R', 'R', 'U', 'P', 'T', '!'};
            f.write(garbage, sizeof(garbage));
        }
        note4_host_test_simulate_reboot();
        PumpEpdWorkerCycle();

        cJSON *diag = InvokeSyncOrAsync("device.diagnostics", "{}", "req-diag-rec", 13, false);
        cJSON *ns = cJSON_GetObjectItem(cJSON_GetObjectItem(diag, "payload"), "note4_stores");
        assert(cJSON_GetObjectItem(ns, "store_recoveries")->valueint >= 1);
        assert(cJSON_GetObjectItem(ns, "cards_active")->valueint == 3);
        cJSON_Delete(diag);

        /* card_clear without include_pinned protects c-pin! */
        cJSON *clr = InvokeSyncOrAsync("display.card_clear", "{}", "req-clr-prot", 13, false);
        assert(cJSON_GetObjectItem(cJSON_GetObjectItem(clr, "payload"), "skipped_pinned_count")->valueint == 1);
        cJSON_Delete(clr);

        /* Fill card store to 24-card capacity and verify clean card_store_full error */
        for (int i = 0; i < 23; ++i) {
            char req[192];
            std::snprintf(req, sizeof(req), R"({"card_id":"fill-%02d","markdown":"Card %d"})", i, i);
            cJSON *r = InvokeSyncOrAsync("display.card_upsert", req, "req-fill", 13, true);
            assert(cJSON_IsTrue(cJSON_GetObjectItem(r, "ok")));
            cJSON_Delete(r);
        }
        cJSON *over = InvokeSyncOrAsync("display.card_upsert", R"({"card_id":"fill-overflow","markdown":"Too many"})", "req-over", 13, false);
        assert(!cJSON_IsTrue(cJSON_GetObjectItem(over, "ok")));
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(over, "payload"), "error_code")),
                           "card_store_full") == 0);
        cJSON_Delete(over);

        cJSON_Delete(InvokeSyncOrAsync("display.card_clear", R"({"include_pinned":true})", "req-clr-all", 13, true));
    }

    /* =========================================================================
     * SCENARIOS 9, 13, 15, 16: 2026-12-27 False-Offline Incident, Expiry & Voice Calls
     * ========================================================================= */
    std::printf("[9,13,15,16/16] Reproducing 2026-12-27 live BLE call + table auto-render vs explicit push + expired command guard...\n");
    {
        g_fake_ble_call_active = true;
        /* Stream spoken/subtitle bus table over live BLE call (the 2026-12-27 hidden path!) */
        note4_companion_on_ble_subs_words(
            77, 0x03, 0,
            "Here is the 6C bus timetable:\n| Route | ETA |\n| --- | --- |\n| 6C | 10:21 |\n| 6C | 10:33 |\n");
        PumpEpdWorkerCycle();

        /* display.get_state MUST distinguish voice_transcript_auto from explicit display.show_markdown! */
        cJSON *st_auto = InvokeSyncOrAsync("display.get_state", "{}", "req-20261227-a", 13, false);
        cJSON *pa = cJSON_GetObjectItem(st_auto, "payload");
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(pa, "source_command")), "voice_transcript_auto") == 0);
        cJSON *pres = cJSON_GetObjectItem(pa, "presence");
        assert(cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetObjectItem(pres, "voice_session"), "ble_live_call_active")));
        assert(cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetObjectItem(pres, "command_session"), "online")));
        assert(!cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetObjectItem(pres, "wifi"), "napping")));
        cJSON_Delete(st_auto);

        /* Now push explicit display.show_markdown mid-call -> succeeds with source_command=display.show_markdown */
        cJSON *push = InvokeSyncOrAsync(
            "display.show_markdown",
            R"({"title":"6C Bus","markdown":"| Route | ETA |\n| --- | --- |\n| 6C | 10:21 |","command_id":"cmd-bus-live"})",
            "req-20261227-b", 13, true);
        assert(cJSON_IsTrue(cJSON_GetObjectItem(push, "ok")));
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(push, "payload"), "source_command")),
                           "display.show_markdown") == 0);
        cJSON_Delete(push);

        /* Scenario 15: Expired store-and-forward card arriving after reconnect -> rejected as command_expired */
        cJSON *exp_res = InvokeSyncOrAsync(
            "display.show_markdown",
            R"({"title":"Stale Bus","markdown":"10:18 departure","command_id":"cmd-stale-99","expires_at":1798500000,"queued":true})",
            "req-stale-99", 13, false);
        assert(!cJSON_IsTrue(cJSON_GetObjectItem(exp_res, "ok")));
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(exp_res, "payload"), "error_code")),
                           "command_expired") == 0);
        cJSON_Delete(exp_res);

        cJSON *exp_out = InvokeSyncOrAsync("command.get_outcome", R"({"command_id":"cmd-stale-99"})", "req-stale-out", 13, false);
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(exp_out, "payload"), "delivery_state")),
                           "expired") == 0);
        cJSON_Delete(exp_out);

        /* Scenario 16: Repeatedly toggle BLE calls while sending display & memo commands */
        for (int cycle = 0; cycle < 6; ++cycle) {
            g_fake_ble_call_active = (cycle % 2 == 0);
            cJSON *d = InvokeSyncOrAsync("device.diagnostics", "{}", "req-vc", 13, false);
            cJSON *vp = cJSON_GetObjectItem(cJSON_GetObjectItem(cJSON_GetObjectItem(d, "payload"), "presence"), "voice_session");
            assert(cJSON_IsTrue(cJSON_GetObjectItem(vp, "ble_live_call_active")) == g_fake_ble_call_active);
            cJSON_Delete(d);
        }
        g_fake_ble_call_active = false;
    }

    /* =========================================================================
     * SCENARIOS 10, 11 & P1.1/P1.3: Quiet Hours, Battery Diagnostics & Unlimited 25 MB Chinese EPUB
     * ========================================================================= */
    std::printf("[10,11/16 & EPUB] Quiet hours policy, battery diagnostics & 25 MB Chinese EPUB streaming compaction + library APIs...\n");
    {
        /* Quiet hours test: set 00:00..23:59 quiet window -> normal card deferred, urgent card displayed! */
        cJSON_Delete(InvokeSyncOrAsync(
            "notification.set_policy",
            R"({"quiet_enabled":true,"quiet_start":"00:00","quiet_end":"23:59","quiet_min_priority":"urgent"})",
            "req-pol-1", 13, false));
        cJSON *q_norm = InvokeSyncOrAsync(
            "display.card_upsert",
            R"({"card_id":"q-norm","title":"Quiet Test","markdown":"Silent store","priority":"normal"})",
            "req-qn", 13, true);
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(q_norm, "payload"), "policy_disposition")),
                           "deferred_quiet_hours") == 0);
        cJSON_Delete(q_norm);

        cJSON *q_urg = InvokeSyncOrAsync(
            "display.card_upsert",
            R"({"card_id":"q-urg","title":"Urgent Alarm","markdown":"Break through quiet hours","priority":"urgent"})",
            "req-qu", 13, true);
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(q_urg, "payload"), "stage")),
                           "displayed") == 0);
        cJSON_Delete(q_urg);
        cJSON_Delete(InvokeSyncOrAsync("notification.set_policy", R"({"quiet_enabled":false})", "req-pol-0", 13, false));
        cJSON_Delete(InvokeSyncOrAsync("display.card_clear", R"({"include_pinned":true})", "req-qclr", 13, true));

        /* Battery low_battery diagnostic check */
        g_fake_filt_mv = 3550;
        g_fake_pct = 10;
        cJSON *bdiag = InvokeSyncOrAsync("device.diagnostics", "{}", "req-bat", 13, false);
        cJSON *bobj = cJSON_GetObjectItem(cJSON_GetObjectItem(bdiag, "payload"), "battery");
        assert(cJSON_IsTrue(cJSON_GetObjectItem(bobj, "low_battery")));
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(bobj, "percentage_status")), "measured") == 0);
        cJSON_Delete(bdiag);
        g_fake_filt_mv = 3960;
        g_fake_pct = 71;

        /* Unlimited EPUB Streaming Compactor: stream a 25 MB EPUB (15 MB OTF font + 10 MB JPEG + bit-3 Chinese XHTML) */
        const std::vector<uint8_t> huge_epub = BuildHugeChineseEpub(15 * 1024 * 1024, 10 * 1024 * 1024);
        assert(huge_epub.size() > 25 * 1024 * 1024);
        const std::string out_epub_path = std::string(NOTE4_BOOKS_EXT_ROOT) + "/hk_bus_walk.epub";
        FILE *fp = std::fopen(out_epub_path.c_str(), "wb");
        assert(fp != nullptr);
        note4::EpubStreamCompactor compactor(fp);
        /* Feed in small 4,096-byte HTTP-style chunks */
        for (size_t ofs = 0; ofs < huge_epub.size(); ofs += 4096) {
            const size_t n = std::min<size_t>(4096, huge_epub.size() - ofs);
            assert(compactor.Feed(huge_epub.data() + ofs, n));
        }
        assert(compactor.Finish());
        std::fclose(fp);

        std::printf("   -> Compacted %.2f MB EPUB -> %llu bytes on disk (kept=%zu, stripped=%zu media/font entries)!\n",
                    static_cast<double>(compactor.BytesReceived()) / (1024.0 * 1024.0),
                    static_cast<unsigned long long>(compactor.BytesWritten()),
                    compactor.KeptEntries(),
                    compactor.StrippedEntries());
        assert(compactor.BytesWritten() < 16384);
        assert(compactor.StrippedEntries() == 2);
        assert(compactor.KeptEntries() == 5);

        /* List, open, read Chinese title & chapter, set progress, add bookmark, reboot & verify persistence! */
        cJSON *blist = InvokeSyncOrAsync("ebook.list", "{}", "req-ebl", 13, false);
        assert(cJSON_GetObjectItem(cJSON_GetObjectItem(blist, "payload"), "count")->valueint >= 1);
        cJSON_Delete(blist);

        cJSON *bopen = InvokeSyncOrAsync("ebook.open", R"({"book_id":"hk_bus_walk.epub"})", "req-ebo", 13, true);
        cJSON *bo_pl = cJSON_GetObjectItem(bopen, "payload");
        assert(std::strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(bo_pl, "format")), "epub") == 0);
        assert(std::strstr(cJSON_GetStringValue(cJSON_GetObjectItem(bo_pl, "title")), "香港巴士路線") != nullptr);
        cJSON_Delete(bopen);

        cJSON *bpage = InvokeSyncOrAsync("ebook.get_current_page", "{}", "req-ebp", 13, false);
        cJSON *bp_pl = cJSON_GetObjectItem(bpage, "payload");
        assert(cJSON_IsTrue(cJSON_GetObjectItem(bp_pl, "book_open")));
        assert(std::strstr(cJSON_GetStringValue(cJSON_GetObjectItem(bp_pl, "page_text")), "深水埗") != nullptr);
        cJSON_Delete(bpage);

        cJSON_Delete(InvokeSyncOrAsync("ebook.bookmarks", R"({"action":"add","label":"Sham Shui Po Stop"})", "req-bm1", 13, false));
        cJSON_Delete(InvokeSyncOrAsync("ebook.set_progress", R"({"chapter":2,"progress_pct":50})", "req-sp1", 13, true));

        /* Simulate reboot and verify reading chapter & bookmark survived! */
        note4_host_test_simulate_reboot();
        cJSON *bprog = InvokeSyncOrAsync("ebook.get_progress", R"({"book_id":"hk_bus_walk.epub"})", "req-gp1", 14, false);
        assert(cJSON_GetObjectItem(cJSON_GetObjectItem(bprog, "payload"), "chapter")->valueint == 2);
        assert(cJSON_GetObjectItem(cJSON_GetObjectItem(bprog, "payload"), "bookmark_count")->valueint == 1);
        cJSON_Delete(bprog);
    }

    /* =========================================================================
     * SCENARIO 12: 300-Iteration Long-Duration Stability Stress Test
     * ========================================================================= */
    std::printf("[12/16] Scenario 12: Running 300-cycle stability stress test (cards, prompts, rotations, sleep/wake, reconnects)...\n");
    {
        cJSON_Delete(InvokeSyncOrAsync("device.set_mode", R"({"mode":"muse"})", "req-st-m", 14, true));
        for (int iter = 0; iter < 300; ++iter) {
            g_fake_uptime_us += 250'000LL;
            char req[256], rid[32];
            std::snprintf(rid, sizeof(rid), "req-stress-%d", iter);
            if (iter % 5 == 0) {
                note4_companion_cycle_rotation(true);
                PumpEpdWorkerCycle();
            } else if (iter % 7 == 0) {
                std::snprintf(req, sizeof(req),
                              R"({"prompt_id":"sp-%d","title":"Stress %d","options":["A","B"],"timeout_s":30})",
                              iter, iter);
                cJSON_Delete(InvokeSyncOrAsync("display.prompt", req, rid, 14 + (iter / 50), true));
                note4_companion_dispatch_event(NOTE4_EV_OK_CLICK);
                PumpEpdWorkerCycle();
                cJSON *pl = InvokeSyncOrAsync("device.events.poll", R"({"limit":32})", "req-spoll", 14, false);
                cJSON *evs = cJSON_GetObjectItem(cJSON_GetObjectItem(pl, "payload"), "events");
                if (cJSON_GetArraySize(evs) > 0) {
                    const char *eid = cJSON_GetStringValue(
                        cJSON_GetObjectItem(cJSON_GetArrayItem(evs, cJSON_GetArraySize(evs) - 1), "event_id"));
                    char areq[96];
                    std::snprintf(areq, sizeof(areq), R"({"up_to_event_id":"%s"})", eid);
                    cJSON_Delete(InvokeSyncOrAsync("device.events.ack", areq, "req-sack", 14, false));
                }
                cJSON_Delete(pl);
            } else {
                std::snprintf(req, sizeof(req),
                              R"({"card_id":"sc-%d","title":"Card %d","markdown":"Update #%d 繁體中文","priority":"normal","show_now":true})",
                              iter % 8, iter, iter);
                cJSON_Delete(InvokeSyncOrAsync("display.card_upsert", req, rid, 14 + (iter / 50), true));
            }
            if (iter % 60 == 59) {
                ++g_fake_session_live;
                (void)note4_companion_enter_sleep_standby();
                PumpEpdWorkerCycle();
                (void)note4_companion_wake_from_standby();
                PumpEpdWorkerCycle();
            }
        }
        cJSON *final_diag = InvokeSyncOrAsync("device.diagnostics", "{}", "req-final-diag", 25, false);
        cJSON *fns = cJSON_GetObjectItem(cJSON_GetObjectItem(final_diag, "payload"), "note4_stores");
        assert(cJSON_GetObjectItem(fns, "store_write_errors")->valueint == 0);
        assert(cJSON_GetObjectItem(fns, "renderer_alloc_failures")->valueint == 0);
        cJSON_Delete(final_diag);
    }

    fs::remove_all(NOTE4_FILES_ROOT);
    fs::remove_all(NOTE4_BOOKS_EXT_ROOT);
    std::printf("\nALL 16 NOTE4 v5 AUTOMATED SCENARIOS + 25 MB EPUB COMPACTOR PASSED!\n");
    return 0;
}
