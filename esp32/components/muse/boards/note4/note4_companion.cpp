/*
 * ZecTrix NOTE4 Companion Mode Controller
 * (EPUB/TXT/MD Reader, Bookmarks, TOC, Multi-Book Library, Desk Card, Pomodoro)
 */
#include "note4_companion.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <string>
#include <sys/stat.h>
#include <vector>

#include "driver/gpio.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "note4_epub.h"
#include "note4_http_server.h"
#include "note4_pins.h"
#include "note4_rtc_pcf8563.h"
#include "note4_text_layout.h"

static const char *TAG = "note4_comp";

#ifndef CONFIG_NOTE4_PARTIAL_REFRESH_LIMIT
#define CONFIG_NOTE4_PARTIAL_REFRESH_LIMIT 12
#endif

#ifdef CONFIG_NOTE4_UTF8_TRANSLITERATE
#define NOTE4_DO_TRANSLIT true
#else
#define NOTE4_DO_TRANSLIT false
#endif

namespace {

constexpr const char *kNvsNamespace = "note4_cfg";
constexpr const char *kDefaultBookPath = "/files/book.epub";
constexpr const char *kMemoPath = "/files/memo.txt";
constexpr size_t kMaxBookmarks = 8;

enum class ViewId : uint8_t {
    kReader = 0,
    kQuickMenu,
    kTocPicker,
    kBookmarks,
    kLibraryPicker,
    kDeskStatusMemo,
    kPomodoro,
};

struct BookmarkRecord {
    uint16_t chapter = 0;
    uint32_t char_offset = 0;
    char label[26] = {0};
};

struct SavedBookProgress {
    uint32_t magic = 0x4E344250U; /* 'N4BP' */
    uint32_t chapter = 0;
    uint32_t char_offset = 0;
};

SemaphoreHandle_t s_lock = nullptr;
note4_epd_handle_t s_epd = nullptr;
esp_timer_handle_t s_minute_timer = nullptr;

bool s_storage_mounted = false;
bool s_active = false;
ViewId s_view = ViewId::kReader;

note4_rotation_t s_rotation = NOTE4_ROT_0;
int s_font_scale = 1; /* 1 or 2 */

int s_bat_pct = 100;
int s_bat_mv = 4100;
bool s_bat_charging = false;
bool s_bat_full = false;

std::string s_active_book_path = kDefaultBookPath;
std::string s_book_error;
note4::EpubBook s_book;
size_t s_chapter_idx = 0;
size_t s_char_offset = 0;
std::vector<size_t> s_page_offsets;
size_t s_page_idx = 0;

std::vector<BookmarkRecord> s_bookmarks;
std::vector<std::string> s_library_paths;
size_t s_menu_sel = 0;
size_t s_list_sel = 0;

std::string s_memo_text = "No memo yet. Open http://<device-ip>/ in your browser to upload EPUB books or push a sticky desk note.";

/* Pomodoro Focus Timer state */
bool s_pomo_running = false;
bool s_pomo_break_phase = false;
int s_pomo_seconds_left = 25 * 60;
int s_pomo_completed = 0;
int64_t s_pomo_last_tick_us = 0;

note4_canvas_t s_comp_canvas;
note4_canvas_t s_last_muse_canvas;
bool s_have_muse_canvas = false;

void Lock()
{
    if (s_lock) xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
}

void Unlock()
{
    if (s_lock) xSemaphoreGiveRecursive(s_lock);
}

void BlinkStatusLedOnce()
{
    gpio_hold_dis(NOTE4_PIN_POWER_LED);
    gpio_set_level(NOTE4_PIN_POWER_LED, 0); /* Active LOW ON */
    vTaskDelay(pdMS_TO_TICKS(60));
    gpio_set_level(NOTE4_PIN_POWER_LED, 1);
    gpio_hold_en(NOTE4_PIN_POWER_LED);
}

void SaveCorePrefsToNvs()
{
    nvs_handle_t h;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "rot", static_cast<uint8_t>(s_rotation));
    nvs_set_u8(h, "fscale", static_cast<uint8_t>(s_font_scale));
    nvs_set_str(h, "book", s_active_book_path.c_str());
    /* Also keep direct flat chapter/offset keys per spec */
    nvs_set_u32(h, "chap", static_cast<uint32_t>(s_chapter_idx));
    nvs_set_u32(h, "ofs", static_cast<uint32_t>(s_char_offset));
    nvs_commit(h);
    nvs_close(h);
}

void SavePerBookProgress()
{
    SaveCorePrefsToNvs();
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

bool LoadPerBookProgress(uint32_t hash_id, size_t *out_ch, size_t *out_ofs)
{
    nvs_handle_t h;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &h) != ESP_OK) return false;
    char key[16];
    std::snprintf(key, sizeof(key), "p_%08X", static_cast<unsigned>(hash_id));
    SavedBookProgress rec;
    size_t len = sizeof(rec);
    const esp_err_t err = nvs_get_blob(h, key, &rec, &len);
    nvs_close(h);
    if (err == ESP_OK && len == sizeof(rec) && rec.magic == 0x4E344250U) {
        *out_ch = rec.chapter;
        *out_ofs = rec.char_offset;
        return true;
    }
    return false;
}

void LoadBookmarksForBook(uint32_t hash_id)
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

void SaveBookmarksForBook(uint32_t hash_id)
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

