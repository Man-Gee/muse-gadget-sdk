/*
 * ZecTrix NOTE4 Unified Mode, Proportional Companion UI, Rich Markdown Chat,
 * Context-Aware eBook Reader, Interactive Checklist, Two-Way NFC & Standby Clock
 */
#include "note4_companion.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <string>
#include <sys/stat.h>
#include <sys/time.h>
#include <vector>

#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#ifndef CONFIG_NOTE4_UPLOAD_SERVER_PORT
#define CONFIG_NOTE4_UPLOAD_SERVER_PORT 80
#endif
#ifndef CONFIG_NOTE4_FEATURE_NFC_PORTAL
#define CONFIG_NOTE4_FEATURE_NFC_PORTAL 1
#endif

extern "C" {
#include "muse_audio.h"
#include "esp_app_desc.h"
#include "muse_battery.h"
#include "muse_ble.h"
#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
#include "muse_call.h"
#endif
#include "muse_input.h"
#include "muse_link.h"
#include "muse_menu.h"
#include "muse_settings.h"
#include "muse_spk_dsp.h"
#include "muse_state.h"
#include "muse_ui.h"
#include "muse_wifi.h"
void muse_pixel_set_sleeping(bool sleeping);
void muse_ui_note4_sync_caption_pager(void);
#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
bool muse_subs_band_shown(void);
#endif
void note4_board_notify_epd(void);
void note4_board_request_lvgl_full_refresh(void);
void note4_board_arm_hd_settle(uint32_t delay_ms);
void note4_board_draw_sleeping_muse(note4_canvas_t *c, int dst_x, int dst_y, int scale);
}

#include "note4_epub.h"
#include "note4_http_server.h"
#include "note4_nfc_nt3h.h"
#include "note4_pins.h"
#include "note4_rtc_pcf8563.h"
#include "note4_text_layout.h"
#include "note4_store.h"
#include "note4_companion_bridge.h"

#ifndef CONFIG_NOTE4_PARTIAL_REFRESH_LIMIT
#define CONFIG_NOTE4_PARTIAL_REFRESH_LIMIT 30
#endif

#if CONFIG_NOTE4_UTF8_TRANSLITERATE
#define NOTE4_DO_TRANSLIT true
#else
#define NOTE4_DO_TRANSLIT false
#endif

namespace {

const char *TAG = "note4_comp";
const char *kNvsNamespace = "note4_cfg";
#ifndef NOTE4_FILES_ROOT
#define NOTE4_FILES_ROOT "/files"
#endif
#ifndef NOTE4_BOOKS_EXT_ROOT
#define NOTE4_BOOKS_EXT_ROOT "/books_ext"
#endif

const char *kDefaultBookPath = NOTE4_FILES_ROOT "/book.epub";
const char *kMemoFilePath = NOTE4_FILES_ROOT "/memo.txt";
const char *kChatHistoryPath = NOTE4_FILES_ROOT "/chat_history.log";

constexpr size_t kMaxBookmarks = 12;
constexpr size_t kMaxChatMessages = 32;
constexpr size_t kMaxSingleMsgBytes = 24576;
constexpr size_t kMaxTotalChatBytes = 65536;
constexpr size_t kMaxPersistedChatBytes = 16384;

constexpr int kHeaderRuleY = 31;
constexpr int kBodyTopY = 36;
constexpr int kFooterHeight = 27;

/* Preset UTC timezone offsets in minutes (default +480 = UTC+8 Hong Kong) */
constexpr int16_t kTzPresetsMin[] = {
    -720, -600, -540, -480, -420, -360, -300, -240, -180,
       0,   60,  120,  180,  240,  330,  420,  480,  540,  600,  720
};
constexpr size_t kNumTzPresets = sizeof(kTzPresetsMin) / sizeof(kTzPresetsMin[0]);

constexpr uint8_t kStandbyOptionsMin[] = { 0, 3, 5, 15 };
constexpr size_t kNumStandbyOptions = sizeof(kStandbyOptionsMin) / sizeof(kStandbyOptionsMin[0]);

enum class OverlayView : uint8_t {
    kNone = 0,
    kMainMenu,
    kVolumeAdjust,
    kTocPicker,
    kBookmarks,
    kLibraryPicker,
    kDeskStatusMemo,
    kAgentInfoCard,
    kPrompt,
    kPowerOffConfirm,
    kResetPairingConfirm,
};

enum class MenuPage : uint8_t {
    kRoot = 0,
    kChatBooks,
    kReading,
    kAudio,
    kDisplay,
    kPairing,
};

enum class MenuAction : uint8_t {
    kBackToRoot = 0,
    kSwitchMode,
    kOpenSubChatBooks,
    kOpenSubReading,
    kOpenSubAudio,
    kOpenSubDisplay,
    kOpenSubPairing,
    kToc,
    kBookmarks,
    kLibrary,
    kFontScale,
    kVolumeAdjust,
    kVoiceBoostToggle,
    kMicGainStep,
    kSaveReplyToBooks,
    kClearChatHistory,
    kRotateScreen,
    kHdGray4Toggle,
    kDeskStatusMemo,
    kStandbyTimeout,
    kTimezoneOffset,
    kCleanEink,
    kLiveCallToggle,
    kPhoneBleToggle,
    kWifiToggle,
    kResetPairingAsk,
    kPowerOff,
    kCloseMenu,
};

struct MenuEntry {
    MenuAction action;
    std::string label;
    std::string badge;
    bool badge_filled = false;
};

struct SavedBookProgress {
    uint32_t chapter = 0;
    uint32_t char_offset = 0;
};

struct BookmarkRecord {
    uint16_t chapter = 0;
    uint32_t char_offset = 0;
    char label[26];
};

struct ChatHistoryItem {
    bool is_user = false;
    bool is_final = false;
    bool from_ble_subs = false;
    std::string msg_id;
    std::string text;
};

note4_epd_handle_t s_epd = nullptr;
SemaphoreHandle_t s_lock = nullptr;
esp_timer_handle_t s_minute_timer = nullptr;
note4_rotation_apply_cb_t s_rot_cb = nullptr;
note4_power_off_cb_t s_power_off_cb = nullptr;
bool s_storage_mounted = false;
bool s_ext_storage_mounted = false;
note4::Note4Store s_store;

note4_canvas_t *s_comp_canvas = nullptr;
note4_canvas_t *s_last_muse_canvas = nullptr;

note4_primary_mode_t s_primary_mode = NOTE4_MODE_MUSE;
OverlayView s_overlay = OverlayView::kNone;
note4_rotation_t s_rotation = NOTE4_ROT_0;
int s_font_scale = 1;

bool s_show_user_tx = true;
bool s_show_agent_tx = true;
bool s_auto_tx_when_muted = true;
bool s_muse_transcript_screen = false;
bool s_voice_boost_on = true;
bool s_hd_gray4_text = true;
int16_t s_tz_offset_min = 480; /* Default UTC+8 (Hong Kong) */
uint8_t s_standby_minutes = 3; /* Default 3m unified FACE-style Sleeping Muse Standby */
bool s_standby_active = false;
int s_last_standby_min = -1;
int64_t s_last_user_activity_ms = 0;

/* Deferred worker flags (executed strictly on epd_worker_task's internal SRAM stack) */
bool s_comp_needs_render = false;
bool s_comp_force_full = false;
bool s_pending_prefs_save = false;
bool s_pending_spk_dsp_save = false;
bool s_pending_mic_gain_save = false;
int s_pending_mic_gain_db = 18;
bool s_pending_ble_setup_apply = false;
bool s_pending_ble_setup_target = false;
bool s_pending_wifi_apply = false;
bool s_pending_wifi_target = true;
bool s_pending_reset_pairing = false;
bool s_pending_book_save = false;
bool s_pending_bookmarks_save = false;
bool s_pending_memo_save = false;
bool s_pending_history_save = false;
bool s_pending_open_book = false;
bool s_pending_open_book_reset = false;
bool s_pending_open_if_needed = false;
bool s_pending_reflow_chapter = false;
bool s_pending_scan_library = false;
bool s_pending_hide_lvgl_image = false;

/* Deferred Save-to-Books file write (safe from PSRAM-stack gadget commands) */
bool s_pending_save_note = false;
bool s_pending_save_note_open = false;
std::string s_pending_save_note_path;
std::string s_pending_save_note_body;
uint32_t s_note_seq = 1;
int64_t s_saved_badge_until_ms = 0;

/* Multi-turn Muse conversation history & Rich Markdown pagination */
std::vector<ChatHistoryItem> s_chat_history;
bool s_listening_turn_open = false;
bool s_turn_has_user_entry = false;
bool s_turn_has_agent_entry = false;
bool s_auto_md_shown_this_turn = false;
int64_t s_last_tx_update_ms = 0;
uint16_t s_ble_subs_reply_id = 0;
bool s_ble_subs_have_id = false;
std::string s_ble_subs_accum;

note4::MdDocumentLayout s_chat_md_doc;
size_t s_chat_page_idx = 0;
bool s_chat_doc_dirty = true;
bool s_chat_user_scrolled = false;
int s_chat_doc_width_px = 0;
int s_chat_doc_height_px = 0;
uint32_t s_last_caption_ver = 0;
int s_last_muse_mode = -1;
int s_last_vol_drawn = -1;
bool s_last_spk_drawn = true;
int s_last_bat_drawn = -1;
bool s_last_chg_drawn = false;
int64_t s_last_page_turn_ms = 0;
int64_t s_vol_toast_until_ms = 0;
int64_t s_last_muse_draw_ms = 0;
bool s_muse_dirty = true;

/* Context-Aware eBook Push-to-Talk state */
bool s_ebook_voice_active = false;
int64_t s_ebook_voice_hide_ms = 0;
int64_t s_ebook_audio_allow_until_ms = 0;
std::string s_ebook_voice_reply;

/* Agent `display.show_image` / `display.draw_file` tracking */
volatile bool s_muse_image_active = false;
volatile int64_t s_muse_image_until_ms = 0;

/* Agent `display.show_markdown` / `display.show_text` / Card Stack / Transaction state */
std::string s_info_title;
std::string s_info_raw_md;
note4::MdDocumentLayout s_md_doc;
size_t s_info_page_idx = 0;
std::string s_visible_content_id = "boot-muse";
std::string s_visible_card_id;
std::string s_visible_source_cmd = "boot";
std::string s_visible_canonical_hash;
std::string s_committed_fb_hash;
std::string s_pending_render_tx_id;
int64_t s_visible_updated_at = 0;

/* eBook Reader state */
note4::EpubBook s_book;
std::string s_active_book_path = kDefaultBookPath;
std::string s_book_error;
size_t s_chapter_idx = 0;
size_t s_char_offset = 0;
std::vector<size_t> s_page_offsets;
size_t s_page_idx = 0;
std::vector<BookmarkRecord> s_bookmarks;
std::vector<std::string> s_library_paths;
std::vector<MenuEntry> s_menu_entries;
size_t s_menu_cursor = 0;
size_t s_root_menu_cursor = 0;
MenuPage s_menu_page = MenuPage::kRoot;

/* Desk Sticky Memo & Interactive Checklist state */
std::string s_memo_text;
note4::MdDocumentLayout s_memo_md_doc;
size_t s_memo_cursor = 0;
size_t s_memo_page_idx = 0;
std::string s_memo_banner;
int64_t s_memo_banner_until_ms = 0;
int64_t s_last_nfc_poll_ms = 0;

int s_bat_pct = -1;
int s_bat_mv = 0;
bool s_bat_charging = false;
bool s_bat_full = false;

void ArmCompanionTimerLocked();

int EffectiveSystemSleepSeconds()
{
    return (s_standby_minutes > 0) ? (static_cast<int>(s_standby_minutes) * 60) : 180;
}

void Lock()
{
    if (s_lock) xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
}

void Unlock()
{
    if (s_lock) xSemaphoreGiveRecursive(s_lock);
}

void *AllocCanvasPsram()
{
    void *p = heap_caps_calloc(1, sizeof(note4_canvas_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) {
        p = heap_caps_calloc(1, sizeof(note4_canvas_t), MALLOC_CAP_8BIT);
    }
    return p;
}

void WakeForActiveConversationLocked(const char *why)
{
    muse_pixel_set_sleeping(false);
    if (s_standby_active) {
        s_standby_active = false;
        if (CONFIG_NOTE4_FEATURE_NFC_PORTAL) {
            note4_nfc_set_power(true);
        }
        s_muse_dirty = true;
        if (note4_companion_owns_screen()) {
            s_comp_needs_render = true;
            s_comp_force_full = true;
        } else {
            note4_board_request_lvgl_full_refresh();
        }
    }
    muse_input_wake(why);
    if (!muse_wifi_connected()) {
        muse_wifi_apply();
    }
}

void RequestRenderLocked(bool force_full)
{
    s_comp_needs_render = true;
    if (force_full) {
        s_comp_force_full = true;
    }
    note4_board_notify_epd();
}

void RequestPageTurnRenderLocked(int64_t now_ms)
{
    const bool rapid_skim = (s_last_page_turn_ms > 0) && ((now_ms - s_last_page_turn_ms) < 1200LL);
    s_last_page_turn_ms = now_ms;
    if (!s_hd_gray4_text) {
        RequestRenderLocked(false);
    } else if (rapid_skim) {
        /* Fast 1-bpp partial page flips while rapid-skimming, then 1 crisp HD settle when paused */
        RequestRenderLocked(false);
        note4_board_arm_hd_settle(650);
    } else {
        /* Single calm page turn: render once directly in 4-grayscale HD with zero double-flash */
        RequestRenderLocked(true);
    }
}

bool GetLocalBrokenTime(struct tm *out_tm, bool *out_synced = nullptr)
{
    const time_t now = std::time(nullptr);
    const bool synced = (now >= 1735689600);
    if (out_synced) *out_synced = synced;
    if (!synced) {
        if (out_tm) std::memset(out_tm, 0, sizeof(*out_tm));
        return false;
    }
    const time_t local_ep = now + static_cast<time_t>(s_tz_offset_min) * 60;
    gmtime_r(&local_ep, out_tm);
    return true;
}

void FormatTzBadge(int tz_min, char *out, size_t cap)
{
    const int sign = tz_min < 0 ? -1 : 1;
    const int abs_m = std::abs(tz_min);
    const int hh = abs_m / 60;
    const int mm = abs_m % 60;
    if (mm == 0) {
        std::snprintf(out, cap, "UTC%+d", sign * hh);
    } else {
        std::snprintf(out, cap, "UTC%+d:%02d", sign * hh, mm);
    }
}

const char *WeekdayShort(int wday)
{
    static const char *kDays[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    return (wday >= 0 && wday < 7) ? kDays[wday] : "";
}

const char *MonthShort(int mon)
{
    static const char *kMonths[12] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };
    return (mon >= 0 && mon < 12) ? kMonths[mon] : "";
}

std::string ExtractChecklistMarkdownOnly(const std::string &memo)
{
    if (memo.empty() || note4::CountMarkdownCheckboxes(memo) == 0) {
        return std::string();
    }
    std::string out;
    size_t pos = 0;
    while (pos <= memo.size()) {
        const size_t eol = memo.find('\n', pos);
        const size_t end = (eol == std::string::npos) ? memo.size() : eol;
        std::string line = memo.substr(pos, end - pos);
        size_t ind = 0;
        while (ind < line.size() && (line[ind] == ' ' || line[ind] == '\t')) ++ind;
        if (ind + 6 <= line.size() &&
            (line[ind] == '-' || line[ind] == '*' || line[ind] == '+') &&
            line[ind + 1] == ' ' &&
            line[ind + 2] == '[' &&
            (line[ind + 3] == ' ' || line[ind + 3] == 'x' || line[ind + 3] == 'X') &&
            line[ind + 4] == ']' &&
            line[ind + 5] == ' ') {
            if (!out.empty()) out.push_back('\n');
            out.append(line);
        }
        if (eol == std::string::npos) break;
        pos = eol + 1;
    }
    return out;
}

std::string StripInjectedEbookContextPrefix(const char *utf8)
{
    if (!utf8) return std::string();
    static const char kTag[] = "[eBook Context:";
    if (std::strncmp(utf8, kTag, sizeof(kTag) - 1) == 0) {
        const char *end = std::strstr(utf8, "]\n");
        if (end) {
            end += 2;
            while (*end == '\n' || *end == ' ') ++end;
            return std::string(end);
        }
    }
    return std::string(utf8);
}

std::string SanitizeSlug(const char *title)
{
    std::string slug;
    if (title) {
        for (size_t i = 0; title[i] != '\0' && slug.size() < 28; ++i) {
            const unsigned char c = static_cast<unsigned char>(title[i]);
            if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
                slug.push_back(static_cast<char>(c));
            } else if (c >= 'A' && c <= 'Z') {
                slug.push_back(static_cast<char>(c - 'A' + 'a'));
            } else if ((c == ' ' || c == '-' || c == '_') &&
                       !slug.empty() && slug.back() != '-') {
                slug.push_back('-');
            }
        }
    }
    while (!slug.empty() && slug.back() == '-') slug.pop_back();
    if (slug.empty()) slug = "muse-note";
    return slug;
}

void TrimChatHistoryLocked(bool allow_drop_oldest = true)
{
    if (!s_chat_history.empty() && s_chat_history.back().text.size() > kMaxSingleMsgBytes) {
        size_t cut = kMaxSingleMsgBytes;
        const std::string &t = s_chat_history.back().text;
        while (cut > 0 && (static_cast<unsigned char>(t[cut]) & 0xC0U) == 0x80U) {
            --cut;
        }
        s_chat_history.back().text.resize(cut);
    }

    if (!allow_drop_oldest) {
        return;
    }

    size_t total_bytes = 0;
    for (const auto &it : s_chat_history) {
        total_bytes += it.text.size();
    }

    while (s_chat_history.size() > kMaxChatMessages ||
           (s_chat_history.size() > 2 && total_bytes > kMaxTotalChatBytes)) {
        total_bytes -= s_chat_history.front().text.size();
        s_chat_history.erase(s_chat_history.begin());
        if (!s_chat_history.empty() && !s_chat_history.front().is_user && s_chat_history.size() > 1) {
            total_bytes -= s_chat_history.front().text.size();
            s_chat_history.erase(s_chat_history.begin());
        }
    }
}

void SaveChatHistoryToDiskNow()
{
    if (note4_companion_ensure_storage() != ESP_OK) return;
    if (s_chat_history.empty()) {
        std::remove(kChatHistoryPath);
        return;
    }

    size_t bytes = 0;
    size_t start_idx = s_chat_history.size();
    while (start_idx > 0) {
        const auto &item = s_chat_history[start_idx - 1];
        if (item.text.empty()) {
            --start_idx;
            continue;
        }
        if (bytes + item.text.size() + 24 > kMaxPersistedChatBytes &&
            start_idx < s_chat_history.size()) {
            break;
        }
        bytes += item.text.size() + 24;
        --start_idx;
    }

    FILE *fp = std::fopen(kChatHistoryPath, "wb");
    if (!fp) return;
    std::fprintf(fp, "N4CH1\n");
    for (size_t i = start_idx; i < s_chat_history.size(); ++i) {
        const auto &item = s_chat_history[i];
        if (item.text.empty()) continue;
        std::fprintf(fp, "%c %u\n",
                     item.is_user ? 'U' : 'A',
                     static_cast<unsigned>(item.text.size()));
        std::fwrite(item.text.data(), 1, item.text.size(), fp);
        std::fputc('\n', fp);
    }
    std::fclose(fp);
}

void LoadChatHistoryFromDisk()
{
    struct stat sb;
    if (stat(kChatHistoryPath, &sb) != 0 || sb.st_size <= 6 ||
        sb.st_size > static_cast<off_t>(kMaxPersistedChatBytes + 1024)) {
        return;
    }
    FILE *fp = std::fopen(kChatHistoryPath, "rb");
    if (!fp) return;
    std::string raw(static_cast<size_t>(sb.st_size), '\0');
    const size_t got = std::fread(&raw[0], 1, raw.size(), fp);
    std::fclose(fp);
    raw.resize(got);

    if (raw.compare(0, 6, "N4CH1\n") != 0) {
        return;
    }
    size_t pos = 6;
    s_chat_history.clear();
    while (pos + 4 <= raw.size()) {
        const char role = raw[pos];
        if ((role != 'U' && role != 'A') || raw[pos + 1] != ' ') break;
        const size_t nl = raw.find('\n', pos + 2);
        if (nl == std::string::npos) break;
        const unsigned long len = std::strtoul(raw.c_str() + pos + 2, nullptr, 10);
        const size_t body_start = nl + 1;
        if (len == 0 || body_start + len > raw.size()) break;

        ChatHistoryItem item;
        item.is_user = (role == 'U');
        item.is_final = true;
        item.from_ble_subs = false;
        item.text.assign(raw, body_start, static_cast<size_t>(len));
        s_chat_history.push_back(std::move(item));

        pos = body_start + static_cast<size_t>(len);
        if (pos < raw.size() && raw[pos] == '\n') {
            ++pos;
        }
    }
    TrimChatHistoryLocked();
    s_chat_doc_dirty = true;
    s_chat_user_scrolled = false;
}

void SaveCorePrefsToNvsNow()
{
    nvs_handle_t h;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "rot", static_cast<uint8_t>(s_rotation));
    nvs_set_u8(h, "fscale", static_cast<uint8_t>(s_font_scale));
    nvs_set_u8(h, "utx", s_show_user_tx ? 1 : 0);
    nvs_set_u8(h, "atx", s_show_agent_tx ? 1 : 0);
    nvs_set_u8(h, "mtx", s_auto_tx_when_muted ? 1 : 0);
    nvs_set_u8(h, "mlay", s_muse_transcript_screen ? 1 : 0);
    nvs_set_u8(h, "stby3", s_standby_minutes);
    nvs_set_u8(h, "hd4g", s_hd_gray4_text ? 1 : 0);
    nvs_set_i16(h, "tz_min", s_tz_offset_min);
    nvs_set_str(h, "book", s_active_book_path.c_str());
    nvs_set_u32(h, "chap", static_cast<uint32_t>(s_chapter_idx));
    nvs_set_u32(h, "ofs", static_cast<uint32_t>(s_char_offset));
    nvs_commit(h);
    nvs_close(h);

    const int want_sleep_s = EffectiveSystemSleepSeconds();
    if (muse_settings_sleep_s() != want_sleep_s) {
        muse_settings_set_sleep_s(want_sleep_s);
    }
}

void EnsureNote4SpeakerDspTuning()
{
    bool has_saved = false;
    nvs_handle_t h;
    if (nvs_open("muse_spk", NVS_READONLY, &h) == ESP_OK) {
        size_t len = 0;
        if (nvs_get_blob(h, "dsp", nullptr, &len) == ESP_OK && len == MUSE_SPK_DSP_BLOB_LEN) {
            has_saved = true;
        }
        nvs_close(h);
    }
    if (!has_saved) {
        /* Tuned for ZecTrix NOTE4's compact front speaker chamber:
         * 320 Hz 4th-order Butterworth HPF removes sub-resonance mud while keeping
         * warm vocal fundamentals; -28 dBFS 3.5:1 compressor + 14 dB makeup + -1 dBFS limiter. */
        muse_spk_dsp_cfg_t cfg;
        muse_spk_dsp_defaults(&cfg);
        cfg.hpf_hz = 320.0f;
        cfg.thr_db = -28.0f;
        cfg.ratio = 3.5f;
        cfg.makeup_db = 14.0f;
        cfg.ceil_db = -1.0f;
        muse_spk_dsp_set(&cfg);
        muse_spk_dsp_enable(true);
    }
    bool dsp_on = true;
    muse_spk_dsp_config(nullptr, &dsp_on, nullptr);
    s_voice_boost_on = dsp_on;
}

void SaveBookProgressToNvsNow()
{
    SaveCorePrefsToNvsNow();
    if (!s_book.IsOpen()) return;

    nvs_handle_t h;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &h) != ESP_OK) return;
    char key[16];
    std::snprintf(key, sizeof(key), "p_%08X", static_cast<unsigned>(s_book.BookHashId()));
    SavedBookProgress rec;
    rec.chapter = static_cast<uint32_t>(s_chapter_idx);
    rec.char_offset = static_cast<uint32_t>(s_char_offset);
    nvs_set_blob(h, key, &rec, sizeof(rec));
    nvs_commit(h);
    nvs_close(h);
}

bool LoadBookProgressFromNvs(uint32_t hash_id, size_t *out_ch, size_t *out_ofs)
{
    nvs_handle_t h;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &h) != ESP_OK) return false;
    char key[16];
    std::snprintf(key, sizeof(key), "p_%08X", static_cast<unsigned>(hash_id));
    SavedBookProgress rec;
    size_t len = sizeof(rec);
    const esp_err_t err = nvs_get_blob(h, key, &rec, &len);
    nvs_close(h);
    if (err == ESP_OK && len == sizeof(rec)) {
        *out_ch = rec.chapter;
        *out_ofs = rec.char_offset;
        return true;
    }
    return false;
}

void LoadBookmarksFromNvs(uint32_t hash_id)
{
    s_bookmarks.clear();
#if CONFIG_NOTE4_FEATURE_BOOKMARKS
    nvs_handle_t h;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &h) != ESP_OK) return;
    char key[16];
    std::snprintf(key, sizeof(key), "b_%08X", static_cast<unsigned>(hash_id));
    size_t blob_sz = 0;
    if (nvs_get_blob(h, key, nullptr, &blob_sz) == ESP_OK &&
        blob_sz > 0 && (blob_sz % sizeof(BookmarkRecord)) == 0 &&
        blob_sz <= kMaxBookmarks * sizeof(BookmarkRecord)) {
        s_bookmarks.resize(blob_sz / sizeof(BookmarkRecord));
        nvs_get_blob(h, key, s_bookmarks.data(), &blob_sz);
    }
    nvs_close(h);
#else
    (void)hash_id;
#endif
}

void SaveBookmarksToNvsNow(uint32_t hash_id)
{
#if CONFIG_NOTE4_FEATURE_BOOKMARKS
    nvs_handle_t h;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &h) != ESP_OK) return;
    char key[16];
    std::snprintf(key, sizeof(key), "b_%08X", static_cast<unsigned>(hash_id));
    if (s_bookmarks.empty()) {
        nvs_erase_key(h, key);
    } else {
        nvs_set_blob(h, key, s_bookmarks.data(),
                     s_bookmarks.size() * sizeof(BookmarkRecord));
    }
    nvs_commit(h);
    nvs_close(h);
#else
    (void)hash_id;
#endif
}

void SaveMemoToDiskNow()
{
    if (note4_companion_ensure_storage() != ESP_OK) return;
    FILE *fp = std::fopen(kMemoFilePath, "wb");
    if (fp) {
        std::fwrite(s_memo_text.data(), 1, s_memo_text.size(), fp);
        std::fclose(fp);
    }
}

void LoadMemoFromDisk()
{
    struct stat sb;
    if (stat(kMemoFilePath, &sb) != 0 || sb.st_size <= 0 || sb.st_size > 16384) {
        return;
    }
    FILE *fp = std::fopen(kMemoFilePath, "rb");
    if (!fp) return;
    std::string raw(static_cast<size_t>(sb.st_size), '\0');
    const size_t got = std::fread(&raw[0], 1, raw.size(), fp);
    std::fclose(fp);
    std::string norm = note4::NormalizeMarkdownPreservingSyntax(raw.data(), got, NOTE4_DO_TRANSLIT);
    if (norm.find("Tap phone to NFC or open Web Portal") != std::string::npos &&
        norm.find("Ask Muse to push Markdown checklists") != std::string::npos) {
        s_memo_text.clear();
        std::remove(kMemoFilePath);
        return;
    }
    s_memo_text = std::move(norm);
}

void ScanLibraryFiles()
{
    s_library_paths.clear();
    struct stat sb;
    if (stat(kDefaultBookPath, &sb) == 0 && sb.st_size > 0) {
        s_library_paths.emplace_back(kDefaultBookPath);
    }

    auto scan_one_dir = [&](const char *dpath) {
        DIR *dir = opendir(dpath);
        if (!dir) return;
        struct dirent *ent = nullptr;
        while ((ent = readdir(dir)) != nullptr) {
            if (ent->d_name[0] == '.') continue;
            std::string name(ent->d_name);
            if (name.size() > 4 && name.substr(name.size() - 4) == ".tmp") continue;
            if (name.size() > 5 && name.substr(name.size() - 5) == ".part") continue;
            s_library_paths.push_back(std::string(dpath) + "/" + name);
        }
        closedir(dir);
    };
    scan_one_dir(NOTE4_FILES_ROOT "/books");
    if (s_ext_storage_mounted) {
        scan_one_dir(NOTE4_BOOKS_EXT_ROOT);
    }
    std::sort(s_library_paths.begin(), s_library_paths.end());
}

note4::PageMetrics CurrentReaderMetrics()
{
    note4::PageMetrics m;
    note4_canvas_set_rotation(s_comp_canvas, s_rotation);
    const int cw = note4_canvas_width(s_comp_canvas);
    const int ch = note4_canvas_height(s_comp_canvas);
    m.font_scale = s_font_scale;
    m.max_width_px = cw - NOTE4_SAFE_PAD_X * 2;
    const int usable_h = ch - kBodyTopY - kFooterHeight - 4;
    m.max_lines = std::max(1, usable_h / note4_font_line_height(s_font_scale));
    return m;
}

void CurrentFullScreenMdArea(int *out_w, int *out_h)
{
    note4_canvas_set_rotation(s_comp_canvas, s_rotation);
    const int cw = note4_canvas_width(s_comp_canvas);
    const int ch = note4_canvas_height(s_comp_canvas);
    *out_w = cw - NOTE4_SAFE_PAD_X * 2;
    *out_h = ch - NOTE4_SAFE_PAD_Y - 24;
}

void ReflowInfoCard()
{
    int md_w = 376;
    int md_h = 268;
    CurrentFullScreenMdArea(&md_w, &md_h);
    note4::LayoutRichMarkdown(s_info_raw_md.data(), s_info_raw_md.size(),
                              md_w, md_h, &s_md_doc);
    if (s_info_page_idx >= s_md_doc.pages.size()) {
        s_info_page_idx = s_md_doc.pages.empty() ? 0 : (s_md_doc.pages.size() - 1);
    }
}

void ReflowCurrentChapter()
{
    s_page_offsets.clear();
    if (!s_book.IsOpen() || s_book.ChapterCount() == 0) {
        s_page_offsets.push_back(0);
        s_page_idx = 0;
        return;
    }
    if (s_chapter_idx >= s_book.ChapterCount()) {
        s_chapter_idx = 0;
    }
    std::string err;
    if (!s_book.LoadChapterText(s_chapter_idx, NOTE4_DO_TRANSLIT, &err)) {
        s_book_error = err;
        s_page_offsets.push_back(0);
        s_page_idx = 0;
        return;
    }
    const note4::PageMetrics m = CurrentReaderMetrics();
    note4::PaginateChapter(s_book.CachedChapterText(), m, &s_page_offsets);
    s_page_idx = note4::FindPageForOffset(s_page_offsets, s_char_offset);
    if (s_page_idx < s_page_offsets.size()) {
        s_char_offset = s_page_offsets[s_page_idx];
    }
}

