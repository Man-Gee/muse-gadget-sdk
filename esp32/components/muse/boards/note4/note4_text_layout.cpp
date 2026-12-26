/*
 * UTF-8 + CJK Preserving Normalizer, Rich Proportional Markdown Layout Engine,
 * Interactive Checklist Helpers & Character-Offset Reflow Word-Wrap Engine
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

const char *TransliterateLatinOrPunct(uint32_t cp)
{
    switch (cp) {
        case 0x00A0: return " ";
        case 0x00AD: return "";
        case 0x200B: return "";
        case 0xFEFF: return "";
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
        case 0x00A9: return "(c)";
        case 0x00AE: return "(R)";
        case 0x2122: return "(TM)";
        case 0x00B0: return " deg";
        case 0x20AC: return "EUR ";
        case 0x00A3: return "GBP ";
        case 0x00A5: return "JPY ";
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
    return (cp >= 0x2600U && cp <= 0x27BFU) ||
           (cp >= 0x2E80U && cp <= 0xA4CFU) ||
           (cp >= 0xAC00U && cp <= 0xD7AFU) ||
           (cp >= 0xF900U && cp <= 0xFAFFU) ||
           (cp >= 0xFE30U && cp <= 0xFE4FU) ||
           (cp >= 0xFF01U && cp <= 0xFF60U) ||
           (cp >= 0x1F300U && cp <= 0x1FAFFU) ||
           (cp >= 0x20000U && cp <= 0x2FA1FU);
}

bool IsCjkClosingPunct(uint32_t cp)
{
    switch (cp) {
        case 0x3001: case 0x3002: case 0x3009: case 0x300B:
        case 0x300D: case 0x300F: case 0x3011: case 0xFF01:
        case 0xFF09: case 0xFF0C: case 0xFF1A: case 0xFF1B:
        case 0xFF1F:
            return true;
        default:
            return false;
    }
}

void StripHatchWidgetMarkers(std::string *norm)
{
    static const char kWidgetOpen[] = "[[hatch_widget:";
    for (;;) {
        const size_t start = norm->find(kWidgetOpen);
        if (start == std::string::npos) break;
        const size_t end = norm->find("]]", start + sizeof(kWidgetOpen) - 1);
        if (end != std::string::npos) {
            norm->erase(start, end + 2 - start);
        } else {
            norm->erase(start);
            break;
        }
    }
}

std::string StripInlineMarkdownOnLine(const std::string &line)
{
    std::string out;
    out.reserve(line.size());
    size_t i = 0;
    const size_t n = line.size();
    while (i < n) {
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

bool FindCheckboxBracketOnRawLine(const std::string &raw,
                                  size_t line_start,
                                  size_t line_end,
                                  size_t *out_state_char_pos)
{
    size_t p = line_start;
    while (p < line_end && raw[p] == ' ') ++p;
    if (p + 5 >= line_end) return false;
    if ((raw[p] != '-' && raw[p] != '*' && raw[p] != '+') || raw[p + 1] != ' ') {
        return false;
    }
    if (raw[p + 2] == '[' &&
        (raw[p + 3] == ' ' || raw[p + 3] == 'x' || raw[p + 3] == 'X') &&
        raw[p + 4] == ']' && raw[p + 5] == ' ') {
        if (out_state_char_pos) *out_state_char_pos = p + 3;
        return true;
    }
    return false;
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

        if (cp == 0x200DU) {
            /* Zero-Width Joiner: drop ZWJ and the joined emoji component so ZWJ sequences show cleanly as their base emoji */
            if (idx < len) {
                size_t next_c = 0;
                (void)note4_utf8_next(utf8 + idx, len - idx, &next_c);
                idx += next_c;
            }
            continue;
        }
        if (cp == 0x00ADU ||
            (cp >= 0x0300U && cp <= 0x036FU) ||
            (cp >= 0x200BU && cp <= 0x200FU) ||
            (cp >= 0x202AU && cp <= 0x202EU) ||
            (cp >= 0x2060U && cp <= 0x2064U) ||
            cp == 0x20E3U ||
            (cp >= 0xFE00U && cp <= 0xFE0FU) ||
            cp == 0xFEFFU ||
            (cp >= 0x1F3FBU && cp <= 0x1F3FFU) ||
            (cp >= 0xE0020U && cp <= 0xE007FU)) {
            continue;
        }
        if (cp == 0x00A0U || (cp >= 0x2000U && cp <= 0x200AU) || cp == 0x202FU || cp == 0x205FU) {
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

        AppendUtf8(&out, cp);
    }

    return out;
}

std::string NormalizeMarkdownPreservingSyntax(const char *utf8,
                                              size_t len,
                                              bool transliterate)
{
    std::string norm = NormalizeUtf8ToDisplayAscii(utf8, len, transliterate);
    if (norm.empty()) return norm;
    StripHatchWidgetMarkers(&norm);
    while (!norm.empty() && (norm.back() == '\n' || norm.back() == ' ')) {
        norm.pop_back();
    }
    size_t lead = 0;
    while (lead < norm.size() && norm[lead] == '\n') {
        ++lead;
    }
    if (lead > 0) {
        norm.erase(0, lead);
    }
    return norm;
}

size_t CountMarkdownCheckboxes(const std::string &markdown_utf8)
{
    size_t count = 0;
    bool in_fence = false;
    size_t pos = 0;
    const size_t n = markdown_utf8.size();
    while (pos <= n) {
        const size_t eol = markdown_utf8.find('\n', pos);
        const size_t line_end = (eol == std::string::npos) ? n : eol;
        size_t ind = pos;
        while (ind < line_end && markdown_utf8[ind] == ' ') ++ind;
        if (line_end - ind >= 3 &&
            markdown_utf8[ind] == '`' &&
            markdown_utf8[ind + 1] == '`' &&
            markdown_utf8[ind + 2] == '`') {
            in_fence = !in_fence;
        } else if (!in_fence && FindCheckboxBracketOnRawLine(markdown_utf8, pos, line_end, nullptr)) {
            ++count;
        }
        if (eol == std::string::npos) break;
        pos = eol + 1;
    }
    return count;
}

