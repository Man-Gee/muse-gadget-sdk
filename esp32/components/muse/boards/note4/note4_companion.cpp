/*
 * ZecTrix NOTE4 Unified Mode, Menu, Multi-Turn Conversation History & EPUB Controller
 *
 * Implements:
 * - Non-blocking event dispatch (`poll_buttons` & `on_ws_command` never block on SPI
 *   e-paper refreshes or flash I/O; all NVS/LittleFS saves and SSD2683 display
 *   refreshes run exclusively on `epd_worker_task`'s 8 KB internal SRAM stack)
 * - Unified UP+OK Menu (consistent across Muse Mode & eBook Mode, Item #1 = Switch Mode,
 *   1-press = 1-item without hold auto-repeat, zero right-edge cutoff in 300x400 vertical
 *   modes, true physical button footer, Clear Chat History, and Menu Power Off)
 * - Default enhanced `FACE` layout (1:1 aspect ratio in 0/90/180/270 deg, vertical Volume Bar,
 *   and 20-second readable bottom CJK/English transcript card)
 * - Scrollable multi-turn `TEXT` white-paper conversation history preserving past turns and
 *   untruncated long structured Markdown responses (headings, numbered lists, bullets, CJK)
 * - `display.show_text` & `device.set_mode` gadget commands + offline LittleFS EPUB reader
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

extern "C" {
#include "muse_audio.h"
#include "muse_link.h"
#include "muse_menu.h"
#include "muse_settings.h"
#include "muse_state.h"
#include "muse_ui.h"

void note4_board_request_native_menu(void);
void note4_board_notify_epd(void);
void note4_board_request_lvgl_full_refresh(void);
}

#include "note4_epub.h"
#include "note4_http_server.h"
#include "note4_pins.h"
#include "note4_rtc_pcf8563.h"
#include "note4_text_layout.h"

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
const char *kDefaultBookPath = "/files/book.epub";
const char *kMemoFilePath = "/files/memo.txt";
const char *kChatHistoryPath = "/files/chat_history.log";

constexpr size_t kMaxBookmarks = 12;
constexpr size_t kMaxChatMessages = 32;
constexpr size_t kMaxSingleMsgBytes = 24576;     /* 24 KB per structured response */
constexpr size_t kMaxTotalChatBytes = 65536;     /* 64 KB in-memory history */
constexpr size_t kMaxPersistedChatBytes = 16384; /* 16 KB persisted across reboots */

enum class OverlayView : uint8_t {
    kNone = 0,          /* Showing primary mode (Muse Face/Transcript OR eBook Reader) */
    kMainMenu,          /* Unified UP+OK Menu (Item 0 = Switch Mode) */
    kVolumeAdjust,      /* Inline Volume UP/DOWN slider */
    kTocPicker,         /* eBook Table of Contents */
    kBookmarks,         /* eBook Bookmarks */
    kLibraryPicker,     /* /files eBook Picker */
    kDeskStatusMemo,    /* Wi-Fi IP, Battery, Clock & Sticky Memo */
    kPomodoro,          /* 25/5 Focus Timer */
    kAgentInfoCard,     /* Multi-page text card pushed via `display.show_text` */
    kPowerOffConfirm,   /* Confirm hardware shutdown */
};

enum class MenuAction : uint8_t {
    kSwitchMode = 0,
    kToc,
    kBookmarks,
    kLibrary,
    kFontScale,
    kSpeakerToggle,
    kVolumeAdjust,
    kUserTranscriptToggle,
    kAgentTranscriptToggle,
    kMutedAutoTranscriptToggle,
    kMuseScreenStyleToggle,
    kClearChatHistory,
    kRotateScreen,
    kDeskStatusMemo,
    kPomodoro,
    kCleanEink,
    kOpenNativeMuseMenu,
    kPowerOff,
    kCloseMenu,
};

struct MenuEntry {
    MenuAction action;
    std::string label;
    std::string badge;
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

/* PSRAM-allocated 15 KB canvases to preserve internal DMA SRAM for image downloads */
note4_canvas_t *s_comp_canvas = nullptr;
note4_canvas_t *s_last_muse_canvas = nullptr;

note4_primary_mode_t s_primary_mode = NOTE4_MODE_MUSE;
OverlayView s_overlay = OverlayView::kNone;
note4_rotation_t s_rotation = NOTE4_ROT_0;
int s_font_scale = 1;

/* Muse Transcript & UI preferences (persisted in NVS & configurable in Menu).
 * Default layout is FACE (`false`): cute Muse Pixel Avatar + larger top/bottom icons
 * + live vertical Volume Bar + bottom CJK/English transcript card. */
bool s_show_user_tx = true;
bool s_show_agent_tx = true;
bool s_auto_tx_when_muted = true;
bool s_muse_transcript_screen = false;
bool s_native_muse_menu_active = false;
int64_t s_native_menu_grace_until_ms = 0;

/* Deferred worker flags (executed strictly on epd_worker_task's internal SRAM stack) */
bool s_comp_needs_render = false;
bool s_comp_force_full = false;
bool s_pending_prefs_save = false;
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

/* Multi-turn Muse conversation history & pagination state */
std::vector<ChatHistoryItem> s_chat_history;
bool s_listening_turn_open = false;
bool s_turn_has_user_entry = false;
uint16_t s_ble_subs_reply_id = 0;
bool s_ble_subs_have_id = false;
std::string s_ble_subs_accum;

std::string s_chat_doc;
std::vector<size_t> s_chat_pages;
size_t s_chat_page_idx = 0;
size_t s_latest_turn_start_ofs = 0;
bool s_chat_doc_dirty = true;
bool s_chat_user_scrolled = false;
int s_chat_doc_width_px = 0;
int s_chat_doc_lines = 0;
uint32_t s_last_caption_ver = 0;
int s_last_muse_mode = -1;
int s_last_vol_drawn = -1;
bool s_last_spk_drawn = true;
int s_last_bat_drawn = -1;
int64_t s_vol_toast_until_ms = 0;
int64_t s_last_muse_draw_ms = 0;
bool s_muse_dirty = true;

/* Agent `display.show_image` / `display.draw_file` tracking */
volatile bool s_muse_image_active = false;
volatile int64_t s_muse_image_until_ms = 0;

/* Agent `display.show_markdown` / `display.show_text` Full-Screen Rich Markdown state */
std::string s_info_title;
std::string s_info_raw_md;
note4::MdDocumentLayout s_md_doc;
size_t s_info_page_idx = 0;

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

/* Sticky Memo & Power cache */
std::string s_memo_text = "No desk memo yet.\nAsk Muse to show text on screen, or visit http://<NOTE4-IP>/ to post a sticky note.";
int s_bat_pct = -1;
int s_bat_mv = 0;
bool s_bat_charging = false;
bool s_bat_full = false;

/* Pomodoro Timer */
bool s_pomo_running = false;
bool s_pomo_break_phase = false;
int s_pomo_seconds_left = 25 * 60;
int s_pomo_completed = 0;
int64_t s_pomo_last_tick_us = 0;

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

void RequestRenderLocked(bool force_full)
{
    s_comp_needs_render = true;
    if (force_full) {
        s_comp_force_full = true;
    }
    note4_board_notify_epd();
}

void TrimChatHistoryLocked()
{
    if (!s_chat_history.empty() && s_chat_history.back().text.size() > kMaxSingleMsgBytes) {
        size_t cut = kMaxSingleMsgBytes;
        const std::string &t = s_chat_history.back().text;
        while (cut > 0 && (static_cast<unsigned char>(t[cut]) & 0xC0U) == 0x80U) {
            --cut;
        }
        s_chat_history.back().text.resize(cut);
    }

    size_t total_bytes = 0;
    for (const auto &it : s_chat_history) {
        total_bytes += it.text.size();
    }

    while (s_chat_history.size() > kMaxChatMessages ||
           (s_chat_history.size() > 2 && total_bytes > kMaxTotalChatBytes)) {
        total_bytes -= s_chat_history.front().text.size();
        s_chat_history.erase(s_chat_history.begin());
        /* Evict paired assistant reply together if an orphan assistant header sits at index 0 */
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

    /* Persist most recent complete messages up to kMaxPersistedChatBytes */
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
    nvs_set_str(h, "book", s_active_book_path.c_str());
    nvs_set_u32(h, "chap", static_cast<uint32_t>(s_chapter_idx));
    nvs_set_u32(h, "ofs", static_cast<uint32_t>(s_char_offset));
    nvs_commit(h);
    nvs_close(h);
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
    s_memo_text = note4::FormatStructuredMarkdown(raw.data(), got, NOTE4_DO_TRANSLIT);
}

void ScanLibraryFiles()
{
    s_library_paths.clear();
    struct stat sb;
    if (stat(kDefaultBookPath, &sb) == 0 && sb.st_size > 0) {
        s_library_paths.emplace_back(kDefaultBookPath);
    }

    DIR *dir = opendir("/files/books");
    if (!dir) return;
    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
        if (ent->d_name[0] == '.') continue;
        std::string name(ent->d_name);
        if (name.size() > 4 && name.substr(name.size() - 4) == ".tmp") continue;
        s_library_paths.push_back("/files/books/" + name);
    }
    closedir(dir);
    std::sort(s_library_paths.begin(), s_library_paths.end());
}

note4::PageMetrics CurrentReaderMetrics()
{
    note4::PageMetrics m;
    note4_canvas_set_rotation(s_comp_canvas, s_rotation);
    const int cw = note4_canvas_width(s_comp_canvas);
    const int ch = note4_canvas_height(s_comp_canvas);
    m.font_scale = s_font_scale;
    const int pad_x = 8;
    const int header_h = 21;
    const int footer_h = 22;
    m.max_width_px = cw - pad_x * 2;
    const int usable_h = ch - header_h - footer_h - 4;
    m.max_lines = std::max(1, usable_h / note4_font_line_height(s_font_scale));
    return m;
}

void CurrentFullScreenMdArea(int *out_w, int *out_h)
{
    note4_canvas_set_rotation(s_comp_canvas, s_rotation);
    const int cw = note4_canvas_width(s_comp_canvas);
    const int ch = note4_canvas_height(s_comp_canvas);
    /* True full-screen Markdown canvas: 6 px top margin down to 18 px micro-footer */
    *out_w = cw - 16;
    *out_h = ch - 6 - 19;
}

note4::PageMetrics CurrentChatMetricsLocked(int top_y, int bottom_limit)
{
    note4::PageMetrics m;
    note4_canvas_set_rotation(s_comp_canvas, s_rotation);
    const int cw = note4_canvas_width(s_comp_canvas);
    m.font_scale = 1;
    m.max_width_px = cw - 16;
    m.max_lines = std::max(2, (bottom_limit - top_y) / note4_font_line_height(1));
    return m;
}

void ReflowInfoCard()
{
    int md_w = 384;
    int md_h = 275;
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
        /* Always yield to LVGL during active BLE setup / button confirm prompt */
        return false;
    }
    return muse_link_token_stored() ||
           muse_link_vm_linked() ||
           (muse_settings_device_token_len() > 0);
}