void LoadMemoFromDisk()
{
    struct stat sb;
    if (stat(kMemoPath, &sb) != 0 || sb.st_size <= 0 || sb.st_size > 2048) {
        return;
    }
    std::FILE *fp = std::fopen(kMemoPath, "rb");
    if (!fp) return;
    std::string raw(static_cast<size_t>(sb.st_size), '\0');
    const size_t got = std::fread(&raw[0], 1, raw.size(), fp);
    std::fclose(fp);
    s_memo_text = note4::NormalizeUtf8ToDisplayAscii(raw.data(), got, NOTE4_DO_TRANSLIT);
}

note4::PageMetrics CurrentReaderMetrics()
{
    note4_canvas_set_rotation(&s_comp_canvas, s_rotation);
    const int cw = note4_canvas_width(&s_comp_canvas);
    const int ch = note4_canvas_height(&s_comp_canvas);

    const int margin_x = 10;
    const int header_h = 22;
    const int footer_h = 22;
    const int line_h = note4_font_line_height(s_font_scale);
    const int body_h = ch - header_h - footer_h - 6;

    note4::PageMetrics m;
    m.max_width_px = cw - margin_x * 2;
    m.max_lines = std::max(1, body_h / line_h);
    m.font_scale = s_font_scale;
    return m;
}

void ReflowCurrentChapter()
{
    s_page_offsets.clear();
    s_page_offsets.push_back(0);
    s_page_idx = 0;

    if (!s_book.IsOpen()) return;
    if (s_chapter_idx >= s_book.ChapterCount()) {
        s_chapter_idx = 0;
        s_char_offset = 0;
    }
    if (!s_book.LoadChapterText(s_chapter_idx, NOTE4_DO_TRANSLIT, &s_book_error)) {
        return;
    }

    const note4::PageMetrics m = CurrentReaderMetrics();
    note4::PaginateChapter(s_book.CachedChapterText(), m, &s_page_offsets);
    if (s_char_offset >= s_book.CachedChapterText().size()) {
        s_char_offset = s_page_offsets.back();
    }
    s_page_idx = note4::FindPageForOffset(s_page_offsets, s_char_offset);
    s_char_offset = s_page_offsets[s_page_idx];
}

bool OpenSelectedBook(bool reset_to_start)
{
    note4_companion_ensure_storage();
    s_book_error.clear();

    /* Fall back to first discovered book in /files/books if /files/book.epub is absent */
    struct stat sb;
    if (stat(s_active_book_path.c_str(), &sb) != 0) {
        if (stat(kDefaultBookPath, &sb) == 0) {
            s_active_book_path = kDefaultBookPath;
        } else {
            DIR *dir = opendir("/files/books");
            if (dir) {
                struct dirent *de = nullptr;
                while ((de = readdir(dir)) != nullptr) {
                    if (de->d_name[0] != '.') {
                        s_active_book_path = std::string("/files/books/") + de->d_name;
                        break;
                    }
                }
                closedir(dir);
            }
        }
    }

    if (!s_book.Open(s_active_book_path.c_str(), &s_book_error)) {
        s_page_offsets = {0};
        s_page_idx = 0;
        return false;
    }

    LoadBookmarksForBook(s_book.BookHashId());
    if (reset_to_start) {
        s_chapter_idx = 0;
        s_char_offset = 0;
    } else {
        size_t saved_ch = 0, saved_ofs = 0;
        if (LoadPerBookProgress(s_book.BookHashId(), &saved_ch, &saved_ofs)) {
            s_chapter_idx = saved_ch;
            s_char_offset = saved_ofs;
        }
    }
    if (s_chapter_idx >= s_book.ChapterCount()) {
        s_chapter_idx = 0;
        s_char_offset = 0;
    }
    ReflowCurrentChapter();
    SavePerBookProgress();
    return true;
}

void ScanLibraryPaths()
{
    s_library_paths.clear();
    struct stat sb;
    if (stat(kDefaultBookPath, &sb) == 0 && S_ISREG(sb.st_mode)) {
        s_library_paths.push_back(kDefaultBookPath);
    }
    DIR *dir = opendir("/files/books");
    if (dir) {
        struct dirent *de = nullptr;
        while ((de = readdir(dir)) != nullptr) {
            if (de->d_name[0] == '.') continue;
            std::string nm(de->d_name);
            if (nm.size() > 5 && nm.substr(nm.size() - 5) == ".part") continue;
            s_library_paths.push_back(std::string("/files/books/") + nm);
        }
        closedir(dir);
    }
    std::sort(s_library_paths.begin(), s_library_paths.end());
}

void DrawTruncatedText(note4_canvas_t *c, int x, int y, const char *txt,
                       int max_w, int scale, bool inverted)
{
    if (!txt || max_w <= 8) return;
    if (note4_font_text_width(txt, scale) <= max_w) {
        note4_canvas_draw_text(c, x, y, txt, scale, inverted);
        return;
    }
    const int ell_w = note4_font_text_width("..", scale);
    int cur = 0;
    size_t n = 0;
    while (txt[n] != '\0') {
        int cw = note4_font_char_width(txt[n], scale);
        if (cur + cw + ell_w > max_w) break;
        cur += cw;
        ++n;
    }
    std::string s(txt, n);
    s += "..";
    note4_canvas_draw_text(c, x, y, s.c_str(), scale, inverted);
}

void DrawTopHeader(note4_canvas_t *c, const char *left_title)
{
    const int cw = note4_canvas_width(c);
    char right_stat[40];
    const char *chg = s_bat_full ? "F" : (s_bat_charging ? "+" : "");
    std::snprintf(right_stat, sizeof(right_stat), "%d%% %s %dx",
                  s_bat_pct, chg, s_font_scale);

    const int rw = note4_font_text_width(right_stat, 1);
    note4_canvas_draw_text(c, cw - rw - 8, 3, right_stat, 1, false);
    DrawTruncatedText(c, 8, 3, left_title, cw - rw - 22, 1, false);
    note4_canvas_hline(c, 6, 20, cw - 12, true);
}

