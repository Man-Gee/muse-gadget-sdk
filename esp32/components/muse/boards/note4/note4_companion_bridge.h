/*
 * Internal C++ Bridge between note4_companion.cpp (UI/E-Paper/eBook State)
 * and note4_commands.cpp (v5 Home Link Protocol & Diagnostics Router).
 */
#ifndef NOTE4_COMPANION_BRIDGE_H_
#define NOTE4_COMPANION_BRIDGE_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "note4_companion.h"
#include "note4_store.h"

namespace note4 {

struct ScreenStateSnapshot {
    uint32_t boot_id = 1;
    std::string mode;             /* "muse_face", "muse_text", "ebook", "memo", "menu", "prompt", "standby_sleep" */
    int rotation_deg = 0;
    int width = 400;
    int height = 300;
    std::string visible_surface;  /* "avatar_status", "markdown_card", "image", "memo", "ebook_page", "menu", "prompt", "standby", "blank" */
    std::string content_id;
    std::string visible_card_id;
    std::string title;
    std::string source_command;
    int64_t content_updated_at = 0;
    int page = 1;
    int page_count = 1;
    std::string canonical_hash;
    std::string framebuffer_hash;
    PanelRetention panel_retention = PanelRetention::kUnknown;
    std::string blocking_surface; /* "none", "ebook_mode", "menu_open", "active_prompt", "voice_call", "standby_sleep" */
    bool voice_active = false;
    bool menu_open = false;
    bool ebook_mode = false;
    bool asleep = false;
    bool standby_active = false;
    int tz_offset_min = 480;
};

struct EbookLibraryEntry {
    std::string book_id;
    std::string filename;
    std::string full_path;
    std::string title;
    std::string format; /* "epub", "markdown", "text" */
    size_t size_bytes = 0;
    uint32_t hash_id = 0;
    size_t chapter = 1;
    size_t chapter_total = 1;
    size_t char_offset = 0;
    int progress_pct = 0;
    int64_t last_opened_at = 0;
    size_t bookmark_count = 0;
    bool is_active = false;
};

struct EbookBookmarkItem {
    size_t index = 0;
    size_t chapter = 1; /* 1-based */
    size_t char_offset = 0;
    std::string label;
};

Note4Store &GetStore();
int64_t CurrentEpochSec();
int64_t CurrentUptimeMs();
int CurrentTzOffsetMin();

ScreenStateSnapshot CaptureScreenState();

/* Queue a Markdown / Card / Prompt surface for rendering on epd_worker_task.
 * Checks blocking surfaces (menu, active prompt, ebook mode, quiet hours, higher-priority pinned card)
 * and advances `tx_id` accurately. Returns true if accepted for rendering, false if blocked/failed. */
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
                           std::string *out_policy_disp);

bool SubmitPromptSurface(const char *tx_id,
                         const ActivePrompt &prompt,
                         bool force_show,
                         std::string *out_blocked_by);

void RefreshVisibleCardAfterStackMutation();

/* eBook Library Management (P1.3) */
std::vector<EbookLibraryEntry> ListEbookLibrary();
bool ResolveEbookByIdOrName(const char *book_id_or_name, EbookLibraryEntry *out_entry);
bool OpenEbookById(const char *book_id_or_name,
                   bool reset_progress,
                   bool switch_to_ebook_mode,
                   EbookLibraryEntry *out_opened,
                   std::string *out_err);
bool DeleteEbookById(const char *book_id_or_name, std::string *out_deleted_id, std::string *out_err);
bool GetEbookProgress(const char *book_id_or_empty, EbookLibraryEntry *out_prog, std::string *out_err);
bool SetEbookProgress(const char *book_id_or_empty,
                      int chapter_1based,
                      int page_1based,
                      int char_offset,
                      int progress_pct,
                      EbookLibraryEntry *out_prog,
                      std::string *out_err);
bool ManageEbookBookmarks(const char *action,
                          const char *book_id_or_empty,
                          int bookmark_index,
                          const char *custom_label,
                          std::vector<EbookBookmarkItem> *out_list,
                          std::string *out_err);

}  // namespace note4

#endif  /* NOTE4_COMPANION_BRIDGE_H_ */
