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