bool OpenActiveBookNow(bool reset_to_start)
{
    s_book.Close();
    s_book_error.clear();

    struct stat sb;
    if (stat(s_active_book_path.c_str(), &sb) != 0 || sb.st_size <= 0) {
        ScanLibraryFiles();
        if (!s_library_paths.empty()) {
            s_active_book_path = s_library_paths[0];
        } else {
            return false;
        }
    }

    if (!s_book.Open(s_active_book_path.c_str(), &s_book_error)) {
        return false;
    }

    LoadBookmarksFromNvs(s_book.BookHashId());
    if (reset_to_start) {
        s_chapter_idx = 0;
        s_char_offset = 0;
    } else {
        size_t saved_ch = 0, saved_ofs = 0;
        if (LoadBookProgressFromNvs(s_book.BookHashId(), &saved_ch, &saved_ofs)) {
            s_chapter_idx = saved_ch < s_book.ChapterCount() ? saved_ch : 0;
            s_char_offset = saved_ofs;
        } else {
            s_chapter_idx = 0;
            s_char_offset = 0;
        }
    }
    ReflowCurrentChapter();
    SaveBookProgressToNvsNow();
    return true;
}

bool IsSpeakerEffectivelyMuted()
{
    return !muse_settings_speaker_on() || (muse_settings_volume() <= 0);
}

bool IsEffectiveAgentTranscriptOn()
{
    if (s_show_agent_tx) return true;
    if (s_auto_tx_when_muted && IsSpeakerEffectivelyMuted()) return true;
    return false;
}

bool MusePairedReady()
{
    const muse_link_state_t st = muse_link_state();
    if (st == MUSE_LINK_PAIRING || st == MUSE_LINK_CONFIRM) {
        return false;
    }
    return muse_link_token_stored() ||
           muse_link_vm_linked() ||
           (muse_settings_device_token_len() > 0);
}



bool CheckMuseImageShown(bool *out_just_expired = nullptr)
{
    if (out_just_expired) *out_just_expired = false;
    if (!s_muse_image_active) return false;
    const int64_t until = s_muse_image_until_ms;
    if (until > 0 && (esp_timer_get_time() / 1000LL) >= until) {
        s_muse_image_active = false;
        s_muse_image_until_ms = 0;
        s_muse_dirty = true;
        if (out_just_expired) *out_just_expired = true;
        return false;
    }
    return true;
}

void SyncMuseCaptionPageSize()
{
    if (!s_comp_canvas) return;
    note4_canvas_set_rotation(s_comp_canvas, s_rotation);
    const int cw = note4_canvas_width(s_comp_canvas);
    const int ch = note4_canvas_height(s_comp_canvas);
    if (s_muse_transcript_screen) {
        const int latin_cols = std::max(28, (cw - NOTE4_SAFE_PAD_X * 2) / 8);
        const int cjk_cols = std::max(14, (cw - NOTE4_SAFE_PAD_X * 2) / 16);
        const int lines = std::max(4, (ch - 64) / 20);
        muse_state_set_page(latin_cols, lines);
        muse_state_set_latin_page(latin_cols, lines);
        muse_state_set_cjk_page(cjk_cols, lines);
    } else {
        muse_ui_note4_sync_caption_pager();
    }
}

size_t PrevUtf8Boundary(const std::string &s, size_t pos)
{
    if (pos >= s.size()) return s.size();
    while (pos > 0 && (static_cast<unsigned char>(s[pos]) & 0xC0U) == 0x80U) {
        --pos;
    }
    return pos;
}

size_t NextUtf8CharEnd(const std::string &s, size_t pos)
{
    if (pos >= s.size()) return s.size();
    ++pos;
    while (pos < s.size() && (static_cast<unsigned char>(s[pos]) & 0xC0U) == 0x80U) {
        ++pos;
    }
    return pos;
}

std::string CleanFaceCaptionPlainText(const std::string &raw_md, const char *prefix = nullptr)
{
    std::string out = note4::FormatStructuredMarkdown(raw_md.data(), raw_md.size(), NOTE4_DO_TRANSLIT);
    /* Collapse excessive blank lines into single spaces/newlines for compact 3/5-line FACE card */
    std::string compact;
    compact.reserve(out.size() + (prefix ? std::strlen(prefix) : 0));
    if (prefix && prefix[0] != '\0') {
        compact.append(prefix);
    }
    bool last_space = false;
    int nl_streak = 0;
    for (char ch : out) {
        if (ch == '\r') continue;
        if (ch == '\n') {
            if (nl_streak == 0 && !compact.empty() && compact.back() != '\n') {
                compact.push_back('\n');
            }
            ++nl_streak;
            last_space = true;
        } else if (ch == ' ' || ch == '\t') {
            if (!last_space && !compact.empty()) {
                compact.push_back(' ');
                last_space = true;
            }
        } else {
            compact.push_back(ch);
            last_space = false;
            nl_streak = 0;
        }
    }
    while (!compact.empty() && (compact.back() == ' ' || compact.back() == '\n')) {
        compact.pop_back();
    }
    return compact;
}

std::string WrapFaceCaptionTailLocked(const std::string &text, int max_width_px, int max_lines)
{
    if (text.empty() || max_lines <= 0) return std::string();
    const int width_limit = std::max(120, max_width_px);

    /* Bound input to the trailing ~900 bytes on a clean UTF-8 boundary for O(1) speed */
    size_t start_ofs = 0;
    if (text.size() > 900) {
        start_ofs = PrevUtf8Boundary(text, text.size() - 900);
        const size_t sp = text.find(' ', start_ofs);
        if (sp != std::string::npos && sp - start_ofs < 48) {
            start_ofs = sp + 1;
        }
    }

    std::vector<std::string> lines;
    std::string cur;
    auto measure_w = [](const std::string &s) -> int {
        return note4_font_role_text_width(NOTE4_FONT_UI_BODY, s.c_str(), false);
    };

    size_t i = start_ofs;
    while (i < text.size()) {
        if (text[i] == '\n') {
            if (!cur.empty()) {
                lines.push_back(std::move(cur));
                cur.clear();
            }
            ++i;
            continue;
        }
        while (i < text.size() && text[i] == ' ') ++i;
        if (i >= text.size() || text[i] == '\n') continue;

        /* Extract next word or single CJK glyph */
        size_t w_end = i;
        const unsigned char lead = static_cast<unsigned char>(text[i]);
        if (lead >= 0xE0U) {
            w_end = NextUtf8CharEnd(text, i);
        } else {
            while (w_end < text.size() && text[w_end] != ' ' && text[w_end] != '\n') {
                const unsigned char b = static_cast<unsigned char>(text[w_end]);
                if (b >= 0xE0U && w_end > i) break;
                w_end = NextUtf8CharEnd(text, w_end);
            }
        }
        std::string token = text.substr(i, w_end - i);
        const bool need_space = !cur.empty() &&
                                static_cast<unsigned char>(cur.back()) < 0x80U &&
                                lead < 0xE0U;
        std::string cand = cur;
        if (need_space) cand.push_back(' ');
        cand.append(token);

        if (cur.empty() && measure_w(token) > width_limit) {
            /* Hard-split an overlong token (e.g. URL) by UTF-8 characters */
            size_t p = 0;
            while (p < token.size()) {
                const size_t nend = NextUtf8CharEnd(token, p);
                std::string g = token.substr(p, nend - p);
                if (!cur.empty() && measure_w(cur + g) > width_limit) {
                    lines.push_back(std::move(cur));
                    cur.clear();
                }
                cur.append(g);
                p = nend;
            }
        } else if (!cur.empty() && measure_w(cand) > width_limit) {
            lines.push_back(std::move(cur));
            cur = std::move(token);
        } else {
            cur = std::move(cand);
        }
        i = w_end;
    }
    if (!cur.empty()) {
        lines.push_back(std::move(cur));
    }
    if (lines.empty()) return std::string();

    const size_t keep = static_cast<size_t>(max_lines);
    const size_t first = (lines.size() > keep) ? (lines.size() - keep) : 0;
    std::string joined;
    for (size_t k = first; k < lines.size(); ++k) {
        if (k > first) joined.push_back('\n');
        joined.append(lines[k]);
    }
    return joined;
}

bool LooksLikeRichMarkdownDocument(const std::string &md)
{
    if (md.size() < 28) return false;
    bool at_line_start = true;
    int heading_lines = 0;
    int fence_lines = 0;
    int pipe_lines = 0;
    int checklist_lines = 0;
    int list_or_quote_lines = 0;
    int bold_pairs = 0;
    int newline_count = 0;

    for (size_t i = 0; i < md.size();) {
        if (md[i] == '\n') {
            ++newline_count;
            at_line_start = true;
            ++i;
            continue;
        }
        if (at_line_start) {
            size_t p = i;
            while (p < md.size() && (md[p] == ' ' || md[p] == '\t')) ++p;
            if (p < md.size()) {
                if (md.compare(p, 3, "```") == 0) {
                    ++fence_lines;
                } else if (md[p] == '#') {
                    size_t h = p;
                    while (h < md.size() && md[h] == '#') ++h;
                    if (h > p && h - p <= 4 && h < md.size() && md[h] == ' ') {
                        ++heading_lines;
                    }
                } else if ((md[p] == '-' || md[p] == '*' || md[p] == '+') &&
                           p + 1 < md.size() && md[p + 1] == ' ') {
                    if (p + 5 <= md.size() && md[p + 2] == '[' &&
                        (md[p + 3] == ' ' || md[p + 3] == 'x' || md[p + 3] == 'X') &&
                        md[p + 4] == ']') {
                        ++checklist_lines;
                    } else {
                        ++list_or_quote_lines;
                    }
                } else if (md[p] == '>' && p + 1 < md.size() && md[p + 1] == ' ') {
                    ++list_or_quote_lines;
                } else if (md[p] >= '1' && md[p] <= '9') {
                    size_t d = p;
                    while (d < md.size() && md[d] >= '0' && md[d] <= '9') ++d;
                    if (d + 1 < md.size() && (md[d] == '.' || md[d] == ')') && md[d + 1] == ' ') {
                        ++list_or_quote_lines;
                    }
                } else if (md[p] == '|') {
                    const size_t eol = md.find('\n', p);
                    const size_t next_pipe = md.find('|', p + 1);
                    if (next_pipe != std::string::npos && (eol == std::string::npos || next_pipe < eol)) {
                        ++pipe_lines;
                    }
                }
            }
            at_line_start = false;
        }
        if (i + 1 < md.size() && md[i] == '*' && md[i + 1] == '*') {
            ++bold_pairs;
            i += 2;
            continue;
        }
        ++i;
    }

    if (heading_lines >= 1 || fence_lines >= 1 || checklist_lines >= 1 || pipe_lines >= 2) {
        return true;
    }
    if (list_or_quote_lines >= 3) {
        return true;
    }
    if (list_or_quote_lines >= 2 && md.size() >= 120) {
        return true;
    }
    if (bold_pairs >= 4 && newline_count >= 3 && md.size() >= 220) {
        return true;
    }
    return false;
}

#ifdef NOTE4_HOST_TEST
static int64_t s_host_epoch_anchor = 1798509600LL;
static int64_t s_host_uptime_anchor_us = 0;
#endif

int64_t CurrentEpochNow()
{
#ifdef NOTE4_HOST_TEST
    return s_host_epoch_anchor + (esp_timer_get_time() - s_host_uptime_anchor_us) / 1000000LL;
#else
    const time_t t = std::time(nullptr);
    return (t >= 1735689600) ? static_cast<int64_t>(t) : 0;
#endif
}

std::string ExtractNthCheckboxLineText(const std::string &memo, size_t target_idx, bool *out_checked)
{
    size_t cur_cb = 0;
    size_t pos = 0;
    while (pos <= memo.size()) {
        const size_t eol = memo.find('\n', pos);
        const size_t end = (eol == std::string::npos) ? memo.size() : eol;
        std::string line = memo.substr(pos, end - pos);
        size_t ind = 0;
        while (ind < line.size() && (line[ind] == ' ' || line[ind] == '\t')) ++ind;
        if (ind + 6 <= line.size() &&
            (line[ind] == '-' || line[ind] == '*' || line[ind] == '+') &&
            line[ind + 1] == ' ' &&
            line[ind + 2] == '[' &&
            (line[ind + 3] == ' ' || line[ind + 3] == 'x' || line[ind + 3] == 'X') &&
            line[ind + 4] == ']') {
            if (cur_cb == target_idx) {
                if (out_checked) *out_checked = (line[ind + 3] == 'x' || line[ind + 3] == 'X');
                return line.substr(ind + 5);
            }
            ++cur_cb;
        }
        if (eol == std::string::npos) break;
        pos = eol + 1;
    }
    if (out_checked) *out_checked = false;
    return std::string();
}

void ShowRichMarkdownOverlayExLocked(const char *title,
                                     const char *markdown_utf8,
                                     bool save_memo,
                                     const char *content_id,
                                     const char *card_id_or_empty,
                                     const char *source_cmd,
                                     const char *tx_id)
{
    if (!markdown_utf8 || markdown_utf8[0] == '\0') return;
    s_standby_active = false;
    s_last_user_activity_ms = esp_timer_get_time() / 1000LL;
    if (CONFIG_NOTE4_FEATURE_NFC_PORTAL) note4_nfc_set_power(true);

    s_muse_image_active = false;
    s_muse_image_until_ms = 0;
    s_pending_hide_lvgl_image = true;

    s_info_title = (title && title[0]) ? std::string(title) : std::string();
    std::string combined;
    const char *lead = markdown_utf8;
    while (*lead == ' ' || *lead == '\n' || *lead == '\r' || *lead == '\t') ++lead;
    if (!s_info_title.empty() && *lead != '#') {
        combined.append("# ");
        combined.append(s_info_title);
        combined.append("\n\n");
    }
    std::string norm_md = note4::NormalizeMarkdownPreservingSyntax(
        markdown_utf8, std::strlen(markdown_utf8), NOTE4_DO_TRANSLIT);
    if (norm_md.empty()) norm_md = markdown_utf8;
    combined.append(norm_md);
    s_info_raw_md = std::move(combined);
    s_info_page_idx = 0;
    ReflowInfoCard();

    if (save_memo) {
        s_memo_text = note4::NormalizeMarkdownPreservingSyntax(
            markdown_utf8, std::strlen(markdown_utf8), NOTE4_DO_TRANSLIT);
        s_pending_memo_save = true;
    }

    char chash[17];
    uint64_t ch = note4::Hash64Fnv1a(s_info_title.data(), s_info_title.size());
    ch = note4::Hash64Fnv1a(markdown_utf8, std::strlen(markdown_utf8), ch);
    note4::FormatHash64Hex(ch, chash);
    s_visible_canonical_hash = chash;
    s_visible_content_id = (content_id && content_id[0]) ? content_id : s_store.NextGeneratedId("eph");
    s_visible_card_id = (card_id_or_empty && card_id_or_empty[0]) ? card_id_or_empty : "";
    s_visible_source_cmd = (source_cmd && source_cmd[0]) ? source_cmd : "display.show_markdown";
    s_visible_updated_at = CurrentEpochNow();
    if (tx_id && tx_id[0]) {
        s_pending_render_tx_id = tx_id;
    }

    s_primary_mode = NOTE4_MODE_MUSE;
    s_overlay = OverlayView::kAgentInfoCard;
    s_auto_md_shown_this_turn = true;
    ArmCompanionTimerLocked();
    RequestRenderLocked(true);
}

void ShowRichMarkdownOverlayLocked(const char *title,
                                   const char *markdown_utf8,
                                   bool save_memo)
{
    ShowRichMarkdownOverlayExLocked(title, markdown_utf8, save_memo, nullptr, nullptr, "display.show_markdown", nullptr);
}

void MaybeAutoShowRichMarkdownLocked(const std::string &md_text)
{
    if (s_auto_md_shown_this_turn ||
        s_ebook_voice_active ||
        s_primary_mode != NOTE4_MODE_MUSE ||
        s_muse_transcript_screen ||
        s_overlay != OverlayView::kNone ||
        !IsEffectiveAgentTranscriptOn() ||
        CheckMuseImageShown()) {
        return;
    }
    if (!LooksLikeRichMarkdownDocument(md_text)) {
        return;
    }
    muse_input_wake("agent markdown");
    const std::string auto_id = s_store.NextGeneratedId("auto-tx");
    ShowRichMarkdownOverlayExLocked(nullptr, md_text.c_str(), false,
                                    auto_id.c_str(), nullptr, "voice_transcript_auto", nullptr);
}

bool HasSavableAssistantReplyLocked(std::string *out_title, std::string *out_md)
{
    if (s_overlay == OverlayView::kAgentInfoCard && !s_info_raw_md.empty()) {
        if (out_title) *out_title = s_info_title.empty() ? "Muse Note" : s_info_title;
        if (out_md) *out_md = s_info_raw_md;
        return true;
    }
    for (size_t i = s_chat_history.size(); i > 0; --i) {
        const auto &it = s_chat_history[i - 1];
        if (!it.is_user && !it.text.empty()) {
            if (out_title) {
                std::string t = "Muse Reply";
                if (i >= 2 && s_chat_history[i - 2].is_user && !s_chat_history[i - 2].text.empty()) {
                    t = s_chat_history[i - 2].text.substr(0, 32);
                }
                *out_title = t;
            }
            if (out_md) *out_md = it.text;
            return true;
        }
    }
    return false;
}

void QueueSaveNoteLocked(const char *title,
                         const char *markdown_utf8,
                         bool open_in_reader,
                         char *out_saved_path,
                         size_t path_cap)
{
    struct tm tmv;
    bool synced = false;
    GetLocalBrokenTime(&tmv, &synced);

    const std::string slug = SanitizeSlug(title);
    char fname[96];
    if (synced) {
        std::snprintf(fname, sizeof(fname), "%s/books/%04d%02d%02d-%02d%02d-%s.md", NOTE4_FILES_ROOT,
                      tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                      tmv.tm_hour, tmv.tm_min, slug.c_str());
    } else {
        std::snprintf(fname, sizeof(fname), "%s/books/note-%03u-%s.md", NOTE4_FILES_ROOT,
                      static_cast<unsigned>(s_note_seq++), slug.c_str());
    }

    std::string full_md;
    const char *lead = markdown_utf8 ? markdown_utf8 : "";
    while (*lead == ' ' || *lead == '\n' || *lead == '\r') ++lead;
    if (title && title[0] != '\0' && *lead != '#') {
        full_md.append("# ");
        full_md.append(title);
        full_md.append("\n\n");
    }
    if (markdown_utf8) {
        full_md.append(markdown_utf8);
    }
    full_md.push_back('\n');

    s_pending_save_note_path = fname;
    s_pending_save_note_body = std::move(full_md);
    s_pending_save_note_open = open_in_reader;
    s_pending_save_note = true;
    if (out_saved_path && path_cap > 0) {
        const size_t n = std::min(std::strlen(fname), path_cap - 1);
        std::memcpy(out_saved_path, fname, n);
        out_saved_path[n] = '\0';
    }
    note4_board_notify_epd();
}

void RebuildChatMarkdownLocked(int avail_w, int avail_h, muse_mode_t mm)
{
    const bool eff_agent = IsEffectiveAgentTranscriptOn();
    std::string md;
    std::string prefix_before_latest;

    size_t latest_turn_idx = s_chat_history.size();
    for (size_t i = s_chat_history.size(); i > 0; --i) {
        const auto &it = s_chat_history[i - 1];
        if (it.is_user && s_show_user_tx && !it.text.empty()) {
            latest_turn_idx = i - 1;
            break;
        }
        if (!it.is_user && eff_agent && !it.text.empty()) {
            latest_turn_idx = i - 1;
            if (i >= 2 && s_chat_history[i - 2].is_user &&
                s_show_user_tx && !s_chat_history[i - 2].text.empty()) {
                latest_turn_idx = i - 2;
            }
            break;
        }
    }

    bool any_written = false;
    bool prev_was_user = false;
    for (size_t i = 0; i < s_chat_history.size(); ++i) {
        const auto &it = s_chat_history[i];
        if (it.text.empty()) continue;
        if (it.is_user && !s_show_user_tx) continue;
        if (!it.is_user && !eff_agent) continue;

        if (any_written) {
            if (it.is_user || !prev_was_user) {
                md.append("\n\n---\n\n");
            } else {
                md.append("\n\n");
            }
        }

        if (i == latest_turn_idx) {
            prefix_before_latest = md;
        }

        if (it.is_user) {
            md.append(it.is_final ? "> **You:** " : "> **You...:** ");
            /* Keep user prompt inside blockquote lines cleanly */
            for (char ch : it.text) {
                md.push_back(ch);
                if (ch == '\n') md.append("> ");
            }
            prev_was_user = true;
        } else {
            const bool starts_block =
                (!it.text.empty() &&
                 (it.text[0] == '#' || it.text[0] == '-' ||
                  it.text[0] == '*' || it.text[0] == '|' ||
                  it.text[0] == '`' || it.text[0] == '>')) ||
                (it.text.find('\n') != std::string::npos);
            if (starts_block) {
                md.append("**Muse:**\n\n");
            } else {
                md.append("**Muse:** ");
            }
            md.append(it.text);
            prev_was_user = false;
        }
        any_written = true;
    }

    if (mm == MUSE_MODE_LISTENING && s_show_user_tx && !s_turn_has_user_entry) {
        if (any_written) md.append("\n\n---\n\n");
        prefix_before_latest = md;
        md.append("> **You...:** Listening — release OK to send");
        any_written = true;
    } else if (mm == MUSE_MODE_THINKING && eff_agent &&
               !s_chat_history.empty() && s_chat_history.back().is_user) {
        if (any_written) {
            md.append(s_show_user_tx ? "\n\n" : "\n\n---\n\n");
        }
        if (!s_show_user_tx) {
            prefix_before_latest = md;
        }
        md.append("**Muse:** Thinking...");
        any_written = true;
    }

    s_chat_doc_width_px = avail_w;
    s_chat_doc_height_px = avail_h;
    s_chat_doc_dirty = false;

    if (!any_written || md.empty()) {
        s_chat_md_doc.lines.clear();
        s_chat_md_doc.pages.clear();
        s_chat_page_idx = 0;
        return;
    }

    note4::LayoutRichMarkdown(md.data(), md.size(), avail_w, avail_h, &s_chat_md_doc);
    const size_t total_pages = std::max<size_t>(1, s_chat_md_doc.pages.size());

    if (!s_chat_user_scrolled) {
        const size_t last_pg = total_pages - 1;
        size_t turn_pg = 0;
        if (!prefix_before_latest.empty()) {
            note4::MdDocumentLayout prefix_doc;
            note4::LayoutRichMarkdown(prefix_before_latest.data(), prefix_before_latest.size(),
                                      avail_w, avail_h, &prefix_doc);
            size_t target_line = prefix_doc.lines.size();
            while (target_line < s_chat_md_doc.lines.size() &&
                   (s_chat_md_doc.lines[target_line].kind == note4::MdLineKind::kSpacer ||
                    s_chat_md_doc.lines[target_line].kind == note4::MdLineKind::kHrule)) {
                ++target_line;
            }
            for (size_t p = 0; p < s_chat_md_doc.pages.size(); ++p) {
                const auto &sl = s_chat_md_doc.pages[p];
                if (sl.first_line + sl.line_count > target_line) {
                    turn_pg = p;
                    break;
                }
                turn_pg = p;
            }
        }
        s_chat_page_idx = (last_pg > turn_pg) ? turn_pg : last_pg;
    } else if (s_chat_page_idx >= total_pages) {
        s_chat_page_idx = total_pages - 1;
    }
}

bool IsTextModeMultiPageScrollActiveLocked()
{
    if (s_primary_mode != NOTE4_MODE_MUSE ||
        s_overlay != OverlayView::kNone ||
        !s_muse_transcript_screen ||
        !MusePairedReady() ||
        CheckMuseImageShown()) {
        return false;
    }
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    if (s_vol_toast_until_ms > 0 && now_ms < s_vol_toast_until_ms) {
        return false;
    }
    return s_chat_md_doc.pages.size() > 1;
}

/* ---------------- Bezel-Safe Proportional UI Chrome ---------------- */

void DrawTopHeader(note4_canvas_t *c, const char *left_title, const char *right_override = nullptr)
{
    const int cw = note4_canvas_width(c);
    note4_canvas_fill_rect(c, 0, 0, cw, kHeaderRuleY + 1, false);

    int right_cursor = cw - NOTE4_SAFE_PAD_X;

    if (right_override && right_override[0] != '\0') {
        const int rw = note4_font_role_text_width(NOTE4_FONT_UI_SMALL, right_override, true);
        right_cursor -= rw;
        (void)note4_canvas_draw_role_text(c, right_cursor, NOTE4_SAFE_PAD_Y + 2,
                                          right_override, NOTE4_FONT_UI_SMALL, true, false);
    } else {
        /* 1. Battery % + Vector Battery Icon */
        char bat_txt[12];
        if (s_bat_pct >= 0) {
            std::snprintf(bat_txt, sizeof(bat_txt), "%d%%", s_bat_pct);
        } else if (s_bat_charging || s_bat_full) {
            std::snprintf(bat_txt, sizeof(bat_txt), "USB");
        } else {
            std::snprintf(bat_txt, sizeof(bat_txt), "--%%");
        }
        const int btw = note4_font_role_text_width(NOTE4_FONT_UI_SMALL, bat_txt, false);
        right_cursor -= btw;
        (void)note4_canvas_draw_role_text(c, right_cursor, NOTE4_SAFE_PAD_Y + 2,
                                          bat_txt, NOTE4_FONT_UI_SMALL, false, false);
        const int bicon_w = s_bat_charging ? 27 : 21;
        right_cursor -= (bicon_w + 3);
        (void)note4_canvas_draw_battery_icon(c, right_cursor, NOTE4_SAFE_PAD_Y + 4,
                                             s_bat_pct >= 0 ? s_bat_pct : 0,
                                             s_bat_charging, false);

        /* 2. Speaker Icon + Volume (or Reader Font Scale) */
        if (s_primary_mode == NOTE4_MODE_EBOOK && s_overlay == OverlayView::kNone) {
            const char *fstr = (s_font_scale >= 2) ? "2x" : "1x";
            right_cursor -= 6;
            const int pw = note4_canvas_draw_pill_badge(c, right_cursor, NOTE4_SAFE_PAD_Y + 1,
                                                        fstr, false, false);
            right_cursor -= pw;
        } else {
            const int vol = muse_settings_volume();
            const bool muted = IsSpeakerEffectivelyMuted();
            char vstr[20];
            if (muted) {
                std::snprintf(vstr, sizeof(vstr), "Mute");
            } else {
                const unsigned vclamp = static_cast<unsigned>(std::max(0, std::min(100, vol)));
                std::snprintf(vstr, sizeof(vstr), "%u%%", vclamp);
            }
            const int vtw = note4_font_role_text_width(NOTE4_FONT_UI_SMALL, vstr, false);
            right_cursor -= (vtw + 8);
            (void)note4_canvas_draw_role_text(c, right_cursor, NOTE4_SAFE_PAD_Y + 2,
                                              vstr, NOTE4_FONT_UI_SMALL, false, false);
            const int spk_w = (muted || vol >= 45) ? 15 : 12;
            right_cursor -= (spk_w + 2);
            (void)note4_canvas_draw_speaker_icon(c, right_cursor, NOTE4_SAFE_PAD_Y + 3,
                                                 muted, vol, false);
        }

        /* 3. Live Local HH:MM Clock when synced and header has space */
        struct tm tmv;
        if (GetLocalBrokenTime(&tmv, nullptr)) {
            char clk[20];
            std::snprintf(clk, sizeof(clk), "%02u:%02u",
                          static_cast<unsigned>(tmv.tm_hour) % 24u,
                          static_cast<unsigned>(tmv.tm_min) % 60u);
            const int clkw = note4_font_role_text_width(NOTE4_FONT_UI_SMALL, clk, true);
            if (right_cursor - clkw - 16 >= NOTE4_SAFE_PAD_X + 108) {
                right_cursor -= (clkw + 10);
                (void)note4_canvas_draw_role_text(c, right_cursor, NOTE4_SAFE_PAD_Y + 2,
                                                  clk, NOTE4_FONT_UI_SMALL, true, false);
            }
        }
    }

    const int max_title_w = std::max(44, right_cursor - NOTE4_SAFE_PAD_X - 10);
    note4_canvas_draw_role_text_clipped(c, NOTE4_SAFE_PAD_X, NOTE4_SAFE_PAD_Y + 1,
                                        left_title ? left_title : "",
                                        max_title_w, NOTE4_FONT_UI_BODY, true, false);
    note4_canvas_hline(c, NOTE4_SAFE_PAD_X, kHeaderRuleY, cw - NOTE4_SAFE_PAD_X * 2, true);
}

void DrawBottomFooter(note4_canvas_t *c, const char *left_text,
                      const char *right_hint, int permille)
{
    const int cw = note4_canvas_width(c);
    const int ch = note4_canvas_height(c);
    const int fy = ch - kFooterHeight;
    const int safe_w = cw - NOTE4_SAFE_PAD_X * 2;

    note4_canvas_fill_rect(c, 0, fy, cw, kFooterHeight, false);
    if (permille >= 0) {
        note4_canvas_progress_bar(c, NOTE4_SAFE_PAD_X, fy, safe_w, 3, permille);
    } else {
        note4_canvas_hline(c, NOTE4_SAFE_PAD_X, fy, safe_w, true);
    }

    const int ty = fy + 5;
    if (right_hint && right_hint[0] != '\0' && (!left_text || left_text[0] == '\0')) {
        const int hw = note4_font_role_text_width(NOTE4_FONT_UI_SMALL, right_hint, false);
        if (hw <= safe_w) {
            (void)note4_canvas_draw_role_text(c, NOTE4_SAFE_PAD_X + (safe_w - hw) / 2, ty,
                                              right_hint, NOTE4_FONT_UI_SMALL, false, false);
        } else {
            note4_canvas_draw_role_text_clipped(c, NOTE4_SAFE_PAD_X, ty,
                                                right_hint, safe_w, NOTE4_FONT_UI_SMALL, false, false);
        }
        return;
    }

    int rw = 0;
    if (right_hint && right_hint[0] != '\0') {
        rw = note4_font_role_text_width(NOTE4_FONT_UI_SMALL, right_hint, false);
        const int max_rw = (safe_w * 70) / 100;
        if (rw > max_rw) rw = max_rw;
        note4_canvas_draw_role_text_clipped(c, cw - NOTE4_SAFE_PAD_X - rw, ty,
                                            right_hint, rw, NOTE4_FONT_UI_SMALL, false, false);
    }
    if (left_text && left_text[0] != '\0') {
        const int max_lw = std::max(32, safe_w - rw - 10);
        note4_canvas_draw_role_text_clipped(c, NOTE4_SAFE_PAD_X, ty,
                                            left_text, max_lw, NOTE4_FONT_UI_SMALL, true, false);
    }
}

const char *CurrentMenuTitle()
{
    switch (s_menu_page) {
        case MenuPage::kChatBooks: return "Chat & Saved Books";
        case MenuPage::kReading:   return "Reading & Library";
        case MenuPage::kAudio:     return "Audio & Mic";
        case MenuPage::kDisplay:   return "Display & Clock";
        case MenuPage::kPairing:   return "Wi-Fi & Pairing";
        case MenuPage::kRoot:
        default:
            return (s_primary_mode == NOTE4_MODE_MUSE) ? "Muse Menu" : "eBook Menu";
    }
}

void FormatPairingBadge(char *out, size_t cap, bool *out_filled)
{
    if (out_filled) *out_filled = false;
#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
    if (muse_call_active()) {
        std::snprintf(out, cap, "CALL ›");
        if (out_filled) *out_filled = true;
        return;
    }
#endif
    muse_wifi_status_t w{};
    muse_wifi_status(&w);
    muse_ble_status_t b{};
    muse_ble_status(&b);
    if (muse_link_req_ready() || w.state == MUSE_WIFI_CONNECTED) {
        std::snprintf(out, cap, "ONLINE ›");
        if (out_filled) *out_filled = true;
    } else if (b.state == MUSE_BLE_CONNECTED) {
        std::snprintf(out, cap, "BLE ›");
        if (out_filled) *out_filled = true;
    } else if (b.state == MUSE_BLE_ADVERTISING) {
        std::snprintf(out, cap, "PAIR ›");
    } else {
        std::snprintf(out, cap, "OFFLINE ›");
    }
}