void DrawBottomFooter(note4_canvas_t *c, const char *left_txt, const char *right_txt,
                      int permille_progress)
{
    const int cw = note4_canvas_width(c);
    const int ch = note4_canvas_height(c);
    const int fy = ch - 21;

    if (permille_progress >= 0) {
        note4_canvas_progress_bar(c, 6, fy - 4, cw - 12, 4, permille_progress);
    } else {
        note4_canvas_hline(c, 6, fy - 2, cw - 12, true);
    }

    if (right_txt && right_txt[0]) {
        const int rw = note4_font_text_width(right_txt, 1);
        note4_canvas_draw_text(c, cw - rw - 8, fy + 2, right_txt, 1, false);
        DrawTruncatedText(c, 8, fy + 2, left_txt, cw - rw - 20, 1, false);
    } else {
        DrawTruncatedText(c, 8, fy + 2, left_txt, cw - 16, 1, false);
    }
}

void RenderNoBookScreen(note4_canvas_t *c)
{
    DrawTopHeader(c, "Muse Reader - No Book Loaded");
    const int cw = note4_canvas_width(c);

    char ip[24] = {0};
    const bool has_ip = note4_http_get_lan_ip(ip, sizeof(ip));

    int y = 30;
    note4_canvas_draw_text(c, 12, y, "Upload an EPUB, TXT, or MD book:", 1, false);
    y += 24;

    if (has_ip) {
        char url_line[64];
        if (CONFIG_NOTE4_UPLOAD_SERVER_PORT == 80) {
            std::snprintf(url_line, sizeof(url_line), "1. Open http://%s/", ip);
        } else {
            std::snprintf(url_line, sizeof(url_line), "1. Open http://%s:%d/",
                          ip, CONFIG_NOTE4_UPLOAD_SERVER_PORT);
        }
        DrawTruncatedText(c, 12, y, url_line, cw - 24, 1, false);
        y += 20;
        char curl_line[80];
        std::snprintf(curl_line, sizeof(curl_line),
                      "2. Or: curl -T my.epub http://%s/book", ip);
        DrawTruncatedText(c, 12, y, curl_line, cw - 24, 1, false);
        y += 22;
    } else {
        note4_canvas_draw_text(c, 12, y, "1. Pair & connect Wi-Fi in Muse app", 1, false);
        y += 20;
        note4_canvas_draw_text(c, 12, y, "2. IP address will appear here", 1, false);
        y += 22;
    }

    if (!s_book_error.empty() && s_book_error != "Book file not found") {
        std::string err = "Last error: " + s_book_error;
        DrawTruncatedText(c, 12, y, err.c_str(), cw - 24, 1, false);
        y += 22;
    }

    note4_canvas_hline(c, 12, y + 2, cw - 24, true);
    y += 12;
    note4_canvas_draw_text(c, 12, y, "Hold UP: Rotate 0/90/180/270 deg", 1, false);
    y += 19;
    note4_canvas_draw_text(c, 12, y, "Hold OK: Desk Status / Memo / Timer", 1, false);
    y += 19;
    note4_canvas_draw_text(c, 12, y, "Hold DOWN (3s): Power Off", 1, false);

    DrawBottomFooter(c, "OK: Back to Muse Voice", nullptr, -1);
}

void RenderReaderView(note4_canvas_t *c)
{
    if (!s_book.IsOpen()) {
        RenderNoBookScreen(c);
        return;
    }

    std::string header = s_book.Title();
    if (s_chapter_idx < s_book.ChapterCount()) {
        const std::string &ct = s_book.ChapterMeta(s_chapter_idx).display_title;
        if (!ct.empty()) {
            header += " - " + ct;
        }
    }
    DrawTopHeader(c, header.c_str());

    const note4::PageMetrics m = CurrentReaderMetrics();
    std::vector<note4::TextLineSpan> lines;
    const std::string &text = s_book.CachedChapterText();
    (void)note4::WrapSinglePage(text, s_char_offset, m, &lines);

    const int line_h = note4_font_line_height(s_font_scale);
    int y = 24;
    for (const auto &sp : lines) {
        if (sp.length > 0) {
            note4_canvas_draw_text_n(c, 10, y, text.data() + sp.start_offset,
                                     sp.length, s_font_scale, false);
        }
        y += line_h;
    }

    const size_t total_pages = std::max<size_t>(1, s_page_offsets.size());
    char left_foot[48];
    std::snprintf(left_foot, sizeof(left_foot), "Ch %u/%u  Pg %u/%u",
                  static_cast<unsigned>(s_chapter_idx + 1),
                  static_cast<unsigned>(s_book.ChapterCount()),
                  static_cast<unsigned>(s_page_idx + 1),
                  static_cast<unsigned>(total_pages));

    /* Overall book permille progress across chapters + intra-chapter offset */
    int permille = 0;
    if (s_book.ChapterCount() > 0) {
        const double ch_frac = text.empty()
                                   ? 1.0
                                   : (static_cast<double>(s_page_idx + 1) /
                                      static_cast<double>(total_pages));
        const double total_frac = (static_cast<double>(s_chapter_idx) + ch_frac) /
                                  static_cast<double>(s_book.ChapterCount());
        permille = static_cast<int>(total_frac * 1000.0 + 0.5);
    }

    DrawBottomFooter(c, left_foot, "OK:Muse Hold:Menu", permille);
}