void SyncNativeMuseMenuFlag()
{
    if (!s_native_muse_menu_active) return;
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    if (now_ms >= s_native_menu_grace_until_ms && !muse_menu_is_open()) {
        s_native_muse_menu_active = false;
    }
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
        const int latin_cols = std::max(28, (cw - 16) / 7);
        const int cjk_cols = std::max(14, (cw - 16) / 16);
        const int lines = std::max(4, (ch - 52) / 18);
        muse_state_set_page(latin_cols, lines);
        muse_state_set_latin_page(latin_cols, lines);
        muse_state_set_cjk_page(cjk_cols, lines);
    } else {
        const bool portrait = (s_rotation == NOTE4_ROT_90 || s_rotation == NOTE4_ROT_270);
        const int lines = portrait ? 5 : 3;
        const int latin_cols = std::max(24, (cw - 24) / 8);
        const int cjk_cols = std::max(12, (cw - 24) / 16);
        muse_state_set_page(latin_cols, lines);
        muse_state_set_latin_page(latin_cols, lines);
        muse_state_set_cjk_page(cjk_cols, lines);
    }
}

void RebuildChatDocumentLocked(const note4::PageMetrics &pm, muse_mode_t mm)
{
    const bool eff_agent = IsEffectiveAgentTranscriptOn();
    s_chat_doc.clear();
    s_latest_turn_start_ofs = 0;

    /* Locate start index of the most recent visible turn */
    size_t latest_turn_idx = s_chat_history.size();
    for (size_t i = s_chat_history.size(); i > 0; --i) {
        const auto &it = s_chat_history[i - 1];
        if (it.is_user && s_show_user_tx && !it.text.empty()) {
            latest_turn_idx = i - 1;
            break;
        }
        if (!it.is_user && eff_agent && !it.text.empty()) {
            latest_turn_idx = i - 1;
            /* Keep scanning one slot earlier in case its paired `You:` precedes it */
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
                s_chat_doc.append("\n------------------------\n");
            } else {
                s_chat_doc.push_back('\n');
            }
        }

        if (i == latest_turn_idx) {
            s_latest_turn_start_ofs = s_chat_doc.size();
        }

        if (it.is_user) {
            s_chat_doc.append(it.is_final ? "> You: " : "> You...: ");
            s_chat_doc.append(it.text);
            prev_was_user = true;
        } else {
            const bool multi_line =
                (it.text.find('\n') != std::string::npos) || (it.text.size() > 52);
            s_chat_doc.append(multi_line ? "Muse:\n" : "Muse: ");
            s_chat_doc.append(it.text);
            prev_was_user = false;
        }
        any_written = true;
    }

    if (mm == MUSE_MODE_LISTENING && s_show_user_tx && !s_turn_has_user_entry) {
        if (any_written) {
            s_chat_doc.append("\n------------------------\n");
        }
        s_latest_turn_start_ofs = s_chat_doc.size();
        s_chat_doc.append("> You...: (Listening... release OK to send)");
        any_written = true;
    } else if (mm == MUSE_MODE_THINKING && eff_agent &&
               !s_chat_history.empty() && s_chat_history.back().is_user) {
        if (any_written) {
            s_chat_doc.push_back('\n');
        }
        s_chat_doc.append("Muse: (Thinking...)");
        any_written = true;
    }

    note4::PaginateChapter(s_chat_doc, pm, &s_chat_pages);
    s_chat_doc_width_px = pm.max_width_px;
    s_chat_doc_lines = pm.max_lines;
    s_chat_doc_dirty = false;

    const size_t total_pages = std::max<size_t>(1, s_chat_pages.size());
    if (!s_chat_user_scrolled) {
        const size_t last_pg = total_pages - 1;
        const size_t turn_pg = note4::FindPageForOffset(s_chat_pages, s_latest_turn_start_ofs);
        /* If the latest turn fits on the final page, show the final page (which includes
         * previous conversation turns above it). If the latest turn is a long multi-page
         * structured response, anchor at the start of the latest turn so its opening
         * headings/steps are never cut off, while DOWN scrolls forward and UP scrolls to
         * past conversations! */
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
        s_native_muse_menu_active ||
        CheckMuseImageShown()) {
        return false;
    }
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    if (s_vol_toast_until_ms > 0 && now_ms < s_vol_toast_until_ms) {
        return false; /* Volume toast active: UP/DOWN adjusts volume */
    }
    return s_chat_pages.size() > 1;
}

void FormatBatteryBadge(char *out, size_t cap)
{
    if (s_bat_pct >= 0) {
        const char *tag = s_bat_full ? "F" : (s_bat_charging ? "+" : "");
        std::snprintf(out, cap, "%s%d%%", tag, s_bat_pct);
    } else if (s_bat_charging || s_bat_full) {
        std::snprintf(out, cap, "USB");
    } else {
        std::snprintf(out, cap, "--%%");
    }
}

void DrawTopHeader(note4_canvas_t *c, const char *left_title, const char *right_override = nullptr)
{
    const int cw = note4_canvas_width(c);
    note4_canvas_fill_rect(c, 0, 0, cw, 20, false);

    char right_stat[48];
    if (right_override) {
        std::snprintf(right_stat, sizeof(right_stat), "%s", right_override);
    } else {
        char bat[16];
        FormatBatteryBadge(bat, sizeof(bat));
        if (s_primary_mode == NOTE4_MODE_EBOOK) {
            std::snprintf(right_stat, sizeof(right_stat), "%dx  %s", s_font_scale, bat);
        } else {
            const int vol = muse_settings_volume();
            if (IsSpeakerEffectivelyMuted()) {
                std::snprintf(right_stat, sizeof(right_stat), "MUTE %s", bat);
            } else {
                std::snprintf(right_stat, sizeof(right_stat), "V%d%% %s", vol, bat);
            }
        }
    }

    const int rw = note4_font_text_width(right_stat, 1);
    const int rx = std::max(4, cw - rw - 6);
    note4_canvas_draw_text(c, rx, 2, right_stat, 1, false);
    const int max_title_w = std::max(40, rx - 12);
    note4_canvas_draw_text_clipped(c, 6, 2, left_title ? left_title : "", max_title_w, 1, false);
    note4_canvas_hline(c, 0, 20, cw, true);
}

void DrawBottomFooter(note4_canvas_t *c, const char *left_text,
                      const char *right_hint, int permille)
{
    const int cw = note4_canvas_width(c);
    const int ch = note4_canvas_height(c);
    const int fy = ch - 22;

    note4_canvas_fill_rect(c, 0, fy, cw, 22, false);
    if (permille >= 0) {
        note4_canvas_progress_bar(c, 0, fy, cw, 3, permille);
    } else {
        note4_canvas_hline(c, 0, fy, cw, true);
    }

    if (right_hint && right_hint[0] != '\0' && (!left_text || left_text[0] == '\0')) {
        note4_canvas_draw_text_clipped(c, 6, fy + 4, right_hint, cw - 12, 1, false);
        return;
    }

    int rw = 0;
    if (right_hint && right_hint[0] != '\0') {
        rw = note4_font_text_width(right_hint, 1);
        const int max_rw = (cw * 7) / 10;
        if (rw > max_rw) {
            rw = max_rw;
        }
        note4_canvas_draw_text_clipped(c, cw - rw - 6, fy + 4, right_hint, rw, 1, false);
    }
    if (left_text && left_text[0] != '\0') {
        const int max_lw = std::max(32, cw - rw - 16);
        note4_canvas_draw_text_clipped(c, 6, fy + 4, left_text, max_lw, 1, false);
    }
}

