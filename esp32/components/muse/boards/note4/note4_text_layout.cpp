/*
 * UTF-8 + CJK Preserving Normalizer, Structured Markdown Formatter &
 * Character-Offset Reflow Word-Wrap Engine
 */
#include "note4_text_layout.h"

#include <algorithm>
#include <cstring>

#include "note4_canvas_rot.h"

namespace note4 {
namespace {

void AppendUtf8(std::string *out, uint32_t cp)
{
    if (cp <= 0x7FU) {
        out->push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFU) {
        out->push_back(static_cast<char>(0xC0U | (cp >> 6)));
        out->push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp <= 0xFFFFU) {
        out->push_back(static_cast<char>(0xE0U | (cp >> 12)));
        out->push_back(static_cast<char>(0x80U | ((cp >> 6) & 0x3FU)));
        out->push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp <= 0x10FFFFU) {
        out->push_back(static_cast<char>(0xF0U | (cp >> 18)));
        out->push_back(static_cast<char>(0x80U | ((cp >> 12) & 0x3FU)));
        out->push_back(static_cast<char>(0x80U | ((cp >> 6) & 0x3FU)));
        out->push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else {
        out->push_back('?');
    }
}

/* Typographic smart punctuation & Latin-1 transliteration (never touches CJK or mid-dot bullets!) */
const char *TransliterateLatinOrPunct(uint32_t cp)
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
        /* U+2022 and U+00B7 render natively as centered 2x2 dots in note4_canvas_rot.c */
        case 0x00A9: return "(c)";
        case 0x00AE: return "(R)";
        case 0x2122: return "(TM)";
        case 0x00B0: return " deg";
        case 0x20AC: return "EUR ";
        case 0x00A3: return "GBP ";
        case 0x00A5: return "JPY ";
        /* Common Latin-1 letters for European texts */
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

bool IsCjkBreakable(uint32_t cp)
{
    /* CJK Radicals, Symbols/Punctuation, Kana, Hangul, CJK Unified Ideographs, Fullwidth */
    return (cp >= 0x2E80U && cp <= 0xA4CFU) ||
           (cp >= 0xAC00U && cp <= 0xD7AFU) ||
           (cp >= 0xF900U && cp <= 0xFAFFU) ||
           (cp >= 0xFE30U && cp <= 0xFE4FU) ||
           (cp >= 0xFF01U && cp <= 0xFF60U);
}

bool IsCjkClosingPunct(uint32_t cp)
{
    switch (cp) {
        case 0x3001: /* 、 */
        case 0x3002: /* 。 */
        case 0x3009: /* 〉 */
        case 0x300B: /* 》 */
        case 0x300D: /* 」 */
        case 0x300F: /* 』 */
        case 0x3011: /* 】 */
        case 0xFF01: /* ！ */
        case 0xFF09: /* ） */
        case 0xFF0C: /* ， */
        case 0xFF1A: /* ： */
        case 0xFF1B: /* ； */
        case 0xFF1F: /* ？ */
            return true;
        default:
            return false;
    }
}

std::string StripInlineMarkdownOnLine(const std::string &line)
{
    std::string out;
    out.reserve(line.size());
    size_t i = 0;
    const size_t n = line.size();
    while (i < n) {
        /* Unwrap paired **bold** or __bold__ */
        if (i + 3 < n &&
            ((line[i] == '*' && line[i + 1] == '*') ||
             (line[i] == '_' && line[i + 1] == '_'))) {
            const char m = line[i];
            const char pair[3] = {m, m, '\0'};
            const size_t close = line.find(pair, i + 2);
            if (close != std::string::npos && close > i + 2) {
                out.append(line, i + 2, close - (i + 2));
                i = close + 2;
                continue;
            }
        }
        /* Unwrap paired inline `code` */
        if (line[i] == '`' && (i + 1 >= n || line[i + 1] != '`')) {
            const size_t close = line.find('`', i + 1);
            if (close != std::string::npos && close > i + 1) {
                out.append(line, i + 1, close - (i + 1));
                i = close + 1;
                continue;
            }
        }
        out.push_back(line[i]);
        ++i;
    }
    return out;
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

    size_t idx = 0;
    int consecutive_newlines = 0;

    while (idx < len) {
        size_t consumed = 0;
        const uint32_t cp = note4_utf8_next(utf8 + idx, len - idx, &consumed);
        if (consumed == 0) break;

        if (cp == '\r') {
            if (idx + 1 < len && utf8[idx + 1] == '\n') {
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
            out.append("  ");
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

        /* Strip invisible Format/Zero-width chars always */
        if (cp == 0x00ADU || cp == 0x200BU || cp == 0xFEFFU) {
            continue;
        }
        if (cp == 0x00A0U) {
            out.push_back(' ');
            continue;
        }

        if (transliterate) {
            const char *rep = TransliterateLatinOrPunct(cp);
            if (rep != nullptr) {
                out.append(rep);
                continue;
            }
        }

        /* Preserve CJK & Unicode UTF-8 intact so muse_font_cjk_16 renders real glyphs! */
        AppendUtf8(&out, cp);
    }

    return out;
}

std::string FormatStructuredMarkdown(const char *utf8,
                                     size_t len,
                                     bool transliterate)
{
    std::string norm = NormalizeUtf8ToDisplayAscii(utf8, len, transliterate);
    if (norm.empty()) {
        return norm;
    }

    /* Strip internal [[hatch_widget:...]] markers */
    static const char kWidgetOpen[] = "[[hatch_widget:";
    for (;;) {
        const size_t start = norm.find(kWidgetOpen);
        if (start == std::string::npos) break;
        const size_t end = norm.find("]]", start + sizeof(kWidgetOpen) - 1);
        if (end != std::string::npos) {
            norm.erase(start, end + 2 - start);
        } else {
            norm.erase(start);
            break;
        }
    }

    std::string out;
    out.reserve(norm.size() + 32);
    bool in_fence = false;
    size_t pos = 0;
    const size_t n = norm.size();

    while (pos <= n) {
        const size_t eol = norm.find('\n', pos);
        const size_t line_end = (eol == std::string::npos) ? n : eol;
        std::string line = norm.substr(pos, line_end - pos);

        /* Trim leading whitespace while counting indent */
        size_t indent = 0;
        while (indent < line.size() && line[indent] == ' ') {
            ++indent;
        }
        const std::string trimmed = line.substr(indent);

        /* Code fence ``` line: toggle fenced block without printing raw backticks */
        if (trimmed.size() >= 3 &&
            trimmed[0] == '`' && trimmed[1] == '`' && trimmed[2] == '`') {
            in_fence = !in_fence;
            if (eol == std::string::npos) break;
            pos = eol + 1;
            continue;
        }

        if (in_fence) {
            out.append("  ");
            out.append(line);
        } else if (trimmed.empty()) {
            /* Keep at most one blank line */
            if (!out.empty() &&
                !(out.size() >= 2 && out[out.size() - 1] == '\n' && out[out.size() - 2] == '\n')) {
                out.push_back('\n');
            }
            if (eol == std::string::npos) break;
            pos = eol + 1;
            continue;
        } else {
            /* Markdown Heading: # / ## / ### / #### Title -> [Title] */
            size_t hashes = 0;
            while (hashes < trimmed.size() && hashes < 6 && trimmed[hashes] == '#') {
                ++hashes;
            }
            if (hashes > 0 && hashes < trimmed.size() && trimmed[hashes] == ' ') {
                std::string htxt = trimmed.substr(hashes + 1);
                while (!htxt.empty() && (htxt.back() == '#' || htxt.back() == ' ')) {
                    htxt.pop_back();
                }
                htxt = StripInlineMarkdownOnLine(htxt);
                if (!out.empty() &&
                    !(out.size() >= 2 && out[out.size() - 1] == '\n' && out[out.size() - 2] == '\n')) {
                    out.push_back('\n');
                }
                out.push_back('[');
                out.append(htxt);
                out.push_back(']');
            } else if ((trimmed == "---" || trimmed == "***" || trimmed == "___")) {
                out.append("----------------");
            } else if (trimmed.size() >= 2 &&
                       (trimmed[0] == '-' || trimmed[0] == '*' || trimmed[0] == '+') &&
                       trimmed[1] == ' ') {
                /* Markdown unordered list bullet -> centered • dot (`U+2022`) */
                const size_t pad = std::min<size_t>(6, (indent / 2) * 2);
                out.append(pad, ' ');
                out.append("\xE2\x80\xA2 ");
                out.append(StripInlineMarkdownOnLine(trimmed.substr(2)));
            } else if (trimmed.size() >= 2 && trimmed[0] == '>' && trimmed[1] == ' ') {
                out.append("| ");
                out.append(StripInlineMarkdownOnLine(trimmed.substr(2)));
            } else {
                const size_t pad = std::min<size_t>(6, indent);
                out.append(pad, ' ');
                out.append(StripInlineMarkdownOnLine(trimmed));
            }
        }

        if (eol == std::string::npos) break;
        out.push_back('\n');
        pos = eol + 1;
    }

    while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) {
        out.pop_back();
    }
    return out;
}

/* Measure single visual line starting at byte offset `pos` inside UTF-8 `text`. */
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

    if (text[pos] == '\n') {
        out_span->start_offset = pos;
        out_span->length = 0;
        return pos + 1;
    }

    int width_px = 0;
    size_t cursor = pos;
    size_t last_break_end = 0;
    size_t last_break_next = 0;
    bool have_break = false;

    while (cursor < n) {
        if (text[cursor] == '\n') {
            out_span->start_offset = pos;
            out_span->length = cursor - pos;
            return cursor + 1;
        }

        size_t consumed = 0;
        const uint32_t cp = note4_utf8_next(text.data() + cursor, n - cursor, &consumed);
        if (consumed == 0) break;

        const int cw = note4_font_codepoint_width(cp, scale);
        if (width_px + cw > max_w && cursor > pos) {
            if (have_break && !IsCjkClosingPunct(cp)) {
                out_span->start_offset = pos;
                out_span->length = last_break_end - pos;
                size_t next = last_break_next;
                while (next < n && text[next] == ' ') {
                    ++next;
                }
                return next;
            }
            /* Break cleanly at current UTF-8 codepoint boundary (never mid-UTF-8!) */
            out_span->start_offset = pos;
            out_span->length = cursor - pos;
            return cursor;
        }

        width_px += cw;
        const size_t after_cp = cursor + consumed;
        if (cp == ' ' && cursor > pos) {
            /* Only break after spaces past leading indentation */
            bool all_lead_spaces = true;
            for (size_t k = pos; k < cursor; ++k) {
                if (text[k] != ' ') {
                    all_lead_spaces = false;
                    break;
                }
            }
            if (!all_lead_spaces) {
                last_break_end = cursor;
                last_break_next = after_cp;
                have_break = true;
            }
        } else if (cp == '-' && cursor > pos) {
            last_break_end = after_cp;
            last_break_next = after_cp;
            have_break = true;
        } else if (IsCjkBreakable(cp)) {
            /* CJK characters wrap naturally after any character unless next is closing punct */
            size_t peek_len = 0;
            const uint32_t next_cp = (after_cp < n)
                ? note4_utf8_next(text.data() + after_cp, n - after_cp, &peek_len)
                : 0;
            if (!IsCjkClosingPunct(next_cp)) {
                last_break_end = after_cp;
                last_break_next = after_cp;
                have_break = true;
            }
        }
        cursor = after_cp;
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

    /* Snap `pos` forward if it ever landed on a UTF-8 continuation byte (10xxxxxx) */
    while (pos < n && (static_cast<unsigned char>(text[pos]) & 0xC0U) == 0x80U) {
        ++pos;
    }

    for (int line_idx = 0; line_idx < metrics.max_lines && pos < n; ++line_idx) {
        if (line_idx == 0 && pos > 0 && text[pos] == '\n') {
            ++pos;
            if (pos >= n) break;
        }
        TextLineSpan span = { pos, 0 };
        size_t next_pos = FitNextLine(text, pos, metrics.max_width_px, scale, &span);
        if (next_pos <= pos) {
            size_t step = 0;
            (void)note4_utf8_next(text.data() + pos, n - pos, &step);
            next_pos = pos + (step > 0 ? step : 1);
        }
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
