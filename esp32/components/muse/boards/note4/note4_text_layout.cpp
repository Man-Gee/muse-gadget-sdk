/*
 * UTF-8 Sanitizer & Character-Offset Reflow Word-Wrap Engine
 */
#include "note4_text_layout.h"

#include <algorithm>
#include <cstring>

#include "note4_canvas_rot.h"

namespace note4 {
namespace {

/* Decode one UTF-8 codepoint starting at s[0..rem-1]; advances *consumed >= 1. */
uint32_t DecodeNextUtf8(const unsigned char *s, size_t rem, size_t *consumed)
{
    if (rem == 0) {
        *consumed = 0;
        return 0;
    }
    const unsigned char b0 = s[0];
    if (b0 < 0x80U) {
        *consumed = 1;
        return b0;
    }
    if ((b0 & 0xE0U) == 0xC0U && rem >= 2 && (s[1] & 0xC0U) == 0x80U) {
        const uint32_t cp = ((uint32_t)(b0 & 0x1FU) << 6) | (uint32_t)(s[1] & 0x3FU);
        if (cp >= 0x80U) {
            *consumed = 2;
            return cp;
        }
    } else if ((b0 & 0xF0U) == 0xE0U && rem >= 3 &&
               (s[1] & 0xC0U) == 0x80U && (s[2] & 0xC0U) == 0x80U) {
        const uint32_t cp = ((uint32_t)(b0 & 0x0FU) << 12) |
                            ((uint32_t)(s[1] & 0x3FU) << 6) |
                            (uint32_t)(s[2] & 0x3FU);
        if (cp >= 0x800U) {
            *consumed = 3;
            return cp;
        }
    } else if ((b0 & 0xF8U) == 0xF0U && rem >= 4 &&
               (s[1] & 0xC0U) == 0x80U && (s[2] & 0xC0U) == 0x80U &&
               (s[3] & 0xC0U) == 0x80U) {
        const uint32_t cp = ((uint32_t)(b0 & 0x07U) << 18) |
                            ((uint32_t)(s[1] & 0x3FU) << 12) |
                            ((uint32_t)(s[2] & 0x3FU) << 6) |
                            (uint32_t)(s[3] & 0x3FU);
        if (cp >= 0x10000U && cp <= 0x10FFFFU) {
            *consumed = 4;
            return cp;
        }
    }
    /* Invalid UTF-8 byte -> consume 1 byte and return replacement U+FFFD. */
    *consumed = 1;
    return 0xFFFDU;
}

const char *TransliterateCodepoint(uint32_t cp)
{
    switch (cp) {
        case 0x00A0: return " ";    /* NBSP */
        case 0x00AD: return "";     /* Soft hyphen */
        case 0x200B: return "";     /* Zero-width space */
        case 0xFEFF: return "";     /* UTF-8 BOM */
        case 0x00AB:
        case 0x00BB:
        case 0x201C:
        case 0x201D:
        case 0x201E: return "\"";
        case 0x2018:
        case 0x2019:
        case 0x201A:
        case 0x2032: return "'";
        case 0x2010:
        case 0x2011:
        case 0x2012:
        case 0x2013:
        case 0x2212: return "-";
        case 0x2014:
        case 0x2015: return "--";
        case 0x2026: return "...";
        case 0x2022:
        case 0x00B7: return "*";
        case 0x00A9: return "(c)";
        case 0x00AE: return "(R)";
        case 0x2122: return "(TM)";
        case 0x00B0: return " deg";
        case 0x20AC: return "EUR ";
        case 0x00A3: return "GBP ";
        case 0x00A5: return "JPY ";
        /* German / Nordic / French / Spanish common Latin-1 letters */
        case 0x00C4: return "Ae";
        case 0x00E4: return "ae";
        case 0x00D6: return "Oe";
        case 0x00F6: return "oe";
        case 0x00DC: return "Ue";
        case 0x00FC: return "ue";
        case 0x00DF: return "ss";
        case 0x00C5: return "Aa";
        case 0x00E5: return "aa";
        case 0x00C6: return "AE";
        case 0x00E6: return "ae";
        case 0x00D8: return "Oe";
        case 0x00F8: return "oe";
        case 0x00C0: case 0x00C1: case 0x00C2: case 0x00C3: return "A";
        case 0x00E0: case 0x00E1: case 0x00E2: case 0x00E3: return "a";
        case 0x00C7: return "C";
        case 0x00E7: return "c";
        case 0x00C8: case 0x00C9: case 0x00CA: case 0x00CB: return "E";
        case 0x00E8: case 0x00E9: case 0x00EA: case 0x00EB: return "e";
        case 0x00CC: case 0x00CD: case 0x00CE: case 0x00CF: return "I";
        case 0x00EC: case 0x00ED: case 0x00EE: case 0x00EF: return "i";
        case 0x00D1: return "N";
        case 0x00F1: return "n";
        case 0x00D2: case 0x00D3: case 0x00D4: case 0x00D5: return "O";
        case 0x00F2: case 0x00F3: case 0x00F4: case 0x00F5: return "o";
        case 0x00D9: case 0x00DA: case 0x00DB: return "U";
        case 0x00F9: case 0x00FA: case 0x00FB: return "u";
        case 0x00DD: return "Y";
        case 0x00FD: case 0x00FF: return "y";
        default: return nullptr;
    }
}

}  // namespace

std::string NormalizeUtf8ToDisplayAscii(const char *utf8,
                                        size_t len,
                                        bool transliterate)
{
    std::string out;
    if (!utf8 || len == 0) {
        return out;
    }
    out.reserve(len);

    const unsigned char *ptr = reinterpret_cast<const unsigned char *>(utf8);
    size_t idx = 0;
    int consecutive_newlines = 0;

    while (idx < len) {
        size_t consumed = 0;
        const uint32_t cp = DecodeNextUtf8(ptr + idx, len - idx, &consumed);
        if (consumed == 0) break;

        /* Handle CRLF as single newline */
        if (cp == '\r') {
            if (idx + 1 < len && ptr[idx + 1] == '\n') {
                idx += 2;
            } else {
                idx += 1;
            }
            if (consecutive_newlines < 2) {
                out.push_back('\n');
            }
            consecutive_newlines++;
            continue;
        }
        idx += consumed;

        if (cp == '\n') {
            /* Trim trailing spaces before newline */
            while (!out.empty() && out.back() == ' ') {
                out.pop_back();
            }
            if (consecutive_newlines < 2) {
                out.push_back('\n');
            }
            consecutive_newlines++;
            continue;
        }

        if (cp == '\t') {
            out.push_back(' ');
            consecutive_newlines = 0;
            continue;
        }

        if (cp < 0x20U || cp == 0x7FU) {
            continue;
        }

        consecutive_newlines = 0;
        if (cp <= 0x7EU) {
            out.push_back(static_cast<char>(cp));
            continue;
        }

        if (transliterate) {
            const char *rep = TransliterateCodepoint(cp);
            if (rep != nullptr) {
                out.append(rep);
                continue;
            }
        }
        /* Explicit '?' fallback so unmapped glyphs (e.g. CJK) are never silently lost. */
        out.push_back('?');
    }

    return out;
}

/* Measure single visual line starting at `pos` inside `text` that fits `max_w`. */
static size_t FitNextLine(const std::string &text,
                          size_t pos,
                          int max_w,
                          int scale,
                          TextLineSpan *out_span)
{
    const size_t n = text.size();
    if (pos >= n) {
        out_span->start_offset = n;
        out_span->length = 0;
        return n;
    }

    /* Blank line / immediate paragraph break */
    if (text[pos] == '\n') {
        out_span->start_offset = pos;
        out_span->length = 0;
        return pos + 1;
    }

    int width_px = 0;
    size_t cursor = pos;
    size_t last_break_end = 0;      /* End of text before break char */
    size_t last_break_next = 0;     /* Start of next line after break char */
    bool have_break = false;

    while (cursor < n) {
        const char ch = text[cursor];
        if (ch == '\n') {
            out_span->start_offset = pos;
            out_span->length = cursor - pos;
            return cursor + 1;
        }

        const int cw = note4_font_char_width(ch, scale);
        if (width_px + cw > max_w && cursor > pos) {
            if (have_break) {
                out_span->start_offset = pos;
                out_span->length = last_break_end - pos;
                /* Skip additional spaces at wrap boundary */
                size_t next = last_break_next;
                while (next < n && text[next] == ' ') {
                    ++next;
                }
                return next;
            }
            /* Single overlong word/URL: hard-break at character boundary */
            out_span->start_offset = pos;
            out_span->length = cursor - pos;
            return cursor;
        }

        width_px += cw;
        if (ch == ' ') {
            last_break_end = cursor;
            last_break_next = cursor + 1;
            have_break = true;
        } else if (ch == '-' && cursor > pos) {
            last_break_end = cursor + 1;
            last_break_next = cursor + 1;
            have_break = true;
        }
        ++cursor;
    }

    out_span->start_offset = pos;
    out_span->length = n - pos;
    return n;
}

size_t WrapSinglePage(const std::string &text,
                      size_t start_offset,
                      const PageMetrics &metrics,
                      std::vector<TextLineSpan> *out_lines)
{
    if (out_lines) {
        out_lines->clear();
    }
    const size_t n = text.size();
    if (start_offset >= n || metrics.max_lines <= 0 || metrics.max_width_px <= 16) {
        return n;
    }

    const int scale = metrics.font_scale >= 2 ? 2 : 1;
    size_t pos = start_offset;

    for (int line_idx = 0; line_idx < metrics.max_lines && pos < n; ++line_idx) {
        /* Avoid leading blank line at the very top of a newly wrapped page */
        if (line_idx == 0 && pos > 0 && text[pos] == '\n') {
            ++pos;
            if (pos >= n) break;
        }
        TextLineSpan span = { pos, 0 };
        size_t next_pos = FitNextLine(text, pos, metrics.max_width_px, scale, &span);
        if (next_pos <= pos) {
            next_pos = pos + 1; /* Guarantee forward progress */
        }
        /* Trim trailing spaces on visual line */
        while (span.length > 0 && text[span.start_offset + span.length - 1] == ' ') {
            span.length--;
        }
        if (out_lines) {
            out_lines->push_back(span);
        }
        pos = next_pos;
    }
    return pos;
}

void PaginateChapter(const std::string &text,
                     const PageMetrics &metrics,
                     std::vector<size_t> *out_page_offsets)
{
    if (!out_page_offsets) return;
    out_page_offsets->clear();
    out_page_offsets->push_back(0);

    if (text.empty() || metrics.max_lines <= 0 || metrics.max_width_px <= 16) {
        return;
    }

    size_t pos = 0;
    const size_t n = text.size();
    while (pos < n) {
        const size_t next = WrapSinglePage(text, pos, metrics, nullptr);
        if (next >= n || next <= pos) {
            break;
        }
        out_page_offsets->push_back(next);
        pos = next;
    }
}

size_t FindPageForOffset(const std::vector<size_t> &page_offsets,
                         size_t anchor_char_offset)
{
    if (page_offsets.empty()) {
        return 0;
    }
    auto it = std::upper_bound(page_offsets.begin(), page_offsets.end(),
                               anchor_char_offset);
    if (it == page_offsets.begin()) {
        return 0;
    }
    return static_cast<size_t>(std::distance(page_offsets.begin(), it) - 1);
}

}  // namespace note4
