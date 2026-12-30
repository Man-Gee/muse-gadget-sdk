/*
 * Streaming ZIP / EPUB (+ Plain TXT/MD) Parser & On-the-Fly Streaming EPUB Compactor
 */
#include "note4_epub.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>

#include "note4_text_layout.h"

#ifdef NOTE4_HOST_TEST
#include <zlib.h>
static void *note4_psram_alloc(size_t sz) { return std::malloc(sz); }
static void note4_psram_free(void *p) { std::free(p); }
#else
#include "esp_heap_caps.h"
#include "esp_log.h"
#if defined(__has_include)
#if __has_include("miniz.h")
#include "miniz.h"
#elif __has_include("rom/miniz.h")
#include "rom/miniz.h"
#elif __has_include("esp32s3/rom/miniz.h")
#include "esp32s3/rom/miniz.h"
#else
#include "miniz.h"
#endif
#else
#include "miniz.h"
#endif
static void *note4_psram_alloc(size_t sz)
{
    void *p = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : heap_caps_malloc(sz, MALLOC_CAP_8BIT);
}
static void note4_psram_free(void *p) { heap_caps_free(p); }
#endif

namespace note4 {
namespace {

constexpr size_t kMaxSingleEntryBytes = 6 * 1024 * 1024; /* 6 MB chapter safety cap in 8 MB PSRAM */
constexpr size_t kMaxCentralDirEntries = 8192;
constexpr size_t kMaxCentralDirBytes = 4 * 1024 * 1024;

uint16_t ReadLe16(const uint8_t *p)
{
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t ReadLe32(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

void WriteLe16(uint8_t *p, uint16_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xFFU);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFU);
}

void WriteLe32(uint8_t *p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xFFU);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFU);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFU);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFU);
}

uint32_t Fnv1aHashUpdate(uint32_t h, const void *data, size_t len)
{
    const uint8_t *bytes = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < len; ++i) {
        h ^= bytes[i];
        h *= 16777619U;
    }
    return h;
}

std::string ToLowerAscii(const std::string &s)
{
    std::string out = s;
    for (char &ch : out) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    return out;
}