void RenderMenuList(note4_canvas_t *c,
                    const char *title,
                    const std::vector<std::string> &items,
                    size_t selected,
                    const char *footer_hint)
{
    DrawTopHeader(c, title);
    const int cw = note4_canvas_width(c);
    const int ch = note4_canvas_height(c);
    const int row_h = 22;
    const int avail_rows = std::max(3, (ch - 52) / row_h);

    if (items.empty()) {
        note4_canvas_draw_text(c, 14, 42, "(Empty)", 1, false);
        DrawBottomFooter(c, footer_hint, nullptr, -1);
        return;
    }

    size_t start = 0;
    if (selected >= static_cast<size_t>(avail_rows)) {
        start = selected - static_cast<size_t>(avail_rows) + 1;
    }

    int y = 26;
    for (int r = 0; r < avail_rows && (start + static_cast<size_t>(r)) < items.size(); ++r) {
        const size_t idx = start + static_cast<size_t>(r);
        const bool sel = (idx == selected);
        if (sel) {
            note4_canvas_fill_rect(c, 8, y - 1, cw - 16, 19, true);
        }
        DrawTruncatedText(c, 14, y, items[idx].c_str(), cw - 28, 1, sel);
        y += row_h;
    }

    DrawBottomFooter(c, footer_hint, nullptr, -1);
}

void RenderDeskStatusView(note4_canvas_t *c)
{
    DrawTopHeader(c, "Muse NOTE4 - Desk Companion");
    const int cw = note4_canvas_width(c);
    const int ch = note4_canvas_height(c);

    char ip[24] = {0};
    const bool has_ip = note4_http_get_lan_ip(ip, sizeof(ip));

    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    char clock_buf[48];
    if (now >= 1735689600) {
        std::snprintf(clock_buf, sizeof(clock_buf), "%04d-%02d-%02d %02d:%02d UTC%s",
                      tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                      tmv.tm_hour, tmv.tm_min,
                      note4_rtc_is_ready() ? " (RTC)" : "");
    } else {
        std::snprintf(clock_buf, sizeof(clock_buf), "Clock waiting for Wi-Fi sync");
    }

    size_t fs_tot = 0, fs_used = 0;
    (void)esp_littlefs_info("files", &fs_tot, &fs_used);

    int y = 26;
    DrawTruncatedText(c, 10, y, clock_buf, cw - 20, 1, false);
    y += 19;

    char net_line[72];
    if (has_ip) {
        std::snprintf(net_line, sizeof(net_line), "LAN Portal: http://%s/", ip);
    } else {
        std::snprintf(net_line, sizeof(net_line), "Wi-Fi: Disconnected (pair via Muse)");
    }
    DrawTruncatedText(c, 10, y, net_line, cw - 20, 1, false);
    y += 19;

    char pwr_line[80];
    std::snprintf(pwr_line, sizeof(pwr_line),
                  "Battery: %d%% (%d mV)%s | Rot: %d deg | FS: %.1f/%.1f MB",
                  s_bat_pct, s_bat_mv,
                  s_bat_full ? " FULL" : (s_bat_charging ? " CHG" : ""),
                  note4_rotation_degrees(s_rotation),
                  static_cast<double>(fs_used) / 1048576.0,
                  static_cast<double>(fs_tot) / 1048576.0);
    DrawTruncatedText(c, 10, y, pwr_line, cw - 20, 1, false);
    y += 22;

    /* Sticky Memo Box */
    const int box_h = ch - y - 28;
    if (box_h >= 40) {
        note4_canvas_rect(c, 8, y, cw - 16, box_h, true);
        note4_canvas_draw_text(c, 14, y + 3, "[Sticky Desk Memo]", 1, false);

        note4::PageMetrics mm;
        mm.max_width_px = cw - 30;
        mm.max_lines = std::max(1, (box_h - 24) / 18);
        mm.font_scale = 1;
        std::vector<note4::TextLineSpan> mlines;
        (void)note4::WrapSinglePage(s_memo_text, 0, mm, &mlines);

        int my = y + 22;
        for (const auto &sp : mlines) {
            if (sp.length > 0) {
                note4_canvas_draw_text_n(c, 14, my,
                                         s_memo_text.data() + sp.start_offset,
                                         sp.length, 1, false);
            }
            my += 18;
        }
    }

    DrawBottomFooter(c, "UP:Reader  OK:Muse  Hold OK:Menu", nullptr, -1);
}

void RenderPomodoroView(note4_canvas_t *c)
{
    DrawTopHeader(c, "Muse NOTE4 - Focus Timer");
    const int cw = note4_canvas_width(c);

    const char *phase = s_pomo_break_phase ? "SHORT BREAK (5 MIN)" : "DEEP FOCUS (25 MIN)";
    note4_canvas_draw_text_centered(c, 42, phase, 1, false);

    const int mins = s_pomo_seconds_left / 60;
    const int secs = s_pomo_seconds_left % 60;
    char big_time[24];
    std::snprintf(big_time, sizeof(big_time), "%02d:%02d", mins, secs);
    note4_canvas_draw_text_centered(c, 78, big_time, 2, false);

    const int total_sec = s_pomo_break_phase ? (5 * 60) : (25 * 60);
    const int elapsed_permille = ((total_sec - s_pomo_seconds_left) * 1000) / total_sec;
    note4_canvas_progress_bar(c, 24, 128, cw - 48, 12, elapsed_permille);

    char sess[64];
    std::snprintf(sess, sizeof(sess), "State: %s   |   Completed blocks: %d",
                  s_pomo_running ? "RUNNING" : "PAUSED", s_pomo_completed);
    note4_canvas_draw_text_centered(c, 154, sess, 1, false);

    note4_canvas_draw_text_centered(c, 188, "UP: Start / Pause   DOWN: Reset / Skip", 1, false);
    DrawBottomFooter(c, "OK: Back to Reader   Hold OK: Menu", nullptr, -1);
}

