/*
 * UTF-8 + CJK Preserving Normalizer, Rich Proportional Markdown Layout Engine,
 * Interactive Checklist Helpers & Character-Offset Reflow Word-Wrap Engine
 */
#ifndef NOTE4_TEXT_LAYOUT_H_
#define NOTE4_TEXT_LAYOUT_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "note4_canvas_rot.h"

namespace note4 {

struct TextLineSpan {
    size_t start_offset;
    size_t length;
};

struct PageMetrics {
    int max_width_px;
    int max_lines;
    int font_scale; /* 1 (Montserrat 16) or 2 (Montserrat 28) */
};

std::string NormalizeUtf8ToDisplayAscii(const char *utf8,
                                        size_t len,
                                        bool transliterate);

/**
 * Strip `[[hatch_widget:...]]` markers and normalize UTF-8/CJK while PRESERVING
 * raw Markdown syntax (`#`, `**bold**`, `` `code` ``, `- [ ]`, `| table |`) so
 * `LayoutRichMarkdown` and interactive checklist toggling work natively on stored
 * chat turns and memos.
 */
std::string NormalizeMarkdownPreservingSyntax(const char *utf8,
                                              size_t len,
                                              bool transliterate);

/**
 * Plain-text structured Markdown formatter (used for single-line caption snippets).
 */
std::string FormatStructuredMarkdown(const char *utf8,
                                     size_t len,
                                     bool transliterate);

/**
 * Count `- [ ] ` / `- [x] ` (or `* [ ]`, `+ [ ]`) task lines outside fenced code
 * blocks inside `markdown_utf8`.
 */
size_t CountMarkdownCheckboxes(const std::string &markdown_utf8);

/**
 * Toggle the `target_idx`-th (`0`-based) task checkbox (`[ ]` <-> `[x]`) in-place
 * inside `markdown_utf8`. Returns true when toggled.
 */
bool ToggleMarkdownCheckboxAtIndex(std::string *markdown_utf8, size_t target_idx);

enum class MdLineKind : uint8_t {
    kSpacer = 0,
    kHrule,
    kHeading1,
    kHeading2,
    kHeading3,
    kParagraph,
    kBullet,
    kCheckbox,
    kNumbered,
    kQuote,
    kCode,
    kTableRow,
};

struct MdInlineRun {
    std::string text;
    bool bold = false;
    bool code = false;
};

struct MdTableCellLine {
    int col_x = 0;
    int col_w = 0;
    std::vector<MdInlineRun> runs;
};

struct MdVisualLine {
    MdLineKind kind = MdLineKind::kParagraph;
    note4_font_role_t font_role = NOTE4_FONT_UI_BODY;
    int height_px = 20;
    int indent_px = 0;
    uint8_t nest_level = 0;
    int checkbox_index = -1;
    bool first_of_item = true;
    bool last_of_block = true;
    bool checked = false;
    bool table_header = false;
    bool table_top_border = false;
    bool table_bottom_border = false;
    std::string marker;
    std::vector<MdInlineRun> runs;
    std::vector<MdTableCellLine> cells;
};

struct MdPageSlice {
    size_t first_line = 0;
    size_t line_count = 0;
};

struct MdDocumentLayout {
    int layout_width_px = 0;
    int layout_height_px = 0;
    std::vector<MdVisualLine> lines;
    std::vector<MdPageSlice> pages;
};

/**
 * Parse and lay out rich Markdown (Montserrat 20 `# H1`, bold Montserrat 16 `## H2`/`### H3`,
 * `**bold**`, monospace `` `code` `` pills, fenced code cards, nested bullets, rounded
 * `- [ ]`/`- [x]` checkboxes, numbered steps, blockquotes, dividers, pipe tables,
 * and English/Chinese UTF-8) into pixel-exact e-paper pages.
 */
void LayoutRichMarkdown(const char *utf8,
                        size_t len,
                        int max_width_px,
                        int max_height_px,
                        MdDocumentLayout *out);

/**
 * Draw one page (`page_idx`) of `MdDocumentLayout`. If `focused_checkbox_idx >= 0`,
 * highlights that interactive checklist row with a rounded selection frame.
 */
void RenderRichMarkdownPage(note4_canvas_t *c,
                            const MdDocumentLayout &doc,
                            size_t page_idx,
                            int x0,
                            int y0,
                            int max_width_px,
                            int focused_checkbox_idx = -1);

size_t WrapSinglePage(const std::string &text,
                      size_t start_offset,
                      const PageMetrics &metrics,
                      std::vector<TextLineSpan> *out_lines);

void PaginateChapter(const std::string &text,
                     const PageMetrics &metrics,
                     std::vector<size_t> *out_page_offsets);

size_t FindPageForOffset(const std::vector<size_t> &page_offsets,
                         size_t anchor_char_offset);

}  // namespace note4

#endif  /* NOTE4_TEXT_LAYOUT_H_ */
