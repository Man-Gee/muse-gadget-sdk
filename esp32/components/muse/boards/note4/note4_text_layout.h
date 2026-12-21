/*
 * UTF-8 Sanitizer & Character-Offset Reflow Word-Wrap Engine
 *
 * Shared by the EPUB/TXT/MD reader, Desk Sticky Memo, and status detail views.
 * - Preserves exact character offsets across 0/90/180/270° rotation and 1x/2x
 *   font scale toggles so readers never lose their place.
 * - Decodes multi-byte UTF-8 codepoints cleanly:
 *     * Optional smart transliteration converts curly quotes, em/en-dashes,
 *       ellipses, non-breaking spaces, and common Latin-1 accents/umlauts to
 *       clean ASCII equivalents.
 *     * All unmapped non-ASCII codepoints (such as CJK characters without a
 *       CJK bitmap font) emit a single visible '?' per codepoint (never dropped
 *       silently, and never 3x '???' for one 3-byte UTF-8 character).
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
 * Normalize UTF-8 text into displayable ASCII text:
 * - Normalizes `\r\n` and `\r` to `\n`, collapses 3+ blank lines to `\n\n`.
 * - If `transliterate` is true, maps typographic punctuation (`“ ” ‘ ’ — – …`)
 *   and common Latin-1 accented letters (`ä`->`ae`, `ö`->`oe`, `ü`->`ue`,
 *   `ß`->`ss`, `é`->`e`, etc.) to readable ASCII.
 * - Every unmapped codepoint > U+007E produces `'?'` so missing glyphs remain
 *   explicitly visible.
 */
std::string NormalizeUtf8ToDisplayAscii(const char *utf8,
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
