/*
 * Streaming ZIP / EPUB (+ Plain TXT/MD) Parser with PSRAM Chapter Cache
 *
 * - Parses ZIP End-of-Central-Directory and Central Directory without loading
 *   the whole archive into RAM.
 * - Inflates raw-DEFLATE (method 8) entries via ESP32-S3 ROM miniz `tinfl`
 *   (or zlib raw inflate on host unit tests) directly into PSRAM buffers.
 * - Follows `META-INF/container.xml` -> OPF `<manifest>` & `<spine>` reading
 *   order, falling back to sorted `.xhtml`/`.html` entries if OPF is malformed.
 * - Also opens plain `.txt` and `.md` files using the exact same interface.
 */
#ifndef NOTE4_EPUB_H_
#define NOTE4_EPUB_H_

#include <cstddef>
#include <cstdint>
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
 * Strip XHTML/HTML tags, skip `<head>/<style>/<script>`, decode named and
 * numeric HTML entities, and return normalized displayable ASCII text.
 * Optionally extracts the document `<title>` or first `<h1>..<h3>` heading.
 */
std::string HtmlToDisplayText(const char *html,
                              size_t html_len,
                              bool transliterate_utf8,
                              std::string *out_detected_heading = nullptr);

}  // namespace note4

#endif  /* NOTE4_EPUB_H_ */