bool ToggleMarkdownCheckboxAtIndex(std::string *markdown_utf8, size_t target_idx)
{
    if (!markdown_utf8) return false;
    size_t count = 0;
    bool in_fence = false;
    size_t pos = 0;
    const size_t n = markdown_utf8->size();
    while (pos <= n) {
        const size_t eol = markdown_utf8->find('\n', pos);
        const size_t line_end = (eol == std::string::npos) ? n : eol;
        size_t ind = pos;
        while (ind < line_end && (*markdown_utf8)[ind] == ' ') ++ind;
        if (line_end - ind >= 3 &&
            (*markdown_utf8)[ind] == '`' &&
            (*markdown_utf8)[ind + 1] == '`' &&
            (*markdown_utf8)[ind + 2] == '`') {
            in_fence = !in_fence;
        } else if (!in_fence) {
            size_t state_pos = 0;
            if (FindCheckboxBracketOnRawLine(*markdown_utf8, pos, line_end, &state_pos)) {
                if (count == target_idx) {
                    const char cur = (*markdown_utf8)[state_pos];
                    (*markdown_utf8)[state_pos] = (cur == 'x' || cur == 'X') ? ' ' : 'x';
                    return true;
                }
                ++count;
            }
        }
        if (eol == std::string::npos) break;
        pos = eol + 1;
    }
    return false;
}