void BuildMainMenuEntries()
{
    s_menu_entries.clear();
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    const int vol = muse_settings_volume();
    const bool spk_on = muse_settings_speaker_on() && vol > 0;

    switch (s_menu_page) {
        case MenuPage::kRoot: {
            if (s_primary_mode == NOTE4_MODE_MUSE) {
                s_menu_entries.push_back({MenuAction::kSwitchMode, "Switch to eBook Mode", "2xOK", false});
                const size_t tasks = note4::CountMarkdownCheckboxes(s_memo_text);
                char memo_badge[16];
                if (tasks > 0) {
                    std::snprintf(memo_badge, sizeof(memo_badge), "%u", static_cast<unsigned>(tasks));
                } else {
                    std::snprintf(memo_badge, sizeof(memo_badge), ">");
                }
                s_menu_entries.push_back({MenuAction::kDeskStatusMemo, "Desk Memo & Checklist", memo_badge, tasks > 0});

                char chat_badge[16];
                if (!s_chat_history.empty()) {
                    std::snprintf(chat_badge, sizeof(chat_badge), "%u ›",
                                  static_cast<unsigned>(s_chat_history.size()));
                } else {
                    std::snprintf(chat_badge, sizeof(chat_badge), ">");
                }
                s_menu_entries.push_back({MenuAction::kOpenSubChatBooks, "Chat & Saved Books", chat_badge, false});
            } else {
                s_menu_entries.push_back({MenuAction::kSwitchMode, "Switch to Muse Mode", "2xOK", false});
                char rd_badge[20];
                if (s_book.ChapterCount() > 0) {
                    std::snprintf(rd_badge, sizeof(rd_badge), "Ch %u/%u ›",
                                  static_cast<unsigned>(s_chapter_idx + 1),
                                  static_cast<unsigned>(s_book.ChapterCount()));
                } else {
                    std::snprintf(rd_badge, sizeof(rd_badge), ">");
                }
                s_menu_entries.push_back({MenuAction::kOpenSubReading, "Reading & Library", rd_badge, false});

                const size_t tasks = note4::CountMarkdownCheckboxes(s_memo_text);
                char memo_badge[16];
                if (tasks > 0) {
                    std::snprintf(memo_badge, sizeof(memo_badge), "%u", static_cast<unsigned>(tasks));
                } else {
                    std::snprintf(memo_badge, sizeof(memo_badge), ">");
                }
                s_menu_entries.push_back({MenuAction::kDeskStatusMemo, "Desk Memo & Checklist", memo_badge, tasks > 0});
            }

            char aud_badge[20];
            if (spk_on) {
                std::snprintf(aud_badge, sizeof(aud_badge), "%d%% ›", vol);
            } else {
                std::snprintf(aud_badge, sizeof(aud_badge), "MUTE ›");
            }
            s_menu_entries.push_back({MenuAction::kOpenSubAudio, "Audio & Mic", aud_badge, false});

            char disp_badge[20];
            std::snprintf(disp_badge, sizeof(disp_badge), "%d° ›", note4_rotation_degrees(s_rotation));
            s_menu_entries.push_back({MenuAction::kOpenSubDisplay, "Display & Clock", disp_badge, false});

            char net_badge[20];
            bool net_filled = false;
            FormatPairingBadge(net_badge, sizeof(net_badge), &net_filled);
            s_menu_entries.push_back({MenuAction::kOpenSubPairing, "Wi-Fi & Pairing", net_badge, net_filled});

            s_menu_entries.push_back({MenuAction::kPowerOff, "Power Off", "OFF", false});
            s_menu_entries.push_back({MenuAction::kCloseMenu, "Close Menu", "", false});
            break;
        }

        case MenuPage::kChatBooks: {
            s_menu_entries.push_back({MenuAction::kBackToRoot, "Back to Main Menu", "<", false});
            const bool can_save = HasSavableAssistantReplyLocked(nullptr, nullptr);
            const bool just_saved = (now_ms < s_saved_badge_until_ms);
            s_menu_entries.push_back({MenuAction::kSaveReplyToBooks, "Save Reply to Books",
                                      just_saved ? "SAVED" : (can_save ? "SAVE" : "NONE"),
                                      just_saved || can_save});
            char lib_badge[16];
            if (!s_library_paths.empty()) {
                std::snprintf(lib_badge, sizeof(lib_badge), "%u ›",
                              static_cast<unsigned>(s_library_paths.size()));
            } else {
                std::snprintf(lib_badge, sizeof(lib_badge), ">");
            }
            s_menu_entries.push_back({MenuAction::kLibrary, "Saved Books Library", lib_badge, false});

            char hist_badge[16];
            std::snprintf(hist_badge, sizeof(hist_badge), "%u",
                          static_cast<unsigned>(s_chat_history.size()));
            s_menu_entries.push_back({MenuAction::kClearChatHistory, "Clear Chat History",
                                      s_chat_history.empty() ? "EMPTY" : hist_badge, false});
            break;
        }

        case MenuPage::kReading: {
            s_menu_entries.push_back({MenuAction::kBackToRoot, "Back to Main Menu", "<", false});
            s_menu_entries.push_back({MenuAction::kLibrary, "Book Library", ">", false});
            char ch_badge[24];
            std::snprintf(ch_badge, sizeof(ch_badge), "%u",
                          static_cast<unsigned>(s_book.ChapterCount()));
            s_menu_entries.push_back({MenuAction::kToc, "Table of Contents", ch_badge, false});
            char bm_badge[24];
            std::snprintf(bm_badge, sizeof(bm_badge), "%u",
                          static_cast<unsigned>(s_bookmarks.size()));
            s_menu_entries.push_back({MenuAction::kBookmarks, "Bookmarks", bm_badge, false});
            s_menu_entries.push_back({MenuAction::kFontScale, "Reader Font Size",
                                      s_font_scale == 2 ? "2x" : "1x", s_font_scale == 2});
            break;
        }

        case MenuPage::kAudio: {
            s_menu_entries.push_back({MenuAction::kBackToRoot, "Back to Main Menu", "<", false});
            char vol_badge[16];
            if (spk_on) {
                std::snprintf(vol_badge, sizeof(vol_badge), "%d%%", vol);
            } else {
                std::snprintf(vol_badge, sizeof(vol_badge), "MUTE");
            }
            s_menu_entries.push_back({MenuAction::kVolumeAdjust, "Speaker Volume", vol_badge, spk_on});
            s_menu_entries.push_back({MenuAction::kVoiceBoostToggle, "Voice Boost EQ",
                                      s_voice_boost_on ? "ON" : "OFF", s_voice_boost_on});
            const int mic_db = s_pending_mic_gain_save ? s_pending_mic_gain_db : muse_settings_mic_gain();
            char mic_badge[16];
            std::snprintf(mic_badge, sizeof(mic_badge), "+%d dB", mic_db);
            s_menu_entries.push_back({MenuAction::kMicGainStep, "Microphone Gain", mic_badge, false});
            break;
        }

        case MenuPage::kDisplay: {
            s_menu_entries.push_back({MenuAction::kBackToRoot, "Back to Main Menu", "<", false});
            s_menu_entries.push_back({MenuAction::kHdGray4Toggle, "HD 4-Gray Text",
                                      s_hd_gray4_text ? "ON" : "OFF", s_hd_gray4_text});
            char rot_badge[16];
            std::snprintf(rot_badge, sizeof(rot_badge), "%d°", note4_rotation_degrees(s_rotation));
            s_menu_entries.push_back({MenuAction::kRotateScreen, "Screen Orientation", rot_badge, false});
            s_menu_entries.push_back({MenuAction::kFontScale, "Reader Font Size",
                                      s_font_scale == 2 ? "2x" : "1x", s_font_scale == 2});
            char stby_badge[16];
            if (s_standby_minutes == 0) {
                std::snprintf(stby_badge, sizeof(stby_badge), "OFF");
            } else {
                std::snprintf(stby_badge, sizeof(stby_badge), "%um", static_cast<unsigned>(s_standby_minutes));
            }
            s_menu_entries.push_back({MenuAction::kStandbyTimeout, "Standby Sleep Screen",
                                      stby_badge, s_standby_minutes > 0});
            char tz_badge[16];
            FormatTzBadge(s_tz_offset_min, tz_badge, sizeof(tz_badge));
            s_menu_entries.push_back({MenuAction::kTimezoneOffset, "Clock Timezone", tz_badge, false});
            s_menu_entries.push_back({MenuAction::kCleanEink, "Clean E-Ink Screen", "NOW", false});
            break;
        }

        case MenuPage::kPairing: {
            s_menu_entries.push_back({MenuAction::kBackToRoot, "Back to Main Menu", "<", false});
#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
            if (muse_call_supported()) {
                const bool call_on = muse_call_active();
                const bool call_ok = muse_call_available();
                s_menu_entries.push_back({
                    MenuAction::kLiveCallToggle,
                    call_on ? "End Live Voice Call" : "Start Live Voice Call",
                    call_on ? "LIVE" : (call_ok ? "START" : "NO APP"),
                    call_on
                });
            }
#endif
            muse_ble_status_t bs{};
            muse_ble_status(&bs);
            const bool ble_en = s_pending_ble_setup_apply ? s_pending_ble_setup_target : muse_settings_ble_on();
            const char *ble_lbl = !ble_en ? "OFF"
                                  : (bs.state == MUSE_BLE_CONNECTED ? "CONN"
                                  : (bs.state == MUSE_BLE_ADVERTISING ? "PAIR" : "ON"));
            s_menu_entries.push_back({MenuAction::kPhoneBleToggle, "Phone BLE Pairing", ble_lbl, ble_en});

            muse_wifi_status_t ws{};
            muse_wifi_status(&ws);
            const bool wifi_en = s_pending_wifi_apply ? s_pending_wifi_target : muse_settings_wifi_on();
            const char *wifi_lbl = !wifi_en ? "OFF"
                                   : (ws.state == MUSE_WIFI_CONNECTED ? "CONN"
                                   : (ws.state == MUSE_WIFI_CONNECTING ? "JOIN" : "ON"));
            s_menu_entries.push_back({MenuAction::kWifiToggle, "Wi-Fi Radio", wifi_lbl, wifi_en});

            s_menu_entries.push_back({MenuAction::kResetPairingAsk, "Reset Pairing & Wi-Fi", "RESET", false});
            break;
        }
    }

    if (s_menu_cursor >= s_menu_entries.size()) {
        s_menu_cursor = 0;
    }
}

int DrawPairingStatusBanner(note4_canvas_t *c, int y)
{
    const int cw = note4_canvas_width(c);
    const int safe_w = cw - NOTE4_SAFE_PAD_X * 2;
    const int card_h = 56;
    note4_canvas_round_rect(c, NOTE4_SAFE_PAD_X, y, safe_w, card_h, 6, true);

    muse_wifi_status_t w{};
    muse_wifi_status(&w);
    char l1[128];
    if (w.state == MUSE_WIFI_CONNECTED && w.ssid[0] != '\0') {
        std::snprintf(l1, sizeof(l1), "Wi-Fi: %s (%s)", w.ssid, w.ip[0] ? w.ip : "DHCP");
    } else if (!muse_settings_wifi_on()) {
        std::snprintf(l1, sizeof(l1), "Wi-Fi: Off");
    } else if (w.state == MUSE_WIFI_CONNECTING) {
        std::snprintf(l1, sizeof(l1), "Wi-Fi: Joining %s…", w.ssid[0] ? w.ssid : "saved network");
    } else if (w.state == MUSE_WIFI_NO_NETWORK) {
        std::snprintf(l1, sizeof(l1), "Wi-Fi: No network saved (pair via BLE)");
    } else {
        std::snprintf(l1, sizeof(l1), "Wi-Fi: Disconnected");
    }
    note4_canvas_draw_role_text_clipped(c, NOTE4_SAFE_PAD_X + 9, y + 3,
                                        l1, safe_w - 18, NOTE4_FONT_UI_SMALL, true, false);

    muse_ble_status_t b{};
    muse_ble_status(&b);
    const char *link_str = muse_link_req_ready() ? "Ready" : muse_link_state_name(muse_link_state());
    char l2[128];
    if (b.passkey != 0) {
        std::snprintf(l2, sizeof(l2), "BLE PIN: %06lu · Link: %s",
                      static_cast<unsigned long>(b.passkey), link_str);
    } else if (b.state == MUSE_BLE_CONNECTED) {
        std::snprintf(l2, sizeof(l2), "BLE: Connected (%s) · Link: %s",
                      b.name[0] ? b.name : "Phone", link_str);
    } else if (b.state == MUSE_BLE_ADVERTISING) {
        std::snprintf(l2, sizeof(l2), "BLE: Pairing as %s · Link: %s",
                      b.name[0] ? b.name : "MuseGadget", link_str);
    } else {
        std::snprintf(l2, sizeof(l2), "BLE: Off · Muse Link: %s", link_str);
    }
    note4_canvas_draw_role_text_clipped(c, NOTE4_SAFE_PAD_X + 9, y + 20,
                                        l2, safe_w - 18, NOTE4_FONT_UI_SMALL, false, false);

    const esp_app_desc_t *desc = esp_app_get_description();
    char l3[128];
    std::snprintf(l3, sizeof(l3), "Bat %d%% (%dmV)%s · FW %s",
                  std::max(0, s_bat_pct), s_bat_mv,
                  s_bat_charging ? " ⚡" : "",
                  (desc && desc->version[0]) ? desc->version : "1.0");
    note4_canvas_draw_role_text_clipped(c, NOTE4_SAFE_PAD_X + 9, y + 37,
                                        l3, safe_w - 18, NOTE4_FONT_UI_SMALL, false, false);
    return card_h + 4;
}

void RenderTwoColMenu(note4_canvas_t *c,
                      const char *title,
                      const std::vector<MenuEntry> &entries,
                      size_t selected)
{
    note4_canvas_clear(c, true);
    DrawTopHeader(c, title);

    const int cw = note4_canvas_width(c);
    const int ch = note4_canvas_height(c);
    int list_top = kBodyTopY;
    if (s_menu_page == MenuPage::kPairing) {
        list_top += DrawPairingStatusBanner(c, list_top);
    }
    const int list_bot = ch - kFooterHeight - 3;
    const int row_h = 28;
    const size_t avail_rows = static_cast<size_t>(std::max(1, (list_bot - list_top) / row_h));
    const bool has_scroll = entries.size() > avail_rows;

    size_t start = 0;
    if (has_scroll) {
        const size_t half = avail_rows / 2;
        if (selected > half) {
            start = selected - half;
        }
        if (start + avail_rows > entries.size()) {
            start = entries.size() - avail_rows;
        }
    }

    const int box_x = NOTE4_SAFE_PAD_X;
    const int box_w = cw - NOTE4_SAFE_PAD_X * 2 - (has_scroll ? 9 : 0);

    int y = list_top;
    for (size_t r = 0; r < avail_rows && (start + r) < entries.size(); ++r) {
        const size_t idx = start + r;
        const bool sel = (idx == selected);

        if (sel) {
            note4_canvas_fill_round_rect(c, box_x, y, box_w, 26, 6, true);
        } else if (r + 1 < avail_rows && (start + r + 1) < entries.size() && (idx + 1) != selected) {
            note4_canvas_dotted_hline(c, box_x + 8, y + 26, box_w - 16, 4);
        }

        int badge_w = 0;
        if (!entries[idx].badge.empty()) {
            badge_w = note4_canvas_draw_pill_badge(
                c, box_x + box_w - 7, y + 4,
                entries[idx].badge.c_str(),
                entries[idx].badge_filled, sel);
        }

        const int max_label_w = std::max(40, box_w - badge_w - (badge_w > 0 ? 22 : 16));
        note4_canvas_draw_role_text_clipped(c, box_x + 10, y + 3,
                                            entries[idx].label.c_str(),
                                            max_label_w,
                                            NOTE4_FONT_UI_BODY, sel, sel);
        y += row_h;
    }

    if (has_scroll) {
        note4_canvas_draw_scrollbar(c, cw - NOTE4_SAFE_PAD_X - 4,
                                    list_top + 2,
                                    static_cast<int>(avail_rows) * row_h - 6,
                                    start, avail_rows, entries.size());
    }

    char pos_lbl[32];
    std::snprintf(pos_lbl, sizeof(pos_lbl), "%u/%u",
                  static_cast<unsigned>(entries.empty() ? 0 : (selected + 1)),
                  static_cast<unsigned>(entries.size()));
    DrawBottomFooter(c, pos_lbl, note4_orient_menu_hint(s_rotation), -1);
}

void RenderSimpleList(note4_canvas_t *c,
                      const char *title,
                      const std::vector<std::string> &items,
                      size_t selected)
{
    std::vector<MenuEntry> entries;
    entries.reserve(items.size());
    for (const auto &s : items) {
        bool active_row = (s.size() >= 2 && s[0] == '*' && s[1] == ' ');
        std::string clean = active_row ? s.substr(2) : s;
        entries.push_back({MenuAction::kCloseMenu, clean, active_row ? "ACTIVE" : "", active_row});
    }
    RenderTwoColMenu(c, title, entries, selected);
}

const char *MuseModeLabel(muse_mode_t mode)
{
    switch (mode) {
        case MUSE_MODE_LISTENING: return "Listening";
        case MUSE_MODE_THINKING:  return "Thinking";
        case MUSE_MODE_SPEAKING:  return "Speaking";
        default:                  return MusePairedReady() ? "Ready" : "Setup";
    }
}

void RenderMuseTranscriptView(note4_canvas_t *c)
{
    note4_canvas_clear(c, true);
    const int cw = note4_canvas_width(c);
    const int ch = note4_canvas_height(c);
    const int safe_w = cw - NOTE4_SAFE_PAD_X * 2;

    float secs = 0.0f;
    const muse_mode_t mm = muse_state_mode(&secs);
    char hdr[64];
    std::snprintf(hdr, sizeof(hdr), "Muse · %s", MuseModeLabel(mm));
    DrawTopHeader(c, hdr);

    int y = kBodyTopY;
    const int bottom_limit = ch - kFooterHeight - 3;
    const int64_t now_ms = esp_timer_get_time() / 1000LL;

    /* Live Volume Bar Toast when adjusting UP/DOWN */
    if (now_ms < s_vol_toast_until_ms) {
        const int vol = muse_settings_volume();
        const bool muted = IsSpeakerEffectivelyMuted();
        note4_canvas_round_rect(c, NOTE4_SAFE_PAD_X, y, safe_w, 28, 6, true);
        char vtxt[32];
        if (muted) {
            std::snprintf(vtxt, sizeof(vtxt), "Muted (%d%%)", vol);
        } else {
            std::snprintf(vtxt, sizeof(vtxt), "Volume %d%%", vol);
        }
        (void)note4_canvas_draw_role_text(c, NOTE4_SAFE_PAD_X + 10, y + 4,
                                          vtxt, NOTE4_FONT_UI_BODY, true, false);
        const int bar_x = std::min(cw - 48,
                                   NOTE4_SAFE_PAD_X + 18 +
                                   note4_font_role_text_width(NOTE4_FONT_UI_BODY, vtxt, true));
        const int bar_w = cw - NOTE4_SAFE_PAD_X - 10 - bar_x;
        if (bar_w >= 36) {
            note4_canvas_round_progress_bar(c, bar_x, y + 8, bar_w, 12, muted ? 0 : vol * 10);
        }
        y += 33;
    }

    const int avail_h = std::max(44, bottom_limit - y);
    if (s_chat_doc_dirty ||
        safe_w != s_chat_doc_width_px ||
        avail_h != s_chat_doc_height_px ||
        mm == MUSE_MODE_LISTENING ||
        mm == MUSE_MODE_THINKING) {
        RebuildChatMarkdownLocked(safe_w, avail_h, mm);
    }

    if (s_chat_md_doc.lines.empty()) {
        /* Polished Companion Desk Home Card before conversation begins */
        char ip[24] = {0};
        const bool has_ip = note4_http_get_lan_ip(ip, static_cast<int>(sizeof(ip)));

        const int hero_h = has_ip ? 68 : 50;
        note4_canvas_round_rect(c, NOTE4_SAFE_PAD_X, y, safe_w, hero_h, 7, true);
        const char *talk_line = (mm == MUSE_MODE_LISTENING)
            ? "Listening — release OK to send"
            : "Hold Front OK to Talk to Muse";
        note4_canvas_draw_role_text_clipped(c, NOTE4_SAFE_PAD_X + 10, y + 6,
                                            talk_line, safe_w - 20,
                                            NOTE4_FONT_UI_BODY, true, false);

        const char *sub_line = IsSpeakerEffectivelyMuted()
            ? "Speaker muted · Live text replies ON"
            : "1x OK: Face/Text  ·  2x OK: eBook  ·  UP+OK: Menu";
        note4_canvas_draw_role_text_clipped(c, NOTE4_SAFE_PAD_X + 10, y + 27,
                                            sub_line, safe_w - 20,
                                            NOTE4_FONT_UI_SMALL, false, false);

        if (has_ip) {
            char portal[72];
            if (CONFIG_NOTE4_UPLOAD_SERVER_PORT == 80) {
                std::snprintf(portal, sizeof(portal), "Portal & NFC Tap: http://%s/", ip);
            } else {
                std::snprintf(portal, sizeof(portal), "Portal: http://%s:%d/",
                              ip, CONFIG_NOTE4_UPLOAD_SERVER_PORT);
            }
            (void)note4_canvas_draw_wifi_icon(c, NOTE4_SAFE_PAD_X + 10, y + 48, true, false);
            note4_canvas_draw_role_text_clipped(c, NOTE4_SAFE_PAD_X + 28, y + 46,
                                                portal, safe_w - 38,
                                                NOTE4_FONT_UI_SMALL, true, false);
        }
        y += hero_h + 8;

        /* Render Desk Sticky Memo as rich Markdown card below */
        const int memo_box_h = bottom_limit - y;
        if (memo_box_h >= 54 && !s_memo_text.empty()) {
            note4_canvas_round_rect(c, NOTE4_SAFE_PAD_X, y, safe_w, memo_box_h, 7, true);
            (void)note4_canvas_draw_role_text(c, NOTE4_SAFE_PAD_X + 10, y + 5,
                                              "Desk Memo", NOTE4_FONT_UI_SMALL, true, false);
            note4_canvas_dotted_hline(c, NOTE4_SAFE_PAD_X + 10, y + 23, safe_w - 20, 3);

            note4::MdDocumentLayout home_memo_doc;
            note4::LayoutRichMarkdown(s_memo_text.data(), s_memo_text.size(),
                                      safe_w - 20, std::max(40, memo_box_h - 30),
                                      &home_memo_doc);
            note4::RenderRichMarkdownPage(c, home_memo_doc, 0,
                                          NOTE4_SAFE_PAD_X + 10, y + 27, safe_w - 20, -1);
        }

        DrawBottomFooter(c, nullptr, note4_orient_muse_hint(s_rotation), -1);
        return;
    }

    const size_t total_pages = std::max<size_t>(1, s_chat_md_doc.pages.size());
    if (s_chat_page_idx >= total_pages) {
        s_chat_page_idx = total_pages - 1;
    }

    note4::RenderRichMarkdownPage(c, s_chat_md_doc, s_chat_page_idx,
                                  NOTE4_SAFE_PAD_X, y, safe_w, -1);

    if (total_pages > 1) {
        char pg_lbl[32];
        std::snprintf(pg_lbl, sizeof(pg_lbl), "Pg %u/%u",
                      static_cast<unsigned>(s_chat_page_idx + 1),
                      static_cast<unsigned>(total_pages));
        const bool portrait = (s_rotation == NOTE4_ROT_90 || s_rotation == NOTE4_ROT_270);
        const char *hint = portrait
            ? "L/R:Pg · OK:Face · 2x:Book"
            : "Up/Dn:Page · OK:Face · 2x:Book";
        const int permille = static_cast<int>(((s_chat_page_idx + 1) * 1000) / total_pages);
        DrawBottomFooter(c, pg_lbl, hint, permille);
    } else {
        DrawBottomFooter(c, nullptr, note4_orient_muse_hint(s_rotation), -1);
    }
}

void RenderAgentInfoCard(note4_canvas_t *c)
{
    note4_canvas_clear(c, true);
    const int cw = note4_canvas_width(c);
    const int ch = note4_canvas_height(c);
    int md_w = cw - NOTE4_SAFE_PAD_X * 2;
    int md_h = ch - NOTE4_SAFE_PAD_Y - 24;
    CurrentFullScreenMdArea(&md_w, &md_h);

    if (s_md_doc.pages.empty() ||
        s_md_doc.layout_width_px != md_w ||
        s_md_doc.layout_height_px != md_h) {
        note4::LayoutRichMarkdown(s_info_raw_md.data(), s_info_raw_md.size(),
                                  md_w, md_h, &s_md_doc);
    }

    const size_t total_pages = std::max<size_t>(1, s_md_doc.pages.size());
    if (s_info_page_idx >= total_pages) {
        s_info_page_idx = total_pages - 1;
    }

    note4::RenderRichMarkdownPage(c, s_md_doc, s_info_page_idx,
                                  NOTE4_SAFE_PAD_X, NOTE4_SAFE_PAD_Y, md_w, -1);

    const bool portrait = (s_rotation == NOTE4_ROT_90 || s_rotation == NOTE4_ROT_270);
    if (total_pages > 1) {
        char pg_lbl[32];
        std::snprintf(pg_lbl, sizeof(pg_lbl), "Pg %u/%u",
                      static_cast<unsigned>(s_info_page_idx + 1),
                      static_cast<unsigned>(total_pages));
        const char *hint = portrait ? "L/R:Page · OK:Exit" : "Up/Dn:Page · OK:Exit · Hold:Talk";
        const int permille = static_cast<int>(((s_info_page_idx + 1) * 1000) / total_pages);
        DrawBottomFooter(c, pg_lbl, hint, permille);
    } else {
        const char *hint = portrait ? "OK:Exit · Hold OK:Talk" : "OK: Exit  ·  Hold OK: Talk";
        DrawBottomFooter(c, nullptr, hint, -1);
    }
}

void RenderStandbyClock(note4_canvas_t *c)
{
    note4_canvas_clear(c, true);
    const int cw = note4_canvas_width(c);
    const int ch = note4_canvas_height(c);
    const int safe_w = cw - NOTE4_SAFE_PAD_X * 2;
    const bool portrait = (ch > cw);

    /* 1. FACE-style centered top status row: Wi-Fi (if connected) + Battery Icon + Battery % (zero "0 mW" clutter) */
    char ip_buf[24] = {0};
    const bool wifi_up = note4_http_get_lan_ip(ip_buf, static_cast<int>(sizeof(ip_buf)));

    char bat_txt[16];
    if (s_bat_pct >= 0) {
        std::snprintf(bat_txt, sizeof(bat_txt), "%d%%", s_bat_pct);
    } else {
        std::snprintf(bat_txt, sizeof(bat_txt), "USB");
    }
    const int bat_icon_w = s_bat_charging ? 27 : 21;
    const int bat_txt_w = note4_font_role_text_width(NOTE4_FONT_UI_BODY, bat_txt, false);
    const int wifi_part_w = wifi_up ? (14 + 8) : 0;
    const int row_total_w = wifi_part_w + bat_icon_w + 5 + bat_txt_w;
    int sx = std::max(NOTE4_SAFE_PAD_X, (cw - row_total_w) / 2);
    const int sy = 10;

    if (wifi_up) {
        (void)note4_canvas_draw_wifi_icon(c, sx, sy + 4, true, false);
        sx += 14 + 8;
    }
    (void)note4_canvas_draw_battery_icon(c, sx, sy + 4,
                                         s_bat_pct >= 0 ? s_bat_pct : 0,
                                         s_bat_charging, false);
    sx += bat_icon_w + 5;
    (void)note4_canvas_draw_role_text(c, sx, sy, bat_txt, NOTE4_FONT_UI_BODY, false, false);

    /* 2. Centered Time & Date right below status row (where "Ready" sits on FACE mode) */
    struct tm tmv;
    bool synced = false;
    GetLocalBrokenTime(&tmv, &synced);

    const bool on_battery_sleep = muse_state_on_battery();
    if (synced && !on_battery_sleep) {
        /* USB-powered Standby Desk Clock: live minute-aligned HH:MM */
        char time_str[16];
        std::snprintf(time_str, sizeof(time_str), "%02u:%02u",
                      static_cast<unsigned>(tmv.tm_hour) % 24u,
                      static_cast<unsigned>(tmv.tm_min) % 60u);
        note4_canvas_draw_role_text_centered(c, 30, time_str, NOTE4_FONT_UI_HERO, true, false);

        char date_str[64];
        std::snprintf(date_str, sizeof(date_str), "%s, %s %u, %04u",
                      WeekdayShort(tmv.tm_wday),
                      MonthShort(tmv.tm_mon),
                      static_cast<unsigned>(tmv.tm_mday) % 100u,
                      static_cast<unsigned>(tmv.tm_year + 1900) % 10000u);
        note4_canvas_draw_role_text_centered(c, 61, date_str, NOTE4_FONT_UI_SMALL, false, false);
    } else if (synced) {
        /* Battery-Saver Zero-Wake Sleep Card: date + static sleeping status (0 panel refreshes/hour) */
        char date_str[64];
        std::snprintf(date_str, sizeof(date_str), "%s, %s %u",
                      WeekdayShort(tmv.tm_wday),
                      MonthShort(tmv.tm_mon),
                      static_cast<unsigned>(tmv.tm_mday) % 100u);
        note4_canvas_draw_role_text_centered(c, 33, date_str, NOTE4_FONT_UI_TITLE, true, false);
        note4_canvas_draw_role_text_centered(c, 59, "Sleeping · Press OK to Wake", NOTE4_FONT_UI_SMALL, false, false);
    } else {
        note4_canvas_draw_role_text_centered(c, 35, "Sleeping", NOTE4_FONT_UI_TITLE, false, false);
    }

    /* 3. Sleeping Pixel Muse Avatar + Optional Bottom Checklist Card (hidden completely if no checklist!) */
    const std::string checklist_md = ExtractChecklistMarkdownOnly(s_memo_text);
    const bool has_checklist = !checklist_md.empty();

    if (!has_checklist) {
        /* Full 3x (192x192) Sleeping Pixel Muse centered cleanly on white e-paper, matching FACE screen */
        const int av_scale = 3;
        const int av_px = 64 * av_scale;
        const int av_x = (cw - av_px) / 2;
        const int av_y = portrait ? 104 : 82;
        note4_board_draw_sleeping_muse(c, av_x, av_y, av_scale);
    } else {
        /* 2x (128x128) Sleeping Pixel Muse above a FACE-style rounded bottom checklist card */
        const int av_scale = 2;
        const int av_px = 64 * av_scale;
        const int av_x = (cw - av_px) / 2;
        const int av_y = portrait ? 78 : 74;
        note4_board_draw_sleeping_muse(c, av_x, av_y, av_scale);

        const int card_y = portrait ? 210 : 200;
        const int card_h = ch - 10 - card_y;
        if (card_h >= 44) {
            note4_canvas_fill_round_rect(c, NOTE4_SAFE_PAD_X, card_y, safe_w, card_h, 7, false);
            note4_canvas_round_rect(c, NOTE4_SAFE_PAD_X, card_y, safe_w, card_h, 7, true);
            note4::MdDocumentLayout stby_doc;
            note4::LayoutRichMarkdown(checklist_md.data(), checklist_md.size(),
                                      safe_w - 20, std::max(36, card_h - 12), &stby_doc);
            note4::RenderRichMarkdownPage(c, stby_doc, 0,
                                          NOTE4_SAFE_PAD_X + 10, card_y + 6, safe_w - 20, -1);
        }
    }
}