void BuildMainMenuEntries()
{
    s_menu_entries.clear();
    if (s_primary_mode == NOTE4_MODE_MUSE) {
        s_menu_entries.push_back({MenuAction::kSwitchMode, "Switch to eBook Mode", "2xOK"});
    } else {
        s_menu_entries.push_back({MenuAction::kSwitchMode, "Switch to Muse Mode", "2xOK"});
    }

    if (s_primary_mode == NOTE4_MODE_EBOOK) {
        char ch_badge[24];
        std::snprintf(ch_badge, sizeof(ch_badge), "%u",
                      static_cast<unsigned>(s_book.ChapterCount()));
        s_menu_entries.push_back({MenuAction::kToc, "Table of Contents", ch_badge});
        char bm_badge[24];
        std::snprintf(bm_badge, sizeof(bm_badge), "%u",
                      static_cast<unsigned>(s_bookmarks.size()));
        s_menu_entries.push_back({MenuAction::kBookmarks, "Bookmarks", bm_badge});
        s_menu_entries.push_back({MenuAction::kLibrary, "Book Library (/files)", ">"});
        s_menu_entries.push_back({MenuAction::kFontScale, "Reader Font Size",
                                  s_font_scale == 2 ? "2x" : "1x"});
    }

    s_menu_entries.push_back({MenuAction::kSpeakerToggle, "Speaker Audio",
                              muse_settings_speaker_on() ? "ON" : "MUTED"});
    char vol_badge[16];
    std::snprintf(vol_badge, sizeof(vol_badge), "%d%%", muse_settings_volume());
    s_menu_entries.push_back({MenuAction::kVolumeAdjust, "Speaker Volume", vol_badge});

    s_menu_entries.push_back({MenuAction::kUserTranscriptToggle, "My Transcript",
                              s_show_user_tx ? "ON" : "OFF"});
    s_menu_entries.push_back({MenuAction::kAgentTranscriptToggle, "Agent Transcript",
                              s_show_agent_tx ? "ON" : "OFF"});
    s_menu_entries.push_back({MenuAction::kMutedAutoTranscriptToggle, "Transcript When Muted",
                              s_auto_tx_when_muted ? "ON" : "OFF"});
    s_menu_entries.push_back({MenuAction::kMuseScreenStyleToggle, "Muse Screen Layout",
                              s_muse_transcript_screen ? "TEXT" : "FACE"});
    if (!s_chat_history.empty()) {
        char hist_badge[16];
        std::snprintf(hist_badge, sizeof(hist_badge), "%u",
                      static_cast<unsigned>(s_chat_history.size()));
        s_menu_entries.push_back({MenuAction::kClearChatHistory, "Clear Chat History", hist_badge});
    }

    char rot_badge[16];
    std::snprintf(rot_badge, sizeof(rot_badge), "%d deg", note4_rotation_degrees(s_rotation));
    s_menu_entries.push_back({MenuAction::kRotateScreen, "Screen Orientation", rot_badge});

    s_menu_entries.push_back({MenuAction::kDeskStatusMemo, "Desk Memo & Wi-Fi IP", ">"});
#if CONFIG_NOTE4_FEATURE_POMODORO
    s_menu_entries.push_back({MenuAction::kPomodoro, "Pomodoro Focus Timer",
                              s_pomo_running ? "RUN" : ">"});
#endif
    s_menu_entries.push_back({MenuAction::kCleanEink, "Clean E-Ink Screen", "NOW"});
    if (s_primary_mode == NOTE4_MODE_MUSE) {
        s_menu_entries.push_back({MenuAction::kOpenNativeMuseMenu, "Muse Pairing / System", ">"});
    }
    s_menu_entries.push_back({MenuAction::kPowerOff, "Power Off Device", "OFF"});
    s_menu_entries.push_back({MenuAction::kCloseMenu, "Close Menu", ""});

    if (s_menu_cursor >= s_menu_entries.size()) {
        s_menu_cursor = 0;
    }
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
    const int row_h = 21;
    const int avail_rows = std::max(1, (ch - 22 - 24) / row_h);

    size_t start = 0;
    if (selected >= static_cast<size_t>(avail_rows)) {
        start = selected - static_cast<size_t>(avail_rows) + 1;
    }

    int y = 24;
    for (int r = 0; r < avail_rows && (start + static_cast<size_t>(r)) < entries.size(); ++r) {
        const size_t idx = start + static_cast<size_t>(r);
        const bool sel = (idx == selected);
        const int box_x = 6;
        const int box_w = cw - 12;

        if (sel) {
            note4_canvas_fill_rect(c, box_x, y - 1, box_w, row_h - 1, true);
        }

        int badge_w = 0;
        if (!entries[idx].badge.empty()) {
            badge_w = note4_font_text_width(entries[idx].badge.c_str(), 1);
            const int bx = box_x + box_w - badge_w - 6;
            note4_canvas_draw_text(c, bx, y + 1, entries[idx].badge.c_str(), 1, sel);
        }

        const int max_label_w = std::max(40, box_w - badge_w - (badge_w > 0 ? 18 : 12));
        note4_canvas_draw_text_clipped(c, box_x + 6, y + 1,
                                       entries[idx].label.c_str(),
                                       max_label_w, 1, sel);
        y += row_h;
    }

    /* Show real physical button locations on ZecTrix NOTE4 for current orientation */
    DrawBottomFooter(c, nullptr, note4_orient_menu_hint(s_rotation), -1);
}

void RenderSimpleList(note4_canvas_t *c,
                      const char *title,
                      const std::vector<std::string> &items,
                      size_t selected)
{
    std::vector<MenuEntry> entries;
    entries.reserve(items.size());
    for (const auto &s : items) {
        entries.push_back({MenuAction::kCloseMenu, s, ""});
    }
    RenderTwoColMenu(c, title, entries, selected);
}

const char *MuseModeLabel(muse_mode_t mode)
{
    switch (mode) {
        case MUSE_MODE_LISTENING: return "LISTENING...";
        case MUSE_MODE_THINKING:  return "THINKING...";
        case MUSE_MODE_SPEAKING:  return "SPEAKING";
        default:                  return MusePairedReady() ? "READY" : "SETUP / BLE";
    }
}