void RenderCurrentViewLocked(bool force_full)
{
    if (!s_active || !s_epd) return;

    note4_canvas_set_rotation(&s_comp_canvas, s_rotation);
    note4_canvas_clear(&s_comp_canvas, true);

    switch (s_view) {
        case ViewId::kReader:
            RenderReaderView(&s_comp_canvas);
            break;
        case ViewId::kQuickMenu: {
            std::vector<std::string> items = {
                "1. Resume Book Reader",
                "2. Table of Contents (Chapters)",
                "3. Bookmarks (Save / Jump)",
                "4. Switch Book Library",
                "5. Desk Status & Sticky Memo",
                "6. Pomodoro Focus Timer",
                "7. Clean Full E-Paper Refresh",
                "8. Exit to Muse Voice UI",
            };
            RenderMenuList(&s_comp_canvas, "NOTE4 Companion Menu", items,
                           s_menu_sel, "UP/DN:Move  OK:Select  Hold DN:Back");
            break;
        }
        case ViewId::kTocPicker: {
            std::vector<std::string> items;
            for (size_t i = 0; i < s_book.ChapterCount(); ++i) {
                char buf[96];
                std::snprintf(buf, sizeof(buf), "%s%u. %s",
                              (i == s_chapter_idx) ? "* " : "  ",
                              static_cast<unsigned>(i + 1),
                              s_book.ChapterMeta(i).display_title.c_str());
                items.emplace_back(buf);
            }
            RenderMenuList(&s_comp_canvas, "Table of Contents", items,
                           s_list_sel, "UP/DN:Scroll  OK:Jump  Hold DN:Back");
            break;
        }
        case ViewId::kBookmarks: {
            std::vector<std::string> items;
            items.emplace_back("[+ Save Bookmark at Current Page]");
            for (size_t i = 0; i < s_bookmarks.size(); ++i) {
                char buf[80];
                std::snprintf(buf, sizeof(buf), "Ch %u: %s",
                              static_cast<unsigned>(s_bookmarks[i].chapter + 1),
                              s_bookmarks[i].label);
                items.emplace_back(buf);
            }
            if (!s_bookmarks.empty()) {
                items.emplace_back("[- Clear All Bookmarks for Book]");
            }
            RenderMenuList(&s_comp_canvas, "Bookmarks", items,
                           s_list_sel, "UP/DN:Scroll  OK:Select  Hold DN:Back");
            break;
        }
        case ViewId::kLibraryPicker: {
            std::vector<std::string> items;
            for (const auto &p : s_library_paths) {
                const size_t sl = p.find_last_of('/');
                const std::string nm = (sl == std::string::npos) ? p : p.substr(sl + 1);
                items.push_back((p == s_active_book_path ? "* " : "  ") + nm);
            }
            RenderMenuList(&s_comp_canvas, "On-Device Library", items,
                           s_list_sel, "UP/DN:Scroll  OK:Open  Hold DN:Back");
            break;
        }
        case ViewId::kDeskStatusMemo:
            RenderDeskStatusView(&s_comp_canvas);
            break;
        case ViewId::kPomodoro:
            RenderPomodoroView(&s_comp_canvas);
            break;
    }

    (void)note4_epd_refresh_smart_1bpp(
        s_epd,
        s_comp_canvas.phys,
        sizeof(s_comp_canvas.phys),
        force_full,
        CONFIG_NOTE4_PARTIAL_REFRESH_LIMIT,
        nullptr);
}

void OnPeriodicTimer(void *arg)
{
    (void)arg;
    Lock();
    bool needs_draw = false;

    if (s_pomo_running) {
        const int64_t now_us = esp_timer_get_time();
        const int elapsed = static_cast<int>((now_us - s_pomo_last_tick_us) / 1000000LL);
        if (elapsed >= 1) {
            s_pomo_last_tick_us = now_us;
            const int prev_min = s_pomo_seconds_left / 60;
            s_pomo_seconds_left -= elapsed;
            if (s_pomo_seconds_left <= 0) {
                s_pomo_running = false;
                if (!s_pomo_break_phase) {
                    s_pomo_completed++;
                    s_pomo_break_phase = true;
                    s_pomo_seconds_left = 5 * 60;
                } else {
                    s_pomo_break_phase = false;
                    s_pomo_seconds_left = 25 * 60;
                }
                BlinkStatusLedOnce();
                needs_draw = (s_active && s_view == ViewId::kPomodoro);
            } else if ((s_pomo_seconds_left / 60) != prev_min) {
                /* Refresh e-paper only once per minute while running */
                needs_draw = (s_active && s_view == ViewId::kPomodoro);
            }
        }
    }

    /* Refresh Desk Clock once per minute when viewing Desk Status */
    static int s_last_clock_min = -1;
    time_t now_t = time(NULL);
    struct tm tmv;
    localtime_r(&now_t, &tmv);
    if (tmv.tm_min != s_last_clock_min) {
        s_last_clock_min = tmv.tm_min;
        (void)note4_rtc_sync_from_system_time();
        if (s_active && s_view == ViewId::kDeskStatusMemo) {
            needs_draw = true;
        }
    }

    if (needs_draw) {
        RenderCurrentViewLocked(false);
    }
    Unlock();
}

}  // namespace