void RenderVolumeAdjustOverlay(note4_canvas_t *c)
{
    note4_canvas_clear(c, true);
    DrawTopHeader(c, "Speaker Volume");

    const int cw = note4_canvas_width(c);
    const int ch = note4_canvas_height(c);
    const int vol = muse_settings_volume();
    const bool muted = IsSpeakerEffectivelyMuted();

    const int card_w = cw - NOTE4_SAFE_PAD_X * 2 - 12;
    const int card_h = 136;
    const int card_x = (cw - card_w) / 2;
    const int card_y = kBodyTopY + (ch - kBodyTopY - kFooterHeight - card_h) / 2;

    note4_canvas_round_rect(c, card_x, card_y, card_w, card_h, 10, true);

    char big[32];
    if (muted) {
        std::snprintf(big, sizeof(big), "MUTED");
    } else {
        std::snprintf(big, sizeof(big), "%d%%", vol);
    }
    note4_canvas_draw_role_text_centered(c, card_y + 18, big, NOTE4_FONT_UI_HERO, true, false);
    note4_canvas_round_progress_bar(c, card_x + 18, card_y + 62, card_w - 36, 16,
                                    muted ? 0 : vol * 10);

    const char *sub = (s_rotation == NOTE4_ROT_90 || s_rotation == NOTE4_ROT_270)
        ? "Left / Right: -5% / +5%"
        : "Up / Down: +5% / -5%";
    note4_canvas_draw_role_text_centered(c, card_y + 94, sub, NOTE4_FONT_UI_SMALL, false, false);
    DrawBottomFooter(c, nullptr, "Front OK: Done", -1);
}

void RenderPowerOffConfirm(note4_canvas_t *c)
{
    note4_canvas_clear(c, true);
    DrawTopHeader(c, "Power Off");
    const int cw = note4_canvas_width(c);
    const int ch = note4_canvas_height(c);
    const int card_w = cw - NOTE4_SAFE_PAD_X * 2 - 8;
    const int card_h = 132;
    const int card_x = (cw - card_w) / 2;
    const int card_y = kBodyTopY + (ch - kBodyTopY - kFooterHeight - card_h) / 2;

    note4_canvas_round_rect(c, card_x, card_y, card_w, card_h, 10, true);
    note4_canvas_draw_role_text_centered(c, card_y + 16, "Shut down ZecTrix NOTE4?",
                                         NOTE4_FONT_UI_TITLE, true, false);
    note4_canvas_draw_role_text_centered(c, card_y + 54, "Front OK · Power Off Now",
                                         NOTE4_FONT_UI_BODY, true, true);
    note4_canvas_draw_role_text_centered(c, card_y + 92, "Side Up / Down · Cancel",
                                         NOTE4_FONT_UI_SMALL, false, false);
    DrawBottomFooter(c, nullptr, "Wake anytime with Front OK", -1);
}

void RenderResetPairingConfirm(note4_canvas_t *c)
{
    note4_canvas_clear(c, true);
    DrawTopHeader(c, "Reset Pairing & Wi-Fi");
    const int cw = note4_canvas_width(c);
    const int ch = note4_canvas_height(c);
    const int card_w = cw - NOTE4_SAFE_PAD_X * 2 - 8;
    const int card_h = 142;
    const int card_x = (cw - card_w) / 2;
    const int card_y = kBodyTopY + std::max(4, (ch - kBodyTopY - kFooterHeight - card_h) / 2);

    note4_canvas_round_rect(c, card_x, card_y, card_w, card_h, 10, true);
    note4_canvas_draw_role_text_centered(c, card_y + 14, "Forget Wi-Fi & Phone?",
                                         NOTE4_FONT_UI_TITLE, true, false);
    note4_canvas_draw_role_text_centered(c, card_y + 44, "Clears pairing & reboots to setup",
                                         NOTE4_FONT_UI_SMALL, false, false);
    note4_canvas_draw_role_text_centered(c, card_y + 74, "Front OK · Reset & Restart",
                                         NOTE4_FONT_UI_BODY, true, true);
    note4_canvas_draw_role_text_centered(c, card_y + 110, "Side Up / Down · Cancel",
                                         NOTE4_FONT_UI_SMALL, false, false);
    DrawBottomFooter(c, nullptr, "Books & notes in /files are kept", -1);
}

void RenderEmptyLibraryCard(note4_canvas_t *c)
{
    const int cw = note4_canvas_width(c);
    const int safe_w = cw - NOTE4_SAFE_PAD_X * 2;
    DrawTopHeader(c, "NOTE4 eBook Reader");

    int y = kBodyTopY + 8;
    note4_canvas_draw_role_text_clipped(c, NOTE4_SAFE_PAD_X, y,
                                        "No EPUB, TXT, or Markdown book yet.",
                                        safe_w, NOTE4_FONT_UI_TITLE, true, false);
    y += 30;

    if (!s_book_error.empty()) {
        std::string err_line = "Note: " + s_book_error;
        note4_canvas_draw_role_text_clipped(c, NOTE4_SAFE_PAD_X, y,
                                            err_line.c_str(), safe_w,
                                            NOTE4_FONT_UI_SMALL, false, false);
        y += 22;
    }

    char ip[24] = {0};
    if (note4_http_get_lan_ip(ip, static_cast<int>(sizeof(ip)))) {
        note4_canvas_round_rect(c, NOTE4_SAFE_PAD_X, y, safe_w, 86, 8, true);
        (void)note4_canvas_draw_wifi_icon(c, NOTE4_SAFE_PAD_X + 10, y + 10, true, false);
        note4_canvas_draw_role_text_clipped(c, NOTE4_SAFE_PAD_X + 28, y + 8,
                                            "Upload Books via Wi-Fi or NFC Tap",
                                            safe_w - 38, NOTE4_FONT_UI_BODY, true, false);
        char url_line[64];
        if (CONFIG_NOTE4_UPLOAD_SERVER_PORT == 80) {
            std::snprintf(url_line, sizeof(url_line), "1. Open http://%s/", ip);
        } else {
            std::snprintf(url_line, sizeof(url_line), "1. Open http://%s:%d/",
                          ip, CONFIG_NOTE4_UPLOAD_SERVER_PORT);
        }
        note4_canvas_draw_role_text_clipped(c, NOTE4_SAFE_PAD_X + 12, y + 34,
                                            url_line, safe_w - 24, NOTE4_FONT_UI_BODY, false, false);
        char curl_line[80];
        std::snprintf(curl_line, sizeof(curl_line), "2. Drop .epub / .md or ask Muse to save a note");
        note4_canvas_draw_role_text_clipped(c, NOTE4_SAFE_PAD_X + 12, y + 58,
                                            curl_line, safe_w - 24, NOTE4_FONT_UI_SMALL, false, false);
    } else {
        note4_canvas_draw_role_text_clipped(c, NOTE4_SAFE_PAD_X, y,
                                            "Connect Wi-Fi in Muse to enable LAN book upload.",
                                            safe_w, NOTE4_FONT_UI_BODY, false, false);
    }

    DrawBottomFooter(c, nullptr, note4_orient_reader_hint(s_rotation), -1);
}

void RenderReaderPage(note4_canvas_t *c)
{
    note4_canvas_clear(c, true);
    if (!s_book.IsOpen() || s_book.ChapterCount() == 0) {
        RenderEmptyLibraryCard(c);
        return;
    }

    const int cw = note4_canvas_width(c);
    const int ch = note4_canvas_height(c);
    const int safe_w = cw - NOTE4_SAFE_PAD_X * 2;

    const note4::EpubChapterInfo &ch_meta = s_book.ChapterMeta(s_chapter_idx);
    const std::string header = ch_meta.display_title.empty()
                                   ? s_book.Title()
                                   : ch_meta.display_title;
    DrawTopHeader(c, header.c_str());

    const note4::PageMetrics m = CurrentReaderMetrics();
    if (s_page_offsets.empty()) {
        ReflowCurrentChapter();
    }
    if (s_page_idx >= s_page_offsets.size()) {
        s_page_idx = s_page_offsets.empty() ? 0 : (s_page_offsets.size() - 1);
    }

    const size_t start_ofs = s_page_offsets[s_page_idx];
    s_char_offset = start_ofs;

    std::vector<note4::TextLineSpan> lines;
    note4::WrapSinglePage(s_book.CachedChapterText(), start_ofs, m, &lines);

    const int lh = note4_font_line_height(s_font_scale);
    int y = kBodyTopY;
    const std::string &txt = s_book.CachedChapterText();
    for (const auto &span : lines) {
        if (span.length > 0) {
            note4_canvas_draw_text_n(c, NOTE4_SAFE_PAD_X, y,
                                     txt.data() + span.start_offset,
                                     span.length,
                                     s_font_scale,
                                     false);
        }
        y += lh;
    }

    /* Non-intrusive bottom voice-companion overlay card when Hold OK is used in eBook mode */
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    float secs = 0.0f;
    const muse_mode_t mm = muse_state_mode(&secs);
    if (s_ebook_voice_active &&
        (mm != MUSE_MODE_IDLE || now_ms < s_ebook_voice_hide_ms)) {
        const int pill_h = 56;
        const int pill_y = ch - kFooterHeight - pill_h - 4;
        note4_canvas_fill_round_rect(c, NOTE4_SAFE_PAD_X, pill_y, safe_w, pill_h, 7, false);
        note4_canvas_round_rect(c, NOTE4_SAFE_PAD_X, pill_y, safe_w, pill_h, 7, true);
        note4_canvas_round_rect(c, NOTE4_SAFE_PAD_X + 1, pill_y + 1, safe_w - 2, pill_h - 2, 6, true);

        const char *vstat = (mm == MUSE_MODE_LISTENING) ? "Muse · Listening about this page..."
                          : (mm == MUSE_MODE_THINKING)  ? "Muse · Thinking about this page..."
                          : (mm == MUSE_MODE_SPEAKING)  ? "Muse · Speaking (OK to dismiss)"
                                                        : "Muse · Book Note (OK to dismiss)";
        note4_canvas_draw_role_text_clipped(c, NOTE4_SAFE_PAD_X + 10, pill_y + 5,
                                            vstat, safe_w - 20, NOTE4_FONT_UI_SMALL, true, false);
        const char *vbody = !s_ebook_voice_reply.empty()
            ? s_ebook_voice_reply.c_str()
            : (mm == MUSE_MODE_LISTENING ? "Ask to explain, translate, or summarize this page." : "...");
        note4_canvas_draw_role_text_clipped(c, NOTE4_SAFE_PAD_X + 10, pill_y + 27,
                                            vbody, safe_w - 20, NOTE4_FONT_UI_BODY, false, false);
    }

    const size_t total_pages = std::max<size_t>(1, s_page_offsets.size());
    char left_foot[64];
    std::snprintf(left_foot, sizeof(left_foot), "Ch %u/%u · Pg %u/%u",
                  static_cast<unsigned>(s_chapter_idx + 1),
                  static_cast<unsigned>(s_book.ChapterCount()),
                  static_cast<unsigned>(s_page_idx + 1),
                  static_cast<unsigned>(total_pages));

    int permille = 0;
    if (s_book.ChapterCount() > 0) {
        const double ch_frac = total_pages <= 1
                                   ? 1.0
                                   : (static_cast<double>(s_page_idx + 1) /
                                      static_cast<double>(total_pages));
        const double total_frac = (static_cast<double>(s_chapter_idx) + ch_frac) /
                                  static_cast<double>(s_book.ChapterCount());
        permille = static_cast<int>(total_frac * 1000.0 + 0.5);
    }

    const char *short_hint = (s_rotation == NOTE4_ROT_90 || s_rotation == NOTE4_ROT_270)
        ? "Hold:Ask · 2xOK:Muse"
        : "Hold OK:Ask · 2xOK:Muse · Up+OK:Menu";
    DrawBottomFooter(c, left_foot, short_hint, permille);
}

void RenderDeskStatusAndMemo(note4_canvas_t *c)
{
    note4_canvas_clear(c, true);
    const int cw = note4_canvas_width(c);
    const int ch = note4_canvas_height(c);
    const int safe_w = cw - NOTE4_SAFE_PAD_X * 2;
    DrawTopHeader(c, "Desk Memo & Checklist");

    int y = kBodyTopY;
    /* Compact rounded System Status + Battery/Light-Sleep card */
    note4_canvas_round_rect(c, NOTE4_SAFE_PAD_X, y, safe_w, 62, 6, true);

    struct tm tmv;
    bool synced = false;
    GetLocalBrokenTime(&tmv, &synced);
    char tzb[16];
    FormatTzBadge(s_tz_offset_min, tzb, sizeof(tzb));
    char line1[96];
    if (synced) {
        std::snprintf(line1, sizeof(line1), "%04u-%02u-%02u %02u:%02u (%s)%s",
                      static_cast<unsigned>(tmv.tm_year + 1900) % 10000u,
                      static_cast<unsigned>(tmv.tm_mon + 1) % 100u,
                      static_cast<unsigned>(tmv.tm_mday) % 100u,
                      static_cast<unsigned>(tmv.tm_hour) % 24u,
                      static_cast<unsigned>(tmv.tm_min) % 60u, tzb,
                      note4_rtc_is_ready() ? " · RTC" : "");
    } else {
        std::snprintf(line1, sizeof(line1), "Clock awaiting Wi-Fi / Portal sync (%s)", tzb);
    }
    note4_canvas_draw_role_text_clipped(c, NOTE4_SAFE_PAD_X + 9, y + 4,
                                        line1, safe_w - 18, NOTE4_FONT_UI_SMALL, true, false);

    char ip[24] = {0};
    size_t fs_tot = 0, fs_used = 0;
    (void)esp_littlefs_info("files", &fs_tot, &fs_used);
    const unsigned fs_used_t10 = static_cast<unsigned>(std::min<size_t>(9999, (fs_used * 10 + 524288) / 1048576));
    const unsigned fs_tot_t10 = static_cast<unsigned>(std::min<size_t>(9999, (fs_tot * 10 + 524288) / 1048576));
    char line2[128];
    if (note4_http_get_lan_ip(ip, static_cast<int>(sizeof(ip)))) {
        std::snprintf(line2, sizeof(line2), "http://%s/ · %dmV · FS %u.%u/%u.%uMB",
                      ip, s_bat_mv,
                      fs_used_t10 / 10u, fs_used_t10 % 10u,
                      fs_tot_t10 / 10u, fs_tot_t10 % 10u);
    } else {
        std::snprintf(line2, sizeof(line2), "Wi-Fi Offline · %dmV · FS %u.%u/%u.%uMB",
                      s_bat_mv,
                      fs_used_t10 / 10u, fs_used_t10 % 10u,
                      fs_tot_t10 / 10u, fs_tot_t10 % 10u);
    }
    note4_canvas_draw_role_text_clipped(c, NOTE4_SAFE_PAD_X + 9, y + 22,
                                        line2, safe_w - 18, NOTE4_FONT_UI_SMALL, false, false);

    muse_battery_t bm{};
    muse_battery_read(&bm);
    char line3[128];
    if (bm.started && bm.secs > 0) {
        const unsigned hrs = static_cast<unsigned>(bm.secs / 3600);
        const unsigned mins = static_cast<unsigned>((bm.secs % 3600) / 60);
        const int sleep_pct = (bm.slept_pm >= 0) ? ((bm.slept_pm + 5) / 10) : 0;
        int rate10 = 0, full_h = 0;
        if (muse_battery_drain(&bm, &rate10, &full_h)) {
            std::snprintf(line3, sizeof(line3), "%s %uh%02um · %d%%->%d%% (%d.%d%%/h) · Sleep %d%%",
                          bm.running ? "Bat" : "Last",
                          hrs, mins, bm.pct_start, bm.pct_now,
                          rate10 / 10, rate10 % 10, sleep_pct);
        } else {
            std::snprintf(line3, sizeof(line3), "%s %uh%02um · %d%%->%d%% · LightSleep %d%% (%luw)",
                          bm.running ? "Bat" : "Last",
                          hrs, mins, bm.pct_start, bm.pct_now,
                          sleep_pct, static_cast<unsigned long>(bm.sleeps));
        }
    } else {
        std::snprintf(line3, sizeof(line3),
                      s_bat_charging ? "USB Charging (%d%%) · Unplug to measure sleep/drain"
                                     : "Battery Meter Ready (%d%%) · Unplug USB to measure",
                      std::max(0, s_bat_pct));
    }
    note4_canvas_draw_role_text_clipped(c, NOTE4_SAFE_PAD_X + 9, y + 40,
                                        line3, safe_w - 18, NOTE4_FONT_UI_SMALL, false, false);
    y += 68;

    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    const size_t cb_count = note4::CountMarkdownCheckboxes(s_memo_text);
    if (cb_count > 0 && s_memo_cursor > cb_count) {
        s_memo_cursor = 0;
    }

    const int box_h = ch - kFooterHeight - 4 - y;
    if (box_h > 44) {
        note4_canvas_round_rect(c, NOTE4_SAFE_PAD_X, y, safe_w, box_h, 7, true);
        const char *hdr_lbl = (now_ms < s_memo_banner_until_ms && !s_memo_banner.empty())
                                  ? s_memo_banner.c_str()
                                  : "Sticky Memo (NFC / Agent / Web)";
        note4_canvas_draw_role_text_clipped(c, NOTE4_SAFE_PAD_X + 10, y + 5,
                                            hdr_lbl, safe_w - 20, NOTE4_FONT_UI_SMALL, true, false);
        note4_canvas_dotted_hline(c, NOTE4_SAFE_PAD_X + 10, y + 23, safe_w - 20, 3);

        const int inner_w = safe_w - 20;
        const int inner_h = std::max(40, box_h - 30);
        const char *empty_hint = "No memo or checklist yet.\n\nAsk Muse to push a checklist, tap your phone via NFC, or edit from the Web Portal.";
        const char *src_md = s_memo_text.empty() ? empty_hint : s_memo_text.data();
        const size_t src_len = s_memo_text.empty() ? std::strlen(empty_hint) : s_memo_text.size();
        note4::LayoutRichMarkdown(src_md, src_len,
                                  inner_w, inner_h, &s_memo_md_doc);

        const int focused_cb = (cb_count > 0 && s_memo_cursor < cb_count)
                                   ? static_cast<int>(s_memo_cursor)
                                   : -1;
        /* Auto-follow the page containing the focused checkbox */
        if (focused_cb >= 0) {
            for (size_t p = 0; p < s_memo_md_doc.pages.size(); ++p) {
                const auto &sl = s_memo_md_doc.pages[p];
                for (size_t k = 0; k < sl.line_count; ++k) {
                    if (s_memo_md_doc.lines[sl.first_line + k].checkbox_index == focused_cb) {
                        s_memo_page_idx = p;
                        break;
                    }
                }
            }
        }
        if (s_memo_page_idx >= s_memo_md_doc.pages.size()) {
            s_memo_page_idx = 0;
        }
        note4::RenderRichMarkdownPage(c, s_memo_md_doc, s_memo_page_idx,
                                      NOTE4_SAFE_PAD_X + 10, y + 27, inner_w, focused_cb);
    }

    if (cb_count > 0) {
        if (s_memo_cursor < cb_count) {
            char left_stat[36];
            std::snprintf(left_stat, sizeof(left_stat), "Task %u/%u",
                          static_cast<unsigned>(s_memo_cursor + 1),
                          static_cast<unsigned>(cb_count));
            DrawBottomFooter(c, left_stat, "Up/Dn:Move · OK:Check", -1);
        } else {
            DrawBottomFooter(c, "< Back", "Front OK: Return to Menu", -1);
        }
    } else {
        DrawBottomFooter(c, nullptr, "Front OK: Back to Menu", -1);
    }
}

void RenderPromptOverlay(note4_canvas_t *c)
{
    note4_canvas_clear(c, true);
    const note4::ActivePrompt prm = s_store.GetActivePrompt();
    const int cw = note4_canvas_width(c);
    const int ch = note4_canvas_height(c);
    const int safe_w = cw - NOTE4_SAFE_PAD_X * 2;
    const bool portrait = (ch > cw);

    char right_badge[24] = {0};
    if (prm.timeout_s > 0 && prm.deadline_ms > 0) {
        const int64_t now_ms = esp_timer_get_time() / 1000LL;
        const int rem_s = static_cast<int>(std::max<int64_t>(0, (prm.deadline_ms - now_ms + 999) / 1000LL));
        if (rem_s >= 60) {
            std::snprintf(right_badge, sizeof(right_badge), "%dm", (rem_s + 59) / 60);
        } else {
            std::snprintf(right_badge, sizeof(right_badge), "%ds", rem_s);
        }
    }
    DrawTopHeader(c, prm.title[0] ? prm.title : "Muse Prompt",
                  right_badge[0] ? right_badge : "CHOICE");

    const size_t n_opts = prm.options.size();
    const int opt_h = portrait ? 30 : 27;
    const int opt_gap = 4;
    const int opts_total_h = static_cast<int>(n_opts) * opt_h +
                             static_cast<int>(n_opts > 0 ? (n_opts - 1) * opt_gap : 0);
    const int bottom_y = ch - kFooterHeight - 5;
    const int opts_top_y = std::max(kBodyTopY + 34, bottom_y - opts_total_h);

    if (!prm.body.empty()) {
        const int body_h = std::max(24, opts_top_y - kBodyTopY - 6);
        note4_canvas_round_rect(c, NOTE4_SAFE_PAD_X, kBodyTopY, safe_w, body_h, 6, true);
        note4::MdDocumentLayout pdoc;
        note4::LayoutRichMarkdown(prm.body.data(), prm.body.size(),
                                  safe_w - 16, std::max(20, body_h - 8), &pdoc);
        note4::RenderRichMarkdownPage(c, pdoc, 0, NOTE4_SAFE_PAD_X + 8, kBodyTopY + 4, safe_w - 16, -1);
    }

    int oy = opts_top_y;
    for (size_t i = 0; i < n_opts; ++i) {
        const bool sel = (static_cast<int>(i) == prm.selected_index);
        if (sel) {
            note4_canvas_fill_round_rect(c, NOTE4_SAFE_PAD_X, oy, safe_w, opt_h, 6, true);
        } else {
            note4_canvas_round_rect(c, NOTE4_SAFE_PAD_X, oy, safe_w, opt_h, 6, true);
        }
        char row_txt[112];
        std::snprintf(row_txt, sizeof(row_txt), "%s%u. %s",
                      sel ? "> " : "  ",
                      static_cast<unsigned>(i + 1),
                      prm.options[i].label);
        const int ty = oy + (opt_h - 20) / 2;
        note4_canvas_draw_role_text_clipped(c, NOTE4_SAFE_PAD_X + 10, ty,
                                            row_txt, safe_w - 20,
                                            NOTE4_FONT_UI_BODY, sel, sel);
        oy += opt_h + opt_gap;
    }

    char pos_lbl[24];
    std::snprintf(pos_lbl, sizeof(pos_lbl), "%d/%u",
                  prm.selected_index + 1, static_cast<unsigned>(std::max<size_t>(1, n_opts)));
    const char *hint = portrait ? "L/R:Move · OK:Confirm" : "Up/Dn:Select · OK:Confirm · Hold:Talk";
    DrawBottomFooter(c, pos_lbl, hint, -1);
}

void RenderCanvasLocked()
{
    if (!s_comp_canvas) return;
    note4_canvas_set_rotation(s_comp_canvas, s_rotation);

    if (s_standby_active) {
        RenderStandbyClock(s_comp_canvas);
        return;
    }

    switch (s_overlay) {
        case OverlayView::kMainMenu:
            BuildMainMenuEntries();
            RenderTwoColMenu(s_comp_canvas,
                             CurrentMenuTitle(),
                             s_menu_entries, s_menu_cursor);
            break;
        case OverlayView::kVolumeAdjust:
            RenderVolumeAdjustOverlay(s_comp_canvas);
            break;
        case OverlayView::kPowerOffConfirm:
            RenderPowerOffConfirm(s_comp_canvas);
            break;
        case OverlayView::kResetPairingConfirm:
            RenderResetPairingConfirm(s_comp_canvas);
            break;
        case OverlayView::kAgentInfoCard:
            RenderAgentInfoCard(s_comp_canvas);
            if (!s_visible_card_id.empty()) {
                (void)s_store.UpdateCardPageState(
                    s_visible_card_id.c_str(),
                    static_cast<int>(s_info_page_idx),
                    static_cast<int>(std::max<size_t>(1, s_md_doc.pages.size())),
                    note4::RenderStage::kRendered);
            }
            break;
        case OverlayView::kPrompt:
            RenderPromptOverlay(s_comp_canvas);
            break;
        case OverlayView::kDeskStatusMemo:
            RenderDeskStatusAndMemo(s_comp_canvas);
            break;
        case OverlayView::kTocPicker: {
            std::vector<std::string> items;
            for (size_t i = 0; i < s_book.ChapterCount(); ++i) {
                char buf[112];
                std::snprintf(buf, sizeof(buf), "%s%u. %s",
                              (i == s_chapter_idx) ? "* " : "",
                              static_cast<unsigned>(i + 1),
                              s_book.ChapterMeta(i).display_title.c_str());
                items.emplace_back(buf);
            }
            items.emplace_back("< Back");
            if (s_menu_cursor >= items.size()) s_menu_cursor = 0;
            RenderSimpleList(s_comp_canvas, "Table of Contents", items, s_menu_cursor);
            break;
        }
        case OverlayView::kBookmarks: {
            std::vector<std::string> items;
            items.emplace_back("+ Bookmark This Page");
            for (size_t i = 0; i < s_bookmarks.size(); ++i) {
                char buf[96];
                std::snprintf(buf, sizeof(buf), "Ch %u: %s",
                              static_cast<unsigned>(s_bookmarks[i].chapter + 1),
                              s_bookmarks[i].label);
                items.emplace_back(buf);
            }
            if (!s_bookmarks.empty()) {
                items.emplace_back("Clear All Bookmarks");
            }
            items.emplace_back("< Back");
            if (s_menu_cursor >= items.size()) s_menu_cursor = 0;
            RenderSimpleList(s_comp_canvas, "Bookmarks", items, s_menu_cursor);
            break;
        }
        case OverlayView::kLibraryPicker: {
            std::vector<std::string> items;
            for (const auto &p : s_library_paths) {
                const bool act = (p == s_active_book_path);
                const size_t slash = p.find_last_of('/');
                const std::string fname = (slash == std::string::npos) ? p : p.substr(slash + 1);
                items.push_back(std::string(act ? "* " : "") + fname);
            }
            if (s_library_paths.empty()) {
                items.emplace_back("(No books in /files yet)");
            }
            items.emplace_back("< Back");
            if (s_menu_cursor >= items.size()) s_menu_cursor = 0;
            RenderSimpleList(s_comp_canvas, "Book Library", items, s_menu_cursor);
            break;
        }
        case OverlayView::kNone:
        default:
            if (s_primary_mode == NOTE4_MODE_EBOOK) {
                RenderReaderPage(s_comp_canvas);
            } else {
                RenderMuseTranscriptView(s_comp_canvas);
                s_last_muse_draw_ms = esp_timer_get_time() / 1000LL;
                s_muse_dirty = false;
            }
            break;
    }

    if (!s_pending_render_tx_id.empty()) {
        int pg = 1, pgt = 1;
        if (s_overlay == OverlayView::kAgentInfoCard) {
            pg = static_cast<int>(s_info_page_idx + 1);
            pgt = static_cast<int>(std::max<size_t>(1, s_md_doc.pages.size()));
        } else if (s_primary_mode == NOTE4_MODE_EBOOK) {
            pg = static_cast<int>(s_page_idx + 1);
            pgt = static_cast<int>(std::max<size_t>(1, s_page_offsets.size()));
        }
        (void)s_store.AdvanceTransactionStage(
            s_pending_render_tx_id.c_str(),
            note4::RenderStage::kRendered,
            "pending_epd",
            "",
            pg, pgt,
            CurrentEpochNow(),
            esp_timer_get_time() / 1000LL);
    }
}

void RequestReturnToActiveScreenLocked(bool force_full)
{
    if (note4_companion_owns_screen()) {
        RequestRenderLocked(force_full);
    } else {
        note4_board_request_lvgl_full_refresh();
    }
}

void ArmCompanionTimerLocked()
{
    if (!s_minute_timer) {
        return;
    }
    (void)esp_timer_stop(s_minute_timer);

    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    uint64_t delay_ms = 60000ULL;

    bool stop_during_battery_sleep = false;
    if (s_standby_active || muse_state_asleep()) {
        if (muse_state_on_battery()) {
            /* Zero-wake battery sleep: do NOT wake CPU or 15V e-paper charge pump every 60s! */
            stop_during_battery_sleep = true;
            delay_ms = 3600000ULL;
        } else {
            struct tm tmv;
            bool synced = false;
            if (s_standby_active && GetLocalBrokenTime(&tmv, &synced) && synced) {
                const int sec_rem = 60 - (tmv.tm_sec % 60);
                delay_ms = static_cast<uint64_t>(sec_rem) * 1000ULL + 150ULL;
            } else {
                delay_ms = 300000ULL;
            }
        }
    } else {
        struct tm tmv;
        bool synced = false;
        const bool shows_header_clock =
            (s_overlay == OverlayView::kDeskStatusMemo) ||
            (s_primary_mode == NOTE4_MODE_MUSE && s_muse_transcript_screen && s_overlay == OverlayView::kNone);
        if (shows_header_clock && GetLocalBrokenTime(&tmv, &synced) && synced) {
            const int sec_rem = 60 - (tmv.tm_sec % 60);
            delay_ms = static_cast<uint64_t>(sec_rem) * 1000ULL + 150ULL;
        } else {
            delay_ms = 60000ULL;
        }

        if (s_ebook_voice_active && s_ebook_voice_hide_ms > 0) {
            const int64_t rem = s_ebook_voice_hide_ms - now_ms;
            const uint64_t pill_ms = (rem <= 250) ? 250ULL : static_cast<uint64_t>(rem);
            if (pill_ms < delay_ms) {
                delay_ms = pill_ms;
            }
        }
        if (s_standby_minutes > 0 && s_last_user_activity_ms > 0) {
            const int64_t stby_due =
                s_last_user_activity_ms + static_cast<int64_t>(s_standby_minutes) * 60000LL;
            const int64_t rem = stby_due - now_ms;
            const uint64_t stby_ms = (rem <= 1000) ? 1000ULL : static_cast<uint64_t>(rem);
            if (stby_ms < delay_ms) {
                delay_ms = stby_ms;
            }
        }
    }

    /* Wake precisely for active prompt timeout if one is open */
    if (s_store.HasActivePrompt()) {
        const note4::ActivePrompt prm = s_store.GetActivePrompt();
        if (prm.deadline_ms > 0) {
            const int64_t rem = prm.deadline_ms - now_ms;
            const uint64_t p_ms = (rem <= 250) ? 250ULL : static_cast<uint64_t>(rem);
            if (p_ms < delay_ms) delay_ms = p_ms;
            stop_during_battery_sleep = false;
        }
    }
    if (stop_during_battery_sleep) {
        return;
    }
    if (delay_ms < 250ULL) {
        delay_ms = 250ULL;
    }
    (void)esp_timer_start_once(s_minute_timer, delay_ms * 1000ULL);
}