std::string FormatStructuredMarkdown(const char *utf8,
                                     size_t len,
                                     bool transliterate)
{
    std::string norm = NormalizeUtf8ToDisplayAscii(utf8, len, transliterate);
    if (norm.empty()) {
        return norm;
    }
    StripHatchWidgetMarkers(&norm);

    /* Unwrap multi-line inline `code` spans (outside ``` fences) so pre-wrapped captions
     * like `title: "Markdown\nTest"` never leak raw backticks on the FACE screen */
    {
        std::string cleaned;
        cleaned.reserve(norm.size());
        size_t k = 0;
        bool fence = false;
        while (k < norm.size()) {
            if (k + 2 < norm.size() && norm[k] == '`' && norm[k + 1] == '`' && norm[k + 2] == '`') {
                fence = !fence;
                cleaned.append("```");
                k += 3;
                continue;
            }
            if (!fence && norm[k] == '`' && (k + 1 >= norm.size() || norm[k + 1] != '`')) {
                const size_t close = norm.find('`', k + 1);
                if (close != std::string::npos && close > k + 1 && (close - k) <= 160 &&
                    norm.compare(k + 1, std::min<size_t>(3, close - k - 1), "```") != 0) {
                    cleaned.append(norm, k + 1, close - (k + 1));
                    k = close + 1;
                    continue;
                }
            }
            cleaned.push_back(norm[k]);
            ++k;
        }
        norm.swap(cleaned);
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

        size_t indent = 0;
        while (indent < line.size() && line[indent] == ' ') {
            ++indent;
        }
        const std::string trimmed = line.substr(indent);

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
            if (!out.empty() &&
                !(out.size() >= 2 && out[out.size() - 1] == '\n' && out[out.size() - 2] == '\n')) {
                out.push_back('\n');
            }
            if (eol == std::string::npos) break;
            pos = eol + 1;
            continue;
        } else {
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
            out_span->start_offset = pos;
            out_span->length = cursor - pos;
            return cursor;
        }

        width_px += cw;
        const size_t after_cp = cursor + consumed;
        if (cp == ' ' && cursor > pos) {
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

namespace {

std::vector<MdInlineRun> ParseInlineRuns(const std::string &src, bool force_bold)
{
    std::vector<MdInlineRun> runs;
    std::string plain_accum;
    auto flush_plain = [&]() {
        if (!plain_accum.empty()) {
            runs.push_back({plain_accum, force_bold, false});
            plain_accum.clear();
        }
    };

    const size_t n = src.size();
    size_t i = 0;
    while (i < n) {
        if (src[i] == '\\' && i + 1 < n &&
            std::strchr("*_`[]()#+-|.!", src[i + 1]) != nullptr) {
            plain_accum.push_back(src[i + 1]);
            i += 2;
            continue;
        }

        if (src[i] == '`') {
            size_t ticks = 1;
            while (i + ticks < n && src[i + ticks] == '`') ++ticks;
            const std::string delim(ticks, '`');
            const size_t close = src.find(delim, i + ticks);
            if (close != std::string::npos && close > i + ticks) {
                flush_plain();
                std::string code_txt = src.substr(i + ticks, close - (i + ticks));
                runs.push_back({code_txt, false, true});
                i = close + ticks;
                continue;
            }
        }

        if (i + 3 < n &&
            ((src[i] == '*' && src[i + 1] == '*') ||
             (src[i] == '_' && src[i + 1] == '_'))) {
            const char pair[3] = {src[i], src[i], '\0'};
            const size_t close = src.find(pair, i + 2);
            if (close != std::string::npos && close > i + 2) {
                flush_plain();
                std::string inner = src.substr(i + 2, close - (i + 2));
                auto sub = ParseInlineRuns(inner, true);
                for (auto &r : sub) runs.push_back(std::move(r));
                i = close + 2;
                continue;
            }
        }

        if ((src[i] == '[' || (src[i] == '!' && i + 1 < n && src[i + 1] == '['))) {
            const bool is_img = (src[i] == '!');
            const size_t lb = is_img ? (i + 1) : i;
            const size_t rb = src.find(']', lb + 1);
            if (rb != std::string::npos && rb + 1 < n && src[rb + 1] == '(') {
                const size_t rp = src.find(')', rb + 2);
                if (rp != std::string::npos) {
                    std::string label = src.substr(lb + 1, rb - (lb + 1));
                    if (!label.empty()) {
                        auto sub = ParseInlineRuns(label, force_bold);
                        flush_plain();
                        for (auto &r : sub) runs.push_back(std::move(r));
                    }
                    i = rp + 1;
                    continue;
                }
            }
        }

        if (src[i] == '*' && i + 2 < n && src[i + 1] != ' ' && src[i + 1] != '*') {
            const size_t close = src.find('*', i + 1);
            if (close != std::string::npos && close > i + 1 && src[close - 1] != ' ') {
                std::string inner = src.substr(i + 1, close - (i + 1));
                plain_accum.append(inner);
                i = close + 1;
                continue;
            }
        }

        plain_accum.push_back(src[i]);
        ++i;
    }
    flush_plain();
    return runs;
}

constexpr int kInlineCodeChromePx = 8; /* 1px outer L + 3px inner L + text + 3px inner R + 1px outer R */

struct StyledAtom {
    std::string utf8;
    int width_px = 0;
    bool bold = false;
    bool code = false;
    bool has_pill_chrome = false;
    bool is_space = false;
    bool is_cjk = false;
};

int MeasureRunWidth(const MdInlineRun &r, note4_font_role_t base_role)
{
    const note4_font_role_t role = r.code ? NOTE4_FONT_UI_MONO : base_role;
    int w = note4_font_role_text_n_width(role, r.text.data(), r.text.size(), r.code ? false : r.bold);
    if (r.code && !r.text.empty()) {
        w += kInlineCodeChromePx;
    }
    return w;
}

std::vector<StyledAtom> TokenizeRuns(const std::vector<MdInlineRun> &runs,
                                     note4_font_role_t base_role)
{
    std::vector<StyledAtom> atoms;
    for (const auto &r : runs) {
        const note4_font_role_t role = r.code ? NOTE4_FONT_UI_MONO : base_role;
        const bool eff_bold = r.code ? false : r.bold;
        if (r.code) {
            const int full_w = MeasureRunWidth(r, base_role);
            if (full_w <= 160) {
                atoms.push_back({r.text, full_w, false, true, true, false, false});
                continue;
            }
        }
        size_t pos = 0;
        const size_t n = r.text.size();
        std::string word_buf;
        auto flush_word = [&]() {
            if (!word_buf.empty()) {
                const int ww = note4_font_role_text_n_width(role, word_buf.data(), word_buf.size(), eff_bold);
                atoms.push_back({word_buf, ww, eff_bold, r.code, false, false, false});
                word_buf.clear();
            }
        };

        while (pos < n) {
            size_t consumed = 0;
            const uint32_t cp = note4_utf8_next(r.text.data() + pos, n - pos, &consumed);
            if (consumed == 0) break;
            const int cp_w = note4_font_role_codepoint_width(role, cp, eff_bold);

            if (cp == ' ') {
                flush_word();
                atoms.push_back({" ", cp_w, eff_bold, r.code, false, true, false});
            } else if (IsCjkBreakable(cp)) {
                flush_word();
                atoms.push_back({r.text.substr(pos, consumed), cp_w, eff_bold, r.code, false, false, true});
            } else if (cp == '-' && !word_buf.empty()) {
                word_buf.append(r.text, pos, consumed);
                flush_word();
            } else {
                word_buf.append(r.text, pos, consumed);
            }
            pos += consumed;
        }
        flush_word();
    }
    return atoms;
}

void AppendAtomToLineRuns(std::vector<MdInlineRun> *line_runs, const StyledAtom &a)
{
    if (!line_runs->empty() &&
        line_runs->back().code == a.code &&
        (a.code || line_runs->back().bold == a.bold)) {
        line_runs->back().text.append(a.utf8);
    } else {
        line_runs->push_back({a.utf8, a.bold, a.code});
    }
}

std::vector<std::vector<MdInlineRun>> WrapStyledRuns(const std::vector<MdInlineRun> &runs,
                                                     int avail_w,
                                                     note4_font_role_t base_role)
{
    std::vector<std::vector<MdInlineRun>> wrapped;
    if (avail_w < 24) avail_w = 24;
    const auto atoms = TokenizeRuns(runs, base_role);
    if (atoms.empty()) {
        wrapped.push_back({});
        return wrapped;
    }

    std::vector<MdInlineRun> cur_runs;
    int cur_w = 0;

    auto push_line = [&]() {
        while (!cur_runs.empty() &&
               !cur_runs.back().text.empty() && cur_runs.back().text.back() == ' ') {
            cur_runs.back().text.pop_back();
            if (cur_runs.back().text.empty()) cur_runs.pop_back();
        }
        wrapped.push_back(std::move(cur_runs));
        cur_runs.clear();
        cur_w = 0;
    };

    for (size_t i = 0; i < atoms.size(); ++i) {
        const auto &a = atoms[i];
        if (a.is_space && cur_w == 0) {
            continue;
        }
        const bool continuing_code = !cur_runs.empty() && cur_runs.back().code && a.code;
        const int chrome_extra = (a.code && !a.has_pill_chrome && !continuing_code) ? kInlineCodeChromePx : 0;
        const int eff_atom_w = a.width_px + chrome_extra;

        if (cur_w > 0 && cur_w + eff_atom_w > avail_w) {
            push_line();
            if (a.is_space) continue;
        }

        const bool cont_after = !cur_runs.empty() && cur_runs.back().code && a.code;
        const int add_chrome = (a.code && !a.has_pill_chrome && !cont_after) ? kInlineCodeChromePx : 0;
        if (a.width_px + add_chrome <= avail_w) {
            AppendAtomToLineRuns(&cur_runs, a);
            cur_w += a.width_px + add_chrome;
        } else {
            const note4_font_role_t role = a.code ? NOTE4_FONT_UI_MONO : base_role;
            const bool eff_bold = a.code ? false : a.bold;
            size_t p = 0;
            while (p < a.utf8.size()) {
                size_t consumed = 0;
                const uint32_t cp = note4_utf8_next(a.utf8.data() + p, a.utf8.size() - p, &consumed);
                if (consumed == 0) break;
                const int cw = note4_font_role_codepoint_width(role, cp, eff_bold);
                const bool in_code_pill = !cur_runs.empty() && cur_runs.back().code && a.code;
                const int extra = (a.code && !in_code_pill) ? kInlineCodeChromePx : 0;
                if (cur_w > 0 && cur_w + cw + extra > avail_w) {
                    push_line();
                }
                const bool in_pill_now = !cur_runs.empty() && cur_runs.back().code && a.code;
                const int final_extra = (a.code && !in_pill_now) ? kInlineCodeChromePx : 0;
                StyledAtom ch_atom{a.utf8.substr(p, consumed), cw, eff_bold, a.code, false, false, false};
                AppendAtomToLineRuns(&cur_runs, ch_atom);
                cur_w += cw + final_extra;
                p += consumed;
            }
        }
    }
    if (!cur_runs.empty() || wrapped.empty()) {
        push_line();
    }
    return wrapped;
}

bool IsTablePipeLine(const std::string &trimmed)
{
    if (trimmed.size() < 3) return false;
    if (trimmed.find('|') == std::string::npos) return false;
    if (trimmed.front() == '|') return true;
    const size_t first = trimmed.find('|');
    return trimmed.find('|', first + 1) != std::string::npos;
}

bool IsTableSeparatorRow(const std::vector<std::string> &cells)
{
    if (cells.empty()) return false;
    for (const auto &c : cells) {
        bool has_dash = false;
        for (char ch : c) {
            if (ch == '-') has_dash = true;
            else if (ch != ':' && ch != ' ') return false;
        }
        if (!has_dash) return false;
    }
    return true;
}

std::vector<std::string> SplitTableCells(const std::string &trimmed)
{
    std::vector<std::string> cells;
    size_t start = 0;
    size_t end = trimmed.size();
    if (start < end && trimmed[start] == '|') ++start;
    if (end > start && trimmed[end - 1] == '|') --end;

    size_t cur = start;
    while (cur <= end) {
        const size_t pipe = trimmed.find('|', cur);
        const size_t stop = (pipe == std::string::npos || pipe > end) ? end : pipe;
        std::string cell = trimmed.substr(cur, stop - cur);
        size_t l = 0;
        while (l < cell.size() && cell[l] == ' ') ++l;
        size_t r = cell.size();
        while (r > l && cell[r - 1] == ' ') --r;
        cells.push_back(cell.substr(l, r - l));
        if (stop == end && (pipe == std::string::npos || pipe >= end)) break;
        cur = stop + 1;
    }
    return cells;
}

bool IsHorizontalRuleLine(const std::string &trimmed)
{
    if (trimmed.size() < 3) return false;
    const char c0 = trimmed[0];
    if (c0 != '-' && c0 != '*' && c0 != '_') return false;
    size_t count = 0;
    for (char ch : trimmed) {
        if (ch == c0) ++count;
        else if (ch != ' ') return false;
    }
    return count >= 3;
}

void DrawStyledRuns(note4_canvas_t *c,
                    const std::vector<MdInlineRun> &runs,
                    note4_font_role_t base_role,
                    int x,
                    int y,
                    bool inverted = false,
                    int *out_drawn_w = nullptr)
{
    int cur_x = x;
    for (size_t idx = 0; idx < runs.size(); ++idx) {
        const auto &r = runs[idx];
        if (r.text.empty()) continue;
        if (r.code) {
            const int tw = note4_font_role_text_n_width(NOTE4_FONT_UI_MONO, r.text.data(), r.text.size(), false);
            const int pill_w = tw + 6;
            note4_canvas_round_rect(c, cur_x + 1, y + 1, pill_w, 17, 3, !inverted);
            (void)note4_canvas_draw_role_text_n(
                c, cur_x + 4, y, r.text.data(), r.text.size(), NOTE4_FONT_UI_MONO, false, inverted);
            cur_x += tw + kInlineCodeChromePx;
        } else {
            uint32_t boundary_next_cp = 0;
            if (idx + 1 < runs.size() && !runs[idx + 1].code && !runs[idx + 1].text.empty()) {
                size_t dummy = 0;
                boundary_next_cp = note4_utf8_next(
                    runs[idx + 1].text.data(), runs[idx + 1].text.size(), &dummy);
            }
            const size_t len = r.text.size();
            size_t pos = 0;
            while (pos < len) {
                size_t consumed = 0;
                const uint32_t cp = note4_utf8_next(r.text.data() + pos, len - pos, &consumed);
                if (consumed == 0) break;
                uint32_t next_cp = 0;
                if (pos + consumed < len) {
                    size_t dummy = 0;
                    next_cp = note4_utf8_next(r.text.data() + pos + consumed, len - (pos + consumed), &dummy);
                } else {
                    next_cp = boundary_next_cp;
                }
                cur_x += note4_canvas_draw_role_codepoint_kern(
                    c, cur_x, y, cp, next_cp, base_role, 1, r.bold, inverted);
                pos += consumed;
            }
        }
    }
    if (out_drawn_w) {
        *out_drawn_w = cur_x - x;
    }
}

}  // namespace

void LayoutRichMarkdown(const char *utf8,
                        size_t len,
                        int max_width_px,
                        int max_height_px,
                        MdDocumentLayout *out)
{
    if (!out) return;
    out->lines.clear();
    out->pages.clear();
    if (max_width_px < 60) max_width_px = 60;
    if (max_height_px < 40) max_height_px = 40;
    out->layout_width_px = max_width_px;
    out->layout_height_px = max_height_px;

    const std::string norm = NormalizeMarkdownPreservingSyntax(utf8, len, false);
    if (norm.empty()) {
        out->pages.push_back({0, 0});
        return;
    }

    std::vector<std::string> raw_lines;
    size_t pos = 0;
    while (pos <= norm.size()) {
        const size_t eol = norm.find('\n', pos);
        if (eol == std::string::npos) {
            raw_lines.push_back(norm.substr(pos));
            break;
        }
        raw_lines.push_back(norm.substr(pos, eol - pos));
        pos = eol + 1;
    }

    auto emit_spacer_if_needed = [&](int px) {
        if (out->lines.empty()) return;
        if (out->lines.back().kind == MdLineKind::kSpacer) {
            out->lines.back().height_px = std::max(out->lines.back().height_px, px);
            return;
        }
        MdVisualLine sp;
        sp.kind = MdLineKind::kSpacer;
        sp.height_px = px;
        out->lines.push_back(std::move(sp));
    };

    bool in_fence = false;
    std::vector<std::string> fence_lines;
    int running_checkbox_idx = 0;

    auto flush_fence = [&]() {
        if (fence_lines.empty()) return;
        emit_spacer_if_needed(4);
        const int inner_w = std::max(32, max_width_px - 16);
        std::vector<std::string> wrapped_code;
        for (const auto &cl : fence_lines) {
            if (cl.empty()) {
                wrapped_code.push_back("");
                continue;
            }
            size_t p = 0;
            std::string seg;
            int w = 0;
            while (p < cl.size()) {
                size_t consumed = 0;
                const uint32_t cp = note4_utf8_next(cl.data() + p, cl.size() - p, &consumed);
                if (consumed == 0) break;
                const int cw = note4_font_role_codepoint_width(NOTE4_FONT_UI_MONO, cp, false);
                if (w > 0 && w + cw > inner_w) {
                    wrapped_code.push_back(seg);
                    seg = "  ";
                    w = note4_font_role_text_width(NOTE4_FONT_UI_MONO, "  ", false);
                }
                seg.append(cl, p, consumed);
                w += cw;
                p += consumed;
            }
            wrapped_code.push_back(seg);
        }
        for (size_t k = 0; k < wrapped_code.size(); ++k) {
            MdVisualLine vl;
            vl.kind = MdLineKind::kCode;
            vl.font_role = NOTE4_FONT_UI_MONO;
            vl.first_of_item = (k == 0);
            vl.last_of_block = (k + 1 == wrapped_code.size());
            vl.height_px = (vl.first_of_item ? 3 : 0) + 18 + (vl.last_of_block ? 3 : 0);
            vl.runs.push_back({wrapped_code[k], false, false});
            out->lines.push_back(std::move(vl));
        }
        emit_spacer_if_needed(4);
        fence_lines.clear();
    };

    for (size_t idx = 0; idx < raw_lines.size(); ++idx) {
        const std::string &raw = raw_lines[idx];
        size_t indent = 0;
        while (indent < raw.size() && raw[indent] == ' ') ++indent;
        const std::string trimmed = raw.substr(indent);

        if (trimmed.size() >= 3 &&
            trimmed[0] == '`' && trimmed[1] == '`' && trimmed[2] == '`') {
            if (in_fence) {
                flush_fence();
                in_fence = false;
            } else {
                in_fence = true;
                fence_lines.clear();
            }
            continue;
        }
        if (in_fence) {
            fence_lines.push_back(raw);
            continue;
        }

        if (trimmed.empty()) {
            emit_spacer_if_needed(6);
            continue;
        }

        /* Markdown pipe table */
        if (IsTablePipeLine(trimmed) && idx + 1 < raw_lines.size()) {
            size_t next_ind = 0;
            while (next_ind < raw_lines[idx + 1].size() && raw_lines[idx + 1][next_ind] == ' ') ++next_ind;
            const std::string next_trim = raw_lines[idx + 1].substr(next_ind);
            if (IsTablePipeLine(next_trim)) {
                std::vector<std::vector<std::string>> table_rows;
                bool has_header = false;
                size_t scan = idx;
                while (scan < raw_lines.size()) {
                    size_t si = 0;
                    while (si < raw_lines[scan].size() && raw_lines[scan][si] == ' ') ++si;
                    const std::string st = raw_lines[scan].substr(si);
                    if (!IsTablePipeLine(st)) break;
                    auto cells = SplitTableCells(st);
                    if (scan == idx + 1 && IsTableSeparatorRow(cells)) {
                        has_header = true;
                    } else {
                        table_rows.push_back(std::move(cells));
                    }
                    ++scan;
                }

                size_t num_cols = 0;
                for (const auto &r : table_rows) num_cols = std::max(num_cols, r.size());
                if (num_cols >= 2 && num_cols <= 6 && !table_rows.empty()) {
                    emit_spacer_if_needed(4);
                    std::vector<int> natural_w(num_cols, 30);
                    for (size_t r = 0; r < table_rows.size(); ++r) {
                        const bool hdr = (has_header && r == 0);
                        for (size_t c = 0; c < table_rows[r].size(); ++c) {
                            auto runs = ParseInlineRuns(table_rows[r][c], hdr);
                            int rw = 0;
                            for (const auto &rn : runs) rw += MeasureRunWidth(rn, NOTE4_FONT_UI_SMALL);
                            natural_w[c] = std::max(natural_w[c], std::min(rw + 12, max_width_px));
                        }
                    }
                    int sum_nat = 0;
                    for (int w : natural_w) sum_nat += w;
                    const int min_col_w = std::max(34, (max_width_px - 2) / static_cast<int>(num_cols * 3));
                    std::vector<int> col_w(num_cols, min_col_w);
                    int used_w = 0;
                    for (size_t c = 0; c < num_cols; ++c) {
                        col_w[c] = std::max(min_col_w, (natural_w[c] * max_width_px) / std::max(1, sum_nat));
                        used_w += col_w[c];
                    }
                    col_w.back() = std::max(min_col_w, col_w.back() + (max_width_px - used_w));
                    int total_tw = 0;
                    for (int w : col_w) total_tw += w;
                    if (total_tw > max_width_px) {
                        for (size_t c = 0; c < num_cols && total_tw > max_width_px; ++c) {
                            const int trim = std::min(col_w[c] - 24, total_tw - max_width_px);
                            if (trim > 0) { col_w[c] -= trim; total_tw -= trim; }
                        }
                    }

                    std::vector<int> col_x(num_cols, 0);
                    int acc_x = 0;
                    for (size_t c = 0; c < num_cols; ++c) {
                        col_x[c] = acc_x;
                        acc_x += col_w[c];
                    }

                    for (size_t r = 0; r < table_rows.size(); ++r) {
                        const bool hdr = (has_header && r == 0);
                        std::vector<std::vector<std::vector<MdInlineRun>>> wrapped_cols(num_cols);
                        size_t max_sublines = 1;
                        for (size_t c = 0; c < num_cols; ++c) {
                            const std::string cell_txt = (c < table_rows[r].size()) ? table_rows[r][c] : "";
                            auto runs = ParseInlineRuns(cell_txt, hdr);
                            wrapped_cols[c] = WrapStyledRuns(runs, std::max(18, col_w[c] - 10), NOTE4_FONT_UI_SMALL);
                            max_sublines = std::max(max_sublines, wrapped_cols[c].size());
                        }
                        for (size_t sl = 0; sl < max_sublines; ++sl) {
                            MdVisualLine vl;
                            vl.kind = MdLineKind::kTableRow;
                            vl.font_role = NOTE4_FONT_UI_SMALL;
                            vl.table_header = hdr;
                            vl.table_top_border = (r == 0 && sl == 0);
                            vl.table_bottom_border = (sl + 1 == max_sublines);
                            vl.first_of_item = (sl == 0);
                            vl.last_of_block = (sl + 1 == max_sublines);
                            vl.height_px = 19 + (vl.table_top_border ? 2 : 0) +
                                           (vl.table_bottom_border ? (hdr ? 3 : 2) : 0);
                            for (size_t c = 0; c < num_cols; ++c) {
                                MdTableCellLine cl;
                                cl.col_x = col_x[c];
                                cl.col_w = col_w[c];
                                if (sl < wrapped_cols[c].size()) {
                                    cl.runs = std::move(wrapped_cols[c][sl]);
                                }
                                vl.cells.push_back(std::move(cl));
                            }
                            out->lines.push_back(std::move(vl));
                        }
                    }
                    emit_spacer_if_needed(4);
                    idx = scan - 1;
                    continue;
                }
            }
        }

        if (IsHorizontalRuleLine(trimmed)) {
            MdVisualLine vl;
            vl.kind = MdLineKind::kHrule;
            vl.height_px = 11;
            out->lines.push_back(std::move(vl));
            continue;
        }

        /* Headings: # H1 (Montserrat 20), ## H2 / ### H3 (Bold Montserrat 16) */
        size_t hashes = 0;
        while (hashes < trimmed.size() && hashes < 6 && trimmed[hashes] == '#') ++hashes;
        if (hashes > 0 && hashes < trimmed.size() && trimmed[hashes] == ' ') {
            std::string htxt = trimmed.substr(hashes + 1);
            while (!htxt.empty() && (htxt.back() == '#' || htxt.back() == ' ')) {
                htxt.pop_back();
            }
            emit_spacer_if_needed(hashes == 1 ? 6 : 5);
            const MdLineKind hkind = (hashes == 1) ? MdLineKind::kHeading1
                                   : (hashes == 2) ? MdLineKind::kHeading2
                                                   : MdLineKind::kHeading3;
            const note4_font_role_t hrole = (hkind == MdLineKind::kHeading1)
                                                ? NOTE4_FONT_UI_TITLE
                                                : NOTE4_FONT_UI_BODY;
            const int h_indent = (hkind == MdLineKind::kHeading3) ? 10 : 0;
            auto runs = ParseInlineRuns(htxt, true);
            auto wlines = WrapStyledRuns(runs, max_width_px - h_indent, hrole);
            for (size_t k = 0; k < wlines.size(); ++k) {
                MdVisualLine vl;
                vl.kind = hkind;
                vl.font_role = hrole;
                vl.indent_px = h_indent;
                vl.first_of_item = (k == 0);
                vl.last_of_block = (k + 1 == wlines.size());
                if (hkind == MdLineKind::kHeading1) {
                    vl.height_px = vl.last_of_block ? 27 : 23;
                } else if (hkind == MdLineKind::kHeading2) {
                    vl.height_px = vl.last_of_block ? 23 : 20;
                } else {
                    vl.height_px = 21;
                }
                vl.runs = std::move(wlines[k]);
                out->lines.push_back(std::move(vl));
            }
            emit_spacer_if_needed(3);
            continue;
        }

        /* Blockquote `> ...` */
        if (trimmed[0] == '>' && (trimmed.size() == 1 || trimmed[1] == ' ')) {
            const std::string qtxt = (trimmed.size() > 2) ? trimmed.substr(2) : "";
            auto runs = ParseInlineRuns(qtxt, false);
            const int q_indent = 12;
            auto wlines = WrapStyledRuns(runs, max_width_px - q_indent, NOTE4_FONT_UI_BODY);
            for (size_t k = 0; k < wlines.size(); ++k) {
                MdVisualLine vl;
                vl.kind = MdLineKind::kQuote;
                vl.font_role = NOTE4_FONT_UI_BODY;
                vl.indent_px = q_indent;
                vl.first_of_item = (k == 0);
                vl.last_of_block = (k + 1 == wlines.size());
                vl.height_px = 20;
                vl.runs = std::move(wlines[k]);
                out->lines.push_back(std::move(vl));
            }
            continue;
        }

        /* Task Checkbox `- [ ]` / `- [x]` or Unordered Bullet `- ` */
        if (trimmed.size() >= 2 &&
            (trimmed[0] == '-' || trimmed[0] == '*' || trimmed[0] == '+') &&
            trimmed[1] == ' ') {
            const uint8_t level = static_cast<uint8_t>(std::min<size_t>(3, indent / 2));
            const std::string body = trimmed.substr(2);
            if (body.size() >= 4 && body[0] == '[' &&
                (body[1] == ' ' || body[1] == 'x' || body[1] == 'X') &&
                body[2] == ']' && body[3] == ' ') {
                const bool is_checked = (body[1] == 'x' || body[1] == 'X');
                const int cb_idx = running_checkbox_idx++;
                const int cb_indent = 19 + level * 12;
                auto runs = ParseInlineRuns(body.substr(4), false);
                auto wlines = WrapStyledRuns(runs, max_width_px - cb_indent, NOTE4_FONT_UI_BODY);
                for (size_t k = 0; k < wlines.size(); ++k) {
                    MdVisualLine vl;
                    vl.kind = MdLineKind::kCheckbox;
                    vl.font_role = NOTE4_FONT_UI_BODY;
                    vl.nest_level = level;
                    vl.checked = is_checked;
                    vl.checkbox_index = cb_idx;
                    vl.indent_px = cb_indent;
                    vl.first_of_item = (k == 0);
                    vl.last_of_block = (k + 1 == wlines.size());
                    vl.height_px = 21;
                    vl.runs = std::move(wlines[k]);
                    out->lines.push_back(std::move(vl));
                }
            } else {
                const int bul_indent = 14 + level * 12;
                auto runs = ParseInlineRuns(body, false);
                auto wlines = WrapStyledRuns(runs, max_width_px - bul_indent, NOTE4_FONT_UI_BODY);
                for (size_t k = 0; k < wlines.size(); ++k) {
                    MdVisualLine vl;
                    vl.kind = MdLineKind::kBullet;
                    vl.font_role = NOTE4_FONT_UI_BODY;
                    vl.nest_level = level;
                    vl.indent_px = bul_indent;
                    vl.first_of_item = (k == 0);
                    vl.last_of_block = (k + 1 == wlines.size());
                    vl.height_px = 20;
                    vl.runs = std::move(wlines[k]);
                    out->lines.push_back(std::move(vl));
                }
            }
            continue;
        }

        /* Numbered list `1. ...` */
        size_t digits = 0;
        while (digits < trimmed.size() && digits < 4 &&
               trimmed[digits] >= '0' && trimmed[digits] <= '9') {
            ++digits;
        }
        if (digits > 0 && digits + 1 < trimmed.size() &&
            (trimmed[digits] == '.' || trimmed[digits] == ')') &&
            trimmed[digits + 1] == ' ') {
            const uint8_t level = static_cast<uint8_t>(std::min<size_t>(2, indent / 2));
            const std::string marker = trimmed.substr(0, digits + 1);
            const int marker_w = note4_font_role_text_n_width(
                NOTE4_FONT_UI_BODY, marker.data(), marker.size(), true);
            const int num_indent = level * 10 + std::max(19, marker_w + 6);
            auto runs = ParseInlineRuns(trimmed.substr(digits + 2), false);
            auto wlines = WrapStyledRuns(runs, max_width_px - num_indent, NOTE4_FONT_UI_BODY);
            for (size_t k = 0; k < wlines.size(); ++k) {
                MdVisualLine vl;
                vl.kind = MdLineKind::kNumbered;
                vl.font_role = NOTE4_FONT_UI_BODY;
                vl.nest_level = level;
                vl.indent_px = num_indent;
                vl.first_of_item = (k == 0);
                vl.last_of_block = (k + 1 == wlines.size());
                if (k == 0) vl.marker = marker;
                vl.height_px = 20;
                vl.runs = std::move(wlines[k]);
                out->lines.push_back(std::move(vl));
            }
            continue;
        }

        /* Regular Paragraph */
        auto runs = ParseInlineRuns(trimmed, false);
        auto wlines = WrapStyledRuns(runs, max_width_px, NOTE4_FONT_UI_BODY);
        for (size_t k = 0; k < wlines.size(); ++k) {
            MdVisualLine vl;
            vl.kind = MdLineKind::kParagraph;
            vl.font_role = NOTE4_FONT_UI_BODY;
            vl.first_of_item = (k == 0);
            vl.last_of_block = (k + 1 == wlines.size());
            vl.height_px = 20;
            vl.runs = std::move(wlines[k]);
            out->lines.push_back(std::move(vl));
        }
    }

    if (in_fence) {
        flush_fence();
    }
    while (!out->lines.empty() && out->lines.back().kind == MdLineKind::kSpacer) {
        out->lines.pop_back();
    }

    size_t i = 0;
    const size_t total = out->lines.size();
    while (i < total) {
        while (i < total && out->lines[i].kind == MdLineKind::kSpacer) {
            ++i;
        }
        if (i >= total) break;

        const size_t page_start = i;
        int used_h = 0;
        while (i < total) {
            const int lh = out->lines[i].height_px;
            if (used_h > 0 && used_h + lh > max_height_px) {
                break;
            }
            used_h += lh;
            ++i;
            if (used_h >= max_height_px) break;
        }

        if (i < total && i > page_start + 1) {
            size_t tail = i;
            while (tail > page_start && out->lines[tail - 1].kind == MdLineKind::kSpacer) {
                --tail;
            }
            if (tail > page_start) {
                const MdLineKind tk = out->lines[tail - 1].kind;
                if (tk == MdLineKind::kHeading1 ||
                    tk == MdLineKind::kHeading2 ||
                    tk == MdLineKind::kHeading3) {
                    size_t h_first = tail - 1;
                    while (h_first > page_start && out->lines[h_first - 1].kind == tk) {
                        --h_first;
                    }
                    if (h_first > page_start) {
                        i = h_first;
                    }
                }
            }
        }

        out->pages.push_back({page_start, i - page_start});
    }

    if (out->pages.empty()) {
        out->pages.push_back({0, 0});
    }
}

void RenderRichMarkdownPage(note4_canvas_t *c,
                            const MdDocumentLayout &doc,
                            size_t page_idx,
                            int x0,
                            int y0,
                            int max_width_px,
                            int focused_checkbox_idx)
{
    if (!c || doc.pages.empty()) return;
    if (page_idx >= doc.pages.size()) page_idx = doc.pages.size() - 1;
    const MdPageSlice slice = doc.pages[page_idx];
    int y = y0;

    for (size_t k = 0; k < slice.line_count; ++k) {
        const MdVisualLine &vl = doc.lines[slice.first_line + k];
        switch (vl.kind) {
            case MdLineKind::kSpacer:
                break;

            case MdLineKind::kHrule:
                note4_canvas_dotted_hline(c, x0, y + vl.height_px / 2, max_width_px, 2);
                break;

            case MdLineKind::kHeading1: {
                DrawStyledRuns(c, vl.runs, vl.font_role, x0 + vl.indent_px, y);
                if (vl.last_of_block) {
                    note4_canvas_fill_rect(c, x0, y + 23, max_width_px, 2, true);
                }
                break;
            }

            case MdLineKind::kHeading2: {
                int drawn_w = 0;
                DrawStyledRuns(c, vl.runs, vl.font_role, x0 + vl.indent_px, y, false, &drawn_w);
                if (vl.last_of_block) {
                    const int ul_w = std::min(max_width_px, std::max(56, drawn_w + 8));
                    note4_canvas_hline(c, x0, y + 19, ul_w, true);
                }
                break;
            }

            case MdLineKind::kHeading3: {
                if (vl.first_of_item) {
                    note4_canvas_fill_round_rect(c, x0 + 1, y + 6, 5, 5, 2, true);
                }
                DrawStyledRuns(c, vl.runs, vl.font_role, x0 + vl.indent_px, y);
                break;
            }

            case MdLineKind::kParagraph:
                DrawStyledRuns(c, vl.runs, vl.font_role, x0 + vl.indent_px, y);
                break;

            case MdLineKind::kBullet: {
                if (vl.first_of_item) {
                    const int bx = x0 + vl.nest_level * 12 + 3;
                    const int by = y + 7;
                    if (vl.nest_level == 0) {
                        note4_canvas_fill_round_rect(c, bx, by, 5, 5, 2, true);
                    } else {
                        note4_canvas_rect(c, bx, by, 5, 5, true);
                    }
                }
                DrawStyledRuns(c, vl.runs, vl.font_role, x0 + vl.indent_px, y);
                break;
            }

            case MdLineKind::kCheckbox: {
                const bool focused = (focused_checkbox_idx >= 0 &&
                                      vl.checkbox_index == focused_checkbox_idx);
                if (focused) {
                    note4_canvas_round_rect(c, x0 - 3, y - 1, max_width_px + 6, vl.height_px + 1, 4, true);
                }
                if (vl.first_of_item) {
                    const int bx = x0 + vl.nest_level * 12 + 1;
                    const int by = y + 3;
                    note4_canvas_round_rect(c, bx, by, 12, 12, 3, true);
                    if (vl.checked) {
                        note4_canvas_fill_round_rect(c, bx, by, 12, 12, 3, true);
                        note4_canvas_line(c, bx + 2, by + 6, bx + 5, by + 9, false);
                        note4_canvas_line(c, bx + 5, by + 9, bx + 9, by + 3, false);
                        note4_canvas_line(c, bx + 2, by + 7, bx + 5, by + 10, false);
                        note4_canvas_line(c, bx + 5, by + 10, bx + 9, by + 4, false);
                    }
                }
                DrawStyledRuns(c, vl.runs, vl.font_role, x0 + vl.indent_px, y);
                break;
            }

            case MdLineKind::kNumbered: {
                if (vl.first_of_item && !vl.marker.empty()) {
                    const int mx = x0 + vl.nest_level * 10;
                    (void)note4_canvas_draw_role_text_n(
                        c, mx, y, vl.marker.data(), vl.marker.size(), vl.font_role, true, false);
                }
                DrawStyledRuns(c, vl.runs, vl.font_role, x0 + vl.indent_px, y);
                break;
            }

            case MdLineKind::kQuote: {
                note4_canvas_fill_round_rect(c, x0 + 1, y, 3, vl.height_px, 1, true);
                DrawStyledRuns(c, vl.runs, vl.font_role, x0 + vl.indent_px, y);
                break;
            }

            case MdLineKind::kCode: {
                const bool page_first = (k == 0);
                const bool page_last = (k + 1 == slice.line_count);
                const bool draw_top = vl.first_of_item || page_first;
                const bool draw_bot = vl.last_of_block || page_last;
                if (draw_top) {
                    note4_canvas_hline(c, x0 + 2, y, max_width_px - 4, true);
                }
                if (draw_bot) {
                    note4_canvas_hline(c, x0 + 2, y + vl.height_px - 1, max_width_px - 4, true);
                }
                note4_canvas_fill_rect(c, x0, y + (draw_top ? 1 : 0),
                                       2, vl.height_px - (draw_top ? 1 : 0) - (draw_bot ? 1 : 0), true);
                note4_canvas_vline(c, x0 + max_width_px - 1, y + (draw_top ? 1 : 0),
                                   vl.height_px - (draw_top ? 1 : 0) - (draw_bot ? 1 : 0), true);
                const int ty = y + (vl.first_of_item ? 3 : 0);
                DrawStyledRuns(c, vl.runs, NOTE4_FONT_UI_MONO, x0 + 7, ty);
                break;
            }

            case MdLineKind::kTableRow: {
                if (!vl.cells.empty()) {
                    const int table_w = vl.cells.back().col_x + vl.cells.back().col_w;
                    const bool page_first = (k == 0);
                    if (vl.table_top_border || page_first) {
                        note4_canvas_hline(c, x0, y, table_w, true);
                    }
                    const int ty = y + (vl.table_top_border ? 2 : 0) + 1;
                    for (const auto &cell : vl.cells) {
                        note4_canvas_vline(c, x0 + cell.col_x, y, vl.height_px, true);
                        DrawStyledRuns(c, cell.runs, vl.font_role, x0 + cell.col_x + 5, ty);
                    }
                    note4_canvas_vline(c, x0 + table_w - 1, y, vl.height_px, true);
                    if (vl.table_bottom_border || (k + 1 == slice.line_count)) {
                        if (vl.table_header && vl.table_bottom_border) {
                            note4_canvas_fill_rect(c, x0, y + vl.height_px - 2, table_w, 2, true);
                        } else {
                            note4_canvas_hline(c, x0, y + vl.height_px - 1, table_w, true);
                        }
                    }
                }
                break;
            }
        }
        y += vl.height_px;
    }
}

}  // namespace note4