extern "C" esp_err_t note4_companion_ensure_storage(void)
{
    if (s_storage_mounted) {
        return ESP_OK;
    }
    struct stat sb;
    if (stat("/files", &sb) == 0) {
        s_storage_mounted = true;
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

extern "C" esp_err_t note4_companion_init(note4_epd_handle_t epd)
{
    s_epd = epd;
    if (!s_lock) {
        s_lock = xSemaphoreCreateRecursiveMutex();
    }

    /* Restore rotation, font scale, and active book path from NVS at boot */
    nvs_handle_t h;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &h) == ESP_OK) {
        uint8_t rot = 0, fsc = 1;
        uint32_t ch = 0, ofs = 0;
        if (nvs_get_u8(h, "rot", &rot) == ESP_OK) {
            s_rotation = static_cast<note4_rotation_t>(rot & 3U);
        }
        if (nvs_get_u8(h, "fscale", &fsc) == ESP_OK) {
            s_font_scale = (fsc >= 2) ? 2 : 1;
        }
        if (nvs_get_u32(h, "chap", &ch) == ESP_OK) s_chapter_idx = ch;
        if (nvs_get_u32(h, "ofs", &ofs) == ESP_OK) s_char_offset = ofs;

        char bpath[96] = {0};
        size_t blen = sizeof(bpath);
        if (nvs_get_str(h, "book", bpath, &blen) == ESP_OK && bpath[0] != '\0') {
            s_active_book_path = bpath;
        }
        nvs_close(h);
    }

    note4_canvas_init(&s_comp_canvas, s_rotation);
    note4_canvas_init(&s_last_muse_canvas, s_rotation);

    (void)note4_companion_ensure_storage();
    LoadMemoFromDisk();
    (void)note4_http_server_register_events();

    if (!s_minute_timer) {
        esp_timer_create_args_t targs;
        std::memset(&targs, 0, sizeof(targs));
        targs.callback = &OnPeriodicTimer;
        targs.dispatch_method = ESP_TIMER_TASK;
        targs.name = "note4_tick";
        targs.skip_unhandled_events = true;
        if (esp_timer_create(&targs, &s_minute_timer) == ESP_OK) {
            (void)esp_timer_start_periodic(s_minute_timer, 5ULL * 1000000ULL);
        }
    }

    ESP_LOGI(TAG, "Companion initialized (rot=%d deg, font=%dx, book=%s)",
             note4_rotation_degrees(s_rotation), s_font_scale,
             s_active_book_path.c_str());
    return ESP_OK;
}

extern "C" void note4_companion_update_power_cache(int pct, int mv, bool charging, bool full)
{
    s_bat_pct = pct;
    s_bat_mv = mv;
    s_bat_charging = charging;
    s_bat_full = full;
}

extern "C" note4_rotation_t note4_companion_get_rotation(void)
{
    return s_rotation;
}