void RevealTopCardOrReturnLocked(bool force_full)
{
    const int64_t now_ep = CurrentEpochNow();
    note4::InfoCard top{};
    if (s_store.TopCard(now_ep, &top)) {
        ShowRichMarkdownOverlayExLocked(top.title, top.markdown.c_str(), false,
                                        top.card_id, top.card_id, "display.card_stack", nullptr);
    } else {
        s_visible_card_id.clear();
        if (s_overlay == OverlayView::kAgentInfoCard || s_overlay == OverlayView::kPrompt) {
            s_overlay = OverlayView::kNone;
        }
        s_muse_dirty = true;
        s_visible_content_id = (s_primary_mode == NOTE4_MODE_EBOOK) ? "ebook-page" : "muse-status";
        s_visible_source_cmd = "auto_return";
        RequestReturnToActiveScreenLocked(force_full);
    }
}

void OnPeriodicTimer(void *arg)
{
    (void)arg;
    /* Never touch I2C0 / GPIO42 rail while asleep or in Standby */
    if (!muse_state_asleep() && !s_standby_active) {
        (void)note4_rtc_sync_from_system_time();
    }

    Lock();
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    bool need_redraw = false;
    bool force_full = false;

    float secs = 0.0f;
    const muse_mode_t mm = muse_state_mode(&secs);
    if (mm != MUSE_MODE_IDLE || !MusePairedReady() || CheckMuseImageShown()) {
        s_last_user_activity_ms = now_ms;
    }

    /* Check Zero-mW Standby Desk Clock entry or minute-aligned tick */
    if (!s_standby_active && s_standby_minutes > 0 &&
        MusePairedReady() && !CheckMuseImageShown() &&
        s_last_user_activity_ms > 0 &&
        (now_ms - s_last_user_activity_ms) >= static_cast<int64_t>(s_standby_minutes) * 60000LL) {
        if (s_overlay != OverlayView::kNone && s_overlay != OverlayView::kAgentInfoCard) {
            s_overlay = OverlayView::kNone;
        }
        s_standby_active = true;
        struct tm tmv;
        s_last_standby_min = GetLocalBrokenTime(&tmv, nullptr) ? tmv.tm_min : -1;
        need_redraw = true;
        force_full = true;
    } else if (s_standby_active) {
        if (!muse_state_on_battery()) {
            struct tm tmv;
            if (GetLocalBrokenTime(&tmv, nullptr) && tmv.tm_min != s_last_standby_min) {
                s_last_standby_min = tmv.tm_min;
                need_redraw = true;
            }
        }
    } else {
        static int s_last_hdr_min = -1;
        struct tm tmv;
        if (GetLocalBrokenTime(&tmv, nullptr) && tmv.tm_min != s_last_hdr_min) {
            s_last_hdr_min = tmv.tm_min;
            if (s_overlay == OverlayView::kDeskStatusMemo ||
                (s_primary_mode == NOTE4_MODE_MUSE && s_muse_transcript_screen && s_overlay == OverlayView::kNone)) {
                need_redraw = true;
            }
        }
    }

    if (s_ebook_voice_active && mm == MUSE_MODE_IDLE &&
        s_ebook_voice_hide_ms > 0 && now_ms >= s_ebook_voice_hide_ms) {
        s_ebook_voice_active = false;
        s_ebook_voice_hide_ms = 0;
        if (s_primary_mode == NOTE4_MODE_EBOOK && s_overlay == OverlayView::kNone && !s_standby_active) {
            need_redraw = true;
        }
    }

    /* Check active interactive prompt timeout & card stack TTL expiry */
    note4::DeviceEvent timeout_ev{};
    if (s_store.CheckPromptTimeout(CurrentEpochNow(), now_ms, &timeout_ev)) {
        RevealTopCardOrReturnLocked(true);
        need_redraw = false;
    } else if (s_store.PurgeExpiredCards(CurrentEpochNow()) > 0) {
        if (!s_visible_card_id.empty() && !s_store.GetCard(s_visible_card_id.c_str(), nullptr)) {
            RevealTopCardOrReturnLocked(true);
            need_redraw = false;
        } else {
            note4_board_notify_epd();
        }
    }

    if (need_redraw && note4_companion_owns_screen()) {
        RequestRenderLocked(force_full);
    }
    ArmCompanionTimerLocked();
    Unlock();
}

}  // namespace

extern "C" esp_err_t note4_companion_ensure_storage(void)
{
    if (s_storage_mounted) {
        return ESP_OK;
    }

    esp_vfs_littlefs_conf_t conf;
    std::memset(&conf, 0, sizeof(conf));
    conf.base_path = NOTE4_FILES_ROOT;
    conf.partition_label = "files";
    conf.format_if_mount_failed = true;
    conf.dont_mount = false;

    esp_err_t err = esp_vfs_littlefs_register(&conf);
    if (err == ESP_OK || err == ESP_ERR_INVALID_STATE) {
        s_storage_mounted = true;
        mkdir(NOTE4_FILES_ROOT "/books", 0755);
        mkdir(NOTE4_FILES_ROOT "/state", 0755);

        /* Also mount unused 2 MB 'apps' LittleFS partition at /books_ext (+50% book storage,
         * 6 MB total across /files + /books_ext without changing partitions_muse.csv!). */
        if (!s_ext_storage_mounted) {
            esp_vfs_littlefs_conf_t ext_conf;
            std::memset(&ext_conf, 0, sizeof(ext_conf));
            ext_conf.base_path = NOTE4_BOOKS_EXT_ROOT;
            ext_conf.partition_label = "apps";
            ext_conf.format_if_mount_failed = true;
            ext_conf.dont_mount = false;
            const esp_err_t e2 = esp_vfs_littlefs_register(&ext_conf);
            if (e2 == ESP_OK || e2 == ESP_ERR_INVALID_STATE) {
                s_ext_storage_mounted = true;
            }
        }
        return ESP_OK;
    }
    ESP_LOGE(TAG, "LittleFS mount failed on 'files': %s", esp_err_to_name(err));
    return err;
}

extern "C" bool note4_companion_has_ext_book_storage(void)
{
    return s_ext_storage_mounted;
}

extern "C" void note4_companion_sync_boot_rotation(void)
{
    nvs_handle_t h;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &h) == ESP_OK) {
        uint8_t rot = 0;
        if (nvs_get_u8(h, "rot", &rot) == ESP_OK) {
            s_rotation = static_cast<note4_rotation_t>(rot & 3U);
            (void)muse_settings_set_rotation(static_cast<int>(s_rotation));
        }
        nvs_close(h);
    }
}

extern "C" esp_err_t note4_companion_init(note4_epd_handle_t epd,
                                          note4_rotation_apply_cb_t rot_cb,
                                          note4_power_off_cb_t power_off_cb)
{
    s_epd = epd;
    s_rot_cb = rot_cb;
    s_power_off_cb = power_off_cb;
    if (!s_lock) {
        s_lock = xSemaphoreCreateRecursiveMutex();
    }
    if (!s_comp_canvas) {
        s_comp_canvas = static_cast<note4_canvas_t *>(AllocCanvasPsram());
    }
    if (!s_last_muse_canvas) {
        s_last_muse_canvas = static_cast<note4_canvas_t *>(AllocCanvasPsram());
    }
    if (!s_comp_canvas || !s_last_muse_canvas) {
        return ESP_ERR_NO_MEM;
    }

    s_last_user_activity_ms = esp_timer_get_time() / 1000LL;

    nvs_handle_t h;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &h) == ESP_OK) {
        uint8_t rot = 0, fsc = 1, utx = 1, atx = 1, mtx = 1, mlay = 0, stby = 3;
        int16_t tz = 480;
        uint32_t ch = 0, ofs = 0;
        if (nvs_get_u8(h, "rot", &rot) == ESP_OK) s_rotation = static_cast<note4_rotation_t>(rot & 3U);
        if (nvs_get_u8(h, "fscale", &fsc) == ESP_OK) s_font_scale = (fsc >= 2) ? 2 : 1;
        (void)utx;
        (void)atx;
        (void)mtx;
        s_show_user_tx = true;
        s_show_agent_tx = true;
        s_auto_tx_when_muted = true;
        if (nvs_get_u8(h, "mlay", &mlay) == ESP_OK) s_muse_transcript_screen = (mlay != 0);
        if (nvs_get_u8(h, "stby3", &stby) == ESP_OK && stby <= 60) s_standby_minutes = stby;
        uint8_t hd4g = 1;
        if (nvs_get_u8(h, "hd4g", &hd4g) == ESP_OK) s_hd_gray4_text = (hd4g != 0);
        if (nvs_get_i16(h, "tz_min", &tz) == ESP_OK && tz >= -720 && tz <= 840) s_tz_offset_min = tz;
        if (nvs_get_u32(h, "chap", &ch) == ESP_OK) s_chapter_idx = ch;
        if (nvs_get_u32(h, "ofs", &ofs) == ESP_OK) s_char_offset = ofs;

        char bpath[96] = {0};
        size_t blen = sizeof(bpath);
        if (nvs_get_str(h, "book", bpath, &blen) == ESP_OK && bpath[0] != '\0') {
            s_active_book_path = bpath;
        }
        nvs_close(h);
    }

    EnsureNote4SpeakerDspTuning();
    (void)muse_settings_set_rotation(static_cast<int>(s_rotation));
    const int boot_sleep_s = EffectiveSystemSleepSeconds();
    if (muse_settings_sleep_s() != boot_sleep_s) {
        muse_settings_set_sleep_s(boot_sleep_s);
    }

    note4_canvas_init(s_comp_canvas, s_rotation);
    note4_canvas_init(s_last_muse_canvas, s_rotation);
    SyncMuseCaptionPageSize();

    (void)note4_companion_ensure_storage();
    s_store.Init(NOTE4_FILES_ROOT "/state");
    LoadMemoFromDisk();
    LoadChatHistoryFromDisk();
    ScanLibraryFiles();
    {
        note4::InfoCard boot_top{};
        if (s_store.TopCard(CurrentEpochNow(), &boot_top) && boot_top.pinned) {
            ShowRichMarkdownOverlayExLocked(boot_top.title, boot_top.markdown.c_str(), false,
                                            boot_top.card_id, boot_top.card_id, "boot_pinned_card", nullptr);
        }
    }
    (void)note4_http_server_register_events();

    if (!s_minute_timer) {
        esp_timer_create_args_t targs;
        std::memset(&targs, 0, sizeof(targs));
        targs.callback = &OnPeriodicTimer;
        targs.arg = nullptr;
        targs.dispatch_method = ESP_TIMER_TASK;
        targs.name = "note4_tick";
        targs.skip_unhandled_events = true;
        if (esp_timer_create(&targs, &s_minute_timer) == ESP_OK) {
            Lock();
            ArmCompanionTimerLocked();
            Unlock();
        }
    }

    ESP_LOGI(TAG, "NOTE4 Companion v3.9 ready (rot=%d deg, layout=%s, tz=%+dm, stby=%um, dsp=%s)",
             note4_rotation_degrees(s_rotation),
             s_muse_transcript_screen ? "TEXT" : "FACE",
             static_cast<int>(s_tz_offset_min),
             static_cast<unsigned>(s_standby_minutes),
             s_voice_boost_on ? "ON" : "OFF");
    return ESP_OK;
}

extern "C" void note4_companion_update_power_cache(int pct, int mv, bool charging, bool full)
{
    s_bat_pct = pct;
    s_bat_mv = mv;
    s_bat_charging = charging;
    s_bat_full = full;
    if (pct != s_last_bat_drawn || charging != s_last_chg_drawn) {
        s_last_bat_drawn = pct;
        s_last_chg_drawn = charging;
        s_muse_dirty = true;
    }
}

extern "C" note4_rotation_t note4_companion_get_rotation(void)
{
    return s_rotation;
}

extern "C" void note4_companion_set_rotation(note4_rotation_t rot, bool refresh_screen)
{
    Lock();
    const note4_rotation_t next_rot = static_cast<note4_rotation_t>(rot & 3);
    const bool changed = (next_rot != s_rotation);
    s_rotation = next_rot;
    (void)muse_settings_set_rotation(static_cast<int>(s_rotation));
    s_pending_prefs_save = true;
    s_chat_doc_dirty = true;
    SyncMuseCaptionPageSize();
    if (s_book.IsOpen()) {
        s_pending_reflow_chapter = true;
    }
    if (!s_info_raw_md.empty()) {
        ReflowInfoCard();
    }
    if (changed && s_rot_cb) {
        s_rot_cb(s_rotation);
    }
    if (refresh_screen) {
        RequestReturnToActiveScreenLocked(true);
    }
    Unlock();
}

extern "C" note4_rotation_t note4_companion_cycle_rotation(bool refresh_screen)
{
    Lock();
    const note4_rotation_t next = note4_canvas_cycle_rotation(s_rotation);
    note4_companion_set_rotation(next, refresh_screen);
    Unlock();
    return next;
}

extern "C" note4_primary_mode_t note4_companion_get_mode(void)
{
    return s_primary_mode;
}

extern "C" void note4_companion_set_mode(note4_primary_mode_t mode, bool force_full_refresh)
{
    Lock();
    s_standby_active = false;
    s_last_user_activity_ms = esp_timer_get_time() / 1000LL;
    s_overlay = OverlayView::kNone;
    s_primary_mode = mode;
    if (mode == NOTE4_MODE_EBOOK) {
        s_pending_open_if_needed = true;
        RequestRenderLocked(force_full_refresh);
    } else {
        s_ebook_voice_active = false;
        s_muse_dirty = true;
        s_chat_doc_dirty = true;
        RequestReturnToActiveScreenLocked(force_full_refresh);
    }
    Unlock();
}

extern "C" void note4_companion_toggle_mode(void)
{
    Lock();
    const note4_primary_mode_t next =
        (s_primary_mode == NOTE4_MODE_MUSE) ? NOTE4_MODE_EBOOK : NOTE4_MODE_MUSE;
    note4_companion_set_mode(next, true);
    Unlock();
}

extern "C" bool note4_companion_is_active(void)
{
    return s_primary_mode == NOTE4_MODE_EBOOK;
}

extern "C" bool note4_companion_is_text_layout(void)
{
    return s_muse_transcript_screen;
}

extern "C" bool note4_companion_has_pending_render(void)
{
    return s_comp_needs_render;
}

extern "C" bool note4_companion_has_pending_work(void)
{
    return s_comp_needs_render ||
           s_pending_hide_lvgl_image ||
           s_pending_save_note ||
           s_pending_spk_dsp_save ||
           s_pending_mic_gain_save ||
           s_pending_ble_setup_apply ||
           s_pending_wifi_apply ||
           s_pending_reset_pairing ||
           s_pending_scan_library ||
           s_pending_open_book ||
           s_pending_open_if_needed ||
           s_pending_reflow_chapter ||
           s_pending_memo_save ||
           s_pending_history_save ||
           s_pending_bookmarks_save ||
           s_pending_book_save ||
           s_pending_prefs_save ||
           s_store.HasDirtyStores();
}

extern "C" uint32_t note4_companion_recommended_worker_wait_ms(void)
{
    if (note4_companion_has_pending_work()) {
        return 0;
    }
    if (s_standby_active || muse_state_asleep()) {
        return UINT32_MAX;
    }
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    uint32_t wait_ms = note4_companion_is_turn_busy() ? 150U : 2500U;

    if (s_primary_mode == NOTE4_MODE_MUSE &&
        s_muse_transcript_screen &&
        s_overlay == OverlayView::kNone &&
        s_muse_dirty) {
        const int64_t elapsed = now_ms - s_last_muse_draw_ms;
        const uint32_t rem = (elapsed >= 220) ? 20U : static_cast<uint32_t>(220 - elapsed);
        if (rem < wait_ms) wait_ms = rem;
    }
    if (s_vol_toast_until_ms > 0) {
        const int64_t rem = s_vol_toast_until_ms - now_ms;
        const uint32_t t_ms = (rem <= 30) ? 30U : static_cast<uint32_t>(std::min<int64_t>(rem, 3000));
        if (t_ms < wait_ms) wait_ms = t_ms;
    }
    if (s_muse_image_active && s_muse_image_until_ms > 0) {
        const int64_t rem = s_muse_image_until_ms - now_ms;
        const uint32_t i_ms = (rem <= 30) ? 30U : static_cast<uint32_t>(std::min<int64_t>(rem, 5000));
        if (i_ms < wait_ms) wait_ms = i_ms;
    }
    return wait_ms;
}

extern "C" bool note4_companion_is_agent_card_shown(void)
{
    return s_overlay == OverlayView::kAgentInfoCard;
}

extern "C" bool note4_companion_should_mute_pa(void)
{
    if (s_standby_active) return true;
    if (s_primary_mode != NOTE4_MODE_EBOOK) return false;
    /* Allow spoken answers when user holds OK inside eBook mode to ask about the book! */
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    if (s_ebook_voice_active || now_ms < s_ebook_audio_allow_until_ms) {
        return false;
    }
    return true;
}

extern "C" bool note4_companion_is_standby(void)
{
    return s_standby_active;
}

extern "C" bool note4_companion_enter_sleep_standby(void)
{
    Lock();
    if (s_standby_minutes == 0 ||
        !MusePairedReady() ||
        CheckMuseImageShown()) {
        ArmCompanionTimerLocked();
        Unlock();
        return false;
    }
    if (s_overlay != OverlayView::kNone && s_overlay != OverlayView::kAgentInfoCard) {
        s_overlay = OverlayView::kNone;
    }
    if (!s_standby_active) {
        s_standby_active = true;
        struct tm tmv;
        s_last_standby_min = GetLocalBrokenTime(&tmv, nullptr) ? tmv.tm_min : -1;
        RequestRenderLocked(true);
    }
    ArmCompanionTimerLocked();
    Unlock();
    return true;
}

extern "C" void note4_companion_on_system_sleep_changed(bool asleep)
{
    if (asleep) {
        if (!note4_companion_enter_sleep_standby()) {
            Lock();
            if (CONFIG_NOTE4_FEATURE_NFC_PORTAL) {
                note4_nfc_set_power(false);
            }
            ArmCompanionTimerLocked();
            Unlock();
        }
    } else {
        if (!note4_companion_wake_from_standby()) {
            Lock();
            if (CONFIG_NOTE4_FEATURE_NFC_PORTAL) {
                note4_nfc_set_power(true);
            }
            ArmCompanionTimerLocked();
            Unlock();
        }
    }
}

extern "C" void note4_companion_note_user_activity(void)
{
    s_last_user_activity_ms = esp_timer_get_time() / 1000LL;
}

extern "C" bool note4_companion_wake_from_standby(void)
{
    Lock();
    s_last_user_activity_ms = esp_timer_get_time() / 1000LL;
    if (!s_standby_active) {
        ArmCompanionTimerLocked();
        Unlock();
        return false;
    }
    s_standby_active = false;
    s_muse_dirty = true;
    s_chat_doc_dirty = true;
    if (CONFIG_NOTE4_FEATURE_NFC_PORTAL) {
        note4_nfc_set_power(true);
    }
    ArmCompanionTimerLocked();
    RequestReturnToActiveScreenLocked(true);
    Unlock();
    return true;
}

extern "C" bool note4_companion_is_turn_busy(void)
{
    float secs = 0.0f;
    const muse_mode_t mm = muse_state_mode(&secs);
    if (mm == MUSE_MODE_LISTENING || mm == MUSE_MODE_THINKING || mm == MUSE_MODE_SPEAKING) {
        return true;
    }
#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
    if (muse_subs_band_shown()) {
        return true;
    }
#endif
    return false;
}

extern "C" bool note4_companion_owns_screen(void)
{
    if (s_standby_active) {
        return true;
    }
    if (s_primary_mode == NOTE4_MODE_EBOOK) {
        return true;
    }
    if (s_overlay != OverlayView::kNone) {
        return true;
    }
    if (!MusePairedReady() || CheckMuseImageShown()) {
        return false;
    }
    return s_muse_transcript_screen;
}

extern "C" bool note4_companion_is_hd_gray4_enabled(void)
{
    return s_hd_gray4_text;
}

extern "C" bool note4_companion_is_native_menu_active(void)
{
    return false;
}

extern "C" bool note4_companion_wants_immediate_ok(void)
{
    return s_overlay != OverlayView::kNone &&
           s_overlay != OverlayView::kAgentInfoCard &&
           s_overlay != OverlayView::kPrompt;
}

extern "C" bool note4_companion_is_prompt_shown(void)
{
    return s_overlay == OverlayView::kPrompt;
}

extern "C" bool note4_companion_is_menu_open(void)
{
    switch (s_overlay) {
        case OverlayView::kMainMenu:
        case OverlayView::kTocPicker:
        case OverlayView::kBookmarks:
        case OverlayView::kLibraryPicker:
        case OverlayView::kPowerOffConfirm:
        case OverlayView::kResetPairingConfirm:
        case OverlayView::kDeskStatusMemo:
        case OverlayView::kVolumeAdjust:
            return true;
        case OverlayView::kNone:
        case OverlayView::kAgentInfoCard:
        default:
            return false;
    }
}

extern "C" bool note4_companion_is_page_scroll_mode(void)
{
    if (s_overlay == OverlayView::kAgentInfoCard) {
        return s_md_doc.pages.size() > 1;
    }
    if (s_overlay != OverlayView::kNone) {
        return false;
    }
    if (s_primary_mode == NOTE4_MODE_EBOOK) {
        return true;
    }
    Lock();
    const bool scroll = IsTextModeMultiPageScrollActiveLocked();
    Unlock();
    return scroll;
}

extern "C" bool note4_companion_should_show_user_transcript(void)
{
    return s_show_user_tx;
}

extern "C" bool note4_companion_should_show_agent_transcript(void)
{
    return IsEffectiveAgentTranscriptOn();
}

extern "C" bool note4_companion_get_face_caption(const char *live_muse_caption,
                                                 int muse_mode,
                                                 bool activity_busy,
                                                 const char *activity_text,
                                                 int max_width_px,
                                                 int max_lines,
                                                 char *out_utf8,
                                                 size_t out_cap)
{
    if (!out_utf8 || out_cap == 0) return false;
    out_utf8[0] = '\0';
    if (muse_state_asleep()) return false;

    Lock();
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    const bool show_user = s_show_user_tx;
    const bool show_agent = IsEffectiveAgentTranscriptOn();

    const std::string *latest_user = nullptr;
    const std::string *latest_agent = nullptr;
    bool latest_is_user = false;
    for (size_t i = s_chat_history.size(); i > 0; --i) {
        const auto &it = s_chat_history[i - 1];
        if (it.text.empty()) continue;
        if (!latest_user && !latest_agent) {
            latest_is_user = it.is_user;
        }
        if (it.is_user && !latest_user) {
            latest_user = &it.text;
        } else if (!it.is_user && !latest_agent) {
            latest_agent = &it.text;
        }
        if (latest_user && latest_agent) break;
    }

    auto is_noise_status_caption = [](const char *s) -> bool {
        if (!s || !s[0]) return true;
        return std::strncmp(s, "Recording", 9) == 0 ||
               std::strncmp(s, "Note sent", 9) == 0 ||
               std::strncmp(s, "You:", 4) == 0 ||
               std::strncmp(s, "you:", 4) == 0 ||
               (s[0] == '"' && s[std::strlen(s) > 0 ? std::strlen(s) - 1 : 0] == '"');
    };

    std::string chosen;
    const muse_mode_t mm = static_cast<muse_mode_t>(muse_mode);

    if (mm == MUSE_MODE_LISTENING) {
        if (show_user && s_turn_has_user_entry && latest_user && latest_is_user) {
            chosen = CleanFaceCaptionPlainText(*latest_user, "You: ");
        }
    } else if (mm == MUSE_MODE_THINKING) {
        if (s_turn_has_agent_entry && latest_agent && !latest_is_user) {
            if (show_agent) {
                chosen = CleanFaceCaptionPlainText(*latest_agent);
            }
        } else if (show_user && s_turn_has_user_entry && latest_user) {
            chosen = CleanFaceCaptionPlainText(*latest_user, "You: ");
        } else if (activity_busy && activity_text && activity_text[0] != '\0') {
            chosen = activity_text;
        }
    } else if (mm == MUSE_MODE_SPEAKING) {
        if (show_agent) {
            if (live_muse_caption && !is_noise_status_caption(live_muse_caption)) {
                /* Wi-Fi voice turn audio-paced 3/5-line page from muse_chat_turn_caption */
                chosen = CleanFaceCaptionPlainText(std::string(live_muse_caption));
            } else if (s_turn_has_agent_entry && latest_agent) {
                /* BLE phone turn / muse_subs / muted reply */
                chosen = CleanFaceCaptionPlainText(*latest_agent);
            }
        } else if (show_user && !s_turn_has_agent_entry && s_turn_has_user_entry && latest_user) {
            chosen = CleanFaceCaptionPlainText(*latest_user, "You: ");
        }
    } else if (mm == MUSE_MODE_ERROR) {
        if (live_muse_caption && live_muse_caption[0] != '\0') {
            chosen = live_muse_caption;
        }
    } else {
        /* MUSE_MODE_IDLE (or BOOT): show transient hints (volume/error), active work,
         * or linger the most recent turn's transcript for 30 s on e-paper. */
        const bool recent_turn = (s_last_tx_update_ms > 0) && ((now_ms - s_last_tx_update_ms) <= 30000LL);
        if (muse_state_hint_pending() && live_muse_caption && live_muse_caption[0] != '\0') {
            chosen = live_muse_caption;
        } else if (activity_busy && activity_text && activity_text[0] != '\0') {
            chosen = activity_text;
        } else if (recent_turn) {
            if (!latest_is_user && latest_agent) {
                if (show_agent) {
                    chosen = CleanFaceCaptionPlainText(*latest_agent);
                }
            } else if (latest_is_user && latest_user && show_user) {
                chosen = CleanFaceCaptionPlainText(*latest_user, "You: ");
            }
        } else if (live_muse_caption && !is_noise_status_caption(live_muse_caption) && show_agent) {
            chosen = CleanFaceCaptionPlainText(std::string(live_muse_caption));
        }
    }

    std::string wrapped = WrapFaceCaptionTailLocked(chosen, max_width_px, max_lines);
    Unlock();

    if (wrapped.empty()) return false;
    size_t copy_n = std::min(wrapped.size(), out_cap - 1);
    if (copy_n < wrapped.size()) {
        copy_n = PrevUtf8Boundary(wrapped, copy_n);
    }
    std::memcpy(out_utf8, wrapped.data(), copy_n);
    out_utf8[copy_n] = '\0';
    return copy_n > 0;
}

extern "C" bool note4_companion_is_image_shown(void)
{
    return CheckMuseImageShown();
}

extern "C" void note4_companion_dismiss_image(void)
{
    Lock();
    const bool was_shown = s_muse_image_active;
    s_muse_image_active = false;
    s_muse_image_until_ms = 0;
    s_muse_dirty = true;
    Unlock();

    if (was_shown) {
        muse_ui_image_hide();
    }
    Lock();
    RequestReturnToActiveScreenLocked(true);
    Unlock();
}

extern "C" void note4_companion_notify_ebook_ptt_started(void)
{
    Lock();
    s_standby_active = false;
    s_last_user_activity_ms = esp_timer_get_time() / 1000LL;
    if (s_primary_mode == NOTE4_MODE_EBOOK) {
        s_ebook_voice_active = true;
        s_ebook_voice_reply.clear();
        s_ebook_voice_hide_ms = 0;
        s_ebook_audio_allow_until_ms = s_last_user_activity_ms + 45000LL;
        RequestRenderLocked(false);
    }
    Unlock();
}

extern "C" size_t note4_companion_build_ebook_context(char *out_utf8, size_t cap)
{
    if (!out_utf8 || cap < 64) return 0;
    out_utf8[0] = '\0';
    Lock();
    if (s_primary_mode != NOTE4_MODE_EBOOK || !s_book.IsOpen() || s_book.ChapterCount() == 0) {
        Unlock();
        return 0;
    }

    const note4::EpubChapterInfo &ch_meta = s_book.ChapterMeta(s_chapter_idx);
    const std::string &txt = s_book.CachedChapterText();
    const size_t start = std::min(s_char_offset, txt.size());
    size_t excerpt_len = std::min<size_t>(680, txt.size() - start);
    while (excerpt_len > 0 &&
           (static_cast<unsigned char>(txt[start + excerpt_len]) & 0xC0U) == 0x80U) {
        --excerpt_len;
    }
    std::string excerpt = txt.substr(start, excerpt_len);
    for (char &ch : excerpt) {
        if (ch == '\r' || ch == '\n' || ch == ']') ch = ' ';
    }

    char num_hdr[64];
    std::snprintf(num_hdr, sizeof(num_hdr), "Ch %u/%u",
                  static_cast<unsigned>(s_chapter_idx + 1),
                  static_cast<unsigned>(s_book.ChapterCount()));
    char pg_hdr[64];
    std::snprintf(pg_hdr, sizeof(pg_hdr), "Pg %u/%u",
                  static_cast<unsigned>(s_page_idx + 1),
                  static_cast<unsigned>(std::max<size_t>(1, s_page_offsets.size())));
    std::string built = "[eBook Context: Reading \"";
    built.append(s_book.Title());
    built.append("\", ");
    built.append(num_hdr);
    built.append(" (\"");
    built.append(ch_meta.display_title);
    built.append("\"), ");
    built.append(pg_hdr);
    built.append(". Page excerpt: ");
    built.append(excerpt);
    built.append("]\n");
    Unlock();
    const size_t copy_n = std::min(built.size(), cap - 1);
    std::memcpy(out_utf8, built.data(), copy_n);
    out_utf8[copy_n] = '\0';
    return copy_n;
}

extern "C" void note4_companion_enter_reader(void)
{
    note4_companion_set_mode(NOTE4_MODE_EBOOK, true);
}

extern "C" void note4_companion_exit_to_muse(void)
{
    note4_companion_set_mode(NOTE4_MODE_MUSE, true);
}

extern "C" void note4_companion_adjust_volume(int delta_pct)
{
    Lock();
    s_last_user_activity_ms = esp_timer_get_time() / 1000LL;
    int cur = muse_settings_volume();
    bool spk_on = muse_settings_speaker_on();
    if (!spk_on && delta_pct > 0) {
        muse_settings_set_speaker_on(true);
        spk_on = true;
    }
    int next = std::clamp(cur + delta_pct, 0, 100);
    muse_settings_set_volume(next);
    muse_audio_set_volume(next);
    if (next == 0 && spk_on) {
        muse_settings_set_speaker_on(false);
        spk_on = false;
    } else if (next > 0 && !spk_on && delta_pct > 0) {
        muse_settings_set_speaker_on(true);
        spk_on = true;
    }

    s_vol_toast_until_ms = s_last_user_activity_ms + 2500;
    s_muse_dirty = true;
    s_chat_doc_dirty = true;

    muse_ui_show_volume_hint(spk_on ? next : 0);
    note4_board_notify_epd();
    Unlock();
}