void RenderMuseTranscriptView(note4_canvas_t *c)
{
    note4_canvas_clear(c, true);
    const int cw = note4_canvas_width(c);
    const int ch = note4_canvas_height(c);

    float secs = 0.0f;
    const muse_mode_t mm = muse_state_mode(&secs);
    char hdr[64];
    std::snprintf(hdr, sizeof(hdr), "Muse \xC2\xB7 %s", MuseModeLabel(mm));
    DrawTopHeader(c, hdr);

    int y = 24;
    const int bottom_limit = ch - 24;
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    const bool vol_toast = (now_ms < s_vol_toast_until_ms);

    /* Live Volume Bar Toast when adjusting UP/DOWN (or toggled via single OK click) */
    if (vol_toast) {
        const int vol = muse_settings_volume();
        const bool muted = IsSpeakerEffectivelyMuted();
        note4_canvas_rect(c, 8, y, cw - 16, 26, true);
        char vtxt[32];
        if (muted) {
            std::snprintf(vtxt, sizeof(vtxt), "Speaker Muted (%d%%)", vol);
        } else {
            std::snprintf(vtxt, sizeof(vtxt), "Volume: %d%%", vol);
        }
        note4_canvas_draw_text(c, 14, y + 5, vtxt, 1, false);
        const int bar_x = std::min(cw - 40, 14 + note4_font_text_width(vtxt, 1) + 10);
        const int bar_w = cw - 16 - bar_x;
        if (bar_w >= 36) {
            note4_canvas_progress_bar(c, bar_x, y + 8, bar_w, 10, muted ? 0 : vol * 10);
        }
        y += 30;
    }

    const note4::PageMetrics pm = CurrentChatMetricsLocked(y, bottom_limit);
    if (s_chat_doc_dirty ||
        pm.max_width_px != s_chat_doc_width_px ||
        pm.max_lines != s_chat_doc_lines ||
        mm == MUSE_MODE_LISTENING ||
        mm == MUSE_MODE_THINKING) {
        RebuildChatDocumentLocked(pm, mm);
    }

    if (s_chat_doc.empty()) {
        /* Clean Desk Ready Card on white e-paper before any conversation exists */
        char ip[24] = {0};
        const bool has_ip = note4_http_get_lan_ip(ip, static_cast<int>(sizeof(ip)));

        const char *talk_line = (mm == MUSE_MODE_LISTENING)
            ? "Listening... release OK when done speaking."
            : "Hold front OK button to talk to Muse.";
        note4_canvas_draw_text_clipped(c, 10, y + 2, talk_line,
                                       cw - 20, 1, false);
        y += 23;

        if (!s_show_user_tx && !IsEffectiveAgentTranscriptOn()) {
            note4_canvas_draw_text_clipped(c, 10, y,
                                           "Transcripts hidden in Menu (Hold UP+OK).",
                                           cw - 20, 1, false);
            y += 20;
        } else if (IsSpeakerEffectivelyMuted()) {
            note4_canvas_draw_text_clipped(c, 10, y,
                                           "Speaker Muted: Agent transcript is ON.",
                                           cw - 20, 1, false);
            y += 20;
        } else {
            const char *vol_hint = (s_rotation == NOTE4_ROT_90 || s_rotation == NOTE4_ROT_270)
                ? "OK:FACE/TEXT | 2xOK:Book | Hold OK:Talk"
                : "OK: FACE/TEXT | 2xOK: eBook | Hold OK: Talk";
            note4_canvas_draw_text_clipped(c, 10, y, vol_hint, cw - 20, 1, false);
            y += 20;
        }

        if (has_ip) {
            char portal[64];
            if (CONFIG_NOTE4_UPLOAD_SERVER_PORT == 80) {
                std::snprintf(portal, sizeof(portal), "Book Portal: http://%s/", ip);
            } else {
                std::snprintf(portal, sizeof(portal), "Portal: http://%s:%d/",
                              ip, CONFIG_NOTE4_UPLOAD_SERVER_PORT);
            }
            note4_canvas_draw_text_clipped(c, 10, y, portal, cw - 20, 1, false);
            y += 22;
        } else if (s_pomo_running) {
            char pline[48];
            const uint32_t rem = static_cast<uint32_t>(std::max(0, s_pomo_seconds_left));
            std::snprintf(pline, sizeof(pline), "Pomodoro Focus: %02u:%02u remaining",
                          static_cast<unsigned>(rem / 60U),
                          static_cast<unsigned>(rem % 60U));
            note4_canvas_draw_text_clipped(c, 10, y, pline, cw - 20, 1, false);
            y += 22;
        }

        if (y + 48 < bottom_limit && !s_memo_text.empty()) {
            note4_canvas_hline(c, 10, y, cw - 20, true);
            y += 6;
            note4_canvas_draw_text(c, 10, y, "[Desk Memo]", 1, false);
            y += 18;
            note4::PageMetrics mm_cfg;
            mm_cfg.max_width_px = cw - 20;
            mm_cfg.max_lines = std::max(1, (bottom_limit - y) / 18);
            mm_cfg.font_scale = 1;
            std::vector<note4::TextLineSpan> mlines;
            note4::WrapSinglePage(s_memo_text, 0, mm_cfg, &mlines);
            for (const auto &ln : mlines) {
                if (y + 16 > bottom_limit) break;
                if (ln.length > 0) {
                    note4_canvas_draw_text_n(c, 10, y,
                                             s_memo_text.data() + ln.start_offset,
                                             ln.length, 1, false);
                }
                y += 18;
            }
        }

        DrawBottomFooter(c, nullptr, note4_orient_muse_hint(s_rotation), -1);
        return;
    }

    const size_t total_pages = std::max<size_t>(1, s_chat_pages.size());
    if (s_chat_page_idx >= total_pages) {
        s_chat_page_idx = total_pages - 1;
    }

    std::vector<note4::TextLineSpan> lines;
    note4::WrapSinglePage(s_chat_doc, s_chat_pages[s_chat_page_idx], pm, &lines);
    const int lh = note4_font_line_height(1);
    for (const auto &ln : lines) {
        if (y + 16 > bottom_limit) break;
        if (ln.length > 0) {
            note4_canvas_draw_text_n(c, 8, y,
                                     s_chat_doc.data() + ln.start_offset,
                                     ln.length, 1, false);
        }
        y += lh;
    }

    if (total_pages > 1) {
        char pg_lbl[24];
        std::snprintf(pg_lbl, sizeof(pg_lbl), "Pg %u/%u",
                      static_cast<unsigned>(s_chat_page_idx + 1),
                      static_cast<unsigned>(total_pages));
        const bool portrait = (s_rotation == NOTE4_ROT_90 || s_rotation == NOTE4_ROT_270);
        const char *hint = portrait
            ? "L/R:Pg OK:Face 2x:Bk"
            : "Up/Dn:Page | OK:Face | 2x:Book";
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
    const int md_w = cw - 16;
    const int md_h = ch - 6 - 19;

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

    /* Full-screen Markdown body starting right at y=6 with zero wasted top header bar */
    note4::RenderRichMarkdownPage(c, s_md_doc, s_info_page_idx, 8, 6, md_w);

    /* Sleek 18 px bottom status micro-bar */
    const int fy = ch - 18;
    note4_canvas_hline(c, 0, fy, cw, true);
    const bool portrait = (s_rotation == NOTE4_ROT_90 || s_rotation == NOTE4_ROT_270);
    if (total_pages > 1) {
        char pg_lbl[24];
        std::snprintf(pg_lbl, sizeof(pg_lbl), "Pg %u/%u",
                      static_cast<unsigned>(s_info_page_idx + 1),
                      static_cast<unsigned>(total_pages));
        note4_canvas_draw_text(c, 6, fy + 1, pg_lbl, 1, false);
        const char *hint = portrait ? "L/R:Page OK:Exit" : "Up/Dn:Page | OK:Exit";
        const int hw = note4_font_text_width(hint, 1);
        const int hx = std::max(72, cw - hw - 6);
        note4_canvas_draw_text_clipped(c, hx, fy + 1, hint, cw - hx - 4, 1, false);
        const int bx = 6 + note4_font_text_width(pg_lbl, 1) + 8;
        const int bw = hx - bx - 8;
        if (bw >= 24) {
            const int permille = static_cast<int>(((s_info_page_idx + 1) * 1000) / total_pages);
            note4_canvas_progress_bar(c, bx, fy + 6, bw, 6, permille);
        }
    } else {
        const char *hint = portrait ? "OK:Exit | Hold OK:Talk" : "OK: Exit  |  Hold OK: Talk";
        const int hw = note4_font_text_width(hint, 1);
        note4_canvas_draw_text(c, std::max(6, cw - hw - 6), fy + 1, hint, 1, false);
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

    char big[32];
    if (muted) {
        std::snprintf(big, sizeof(big), "%d%% (MUTED)", vol);
    } else {
        std::snprintf(big, sizeof(big), "%d%%", vol);
    }
    const int cy = ch / 2 - 36;
    note4_canvas_draw_text_centered(c, cy, big, 2, false);
    note4_canvas_progress_bar(c, 20, cy + 44, cw - 40, 16, vol * 10);

    const char *sub = (s_rotation == NOTE4_ROT_90 || s_rotation == NOTE4_ROT_270)
        ? "Left / Right: -5% / +5% (Hold to ramp)"
        : "Up / Down: +5% / -5% (Hold to ramp)";
    note4_canvas_draw_text_centered(c, cy + 72, sub, 1, false);
    DrawBottomFooter(c, nullptr, "Front OK: Done", -1);
}

void RenderPowerOffConfirm(note4_canvas_t *c)
{
    note4_canvas_clear(c, true);
    DrawTopHeader(c, "Power Off Device");
    const int ch = note4_canvas_height(c);
    const int cy = ch / 2 - 36;
    note4_canvas_draw_text_centered(c, cy, "Shut down ZecTrix NOTE4?", 1, false);
    note4_canvas_draw_text_centered(c, cy + 26, "Front OK = Power Off Now", 1, true);
    note4_canvas_draw_text_centered(c, cy + 52, "Side Up/Down = Cancel", 1, false);
    DrawBottomFooter(c, nullptr, "Wake again anytime with Front OK", -1);
}

void RenderEmptyLibraryCard(note4_canvas_t *c)
{
    const int cw = note4_canvas_width(c);
    DrawTopHeader(c, "NOTE4 eBook Reader");

    int y = 30;
    note4_canvas_draw_text_clipped(c, 10, y, "No EPUB / TXT / MD book found.", cw - 20, 1, false);
    y += 24;

    if (!s_book_error.empty()) {
        std::string err_line = "Note: " + s_book_error;
        note4_canvas_draw_text_clipped(c, 10, y, err_line.c_str(), cw - 20, 1, false);
        y += 22;
    }

    char ip[24] = {0};
    if (note4_http_get_lan_ip(ip, static_cast<int>(sizeof(ip)))) {
        note4_canvas_rect(c, 8, y, cw - 16, 70, true);
        y += 8;
        note4_canvas_draw_text_clipped(c, 14, y, "Upload Books over Wi-Fi:", cw - 28, 1, false);
        y += 20;
        char url_line[64];
        if (CONFIG_NOTE4_UPLOAD_SERVER_PORT == 80) {
            std::snprintf(url_line, sizeof(url_line), "1. Open http://%s/", ip);
        } else {
            std::snprintf(url_line, sizeof(url_line), "1. Open http://%s:%d/",
                          ip, CONFIG_NOTE4_UPLOAD_SERVER_PORT);
        }
        note4_canvas_draw_text_clipped(c, 14, y, url_line, cw - 28, 1, false);
        y += 19;
        char curl_line[80];
        std::snprintf(curl_line, sizeof(curl_line), "2. curl -T book.epub http://%s/book", ip);
        note4_canvas_draw_text_clipped(c, 14, y, curl_line, cw - 28, 1, false);
    } else {
        note4_canvas_draw_text_clipped(c, 10, y, "Connect Wi-Fi in Muse to enable LAN upload.",
                                       cw - 20, 1, false);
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
    int y = 24;
    const std::string &txt = s_book.CachedChapterText();
    for (const auto &span : lines) {
        if (span.length > 0) {
            note4_canvas_draw_text_n(c, 8, y,
                                     txt.data() + span.start_offset,
                                     span.length,
                                     s_font_scale,
                                     false);
        }
        y += lh;
    }

    const size_t total_pages = std::max<size_t>(1, s_page_offsets.size());
    char left_foot[48];
    std::snprintf(left_foot, sizeof(left_foot), "Ch %u/%u Pg %u/%u",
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
        ? "2xOK:Muse L+OK:Menu"
        : "2xOK:Muse Up+OK:Menu";
    DrawBottomFooter(c, left_foot, short_hint, permille);
}

void RenderDeskStatusAndMemo(note4_canvas_t *c)
{
    note4_canvas_clear(c, true);
    const int cw = note4_canvas_width(c);
    const int ch = note4_canvas_height(c);
    DrawTopHeader(c, "Desk Memo & Status");

    int y = 25;
    time_t now = std::time(nullptr);
    struct tm tmv;
    gmtime_r(&now, &tmv);
    char clock_buf[64];
    if (now >= 1735689600) {
        std::snprintf(clock_buf, sizeof(clock_buf), "%04d-%02d-%02d %02d:%02d UTC%s",
                      tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                      tmv.tm_hour, tmv.tm_min,
                      note4_rtc_is_ready() ? " (RTC)" : "");
    } else {
        std::snprintf(clock_buf, sizeof(clock_buf), "Clock waiting for Wi-Fi sync");
    }
    note4_canvas_draw_text_clipped(c, 8, y, clock_buf, cw - 16, 1, false);
    y += 19;

    char ip[24] = {0};
    char net_line[72];
    if (note4_http_get_lan_ip(ip, static_cast<int>(sizeof(ip)))) {
        std::snprintf(net_line, sizeof(net_line), "LAN Portal: http://%s/", ip);
    } else {
        std::snprintf(net_line, sizeof(net_line), "Wi-Fi: Disconnected");
    }
    note4_canvas_draw_text_clipped(c, 8, y, net_line, cw - 16, 1, false);
    y += 19;

    size_t fs_tot = 0, fs_used = 0;
    (void)esp_littlefs_info("files", &fs_tot, &fs_used);
    char pwr_line[80];
    std::snprintf(pwr_line, sizeof(pwr_line),
                  "Bat: %d%% (%dmV)%s | FS: %.1f/%.1fMB",
                  s_bat_pct >= 0 ? s_bat_pct : 0, s_bat_mv,
                  s_bat_full ? " FULL" : (s_bat_charging ? " CHG" : ""),
                  static_cast<double>(fs_used) / 1048576.0,
                  static_cast<double>(fs_tot) / 1048576.0);
    note4_canvas_draw_text_clipped(c, 8, y, pwr_line, cw - 16, 1, false);
    y += 22;

    const int box_h = ch - y - 26;
    if (box_h > 30) {
        note4_canvas_rect(c, 6, y, cw - 12, box_h, true);
        note4_canvas_draw_text(c, 12, y + 4, "[Sticky Memo]", 1, false);

        note4::PageMetrics mm;
        mm.max_width_px = cw - 24;
        mm.max_lines = std::max(1, (box_h - 24) / 18);
        mm.font_scale = 1;
        std::vector<note4::TextLineSpan> mlines;
        note4::WrapSinglePage(s_memo_text, 0, mm, &mlines);

        int my = y + 23;
        for (const auto &sp : mlines) {
            if (sp.length > 0) {
                note4_canvas_draw_text_n(c, 12, my,
                                         s_memo_text.data() + sp.start_offset,
                                         sp.length, 1, false);
            }
            my += 18;
        }
    }

    DrawBottomFooter(c, nullptr, "Front OK: Back", -1);
}

void RenderPomodoro(note4_canvas_t *c)
{
    note4_canvas_clear(c, true);
    const int cw = note4_canvas_width(c);
    DrawTopHeader(c, "Pomodoro Focus Timer");

    const char *phase = s_pomo_break_phase ? "SHORT BREAK (5m)" : "DEEP FOCUS (25m)";
    note4_canvas_draw_text_centered(c, 42, phase, 1, false);

    const int mins = s_pomo_seconds_left / 60;
    const int secs = s_pomo_seconds_left % 60;
    char big_time[24];
    std::snprintf(big_time, sizeof(big_time), "%02d:%02d", mins, secs);
    note4_canvas_draw_text_centered(c, 76, big_time, 2, false);

    const int total_sec = s_pomo_break_phase ? (5 * 60) : (25 * 60);
    const int elapsed_permille = ((total_sec - s_pomo_seconds_left) * 1000) / total_sec;
    note4_canvas_progress_bar(c, 24, 124, cw - 48, 14, elapsed_permille);

    char sess[64];
    std::snprintf(sess, sizeof(sess), "%s  |  Done: %d",
                  s_pomo_running ? "RUNNING" : "PAUSED", s_pomo_completed);
    note4_canvas_draw_text_centered(c, 152, sess, 1, false);
    note4_canvas_draw_text_centered(c, 184, "Up: Start/Pause | Dn: Reset", 1, false);

    DrawBottomFooter(c, nullptr, "Front OK: Back", -1);
}

void RenderCanvasLocked()
{
    if (!s_comp_canvas) return;
    note4_canvas_set_rotation(s_comp_canvas, s_rotation);

    switch (s_overlay) {
        case OverlayView::kMainMenu:
            BuildMainMenuEntries();
            RenderTwoColMenu(s_comp_canvas,
                             s_primary_mode == NOTE4_MODE_MUSE ? "Muse Menu" : "eBook Menu",
                             s_menu_entries, s_menu_cursor);
            break;
        case OverlayView::kVolumeAdjust:
            RenderVolumeAdjustOverlay(s_comp_canvas);
            break;
        case OverlayView::kPowerOffConfirm:
            RenderPowerOffConfirm(s_comp_canvas);
            break;
        case OverlayView::kAgentInfoCard:
            RenderAgentInfoCard(s_comp_canvas);
            break;
        case OverlayView::kDeskStatusMemo:
            RenderDeskStatusAndMemo(s_comp_canvas);
            break;
        case OverlayView::kPomodoro:
            RenderPomodoro(s_comp_canvas);
            break;
        case OverlayView::kTocPicker: {
            std::vector<std::string> items;
            for (size_t i = 0; i < s_book.ChapterCount(); ++i) {
                char buf[112];
                std::snprintf(buf, sizeof(buf), "%s%u. %s",
                              (i == s_chapter_idx) ? "* " : "  ",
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
                items.push_back(std::string(act ? "* " : "  ") + fname);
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
}

void RequestReturnToActiveScreenLocked(bool force_full)
{
    if (note4_companion_owns_screen()) {
        RequestRenderLocked(force_full);
    } else {
        note4_board_request_lvgl_full_refresh();
    }
}

void OnPeriodicTimer(void *arg)
{
    (void)arg;
    (void)note4_rtc_sync_from_system_time();

    Lock();
    bool need_redraw = false;

    if (s_pomo_running) {
        const int64_t now_us = esp_timer_get_time();
        const int elapsed = static_cast<int>((now_us - s_pomo_last_tick_us) / 1000000LL);
        if (elapsed >= 1) {
            s_pomo_last_tick_us = now_us;
            const int prev_min = s_pomo_seconds_left / 60;
            s_pomo_seconds_left -= elapsed;
            if (s_pomo_seconds_left <= 0) {
                if (!s_pomo_break_phase) {
                    s_pomo_completed++;
                    s_pomo_break_phase = true;
                    s_pomo_seconds_left = 5 * 60;
                } else {
                    s_pomo_break_phase = false;
                    s_pomo_seconds_left = 25 * 60;
                    s_pomo_running = false;
                }
                need_redraw = (s_overlay == OverlayView::kPomodoro);
            } else if (s_overlay == OverlayView::kPomodoro) {
                const int cur_min = s_pomo_seconds_left / 60;
                if (cur_min != prev_min || s_pomo_seconds_left < 60) {
                    need_redraw = true;
                }
            }
        }
    }

    static int s_last_clock_min = -1;
    if (s_overlay == OverlayView::kDeskStatusMemo) {
        time_t now = std::time(nullptr);
        const int cur_min = static_cast<int>((now / 60) % 60);
        if (cur_min != s_last_clock_min) {
            s_last_clock_min = cur_min;
            need_redraw = true;
        }
    }

    if (need_redraw && note4_companion_owns_screen()) {
        RequestRenderLocked(false);
    }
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
    conf.base_path = "/files";
    conf.partition_label = "files";
    conf.format_if_mount_failed = true;
    conf.dont_mount = false;

    esp_err_t err = esp_vfs_littlefs_register(&conf);
    if (err == ESP_OK || err == ESP_ERR_INVALID_STATE) {
        s_storage_mounted = true;
        mkdir("/files/books", 0755);
        return ESP_OK;
    }
    ESP_LOGE(TAG, "LittleFS mount failed on 'files': %s", esp_err_to_name(err));
    return err;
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

    nvs_handle_t h;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &h) == ESP_OK) {
        uint8_t rot = 0, fsc = 1, utx = 1, atx = 1, mtx = 1, mlay = 0;
        uint32_t ch = 0, ofs = 0;
        if (nvs_get_u8(h, "rot", &rot) == ESP_OK) {
            s_rotation = static_cast<note4_rotation_t>(rot & 3U);
        }
        if (nvs_get_u8(h, "fscale", &fsc) == ESP_OK) {
            s_font_scale = (fsc >= 2) ? 2 : 1;
        }
        if (nvs_get_u8(h, "utx", &utx) == ESP_OK) s_show_user_tx = (utx != 0);
        if (nvs_get_u8(h, "atx", &atx) == ESP_OK) s_show_agent_tx = (atx != 0);
        if (nvs_get_u8(h, "mtx", &mtx) == ESP_OK) s_auto_tx_when_muted = (mtx != 0);
        if (nvs_get_u8(h, "mlay", &mlay) == ESP_OK) s_muse_transcript_screen = (mlay != 0);
        if (nvs_get_u32(h, "chap", &ch) == ESP_OK) s_chapter_idx = ch;
        if (nvs_get_u32(h, "ofs", &ofs) == ESP_OK) s_char_offset = ofs;

        char bpath[96] = {0};
        size_t blen = sizeof(bpath);
        if (nvs_get_str(h, "book", bpath, &blen) == ESP_OK && bpath[0] != '\0') {
            s_active_book_path = bpath;
        }
        nvs_close(h);
    }

    (void)muse_settings_set_rotation(static_cast<int>(s_rotation));

    note4_canvas_init(s_comp_canvas, s_rotation);
    note4_canvas_init(s_last_muse_canvas, s_rotation);
    SyncMuseCaptionPageSize();

    (void)note4_companion_ensure_storage();
    LoadMemoFromDisk();
    LoadChatHistoryFromDisk();
    ScanLibraryFiles();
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
            (void)esp_timer_start_periodic(s_minute_timer, 5ULL * 1000000ULL);
        }
    }

    ESP_LOGI(TAG, "NOTE4 UI ready (rot=%d deg, layout=%s, font=%dx, history=%u msgs, book=%s)",
             note4_rotation_degrees(s_rotation),
             s_muse_transcript_screen ? "TEXT" : "FACE",
             s_font_scale,
             static_cast<unsigned>(s_chat_history.size()),
             s_active_book_path.c_str());
    return ESP_OK;
}

extern "C" void note4_companion_update_power_cache(int pct, int mv, bool charging, bool full)
{
    s_bat_pct = pct;
    s_bat_mv = mv;
    s_bat_charging = charging;
    s_bat_full = full;
    if (pct != s_last_bat_drawn) {
        s_last_bat_drawn = pct;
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
    s_overlay = OverlayView::kNone;
    s_primary_mode = mode;
    if (mode == NOTE4_MODE_EBOOK) {
        s_pending_open_if_needed = true;
        RequestRenderLocked(force_full_refresh);
    } else {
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

extern "C" bool note4_companion_owns_screen(void)
{
    if (s_primary_mode == NOTE4_MODE_EBOOK) {
        return true;
    }
    if (s_overlay != OverlayView::kNone) {
        return true;
    }
    SyncNativeMuseMenuFlag();
    /* In Muse mode: yield to LVGL during BLE pairing, native Muse menu, or image display */
    if (!MusePairedReady() || s_native_muse_menu_active || CheckMuseImageShown()) {
        return false;
    }
    return s_muse_transcript_screen;
}

extern "C" bool note4_companion_is_native_menu_active(void)
{
    SyncNativeMuseMenuFlag();
    return s_native_muse_menu_active;
}

extern "C" bool note4_companion_wants_immediate_ok(void)
{
    /* Menus & dialogs intercept single-click OK immediately. On primary Muse views
     * and Full-Screen Markdown (`kAgentInfoCard`), OK stays unblocked so Hold OK
     * starts Push-to-Talk, 2x OK switches Muse <-> eBook, and 1x OK switches FACE <-> TEXT
     * (or exits the Markdown/Image screen). */
    return s_overlay != OverlayView::kNone && s_overlay != OverlayView::kAgentInfoCard;
}

extern "C" bool note4_companion_is_menu_open(void)
{
    switch (s_overlay) {
        case OverlayView::kMainMenu:
        case OverlayView::kTocPicker:
        case OverlayView::kBookmarks:
        case OverlayView::kLibraryPicker:
        case OverlayView::kPowerOffConfirm:
        case OverlayView::kDeskStatusMemo:
        case OverlayView::kPomodoro:
            return true;
        case OverlayView::kNone:
        case OverlayView::kVolumeAdjust:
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

    s_vol_toast_until_ms = (esp_timer_get_time() / 1000LL) + 2500;
    s_muse_dirty = true;
    s_chat_doc_dirty = true;

    /* Show native vertical Volume Bar in FACE mode as well! */
    muse_ui_show_volume_hint(spk_on ? next : 0);
    note4_board_notify_epd();
    Unlock();
}

extern "C" void note4_companion_on_user_transcript(const char *utf8_text, bool is_final)
{
    if (!utf8_text || utf8_text[0] == '\0') return;
    Lock();
    std::string norm = note4::FormatStructuredMarkdown(
        utf8_text, std::strlen(utf8_text), NOTE4_DO_TRANSLIT);
    if (norm.empty()) {
        Unlock();
        return;
    }

    bool changed = false;
    if (!s_chat_history.empty() && s_chat_history.back().is_user &&
        (!s_chat_history.back().is_final || s_listening_turn_open ||
         s_chat_history.back().text == norm)) {
        if (s_chat_history.back().text != norm || s_chat_history.back().is_final != is_final) {
            s_chat_history.back().text = std::move(norm);
            s_chat_history.back().is_final = is_final;
            changed = true;
        }
    } else if (!s_chat_history.empty() && !s_chat_history.back().is_user &&
               !s_chat_history.back().is_final && !s_turn_has_user_entry) {
        /* Under VOICE_NOTE=1, `message.user` can arrive right after `delta.message_start`:
         * insert `You:` right above the active assistant reply so chronological order holds! */
        ChatHistoryItem uitem;
        uitem.is_user = true;
        uitem.is_final = is_final;
        uitem.text = std::move(norm);
        s_chat_history.insert(s_chat_history.end() - 1, std::move(uitem));
        changed = true;
    } else {
        /* Avoid duplicate final `message.user` echo if identical to the latest user turn */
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
            changed = true;
        }
    }

    s_turn_has_user_entry = true;
    if (is_final) {
        s_listening_turn_open = false;
        s_pending_history_save = true;
    }

    if (changed) {
        TrimChatHistoryLocked();
        s_chat_user_scrolled = false;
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
    std::string formatted = note4::FormatStructuredMarkdown(
        utf8_text, std::strlen(utf8_text), NOTE4_DO_TRANSLIT);
    if (formatted.empty()) {
        Unlock();
        return;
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
    /* Upgrade an in-flight BLE-subs or anonymous assistant slot from the same turn */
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
        /* Never let an accidental shorter partial clobber a longer accumulated message */
        if (is_final || formatted.size() >= slot.text.size()) {
            if (slot.text != formatted || slot.is_final != is_final) {
                slot.text = std::move(formatted);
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
        aitem.text = std::move(formatted);
        s_chat_history.push_back(std::move(aitem));
        changed = true;
    }

    s_listening_turn_open = false;
    if (is_final) {
        s_pending_history_save = true;
    }
    if (changed) {
        TrimChatHistoryLocked();
        s_chat_doc_dirty = true;
        s_muse_dirty = true;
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
    if (!s_ble_subs_have_id || reply_id != s_ble_subs_reply_id) {
        s_ble_subs_have_id = true;
        s_ble_subs_reply_id = reply_id;
        s_ble_subs_accum.clear();
    }
    if ((flags & 0x02U) != 0 && char_offset < s_ble_subs_accum.size()) {
        s_ble_subs_accum.resize(char_offset);
    }
    if (char_offset >= s_ble_subs_accum.size() || (flags & 0x02U) != 0) {
        if (s_ble_subs_accum.size() < kMaxSingleMsgBytes) {
            s_ble_subs_accum.append(chunk_utf8);
        }
    }

    /* If Wi-Fi `/chat/subscribe` already delivered full Markdown text for the active
     * turn, keep Wi-Fi's structured formatting rather than overwriting with plain BLE words. */
    if (!s_chat_history.empty() && !s_chat_history.back().is_user &&
        !s_chat_history.back().from_ble_subs && !s_chat_history.back().is_final) {
        Unlock();
        return;
    }

    std::string formatted = note4::FormatStructuredMarkdown(
        s_ble_subs_accum.data(), s_ble_subs_accum.size(), NOTE4_DO_TRANSLIT);
    if (formatted.empty()) {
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
        slot.text = std::move(formatted);
        slot.is_final = slot.is_final || is_final;
    } else {
        ChatHistoryItem aitem;
        aitem.is_user = false;
        aitem.is_final = is_final;
        aitem.from_ble_subs = true;
        aitem.msg_id = ble_id;
        aitem.text = std::move(formatted);
        s_chat_history.push_back(std::move(aitem));
    }

    if (is_final) {
        s_pending_history_save = true;
    }
    TrimChatHistoryLocked();
    s_chat_doc_dirty = true;
    s_muse_dirty = true;
    note4_board_notify_epd();
    Unlock();
}

extern "C" void note4_companion_notify_muse_image(bool active, int duration_ms)
{
    if (active) {
        s_muse_image_active = true;
        if (duration_ms > 0) {
            s_muse_image_until_ms = (esp_timer_get_time() / 1000LL) + duration_ms;
        } else if (duration_ms == 0 && s_muse_image_until_ms == 0) {
            s_muse_image_until_ms = 0;
        }
        note4_board_notify_epd();
    } else {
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
                note4_board_request_lvgl_full_refresh();
            }
        }
    }
}

extern "C" bool note4_companion_service_worker(note4_canvas_t *out_canvas, bool *out_force_full)
{
    if (!s_comp_canvas || !out_canvas || !out_force_full) return false;

    bool do_hide_lvgl_img = false;
    Lock();
    if (s_pending_hide_lvgl_image) {
        s_pending_hide_lvgl_image = false;
        do_hide_lvgl_img = true;
    }
    Unlock();
    if (do_hide_lvgl_img) {
        muse_ui_image_hide();
    }

    Lock();
    /* 1. Execute deferred flash / filesystem tasks safely on epd_worker_task's internal stack */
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

    /* 2. Check timed image expiry and native menu auto-close */
    bool img_expired = false;
    (void)CheckMuseImageShown(&img_expired);
    if (img_expired) {
        RequestReturnToActiveScreenLocked(true);
    }
    SyncNativeMuseMenuFlag();

    /* 3. Track pairing transitions & live Muse mode transitions */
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
        if (cur_mode == static_cast<int>(MUSE_MODE_LISTENING) &&
            s_last_muse_mode != static_cast<int>(MUSE_MODE_LISTENING)) {
            /* Start a fresh turn BELOW past conversation history (never erase history!) */
            for (auto &it : s_chat_history) {
                it.is_final = true;
            }
            s_listening_turn_open = true;
            s_turn_has_user_entry = false;
            s_chat_user_scrolled = false;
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
            }
            s_chat_doc_dirty = true;
        } else {
            s_chat_doc_dirty = true;
        }
        s_last_muse_mode = cur_mode;
        s_muse_dirty = true;
    }

    const int vol = muse_settings_volume();
    const bool spk = muse_settings_speaker_on();
    if (vol != s_last_vol_drawn || spk != s_last_spk_drawn) {
        s_last_vol_drawn = vol;
        s_last_spk_drawn = spk;
        s_muse_dirty = true;
    }

    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    if (s_vol_toast_until_ms > 0 && now_ms >= s_vol_toast_until_ms) {
        s_vol_toast_until_ms = 0;
        s_chat_doc_dirty = true;
        s_muse_dirty = true;
    }

    /* Acknowledge pending hint stay on TEXT mode WITHOUT overwriting full assistant
     * replies with short 2-line `muse_state_caption` slices! */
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
        (s_primary_mode == NOTE4_MODE_MUSE &&
         s_overlay == OverlayView::kNone &&
         s_muse_dirty &&
         (now_ms - s_last_muse_draw_ms) >= 260);

    if (!s_comp_needs_render && !auto_muse_due) {
        Unlock();
        return false;
    }

    const bool first_boot_draw =
        (s_primary_mode == NOTE4_MODE_MUSE &&
         s_overlay == OverlayView::kNone &&
         s_last_muse_draw_ms == 0);

    RenderCanvasLocked();
    std::memcpy(out_canvas, s_comp_canvas, sizeof(note4_canvas_t));
    *out_force_full = s_comp_force_full || first_boot_draw;
    s_comp_needs_render = false;
    s_comp_force_full = false;
    Unlock();
    return true;
}

extern "C" void note4_companion_poll_muse_transcript(void)
{
    /* Handled inside note4_companion_service_worker() */
}

extern "C" bool note4_agent_show_markdown(const char *title,
                                          const char *markdown_utf8,
                                          bool save_memo)
{
    if (!markdown_utf8) markdown_utf8 = "";
    /* Safe to call from noise_ctrl_task (PSRAM stack): zero flash/SPI I/O here! */
    muse_state_set_asleep(false);
    muse_state_poke();

    Lock();
    s_muse_image_active = false;
    s_muse_image_until_ms = 0;
    s_pending_hide_lvgl_image = true;

    s_info_title = (title && title[0]) ? std::string(title) : std::string();
    std::string combined;
    /* Prepend `# title` onto Page 1 only when explicitly supplied and not already a `#` heading */
    const char *lead = markdown_utf8;
    while (*lead == ' ' || *lead == '\n' || *lead == '\r' || *lead == '\t') ++lead;
    if (!s_info_title.empty() && *lead != '#') {
        combined.append("# ");
        combined.append(s_info_title);
        combined.append("\n\n");
    }
    combined.append(markdown_utf8);
    s_info_raw_md = std::move(combined);
    s_info_page_idx = 0;
    ReflowInfoCard();

    if (save_memo && markdown_utf8[0] != '\0') {
        s_memo_text = note4::FormatStructuredMarkdown(
            markdown_utf8, std::strlen(markdown_utf8), NOTE4_DO_TRANSLIT);
        s_pending_memo_save = true;
    }

    s_primary_mode = NOTE4_MODE_MUSE;
    s_overlay = OverlayView::kAgentInfoCard;
    RequestRenderLocked(true);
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

extern "C" bool note4_companion_dispatch_event(note4_ui_event_t ev)
{
    Lock();

    /* 1. Global Hold UP + OK chord: opens Unified Menu (or closes it if open) */
    if (ev == NOTE4_EV_MENU_CHORD) {
        s_native_muse_menu_active = false;
        muse_menu_close();
        if (s_overlay == OverlayView::kMainMenu) {
            s_overlay = OverlayView::kNone;
            s_muse_dirty = true;
            RequestReturnToActiveScreenLocked(false);
        } else {
            s_overlay = OverlayView::kMainMenu;
            s_menu_cursor = 0; /* Item 0 is ALWAYS Switch Mode */
            BuildMainMenuEntries();
            RequestRenderLocked(false);
        }
        Unlock();
        return true;
    }

    /* 2. Global Double-Click OK: switches between Muse Mode and eBook Mode */
    if (ev == NOTE4_EV_OK_DOUBLE) {
        s_native_muse_menu_active = false;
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

    /* 4. Handle active Overlay Views (Main Menu, Submenus, Info Card, Power Confirm) */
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
                        case MenuAction::kSwitchMode: {
                            const note4_primary_mode_t next =
                                (s_primary_mode == NOTE4_MODE_MUSE) ? NOTE4_MODE_EBOOK : NOTE4_MODE_MUSE;
                            note4_companion_set_mode(next, true);
                            Unlock();
                            return true;
                        }
                        case MenuAction::kToc:
                            s_overlay = OverlayView::kTocPicker;
                            s_menu_cursor = s_chapter_idx;
                            RequestRenderLocked(false);
                            break;
                        case MenuAction::kBookmarks:
                            s_overlay = OverlayView::kBookmarks;
                            s_menu_cursor = 0;
                            RequestRenderLocked(false);
                            break;
                        case MenuAction::kLibrary:
                            s_overlay = OverlayView::kLibraryPicker;
                            s_menu_cursor = 0;
                            s_pending_scan_library = true;
                            RequestRenderLocked(false);
                            break;
                        case MenuAction::kFontScale:
                            s_font_scale = (s_font_scale == 1) ? 2 : 1;
                            s_pending_reflow_chapter = true;
                            s_pending_prefs_save = true;
                            RequestRenderLocked(false);
                            break;
                        case MenuAction::kSpeakerToggle: {
                            const bool next_on = !muse_settings_speaker_on();
                            muse_settings_set_speaker_on(next_on);
                            if (next_on && muse_settings_volume() == 0) {
                                muse_settings_set_volume(50);
                                muse_audio_set_volume(50);
                            }
                            s_chat_doc_dirty = true;
                            s_muse_dirty = true;
                            RequestRenderLocked(false);
                            break;
                        }
                        case MenuAction::kVolumeAdjust:
                            s_overlay = OverlayView::kVolumeAdjust;
                            RequestRenderLocked(false);
                            break;
                        case MenuAction::kUserTranscriptToggle:
                            s_show_user_tx = !s_show_user_tx;
                            s_pending_prefs_save = true;
                            s_chat_doc_dirty = true;
                            s_muse_dirty = true;
                            RequestRenderLocked(false);
                            break;
                        case MenuAction::kAgentTranscriptToggle:
                            s_show_agent_tx = !s_show_agent_tx;
                            s_pending_prefs_save = true;
                            s_chat_doc_dirty = true;
                            s_muse_dirty = true;
                            RequestRenderLocked(false);
                            break;
                        case MenuAction::kMutedAutoTranscriptToggle:
                            s_auto_tx_when_muted = !s_auto_tx_when_muted;
                            s_pending_prefs_save = true;
                            s_chat_doc_dirty = true;
                            s_muse_dirty = true;
                            RequestRenderLocked(false);
                            break;
                        case MenuAction::kMuseScreenStyleToggle:
                            s_muse_transcript_screen = !s_muse_transcript_screen;
                            SyncMuseCaptionPageSize();
                            s_pending_prefs_save = true;
                            s_chat_doc_dirty = true;
                            s_muse_dirty = true;
                            RequestRenderLocked(false);
                            break;
                        case MenuAction::kClearChatHistory:
                            s_chat_history.clear();
                            s_chat_doc.clear();
                            s_chat_pages.clear();
                            s_chat_pages.push_back(0);
                            s_chat_page_idx = 0;
                            s_chat_user_scrolled = false;
                            s_chat_doc_dirty = true;
                            s_pending_history_save = true;
                            s_muse_dirty = true;
                            BuildMainMenuEntries();
                            RequestRenderLocked(false);
                            break;
                        case MenuAction::kRotateScreen: {
                            const note4_rotation_t next_rot = note4_canvas_cycle_rotation(s_rotation);
                            note4_companion_set_rotation(next_rot, true);
                            break;
                        }
                        case MenuAction::kDeskStatusMemo:
                            s_overlay = OverlayView::kDeskStatusMemo;
                            RequestRenderLocked(false);
                            break;
                        case MenuAction::kPomodoro:
                            s_overlay = OverlayView::kPomodoro;
                            RequestRenderLocked(false);
                            break;
                        case MenuAction::kCleanEink:
                            s_overlay = OverlayView::kNone;
                            s_muse_dirty = true;
                            RequestReturnToActiveScreenLocked(true);
                            break;
                        case MenuAction::kOpenNativeMuseMenu:
                            s_overlay = OverlayView::kNone;
                            s_primary_mode = NOTE4_MODE_MUSE;
                            s_native_muse_menu_active = true;
                            s_native_menu_grace_until_ms = (esp_timer_get_time() / 1000LL) + 900;
                            note4_board_request_native_menu();
                            note4_board_request_lvgl_full_refresh();
                            break;
                        case MenuAction::kPowerOff:
                            s_overlay = OverlayView::kPowerOffConfirm;
                            RequestRenderLocked(false);
                            break;
                        case MenuAction::kCloseMenu:
                        default:
                            s_overlay = OverlayView::kNone;
                            s_muse_dirty = true;
                            RequestReturnToActiveScreenLocked(false);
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
                    RequestRenderLocked(false);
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
                RequestRenderLocked(false);
                Unlock();
                return true;
            }

            case OverlayView::kAgentInfoCard: {
                const size_t total = std::max<size_t>(1, s_md_doc.pages.size());
                if (ev == NOTE4_EV_OK_CLICK) {
                    s_overlay = OverlayView::kNone;
                    s_muse_dirty = true;
                    RequestReturnToActiveScreenLocked(true);
                } else if (ev == NOTE4_EV_UP_STEP) {
                    if (total > 1 && s_info_page_idx > 0) {
                        s_info_page_idx--;
                        RequestRenderLocked(false);
                    } else if (total <= 1) {
                        const bool portrait = (s_rotation == NOTE4_ROT_90 || s_rotation == NOTE4_ROT_270);
                        note4_companion_adjust_volume(portrait ? -5 : +5);
                    }
                } else if (ev == NOTE4_EV_DOWN_STEP) {
                    if (total > 1 && s_info_page_idx + 1 < total) {
                        s_info_page_idx++;
                        RequestRenderLocked(false);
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
                        s_menu_cursor = 1;
                        RequestRenderLocked(false);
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
                        s_menu_cursor = 2;
                        RequestRenderLocked(false);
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
                        s_menu_cursor = 3;
                        RequestRenderLocked(false);
                    }
                }
                Unlock();
                return true;
            }

            case OverlayView::kDeskStatusMemo: {
                if (ev == NOTE4_EV_OK_CLICK) {
                    s_overlay = OverlayView::kMainMenu;
                    RequestRenderLocked(false);
                }
                Unlock();
                return true;
            }

            case OverlayView::kPomodoro: {
                if (ev == NOTE4_EV_UP_STEP) {
                    s_pomo_running = !s_pomo_running;
                    s_pomo_last_tick_us = esp_timer_get_time();
                    RequestRenderLocked(false);
                } else if (ev == NOTE4_EV_DOWN_STEP) {
                    s_pomo_running = false;
                    s_pomo_break_phase = !s_pomo_break_phase;
                    s_pomo_seconds_left = s_pomo_break_phase ? (5 * 60) : (25 * 60);
                    RequestRenderLocked(false);
                } else if (ev == NOTE4_EV_OK_CLICK) {
                    s_overlay = OverlayView::kMainMenu;
                    RequestRenderLocked(false);
                }
                Unlock();
                return true;
            }

            case OverlayView::kNone:
            default:
                break;
        }
    }

    /* 5. Primary eBook Mode: UP/LEFT = Previous Page, DOWN/RIGHT = Next Page */
    if (s_primary_mode == NOTE4_MODE_EBOOK) {
        if (ev == NOTE4_EV_DOWN_STEP && s_book.IsOpen()) {
            if (s_page_idx + 1 < s_page_offsets.size()) {
                s_page_idx++;
                s_char_offset = s_page_offsets[s_page_idx];
                s_pending_book_save = true;
                RequestRenderLocked(false);
            } else if (s_chapter_idx + 1 < s_book.ChapterCount()) {
                s_chapter_idx++;
                s_char_offset = 0;
                s_pending_reflow_chapter = true;
                s_pending_book_save = true;
                RequestRenderLocked(false);
            }
        } else if (ev == NOTE4_EV_UP_STEP && s_book.IsOpen()) {
            if (s_page_idx > 0) {
                s_page_idx--;
                s_char_offset = s_page_offsets[s_page_idx];
                s_pending_book_save = true;
                RequestRenderLocked(false);
            } else if (s_chapter_idx > 0) {
                s_chapter_idx--;
                s_char_offset = 0x3FFFFFFFU;
                s_pending_reflow_chapter = true;
                s_pending_book_save = true;
                RequestRenderLocked(false);
            }
        }
        Unlock();
        return true;
    }

    /* 6. Primary Muse Mode:
     * - If native Muse LVGL menu or BLE setup confirm is active, pass keys through (`return false`).
     * - Single-press OK: switches directly between `FACE` and `TEXT` layouts!
     *   (Double-press OK switches `Muse <-> eBook`; Hold OK talks to Muse.)
     * - UP/DOWN: scrolls pages in multi-page TEXT conversation history, or adjusts volume
     *   with the live Volume Bar in FACE mode and 1-page TEXT view. */
    SyncNativeMuseMenuFlag();
    if (s_native_muse_menu_active || !MusePairedReady()) {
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

    if (s_muse_transcript_screen && s_chat_pages.size() > 1) {
        if (ev == NOTE4_EV_UP_STEP) {
            if (s_chat_page_idx > 0) {
                s_chat_page_idx--;
                s_chat_user_scrolled = true;
                RequestRenderLocked(false);
            }
            Unlock();
            return true;
        }
        if (ev == NOTE4_EV_DOWN_STEP) {
            if (s_chat_page_idx + 1 < s_chat_pages.size()) {
                s_chat_page_idx++;
                if (s_chat_page_idx + 1 >= s_chat_pages.size()) {
                    s_chat_user_scrolled = false;
                }
                RequestRenderLocked(false);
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
    if (!utf8_memo) return;
    Lock();
    s_memo_text = note4::FormatStructuredMarkdown(
        utf8_memo, std::strlen(utf8_memo), NOTE4_DO_TRANSLIT);
    s_pending_memo_save = true;
    s_muse_dirty = true;
    if (switch_to_desk_view) {
        s_overlay = OverlayView::kDeskStatusMemo;
        RequestRenderLocked(false);
    } else if (s_overlay == OverlayView::kDeskStatusMemo) {
        RequestRenderLocked(false);
    } else {
        note4_board_notify_epd();
    }
    Unlock();
}

extern "C" void note4_companion_notify_network_change(void)
{
    Lock();
    s_muse_dirty = true;
    if (s_overlay == OverlayView::kDeskStatusMemo ||
        (s_primary_mode == NOTE4_MODE_EBOOK && s_overlay == OverlayView::kNone && !s_book.IsOpen())) {
        RequestRenderLocked(false);
    } else {
        note4_board_notify_epd();
    }
    Unlock();
}

extern "C" void note4_companion_get_status(note4_companion_status_t *out_status)
{
    if (!out_status) return;
    Lock();
    std::memset(out_status, 0, sizeof(*out_status));
    out_status->companion_active = (s_primary_mode == NOTE4_MODE_EBOOK);
    out_status->battery_pct = s_bat_pct >= 0 ? s_bat_pct : 0;
    out_status->battery_mv = s_bat_mv;
    out_status->charging = s_bat_charging;
    out_status->charge_full = s_bat_full;
    out_status->rotation_deg = note4_rotation_degrees(s_rotation);
    std::snprintf(out_status->active_book_path, sizeof(out_status->active_book_path),
                  "%s", s_active_book_path.c_str());
    std::snprintf(out_status->book_title, sizeof(out_status->book_title),
                  "%s", s_book.IsOpen() ? s_book.Title().c_str() : "(none)");
    out_status->chapter_index = static_cast<int>(s_chapter_idx);
    out_status->chapter_total = static_cast<int>(s_book.ChapterCount());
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