extern "C" void note4_companion_set_rotation(note4_rotation_t rot, bool refresh_screen)
{
    Lock();
    s_rotation = static_cast<note4_rotation_t>(rot & 3);
    SaveCorePrefsToNvs();
    if (s_book.IsOpen()) {
        ReflowCurrentChapter();
    }
    if (refresh_screen && s_active) {
        RenderCurrentViewLocked(true);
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

extern "C" void note4_companion_enter_reader(void)
{
    Lock();
    s_active = true;
    s_view = ViewId::kReader;
    if (!s_book.IsOpen()) {
        (void)OpenSelectedBook(false);
    } else {
        ReflowCurrentChapter();
    }
    /* Full refresh on mode switch to prevent ghosting */
    RenderCurrentViewLocked(true);
    Unlock();
}

extern "C" void note4_companion_exit_to_muse(void)
{
    Lock();
    SavePerBookProgress();
    s_active = false;
    Unlock();
}

extern "C" bool note4_companion_is_active(void)
{
    return s_active;
}

extern "C" bool note4_companion_handle_input(note4_input_event_t ev)
{
    Lock();
    if (!s_active) {
        Unlock();
        return false;
    }

    if (ev == NOTE4_INPUT_UP_LONG) {
        note4_companion_cycle_rotation(true);
        Unlock();
        return true;
    }

    if (ev == NOTE4_INPUT_OK_LONG && s_view != ViewId::kQuickMenu) {
        s_view = ViewId::kQuickMenu;
        s_menu_sel = 0;
        RenderCurrentViewLocked(false);
        Unlock();
        return true;
    }

    switch (s_view) {
        case ViewId::kReader: {
            if (ev == NOTE4_INPUT_OK_SHORT) {
                SavePerBookProgress();
                s_active = false;
                Unlock();
                return false; /* Signal board driver to refresh Muse UI */
            }
            if (ev == NOTE4_INPUT_DOWN_MEDIUM) {
                s_font_scale = (s_font_scale == 1) ? 2 : 1;
                ReflowCurrentChapter();
                SavePerBookProgress();
                RenderCurrentViewLocked(true);
                break;
            }
            if (!s_book.IsOpen()) {
                (void)OpenSelectedBook(false);
                RenderCurrentViewLocked(false);
                break;
            }
            if (ev == NOTE4_INPUT_DOWN_SHORT) {
                /* Next Page */
                if (s_page_idx + 1 < s_page_offsets.size()) {
                    s_page_idx++;
                    s_char_offset = s_page_offsets[s_page_idx];
                    SavePerBookProgress();
                    RenderCurrentViewLocked(false);
                } else if (s_chapter_idx + 1 < s_book.ChapterCount()) {
                    s_chapter_idx++;
                    s_char_offset = 0;
                    ReflowCurrentChapter();
                    SavePerBookProgress();
                    RenderCurrentViewLocked(false);
                }
            } else if (ev == NOTE4_INPUT_UP_SHORT) {
                /* Previous Page */
                if (s_page_idx > 0) {
                    s_page_idx--;
                    s_char_offset = s_page_offsets[s_page_idx];
                    SavePerBookProgress();
                    RenderCurrentViewLocked(false);
                } else if (s_chapter_idx > 0) {
                    s_chapter_idx--;
                    s_char_offset = 0;
                    ReflowCurrentChapter();
                    if (!s_page_offsets.empty()) {
                        s_page_idx = s_page_offsets.size() - 1;
                        s_char_offset = s_page_offsets[s_page_idx];
                    }
                    SavePerBookProgress();
                    RenderCurrentViewLocked(false);
                }
            }
            break;
        }

        case ViewId::kQuickMenu: {
            constexpr size_t kMenuCount = 8;
            if (ev == NOTE4_INPUT_UP_SHORT) {
                s_menu_sel = (s_menu_sel + kMenuCount - 1) % kMenuCount;
                RenderCurrentViewLocked(false);
            } else if (ev == NOTE4_INPUT_DOWN_SHORT) {
                s_menu_sel = (s_menu_sel + 1) % kMenuCount;
                RenderCurrentViewLocked(false);
            } else if (ev == NOTE4_INPUT_DOWN_MEDIUM || ev == NOTE4_INPUT_OK_LONG) {
                s_view = ViewId::kReader;
                RenderCurrentViewLocked(false);
            } else if (ev == NOTE4_INPUT_OK_SHORT) {
                switch (s_menu_sel) {
                    case 0:
                        s_view = ViewId::kReader;
                        RenderCurrentViewLocked(false);
                        break;
                    case 1:
                        s_list_sel = s_chapter_idx;
                        s_view = ViewId::kTocPicker;
                        RenderCurrentViewLocked(false);
                        break;
                    case 2:
                        s_list_sel = 0;
                        s_view = ViewId::kBookmarks;
                        RenderCurrentViewLocked(false);
                        break;
                    case 3:
                        ScanLibraryPaths();
                        s_list_sel = 0;
                        s_view = ViewId::kLibraryPicker;
                        RenderCurrentViewLocked(false);
                        break;
                    case 4:
                        s_view = ViewId::kDeskStatusMemo;
                        RenderCurrentViewLocked(true);
                        break;
                    case 5:
                        s_view = ViewId::kPomodoro;
                        RenderCurrentViewLocked(true);
                        break;
                    case 6:
                        s_view = ViewId::kReader;
                        RenderCurrentViewLocked(true);
                        break;
                    case 7:
                        SavePerBookProgress();
                        s_active = false;
                        Unlock();
                        return false;
                }
            }
            break;
        }

        case ViewId::kTocPicker: {
            const size_t cnt = s_book.ChapterCount();
            if (ev == NOTE4_INPUT_DOWN_MEDIUM || cnt == 0) {
                s_view = ViewId::kReader;
            } else if (ev == NOTE4_INPUT_UP_SHORT) {
                s_list_sel = (s_list_sel + cnt - 1) % cnt;
            } else if (ev == NOTE4_INPUT_DOWN_SHORT) {
                s_list_sel = (s_list_sel + 1) % cnt;
            } else if (ev == NOTE4_INPUT_OK_SHORT) {
                s_chapter_idx = s_list_sel;
                s_char_offset = 0;
                ReflowCurrentChapter();
                SavePerBookProgress();
                s_view = ViewId::kReader;
            }
            RenderCurrentViewLocked(false);
            break;
        }

        case ViewId::kBookmarks: {
            const size_t extra_clear = s_bookmarks.empty() ? 0 : 1;
            const size_t cnt = 1 + s_bookmarks.size() + extra_clear;
            if (ev == NOTE4_INPUT_DOWN_MEDIUM) {
                s_view = ViewId::kReader;
            } else if (ev == NOTE4_INPUT_UP_SHORT) {
                s_list_sel = (s_list_sel + cnt - 1) % cnt;
            } else if (ev == NOTE4_INPUT_DOWN_SHORT) {
                s_list_sel = (s_list_sel + 1) % cnt;
            } else if (ev == NOTE4_INPUT_OK_SHORT) {
                if (s_list_sel == 0 && s_book.IsOpen()) {
                    BookmarkRecord bm;
                    bm.chapter = static_cast<uint16_t>(s_chapter_idx);
                    bm.char_offset = static_cast<uint32_t>(s_char_offset);
                    const std::string &txt = s_book.CachedChapterText();
                    size_t p = std::min(s_char_offset, txt.size());
                    std::string snippet = txt.substr(p, 24);
                    for (char &ch : snippet) {
                        if (ch == '\n') ch = ' ';
                    }
                    std::snprintf(bm.label, sizeof(bm.label), "%s",
                                  snippet.empty() ? "Start" : snippet.c_str());
                    if (s_bookmarks.size() >= kMaxBookmarks) {
                        s_bookmarks.erase(s_bookmarks.begin());
                    }
                    s_bookmarks.push_back(bm);
                    SaveBookmarksForBook(s_book.BookHashId());
                    s_view = ViewId::kReader;
                } else if (extra_clear && s_list_sel == cnt - 1) {
                    s_bookmarks.clear();
                    if (s_book.IsOpen()) SaveBookmarksForBook(s_book.BookHashId());
                    s_list_sel = 0;
                } else if (s_list_sel >= 1 && s_list_sel <= s_bookmarks.size()) {
                    const BookmarkRecord &bm = s_bookmarks[s_list_sel - 1];
                    s_chapter_idx = bm.chapter;
                    s_char_offset = bm.char_offset;
                    ReflowCurrentChapter();
                    SavePerBookProgress();
                    s_view = ViewId::kReader;
                }
            }
            RenderCurrentViewLocked(false);
            break;
        }

        case ViewId::kLibraryPicker: {
            const size_t cnt = s_library_paths.size();
            if (ev == NOTE4_INPUT_DOWN_MEDIUM || cnt == 0) {
                s_view = ViewId::kReader;
            } else if (ev == NOTE4_INPUT_UP_SHORT) {
                s_list_sel = (s_list_sel + cnt - 1) % cnt;
            } else if (ev == NOTE4_INPUT_DOWN_SHORT) {
                s_list_sel = (s_list_sel + 1) % cnt;
            } else if (ev == NOTE4_INPUT_OK_SHORT) {
                SavePerBookProgress();
                s_active_book_path = s_library_paths[s_list_sel];
                (void)OpenSelectedBook(false);
                s_view = ViewId::kReader;
            }
            RenderCurrentViewLocked(false);
            break;
        }

        case ViewId::kDeskStatusMemo: {
            if (ev == NOTE4_INPUT_UP_SHORT || ev == NOTE4_INPUT_DOWN_MEDIUM) {
                s_view = ViewId::kReader;
                RenderCurrentViewLocked(true);
            } else if (ev == NOTE4_INPUT_OK_SHORT) {
                s_active = false;
                Unlock();
                return false;
            }
            break;
        }

        case ViewId::kPomodoro: {
            if (ev == NOTE4_INPUT_UP_SHORT) {
                s_pomo_running = !s_pomo_running;
                s_pomo_last_tick_us = esp_timer_get_time();
                RenderCurrentViewLocked(false);
            } else if (ev == NOTE4_INPUT_DOWN_SHORT) {
                s_pomo_running = false;
                s_pomo_break_phase = !s_pomo_break_phase;
                s_pomo_seconds_left = s_pomo_break_phase ? (5 * 60) : (25 * 60);
                RenderCurrentViewLocked(false);
            } else if (ev == NOTE4_INPUT_OK_SHORT || ev == NOTE4_INPUT_DOWN_MEDIUM) {
                s_view = ViewId::kReader;
                RenderCurrentViewLocked(true);
            }
            break;
        }
    }

    Unlock();
    return true;
}

extern "C" void note4_companion_select_book(const char *path, bool reset_to_start)
{
    if (!path || path[0] == '\0') return;
    Lock();
    SavePerBookProgress();
    s_active_book_path = path;
    (void)OpenSelectedBook(reset_to_start);
    if (s_active && s_view == ViewId::kReader) {
        RenderCurrentViewLocked(true);
    }
    Unlock();
}

extern "C" void note4_companion_notify_book_deleted(const char *path)
{
    if (!path) return;
    Lock();
    if (s_active_book_path == path) {
        s_book.Close();
        s_active_book_path = kDefaultBookPath;
        (void)OpenSelectedBook(false);
        if (s_active) {
            RenderCurrentViewLocked(true);
        }
    }
    Unlock();
}

extern "C" void note4_companion_set_memo(const char *utf8_memo, bool switch_to_desk_view)
{
    Lock();
    note4_companion_ensure_storage();
    const char *src = utf8_memo ? utf8_memo : "";
    std::FILE *fp = std::fopen(kMemoPath, "wb");
    if (fp) {
        std::fwrite(src, 1, std::strlen(src), fp);
        std::fclose(fp);
    }
    s_memo_text = note4::NormalizeUtf8ToDisplayAscii(src, std::strlen(src), NOTE4_DO_TRANSLIT);
    if (switch_to_desk_view) {
        s_active = true;
        s_view = ViewId::kDeskStatusMemo;
        RenderCurrentViewLocked(true);
    } else if (s_active && s_view == ViewId::kDeskStatusMemo) {
        RenderCurrentViewLocked(false);
    }
    Unlock();
}

extern "C" void note4_companion_notify_network_change(void)
{
    Lock();
    if (s_active && (s_view == ViewId::kDeskStatusMemo ||
                     (s_view == ViewId::kReader && !s_book.IsOpen()))) {
        RenderCurrentViewLocked(false);
    }
    Unlock();
}

extern "C" void note4_companion_get_status(note4_companion_status_t *out_status)
{
    if (!out_status) return;
    Lock();
    std::memset(out_status, 0, sizeof(*out_status));
    out_status->companion_active = s_active;
    out_status->battery_pct = s_bat_pct;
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
    if (!muse_canvas) return;
    Lock();
    s_last_muse_canvas = *muse_canvas;
    s_have_muse_canvas = true;
    Unlock();
}

extern "C" size_t note4_companion_capture_bmp(uint8_t *out_bmp, size_t capacity)
{
    Lock();
    const note4_canvas_t *src = (s_active || !s_have_muse_canvas)
                                    ? &s_comp_canvas
                                    : &s_last_muse_canvas;
    const size_t n = note4_canvas_encode_bmp(src, out_bmp, capacity);
    Unlock();
    return n;
}