extern "C" void note4_companion_on_user_transcript(const char *utf8_text, bool is_final)
{
    if (!utf8_text || utf8_text[0] == '\0') return;
    Lock();
    s_last_user_activity_ms = esp_timer_get_time() / 1000LL;
    WakeForActiveConversationLocked("user transcript");
    std::string stripped = StripInjectedEbookContextPrefix(utf8_text);
    std::string norm = note4::NormalizeMarkdownPreservingSyntax(
        stripped.data(), stripped.size(), NOTE4_DO_TRANSLIT);
    if (norm.empty()) {
        Unlock();
        return;
    }

    bool changed = false;
    bool reset_scroll_for_new_turn = false;
    if (!s_chat_history.empty() && s_chat_history.back().is_user &&
        (!s_chat_history.back().is_final || s_listening_turn_open ||
         s_chat_history.back().text == norm)) {
        if (s_chat_history.back().text != norm || s_chat_history.back().is_final != is_final) {
            s_chat_history.back().text = std::move(norm);
            s_chat_history.back().is_final = is_final;
            changed = true;
            if (!s_turn_has_agent_entry) {
                reset_scroll_for_new_turn = true;
            }
        }
    } else if (!s_chat_history.empty() && !s_chat_history.back().is_user &&
               !s_chat_history.back().is_final && !s_turn_has_user_entry) {
        ChatHistoryItem uitem;
        uitem.is_user = true;
        uitem.is_final = is_final;
        uitem.text = std::move(norm);
        s_chat_history.insert(s_chat_history.end() - 1, std::move(uitem));
        changed = true;
    } else {
        bool dup = false;
        for (size_t i = s_chat_history.size(); i > 0; --i) {
            if (s_chat_history[i - 1].is_user) {
                if (s_chat_history[i - 1].text == norm && s_turn_has_user_entry) {
                    dup = true;
                }
                break;
            }
        }
        if (!dup) {
            ChatHistoryItem uitem;
            uitem.is_user = true;
            uitem.is_final = is_final;
            uitem.text = std::move(norm);
            s_chat_history.push_back(std::move(uitem));
            s_turn_has_agent_entry = false;
            reset_scroll_for_new_turn = true;
            changed = true;
        }
    }

    s_turn_has_user_entry = true;
    s_last_tx_update_ms = s_last_user_activity_ms;
    if (is_final) {
        s_listening_turn_open = false;
        s_pending_history_save = true;
    }

    if (changed) {
        TrimChatHistoryLocked(!s_turn_has_agent_entry);
        if (reset_scroll_for_new_turn) {
            s_chat_user_scrolled = false;
        }
        s_chat_doc_dirty = true;
        s_muse_dirty = true;
        note4_board_notify_epd();
    }
    Unlock();
}

extern "C" void note4_companion_on_agent_message(const char *msg_id,
                                                 const char *utf8_text,
                                                 bool is_final)
{
    if (!utf8_text || utf8_text[0] == '\0') return;
    Lock();
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    s_last_user_activity_ms = now_ms;
    WakeForActiveConversationLocked("agent reply");

    std::string raw_md = note4::NormalizeMarkdownPreservingSyntax(
        utf8_text, std::strlen(utf8_text), NOTE4_DO_TRANSLIT);
    if (raw_md.empty()) {
        Unlock();
        return;
    }

    if (s_ebook_voice_active) {
        s_ebook_voice_reply = note4::FormatStructuredMarkdown(
            raw_md.data(), raw_md.size(), NOTE4_DO_TRANSLIT);
        for (char &ch : s_ebook_voice_reply) {
            if (ch == '\n' || ch == '\r') ch = ' ';
        }
        s_ebook_audio_allow_until_ms = now_ms + 30000LL;
        if (is_final) {
            s_ebook_voice_hide_ms = now_ms + 12000LL;
        }
        if (s_primary_mode == NOTE4_MODE_EBOOK && s_overlay == OverlayView::kNone) {
            s_comp_needs_render = true;
        }
    }

    const std::string id_str = (msg_id && msg_id[0] != '\0') ? std::string(msg_id) : std::string();
    int match_idx = -1;

    if (!id_str.empty()) {
        for (int i = static_cast<int>(s_chat_history.size()) - 1; i >= 0; --i) {
            if (!s_chat_history[i].is_user && s_chat_history[i].msg_id == id_str) {
                match_idx = i;
                break;
            }
        }
    }
    if (match_idx < 0 && !s_chat_history.empty() && !s_chat_history.back().is_user) {
        ChatHistoryItem &back = s_chat_history.back();
        if (back.from_ble_subs || (!back.is_final && (back.msg_id.empty() || id_str.empty()))) {
            match_idx = static_cast<int>(s_chat_history.size()) - 1;
        }
    }

    bool changed = false;
    if (match_idx >= 0) {
        ChatHistoryItem &slot = s_chat_history[static_cast<size_t>(match_idx)];
        if (!id_str.empty()) {
            slot.msg_id = id_str;
        }
        slot.from_ble_subs = false;
        if (is_final || raw_md.size() >= slot.text.size()) {
            if (slot.text != raw_md || slot.is_final != is_final) {
                slot.text = std::move(raw_md);
                slot.is_final = is_final;
                changed = true;
            }
        }
    } else {
        ChatHistoryItem aitem;
        aitem.is_user = false;
        aitem.is_final = is_final;
        aitem.from_ble_subs = false;
        aitem.msg_id = id_str;
        aitem.text = std::move(raw_md);
        s_chat_history.push_back(std::move(aitem));
        changed = true;
    }

    s_listening_turn_open = false;
    s_turn_has_agent_entry = true;
    s_last_tx_update_ms = now_ms;
    if (is_final) {
        s_pending_history_save = true;
    }
    if (changed) {
        TrimChatHistoryLocked(is_final || match_idx < 0);
        s_chat_doc_dirty = true;
        s_muse_dirty = true;
    }
    if (is_final && !s_chat_history.empty() && !s_chat_history.back().is_user) {
        MaybeAutoShowRichMarkdownLocked(s_chat_history.back().text);
    }
    if (changed) {
        note4_board_notify_epd();
    }
    Unlock();
}

extern "C" void note4_companion_on_agent_transcript(const char *utf8_text)
{
    note4_companion_on_agent_message(nullptr, utf8_text, false);
}

extern "C" void note4_companion_on_ble_subs_words(uint16_t reply_id,
                                                  uint8_t flags,
                                                  uint32_t char_offset,
                                                  const char *chunk_utf8)
{
    if (!chunk_utf8 || chunk_utf8[0] == '\0') return;
    Lock();
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    s_last_user_activity_ms = now_ms;
    WakeForActiveConversationLocked("ble live call");

    if (!s_ble_subs_have_id || reply_id != s_ble_subs_reply_id) {
        s_ble_subs_have_id = true;
        s_ble_subs_reply_id = reply_id;
        s_ble_subs_accum.clear();
        s_auto_md_shown_this_turn = false;
        if (s_overlay == OverlayView::kAgentInfoCard && s_visible_card_id.empty()) {
            s_overlay = OverlayView::kNone;
        }
    }
    if ((flags & 0x02U) != 0 && char_offset < s_ble_subs_accum.size()) {
        s_ble_subs_accum.resize(char_offset);
    }
    if (char_offset >= s_ble_subs_accum.size() || (flags & 0x02U) != 0) {
        if (s_ble_subs_accum.size() < kMaxSingleMsgBytes) {
            s_ble_subs_accum.append(chunk_utf8);
        }
    }

    if (s_ebook_voice_active) {
        s_ebook_voice_reply = note4::FormatStructuredMarkdown(
            s_ble_subs_accum.data(), s_ble_subs_accum.size(), NOTE4_DO_TRANSLIT);
        s_ebook_audio_allow_until_ms = now_ms + 25000LL;
        if ((flags & 0x01U) != 0) {
            s_ebook_voice_hide_ms = now_ms + 12000LL;
        }
        if (s_primary_mode == NOTE4_MODE_EBOOK && s_overlay == OverlayView::kNone) {
            s_comp_needs_render = true;
        }
    }

    if (!s_chat_history.empty() && !s_chat_history.back().is_user &&
        !s_chat_history.back().from_ble_subs && !s_chat_history.back().is_final) {
        Unlock();
        return;
    }

    std::string raw_md = note4::NormalizeMarkdownPreservingSyntax(
        s_ble_subs_accum.data(), s_ble_subs_accum.size(), NOTE4_DO_TRANSLIT);
    if (raw_md.empty()) {
        Unlock();
        return;
    }

    char ble_id[24];
    std::snprintf(ble_id, sizeof(ble_id), "ble-%u", static_cast<unsigned>(reply_id));
    int match_idx = -1;
    for (int i = static_cast<int>(s_chat_history.size()) - 1; i >= 0; --i) {
        if (!s_chat_history[i].is_user && s_chat_history[i].msg_id == ble_id) {
            match_idx = i;
            break;
        }
    }

    const bool is_final = (flags & 0x01U) != 0;
    if (match_idx >= 0) {
        auto &slot = s_chat_history[static_cast<size_t>(match_idx)];
        slot.text = std::move(raw_md);
        slot.is_final = slot.is_final || is_final;
    } else {
        ChatHistoryItem aitem;
        aitem.is_user = false;
        aitem.is_final = is_final;
        aitem.from_ble_subs = true;
        aitem.msg_id = ble_id;
        aitem.text = std::move(raw_md);
        s_chat_history.push_back(std::move(aitem));
    }

    s_turn_has_agent_entry = true;
    s_last_tx_update_ms = now_ms;
    if (is_final) {
        s_pending_history_save = true;
    }
    TrimChatHistoryLocked(is_final || match_idx < 0);
    if (is_final && !s_chat_history.empty() && !s_chat_history.back().is_user) {
        MaybeAutoShowRichMarkdownLocked(s_chat_history.back().text);
    }
    s_chat_doc_dirty = true;
    s_muse_dirty = true;
    note4_board_notify_epd();
    Unlock();
}

extern "C" void note4_companion_notify_muse_image(bool active, int duration_ms)
{
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    if (active) {
        Lock();
        s_last_user_activity_ms = now_ms;
        WakeForActiveConversationLocked("agent image");
        s_primary_mode = NOTE4_MODE_MUSE;
        if (s_overlay == OverlayView::kAgentInfoCard) {
            s_overlay = OverlayView::kNone;
            s_comp_needs_render = false;
            s_comp_force_full = false;
        }
        s_muse_image_active = true;
        if (duration_ms > 0) {
            s_muse_image_until_ms = now_ms + duration_ms;
        } else if (duration_ms == 0 && s_muse_image_until_ms == 0) {
            s_muse_image_until_ms = 0;
        }
        Unlock();
        note4_board_notify_epd();
    } else {
        bool need_lvgl_refresh = false;
        Lock();
        s_last_user_activity_ms = now_ms;
        const bool was_active = s_muse_image_active;
        s_muse_image_active = false;
        s_muse_image_until_ms = 0;
        s_muse_dirty = true;
        if (was_active) {
            if (note4_companion_owns_screen()) {
                s_comp_needs_render = true;
                s_comp_force_full = true;
                note4_board_notify_epd();
            } else {
                need_lvgl_refresh = true;
            }
        }
        Unlock();
        if (need_lvgl_refresh) {
            note4_board_request_lvgl_full_refresh();
        }
    }
}

extern "C" bool note4_companion_service_worker_ex(note4_canvas_t *out_canvas,
                                                  bool *out_force_full,
                                                  bool *out_enter_standby_poweroff)
{
    if (!s_comp_canvas || !out_canvas || !out_force_full) return false;
    if (out_enter_standby_poweroff) *out_enter_standby_poweroff = false;

    bool do_hide_lvgl_img = false;
    bool do_mic_gain = false;
    int mic_db = 18;
    bool do_ble_setup = false;
    bool ble_target = false;
    bool do_wifi = false;
    bool wifi_target = true;
    bool do_reset_pairing = false;

    Lock();
    if (s_pending_hide_lvgl_image) {
        s_pending_hide_lvgl_image = false;
        do_hide_lvgl_img = true;
    }
    if (s_pending_mic_gain_save) {
        s_pending_mic_gain_save = false;
        do_mic_gain = true;
        mic_db = s_pending_mic_gain_db;
    }
    if (s_pending_ble_setup_apply) {
        s_pending_ble_setup_apply = false;
        do_ble_setup = true;
        ble_target = s_pending_ble_setup_target;
    }
    if (s_pending_wifi_apply) {
        s_pending_wifi_apply = false;
        do_wifi = true;
        wifi_target = s_pending_wifi_target;
    }
    if (s_pending_reset_pairing) {
        s_pending_reset_pairing = false;
        do_reset_pairing = true;
    }
    Unlock();

    if (do_hide_lvgl_img) {
        muse_ui_image_hide();
    }
    if (do_mic_gain) {
        muse_settings_set_mic_gain(mic_db);
    }
    if (do_ble_setup) {
        muse_ble_phone_setup(ble_target);
    }
    if (do_wifi) {
        muse_settings_set_wifi_on(wifi_target);
    }
    if (do_reset_pairing) {
        muse_link_reset_setup();
        return false;
    }

    Lock();
    const int64_t now_ms = esp_timer_get_time() / 1000LL;

    /* 1. Execute deferred flash / filesystem tasks safely on epd_worker_task's internal stack */
    if (s_pending_save_note) {
        s_pending_save_note = false;
        if (note4_companion_ensure_storage() == ESP_OK) {
            FILE *fp = std::fopen(s_pending_save_note_path.c_str(), "wb");
            if (fp) {
                std::fwrite(s_pending_save_note_body.data(), 1, s_pending_save_note_body.size(), fp);
                std::fclose(fp);
            }
            ScanLibraryFiles();
            if (s_pending_save_note_open) {
                s_active_book_path = s_pending_save_note_path;
                s_pending_save_note_open = false;
                OpenActiveBookNow(true);
                s_primary_mode = NOTE4_MODE_EBOOK;
                s_overlay = OverlayView::kNone;
                s_comp_needs_render = true;
                s_comp_force_full = true;
            }
        }
        s_pending_save_note_body.clear();
    }

    if (s_pending_spk_dsp_save) {
        s_pending_spk_dsp_save = false;
        muse_spk_dsp_enable(s_voice_boost_on);
    }

    if (s_pending_scan_library) {
        s_pending_scan_library = false;
        ScanLibraryFiles();
    }
    if (s_pending_open_book) {
        const bool rst = s_pending_open_book_reset;
        s_pending_open_book = false;
        s_pending_open_book_reset = false;
        s_pending_open_if_needed = false;
        s_pending_reflow_chapter = false;
        OpenActiveBookNow(rst);
    } else if (s_pending_open_if_needed) {
        s_pending_open_if_needed = false;
        if (!s_book.IsOpen()) {
            OpenActiveBookNow(false);
        } else {
            ReflowCurrentChapter();
        }
        s_pending_reflow_chapter = false;
    } else if (s_pending_reflow_chapter) {
        s_pending_reflow_chapter = false;
        ReflowCurrentChapter();
    }

    if (s_pending_memo_save) {
        s_pending_memo_save = false;
        SaveMemoToDiskNow();
    }
    if (s_pending_history_save) {
        s_pending_history_save = false;
        SaveChatHistoryToDiskNow();
    }
    if (s_pending_bookmarks_save) {
        s_pending_bookmarks_save = false;
        if (s_book.IsOpen()) {
            SaveBookmarksToNvsNow(s_book.BookHashId());
        }
    }
    if (s_pending_book_save) {
        s_pending_book_save = false;
        s_pending_prefs_save = false;
        SaveBookProgressToNvsNow();
    } else if (s_pending_prefs_save) {
        s_pending_prefs_save = false;
        SaveCorePrefsToNvsNow();
    }
    if (s_store.HasDirtyStores()) {
        (void)s_store.FlushDirtyToDisk();
    }
    {
        note4::DeviceEvent p_ev{};
        if (s_store.CheckPromptTimeout(CurrentEpochNow(), now_ms, &p_ev)) {
            (void)s_store.FlushDirtyToDisk();
            RevealTopCardOrReturnLocked(true);
        }
    }

    /* 2. Service interrupt-detected Two-Way NT3H2111 NFC beams (zero idle I2C polling) */
#if CONFIG_NOTE4_FEATURE_NFC_PORTAL
    if (!s_standby_active && !muse_state_asleep() &&
        note4_nfc_has_pending_field_activity() &&
        (now_ms - s_last_nfc_poll_ms) >= 110) {
        s_last_nfc_poll_ms = now_ms;
        char nfc_note[320] = {0};
        if (note4_nfc_poll_incoming_ndef(nfc_note, sizeof(nfc_note))) {
            s_last_user_activity_ms = now_ms;
            s_memo_text = note4::NormalizeMarkdownPreservingSyntax(
                nfc_note, std::strlen(nfc_note), NOTE4_DO_TRANSLIT);
            SaveMemoToDiskNow();
            s_memo_banner = "NFC Note Beamed from Phone!";
            s_memo_banner_until_ms = now_ms + 8000LL;
            s_memo_cursor = 0;
            s_overlay = OverlayView::kDeskStatusMemo;
            s_comp_needs_render = true;
            s_comp_force_full = false;
        }
    }
#endif

    /* 3. Check timed image expiry and native menu auto-close */
    bool img_expired = false;
    (void)CheckMuseImageShown(&img_expired);
    if (img_expired) {
        RequestReturnToActiveScreenLocked(true);
    }

    /* 4. Track pairing transitions & live Muse mode transitions */
    static int s_last_paired_state = -1;
    const int cur_paired = MusePairedReady() ? 1 : 0;
    if (cur_paired != s_last_paired_state) {
        const bool was_paired = (s_last_paired_state == 1);
        s_last_paired_state = cur_paired;
        s_muse_dirty = true;
        if (was_paired && cur_paired == 0 && s_rot_cb) {
            s_rot_cb(s_rotation);
        }
    }

    float secs = 0.0f;
    const int cur_mode = static_cast<int>(muse_state_mode(&secs));
    if (cur_mode != s_last_muse_mode) {
        s_last_user_activity_ms = now_ms;
        if (cur_mode == static_cast<int>(MUSE_MODE_LISTENING) ||
            cur_mode == static_cast<int>(MUSE_MODE_THINKING) ||
            cur_mode == static_cast<int>(MUSE_MODE_SPEAKING)) {
            WakeForActiveConversationLocked("voice turn");
        } else if (s_standby_active && cur_mode != static_cast<int>(MUSE_MODE_IDLE)) {
            s_standby_active = false;
            if (CONFIG_NOTE4_FEATURE_NFC_PORTAL) note4_nfc_set_power(true);
        }
        if (cur_mode == static_cast<int>(MUSE_MODE_LISTENING) &&
            s_last_muse_mode != static_cast<int>(MUSE_MODE_LISTENING)) {
            for (auto &it : s_chat_history) {
                it.is_final = true;
            }
            s_listening_turn_open = true;
            s_turn_has_user_entry = false;
            s_turn_has_agent_entry = false;
            s_auto_md_shown_this_turn = false;
            s_chat_user_scrolled = false;
            s_chat_doc_dirty = true;
        } else if (cur_mode == static_cast<int>(MUSE_MODE_THINKING) &&
                   s_last_muse_mode == static_cast<int>(MUSE_MODE_IDLE)) {
            /* Phone/remote-initiated turn without local PTT listening phase */
            s_turn_has_agent_entry = false;
            s_auto_md_shown_this_turn = false;
            s_chat_doc_dirty = true;
        } else if (cur_mode == static_cast<int>(MUSE_MODE_IDLE) &&
                   s_last_muse_mode != static_cast<int>(MUSE_MODE_IDLE)) {
            bool finalized_any = false;
            for (auto &it : s_chat_history) {
                if (!it.is_final) {
                    it.is_final = true;
                    finalized_any = true;
                }
            }
            s_listening_turn_open = false;
            if (finalized_any) {
                s_pending_history_save = true;
                if (s_turn_has_agent_entry && !s_chat_history.empty() && !s_chat_history.back().is_user) {
                    MaybeAutoShowRichMarkdownLocked(s_chat_history.back().text);
                }
                if (s_hd_gray4_text && !s_auto_md_shown_this_turn) {
                    note4_board_arm_hd_settle(520);
                }
            }
            if (s_ebook_voice_active && s_ebook_voice_hide_ms == 0) {
                s_ebook_voice_hide_ms = now_ms + 12000LL;
                s_ebook_audio_allow_until_ms = now_ms + 4000LL;
            }
            s_chat_doc_dirty = true;
        } else {
            s_chat_doc_dirty = true;
        }
        s_last_muse_mode = cur_mode;
        s_muse_dirty = true;
        if (s_primary_mode == NOTE4_MODE_EBOOK && s_ebook_voice_active) {
            s_comp_needs_render = true;
        }
    }

    const int vol = muse_settings_volume();
    const bool spk = muse_settings_speaker_on();
    if (vol != s_last_vol_drawn || spk != s_last_spk_drawn) {
        s_last_vol_drawn = vol;
        s_last_spk_drawn = spk;
        s_muse_dirty = true;
    }

    if (s_vol_toast_until_ms > 0 && now_ms >= s_vol_toast_until_ms) {
        s_vol_toast_until_ms = 0;
        s_chat_doc_dirty = true;
        s_muse_dirty = true;
    }

    static char s_cap_buf[512];
    s_cap_buf[0] = '\0';
    uint32_t ver = 0;
    if (muse_state_caption(s_cap_buf, sizeof(s_cap_buf), &ver) && ver != s_last_caption_ver) {
        s_last_caption_ver = ver;
        if (s_cap_buf[0] != '\0') {
            if (std::strncmp(s_cap_buf, "You: ", 5) == 0) {
                note4_companion_on_user_transcript(s_cap_buf + 5, true);
            }
            if (note4_companion_owns_screen()) {
                muse_state_caption_shown();
            }
        }
    }

    if (!note4_companion_owns_screen()) {
        s_comp_needs_render = false;
        s_comp_force_full = false;
        Unlock();
        return false;
    }

    const bool auto_muse_due =
        (!s_standby_active &&
         s_primary_mode == NOTE4_MODE_MUSE &&
         s_overlay == OverlayView::kNone &&
         s_muse_dirty &&
         (now_ms - s_last_muse_draw_ms) >= 220);

    if (!s_comp_needs_render && !auto_muse_due) {
        Unlock();
        return false;
    }

    const bool first_boot_draw =
        (!s_standby_active &&
         s_primary_mode == NOTE4_MODE_MUSE &&
         s_overlay == OverlayView::kNone &&
         s_last_muse_draw_ms == 0);

    RenderCanvasLocked();
    std::memcpy(out_canvas, s_comp_canvas, sizeof(note4_canvas_t));
    *out_force_full = s_comp_force_full || first_boot_draw;
    if (out_enter_standby_poweroff) {
        *out_enter_standby_poweroff = s_standby_active;
    }
    if (s_standby_active && CONFIG_NOTE4_FEATURE_NFC_PORTAL) {
        note4_nfc_set_power(false);
    }
    s_comp_needs_render = false;
    s_comp_force_full = false;
    Unlock();
    return true;
}

extern "C" bool note4_companion_service_worker(note4_canvas_t *out_canvas, bool *out_force_full)
{
    return note4_companion_service_worker_ex(out_canvas, out_force_full, nullptr);
}

extern "C" void note4_companion_poll_muse_transcript(void)
{
}

extern "C" bool note4_agent_show_markdown(const char *title,
                                          const char *markdown_utf8,
                                          bool save_memo)
{
    if (!markdown_utf8 || markdown_utf8[0] == '\0') return false;
    muse_input_wake("agent markdown");
    muse_state_set_asleep(false);
    muse_state_poke();

    Lock();
    std::string norm = note4::NormalizeMarkdownPreservingSyntax(
        markdown_utf8, std::strlen(markdown_utf8), NOTE4_DO_TRANSLIT);
    if (norm.empty()) {
        norm = markdown_utf8;
    }
    ShowRichMarkdownOverlayLocked(title, norm.c_str(), save_memo);
    Unlock();
    return true;
}

extern "C" bool note4_agent_show_text(const char *title, const char *text, bool save_memo)
{
    return note4_agent_show_markdown(title, text, save_memo);
}

extern "C" void note4_agent_clear_overlay(void)
{
    Lock();
    if (s_overlay == OverlayView::kAgentInfoCard) {
        s_overlay = OverlayView::kNone;
        s_muse_dirty = true;
        RequestReturnToActiveScreenLocked(true);
    }
    Unlock();
}

extern "C" bool note4_agent_set_mode(const char *mode_str)
{
    if (!mode_str) return false;
    if (strncasecmp(mode_str, "ebook", 5) == 0 ||
        strncasecmp(mode_str, "book", 4) == 0 ||
        strncasecmp(mode_str, "reader", 6) == 0) {
        note4_companion_set_mode(NOTE4_MODE_EBOOK, true);
        return true;
    }
    if (strncasecmp(mode_str, "muse", 4) == 0 ||
        strncasecmp(mode_str, "voice", 5) == 0 ||
        strncasecmp(mode_str, "chat", 4) == 0) {
        note4_companion_set_mode(NOTE4_MODE_MUSE, true);
        return true;
    }
    return false;
}

extern "C" bool note4_agent_get_ebook_page(char *out_title, size_t title_cap,
                                           char *out_chapter, size_t chap_cap,
                                           int *out_ch_idx, int *out_ch_total,
                                           int *out_pg_idx, int *out_pg_total,
                                           char *out_excerpt, size_t excerpt_cap)
{
    Lock();
    if (!s_book.IsOpen() || s_book.ChapterCount() == 0) {
        Unlock();
        return false;
    }
    if (out_title && title_cap > 0) {
        const size_t n = std::min(s_book.Title().size(), title_cap - 1);
        std::memcpy(out_title, s_book.Title().data(), n);
        out_title[n] = '\0';
    }
    const note4::EpubChapterInfo &ch_meta = s_book.ChapterMeta(s_chapter_idx);
    if (out_chapter && chap_cap > 0) {
        const size_t n = std::min(ch_meta.display_title.size(), chap_cap - 1);
        std::memcpy(out_chapter, ch_meta.display_title.data(), n);
        out_chapter[n] = '\0';
    }
    if (out_ch_idx) *out_ch_idx = static_cast<int>(s_chapter_idx + 1);
    if (out_ch_total) *out_ch_total = static_cast<int>(s_book.ChapterCount());
    if (out_pg_idx) *out_pg_idx = static_cast<int>(s_page_idx + 1);
    if (out_pg_total) *out_pg_total = static_cast<int>(std::max<size_t>(1, s_page_offsets.size()));

    if (out_excerpt && excerpt_cap > 0) {
        const std::string &txt = s_book.CachedChapterText();
        const size_t start = std::min(s_char_offset, txt.size());
        const note4::PageMetrics m = CurrentReaderMetrics();
        std::vector<note4::TextLineSpan> lines;
        const size_t end_ofs = note4::WrapSinglePage(txt, start, m, &lines);
        size_t len = (end_ofs > start) ? (end_ofs - start) : std::min<size_t>(800, txt.size() - start);
        if (len >= excerpt_cap) {
            len = excerpt_cap - 1;
            while (len > 0 && (static_cast<unsigned char>(txt[start + len]) & 0xC0U) == 0x80U) {
                --len;
            }
        }
        std::memcpy(out_excerpt, txt.data() + start, len);
        out_excerpt[len] = '\0';
    }
    Unlock();
    return true;
}

extern "C" bool note4_agent_save_ebook_note(const char *title,
                                            const char *markdown_utf8,
                                            bool open_in_reader,
                                            char *out_saved_path,
                                            size_t path_cap)
{
    if (!markdown_utf8 || markdown_utf8[0] == '\0') return false;
    Lock();
    s_standby_active = false;
    s_last_user_activity_ms = esp_timer_get_time() / 1000LL;
    QueueSaveNoteLocked(title, markdown_utf8, open_in_reader, out_saved_path, path_cap);
    Unlock();
    return true;
}

extern "C" size_t note4_agent_get_memo(char *out_utf8, size_t cap)
{
    if (!out_utf8 || cap == 0) return 0;
    Lock();
    size_t n = std::min(s_memo_text.size(), cap - 1);
    while (n < s_memo_text.size() && n > 0 &&
           (static_cast<unsigned char>(s_memo_text[n]) & 0xC0U) == 0x80U) {
        --n;
    }
    std::memcpy(out_utf8, s_memo_text.data(), n);
    out_utf8[n] = '\0';
    Unlock();
    return n;
}

extern "C" bool note4_agent_update_memo(const char *markdown_utf8,
                                        bool append,
                                        bool show_on_screen)
{
    if (!markdown_utf8) return false;
    Lock();
    s_standby_active = false;
    s_last_user_activity_ms = esp_timer_get_time() / 1000LL;
    if (CONFIG_NOTE4_FEATURE_NFC_PORTAL) note4_nfc_set_power(true);

    std::string norm = note4::NormalizeMarkdownPreservingSyntax(
        markdown_utf8, std::strlen(markdown_utf8), NOTE4_DO_TRANSLIT);
    if (append && !s_memo_text.empty() && !norm.empty()) {
        s_memo_text.append("\n");
        s_memo_text.append(norm);
    } else {
        s_memo_text = std::move(norm);
    }
    if (s_memo_text.size() > 3072) {
        s_memo_text.resize(3072);
    }
    s_pending_memo_save = true;
    s_memo_cursor = 0;
    s_muse_dirty = true;
    if (show_on_screen) {
        s_overlay = OverlayView::kDeskStatusMemo;
        RequestRenderLocked(false);
    } else if (s_overlay == OverlayView::kDeskStatusMemo) {
        RequestRenderLocked(false);
    } else {
        note4_board_notify_epd();
    }
    Unlock();
    return true;
}

