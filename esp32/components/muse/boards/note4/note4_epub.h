/*
 * Streaming ZIP / EPUB (+ Plain TXT/MD) Parser & On-the-Fly Streaming EPUB Compactor
 *
 * - Parses ZIP End-of-Central-Directory and Central Directory without loading
 *   the whole archive into RAM.
 * - Inflates raw-DEFLATE (method 8) entries via ESP32-S3 ROM miniz `tinfl`
 *   (or zlib raw inflate on host unit tests) directly into PSRAM buffers.
 * - Follows `META-INF/container.xml` -> OPF `<manifest>` & `<spine>` reading
 *   order, falling back to sorted `.xhtml`/`.html` entries if OPF is malformed.
 * - `EpubStreamCompactor` strips embedded fonts/images/audio/video on the fly
 *   during HTTP uploads so arbitrarily large (10-150+ MB) EPUB files stream
 *   into LittleFS without hitting file-size limits.
 */
#ifndef NOTE4_EPUB_H_
#define NOTE4_EPUB_H_

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace note4 {

struct EpubChapterInfo {
    std::string zip_path;      /* Path inside ZIP (or "#secN" for TXT/MD) */
    std::string display_title; /* Extracted heading or fallback "Chapter N" */
    uint32_t comp_size = 0;
    uint32_t uncomp_size = 0;
    uint32_t local_hdr_offset = 0;
    uint16_t method = 0;       /* 0 = STORE, 8 = DEFLATE */
    size_t txt_start = 0;      /* Used for plain .txt / .md files */
    size_t txt_len = 0;
};

class EpubBook {
public:
    EpubBook() = default;
    ~EpubBook();

    EpubBook(const EpubBook &) = delete;
    EpubBook &operator=(const EpubBook &) = delete;

    /**
     * Open an `.epub` (or `.txt` / `.md`) file at `file_path`.
     * Builds the spine chapter list and book metadata; keeps chapter text lazy.
     */
    bool Open(const char *file_path, std::string *out_error = nullptr);
    void Close();

    bool IsOpen() const { return is_open_; }
    const std::string &FilePath() const { return file_path_; }
    const std::string &Title() const { return title_; }
    uint32_t BookHashId() const { return book_hash_; }
    size_t FileSizeBytes() const { return file_size_; }
    const char *FormatName() const;

    size_t ChapterCount() const { return chapters_.size(); }
    const EpubChapterInfo &ChapterMeta(size_t index) const { return chapters_[index]; }

    /**
     * Ensure `chapter_index` is loaded, stripped of HTML tags, entity-decoded,
     * and UTF-8 normalized into the single-chapter cache.
     */
    bool LoadChapterText(size_t chapter_index,
                         bool transliterate_utf8,
                         std::string *out_error = nullptr);

    size_t CachedChapterIndex() const { return cached_chapter_index_; }
    const std::string &CachedChapterText() const { return cached_chapter_text_; }

private:
    struct ZipEntry {
        std::string name;
        uint16_t method = 0;
        uint32_t comp_size = 0;
        uint32_t uncomp_size = 0;
        uint32_t local_hdr_offset = 0;
    };

    bool OpenZipEpub(std::string *out_error);
    bool OpenPlainText(std::string *out_error);
    bool ExtractZipEntry(const ZipEntry &entry,
                         uint8_t **out_buf,
                         size_t *out_len,
                         std::string *out_error) const;
    const ZipEntry *FindEntryCaseInsensitive(const std::string &path) const;

    std::string file_path_;
    std::string title_;
    size_t file_size_ = 0;
    uint32_t book_hash_ = 0;
    bool is_open_ = false;
    bool is_plain_text_ = false;

    std::vector<ZipEntry> zip_entries_;
    std::vector<EpubChapterInfo> chapters_;

    size_t cached_chapter_index_ = static_cast<size_t>(-1);
    bool cached_transliterate_ = true;
    std::string cached_chapter_text_;
};

/**
 * Returns true if `entry_path` inside an EPUB ZIP archive should be retained
 * for text/spine/TOC reading (strips embedded .ttf/.otf/.woff* fonts, images,
 * audio, video, and oversized CSS so multi-tens-of-MB EPUBs fit in LittleFS).
 */
bool ShouldKeepEpubZipEntry(const std::string &entry_path, uint32_t comp_size);

/**
 * Streaming ZIP/EPUB media & embedded-font stripper (+ raw TXT/MD passthrough).
 * Processes incoming HTTP/stream chunks in O(1) RAM with no total input file-size
 * limit, writing only text/spine/XML entries and rebuilt Central Directory + EOCD
 * to `out_fp`.
 */
class EpubStreamCompactor {
public:
    explicit EpubStreamCompactor(std::FILE *out_fp, size_t max_output_bytes = 0);

    bool Feed(const uint8_t *data, size_t len);
    bool Finish();

    uint64_t BytesReceived() const { return bytes_received_; }
    uint64_t BytesWritten() const { return bytes_written_; }
    size_t KeptEntries() const { return kept_.size(); }
    size_t StrippedEntries() const { return stripped_count_; }
    bool IsZipArchive() const { return is_zip_; }
    const std::string &ErrorMessage() const { return error_; }

private:
    enum class State : uint8_t {
        kProbeMagic = 0,
        kRawPassthrough,
        kZipReadHeader,
        kZipReadNameExtra,
        kZipCopyKnownData,
        kZipSkipKnownData,
        kZipScanDataDescriptor,
        kZipDrainCentralDir,
        kFailed,
    };

    struct KeptCdRecord {
        std::string name;
        uint16_t version_needed = 20;
        uint16_t flags = 0;
        uint16_t method = 0;
        uint16_t mod_time = 0;
        uint16_t mod_date = 0;
        uint32_t crc32 = 0;
        uint32_t comp_size = 0;
        uint32_t uncomp_size = 0;
        uint32_t local_hdr_offset = 0;
    };

    bool Fail(const char *msg);
    bool WriteOut(const void *p, size_t n);

    std::FILE *out_fp_ = nullptr;
    size_t max_output_bytes_ = 0;
    State state_ = State::kProbeMagic;
    bool is_zip_ = false;
    uint64_t bytes_received_ = 0;
    uint64_t bytes_written_ = 0;
    size_t stripped_count_ = 0;
    std::string error_;

    std::vector<uint8_t> stash_;
    uint8_t cur_lhdr_[30] = {0};
    uint16_t cur_flags_ = 0;
    uint16_t cur_method_ = 0;
    uint32_t cur_crc32_ = 0;
    uint32_t cur_comp_size_ = 0;
    uint32_t cur_uncomp_size_ = 0;
    uint16_t cur_name_len_ = 0;
    uint16_t cur_extra_len_ = 0;
    bool cur_keep_ = true;
    uint32_t cur_out_hdr_offset_ = 0;
    uint64_t cur_data_remaining_ = 0;
    uint64_t cur_dd_streamed_ = 0;

    std::vector<KeptCdRecord> kept_;
};

/**
 * Strip XHTML/HTML tags, skip `<head>/<style>/<script>`, decode named and
 * numeric HTML entities, and return normalized UTF-8 displayable text.
 * Optionally extracts the document `<title>` or first `<h1>..<h3>` heading.
 */
std::string HtmlToDisplayText(const char *html,
                              size_t html_len,
                              bool transliterate_utf8,
                              std::string *out_detected_heading = nullptr);

}  // namespace note4

#endif  /* NOTE4_EPUB_H_ */