bool EndsWithIgnoreCase(const std::string &s, const char *suffix)
{
    const size_t slen = std::strlen(suffix);
    if (s.size() < slen) return false;
    for (size_t i = 0; i < slen; ++i) {
        char a = s[s.size() - slen + i];
        char b = suffix[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

std::string BasenameStem(const std::string &path)
{
    size_t slash = path.find_last_of("/\\");
    std::string base = (slash == std::string::npos) ? path : path.substr(slash + 1);
    size_t dot = base.find_last_of('.');
    if (dot != std::string::npos && dot > 0) {
        base.resize(dot);
    }
    return base;
}

int HexVal(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

std::string UrlDecodePath(const std::string &in)
{
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '#' || in[i] == '?') {
            /* Strip fragment/query from OPF hrefs like chapter1.xhtml#top */
            break;
        }
        if (in[i] == '%' && i + 2 < in.size()) {
            const int hi = HexVal(in[i + 1]);
            const int lo = HexVal(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(in[i]);
    }
    return out;
}

/* Resolve relative OPF href against OPF base directory and normalize `..` / `.` */
std::string ResolveZipPath(const std::string &base_dir, const std::string &href_raw)
{
    const std::string href = UrlDecodePath(href_raw);
    std::string combined;
    if (!href.empty() && href[0] == '/') {
        combined = href.substr(1);
    } else if (base_dir.empty()) {
        combined = href;
    } else {
        combined = base_dir + "/" + href;
    }

    std::vector<std::string> parts;
    size_t start = 0;
    while (start <= combined.size()) {
        size_t slash = combined.find('/', start);
        std::string seg = (slash == std::string::npos)
                              ? combined.substr(start)
                              : combined.substr(start, slash - start);
        if (!seg.empty() && seg != ".") {
            if (seg == "..") {
                if (!parts.empty()) parts.pop_back();
            } else {
                parts.push_back(seg);
            }
        }
        if (slash == std::string::npos) break;
        start = slash + 1;
    }

    std::string norm;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) norm.push_back('/');
        norm += parts[i];
    }
    return norm;
}

void AppendUtf8Codepoint(std::string *out, uint32_t cp)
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

void DecodeHtmlEntity(const char *ent, size_t len, std::string *out_utf8)
{
    if (len == 0) return;
    if (ent[0] == '#') {
        uint32_t cp = 0;
        if (len > 2 && (ent[1] == 'x' || ent[1] == 'X')) {
            for (size_t i = 2; i < len; ++i) {
                int hv = HexVal(ent[i]);
                if (hv < 0) break;
                cp = (cp << 4) | static_cast<uint32_t>(hv);
            }
        } else {
            for (size_t i = 1; i < len; ++i) {
                if (ent[i] < '0' || ent[i] > '9') break;
                cp = cp * 10U + static_cast<uint32_t>(ent[i] - '0');
            }
        }
        if (cp > 0) {
            AppendUtf8Codepoint(out_utf8, cp);
            return;
        }
    }

    struct NamedEnt { const char *name; uint32_t cp; };
    static const NamedEnt kTable[] = {
        { "amp",    '&'    },
        { "lt",     '<'    },
        { "gt",     '>'    },
        { "quot",   '"'    },
        { "apos",   '\''   },
        { "nbsp",   0x00A0 },
        { "mdash",  0x2014 },
        { "ndash",  0x2013 },
        { "hellip", 0x2026 },
        { "ldquo",  0x201C },
        { "rdquo",  0x201D },
        { "lsquo",  0x2018 },
        { "rsquo",  0x2019 },
        { "laquo",  0x00AB },
        { "raquo",  0x00BB },
        { "bull",   0x2022 },
        { "middot", 0x00B7 },
        { "copy",   0x00A9 },
        { "reg",    0x00AE },
        { "trade",  0x2122 },
        { "deg",    0x00B0 },
        { "shy",    0x00AD },
        { "euro",   0x20AC },
        { "pound",  0x00A3 },
        { "yen",    0x00A5 },
        { "auml",   0x00E4 },
        { "ouml",   0x00F6 },
        { "uuml",   0x00FC },
        { "Auml",   0x00C4 },
        { "Ouml",   0x00D6 },
        { "Uuml",   0x00DC },
        { "szlig",  0x00DF },
        { "eacute", 0x00E9 },
        { "egrave", 0x00E8 },
    };
    for (const auto &item : kTable) {
        if (std::strlen(item.name) == len && std::memcmp(ent, item.name, len) == 0) {
            AppendUtf8Codepoint(out_utf8, item.cp);
            return;
        }
    }
    out_utf8->push_back('&');
    out_utf8->append(ent, len);
    out_utf8->push_back(';');
}

bool ExtractXmlAttr(const char *tag, size_t tag_len,
                    const char *attr_name, std::string *out_val)
{
    const size_t alen = std::strlen(attr_name);
    size_t i = 0;
    while (i + alen + 2 < tag_len) {
        const bool boundary = (i == 0) || std::isspace(static_cast<unsigned char>(tag[i - 1])) ||
                              tag[i - 1] == ':';
        if (boundary && strncasecmp(tag + i, attr_name, alen) == 0) {
            size_t p = i + alen;
            while (p < tag_len && std::isspace(static_cast<unsigned char>(tag[p]))) ++p;
            if (p < tag_len && tag[p] == '=') {
                ++p;
                while (p < tag_len && std::isspace(static_cast<unsigned char>(tag[p]))) ++p;
                if (p < tag_len && (tag[p] == '"' || tag[p] == '\'')) {
                    const char quote = tag[p++];
                    const size_t val_start = p;
                    while (p < tag_len && tag[p] != quote) ++p;
                    if (p < tag_len) {
                        out_val->assign(tag + val_start, p - val_start);
                        return true;
                    }
                }
            }
        }
        ++i;
    }
    return false;
}

/* Extract inner text of `<dc:title>...</dc:title>` preserving full UTF-8 CJK */
std::string ExtractXmlTagText(const char *xml, size_t xml_len, const char *local_name)
{
    const std::string needle_lc = ToLowerAscii(local_name);
    size_t pos = 0;
    while (pos < xml_len) {
        const void *lt_ptr = std::memchr(xml + pos, '<', xml_len - pos);
        if (!lt_ptr) break;
        const size_t lt = static_cast<size_t>(static_cast<const char *>(lt_ptr) - xml);
        const void *gt_ptr = std::memchr(xml + lt, '>', xml_len - lt);
        if (!gt_ptr) break;
        const size_t gt = static_cast<size_t>(static_cast<const char *>(gt_ptr) - xml);

        size_t name_start = lt + 1;
        if (name_start < gt && (xml[name_start] == '/' || xml[name_start] == '!' || xml[name_start] == '?')) {
            pos = gt + 1;
            continue;
        }
        size_t name_end = name_start;
        while (name_end < gt && !std::isspace(static_cast<unsigned char>(xml[name_end])) &&
               xml[name_end] != '/') {
            if (xml[name_end] == ':') {
                name_start = name_end + 1;
            }
            ++name_end;
        }
        std::string tname = ToLowerAscii(std::string(xml + name_start, name_end - name_start));
        if (tname == needle_lc && (gt == 0 || xml[gt - 1] != '/')) {
            size_t close_pos = gt + 1;
            while (close_pos < xml_len) {
                const void *clt_ptr = std::memchr(xml + close_pos, '<', xml_len - close_pos);
                if (!clt_ptr) break;
                const size_t clt = static_cast<size_t>(static_cast<const char *>(clt_ptr) - xml);
                if (clt + 2 < xml_len && xml[clt + 1] == '/') {
                    std::string raw(xml + gt + 1, clt - (gt + 1));
                    return HtmlToDisplayText(raw.data(), raw.size(), false, nullptr);
                }
                close_pos = clt + 1;
            }
        }
        pos = gt + 1;
    }
    return std::string();
}

bool InflateRawDeflateStream(std::FILE *fp,
                             size_t comp_size,
                             uint8_t *out_buf,
                             size_t uncomp_size)
{
    uint8_t in_chunk[4096];
#ifdef NOTE4_HOST_TEST
    z_stream strm;
    std::memset(&strm, 0, sizeof(strm));
    if (inflateInit2(&strm, -MAX_WBITS) != Z_OK) {
        return false;
    }
    strm.next_out = out_buf;
    strm.avail_out = static_cast<uInt>(uncomp_size);

    size_t remaining = comp_size;
    int ret = Z_OK;
    while (remaining > 0) {
        const size_t to_read = std::min(remaining, sizeof(in_chunk));
        if (std::fread(in_chunk, 1, to_read, fp) != to_read) {
            inflateEnd(&strm);
            return false;
        }
        remaining -= to_read;
        strm.next_in = in_chunk;
        strm.avail_in = static_cast<uInt>(to_read);
        ret = inflate(&strm, remaining == 0 ? Z_FINISH : Z_NO_FLUSH);
        if (ret == Z_STREAM_END) {
            break;
        }
        if (ret != Z_OK && ret != Z_BUF_ERROR) {
            inflateEnd(&strm);
            return false;
        }
    }
    const bool ok = (strm.total_out == uncomp_size);
    inflateEnd(&strm);
    return ok;
#else
    tinfl_decompressor *decomp =
        static_cast<tinfl_decompressor *>(note4_psram_alloc(sizeof(tinfl_decompressor)));
    if (!decomp) {
        return false;
    }
    tinfl_init(decomp);

    size_t comp_rem = comp_size;
    size_t out_pos = 0;
    size_t avail_in = 0;
    size_t in_ofs = 0;
    bool ok = false;

    for (;;) {
        if (avail_in == 0 && comp_rem > 0) {
            const size_t rd = std::min(comp_rem, sizeof(in_chunk));
            if (std::fread(in_chunk, 1, rd, fp) != rd) {
                break;
            }
            comp_rem -= rd;
            avail_in = rd;
            in_ofs = 0;
        }

        size_t in_bytes = avail_in;
        size_t out_bytes = uncomp_size - out_pos;
        uint32_t flags = TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF;
        if (comp_rem > 0) {
            flags |= TINFL_FLAG_HAS_MORE_INPUT;
        }

        const tinfl_status status = tinfl_decompress(
            decomp,
            in_chunk + in_ofs,
            &in_bytes,
            out_buf,
            out_buf + out_pos,
            &out_bytes,
            flags);

        in_ofs += in_bytes;
        avail_in -= in_bytes;
        out_pos += out_bytes;

        if (status == TINFL_STATUS_DONE) {
            ok = (out_pos == uncomp_size);
            break;
        }
        if (status < 0) {
            break;
        }
        if (status == TINFL_STATUS_NEEDS_MORE_INPUT && comp_rem == 0 && avail_in == 0) {
            ok = (out_pos == uncomp_size);
            break;
        }
    }

    note4_psram_free(decomp);
    return ok;
#endif
}

}  // namespace

bool ShouldKeepEpubZipEntry(const std::string &entry_path, uint32_t comp_size)
{
    if (entry_path.empty() || entry_path.back() == '/') return false;
    if (entry_path == "mimetype") return true;

    static const char *const kStripExts[] = {
        ".ttf", ".otf", ".ttc", ".woff", ".woff2", ".eot",
        ".jpg", ".jpeg", ".png", ".gif", ".webp", ".bmp",
        ".tif", ".tiff", ".ico", ".svg", ".avif", ".heic",
        ".mp3", ".m4a", ".aac", ".ogg", ".wav", ".flac",
        ".mp4", ".m4v", ".webm", ".mov", ".avi", ".pdf",
        ".swf", ".DS_Store"
    };
    for (const char *ext : kStripExts) {
        if (EndsWithIgnoreCase(entry_path, ext)) {
            return false;
        }
    }
    if (EndsWithIgnoreCase(entry_path, ".css") || EndsWithIgnoreCase(entry_path, ".js")) {
        /* Strip bulky CSS/JS frameworks; Note4 renders text directly with its own typography */
        return comp_size > 0 && comp_size <= 8192;
    }
    static const char *const kKeepExts[] = {
        ".xml", ".opf", ".ncx", ".xhtml", ".html", ".htm", ".txt", ".md"
    };
    for (const char *ext : kKeepExts) {
        if (EndsWithIgnoreCase(entry_path, ext)) {
            return true;
        }
    }
    /* Unknown ancillary binary files larger than 32 KB are dropped safely */
    return comp_size <= 32768;
}

EpubStreamCompactor::EpubStreamCompactor(std::FILE *out_fp, size_t max_output_bytes)
    : out_fp_(out_fp), max_output_bytes_(max_output_bytes)
{
}

bool EpubStreamCompactor::Fail(const char *msg)
{
    state_ = State::kFailed;
    error_ = msg ? msg : "EPUB upload stream error";
    return false;
}

bool EpubStreamCompactor::WriteOut(const void *p, size_t n)
{
    if (n == 0) return true;
    if (!out_fp_) return Fail("Output file closed");
    if (max_output_bytes_ > 0 && bytes_written_ + n > max_output_bytes_) {
        return Fail("Book text exceeds available LittleFS storage");
    }
    if (std::fwrite(p, 1, n, out_fp_) != n) {
        return Fail("LittleFS write failed (storage full)");
    }
    bytes_written_ += n;
    return true;
}

bool EpubStreamCompactor::Feed(const uint8_t *data, size_t len)
{
    if (state_ == State::kFailed) return false;
    if (!data || len == 0) return true;
    bytes_received_ += len;

    if (state_ == State::kRawPassthrough) {
        return WriteOut(data, len);
    }
    if (state_ == State::kZipDrainCentralDir) {
        return true;
    }

    size_t in_pos = 0;
    while (in_pos < len || !stash_.empty()) {
        if (state_ == State::kZipCopyKnownData) {
            if (!stash_.empty()) {
                const size_t n = static_cast<size_t>(
                    std::min<uint64_t>(stash_.size(), cur_data_remaining_));
                if (!WriteOut(stash_.data(), n)) return false;
                stash_.erase(stash_.begin(), stash_.begin() + static_cast<std::ptrdiff_t>(n));
                cur_data_remaining_ -= n;
            }
            if (cur_data_remaining_ > 0 && in_pos < len) {
                const size_t n = static_cast<size_t>(
                    std::min<uint64_t>(len - in_pos, cur_data_remaining_));
                if (!WriteOut(data + in_pos, n)) return false;
                in_pos += n;
                cur_data_remaining_ -= n;
            }
            if (cur_data_remaining_ == 0) {
                state_ = State::kZipReadHeader;
                continue;
            }
            break;
        }

        if (state_ == State::kZipSkipKnownData) {
            if (!stash_.empty()) {
                const size_t n = static_cast<size_t>(
                    std::min<uint64_t>(stash_.size(), cur_data_remaining_));
                stash_.erase(stash_.begin(), stash_.begin() + static_cast<std::ptrdiff_t>(n));
                cur_data_remaining_ -= n;
            }
            if (cur_data_remaining_ > 0 && in_pos < len) {
                const size_t n = static_cast<size_t>(
                    std::min<uint64_t>(len - in_pos, cur_data_remaining_));
                in_pos += n;
                cur_data_remaining_ -= n;
            }
            if (cur_data_remaining_ == 0) {
                state_ = State::kZipReadHeader;
                continue;
            }
            break;
        }

        /* Top up stash from incoming chunk for header / descriptor parsing */
        if (in_pos < len) {
            const size_t want = (state_ == State::kZipScanDataDescriptor)
                                    ? std::min<size_t>(len - in_pos, 4096)
                                    : std::min<size_t>(len - in_pos, 2048);
            stash_.insert(stash_.end(), data + in_pos, data + in_pos + want);
            in_pos += want;
        }

        if (state_ == State::kProbeMagic) {
            if (stash_.size() < 4) {
                if (in_pos < len) continue;
                break;
            }
            if (ReadLe32(stash_.data()) == 0x04034B50U) {
                is_zip_ = true;
                state_ = State::kZipReadHeader;
                continue;
            } else {
                is_zip_ = false;
                state_ = State::kRawPassthrough;
                if (!WriteOut(stash_.data(), stash_.size())) return false;
                stash_.clear();
                if (in_pos < len) {
                    if (!WriteOut(data + in_pos, len - in_pos)) return false;
                    in_pos = len;
                }
                break;
            }
        }

        if (state_ == State::kZipReadHeader) {
            if (stash_.size() < 4) {
                if (in_pos < len) continue;
                break;
            }
            const uint32_t sig = ReadLe32(stash_.data());
            if (sig == 0x08074B50U) {
                /* Optional 16-byte Data Descriptor after a known-size bit-3 entry */
                if (stash_.size() < 16) {
                    if (in_pos < len) continue;
                    break;
                }
                stash_.erase(stash_.begin(), stash_.begin() + 16);
                continue;
            }
            if (sig == 0x02014B50U || sig == 0x06054B50U || sig == 0x06064B50U) {
                /* Reached original Central Directory / EOCD: drain remainder and rebuild clean CD in Finish() */
                stash_.clear();
                state_ = State::kZipDrainCentralDir;
                in_pos = len;
                break;
            }
            if (sig != 0x04034B50U) {
                /* Check if a 12-byte signatureless Data Descriptor preceded next PK\x03\x04 or PK\x01\x02 */
                if ((cur_flags_ & 0x0008U) != 0) {
                    if (stash_.size() < 16) {
                        if (in_pos < len) continue;
                        break;
                    }
                    const uint32_t after12 = ReadLe32(stash_.data() + 12);
                    if (after12 == 0x04034B50U || after12 == 0x02014B50U) {
                        stash_.erase(stash_.begin(), stash_.begin() + 12);
                        cur_flags_ = 0;
                        continue;
                    }
                }
                return Fail("Malformed ZIP local header in EPUB stream");
            }
            if (stash_.size() < 30) {
                if (in_pos < len) continue;
                break;
            }
            std::memcpy(cur_lhdr_, stash_.data(), 30);
            stash_.erase(stash_.begin(), stash_.begin() + 30);

            cur_flags_ = ReadLe16(cur_lhdr_ + 6);
            cur_method_ = ReadLe16(cur_lhdr_ + 8);
            cur_crc32_ = ReadLe32(cur_lhdr_ + 14);
            cur_comp_size_ = ReadLe32(cur_lhdr_ + 18);
            cur_uncomp_size_ = ReadLe32(cur_lhdr_ + 22);
            cur_name_len_ = ReadLe16(cur_lhdr_ + 26);
            cur_extra_len_ = ReadLe16(cur_lhdr_ + 28);
            if (cur_name_len_ == 0 || cur_name_len_ > 1024 || cur_extra_len_ > 4096) {
                return Fail("Invalid ZIP entry filename/extra length");
            }
            state_ = State::kZipReadNameExtra;
            continue;
        }

        if (state_ == State::kZipReadNameExtra) {
            const size_t need = static_cast<size_t>(cur_name_len_) + cur_extra_len_;
            if (stash_.size() < need) {
                if (in_pos < len) continue;
                break;
            }
            std::string ename(reinterpret_cast<const char *>(stash_.data()), cur_name_len_);
            cur_keep_ = ShouldKeepEpubZipEntry(ename, cur_comp_size_);
            const bool unknown_dd_len = ((cur_flags_ & 0x0008U) != 0 && cur_comp_size_ == 0 &&
                                         !ename.empty() && ename.back() != '/');

            if (cur_keep_) {
                if (kept_.size() >= kMaxCentralDirEntries) {
                    return Fail("EPUB exceeds 8192 text entries");
                }
                cur_out_hdr_offset_ = static_cast<uint32_t>(bytes_written_);
                /* Clear bit 3 in output Local Header; if unknown_dd_len, we patch sizes once descriptor arrives */
                uint8_t out_hdr[30];
                std::memcpy(out_hdr, cur_lhdr_, 30);
                WriteLe16(out_hdr + 6, static_cast<uint16_t>(cur_flags_ & ~0x0008U));
                if (!WriteOut(out_hdr, 30) || !WriteOut(stash_.data(), need)) {
                    return false;
                }
                KeptCdRecord rec{};
                rec.name = ename;
                rec.version_needed = ReadLe16(cur_lhdr_ + 4);
                rec.flags = static_cast<uint16_t>(cur_flags_ & ~0x0008U);
                rec.method = cur_method_;
                rec.mod_time = ReadLe16(cur_lhdr_ + 10);
                rec.mod_date = ReadLe16(cur_lhdr_ + 12);
                rec.crc32 = cur_crc32_;
                rec.comp_size = cur_comp_size_;
                rec.uncomp_size = cur_uncomp_size_;
                rec.local_hdr_offset = cur_out_hdr_offset_;
                kept_.push_back(std::move(rec));
            } else if (!ename.empty() && ename.back() != '/') {
                ++stripped_count_;
            }
            stash_.erase(stash_.begin(), stash_.begin() + static_cast<std::ptrdiff_t>(need));

            if (unknown_dd_len) {
                cur_dd_streamed_ = 0;
                state_ = State::kZipScanDataDescriptor;
            } else {
                cur_data_remaining_ = cur_comp_size_;
                state_ = cur_keep_ ? State::kZipCopyKnownData : State::kZipSkipKnownData;
            }
            continue;
        }

        if (state_ == State::kZipScanDataDescriptor) {
            /* Match [PK\x07\x08(4) + crc(4) + comp(4) + uncomp(4)] + [PK\x03\x04 | PK\x01\x02]
             * OR [crc(4) + comp(4) + uncomp(4)] + [PK\x03\x04 | PK\x01\x02] where comp == total streamed */
            bool matched = false;
            size_t match_pos = 0;
            size_t desc_len = 0;
            uint32_t dd_crc = 0, dd_comp = 0, dd_uncomp = 0;

            for (size_t i = 0; i + 16 <= stash_.size(); ++i) {
                const uint64_t cand_len = cur_dd_streamed_ + i;
                if (i + 20 <= stash_.size() && ReadLe32(&stash_[i]) == 0x08074B50U) {
                    const uint32_t next_sig = ReadLe32(&stash_[i + 16]);
                    const uint32_t csz = ReadLe32(&stash_[i + 8]);
                    if ((next_sig == 0x04034B50U || next_sig == 0x02014B50U) &&
                        static_cast<uint64_t>(csz) == cand_len) {
                        matched = true;
                        match_pos = i;
                        desc_len = 16;
                        dd_crc = ReadLe32(&stash_[i + 4]);
                        dd_comp = csz;
                        dd_uncomp = ReadLe32(&stash_[i + 12]);
                        break;
                    }
                }
                const uint32_t next_sig12 = ReadLe32(&stash_[i + 12]);
                const uint32_t csz12 = ReadLe32(&stash_[i + 4]);
                if ((next_sig12 == 0x04034B50U || next_sig12 == 0x02014B50U) &&
                    static_cast<uint64_t>(csz12) == cand_len) {
                    matched = true;
                    match_pos = i;
                    desc_len = 12;
                    dd_crc = ReadLe32(&stash_[i]);
                    dd_comp = csz12;
                    dd_uncomp = ReadLe32(&stash_[i + 8]);
                    break;
                }
            }

            if (matched) {
                if (cur_keep_ && match_pos > 0) {
                    if (!WriteOut(stash_.data(), match_pos)) return false;
                }
                stash_.erase(stash_.begin(),
                             stash_.begin() + static_cast<std::ptrdiff_t>(match_pos + desc_len));
                if (cur_keep_ && !kept_.empty()) {
                    auto &rec = kept_.back();
                    rec.crc32 = dd_crc;
                    rec.comp_size = dd_comp;
                    rec.uncomp_size = dd_uncomp;
                    /* Patch 12-byte CRC/comp/uncomp block at local_hdr_offset + 14 */
                    const long end_pos = std::ftell(out_fp_);
                    if (end_pos >= 0 &&
                        std::fseek(out_fp_, static_cast<long>(rec.local_hdr_offset + 14), SEEK_SET) == 0) {
                        uint8_t patch[12];
                        WriteLe32(patch, dd_crc);
                        WriteLe32(patch + 4, dd_comp);
                        WriteLe32(patch + 8, dd_uncomp);
                        (void)std::fwrite(patch, 1, sizeof(patch), out_fp_);
                        (void)std::fseek(out_fp_, end_pos, SEEK_SET);
                    }
                }
                cur_flags_ = 0;
                state_ = State::kZipReadHeader;
                continue;
            }

            /* Flush safe prefix leaving 24-byte lookahead overlap for boundary descriptors */
            if (stash_.size() > 24) {
                const size_t safe_n = stash_.size() - 24;
                if (cur_keep_) {
                    if (!WriteOut(stash_.data(), safe_n)) return false;
                }
                cur_dd_streamed_ += safe_n;
                stash_.erase(stash_.begin(), stash_.begin() + static_cast<std::ptrdiff_t>(safe_n));
            }
            if (in_pos < len) continue;
            break;
        }
    }
    return true;
}

bool EpubStreamCompactor::Finish()
{
    if (state_ == State::kFailed) return false;
    if (state_ == State::kProbeMagic) {
        if (stash_.empty()) return Fail("Empty book upload");
        return WriteOut(stash_.data(), stash_.size());
    }
    if (!is_zip_) {
        return true;
    }
    if (state_ != State::kZipDrainCentralDir && state_ != State::kZipReadHeader) {
        return Fail("Truncated EPUB archive upload");
    }
    if (kept_.empty()) {
        return Fail("EPUB contains no readable XHTML/XML text chapters");
    }

    const uint32_t cd_offset = static_cast<uint32_t>(bytes_written_);
    for (const auto &r : kept_) {
        uint8_t cdh[46];
        std::memset(cdh, 0, sizeof(cdh));
        WriteLe32(cdh + 0, 0x02014B50U);
        WriteLe16(cdh + 4, 20);
        WriteLe16(cdh + 6, r.version_needed ? r.version_needed : 20);
        WriteLe16(cdh + 8, r.flags);
        WriteLe16(cdh + 10, r.method);
        WriteLe16(cdh + 12, r.mod_time);
        WriteLe16(cdh + 14, r.mod_date);
        WriteLe32(cdh + 16, r.crc32);
        WriteLe32(cdh + 20, r.comp_size);
        WriteLe32(cdh + 24, r.uncomp_size);
        WriteLe16(cdh + 28, static_cast<uint16_t>(r.name.size()));
        WriteLe16(cdh + 30, 0);
        WriteLe16(cdh + 32, 0);
        WriteLe16(cdh + 34, 0);
        WriteLe16(cdh + 36, 0);
        WriteLe32(cdh + 38, 0);
        WriteLe32(cdh + 42, r.local_hdr_offset);
        if (!WriteOut(cdh, sizeof(cdh)) || !WriteOut(r.name.data(), r.name.size())) {
            return false;
        }
    }
    const uint32_t cd_size = static_cast<uint32_t>(bytes_written_) - cd_offset;
    uint8_t eocd[22];
    std::memset(eocd, 0, sizeof(eocd));
    WriteLe32(eocd + 0, 0x06054B50U);
    WriteLe16(eocd + 8, static_cast<uint16_t>(kept_.size()));
    WriteLe16(eocd + 10, static_cast<uint16_t>(kept_.size()));
    WriteLe32(eocd + 12, cd_size);
    WriteLe32(eocd + 16, cd_offset);
    WriteLe16(eocd + 20, 0);
    return WriteOut(eocd, sizeof(eocd));
}

std::string HtmlToDisplayText(const char *html,
                              size_t html_len,
                              bool transliterate_utf8,
                              std::string *out_detected_heading)
{
    if (out_detected_heading) {
        out_detected_heading->clear();
    }
    if (!html || html_len == 0) {
        return std::string();
    }

    std::string utf8_accum;
    utf8_accum.reserve(html_len / 2 + 64);

    bool in_skip_block = false;
    std::string skip_close_tag;
    bool capture_heading = false;
    std::string heading_utf8;
    bool last_was_space = true;

    auto emit_newline = [&](int count) {
        while (!utf8_accum.empty() && utf8_accum.back() == ' ') {
            utf8_accum.pop_back();
        }
        int trailing_nl = 0;
        for (size_t k = utf8_accum.size(); k > 0 && utf8_accum[k - 1] == '\n'; --k) {
            trailing_nl++;
        }
        while (trailing_nl < count && !utf8_accum.empty()) {
            utf8_accum.push_back('\n');
            trailing_nl++;
        }
        last_was_space = true;
    };

    size_t i = 0;
    while (i < html_len) {
        if (html[i] == '<') {
            if (i + 3 < html_len && html[i + 1] == '!' &&
                html[i + 2] == '-' && html[i + 3] == '-') {
                size_t end_c = i + 4;
                while (end_c + 2 < html_len &&
                       !(html[end_c] == '-' && html[end_c + 1] == '-' && html[end_c + 2] == '>')) {
                    ++end_c;
                }
                i = (end_c + 2 < html_len) ? (end_c + 3) : html_len;
                continue;
            }
            if (i + 8 < html_len && std::memcmp(html + i, "<![CDATA[", 9) == 0) {
                size_t end_cd = i + 9;
                while (end_cd + 2 < html_len && std::memcmp(html + end_cd, "]]>", 3) != 0) {
                    if (!in_skip_block) utf8_accum.push_back(html[end_cd]);
                    ++end_cd;
                }
                i = (end_cd + 2 < html_len) ? (end_cd + 3) : html_len;
                continue;
            }

            const void *gt_ptr = std::memchr(html + i, '>', html_len - i);
            if (!gt_ptr) break;
            const size_t gt = static_cast<size_t>(static_cast<const char *>(gt_ptr) - html);

            bool is_closing = false;
            bool is_self_closing = (gt > i + 1 && html[gt - 1] == '/');
            size_t tstart = i + 1;
            while (tstart < gt && std::isspace(static_cast<unsigned char>(html[tstart]))) ++tstart;
            if (tstart < gt && html[tstart] == '/') {
                is_closing = true;
                ++tstart;
            }
            size_t tend = tstart;
            while (tend < gt && !std::isspace(static_cast<unsigned char>(html[tend])) &&
                   html[tend] != '/') {
                if (html[tend] == ':') {
                    tstart = tend + 1;
                }
                ++tend;
            }
            const std::string tag = ToLowerAscii(std::string(html + tstart, tend - tstart));

            if (in_skip_block) {
                if (is_closing && tag == skip_close_tag) {
                    in_skip_block = false;
                    skip_close_tag.clear();
                }
                i = gt + 1;
                continue;
            }

            if (!is_closing && !is_self_closing &&
                (tag == "head" || tag == "style" || tag == "script" || tag == "svg")) {
                in_skip_block = true;
                skip_close_tag = tag;
                i = gt + 1;
                continue;
            }

            if (tag == "br") {
                emit_newline(1);
            } else if (tag == "hr") {
                emit_newline(2);
                utf8_accum.append("* * *");
                emit_newline(2);
            } else if (tag == "li" && !is_closing) {
                emit_newline(1);
                utf8_accum.append("* ");
                last_was_space = true;
            } else if (tag == "p" || tag == "div" || tag == "section" ||
                       tag == "article" || tag == "blockquote" || tag == "tr" ||
                       tag == "li" || tag == "h1" || tag == "h2" || tag == "h3" ||
                       tag == "h4" || tag == "h5" || tag == "h6") {
                emit_newline((tag == "tr" || tag == "li") ? 1 : 2);
                if ((tag == "h1" || tag == "h2" || tag == "h3") && out_detected_heading) {
                    if (!is_closing && out_detected_heading->empty()) {
                        capture_heading = true;
                        heading_utf8.clear();
                    } else if (is_closing && capture_heading) {
                        capture_heading = false;
                        *out_detected_heading = NormalizeUtf8ToDisplayAscii(
                            heading_utf8.data(), heading_utf8.size(), transliterate_utf8);
                    }
                }
            } else if (tag == "td" || tag == "th") {
                if (is_closing && !last_was_space) {
                    utf8_accum.push_back(' ');
                    last_was_space = true;
                }
            }

            i = gt + 1;
            continue;
        }

        if (in_skip_block) {
            ++i;
            continue;
        }

        if (html[i] == '&') {
            size_t semi = i + 1;
            while (semi < html_len && (semi - i) <= 12 && html[semi] != ';' &&
                   !std::isspace(static_cast<unsigned char>(html[semi])) && html[semi] != '<') {
                ++semi;
            }
            if (semi < html_len && html[semi] == ';' && semi > i + 1) {
                std::string decoded;
                DecodeHtmlEntity(html + i + 1, semi - (i + 1), &decoded);
                utf8_accum.append(decoded);
                if (capture_heading && heading_utf8.size() < 96) {
                    heading_utf8.append(decoded);
                }
                last_was_space = false;
                i = semi + 1;
                continue;
            }
        }

        const unsigned char uch = static_cast<unsigned char>(html[i]);
        if (uch == ' ' || uch == '\t' || uch == '\r' || uch == '\n') {
            if (!last_was_space) {
                utf8_accum.push_back(' ');
                if (capture_heading && heading_utf8.size() < 96) {
                    heading_utf8.push_back(' ');
                }
                last_was_space = true;
            }
        } else {
            utf8_accum.push_back(html[i]);
            if (capture_heading && heading_utf8.size() < 96) {
                heading_utf8.push_back(html[i]);
            }
            last_was_space = false;
        }
        ++i;
    }

    std::string clean = NormalizeUtf8ToDisplayAscii(
        utf8_accum.data(), utf8_accum.size(), transliterate_utf8);
    while (!clean.empty() && (clean.front() == '\n' || clean.front() == ' ')) {
        clean.erase(clean.begin());
    }
    while (!clean.empty() && (clean.back() == '\n' || clean.back() == ' ')) {
        clean.pop_back();
    }
    return clean;
}

EpubBook::~EpubBook()
{
    Close();
}

void EpubBook::Close()
{
    is_open_ = false;
    is_plain_text_ = false;
    file_path_.clear();
    title_.clear();
    file_size_ = 0;
    book_hash_ = 0;
    zip_entries_.clear();
    chapters_.clear();
    cached_chapter_index_ = static_cast<size_t>(-1);
    cached_chapter_text_.clear();
    cached_chapter_text_.shrink_to_fit();
}

const char *EpubBook::FormatName() const
{
    if (!is_open_) return "unknown";
    if (!is_plain_text_) return "epub";
    if (EndsWithIgnoreCase(file_path_, ".md") || EndsWithIgnoreCase(file_path_, ".markdown")) {
        return "markdown";
    }
    return "text";
}

const EpubBook::ZipEntry *EpubBook::FindEntryCaseInsensitive(const std::string &path) const
{
    for (const auto &e : zip_entries_) {
        if (e.name == path) return &e;
    }
    const std::string target_lc = ToLowerAscii(path);
    for (const auto &e : zip_entries_) {
        if (ToLowerAscii(e.name) == target_lc) return &e;
    }
    return nullptr;
}

bool EpubBook::ExtractZipEntry(const ZipEntry &entry,
                               uint8_t **out_buf,
                               size_t *out_len,
                               std::string *out_error) const
{
    *out_buf = nullptr;
    *out_len = 0;
    if (entry.uncomp_size > kMaxSingleEntryBytes) {
        if (out_error) *out_error = "Chapter exceeds 6 MB PSRAM limit";
        return false;
    }

    std::FILE *fp = std::fopen(file_path_.c_str(), "rb");
    if (!fp) {
        if (out_error) *out_error = "Cannot reopen book file";
        return false;
    }

    if (std::fseek(fp, static_cast<long>(entry.local_hdr_offset), SEEK_SET) != 0) {
        std::fclose(fp);
        if (out_error) *out_error = "Invalid ZIP local header offset";
        return false;
    }

    uint8_t lhdr[30];
    if (std::fread(lhdr, 1, sizeof(lhdr), fp) != sizeof(lhdr) ||
        ReadLe32(lhdr) != 0x04034B50U) {
        std::fclose(fp);
        if (out_error) *out_error = "Corrupt ZIP local header";
        return false;
    }

    const uint16_t fname_len = ReadLe16(lhdr + 26);
    const uint16_t extra_len = ReadLe16(lhdr + 28);
    if (std::fseek(fp, static_cast<long>(fname_len + extra_len), SEEK_CUR) != 0) {
        std::fclose(fp);
        if (out_error) *out_error = "ZIP data seek error";
        return false;
    }

    uint8_t *buf = static_cast<uint8_t *>(note4_psram_alloc(entry.uncomp_size + 1));
    if (!buf) {
        std::fclose(fp);
        if (out_error) *out_error = "Out of PSRAM loading chapter";
        return false;
    }

    bool ok = false;
    if (entry.uncomp_size == 0) {
        ok = true;
    } else if (entry.method == 0) {
        ok = (std::fread(buf, 1, entry.uncomp_size, fp) == entry.uncomp_size);
    } else if (entry.method == 8) {
        ok = InflateRawDeflateStream(fp, entry.comp_size, buf, entry.uncomp_size);
    } else {
        if (out_error) *out_error = "Unsupported ZIP compression method";
    }

    std::fclose(fp);
    if (!ok) {
        note4_psram_free(buf);
        if (out_error && out_error->empty()) *out_error = "DEFLATE decompression failed";
        return false;
    }

    buf[entry.uncomp_size] = '\0';
    *out_buf = buf;
    *out_len = entry.uncomp_size;
    return true;
}

bool EpubBook::Open(const char *file_path, std::string *out_error)
{
    Close();
    if (out_error) out_error->clear();
    if (!file_path || file_path[0] == '\0') {
        if (out_error) *out_error = "Empty book path";
        return false;
    }

    std::FILE *fp = std::fopen(file_path, "rb");
    if (!fp) {
        if (out_error) *out_error = "Book file not found";
        return false;
    }

    if (std::fseek(fp, 0, SEEK_END) != 0) {
        std::fclose(fp);
        if (out_error) *out_error = "Cannot stat book file";
        return false;
    }
    const long fsz = std::ftell(fp);
    if (fsz <= 0) {
        std::fclose(fp);
        if (out_error) *out_error = "Book file is empty";
        return false;
    }

    uint8_t magic[4] = {0};
    std::fseek(fp, 0, SEEK_SET);
    (void)std::fread(magic, 1, sizeof(magic), fp);
    std::fclose(fp);

    file_path_ = file_path;
    file_size_ = static_cast<size_t>(fsz);
    title_ = BasenameStem(file_path_);

    const bool is_zip = (magic[0] == 'P' && magic[1] == 'K' &&
                         magic[2] == 0x03 && magic[3] == 0x04);
    const bool opened = is_zip ? OpenZipEpub(out_error) : OpenPlainText(out_error);
    if (!opened) {
        Close();
        return false;
    }

    uint32_t h = 2166136261U;
    h = Fnv1aHashUpdate(h, title_.data(), title_.size());
    h = Fnv1aHashUpdate(h, &file_size_, sizeof(file_size_));
    const uint32_t ch_cnt = static_cast<uint32_t>(chapters_.size());
    h = Fnv1aHashUpdate(h, &ch_cnt, sizeof(ch_cnt));
    book_hash_ = h;
    is_open_ = true;
    return true;
}

bool EpubBook::OpenPlainText(std::string *out_error)
{
    is_plain_text_ = true;

    /* Split plain TXT/MD of any size into ~24 KB streamed sections on line/UTF-8 boundaries. */
    constexpr size_t kChunkTarget = 24 * 1024;
    std::FILE *fp = std::fopen(file_path_.c_str(), "rb");
    if (!fp) {
        if (out_error) *out_error = "Cannot open text file";
        return false;
    }

    /* Extract first Markdown `# Heading` as book title if present */
    {
        char head_buf[256] = {0};
        const size_t hgot = std::fread(head_buf, 1, sizeof(head_buf) - 1, fp);
        size_t p = 0;
        while (p < hgot && (head_buf[p] == ' ' || head_buf[p] == '\n' || head_buf[p] == '\r' ||
                            static_cast<unsigned char>(head_buf[p]) == 0xEF ||
                            static_cast<unsigned char>(head_buf[p]) == 0xBB ||
                            static_cast<unsigned char>(head_buf[p]) == 0xBF)) {
            ++p;
        }
        if (p + 2 < hgot && head_buf[p] == '#' && head_buf[p + 1] == ' ') {
            p += 2;
            size_t e = p;
            while (e < hgot && head_buf[e] != '\n' && head_buf[e] != '\r') ++e;
            if (e > p) {
                title_.assign(head_buf + p, std::min<size_t>(e - p, 80));
            }
        }
    }

    size_t offset = 0;
    int sec_num = 1;
    while (offset < file_size_) {
        size_t len = std::min(kChunkTarget, file_size_ - offset);
        if (offset + len < file_size_) {
            uint8_t tail[1024];
            std::fseek(fp, static_cast<long>(offset + len), SEEK_SET);
            const size_t got = std::fread(tail, 1, sizeof(tail), fp);
            bool found_nl = false;
            for (size_t k = 0; k < got; ++k) {
                ++len;
                if (tail[k] == '\n') {
                    found_nl = true;
                    break;
                }
            }
            if (!found_nl && got > 0) {
                /* Avoid splitting a multi-byte UTF-8 CJK codepoint across section boundaries */
                while (len > kChunkTarget &&
                       (tail[len - kChunkTarget - 1] & 0xC0U) == 0x80U) {
                    --len;
                }
            }
        }
        EpubChapterInfo info;
        char label[32];
        std::snprintf(label, sizeof(label), "Section %d", sec_num++);
        info.zip_path = label;
        info.display_title = label;
        info.txt_start = offset;
        info.txt_len = len;
        chapters_.push_back(info);
        offset += len;
    }
    std::fclose(fp);
    return !chapters_.empty();
}

bool EpubBook::OpenZipEpub(std::string *out_error)
{
    std::FILE *fp = std::fopen(file_path_.c_str(), "rb");
    if (!fp) {
        if (out_error) *out_error = "Cannot open EPUB archive";
        return false;
    }

    const size_t search_len = std::min<size_t>(file_size_, 65557);
    const size_t search_ofs = file_size_ - search_len;
    uint8_t *tail = static_cast<uint8_t *>(note4_psram_alloc(search_len));
    if (!tail) {
        std::fclose(fp);
        if (out_error) *out_error = "Out of memory reading EOCD";
        return false;
    }
    if (std::fseek(fp, static_cast<long>(search_ofs), SEEK_SET) != 0 ||
        std::fread(tail, 1, search_len, fp) != search_len) {
        note4_psram_free(tail);
        std::fclose(fp);
        if (out_error) *out_error = "Cannot read ZIP directory";
        return false;
    }

    long eocd_idx = -1;
    for (long k = static_cast<long>(search_len) - 22; k >= 0; --k) {
        if (ReadLe32(&tail[static_cast<size_t>(k)]) == 0x06054B50U) {
            eocd_idx = k;
            break;
        }
    }
    if (eocd_idx < 0) {
        note4_psram_free(tail);
        std::fclose(fp);
        if (out_error) *out_error = "Not a valid ZIP/EPUB (missing EOCD)";
        return false;
    }

    const uint8_t *eocd = &tail[static_cast<size_t>(eocd_idx)];
    const uint16_t total_entries = ReadLe16(eocd + 10);
    const uint32_t cd_size = ReadLe32(eocd + 12);
    const uint32_t cd_offset = ReadLe32(eocd + 16);
    note4_psram_free(tail);

    if (cd_offset >= file_size_ || cd_size == 0 || cd_size > kMaxCentralDirBytes) {
        std::fclose(fp);
        if (out_error) *out_error = "Corrupt ZIP central directory";
        return false;
    }

    /* Stream Central Directory entries directly from FILE* without allocating huge internal buffers */
    if (std::fseek(fp, static_cast<long>(cd_offset), SEEK_SET) != 0) {
        std::fclose(fp);
        if (out_error) *out_error = "Failed seeking central directory";
        return false;
    }

    const size_t cap = std::min<size_t>(total_entries, kMaxCentralDirEntries);
    size_t consumed_cd = 0;
    for (size_t idx = 0; idx < cap && consumed_cd + 46 <= cd_size; ++idx) {
        uint8_t cdh[46];
        if (std::fread(cdh, 1, sizeof(cdh), fp) != sizeof(cdh) ||
            ReadLe32(cdh) != 0x02014B50U) {
            break;
        }
        const uint16_t method = ReadLe16(cdh + 10);
        const uint32_t comp_sz = ReadLe32(cdh + 20);
        const uint32_t uncomp_sz = ReadLe32(cdh + 24);
        const uint16_t name_len = ReadLe16(cdh + 28);
        const uint16_t extra_len = ReadLe16(cdh + 30);
        const uint16_t comment_len = ReadLe16(cdh + 32);
        const uint32_t local_ofs = ReadLe32(cdh + 42);

        if (name_len == 0 || name_len > 1024 ||
            consumed_cd + 46 + name_len + extra_len + comment_len > cd_size) {
            break;
        }
        std::string ename(name_len, '\0');
        if (std::fread(&ename[0], 1, name_len, fp) != name_len) break;
        if (extra_len + comment_len > 0) {
            if (std::fseek(fp, static_cast<long>(extra_len + comment_len), SEEK_CUR) != 0) break;
        }
        consumed_cd += 46 + static_cast<size_t>(name_len) + extra_len + comment_len;

        /* Only index text/metadata entries in RAM so books with thousands of images stay tiny */
        if (ShouldKeepEpubZipEntry(ename, comp_sz)) {
            ZipEntry ze;
            ze.name = std::move(ename);
            ze.method = method;
            ze.comp_size = comp_sz;
            ze.uncomp_size = uncomp_sz;
            ze.local_hdr_offset = local_ofs;
            zip_entries_.push_back(std::move(ze));
        }
    }
    std::fclose(fp);

    /* Step 1: Parse META-INF/container.xml to locate the root OPF file. */
    std::string opf_path;
    const ZipEntry *container_entry = FindEntryCaseInsensitive("META-INF/container.xml");
    if (container_entry) {
        uint8_t *cbuf = nullptr;
        size_t clen = 0;
        if (ExtractZipEntry(*container_entry, &cbuf, &clen, nullptr)) {
            const char *xml = reinterpret_cast<const char *>(cbuf);
            size_t p = 0;
            while (p < clen) {
                const void *lt_p = std::memchr(xml + p, '<', clen - p);
                if (!lt_p) break;
                const size_t lt = static_cast<size_t>(static_cast<const char *>(lt_p) - xml);
                const void *gt_p = std::memchr(xml + lt, '>', clen - lt);
                if (!gt_p) break;
                const size_t gt = static_cast<size_t>(static_cast<const char *>(gt_p) - xml);
                if (ExtractXmlAttr(xml + lt, gt - lt, "full-path", &opf_path) &&
                    !opf_path.empty()) {
                    break;
                }
                p = gt + 1;
            }
            note4_psram_free(cbuf);
        }
    }

    if (opf_path.empty()) {
        for (const auto &e : zip_entries_) {
            if (EndsWithIgnoreCase(e.name, ".opf")) {
                opf_path = e.name;
                break;
            }
        }
    }

    /* Step 2: Parse OPF title, manifest id -> href, and spine reading order. */
    if (!opf_path.empty()) {
        const ZipEntry *opf_entry = FindEntryCaseInsensitive(opf_path);
        if (opf_entry) {
            uint8_t *obuf = nullptr;
            size_t olen = 0;
            if (ExtractZipEntry(*opf_entry, &obuf, &olen, nullptr)) {
                const char *oxml = reinterpret_cast<const char *>(obuf);
                std::string dc_title = ExtractXmlTagText(oxml, olen, "title");
                if (!dc_title.empty()) {
                    title_ = dc_title;
                }

                std::string opf_dir;
                const size_t slash = opf_entry->name.find_last_of('/');
                if (slash != std::string::npos) {
                    opf_dir = opf_entry->name.substr(0, slash);
                }

                std::unordered_map<std::string, std::string> manifest_hrefs;
                std::vector<std::string> spine_ids;

                size_t p = 0;
                while (p < olen) {
                    const void *lt_p = std::memchr(oxml + p, '<', olen - p);
                    if (!lt_p) break;
                    const size_t lt = static_cast<size_t>(static_cast<const char *>(lt_p) - oxml);
                    const void *gt_p = std::memchr(oxml + lt, '>', olen - lt);
                    if (!gt_p) break;
                    const size_t gt = static_cast<size_t>(static_cast<const char *>(gt_p) - oxml);

                    size_t ns = lt + 1;
                    size_t ne = ns;
                    while (ne < gt && !std::isspace(static_cast<unsigned char>(oxml[ne])) &&
                           oxml[ne] != '/') {
                        if (oxml[ne] == ':') ns = ne + 1;
                        ++ne;
                    }
                    const std::string tname = ToLowerAscii(std::string(oxml + ns, ne - ns));
                    if (tname == "item") {
                        std::string id, href;
                        if (ExtractXmlAttr(oxml + lt, gt - lt, "id", &id) &&
                            ExtractXmlAttr(oxml + lt, gt - lt, "href", &href)) {
                            manifest_hrefs[id] = ResolveZipPath(opf_dir, href);
                        }
                    } else if (tname == "itemref") {
                        std::string idref, linear;
                        if (ExtractXmlAttr(oxml + lt, gt - lt, "idref", &idref)) {
                            if (!ExtractXmlAttr(oxml + lt, gt - lt, "linear", &linear) ||
                                ToLowerAscii(linear) != "no") {
                                spine_ids.push_back(idref);
                            }
                        }
                    }
                    p = gt + 1;
                }

                int idx_num = 1;
                for (const auto &idref : spine_ids) {
                    auto it = manifest_hrefs.find(idref);
                    if (it == manifest_hrefs.end()) continue;
                    const ZipEntry *ze = FindEntryCaseInsensitive(it->second);
                    if (!ze || ze->uncomp_size == 0) continue;
                    if (!EndsWithIgnoreCase(ze->name, ".xhtml") &&
                        !EndsWithIgnoreCase(ze->name, ".html") &&
                        !EndsWithIgnoreCase(ze->name, ".htm") &&
                        !EndsWithIgnoreCase(ze->name, ".xml")) {
                        continue;
                    }
                    EpubChapterInfo ch;
                    ch.zip_path = ze->name;
                    char fallback_lbl[40];
                    std::snprintf(fallback_lbl, sizeof(fallback_lbl), "Chapter %d", idx_num++);
                    ch.display_title = fallback_lbl;
                    ch.comp_size = ze->comp_size;
                    ch.uncomp_size = ze->uncomp_size;
                    ch.local_hdr_offset = ze->local_hdr_offset;
                    ch.method = ze->method;
                    chapters_.push_back(ch);
                }

                note4_psram_free(obuf);
            }
        }
    }

    /* Step 3: Spec-required fallback to sorted XHTML/HTML filenames if OPF failed. */
    if (chapters_.empty()) {
        std::vector<const ZipEntry *> html_entries;
        for (const auto &e : zip_entries_) {
            if (e.uncomp_size == 0) continue;
            if (EndsWithIgnoreCase(e.name, "nav.xhtml") ||
                EndsWithIgnoreCase(e.name, "toc.xhtml")) {
                continue;
            }
            if (EndsWithIgnoreCase(e.name, ".xhtml") ||
                EndsWithIgnoreCase(e.name, ".html") ||
                EndsWithIgnoreCase(e.name, ".htm")) {
                html_entries.push_back(&e);
            }
        }
        std::sort(html_entries.begin(), html_entries.end(),
                  [](const ZipEntry *a, const ZipEntry *b) {
                      return a->name < b->name;
                  });
        int idx_num = 1;
        for (const ZipEntry *ze : html_entries) {
            EpubChapterInfo ch;
            ch.zip_path = ze->name;
            char fallback_lbl[40];
            std::snprintf(fallback_lbl, sizeof(fallback_lbl), "Chapter %d", idx_num++);
            ch.display_title = fallback_lbl;
            ch.comp_size = ze->comp_size;
            ch.uncomp_size = ze->uncomp_size;
            ch.local_hdr_offset = ze->local_hdr_offset;
            ch.method = ze->method;
            chapters_.push_back(ch);
        }
    }

    if (chapters_.empty()) {
        if (out_error) *out_error = "No readable chapters in EPUB";
        return false;
    }
    return true;
}

bool EpubBook::LoadChapterText(size_t chapter_index,
                               bool transliterate_utf8,
                               std::string *out_error)
{
    if (out_error) out_error->clear();
    if (!is_open_ || chapter_index >= chapters_.size()) {
        if (out_error) *out_error = "Chapter index out of range";
        return false;
    }

    if (cached_chapter_index_ == chapter_index &&
        cached_transliterate_ == transliterate_utf8) {
        return true;
    }

    EpubChapterInfo &ch = chapters_[chapter_index];

    if (is_plain_text_) {
        std::FILE *fp = std::fopen(file_path_.c_str(), "rb");
        if (!fp) {
            if (out_error) *out_error = "Cannot reopen text book";
            return false;
        }
        uint8_t *raw = static_cast<uint8_t *>(note4_psram_alloc(ch.txt_len + 1));
        if (!raw) {
            std::fclose(fp);
            if (out_error) *out_error = "Out of memory reading text";
            return false;
        }
        std::fseek(fp, static_cast<long>(ch.txt_start), SEEK_SET);
        const size_t got = std::fread(raw, 1, ch.txt_len, fp);
        std::fclose(fp);
        cached_chapter_text_ = NormalizeUtf8ToDisplayAscii(
            reinterpret_cast<const char *>(raw), got, transliterate_utf8);
        note4_psram_free(raw);
        cached_chapter_index_ = chapter_index;
        cached_transliterate_ = transliterate_utf8;
        return true;
    }

    ZipEntry ze;
    ze.name = ch.zip_path;
    ze.method = ch.method;
    ze.comp_size = ch.comp_size;
    ze.uncomp_size = ch.uncomp_size;
    ze.local_hdr_offset = ch.local_hdr_offset;

    uint8_t *raw_html = nullptr;
    size_t raw_len = 0;
    if (!ExtractZipEntry(ze, &raw_html, &raw_len, out_error)) {
        return false;
    }

    std::string detected_heading;
    cached_chapter_text_ = HtmlToDisplayText(
        reinterpret_cast<const char *>(raw_html),
        raw_len,
        transliterate_utf8,
        &detected_heading);
    note4_psram_free(raw_html);

    if (!detected_heading.empty() && detected_heading.size() <= 64) {
        ch.display_title = detected_heading;
    }
    if (cached_chapter_text_.empty()) {
        cached_chapter_text_ = "[Illustration / Empty Section]";
    }

    cached_chapter_index_ = chapter_index;
    cached_transliterate_ = transliterate_utf8;
    return true;
}

}  // namespace note4