extern "C" bool note4_companion_dispatch_event(note4_ui_event_t ev)
{
    Lock();
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    s_last_user_activity_ms = now_ms;

    if (s_standby_active) {
        Unlock();
        (void)note4_companion_wake_from_standby();
        return true;
    }

    /* 1. Global Hold UP + OK chord: opens Unified Menu (or closes any open menu/sub-menu) */
    if (ev == NOTE4_EV_MENU_CHORD) {
        if (s_overlay == OverlayView::kPrompt) {
            note4::DeviceEvent dev{};
            (void)s_store.ResolveActivePrompt("menu_dismissed", -1, CurrentEpochNow(), now_ms, &dev);
        }
        muse_menu_close();
        if (note4_companion_is_menu_open()) {
            s_overlay = OverlayView::kNone;
            s_menu_page = MenuPage::kRoot;
            s_muse_dirty = true;
            RequestReturnToActiveScreenLocked(s_hd_gray4_text);
        } else {
            s_overlay = OverlayView::kMainMenu;
            s_menu_page = MenuPage::kRoot;
            s_menu_cursor = 0;
            s_root_menu_cursor = 0;
            BuildMainMenuEntries();
            RequestRenderLocked(s_hd_gray4_text);
        }
        Unlock();
        return true;
    }

    /* 2. Global Double-Click OK: switches between Muse Mode and eBook Mode */
    if (ev == NOTE4_EV_OK_DOUBLE) {
        if (s_overlay == OverlayView::kPrompt) {
            note4::DeviceEvent dev{};
            (void)s_store.ResolveActivePrompt("mode_switch", -1, CurrentEpochNow(), now_ms, &dev);
        }
        muse_menu_close();
        const note4_primary_mode_t next =
            (s_primary_mode == NOTE4_MODE_MUSE) ? NOTE4_MODE_EBOOK : NOTE4_MODE_MUSE;
        note4_companion_set_mode(next, true);
        Unlock();
        return true;
    }

    /* 3. If an Agent-pushed LVGL image is covering Muse mode, single OK dismisses it */
    if (s_overlay == OverlayView::kNone &&
        s_primary_mode == NOTE4_MODE_MUSE &&
        CheckMuseImageShown() &&
        ev == NOTE4_EV_OK_CLICK) {
        Unlock();
        note4_companion_dismiss_image();
        return true;
    }

    /* 4. Handle active Overlay Views */
    if (s_overlay != OverlayView::kNone) {
        switch (s_overlay) {
            case OverlayView::kMainMenu: {
                BuildMainMenuEntries();
                const size_t cnt = s_menu_entries.size();
                if (cnt == 0) break;
                if (ev == NOTE4_EV_UP_STEP) {
                    s_menu_cursor = (s_menu_cursor == 0) ? (cnt - 1) : (s_menu_cursor - 1);
                    RequestRenderLocked(false);
                } else if (ev == NOTE4_EV_DOWN_STEP) {
                    s_menu_cursor = (s_menu_cursor + 1) % cnt;
                    RequestRenderLocked(false);
                } else if (ev == NOTE4_EV_OK_CLICK) {
                    const MenuAction act = s_menu_entries[s_menu_cursor].action;
                    switch (act) {
                        case MenuAction::kBackToRoot:
                            s_menu_page = MenuPage::kRoot;
                            s_menu_cursor = s_root_menu_cursor;
                            BuildMainMenuEntries();
                            RequestRenderLocked(s_hd_gray4_text);
                            break;
                        case MenuAction::kOpenSubChatBooks:
                            s_root_menu_cursor = s_menu_cursor;
                            s_menu_page = MenuPage::kChatBooks;
                            BuildMainMenuEntries();
                            s_menu_cursor = std::min<size_t>(1, s_menu_entries.size() - 1);
                            RequestRenderLocked(s_hd_gray4_text);
                            break;
                        case MenuAction::kOpenSubReading:
                            s_root_menu_cursor = s_menu_cursor;
                            s_menu_page = MenuPage::kReading;
                            BuildMainMenuEntries();
                            s_menu_cursor = std::min<size_t>(1, s_menu_entries.size() - 1);
                            RequestRenderLocked(s_hd_gray4_text);
                            break;
                        case MenuAction::kOpenSubAudio:
                            s_root_menu_cursor = s_menu_cursor;
                            s_menu_page = MenuPage::kAudio;
                            BuildMainMenuEntries();
                            s_menu_cursor = std::min<size_t>(1, s_menu_entries.size() - 1);
                            RequestRenderLocked(s_hd_gray4_text);
                            break;
                        case MenuAction::kOpenSubDisplay:
                            s_root_menu_cursor = s_menu_cursor;
                            s_menu_page = MenuPage::kDisplay;
                            BuildMainMenuEntries();
                            s_menu_cursor = std::min<size_t>(1, s_menu_entries.size() - 1);
                            RequestRenderLocked(s_hd_gray4_text);
                            break;
                        case MenuAction::kOpenSubPairing:
                            s_root_menu_cursor = s_menu_cursor;
                            s_menu_page = MenuPage::kPairing;
                            BuildMainMenuEntries();
                            s_menu_cursor = std::min<size_t>(1, s_menu_entries.size() - 1);
                            RequestRenderLocked(s_hd_gray4_text);
                            break;
                        case MenuAction::kSwitchMode: {
                            s_menu_page = MenuPage::kRoot;
                            const note4_primary_mode_t next =
                                (s_primary_mode == NOTE4_MODE_MUSE) ? NOTE4_MODE_EBOOK : NOTE4_MODE_MUSE;
                            note4_companion_set_mode(next, true);
                            Unlock();
                            return true;
                        }
                        case MenuAction::kToc:
                            s_overlay = OverlayView::kTocPicker;
                            s_menu_cursor = s_chapter_idx;
                            RequestRenderLocked(s_hd_gray4_text);
                            break;
                        case MenuAction::kBookmarks:
                            s_overlay = OverlayView::kBookmarks;
                            s_menu_cursor = 0;
                            RequestRenderLocked(s_hd_gray4_text);
                            break;
                        case MenuAction::kLibrary:
                            s_overlay = OverlayView::kLibraryPicker;
                            s_menu_cursor = 0;
                            s_pending_scan_library = true;
                            RequestRenderLocked(s_hd_gray4_text);
                            break;
                        case MenuAction::kFontScale:
                            s_font_scale = (s_font_scale == 1) ? 2 : 1;
                            s_pending_reflow_chapter = true;
                            s_pending_prefs_save = true;
                            RequestRenderLocked(s_hd_gray4_text);
                            break;
                        case MenuAction::kVolumeAdjust:
                            s_overlay = OverlayView::kVolumeAdjust;
                            RequestRenderLocked(s_hd_gray4_text);
                            break;
                        case MenuAction::kVoiceBoostToggle:
                            s_voice_boost_on = !s_voice_boost_on;
                            s_pending_spk_dsp_save = true;
                            RequestRenderLocked(false);
                            break;
                        case MenuAction::kMicGainStep: {
                            static constexpr int kGainSteps[] = { 0, 6, 12, 18, 24, 30, 36 };
                            constexpr size_t kNumGains = sizeof(kGainSteps) / sizeof(kGainSteps[0]);
                            const int cur = s_pending_mic_gain_save ? s_pending_mic_gain_db : muse_settings_mic_gain();
                            int next_db = kGainSteps[0];
                            for (size_t i = 0; i < kNumGains; ++i) {
                                if (kGainSteps[i] > cur) {
                                    next_db = kGainSteps[i];
                                    break;
                                }
                            }
                            s_pending_mic_gain_db = next_db;
                            s_pending_mic_gain_save = true;
                            RequestRenderLocked(false);
                            break;
                        }
                        case MenuAction::kSaveReplyToBooks: {
                            std::string t, md;
                            if (HasSavableAssistantReplyLocked(&t, &md)) {
                                QueueSaveNoteLocked(t.c_str(), md.c_str(), false, nullptr, 0);
                                s_saved_badge_until_ms = now_ms + 3000LL;
                                RequestRenderLocked(false);
                            }
                            break;
                        }
                        case MenuAction::kClearChatHistory:
                            if (!s_chat_history.empty()) {
                                s_chat_history.clear();
                                s_chat_md_doc.lines.clear();
                                s_chat_md_doc.pages.clear();
                                s_chat_page_idx = 0;
                                s_chat_user_scrolled = false;
                                s_chat_doc_dirty = true;
                                s_pending_history_save = true;
                                s_muse_dirty = true;
                                BuildMainMenuEntries();
                                RequestRenderLocked(false);
                            }
                            break;
                        case MenuAction::kRotateScreen: {
                            const note4_rotation_t next_rot = note4_canvas_cycle_rotation(s_rotation);
                            note4_companion_set_rotation(next_rot, true);
                            break;
                        }
                        case MenuAction::kDeskStatusMemo:
                            s_root_menu_cursor = s_menu_cursor;
                            s_memo_cursor = 0;
                            s_memo_page_idx = 0;
                            s_overlay = OverlayView::kDeskStatusMemo;
                            RequestRenderLocked(s_hd_gray4_text);
                            break;
                        case MenuAction::kStandbyTimeout: {
                            size_t cur_i = 0;
                            for (size_t i = 0; i < kNumStandbyOptions; ++i) {
                                if (kStandbyOptionsMin[i] == s_standby_minutes) {
                                    cur_i = i;
                                    break;
                                }
                            }
                            s_standby_minutes = kStandbyOptionsMin[(cur_i + 1) % kNumStandbyOptions];
                            s_pending_prefs_save = true;
                            ArmCompanionTimerLocked();
                            RequestRenderLocked(false);
                            break;
                        }
                        case MenuAction::kTimezoneOffset: {
                            size_t cur_i = 0;
                            int best_diff = 10000;
                            for (size_t i = 0; i < kNumTzPresets; ++i) {
                                const int d = std::abs(static_cast<int>(kTzPresetsMin[i]) -
                                                       static_cast<int>(s_tz_offset_min));
                                if (d < best_diff) {
                                    best_diff = d;
                                    cur_i = i;
                                }
                            }
                            s_tz_offset_min = kTzPresetsMin[(cur_i + 1) % kNumTzPresets];
                            s_pending_prefs_save = true;
                            RequestRenderLocked(false);
                            break;
                        }
                        case MenuAction::kHdGray4Toggle:
                            s_hd_gray4_text = !s_hd_gray4_text;
                            s_pending_prefs_save = true;
                            RequestRenderLocked(s_hd_gray4_text);
                            break;
                        case MenuAction::kCleanEink:
                            s_overlay = OverlayView::kNone;
                            s_menu_page = MenuPage::kRoot;
                            s_muse_dirty = true;
                            RequestReturnToActiveScreenLocked(true);
                            break;
                        case MenuAction::kLiveCallToggle: {
#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
                            if (muse_call_supported()) {
                                const bool was_active = muse_call_active();
                                if (was_active || muse_call_available()) {
                                    s_overlay = OverlayView::kNone;
                                    s_menu_page = MenuPage::kRoot;
                                    s_primary_mode = NOTE4_MODE_MUSE;
                                    s_muse_transcript_screen = false;
                                    SyncMuseCaptionPageSize();
                                    s_muse_dirty = true;
                                    if (was_active) {
                                        muse_call_end_from("menu");
                                    } else {
                                        muse_call_start_from("menu");
                                    }
                                    RequestReturnToActiveScreenLocked(true);
                                }
                            }
#endif
                            break;
                        }
                        case MenuAction::kPhoneBleToggle: {
                            const bool cur = s_pending_ble_setup_apply ? s_pending_ble_setup_target : muse_settings_ble_on();
                            s_pending_ble_setup_target = !cur;
                            s_pending_ble_setup_apply = true;
                            RequestRenderLocked(false);
                            break;
                        }
                        case MenuAction::kWifiToggle: {
                            const bool cur = s_pending_wifi_apply ? s_pending_wifi_target : muse_settings_wifi_on();
                            s_pending_wifi_target = !cur;
                            s_pending_wifi_apply = true;
                            RequestRenderLocked(false);
                            break;
                        }
                        case MenuAction::kResetPairingAsk:
                            s_overlay = OverlayView::kResetPairingConfirm;
                            RequestRenderLocked(s_hd_gray4_text);
                            break;
                        case MenuAction::kPowerOff:
                            s_root_menu_cursor = s_menu_cursor;
                            s_overlay = OverlayView::kPowerOffConfirm;
                            RequestRenderLocked(s_hd_gray4_text);
                            break;
                        case MenuAction::kCloseMenu:
                        default:
                            s_overlay = OverlayView::kNone;
                            s_menu_page = MenuPage::kRoot;
                            s_muse_dirty = true;
                            RequestReturnToActiveScreenLocked(s_hd_gray4_text);
                            break;
                    }
                }
                Unlock();
                return true;
            }

            case OverlayView::kVolumeAdjust: {
                const bool portrait = (s_rotation == NOTE4_ROT_90 || s_rotation == NOTE4_ROT_270);
                if (ev == NOTE4_EV_UP_STEP) {
                    note4_companion_adjust_volume(portrait ? -5 : +5);
                    RequestRenderLocked(false);
                } else if (ev == NOTE4_EV_DOWN_STEP) {
                    note4_companion_adjust_volume(portrait ? +5 : -5);
                    RequestRenderLocked(false);
                } else if (ev == NOTE4_EV_OK_CLICK) {
                    s_overlay = OverlayView::kMainMenu;
                    s_menu_page = MenuPage::kAudio;
                    s_menu_cursor = 1;
                    RequestRenderLocked(s_hd_gray4_text);
                }
                Unlock();
                return true;
            }

            case OverlayView::kPowerOffConfirm: {
                if (ev == NOTE4_EV_OK_CLICK) {
                    Unlock();
                    if (s_power_off_cb) {
                        s_power_off_cb();
                    }
                    return true;
                }
                s_overlay = OverlayView::kMainMenu;
                s_menu_page = MenuPage::kRoot;
                s_menu_cursor = s_root_menu_cursor;
                RequestRenderLocked(s_hd_gray4_text);
                Unlock();
                return true;
            }

            case OverlayView::kResetPairingConfirm: {
                if (ev == NOTE4_EV_OK_CLICK) {
                    s_pending_reset_pairing = true;
                    s_overlay = OverlayView::kNone;
                    s_menu_page = MenuPage::kRoot;
                    note4_board_notify_epd();
                    Unlock();
                    return true;
                }
                s_overlay = OverlayView::kMainMenu;
                s_menu_page = MenuPage::kPairing;
                BuildMainMenuEntries();
                s_menu_cursor = s_menu_entries.empty() ? 0 : (s_menu_entries.size() - 1);
                RequestRenderLocked(s_hd_gray4_text);
                Unlock();
                return true;
            }

            case OverlayView::kPrompt: {
                if (ev == NOTE4_EV_UP_STEP) {
                    (void)s_store.MovePromptSelection(-1, nullptr);
                    RequestRenderLocked(false);
                } else if (ev == NOTE4_EV_DOWN_STEP) {
                    (void)s_store.MovePromptSelection(+1, nullptr);
                    RequestRenderLocked(false);
                } else if (ev == NOTE4_EV_OK_CLICK) {
                    const note4::ActivePrompt prm = s_store.GetActivePrompt();
                    note4::DeviceEvent dev{};
                    (void)s_store.ResolveActivePrompt("button_ok", prm.selected_index,
                                                      CurrentEpochNow(), now_ms, &dev);
                    ArmCompanionTimerLocked();
                    RevealTopCardOrReturnLocked(true);
                }
                Unlock();
                return true;
            }

            case OverlayView::kAgentInfoCard: {
                const size_t total = std::max<size_t>(1, s_md_doc.pages.size());
                if (ev == NOTE4_EV_OK_CLICK) {
                    s_visible_card_id.clear();
                    s_overlay = OverlayView::kNone;
                    s_muse_dirty = true;
                    s_visible_content_id = "muse-status";
                    s_visible_source_cmd = "button_dismiss";
                    RequestReturnToActiveScreenLocked(true);
                } else if (ev == NOTE4_EV_UP_STEP) {
                    if (total > 1 && s_info_page_idx > 0) {
                        s_info_page_idx--;
                        RequestPageTurnRenderLocked(now_ms);
                    } else if (total <= 1) {
                        const bool portrait = (s_rotation == NOTE4_ROT_90 || s_rotation == NOTE4_ROT_270);
                        note4_companion_adjust_volume(portrait ? -5 : +5);
                    }
                } else if (ev == NOTE4_EV_DOWN_STEP) {
                    if (total > 1 && s_info_page_idx + 1 < total) {
                        s_info_page_idx++;
                        RequestPageTurnRenderLocked(now_ms);
                    } else if (total <= 1) {
                        const bool portrait = (s_rotation == NOTE4_ROT_90 || s_rotation == NOTE4_ROT_270);
                        note4_companion_adjust_volume(portrait ? +5 : -5);
                    }
                }
                Unlock();
                return true;
            }

            case OverlayView::kTocPicker: {
                const size_t total = s_book.ChapterCount() + 1;
                if (ev == NOTE4_EV_UP_STEP) {
                    s_menu_cursor = (s_menu_cursor == 0) ? (total - 1) : (s_menu_cursor - 1);
                    RequestRenderLocked(false);
                } else if (ev == NOTE4_EV_DOWN_STEP) {
                    s_menu_cursor = (s_menu_cursor + 1) % total;
                    RequestRenderLocked(false);
                } else if (ev == NOTE4_EV_OK_CLICK) {
                    if (s_menu_cursor < s_book.ChapterCount()) {
                        s_chapter_idx = s_menu_cursor;
                        s_char_offset = 0;
                        s_pending_reflow_chapter = true;
                        s_pending_book_save = true;
                        s_overlay = OverlayView::kNone;
                        RequestRenderLocked(true);
                    } else {
                        s_overlay = OverlayView::kMainMenu;
                        s_menu_page = MenuPage::kReading;
                        s_menu_cursor = 2;
                        RequestRenderLocked(s_hd_gray4_text);
                    }
                }
                Unlock();
                return true;
            }

            case OverlayView::kBookmarks: {
                const size_t has_clear = s_bookmarks.empty() ? 0 : 1;
                const size_t total = 1 + s_bookmarks.size() + has_clear + 1;
                if (ev == NOTE4_EV_UP_STEP) {
                    s_menu_cursor = (s_menu_cursor == 0) ? (total - 1) : (s_menu_cursor - 1);
                    RequestRenderLocked(false);
                } else if (ev == NOTE4_EV_DOWN_STEP) {
                    s_menu_cursor = (s_menu_cursor + 1) % total;
                    RequestRenderLocked(false);
                } else if (ev == NOTE4_EV_OK_CLICK) {
                    if (s_menu_cursor == 0 && s_book.IsOpen()) {
                        BookmarkRecord bm{};
                        bm.chapter = static_cast<uint16_t>(s_chapter_idx);
                        bm.char_offset = static_cast<uint32_t>(s_char_offset);
                        const std::string &txt = s_book.CachedChapterText();
                        size_t p = std::min(s_char_offset, txt.size());
                        std::string snippet = txt.substr(p, 22);
                        for (char &ch : snippet) {
                            if (ch == '\n' || ch == '\r') ch = ' ';
                        }
                        std::snprintf(bm.label, sizeof(bm.label), "%s",
                                      snippet.empty() ? "Start" : snippet.c_str());
                        if (s_bookmarks.size() >= kMaxBookmarks) {
                            s_bookmarks.erase(s_bookmarks.begin());
                        }
                        s_bookmarks.push_back(bm);
                        s_pending_bookmarks_save = true;
                        RequestRenderLocked(false);
                    } else if (s_menu_cursor >= 1 && s_menu_cursor <= s_bookmarks.size()) {
                        const BookmarkRecord &bm = s_bookmarks[s_menu_cursor - 1];
                        s_chapter_idx = bm.chapter < s_book.ChapterCount() ? bm.chapter : 0;
                        s_char_offset = bm.char_offset;
                        s_pending_reflow_chapter = true;
                        s_pending_book_save = true;
                        s_overlay = OverlayView::kNone;
                        RequestRenderLocked(true);
                    } else if (has_clear && s_menu_cursor == 1 + s_bookmarks.size()) {
                        s_bookmarks.clear();
                        s_pending_bookmarks_save = true;
                        s_menu_cursor = 0;
                        RequestRenderLocked(false);
                    } else {
                        s_overlay = OverlayView::kMainMenu;
                        s_menu_page = MenuPage::kReading;
                        s_menu_cursor = 3;
                        RequestRenderLocked(s_hd_gray4_text);
                    }
                }
                Unlock();
                return true;
            }

            case OverlayView::kLibraryPicker: {
                const size_t list_cnt = s_library_paths.empty() ? 1 : s_library_paths.size();
                const size_t total = list_cnt + 1;
                if (ev == NOTE4_EV_UP_STEP) {
                    s_menu_cursor = (s_menu_cursor == 0) ? (total - 1) : (s_menu_cursor - 1);
                    RequestRenderLocked(false);
                } else if (ev == NOTE4_EV_DOWN_STEP) {
                    s_menu_cursor = (s_menu_cursor + 1) % total;
                    RequestRenderLocked(false);
                } else if (ev == NOTE4_EV_OK_CLICK) {
                    if (!s_library_paths.empty() && s_menu_cursor < s_library_paths.size()) {
                        s_active_book_path = s_library_paths[s_menu_cursor];
                        s_pending_open_book = true;
                        s_pending_open_book_reset = false;
                        s_overlay = OverlayView::kNone;
                        s_primary_mode = NOTE4_MODE_EBOOK;
                        RequestRenderLocked(true);
                    } else {
                        s_overlay = OverlayView::kMainMenu;
                        if (s_primary_mode == NOTE4_MODE_MUSE) {
                            s_menu_page = MenuPage::kChatBooks;
                            s_menu_cursor = 2;
                        } else {
                            s_menu_page = MenuPage::kReading;
                            s_menu_cursor = 1;
                        }
                        RequestRenderLocked(s_hd_gray4_text);
                    }
                }
                Unlock();
                return true;
            }

            case OverlayView::kDeskStatusMemo: {
                const size_t cb_count = note4::CountMarkdownCheckboxes(s_memo_text);
                if (cb_count > 0) {
                    const size_t total_slots = cb_count + 1; /* 0..cb_count-1 = tasks, cb_count = Back */
                    if (ev == NOTE4_EV_UP_STEP) {
                        s_memo_cursor = (s_memo_cursor == 0) ? (total_slots - 1) : (s_memo_cursor - 1);
                        RequestRenderLocked(false);
                    } else if (ev == NOTE4_EV_DOWN_STEP) {
                        s_memo_cursor = (s_memo_cursor + 1) % total_slots;
                        RequestRenderLocked(false);
                    } else if (ev == NOTE4_EV_OK_CLICK) {
                        if (s_memo_cursor < cb_count) {
                            bool old_chk = false;
                            const std::string item_txt = ExtractNthCheckboxLineText(s_memo_text, s_memo_cursor, &old_chk);
                            if (note4::ToggleMarkdownCheckboxAtIndex(&s_memo_text, s_memo_cursor)) {
                                (void)s_store.EnqueueMemoToggleEvent(
                                    static_cast<int>(s_memo_cursor), old_chk, !old_chk,
                                    item_txt, CurrentEpochNow(), now_ms);
                                s_pending_memo_save = true;
                                s_muse_dirty = true;
                                RequestRenderLocked(false);
                            }
                        } else {
                            s_overlay = OverlayView::kMainMenu;
                            s_menu_page = MenuPage::kRoot;
                            s_menu_cursor = s_root_menu_cursor;
                            RequestRenderLocked(s_hd_gray4_text);
                        }
                    }
                } else {
                    if (ev == NOTE4_EV_OK_CLICK) {
                        s_overlay = OverlayView::kMainMenu;
                        s_menu_page = MenuPage::kRoot;
                        s_menu_cursor = s_root_menu_cursor;
                        RequestRenderLocked(s_hd_gray4_text);
                    } else if (ev == NOTE4_EV_UP_STEP && s_memo_page_idx > 0) {
                        s_memo_page_idx--;
                        RequestPageTurnRenderLocked(now_ms);
                    } else if (ev == NOTE4_EV_DOWN_STEP &&
                               s_memo_page_idx + 1 < s_memo_md_doc.pages.size()) {
                        s_memo_page_idx++;
                        RequestPageTurnRenderLocked(now_ms);
                    }
                }
                Unlock();
                return true;
            }

            case OverlayView::kNone:
            default:
                break;
        }
    }

    /* 5. Primary eBook Mode */
    if (s_primary_mode == NOTE4_MODE_EBOOK) {
        if (ev == NOTE4_EV_OK_CLICK && s_ebook_voice_active) {
            s_ebook_voice_active = false;
            s_ebook_voice_hide_ms = 0;
            RequestRenderLocked(false);
            Unlock();
            return true;
        }
        if (ev == NOTE4_EV_DOWN_STEP && s_book.IsOpen()) {
            if (s_page_idx + 1 < s_page_offsets.size()) {
                s_page_idx++;
                s_char_offset = s_page_offsets[s_page_idx];
                s_pending_book_save = true;
                RequestPageTurnRenderLocked(now_ms);
            } else if (s_chapter_idx + 1 < s_book.ChapterCount()) {
                s_chapter_idx++;
                s_char_offset = 0;
                s_pending_reflow_chapter = true;
                s_pending_book_save = true;
                RequestPageTurnRenderLocked(now_ms);
            }
        } else if (ev == NOTE4_EV_UP_STEP && s_book.IsOpen()) {
            if (s_page_idx > 0) {
                s_page_idx--;
                s_char_offset = s_page_offsets[s_page_idx];
                s_pending_book_save = true;
                RequestPageTurnRenderLocked(now_ms);
            } else if (s_chapter_idx > 0) {
                s_chapter_idx--;
                s_char_offset = 0x3FFFFFFFU;
                s_pending_reflow_chapter = true;
                s_pending_book_save = true;
                RequestPageTurnRenderLocked(now_ms);
            }
        }
        Unlock();
        return true;
    }

    /* 6. Primary Muse Mode:
     * - 1x OK switches directly between FACE and TEXT layouts!
     * - 2x OK switches Muse <-> eBook (handled above).
     * - UP / DOWN scrolls multi-page TEXT history or adjusts volume. */
    if (!MusePairedReady()) {
        Unlock();
        return false;
    }

    if (ev == NOTE4_EV_OK_CLICK) {
        s_muse_transcript_screen = !s_muse_transcript_screen;
        s_vol_toast_until_ms = 0;
        SyncMuseCaptionPageSize();
        s_pending_prefs_save = true;
        s_chat_doc_dirty = true;
        s_muse_dirty = true;
        RequestReturnToActiveScreenLocked(true);
        Unlock();
        return true;
    }

    if (s_muse_transcript_screen && s_chat_md_doc.pages.size() > 1) {
        if (ev == NOTE4_EV_UP_STEP) {
            if (s_chat_page_idx > 0) {
                s_chat_page_idx--;
                s_chat_user_scrolled = true;
                RequestPageTurnRenderLocked(now_ms);
            }
            Unlock();
            return true;
        }
        if (ev == NOTE4_EV_DOWN_STEP) {
            if (s_chat_page_idx + 1 < s_chat_md_doc.pages.size()) {
                s_chat_page_idx++;
                s_chat_user_scrolled = true;
                RequestPageTurnRenderLocked(now_ms);
            }
            Unlock();
            return true;
        }
    }

    if (ev == NOTE4_EV_UP_STEP) {
        const bool portrait = (s_rotation == NOTE4_ROT_90 || s_rotation == NOTE4_ROT_270);
        note4_companion_adjust_volume(portrait ? -5 : +5);
        Unlock();
        return true;
    }
    if (ev == NOTE4_EV_DOWN_STEP) {
        const bool portrait = (s_rotation == NOTE4_ROT_90 || s_rotation == NOTE4_ROT_270);
        note4_companion_adjust_volume(portrait ? +5 : -5);
        Unlock();
        return true;
    }

    Unlock();
    return false;
}

extern "C" void note4_companion_select_book(const char *path, bool reset_to_start)
{
    if (!path || path[0] == '\0') return;
    Lock();
    s_standby_active = false;
    s_last_user_activity_ms = esp_timer_get_time() / 1000LL;
    s_active_book_path = path;
    s_pending_scan_library = true;
    s_pending_open_book = true;
    s_pending_open_book_reset = reset_to_start;
    if (s_primary_mode == NOTE4_MODE_EBOOK && s_overlay == OverlayView::kNone) {
        RequestRenderLocked(true);
    } else {
        note4_board_notify_epd();
    }
    Unlock();
}

extern "C" void note4_companion_notify_book_deleted(const char *path)
{
    if (!path) return;
    Lock();
    s_pending_scan_library = true;
    if (s_active_book_path == path) {
        s_book.Close();
        s_pending_open_if_needed = true;
        if (s_primary_mode == NOTE4_MODE_EBOOK) {
            RequestRenderLocked(true);
        } else {
            note4_board_notify_epd();
        }
    }
    Unlock();
}

extern "C" void note4_companion_set_memo(const char *utf8_memo, bool switch_to_desk_view)
{
    (void)note4_agent_update_memo(utf8_memo, false, switch_to_desk_view);
}

extern "C" void note4_companion_set_clock_config(int64_t unix_epoch_sec,
                                                 int tz_offset_min,
                                                 int standby_minutes)
{
#ifdef NOTE4_HOST_TEST
    if (unix_epoch_sec > 1700000000LL) {
        s_host_epoch_anchor = unix_epoch_sec;
        s_host_uptime_anchor_us = esp_timer_get_time();
    }
#endif
    if (unix_epoch_sec >= 1735689600LL) {
        struct timeval tv = {
            .tv_sec = static_cast<time_t>(unix_epoch_sec),
            .tv_usec = 0,
        };
        settimeofday(&tv, nullptr);
        struct tm utc_tm;
        const time_t ep = static_cast<time_t>(unix_epoch_sec);
        gmtime_r(&ep, &utc_tm);
        (void)note4_rtc_write_utc(&utc_tm);
    }

    Lock();
    if (tz_offset_min >= -720 && tz_offset_min <= 840) {
        s_tz_offset_min = static_cast<int16_t>(tz_offset_min);
    }
    if (standby_minutes >= 0 && standby_minutes <= 60) {
        s_standby_minutes = static_cast<uint8_t>(standby_minutes);
    }
    s_pending_prefs_save = true;
    s_muse_dirty = true;
    ArmCompanionTimerLocked();
    if (note4_companion_owns_screen()) {
        RequestRenderLocked(false);
    } else {
        note4_board_notify_epd();
    }
    Unlock();
}

extern "C" size_t note4_companion_export_chat_markdown(char *out_utf8, size_t cap)
{
    if (!out_utf8 || cap < 32) return 0;
    Lock();
    std::string doc = "# Muse Conversation Export (ZecTrix NOTE4)\n\n";
    struct tm tmv;
    if (GetLocalBrokenTime(&tmv, nullptr)) {
        char tzb[16];
        FormatTzBadge(s_tz_offset_min, tzb, sizeof(tzb));
        char ts[80];
        std::snprintf(ts, sizeof(ts), "_Exported %04u-%02u-%02u %02u:%02u (%s)_\n\n",
                      static_cast<unsigned>(tmv.tm_year + 1900) % 10000u,
                      static_cast<unsigned>(tmv.tm_mon + 1) % 100u,
                      static_cast<unsigned>(tmv.tm_mday) % 100u,
                      static_cast<unsigned>(tmv.tm_hour) % 24u,
                      static_cast<unsigned>(tmv.tm_min) % 60u, tzb);
        doc.append(ts);
    }
    if (s_chat_history.empty()) {
        doc.append("_(No conversation history on device yet.)_\n");
    } else {
        for (size_t i = 0; i < s_chat_history.size(); ++i) {
            const auto &it = s_chat_history[i];
            if (it.text.empty()) continue;
            if (i > 0 && it.is_user) {
                doc.append("\n---\n\n");
            }
            if (it.is_user) {
                doc.append("### You\n\n");
                doc.append(it.text);
                doc.append("\n\n");
            } else {
                doc.append("### Muse\n\n");
                doc.append(it.text);
                doc.append("\n\n");
            }
        }
    }
    Unlock();

    size_t n = std::min(doc.size(), cap - 1);
    while (n < doc.size() && n > 0 &&
           (static_cast<unsigned char>(doc[n]) & 0xC0U) == 0x80U) {
        --n;
    }
    std::memcpy(out_utf8, doc.data(), n);
    out_utf8[n] = '\0';
    return n;
}

extern "C" void note4_companion_notify_network_change(void)
{
    Lock();
    static int s_prev_wifi_st = -1;
    static int s_prev_ble_st = -1;
    static char s_prev_lan_ip[24] = {0};

    muse_wifi_status_t ws{};
    muse_wifi_status(&ws);
    muse_ble_status_t bs{};
    muse_ble_status(&bs);
    char cur_ip[24] = {0};
    (void)note4_http_get_lan_ip(cur_ip, static_cast<int>(sizeof(cur_ip)));

    const bool changed = (static_cast<int>(ws.state) != s_prev_wifi_st) ||
                         (static_cast<int>(bs.state) != s_prev_ble_st) ||
                         (std::strcmp(cur_ip, s_prev_lan_ip) != 0);
    s_prev_wifi_st = static_cast<int>(ws.state);
    s_prev_ble_st = static_cast<int>(bs.state);
    std::snprintf(s_prev_lan_ip, sizeof(s_prev_lan_ip), "%s", cur_ip);

    if (changed) {
        s_muse_dirty = true;
        /* Do not wake e-paper during Standby when muse_wifi_nap intentionally disconnects Wi-Fi */
        if (!s_standby_active && !muse_state_asleep()) {
            if (s_overlay == OverlayView::kDeskStatusMemo ||
                (s_overlay == OverlayView::kMainMenu &&
                 (s_menu_page == MenuPage::kPairing || s_menu_page == MenuPage::kRoot)) ||
                (s_primary_mode == NOTE4_MODE_EBOOK && s_overlay == OverlayView::kNone && !s_book.IsOpen())) {
                RequestRenderLocked(false);
            } else {
                note4_board_notify_epd();
            }
        }
    }
    Unlock();
}

