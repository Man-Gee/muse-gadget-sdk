/*
 * UTF-8 + CJK Preserving Normalizer, Structured Markdown Formatter &
 * Character-Offset Reflow Word-Wrap Engine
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
    int font_scale; /* 1 or 2 */
};

/**
 * Normalize UTF-8 text into clean displayable UTF-8 + CJK text:
 * - Normalizes `\r\n` and `\r` to `\n`, collapses 3+ blank lines to `\n\n`.
 * - Preserves CJK characters and centered bullet/middle-dot codepoints (`U+2022`, `U+00B7`).
 * - If `transliterate` is true, maps smart quotes/dashes/ellipses and Latin-1
 *   accents/umlauts to readable ASCII equivalents.
 */
std::string NormalizeUtf8ToDisplayAscii(const char *utf8,
                                        size_t len,
                                        bool transliterate);

/**
 * Cleanly format structured multi-line LLM / Markdown responses for 1-bit e-paper:
 * - Strips internal `[[hatch_widget:...]]` markers.
 * - Formats `# / ## / ### Heading` lines as `[Heading]`.
 * - Formats `- ` / `* ` / `+ ` list items as crisp `• ` bullet items (preserving indent).
 * - Unwraps paired `**bold**`, `__bold__`, and inline `` `code` `` markers cleanly
 *   while preserving numbered lists, paragraph breaks, and CJK text.
 */
std::string FormatStructuredMarkdown(const char *utf8,
                                     size_t len,
                                     bool transliterate);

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
    int height_px = 18;
    int indent_px = 0;
    uint8_t nest_level = 0;
    bool first_of_item = true;
    bool last_of_block = true;
    bool checked = false;
    bool table_header = false;
    bool table_top_border = false;
    bool table_bottom_border = false;
    std::string marker; /* e.g. "1." for numbered items */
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
 * Parse and lay out rich Markdown (headings, **bold**, `code`, fenced code blocks,
 * nested bullets, task checkboxes, numbered steps, blockquotes, dividers, pipe tables,
 * and English/Chinese UTF-8) into pixel-exact e-paper pages.
 */
void LayoutRichMarkdown(const char *utf8,
                        size_t len,
                        int max_width_px,
                        int max_height_px,
                        MdDocumentLayout *out);

/**
 * Draw one page (`page_idx`) of a laid-out `MdDocumentLayout` onto `note4_canvas_t`.
 */
void RenderRichMarkdownPage(note4_canvas_t *c,
                            const MdDocumentLayout &doc,
                            size_t page_idx,
                            int x0,
                            int y0,
                            int max_width_px);

/**
 * Compute one page of word-wrapped lines starting at `start_offset` inside
 * `text`. Returns the character offset immediately following the last rendered
 * character on this page (`next_page_offset`).
 */
size_t WrapSinglePage(const std::string &text,
                      size_t start_offset,
                      const PageMetrics &metrics,
                      std::vector<TextLineSpan> *out_lines);

/**
 * Build the start-offset table for every page in `text` under `metrics`.
 * Always contains at least one entry (`0`).
 */
void PaginateChapter(const std::string &text,
                     const PageMetrics &metrics,
                     std::vector<size_t> *out_page_offsets);

/**
 * Find the 0-based page index whose span covers `anchor_char_offset`.
 * Enables seamless reflow when rotating the screen or toggling 1x/2x font scale.
 */
size_t FindPageForOffset(const std::vector<size_t> &page_offsets,
                         size_t anchor_char_offset);

}  // namespace note4

#endif  /* NOTE4_TEXT_LAYOUT_H_ */