extern "C" void note4_companion_get_status(note4_companion_status_t *out_status)
{
    if (!out_status) return;
    Lock();
    std::memset(out_status, 0, sizeof(*out_status));
    out_status->companion_active = (s_primary_mode == NOTE4_MODE_EBOOK);
    out_status->standby_active = s_standby_active;
    out_status->battery_pct = s_bat_pct >= 0 ? s_bat_pct : 0;
    out_status->battery_mv = s_bat_mv;
    out_status->charging = s_bat_charging;
    out_status->charge_full = s_bat_full;
    out_status->rotation_deg = note4_rotation_degrees(s_rotation);
    out_status->tz_offset_min = s_tz_offset_min;
    out_status->standby_minutes = s_standby_minutes;
    out_status->voice_boost_on = s_voice_boost_on;
    out_status->chat_turn_count = static_cast<int>(s_chat_history.size());

    struct tm tmv;
    if (GetLocalBrokenTime(&tmv, nullptr)) {
        std::snprintf(out_status->local_time_str, sizeof(out_status->local_time_str),
                      "%04u-%02u-%02u %02u:%02u",
                      static_cast<unsigned>(tmv.tm_year + 1900) % 10000u,
                      static_cast<unsigned>(tmv.tm_mon + 1) % 100u,
                      static_cast<unsigned>(tmv.tm_mday) % 100u,
                      static_cast<unsigned>(tmv.tm_hour) % 24u,
                      static_cast<unsigned>(tmv.tm_min) % 60u);
    } else {
        std::snprintf(out_status->local_time_str, sizeof(out_status->local_time_str),
                      "Unsynced");
    }

    std::snprintf(out_status->active_book_path, sizeof(out_status->active_book_path),
                  "%s", s_active_book_path.c_str());
    std::snprintf(out_status->book_title, sizeof(out_status->book_title),
                  "%s", s_book.IsOpen() ? s_book.Title().c_str() : "(none)");
    out_status->chapter_index = static_cast<int>(s_chapter_idx);
    out_status->chapter_total = static_cast<int>(s_book.ChapterCount());
    out_status->page_index = static_cast<int>(s_page_idx);
    out_status->page_total = static_cast<int>(std::max<size_t>(1, s_page_offsets.size()));
    std::snprintf(out_status->memo_preview, sizeof(out_status->memo_preview),
                  "%s", s_memo_text.c_str());
    Unlock();
}

extern "C" void note4_companion_record_muse_canvas(const note4_canvas_t *muse_canvas)
{
    if (!muse_canvas || !s_last_muse_canvas) return;
    Lock();
    std::memcpy(s_last_muse_canvas, muse_canvas, sizeof(note4_canvas_t));
    Unlock();
}

extern "C" size_t note4_companion_capture_bmp(uint8_t *out_bmp, size_t capacity)
{
    if (!out_bmp || !s_comp_canvas || !s_last_muse_canvas) return 0;
    Lock();
    const note4_canvas_t *src =
        note4_companion_owns_screen() ? s_comp_canvas : s_last_muse_canvas;
    const size_t n = note4_canvas_encode_bmp(src, out_bmp, capacity);
    Unlock();
    return n;
}

extern "C" void note4_companion_on_epd_refresh_begin(const char *refresh_type)
{
    Lock();
    if (!s_pending_render_tx_id.empty()) {
        (void)s_store.AdvanceTransactionStage(
            s_pending_render_tx_id.c_str(),
            note4::RenderStage::kRefreshStarted,
            refresh_type ? refresh_type : "refreshing",
            "", 0, 0,
            CurrentEpochNow(),
            esp_timer_get_time() / 1000LL);
    }
    Unlock();
}

extern "C" void note4_companion_on_epd_refresh_committed(bool ok,
                                                         const char *refresh_type,
                                                         const uint8_t *committed_2bpp,
                                                         size_t len,
                                                         const char *err_name)
{
    char fb_hex[17] = {0};
    if (ok && committed_2bpp && len > 0) {
        note4::FormatHash64Hex(note4::Hash64Fnv1a(committed_2bpp, len), fb_hex);
    }

    std::string finish_tx;
    int pg = 1, pgt = 1;
    note4::PersistedPanelMeta pmeta{};

    Lock();
    if (fb_hex[0] != '\0') {
        s_committed_fb_hash = fb_hex;
    }
    const int64_t now_ep = CurrentEpochNow();
    const int64_t now_ms = esp_timer_get_time() / 1000LL;

    if (s_overlay == OverlayView::kAgentInfoCard) {
        pg = static_cast<int>(s_info_page_idx + 1);
        pgt = static_cast<int>(std::max<size_t>(1, s_md_doc.pages.size()));
        if (!s_visible_card_id.empty()) {
            (void)s_store.UpdateCardPageState(
                s_visible_card_id.c_str(),
                static_cast<int>(s_info_page_idx), pgt,
                ok ? note4::RenderStage::kDisplayed : note4::RenderStage::kFailed);
        }
    } else if (s_primary_mode == NOTE4_MODE_EBOOK) {
        pg = static_cast<int>(s_page_idx + 1);
        pgt = static_cast<int>(std::max<size_t>(1, s_page_offsets.size()));
    }

    pmeta.rotation_deg = note4_rotation_degrees(s_rotation);
    const char *surf = s_standby_active ? "standby"
                     : (s_overlay == OverlayView::kPrompt) ? "prompt"
                     : (s_overlay == OverlayView::kAgentInfoCard) ? "markdown_card"
                     : (s_overlay == OverlayView::kDeskStatusMemo) ? "memo"
                     : note4_companion_is_menu_open() ? "menu"
                     : CheckMuseImageShown() ? "image"
                     : (s_primary_mode == NOTE4_MODE_EBOOK) ? "ebook_page"
                     : (s_muse_transcript_screen ? "muse_text" : "avatar_status");
    std::snprintf(pmeta.surface_type, sizeof(pmeta.surface_type), "%s", surf);
    std::snprintf(pmeta.content_id, sizeof(pmeta.content_id), "%s", s_visible_content_id.c_str());
    std::snprintf(pmeta.title, sizeof(pmeta.title), "%s",
                  (s_overlay == OverlayView::kAgentInfoCard) ? s_info_title.c_str()
                  : (s_primary_mode == NOTE4_MODE_EBOOK && s_book.IsOpen()) ? s_book.Title().c_str() : "");
    std::snprintf(pmeta.source_command, sizeof(pmeta.source_command), "%s", s_visible_source_cmd.c_str());
    std::snprintf(pmeta.canonical_hash, sizeof(pmeta.canonical_hash), "%s", s_visible_canonical_hash.c_str());
    std::snprintf(pmeta.framebuffer_hash, sizeof(pmeta.framebuffer_hash), "%s", s_committed_fb_hash.c_str());
    std::snprintf(pmeta.last_transaction_id, sizeof(pmeta.last_transaction_id), "%s", s_pending_render_tx_id.c_str());
    pmeta.page = pg;
    pmeta.page_count = pgt;
    pmeta.updated_at = now_ep;

    finish_tx = s_pending_render_tx_id;
    s_pending_render_tx_id.clear();
    Unlock();

    if (ok) {
        s_store.RecordPanelRedrawn(pmeta, !finish_tx.empty());
    }
    (void)s_store.FlushDirtyToDisk();

    if (!finish_tx.empty()) {
        if (ok) {
            (void)s_store.AdvanceTransactionStage(
                finish_tx.c_str(),
                note4::RenderStage::kDisplayed,
                refresh_type ? refresh_type : "gray4_ui_full",
                fb_hex, pg, pgt, now_ep, now_ms);
        } else {
            (void)s_store.AdvanceTransactionStage(
                finish_tx.c_str(),
                note4::RenderStage::kFailed,
                refresh_type ? refresh_type : "failed",
                "", pg, pgt, now_ep, now_ms,
                "panel_refresh_failed",
                err_name ? err_name : "SSD2683 refresh error");
        }
        (void)s_store.FlushDirtyToDisk();
    }
}

namespace note4 {

static std::string MakeBookIdFromPath(const std::string &full_path)
{
    const size_t slash = full_path.find_last_of('/');
    const std::string fname = (slash == std::string::npos) ? full_path : full_path.substr(slash + 1);
    const uint32_t h = static_cast<uint32_t>(Hash64Fnv1a(fname.data(), fname.size()) & 0xFFFFFFFFULL);
    char id[24];
    std::snprintf(id, sizeof(id), "bk-%08x", static_cast<unsigned>(h));
    return std::string(id);
}

static std::string FormatFromFilename(const std::string &fname)
{
    if (fname.size() >= 3 && strcasecmp(fname.c_str() + fname.size() - 3, ".md") == 0) return "markdown";
    if (fname.size() >= 4 && strcasecmp(fname.c_str() + fname.size() - 4, ".txt") == 0) return "text";
    return "epub";
}

Note4Store &GetStore() { return s_store; }
int64_t CurrentEpochSec() { return CurrentEpochNow(); }
int64_t CurrentUptimeMs() { return esp_timer_get_time() / 1000LL; }
int CurrentTzOffsetMin() { return static_cast<int>(s_tz_offset_min); }

ScreenStateSnapshot CaptureScreenState()
{
    ScreenStateSnapshot snap{};
    Lock();
    snap.boot_id = s_store.BootId();
    snap.rotation_deg = note4_rotation_degrees(s_rotation);
    const bool portrait = (s_rotation == NOTE4_ROT_90 || s_rotation == NOTE4_ROT_270);
    snap.width = portrait ? NOTE4_EPD_HEIGHT : NOTE4_EPD_WIDTH;
    snap.height = portrait ? NOTE4_EPD_WIDTH : NOTE4_EPD_HEIGHT;
    snap.asleep = muse_state_asleep();
    snap.standby_active = s_standby_active;
    snap.menu_open = note4_companion_is_menu_open();
    snap.ebook_mode = (s_primary_mode == NOTE4_MODE_EBOOK);
    snap.voice_active = note4_companion_is_turn_busy()
#if CONFIG_MUSE_GADGET_BLE_LIVE_CALL
                        || muse_call_active()
#endif
                        ;
    snap.tz_offset_min = s_tz_offset_min;
    snap.panel_retention = s_store.GetPanelRetention();

    if (s_standby_active || snap.asleep) {
        snap.mode = "standby_sleep";
        snap.visible_surface = s_standby_active ? "standby" : "avatar_status";
        snap.content_id = "standby-clock";
        snap.source_command = "standby";
    } else if (s_overlay == OverlayView::kPrompt) {
        const ActivePrompt prm = s_store.GetActivePrompt();
        snap.mode = "prompt";
        snap.visible_surface = "prompt";
        snap.content_id = prm.prompt_id;
        snap.title = prm.title;
        snap.source_command = "display.prompt";
        snap.content_updated_at = prm.created_at;
    } else if (s_overlay == OverlayView::kAgentInfoCard) {
        snap.mode = "muse";
        snap.visible_surface = "markdown_card";
        snap.content_id = s_visible_content_id;
        snap.visible_card_id = s_visible_card_id;
        snap.title = s_info_title;
        snap.source_command = s_visible_source_cmd;
        snap.content_updated_at = s_visible_updated_at;
        snap.page = static_cast<int>(s_info_page_idx + 1);
        snap.page_count = static_cast<int>(std::max<size_t>(1, s_md_doc.pages.size()));
    } else if (s_overlay == OverlayView::kDeskStatusMemo) {
        snap.mode = "memo";
        snap.visible_surface = "memo";
        snap.content_id = "desk-memo";
        snap.title = "Desk Memo & Checklist";
        snap.source_command = "memo";
        snap.page = static_cast<int>(s_memo_page_idx + 1);
        snap.page_count = static_cast<int>(std::max<size_t>(1, s_memo_md_doc.pages.size()));
    } else if (snap.menu_open) {
        snap.mode = "menu";
        snap.visible_surface = "menu";
        snap.content_id = "main-menu";
        snap.title = CurrentMenuTitle();
        snap.source_command = "button_menu";
    } else if (CheckMuseImageShown()) {
        snap.mode = "muse";
        snap.visible_surface = "image";
        snap.content_id = s_visible_content_id;
        snap.source_command = s_visible_source_cmd;
    } else if (s_primary_mode == NOTE4_MODE_EBOOK) {
        snap.mode = "ebook";
        snap.visible_surface = "ebook_page";
        snap.content_id = s_book.IsOpen() ? MakeBookIdFromPath(s_active_book_path) : "ebook-empty";
        snap.title = s_book.IsOpen() ? s_book.Title() : "";
        snap.source_command = "ebook";
        snap.page = static_cast<int>(s_page_idx + 1);
        snap.page_count = static_cast<int>(std::max<size_t>(1, s_page_offsets.size()));
    } else {
        snap.mode = s_muse_transcript_screen ? "muse_text" : "muse_face";
        snap.visible_surface = s_muse_transcript_screen ? "muse_text" : "avatar_status";
        snap.content_id = s_muse_transcript_screen ? "muse-transcript" : "muse-avatar";
        snap.source_command = "muse";
        if (s_muse_transcript_screen) {
            snap.page = static_cast<int>(s_chat_page_idx + 1);
            snap.page_count = static_cast<int>(std::max<size_t>(1, s_chat_md_doc.pages.size()));
        }
    }

    snap.canonical_hash = s_visible_canonical_hash;
    snap.framebuffer_hash = s_committed_fb_hash;
    if (snap.panel_retention == PanelRetention::kRetainedFromBeforeReboot && s_committed_fb_hash.empty()) {
        const PersistedPanelMeta pm = s_store.LastPersistedPanel();
        snap.framebuffer_hash = pm.framebuffer_hash;
        if (snap.canonical_hash.empty()) snap.canonical_hash = pm.canonical_hash;
    }

    if (s_overlay == OverlayView::kPrompt) {
        snap.blocking_surface = "active_prompt";
    } else if (snap.menu_open) {
        snap.blocking_surface = "menu_open";
    } else if (snap.ebook_mode) {
        snap.blocking_surface = "ebook_mode";
    } else if (snap.voice_active) {
        snap.blocking_surface = "voice_call";
    } else if (snap.standby_active || snap.asleep) {
        snap.blocking_surface = "standby_sleep";
    } else {
        snap.blocking_surface = "none";
    }
    Unlock();
    return snap;
}

bool SubmitMarkdownSurface(const char *tx_id,
                           const char *content_id,
                           const char *card_id_or_empty,
                           const char *source_cmd,
                           const char *title,
                           const std::string &markdown_utf8,
                           bool save_memo,
                           bool force_show,
                           bool respect_ebook_mode,
                           CardPriority priority,
                           bool pinned,
                           bool quiet_override,
                           std::string *out_blocked_by,
                           std::string *out_policy_disp)
{
    const int64_t now_ep = CurrentEpochNow();
    const int64_t now_ms = CurrentUptimeMs();

    bool allow_interrupt = true;
    const std::string disp = s_store.EvaluateCardPolicyDisposition(
        priority, quiet_override, force_show, now_ep, s_tz_offset_min, &allow_interrupt);
    if (out_policy_disp) *out_policy_disp = disp;

    Lock();
    if (!force_show) {
        if (!allow_interrupt) {
            if (out_blocked_by) *out_blocked_by = disp;
            Unlock();
            return false;
        }
        if (s_overlay == OverlayView::kPrompt) {
            if (out_blocked_by) *out_blocked_by = "active_prompt";
            if (out_policy_disp) *out_policy_disp = "stored_silently";
            Unlock();
            return false;
        }
        if (note4_companion_is_menu_open()) {
            if (out_blocked_by) *out_blocked_by = "menu_open";
            if (out_policy_disp) *out_policy_disp = "stored_silently";
            Unlock();
            return false;
        }
        if (s_primary_mode == NOTE4_MODE_EBOOK && respect_ebook_mode) {
            if (out_blocked_by) *out_blocked_by = "ebook_mode";
            if (out_policy_disp) *out_policy_disp = "stored_silently";
            Unlock();
            return false;
        }
        if (!s_visible_card_id.empty() && s_overlay == OverlayView::kAgentInfoCard) {
            InfoCard cand{};
            std::snprintf(cand.card_id, sizeof(cand.card_id), "%s",
                          (card_id_or_empty && card_id_or_empty[0]) ? card_id_or_empty : "");
            cand.priority = priority;
            cand.pinned = pinned;
            if (!s_store.ShouldNewCardReplaceVisible(cand, s_visible_card_id.c_str(), false, now_ep)) {
                if (out_blocked_by) *out_blocked_by = "higher_priority_pinned_card";
                if (out_policy_disp) *out_policy_disp = "stored_silently";
                Unlock();
                return false;
            }
        }
    }
    Unlock();

    s_store.SupersedeInFlightTransactions(tx_id, now_ep, now_ms);
    muse_input_wake("agent markdown");
    muse_state_set_asleep(false);
    muse_state_poke();

    Lock();
    ShowRichMarkdownOverlayExLocked(title, markdown_utf8.c_str(), save_memo,
                                    content_id, card_id_or_empty, source_cmd, tx_id);
    Unlock();
    return true;
}

bool SubmitPromptSurface(const char *tx_id,
                         const ActivePrompt &prompt,
                         bool force_show,
                         std::string *out_blocked_by)
{
    const int64_t now_ep = CurrentEpochNow();
    const int64_t now_ms = CurrentUptimeMs();

    Lock();
    if (!force_show && note4_companion_is_menu_open()) {
        if (out_blocked_by) *out_blocked_by = "menu_open";
        Unlock();
        return false;
    }
    Unlock();

    s_store.SupersedeInFlightTransactions(tx_id, now_ep, now_ms);
    muse_input_wake("agent prompt");
    muse_state_set_asleep(false);
    muse_state_poke();

    Lock();
    s_standby_active = false;
    s_last_user_activity_ms = now_ms;
    if (CONFIG_NOTE4_FEATURE_NFC_PORTAL) note4_nfc_set_power(true);
    s_muse_image_active = false;
    s_muse_image_until_ms = 0;
    s_pending_hide_lvgl_image = true;

    s_primary_mode = NOTE4_MODE_MUSE;
    s_overlay = OverlayView::kPrompt;
    s_visible_content_id = prompt.prompt_id;
    s_visible_card_id.clear();
    s_visible_source_cmd = "display.prompt";
    char chash[17];
    FormatHash64Hex(Hash64Fnv1a(prompt.body.data(), prompt.body.size(),
                                Hash64Fnv1a(prompt.title, std::strlen(prompt.title))), chash);
    s_visible_canonical_hash = chash;
    s_visible_updated_at = now_ep;
    s_pending_render_tx_id = tx_id ? tx_id : "";
    s_auto_md_shown_this_turn = true;
    ArmCompanionTimerLocked();
    RequestRenderLocked(true);
    Unlock();
    return true;
}

void RefreshVisibleCardAfterStackMutation()
{
    Lock();
    if (!s_visible_card_id.empty()) {
        InfoCard cur{};
        if (!s_store.GetCard(s_visible_card_id.c_str(), &cur)) {
            RevealTopCardOrReturnLocked(true);
        }
    }
    note4_board_notify_epd();
    Unlock();
}

std::vector<EbookLibraryEntry> ListEbookLibrary()
{
    note4_companion_ensure_storage();
    Lock();
    ScanLibraryFiles();
    const std::vector<std::string> paths = s_library_paths;
    const std::string active_path = s_active_book_path;
    const bool active_open = s_book.IsOpen();
    const std::string active_title = active_open ? s_book.Title() : "";
    const uint32_t active_hash = active_open ? s_book.BookHashId() : 0;
    const size_t active_ch = s_chapter_idx;
    const size_t active_chtot = active_open ? s_book.ChapterCount() : 1;
    const size_t active_ofs = s_char_offset;
    const size_t active_bms = s_bookmarks.size();
    Unlock();

    std::vector<EbookLibraryEntry> out;
    for (const auto &full : paths) {
        struct stat sb;
        if (stat(full.c_str(), &sb) != 0 || !S_ISREG(sb.st_mode) || sb.st_size <= 0) {
            continue;
        }
        EbookLibraryEntry e{};
        e.full_path = full;
        const size_t slash = full.find_last_of('/');
        e.filename = (slash == std::string::npos) ? full : full.substr(slash + 1);
        e.book_id = MakeBookIdFromPath(full);
        e.size_bytes = static_cast<size_t>(sb.st_size);
        e.format = FormatFromFilename(e.filename);
        e.last_opened_at = static_cast<int64_t>(sb.st_mtime);
        e.is_active = (full == active_path);

        if (e.is_active && active_open) {
            e.title = active_title;
            e.hash_id = active_hash;
            e.chapter = active_ch + 1;
            e.chapter_total = std::max<size_t>(1, active_chtot);
            e.char_offset = active_ofs;
            e.bookmark_count = active_bms;
        } else {
            EpubBook probe;
            if (probe.Open(full.c_str(), nullptr)) {
                e.title = probe.Title();
                e.format = probe.FormatName();
                e.hash_id = probe.BookHashId();
                e.chapter_total = std::max<size_t>(1, probe.ChapterCount());
                size_t sch = 0, sofs = 0;
                if (LoadBookProgressFromNvs(e.hash_id, &sch, &sofs)) {
                    e.chapter = std::min(sch, e.chapter_total - 1) + 1;
                    e.char_offset = sofs;
                }
                /* Probe bookmark count in NVS */
                nvs_handle_t nh;
                if (nvs_open(kNvsNamespace, NVS_READONLY, &nh) == ESP_OK) {
                    char bkey[16];
                    std::snprintf(bkey, sizeof(bkey), "b_%08X", static_cast<unsigned>(e.hash_id));
                    size_t bsz = 0;
                    if (nvs_get_blob(nh, bkey, nullptr, &bsz) == ESP_OK && bsz > 0) {
                        e.bookmark_count = bsz / sizeof(BookmarkRecord);
                    }
                    nvs_close(nh);
                }
            } else {
                e.title = e.filename;
            }
        }
        e.progress_pct = static_cast<int>(((e.chapter - 1) * 100) / std::max<size_t>(1, e.chapter_total));
        if (e.is_active && active_open && !s_page_offsets.empty()) {
            const double ch_f = static_cast<double>(s_page_idx + 1) /
                                static_cast<double>(std::max<size_t>(1, s_page_offsets.size()));
            e.progress_pct = static_cast<int>(((static_cast<double>(active_ch) + ch_f) * 100.0) /
                                              static_cast<double>(std::max<size_t>(1, active_chtot)) + 0.5);
        }
        out.push_back(std::move(e));
    }
    return out;
}

bool ResolveEbookByIdOrName(const char *book_id_or_name, EbookLibraryEntry *out_entry)
{
    const auto list = ListEbookLibrary();
    if (!book_id_or_name || book_id_or_name[0] == '\0') {
        for (const auto &e : list) {
            if (e.is_active) {
                if (out_entry) *out_entry = e;
                return true;
            }
        }
        if (!list.empty()) {
            if (out_entry) *out_entry = list[0];
            return true;
        }
        return false;
    }
    for (const auto &e : list) {
        if (e.book_id == book_id_or_name ||
            e.filename == book_id_or_name ||
            e.title == book_id_or_name ||
            e.full_path == book_id_or_name) {
            if (out_entry) *out_entry = e;
            return true;
        }
    }
    return false;
}

bool OpenEbookById(const char *book_id_or_name,
                   bool reset_progress,
                   bool switch_to_ebook_mode,
                   EbookLibraryEntry *out_opened,
                   std::string *out_err)
{
    if (!book_id_or_name || book_id_or_name[0] == '\0' || std::strstr(book_id_or_name, "..") != nullptr) {
        if (out_err) *out_err = "Invalid book_id";
        return false;
    }
    EbookLibraryEntry target{};
    if (!ResolveEbookByIdOrName(book_id_or_name, &target)) {
        if (out_err) *out_err = "Book not found in library";
        return false;
    }
    Lock();
    s_standby_active = false;
    s_last_user_activity_ms = CurrentUptimeMs();
    s_active_book_path = target.full_path;
    if (!OpenActiveBookNow(reset_progress)) {
        if (out_err) *out_err = s_book_error.empty() ? "Failed opening book" : s_book_error;
        Unlock();
        return false;
    }
    if (switch_to_ebook_mode) {
        s_primary_mode = NOTE4_MODE_EBOOK;
        s_overlay = OverlayView::kNone;
        RequestRenderLocked(true);
    } else {
        s_pending_prefs_save = true;
        note4_board_notify_epd();
    }
    Unlock();
    (void)ResolveEbookByIdOrName(target.book_id.c_str(), out_opened);
    return true;
}

bool DeleteEbookById(const char *book_id_or_name, std::string *out_deleted_id, std::string *out_err)
{
    if (!book_id_or_name || book_id_or_name[0] == '\0' || std::strstr(book_id_or_name, "..") != nullptr) {
        if (out_err) *out_err = "Invalid book_id";
        return false;
    }
    EbookLibraryEntry target{};
    if (!ResolveEbookByIdOrName(book_id_or_name, &target)) {
        if (out_err) *out_err = "Book not found";
        return false;
    }
    if (std::remove(target.full_path.c_str()) != 0) {
        if (out_err) *out_err = "Failed deleting book file";
        return false;
    }
    if (out_deleted_id) *out_deleted_id = target.book_id;
    note4_companion_notify_book_deleted(target.full_path.c_str());
    return true;
}

bool GetEbookProgress(const char *book_id_or_empty, EbookLibraryEntry *out_prog, std::string *out_err)
{
    if (!ResolveEbookByIdOrName(book_id_or_empty, out_prog)) {
        if (out_err) *out_err = "No matching book found";
        return false;
    }
    return true;
}

bool SetEbookProgress(const char *book_id_or_empty,
                      int chapter_1based,
                      int page_1based,
                      int char_offset,
                      int progress_pct,
                      EbookLibraryEntry *out_prog,
                      std::string *out_err)
{
    EbookLibraryEntry target{};
    if (!ResolveEbookByIdOrName(book_id_or_empty, &target)) {
        if (out_err) *out_err = "Book not found";
        return false;
    }

    Lock();
    if (!s_book.IsOpen() || s_active_book_path != target.full_path) {
        s_active_book_path = target.full_path;
        if (!OpenActiveBookNow(false)) {
            if (out_err) *out_err = "Failed opening book to set progress";
            Unlock();
            return false;
        }
    }
    const size_t ch_tot = std::max<size_t>(1, s_book.ChapterCount());
    if (chapter_1based > 0) {
        s_chapter_idx = std::min<size_t>(static_cast<size_t>(chapter_1based - 1), ch_tot - 1);
    } else if (progress_pct >= 0) {
        const int clamped = std::clamp(progress_pct, 0, 100);
        s_chapter_idx = std::min<size_t>((static_cast<size_t>(clamped) * ch_tot) / 100, ch_tot - 1);
    }
    if (char_offset >= 0) {
        s_char_offset = static_cast<size_t>(char_offset);
    } else {
        s_char_offset = 0;
    }
    ReflowCurrentChapter();
    if (page_1based > 0 && !s_page_offsets.empty()) {
        s_page_idx = std::min<size_t>(static_cast<size_t>(page_1based - 1), s_page_offsets.size() - 1);
        s_char_offset = s_page_offsets[s_page_idx];
    }
    s_pending_book_save = true;
    if (s_primary_mode == NOTE4_MODE_EBOOK && s_overlay == OverlayView::kNone) {
        RequestRenderLocked(true);
    } else {
        note4_board_notify_epd();
    }
    Unlock();
    return ResolveEbookByIdOrName(target.book_id.c_str(), out_prog);
}

bool ManageEbookBookmarks(const char *action,
                          const char *book_id_or_empty,
                          int bookmark_index,
                          const char *custom_label,
                          std::vector<EbookBookmarkItem> *out_list,
                          std::string *out_err)
{
    if (!action || action[0] == '\0') action = "list";
    EbookLibraryEntry target{};
    if (!ResolveEbookByIdOrName(book_id_or_empty, &target)) {
        if (out_err) *out_err = "Book not found";
        return false;
    }

    Lock();
    if (!s_book.IsOpen() || s_active_book_path != target.full_path) {
        s_active_book_path = target.full_path;
        if (!OpenActiveBookNow(false)) {
            if (out_err) *out_err = "Failed opening book";
            Unlock();
            return false;
        }
    }

    if (strcasecmp(action, "add") == 0) {
        BookmarkRecord bm{};
        bm.chapter = static_cast<uint16_t>(s_chapter_idx);
        bm.char_offset = static_cast<uint32_t>(s_char_offset);
        if (custom_label && custom_label[0] != '\0') {
            std::snprintf(bm.label, sizeof(bm.label), "%s", custom_label);
        } else {
            const std::string &txt = s_book.CachedChapterText();
            const size_t p = std::min(s_char_offset, txt.size());
            std::string snip = txt.substr(p, 22);
            for (char &ch : snip) if (ch == '\n' || ch == '\r') ch = ' ';
            std::snprintf(bm.label, sizeof(bm.label), "%s", snip.empty() ? "Bookmark" : snip.c_str());
        }
        if (s_bookmarks.size() >= kMaxBookmarks) {
            s_bookmarks.erase(s_bookmarks.begin());
        }
        s_bookmarks.push_back(bm);
        s_pending_bookmarks_save = true;
        note4_board_notify_epd();
    } else if (strcasecmp(action, "jump") == 0) {
        if (bookmark_index < 0 || static_cast<size_t>(bookmark_index) >= s_bookmarks.size()) {
            if (out_err) *out_err = "Bookmark index out of range";
            Unlock();
            return false;
        }
        const BookmarkRecord &bm = s_bookmarks[static_cast<size_t>(bookmark_index)];
        s_chapter_idx = bm.chapter < s_book.ChapterCount() ? bm.chapter : 0;
        s_char_offset = bm.char_offset;
        ReflowCurrentChapter();
        s_pending_book_save = true;
        if (s_primary_mode == NOTE4_MODE_EBOOK && s_overlay == OverlayView::kNone) {
            RequestRenderLocked(true);
        } else {
            note4_board_notify_epd();
        }
    } else if (strcasecmp(action, "delete") == 0) {
        if (bookmark_index < 0 || static_cast<size_t>(bookmark_index) >= s_bookmarks.size()) {
            if (out_err) *out_err = "Bookmark index out of range";
            Unlock();
            return false;
        }
        s_bookmarks.erase(s_bookmarks.begin() + bookmark_index);
        s_pending_bookmarks_save = true;
        note4_board_notify_epd();
    } else if (strcasecmp(action, "clear") == 0) {
        s_bookmarks.clear();
        s_pending_bookmarks_save = true;
        note4_board_notify_epd();
    } else if (strcasecmp(action, "list") != 0) {
        if (out_err) *out_err = "Unsupported action (use list|add|jump|delete|clear)";
        Unlock();
        return false;
    }

    if (out_list) {
        out_list->clear();
        for (size_t i = 0; i < s_bookmarks.size(); ++i) {
            EbookBookmarkItem it{};
            it.index = i;
            it.chapter = static_cast<size_t>(s_bookmarks[i].chapter) + 1;
            it.char_offset = s_bookmarks[i].char_offset;
            it.label = s_bookmarks[i].label;
            out_list->push_back(std::move(it));
        }
    }
    Unlock();
    return true;
}

}  // namespace note4

#ifdef NOTE4_HOST_TEST
extern "C" void note4_host_test_simulate_reboot(void)
{
    s_store.FlushDirtyToDisk();
    s_overlay = OverlayView::kNone;
    s_primary_mode = NOTE4_MODE_MUSE;
    s_standby_active = false;
    s_pending_render_tx_id.clear();
    s_visible_content_id = "boot-muse";
    s_visible_card_id.clear();
    s_visible_source_cmd = "boot";
    s_visible_canonical_hash.clear();
    s_committed_fb_hash.clear();
    s_info_title.clear();
    s_info_raw_md.clear();
    s_book.Close();
    s_page_offsets.clear();
    (void)note4_companion_init(s_epd, s_rot_cb, s_power_off_cb);
}
#endif
