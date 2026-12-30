/*
 * ZecTrix NOTE4 Crash-Safe Persistent State, Command Outcome Ledger,
 * Display Transaction Engine, Interactive Prompts, Pending Event Queue,
 * Persistent Card Stack & Quiet-Hours Notification Policy (Schema v1).
 */
#include "note4_store.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <sys/stat.h>
#include <unistd.h>

#ifdef NOTE4_HOST_TEST
#include <mutex>
#else
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#endif

namespace note4 {
namespace {

#ifndef NOTE4_HOST_TEST
const char *TAG = "note4_store";
#endif

constexpr uint32_t kMagicBootId   = 0x3142344EU; /* "N4B1" */
constexpr uint32_t kMagicPanel    = 0x3150344EU; /* "N4P1" */
constexpr uint32_t kMagicOutcomes = 0x314F344EU; /* "N4O1" */
constexpr uint32_t kMagicEvents   = 0x3145344EU; /* "N4E1" */
constexpr uint32_t kMagicCards    = 0x3143344EU; /* "N4C1" */
constexpr uint32_t kMagicPolicy   = 0x314E344EU; /* "N4N1" */
constexpr uint32_t kMagicPrompt   = 0x3151344EU; /* "N4Q1" */

constexpr int64_t kMinSyncedEpoch = 1735689600LL; /* 2025-01-01T00:00:00Z */

struct FileSectionHeader {
    uint32_t magic;
    uint16_t schema_version;
    uint16_t flags;
    uint32_t payload_len;
    uint32_t crc32;
    uint32_t reserved;
};

void CopyTrunc(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t n = std::strlen(src);
    if (n >= cap) {
        n = cap - 1;
        while (n > 0 && (static_cast<unsigned char>(src[n]) & 0xC0U) == 0x80U) {
            --n;
        }
    }
    std::memcpy(dst, src, n);
    dst[n] = '\0';
}

void AppendLe16(std::vector<uint8_t> *out, uint16_t v)
{
    out->push_back(static_cast<uint8_t>(v & 0xFFU));
    out->push_back(static_cast<uint8_t>((v >> 8) & 0xFFU));
}

void AppendLe32(std::vector<uint8_t> *out, uint32_t v)
{
    for (int i = 0; i < 4; ++i) {
        out->push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFU));
    }
}

void AppendLe64(std::vector<uint8_t> *out, uint64_t v)
{
    for (int i = 0; i < 8; ++i) {
        out->push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFU));
    }
}

void AppendStr(std::vector<uint8_t> *out, const char *s, size_t max_len = 32768)
{
    const size_t n = s ? std::min(std::strlen(s), max_len) : 0;
    AppendLe32(out, static_cast<uint32_t>(n));
    if (n > 0) {
        out->insert(out->end(), reinterpret_cast<const uint8_t *>(s),
                    reinterpret_cast<const uint8_t *>(s) + n);
    }
}

bool ReadLe16At(const std::vector<uint8_t> &buf, size_t *pos, uint16_t *out)
{
    if (*pos + 2 > buf.size()) return false;
    *out = static_cast<uint16_t>(buf[*pos]) |
           (static_cast<uint16_t>(buf[*pos + 1]) << 8);
    *pos += 2;
    return true;
}

bool ReadLe32At(const std::vector<uint8_t> &buf, size_t *pos, uint32_t *out)
{
    if (*pos + 4 > buf.size()) return false;
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) {
        v |= static_cast<uint32_t>(buf[*pos + static_cast<size_t>(i)]) << (i * 8);
    }
    *out = v;
    *pos += 4;
    return true;
}

bool ReadLe64At(const std::vector<uint8_t> &buf, size_t *pos, uint64_t *out)
{
    if (*pos + 8 > buf.size()) return false;
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= static_cast<uint64_t>(buf[*pos + static_cast<size_t>(i)]) << (i * 8);
    }
    *out = v;
    *pos += 8;
    return true;
}

bool ReadStrAt(const std::vector<uint8_t> &buf, size_t *pos, std::string *out, size_t max_len = 32768)
{
    uint32_t n = 0;
    if (!ReadLe32At(buf, pos, &n)) return false;
    if (n > max_len || *pos + n > buf.size()) return false;
    out->assign(reinterpret_cast<const char *>(buf.data() + *pos), n);
    *pos += n;
    return true;
}

bool ReadFixedStrAt(const std::vector<uint8_t> &buf, size_t *pos, char *dst, size_t cap)
{
    std::string tmp;
    if (!ReadStrAt(buf, pos, &tmp, 4096)) return false;
    CopyTrunc(dst, cap, tmp.c_str());
    return true;
}

struct ActivePromptDiskGuard {
    bool active = false;
    uint32_t boot_id = 0;
    char prompt_id[48] = {0};
    int64_t created_at = 0;
};

}  // namespace

const char *DeliveryStateName(DeliveryState s)
{
    switch (s) {
        case DeliveryState::kNotSent:            return "not_sent";
        case DeliveryState::kQueued:             return "queued";
        case DeliveryState::kSentUnacknowledged: return "sent_unacknowledged";
        case DeliveryState::kReceived:           return "received";
        case DeliveryState::kAccepted:           return "accepted";
        case DeliveryState::kRejected:           return "rejected";
        case DeliveryState::kExecuted:           return "executed";
        case DeliveryState::kDisplayed:          return "displayed";
        case DeliveryState::kExpired:            return "expired";
        case DeliveryState::kUnknown:            return "unknown";
        case DeliveryState::kNotReceived:        return "not_received";
        default:                                 return "unknown";
    }
}

const char *RenderStageName(RenderStage s)
{
    switch (s) {
        case RenderStage::kNone:           return "none";
        case RenderStage::kAccepted:       return "accepted";
        case RenderStage::kRendered:       return "rendered";
        case RenderStage::kRefreshStarted: return "refresh_started";
        case RenderStage::kDisplayed:      return "displayed";
        case RenderStage::kSuperseded:     return "superseded";
        case RenderStage::kBlocked:        return "blocked";
        case RenderStage::kFailed:         return "failed";
        default:                           return "failed";
    }
}

const char *AckStateName(AckState s)
{
    switch (s) {
        case AckState::kPending:             return "pending";
        case AckState::kQueued:              return "queued";
        case AckState::kSent:                return "sent";
        case AckState::kDroppedStaleSession: return "dropped_stale_session";
        case AckState::kNotApplicable:       return "not_applicable";
        default:                             return "pending";
    }
}

const char *PanelRetentionName(PanelRetention r)
{
    switch (r) {
        case PanelRetention::kRetainedFromBeforeReboot: return "retained_from_before_reboot";
        case PanelRetention::kRedrawn:                  return "redrawn";
        case PanelRetention::kUnknown:
        default:                                        return "unknown";
    }
}

const char *CardPriorityName(CardPriority p)
{
    switch (p) {
        case CardPriority::kLow:    return "low";
        case CardPriority::kNormal: return "normal";
        case CardPriority::kHigh:   return "high";
        case CardPriority::kUrgent: return "urgent";
        default:                    return "normal";
    }
}

bool ParseCardPriority(const char *s, CardPriority *out)
{
    if (!s || !out) return false;
    if (strcasecmp(s, "low") == 0 || std::strcmp(s, "0") == 0) {
        *out = CardPriority::kLow;
        return true;
    }
    if (strcasecmp(s, "normal") == 0 || strcasecmp(s, "default") == 0 || std::strcmp(s, "1") == 0) {
        *out = CardPriority::kNormal;
        return true;
    }
    if (strcasecmp(s, "high") == 0 || std::strcmp(s, "2") == 0) {
        *out = CardPriority::kHigh;
        return true;
    }
    if (strcasecmp(s, "urgent") == 0 || strcasecmp(s, "critical") == 0 || std::strcmp(s, "3") == 0) {
        *out = CardPriority::kUrgent;
        return true;
    }
    return false;
}

const char *PromptTimeoutActionName(PromptTimeoutAction a)
{
    switch (a) {
        case PromptTimeoutAction::kSelectDefault: return "select_default";
        case PromptTimeoutAction::kDismiss:       return "dismiss";
        case PromptTimeoutAction::kExpire:        return "expire";
        default:                                  return "select_default";
    }
}

bool ParsePromptTimeoutAction(const char *s, PromptTimeoutAction *out)
{
    if (!s || !out) return false;
    if (strcasecmp(s, "select_default") == 0 || strcasecmp(s, "default") == 0) {
        *out = PromptTimeoutAction::kSelectDefault;
        return true;
    }
    if (strcasecmp(s, "dismiss") == 0 || strcasecmp(s, "cancel") == 0) {
        *out = PromptTimeoutAction::kDismiss;
        return true;
    }
    if (strcasecmp(s, "expire") == 0) {
        *out = PromptTimeoutAction::kExpire;
        return true;
    }
    return false;
}

bool ValidateSafeId(const char *id, size_t max_len)
{
    if (!id || id[0] == '\0') return false;
    const size_t n = std::strlen(id);
    if (n == 0 || n > max_len) return false;
    if (std::strstr(id, "..") != nullptr) return false;
    for (size_t i = 0; i < n; ++i) {
        const char c = id[i];
        const bool ok = (c >= 'a' && c <= 'z') ||
                        (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') ||
                        c == '-' || c == '_' || c == '.' || c == ':';
        if (!ok) return false;
    }
    return true;
}

std::string SanitizeSafeId(const char *raw, const char *fallback_prefix, uint32_t seq)
{
    if (ValidateSafeId(raw, 44)) {
        return std::string(raw);
    }
    std::string out;
    if (raw) {
        for (size_t i = 0; raw[i] != '\0' && out.size() < 36; ++i) {
            const char c = raw[i];
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '-' || c == '_' || c == ':') {
                out.push_back(c);
            } else if (c == ' ' || c == '.') {
                if (!out.empty() && out.back() != '-') out.push_back('-');
            }
        }
    }
    while (!out.empty() && out.back() == '-') out.pop_back();
    if (!out.empty() && ValidateSafeId(out.c_str(), 44)) {
        return out;
    }
    char fb[48];
    std::snprintf(fb, sizeof(fb), "%s-%u", fallback_prefix ? fallback_prefix : "id", static_cast<unsigned>(seq));
    return std::string(fb);
}

uint64_t Hash64Fnv1a(const void *data, size_t len, uint64_t seed)
{
    const uint8_t *p = static_cast<const uint8_t *>(data);
    uint64_t h = seed;
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint64_t>(p[i]);
        h *= 1099511628211ULL;
    }
    return h;
}

void FormatHash64Hex(uint64_t h, char out_hex[17])
{
    std::snprintf(out_hex, 17, "%016llx", static_cast<unsigned long long>(h));
}

uint32_t ComputeCrc32(const void *data, size_t len)
{
    /* Bitwise IEEE 802.3 CRC-32 (avoids large constexpr LUT arrays on Xtensa GCC 15.2) */
    const uint8_t *p = static_cast<const uint8_t *>(data);
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < len; ++i) {
        crc ^= static_cast<uint32_t>(p[i]);
        for (int b = 0; b < 8; ++b) {
            const uint32_t mask = static_cast<uint32_t>(-static_cast<int32_t>(crc & 1U));
            crc = (crc >> 1) ^ (0xEDB88320U & mask);
        }
    }
    return ~crc;
}

std::vector<uint8_t> PackBitsRleEncode(const uint8_t *src, size_t len)
{
    std::vector<uint8_t> out;
    if (!src || len == 0) return out;
    out.reserve(len / 4 + 64);

    size_t i = 0;
    while (i < len) {
        size_t run = 1;
        while (i + run < len && run < 130 && src[i + run] == src[i]) {
            ++run;
        }
        if (run >= 3) {
            out.push_back(static_cast<uint8_t>(0x80U | (run - 3)));
            out.push_back(src[i]);
            i += run;
            continue;
        }
        const size_t lit_start = i;
        size_t lit_len = 0;
        while (i < len && lit_len < 128) {
            size_t r = 1;
            while (i + r < len && r < 3 && src[i + r] == src[i]) {
                ++r;
            }
            if (r >= 3) break;
            ++i;
            ++lit_len;
        }
        out.push_back(static_cast<uint8_t>(lit_len - 1));
        out.insert(out.end(), src + lit_start, src + lit_start + lit_len);
    }
    return out;
}

std::vector<uint8_t> PackBitsRleDecode(const uint8_t *src, size_t len, size_t max_out)
{
    std::vector<uint8_t> out;
    if (!src || len == 0) return out;
    size_t i = 0;
    while (i < len && out.size() < max_out) {
        const uint8_t ctrl = src[i++];
        if ((ctrl & 0x80U) != 0) {
            if (i >= len) break;
            const size_t run = static_cast<size_t>(ctrl & 0x7FU) + 3;
            const uint8_t val = src[i++];
            const size_t add = std::min(run, max_out - out.size());
            out.insert(out.end(), add, val);
        } else {
            const size_t lit = static_cast<size_t>(ctrl) + 1;
            if (i + lit > len) break;
            const size_t add = std::min(lit, max_out - out.size());
            out.insert(out.end(), src + i, src + i + add);
            i += lit;
        }
    }
    return out;
}

std::string Base64Encode(const uint8_t *src, size_t len)
{
    static constexpr char kB64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    if (!src || len == 0) return out;
    out.reserve(((len + 2) / 3) * 4);
    size_t i = 0;
    while (i + 3 <= len) {
        const uint32_t v = (static_cast<uint32_t>(src[i]) << 16) |
                           (static_cast<uint32_t>(src[i + 1]) << 8) |
                           static_cast<uint32_t>(src[i + 2]);
        out.push_back(kB64[(v >> 18) & 0x3FU]);
        out.push_back(kB64[(v >> 12) & 0x3FU]);
        out.push_back(kB64[(v >> 6) & 0x3FU]);
        out.push_back(kB64[v & 0x3FU]);
        i += 3;
    }
    if (i < len) {
        uint32_t v = static_cast<uint32_t>(src[i]) << 16;
        if (i + 1 < len) v |= static_cast<uint32_t>(src[i + 1]) << 8;
        out.push_back(kB64[(v >> 18) & 0x3FU]);
        out.push_back(kB64[(v >> 12) & 0x3FU]);
        out.push_back((i + 1 < len) ? kB64[(v >> 6) & 0x3FU] : '=');
        out.push_back('=');
    }
    return out;
}

Note4Store::Note4Store()
{
#ifdef NOTE4_HOST_TEST
    mutex_ = new std::recursive_mutex();
#else
    mutex_ = xSemaphoreCreateRecursiveMutex();
#endif
}

Note4Store::~Note4Store()
{
#ifdef NOTE4_HOST_TEST
    delete static_cast<std::recursive_mutex *>(mutex_);
#else
    if (mutex_) {
        vSemaphoreDelete(static_cast<SemaphoreHandle_t>(mutex_));
    }
#endif
    mutex_ = nullptr;
}

void Note4Store::Lock() const
{
#ifdef NOTE4_HOST_TEST
    if (mutex_) static_cast<std::recursive_mutex *>(mutex_)->lock();
#else
    if (mutex_) xSemaphoreTakeRecursive(static_cast<SemaphoreHandle_t>(mutex_), portMAX_DELAY);
#endif
}

void Note4Store::Unlock() const
{
#ifdef NOTE4_HOST_TEST
    if (mutex_) static_cast<std::recursive_mutex *>(mutex_)->unlock();
#else
    if (mutex_) xSemaphoreGiveRecursive(static_cast<SemaphoreHandle_t>(mutex_));
#endif
}

bool Note4Store::Init(const std::string &state_dir, uint32_t explicit_boot_id)
{
    Lock();
    state_dir_ = state_dir;
    mkdir(state_dir_.c_str(), 0755);

    outcomes_.clear();
    transactions_.clear();
    active_in_flight_tx_id_.clear();
    active_prompt_ = ActivePrompt{};
    events_.clear();
    cards_.clear();
    expired_cards_.clear();
    policy_ = NotificationPolicy{};
    last_panel_ = PersistedPanelMeta{};
    panel_retention_ = PanelRetention::kUnknown;
    dirty_mask_ = 0;
    id_seq_ = 1;

    /* 1. Monotonic boot_id */
    if (explicit_boot_id > 0) {
        boot_id_ = explicit_boot_id;
    } else {
        std::vector<uint8_t> bbuf;
        uint32_t prev_boot = 0;
        size_t pos = 0;
        if (ReadSectionFileLocked("boot_v1.bin", kMagicBootId, &bbuf) &&
            ReadLe32At(bbuf, &pos, &prev_boot)) {
            boot_id_ = prev_boot + 1;
        } else {
            boot_id_ = 1;
        }
    }
    {
        std::vector<uint8_t> bbuf;
        AppendLe32(&bbuf, boot_id_);
        (void)WriteSectionFileLocked("boot_v1.bin", kMagicBootId, bbuf);
    }

    /* 2. Load crash-safe sections */
    LoadPanelMetaLocked();
    LoadOutcomesLocked();
    LoadEventsLocked();
    LoadCardsLocked();
    LoadPolicyLocked();
    LoadAndRecoverPromptGuardLocked();

    if (dirty_mask_ != 0) {
        FlushDirtyToDisk();
    }
    Unlock();
    return true;
}

bool Note4Store::WriteSectionFileLocked(const char *filename,
                                        uint32_t magic,
                                        const std::vector<uint8_t> &payload)
{
    if (state_dir_.empty()) return false;
    const std::string target = state_dir_ + "/" + filename;
    const std::string tmp = target + ".tmp";
    const std::string bak = target + ".bak";

    FileSectionHeader hdr{};
    hdr.magic = magic;
    hdr.schema_version = kStoreSchemaVersion;
    hdr.flags = 0;
    hdr.payload_len = static_cast<uint32_t>(payload.size());
    hdr.crc32 = ComputeCrc32(payload.data(), payload.size());
    hdr.reserved = 0;

    std::FILE *fp = std::fopen(tmp.c_str(), "wb");
    if (!fp) {
        ++store_write_errors_;
        return false;
    }
    bool ok = (std::fwrite(&hdr, 1, sizeof(hdr), fp) == sizeof(hdr));
    if (ok && !payload.empty()) {
        ok = (std::fwrite(payload.data(), 1, payload.size(), fp) == payload.size());
    }
    if (ok && std::fflush(fp) != 0) ok = false;
    if (std::fclose(fp) != 0) ok = false;
    if (!ok) {
        unlink(tmp.c_str());
        ++store_write_errors_;
        return false;
    }

    /* Keep one last-known-good .bak before atomic replacement */
    struct stat sb;
    if (stat(target.c_str(), &sb) == 0 && sb.st_size >= static_cast<off_t>(sizeof(FileSectionHeader))) {
        unlink(bak.c_str());
        (void)std::rename(target.c_str(), bak.c_str());
    }
    if (std::rename(tmp.c_str(), target.c_str()) != 0) {
        unlink(target.c_str());
        if (std::rename(tmp.c_str(), target.c_str()) != 0) {
            unlink(tmp.c_str());
            /* Restore backup if rename failed */
            if (stat(bak.c_str(), &sb) == 0) {
                (void)std::rename(bak.c_str(), target.c_str());
            }
            ++store_write_errors_;
            return false;
        }
    }
    return true;
}

bool Note4Store::ReadSectionFileLocked(const char *filename,
                                       uint32_t expected_magic,
                                       std::vector<uint8_t> *out_payload)
{
    if (state_dir_.empty() || !out_payload) return false;
    const std::string primary = state_dir_ + "/" + filename;
    const std::string backup = primary + ".bak";

    auto try_read_one = [&](const std::string &path) -> bool {
        struct stat sb;
        if (stat(path.c_str(), &sb) != 0 ||
            sb.st_size < static_cast<off_t>(sizeof(FileSectionHeader)) ||
            sb.st_size > static_cast<off_t>(kMaxTotalCardBytes + 32768)) {
            return false;
        }
        std::FILE *fp = std::fopen(path.c_str(), "rb");
        if (!fp) return false;
        FileSectionHeader hdr{};
        if (std::fread(&hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
            std::fclose(fp);
            return false;
        }
        if (hdr.magic != expected_magic ||
            hdr.schema_version == 0 ||
            hdr.schema_version > kStoreSchemaVersion ||
            static_cast<off_t>(sizeof(hdr) + hdr.payload_len) != sb.st_size) {
            std::fclose(fp);
            return false;
        }
        std::vector<uint8_t> data(hdr.payload_len);
        if (hdr.payload_len > 0 &&
            std::fread(data.data(), 1, hdr.payload_len, fp) != hdr.payload_len) {
            std::fclose(fp);
            return false;
        }
        std::fclose(fp);
        if (ComputeCrc32(data.data(), data.size()) != hdr.crc32) {
            return false;
        }
        *out_payload = std::move(data);
        return true;
    };

    if (try_read_one(primary)) {
        return true;
    }

    struct stat psb;
    const bool primary_existed = (stat(primary.c_str(), &psb) == 0);
    if (try_read_one(backup)) {
        ++store_recoveries_;
#ifndef NOTE4_HOST_TEST
        ESP_LOGW(TAG, "recovered %s from .bak after primary CRC/header mismatch", filename);
#endif
        (void)WriteSectionFileLocked(filename, expected_magic, *out_payload);
        return true;
    }
    if (primary_existed) {
        /* Quarantine/remove corrupt primary so device stays bootable */
        ++store_recoveries_;
        unlink(primary.c_str());
#ifndef NOTE4_HOST_TEST
        ESP_LOGW(TAG, "quarantined corrupt store %s; starting clean", filename);
#endif
    }
    return false;
}

bool Note4Store::HasDirtyStores() const
{
    Lock();
    const bool d = (dirty_mask_ != 0);
    Unlock();
    return d;
}

bool Note4Store::FlushDirtyToDisk()
{
    Lock();
    const uint32_t mask = dirty_mask_;
    if (mask == 0 || state_dir_.empty()) {
        Unlock();
        return true;
    }
    dirty_mask_ = 0;
    if (mask & kDirtyPanel)    SavePanelMetaLocked();
    if (mask & kDirtyOutcomes) SaveOutcomesLocked();
    if (mask & kDirtyEvents)   SaveEventsLocked();
    if (mask & kDirtyCards)    SaveCardsLocked();
    if (mask & kDirtyPolicy)   SavePolicyLocked();
    if (mask & kDirtyPrompt)   SaveActivePromptGuardLocked();
    Unlock();
    return true;
}

void Note4Store::SavePanelMetaLocked()
{
    std::vector<uint8_t> b;
    AppendLe32(&b, last_panel_.boot_id);
    AppendLe32(&b, static_cast<uint32_t>(last_panel_.rotation_deg));
    AppendStr(&b, last_panel_.surface_type, 32);
    AppendStr(&b, last_panel_.content_id, 64);
    AppendStr(&b, last_panel_.title, 128);
    AppendStr(&b, last_panel_.source_command, 48);
    AppendStr(&b, last_panel_.canonical_hash, 20);
    AppendStr(&b, last_panel_.framebuffer_hash, 20);
    AppendStr(&b, last_panel_.last_transaction_id, 48);
    AppendLe32(&b, static_cast<uint32_t>(last_panel_.page));
    AppendLe32(&b, static_cast<uint32_t>(last_panel_.page_count));
    AppendLe64(&b, static_cast<uint64_t>(last_panel_.updated_at));
    (void)WriteSectionFileLocked("panel_v1.bin", kMagicPanel, b);
}

void Note4Store::LoadPanelMetaLocked()
{
    std::vector<uint8_t> b;
    if (!ReadSectionFileLocked("panel_v1.bin", kMagicPanel, &b)) {
        panel_retention_ = PanelRetention::kUnknown;
        return;
    }
    size_t p = 0;
    uint32_t rot = 0, pg = 1, pgt = 1;
    uint64_t upd = 0;
    PersistedPanelMeta m{};
    if (!ReadLe32At(b, &p, &m.boot_id) ||
        !ReadLe32At(b, &p, &rot) ||
        !ReadFixedStrAt(b, &p, m.surface_type, sizeof(m.surface_type)) ||
        !ReadFixedStrAt(b, &p, m.content_id, sizeof(m.content_id)) ||
        !ReadFixedStrAt(b, &p, m.title, sizeof(m.title)) ||
        !ReadFixedStrAt(b, &p, m.source_command, sizeof(m.source_command)) ||
        !ReadFixedStrAt(b, &p, m.canonical_hash, sizeof(m.canonical_hash)) ||
        !ReadFixedStrAt(b, &p, m.framebuffer_hash, sizeof(m.framebuffer_hash)) ||
        !ReadFixedStrAt(b, &p, m.last_transaction_id, sizeof(m.last_transaction_id)) ||
        !ReadLe32At(b, &p, &pg) ||
        !ReadLe32At(b, &p, &pgt) ||
        !ReadLe64At(b, &p, &upd)) {
        panel_retention_ = PanelRetention::kUnknown;
        return;
    }
    m.rotation_deg = static_cast<int>(rot);
    m.page = static_cast<int>(pg);
    m.page_count = static_cast<int>(pgt);
    m.updated_at = static_cast<int64_t>(upd);
    last_panel_ = m;
    panel_retention_ = (m.content_id[0] != '\0')
                           ? PanelRetention::kRetainedFromBeforeReboot
                           : PanelRetention::kUnknown;
}

void Note4Store::SaveOutcomesLocked()
{
    std::vector<uint8_t> b;
    AppendLe32(&b, static_cast<uint32_t>(outcomes_.size()));
    for (const auto &r : outcomes_) {
        AppendStr(&b, r.command_id, 64);
        AppendStr(&b, r.idempotency_key, 64);
        AppendStr(&b, r.request_id, 64);
        AppendStr(&b, r.command, 48);
        AppendStr(&b, r.content_id, 64);
        AppendStr(&b, r.transaction_id, 48);
        AppendStr(&b, r.content_hash, 20);
        AppendStr(&b, r.error_code, 48);
        AppendStr(&b, r.error_message, 128);
        b.push_back(static_cast<uint8_t>(r.delivery_state));
        b.push_back(static_cast<uint8_t>(r.render_stage));
        b.push_back(static_cast<uint8_t>(r.ack_state));
        b.push_back(static_cast<uint8_t>((r.arrived_late ? 1U : 0U) | (r.queued_store_forward ? 2U : 0U)));
        AppendLe32(&b, r.boot_id);
        AppendLe64(&b, r.session_generation);
        AppendLe64(&b, static_cast<uint64_t>(r.issued_at));
        AppendLe64(&b, static_cast<uint64_t>(r.expires_at));
        AppendLe64(&b, static_cast<uint64_t>(r.received_at));
        AppendLe64(&b, static_cast<uint64_t>(r.completed_at));
        AppendLe16(&b, r.retry_hits);
    }
    (void)WriteSectionFileLocked("cmd_ledger_v1.bin", kMagicOutcomes, b);
}

void Note4Store::LoadOutcomesLocked()
{
    std::vector<uint8_t> b;
    if (!ReadSectionFileLocked("cmd_ledger_v1.bin", kMagicOutcomes, &b)) return;
    size_t p = 0;
    uint32_t cnt = 0;
    if (!ReadLe32At(b, &p, &cnt) || cnt > kMaxCommandOutcomes) return;
    outcomes_.clear();
    for (uint32_t i = 0; i < cnt; ++i) {
        CommandOutcomeRecord r{};
        if (!ReadFixedStrAt(b, &p, r.command_id, sizeof(r.command_id)) ||
            !ReadFixedStrAt(b, &p, r.idempotency_key, sizeof(r.idempotency_key)) ||
            !ReadFixedStrAt(b, &p, r.request_id, sizeof(r.request_id)) ||
            !ReadFixedStrAt(b, &p, r.command, sizeof(r.command)) ||
            !ReadFixedStrAt(b, &p, r.content_id, sizeof(r.content_id)) ||
            !ReadFixedStrAt(b, &p, r.transaction_id, sizeof(r.transaction_id)) ||
            !ReadFixedStrAt(b, &p, r.content_hash, sizeof(r.content_hash)) ||
            !ReadFixedStrAt(b, &p, r.error_code, sizeof(r.error_code)) ||
            !ReadFixedStrAt(b, &p, r.error_message, sizeof(r.error_message))) {
            break;
        }
        if (p + 4 > b.size()) break;
        r.delivery_state = static_cast<DeliveryState>(b[p++]);
        r.render_stage = static_cast<RenderStage>(b[p++]);
        r.ack_state = static_cast<AckState>(b[p++]);
        const uint8_t flags = b[p++];
        r.arrived_late = (flags & 1U) != 0;
        r.queued_store_forward = (flags & 2U) != 0;
        uint64_t iss = 0, exp = 0, rcv = 0, cmp = 0;
        if (!ReadLe32At(b, &p, &r.boot_id) ||
            !ReadLe64At(b, &p, &r.session_generation) ||
            !ReadLe64At(b, &p, &iss) ||
            !ReadLe64At(b, &p, &exp) ||
            !ReadLe64At(b, &p, &rcv) ||
            !ReadLe64At(b, &p, &cmp) ||
            !ReadLe16At(b, &p, &r.retry_hits)) {
            break;
        }
        r.issued_at = static_cast<int64_t>(iss);
        r.expires_at = static_cast<int64_t>(exp);
        r.received_at = static_cast<int64_t>(rcv);
        r.completed_at = static_cast<int64_t>(cmp);
        outcomes_.push_back(r);
    }
}

void Note4Store::SaveEventsLocked()
{
    std::vector<uint8_t> b;
    AppendLe32(&b, events_dropped_overflow_);
    AppendLe32(&b, static_cast<uint32_t>(events_.size()));
    for (const auto &e : events_) {
        AppendStr(&b, e.event_id, 48);
        AppendStr(&b, e.type, 32);
        AppendStr(&b, e.prompt_id, 64);
        AppendStr(&b, e.selected_option_id, 40);
        AppendStr(&b, e.selected_label, 96);
        AppendLe32(&b, static_cast<uint32_t>(e.selected_index));
        AppendStr(&b, e.source, 32);
        AppendLe32(&b, static_cast<uint32_t>(e.checkbox_index));
        b.push_back(static_cast<uint8_t>((e.old_checked ? 1U : 0U) |
                                         (e.new_checked ? 2U : 0U) |
                                         (e.acked ? 4U : 0U)));
        AppendStr(&b, e.item_hash, 20);
        AppendStr(&b, e.item_preview, 64);
        AppendLe64(&b, static_cast<uint64_t>(e.timestamp));
        AppendLe64(&b, static_cast<uint64_t>(e.uptime_ms));
        AppendLe32(&b, e.boot_id);
        AppendLe16(&b, e.delivery_count);
    }
    (void)WriteSectionFileLocked("events_v1.bin", kMagicEvents, b);
}

void Note4Store::LoadEventsLocked()
{
    std::vector<uint8_t> b;
    if (!ReadSectionFileLocked("events_v1.bin", kMagicEvents, &b)) return;
    size_t p = 0;
    uint32_t cnt = 0;
    if (!ReadLe32At(b, &p, &events_dropped_overflow_) ||
        !ReadLe32At(b, &p, &cnt) || cnt > kMaxPendingEvents) {
        return;
    }
    events_.clear();
    for (uint32_t i = 0; i < cnt; ++i) {
        DeviceEvent e{};
        uint32_t sel_i = 0, cb_i = 0;
        uint64_t ts = 0, up = 0;
        if (!ReadFixedStrAt(b, &p, e.event_id, sizeof(e.event_id)) ||
            !ReadFixedStrAt(b, &p, e.type, sizeof(e.type)) ||
            !ReadFixedStrAt(b, &p, e.prompt_id, sizeof(e.prompt_id)) ||
            !ReadFixedStrAt(b, &p, e.selected_option_id, sizeof(e.selected_option_id)) ||
            !ReadFixedStrAt(b, &p, e.selected_label, sizeof(e.selected_label)) ||
            !ReadLe32At(b, &p, &sel_i) ||
            !ReadFixedStrAt(b, &p, e.source, sizeof(e.source)) ||
            !ReadLe32At(b, &p, &cb_i)) {
            break;
        }
        if (p + 1 > b.size()) break;
        const uint8_t flags = b[p++];
        e.selected_index = static_cast<int>(sel_i);
        e.checkbox_index = static_cast<int>(cb_i);
        e.old_checked = (flags & 1U) != 0;
        e.new_checked = (flags & 2U) != 0;
        e.acked = (flags & 4U) != 0;
        if (!ReadFixedStrAt(b, &p, e.item_hash, sizeof(e.item_hash)) ||
            !ReadFixedStrAt(b, &p, e.item_preview, sizeof(e.item_preview)) ||
            !ReadLe64At(b, &p, &ts) ||
            !ReadLe64At(b, &p, &up) ||
            !ReadLe32At(b, &p, &e.boot_id) ||
            !ReadLe16At(b, &p, &e.delivery_count)) {
            break;
        }
        e.timestamp = static_cast<int64_t>(ts);
        e.uptime_ms = static_cast<int64_t>(up);
        events_.push_back(e);
    }
}

void Note4Store::SaveCardsLocked()
{
    std::vector<uint8_t> b;
    AppendLe32(&b, card_update_seq_);
    AppendLe32(&b, static_cast<uint32_t>(cards_.size()));
    for (const auto &c : cards_) {
        AppendStr(&b, c.card_id, 64);
        AppendStr(&b, c.source, 40);
        AppendStr(&b, c.title, 128);
        AppendStr(&b, c.markdown.c_str(), kMaxCardMarkdownBytes);
        b.push_back(static_cast<uint8_t>(c.priority));
        b.push_back(static_cast<uint8_t>((c.pinned ? 1U : 0U) | (c.quiet_override ? 2U : 0U)));
        b.push_back(static_cast<uint8_t>(c.render_state));
        AppendLe64(&b, static_cast<uint64_t>(c.created_at));
        AppendLe64(&b, static_cast<uint64_t>(c.updated_at));
        AppendLe64(&b, static_cast<uint64_t>(c.expires_at));
        AppendLe32(&b, c.update_seq);
        AppendStr(&b, c.prompt_id, 64);
        AppendStr(&b, c.content_hash, 20);
        AppendLe32(&b, static_cast<uint32_t>(c.page_index));
        AppendLe32(&b, static_cast<uint32_t>(c.page_count));
    }
    AppendLe32(&b, static_cast<uint32_t>(expired_cards_.size()));
    for (const auto &ex : expired_cards_) {
        AppendStr(&b, ex.card_id, 64);
        AppendStr(&b, ex.source, 40);
        AppendStr(&b, ex.title, 128);
        b.push_back(static_cast<uint8_t>(ex.priority));
        AppendLe64(&b, static_cast<uint64_t>(ex.updated_at));
        AppendLe64(&b, static_cast<uint64_t>(ex.expired_at));
    }
    (void)WriteSectionFileLocked("cards_v1.bin", kMagicCards, b);
}

void Note4Store::LoadCardsLocked()
{
    std::vector<uint8_t> b;
    if (!ReadSectionFileLocked("cards_v1.bin", kMagicCards, &b)) return;
    size_t p = 0;
    uint32_t cnt = 0;
    if (!ReadLe32At(b, &p, &card_update_seq_) ||
        !ReadLe32At(b, &p, &cnt) || cnt > kMaxActiveCards) {
        return;
    }
    cards_.clear();
    for (uint32_t i = 0; i < cnt; ++i) {
        InfoCard c{};
        if (!ReadFixedStrAt(b, &p, c.card_id, sizeof(c.card_id)) ||
            !ReadFixedStrAt(b, &p, c.source, sizeof(c.source)) ||
            !ReadFixedStrAt(b, &p, c.title, sizeof(c.title)) ||
            !ReadStrAt(b, &p, &c.markdown, kMaxCardMarkdownBytes)) {
            break;
        }
        if (p + 3 > b.size()) break;
        c.priority = static_cast<CardPriority>(b[p++]);
        const uint8_t flags = b[p++];
        c.pinned = (flags & 1U) != 0;
        c.quiet_override = (flags & 2U) != 0;
        c.render_state = static_cast<RenderStage>(b[p++]);
        uint64_t cr = 0, up = 0, ex = 0;
        uint32_t pgi = 0, pgt = 1;
        if (!ReadLe64At(b, &p, &cr) ||
            !ReadLe64At(b, &p, &up) ||
            !ReadLe64At(b, &p, &ex) ||
            !ReadLe32At(b, &p, &c.update_seq) ||
            !ReadFixedStrAt(b, &p, c.prompt_id, sizeof(c.prompt_id)) ||
            !ReadFixedStrAt(b, &p, c.content_hash, sizeof(c.content_hash)) ||
            !ReadLe32At(b, &p, &pgi) ||
            !ReadLe32At(b, &p, &pgt)) {
            break;
        }
        c.created_at = static_cast<int64_t>(cr);
        c.updated_at = static_cast<int64_t>(up);
        c.expires_at = static_cast<int64_t>(ex);
        c.page_index = static_cast<int>(pgi);
        c.page_count = static_cast<int>(pgt);
        cards_.push_back(std::move(c));
    }
    uint32_t excnt = 0;
    if (ReadLe32At(b, &p, &excnt) && excnt <= kMaxExpiredCardMeta) {
        expired_cards_.clear();
        for (uint32_t i = 0; i < excnt; ++i) {
            ExpiredCardSummary ex{};
            if (!ReadFixedStrAt(b, &p, ex.card_id, sizeof(ex.card_id)) ||
                !ReadFixedStrAt(b, &p, ex.source, sizeof(ex.source)) ||
                !ReadFixedStrAt(b, &p, ex.title, sizeof(ex.title)) ||
                p + 1 > b.size()) {
                break;
            }
            ex.priority = static_cast<CardPriority>(b[p++]);
            uint64_t up = 0, exp = 0;
            if (!ReadLe64At(b, &p, &up) || !ReadLe64At(b, &p, &exp)) break;
            ex.updated_at = static_cast<int64_t>(up);
            ex.expired_at = static_cast<int64_t>(exp);
            expired_cards_.push_back(ex);
        }
    }
    SortCardsLocked();
}

void Note4Store::SavePolicyLocked()
{
    std::vector<uint8_t> b;
    b.push_back(static_cast<uint8_t>((policy_.quiet_enabled ? 1U : 0U) |
                                     (policy_.hide_stale_cards ? 2U : 0U)));
    AppendLe16(&b, policy_.quiet_start_min);
    AppendLe16(&b, policy_.quiet_end_min);
    b.push_back(static_cast<uint8_t>(policy_.quiet_min_priority));
    b.push_back(policy_.sound_priority_mask);
    AppendLe32(&b, policy_.default_card_ttl_s);
    AppendLe64(&b, static_cast<uint64_t>(policy_.snooze_until_epoch));
    (void)WriteSectionFileLocked("policy_v1.bin", kMagicPolicy, b);
}

void Note4Store::LoadPolicyLocked()
{
    std::vector<uint8_t> b;
    if (!ReadSectionFileLocked("policy_v1.bin", kMagicPolicy, &b)) return;
    size_t p = 0;
    if (b.size() < 19) return;
    const uint8_t flags = b[p++];
    policy_.quiet_enabled = (flags & 1U) != 0;
    policy_.hide_stale_cards = (flags & 2U) != 0;
    if (!ReadLe16At(b, &p, &policy_.quiet_start_min) ||
        !ReadLe16At(b, &p, &policy_.quiet_end_min) ||
        p + 2 > b.size()) {
        return;
    }
    policy_.quiet_min_priority = static_cast<CardPriority>(b[p++]);
    policy_.sound_priority_mask = b[p++];
    uint64_t snz = 0;
    if (!ReadLe32At(b, &p, &policy_.default_card_ttl_s) ||
        !ReadLe64At(b, &p, &snz)) {
        return;
    }
    policy_.snooze_until_epoch = static_cast<int64_t>(snz);
}

void Note4Store::SaveActivePromptGuardLocked()
{
    std::vector<uint8_t> b;
    b.push_back(active_prompt_.active ? 1U : 0U);
    AppendLe32(&b, active_prompt_.boot_id);
    AppendStr(&b, active_prompt_.prompt_id, 64);
    AppendLe64(&b, static_cast<uint64_t>(active_prompt_.created_at));
    (void)WriteSectionFileLocked("prompt_guard_v1.bin", kMagicPrompt, b);
}

void Note4Store::LoadAndRecoverPromptGuardLocked()
{
    std::vector<uint8_t> b;
    if (!ReadSectionFileLocked("prompt_guard_v1.bin", kMagicPrompt, &b)) return;
    size_t p = 0;
    if (b.empty()) return;
    const bool was_active = (b[p++] != 0);
    uint32_t prev_boot = 0;
    char pid[48] = {0};
    uint64_t cr = 0;
    if (!was_active ||
        !ReadLe32At(b, &p, &prev_boot) ||
        !ReadFixedStrAt(b, &p, pid, sizeof(pid)) ||
        !ReadLe64At(b, &p, &cr) ||
        pid[0] == '\0') {
        return;
    }
    /* An unconfirmed prompt was active before reboot: emit a reboot_interrupted event! */
    DeviceEvent ev{};
    CopyTrunc(ev.event_id, sizeof(ev.event_id), NextGeneratedId("ev").c_str());
    CopyTrunc(ev.type, sizeof(ev.type), "prompt_response");
    CopyTrunc(ev.prompt_id, sizeof(ev.prompt_id), pid);
    ev.selected_option_id[0] = '\0';
    ev.selected_index = -1;
    CopyTrunc(ev.source, sizeof(ev.source), "reboot_interrupted");
    ev.timestamp = static_cast<int64_t>(cr);
    ev.uptime_ms = 0;
    ev.boot_id = prev_boot;
    ev.acked = false;
    PushEventLocked(ev);
    active_prompt_ = ActivePrompt{};
    dirty_mask_ |= kDirtyPrompt;
}

PersistedPanelMeta Note4Store::LastPersistedPanel() const
{
    Lock();
    const PersistedPanelMeta copy = last_panel_;
    Unlock();
    return copy;
}

void Note4Store::RecordPanelRedrawn(const PersistedPanelMeta &meta, bool persist_to_disk)
{
    Lock();
    last_panel_ = meta;
    last_panel_.boot_id = boot_id_;
    panel_retention_ = PanelRetention::kRedrawn;
    if (persist_to_disk) {
        dirty_mask_ |= kDirtyPanel;
    }
    Unlock();
}

std::string Note4Store::NextGeneratedId(const char *prefix)
{
    Lock();
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%s-%u-%u",
                  prefix ? prefix : "id",
                  static_cast<unsigned>(boot_id_),
                  static_cast<unsigned>(id_seq_++));
    Unlock();
    return std::string(buf);
}

bool Note4Store::CheckDuplicateCommand(const CommandEnvelope &env,
                                       int64_t now_epoch,
                                       CommandOutcomeRecord *out_existing)
{
    if (!env.caller_supplied_id || env.idempotency_key[0] == '\0') {
        return false;
    }
    Lock();
    for (size_t i = outcomes_.size(); i > 0; --i) {
        CommandOutcomeRecord &r = outcomes_[i - 1];
        if (std::strcmp(r.idempotency_key, env.idempotency_key) == 0 ||
            (env.command_id[0] != '\0' && std::strcmp(r.command_id, env.command_id) == 0)) {
            if (r.expires_at > 0 && now_epoch >= kMinSyncedEpoch && now_epoch > r.expires_at &&
                r.delivery_state == DeliveryState::kExpired) {
                /* Still return the expired outcome cleanly without re-executing */
            }
            if (r.retry_hits < 65535U) ++r.retry_hits;
            dirty_mask_ |= kDirtyOutcomes;
            if (out_existing) *out_existing = r;
            Unlock();
            return true;
        }
    }
    Unlock();
    return false;
}

bool Note4Store::IsEnvelopeExpired(const CommandEnvelope &env,
                                   int64_t now_epoch,
                                   bool strict_side_effect_cmd,
                                   int64_t default_freshness_s) const
{
    if (now_epoch < kMinSyncedEpoch) {
        return false;
    }
    if (env.expires_at >= kMinSyncedEpoch && now_epoch > env.expires_at) {
        return true;
    }
    if (strict_side_effect_cmd && env.issued_at >= kMinSyncedEpoch && env.expires_at == 0) {
        if (now_epoch > env.issued_at + default_freshness_s) {
            return true;
        }
    }
    return false;
}

void Note4Store::RecordCommandOutcome(const CommandOutcomeRecord &rec)
{
    Lock();
    for (auto &existing : outcomes_) {
        if (rec.command_id[0] != '\0' && std::strcmp(existing.command_id, rec.command_id) == 0) {
            const uint16_t hits = existing.retry_hits;
            existing = rec;
            existing.boot_id = boot_id_;
            existing.retry_hits = hits;
            dirty_mask_ |= kDirtyOutcomes;
            Unlock();
            return;
        }
    }
    if (outcomes_.size() >= kMaxCommandOutcomes) {
        outcomes_.erase(outcomes_.begin());
    }
    CommandOutcomeRecord copy = rec;
    copy.boot_id = boot_id_;
    outcomes_.push_back(copy);
    dirty_mask_ |= kDirtyOutcomes;
    Unlock();
}

bool Note4Store::UpdateCommandOutcomeStage(const char *command_id,
                                           DeliveryState dstate,
                                           RenderStage rstage,
                                           const char *tx_id,
                                           int64_t now_epoch,
                                           int64_t now_ms,
                                           const char *err_code,
                                           const char *err_msg)
{
    if (!command_id || command_id[0] == '\0') return false;
    Lock();
    for (size_t i = outcomes_.size(); i > 0; --i) {
        auto &r = outcomes_[i - 1];
        if (std::strcmp(r.command_id, command_id) == 0) {
            r.delivery_state = dstate;
            r.render_stage = rstage;
            if (tx_id && tx_id[0] != '\0') {
                CopyTrunc(r.transaction_id, sizeof(r.transaction_id), tx_id);
            }
            if (now_epoch > 0) r.completed_at = now_epoch;
            if (now_ms > 0) r.completed_uptime_ms = now_ms;
            if (err_code) CopyTrunc(r.error_code, sizeof(r.error_code), err_code);
            if (err_msg) CopyTrunc(r.error_message, sizeof(r.error_message), err_msg);
            dirty_mask_ |= kDirtyOutcomes;
            Unlock();
            return true;
        }
    }
    Unlock();
    return false;
}

void Note4Store::MarkRequestAckState(const char *request_id, AckState ack_state)
{
    if (!request_id || request_id[0] == '\0') return;
    Lock();
    for (size_t i = outcomes_.size(); i > 0; --i) {
        auto &r = outcomes_[i - 1];
        if (std::strcmp(r.request_id, request_id) == 0) {
            if (r.ack_state != ack_state) {
                r.ack_state = ack_state;
                dirty_mask_ |= kDirtyOutcomes;
            }
            break;
        }
    }
    Unlock();
}

bool Note4Store::GetCommandOutcome(const char *id_or_idem, CommandOutcomeRecord *out) const
{
    if (!id_or_idem || id_or_idem[0] == '\0') return false;
    Lock();
    for (size_t i = outcomes_.size(); i > 0; --i) {
        const auto &r = outcomes_[i - 1];
        if (std::strcmp(r.command_id, id_or_idem) == 0 ||
            std::strcmp(r.idempotency_key, id_or_idem) == 0 ||
            std::strcmp(r.request_id, id_or_idem) == 0) {
            if (out) *out = r;
            Unlock();
            return true;
        }
    }
    Unlock();
    return false;
}

std::vector<CommandOutcomeRecord> Note4Store::ListRecentOutcomes(size_t limit) const
{
    Lock();
    std::vector<CommandOutcomeRecord> res;
    const size_t n = std::min(limit, outcomes_.size());
    res.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        res.push_back(outcomes_[outcomes_.size() - 1 - i]);
    }
    Unlock();
    return res;
}

void Note4Store::SetTxCompletionCallback(DisplayTxCompleteFn fn, void *user_ctx)
{
    Lock();
    tx_complete_fn_ = fn;
    tx_complete_ctx_ = user_ctx;
    Unlock();
}

DisplayTransaction Note4Store::BeginDisplayTransaction(const CommandEnvelope &env,
                                                       const char *source_cmd,
                                                       const char *title,
                                                       const char *canonical_hash,
                                                       int64_t now_epoch,
                                                       int64_t now_ms,
                                                       bool waiting_async_reply)
{
    Lock();
    DisplayTransaction tx{};
    const std::string tx_id = NextGeneratedId("tx");
    CopyTrunc(tx.transaction_id, sizeof(tx.transaction_id), tx_id.c_str());
    CopyTrunc(tx.command_id, sizeof(tx.command_id), env.command_id);
    CopyTrunc(tx.request_id, sizeof(tx.request_id), env.request_id);
    tx.session_generation = env.session_generation;
    CopyTrunc(tx.content_id, sizeof(tx.content_id),
              env.content_id[0] ? env.content_id : NextGeneratedId("cnt").c_str());
    CopyTrunc(tx.source_command, sizeof(tx.source_command), source_cmd ? source_cmd : "display");
    CopyTrunc(tx.title, sizeof(tx.title), title ? title : "");
    CopyTrunc(tx.canonical_hash, sizeof(tx.canonical_hash), canonical_hash ? canonical_hash : "");
    CopyTrunc(tx.refresh_type, sizeof(tx.refresh_type), "pending");
    CopyTrunc(tx.policy_disposition, sizeof(tx.policy_disposition), "shown_immediately");
    tx.stage = RenderStage::kAccepted;
    tx.boot_id = boot_id_;
    tx.started_at = now_epoch;
    tx.started_ms = now_ms;
    tx.waiting_async_reply = waiting_async_reply;

    if (transactions_.size() >= kMaxDisplayTransactions) {
        transactions_.erase(transactions_.begin());
    }
    transactions_.push_back(tx);
    Unlock();
    return tx;
}

void Note4Store::SupersedeInFlightTransactions(const char *newer_tx_id,
                                               int64_t now_epoch,
                                               int64_t now_ms)
{
    std::vector<DisplayTransaction> to_notify;
    DisplayTxCompleteFn cb = nullptr;
    void *ctx = nullptr;

    Lock();
    cb = tx_complete_fn_;
    ctx = tx_complete_ctx_;
    for (auto &t : transactions_) {
        if (newer_tx_id && std::strcmp(t.transaction_id, newer_tx_id) == 0) {
            continue;
        }
        if (t.stage == RenderStage::kAccepted ||
            t.stage == RenderStage::kRendered ||
            t.stage == RenderStage::kRefreshStarted) {
            t.stage = RenderStage::kSuperseded;
            CopyTrunc(t.superseded_by, sizeof(t.superseded_by), newer_tx_id ? newer_tx_id : "");
            CopyTrunc(t.error_code, sizeof(t.error_code), "superseded");
            CopyTrunc(t.error_message, sizeof(t.error_message), "superseded by newer display request");
            t.completed_at = now_epoch;
            t.completed_ms = now_ms;
            if (t.command_id[0] != '\0') {
                UpdateCommandOutcomeStage(t.command_id, DeliveryState::kExecuted,
                                          RenderStage::kSuperseded, t.transaction_id,
                                          now_epoch, now_ms, "superseded",
                                          "superseded by newer display request");
            }
            if (t.waiting_async_reply) {
                t.waiting_async_reply = false;
                to_notify.push_back(t);
            }
        }
    }
    if (newer_tx_id) {
        active_in_flight_tx_id_ = newer_tx_id;
    }
    Unlock();

    if (cb) {
        for (const auto &nt : to_notify) {
            cb(nt, ctx);
        }
    }
}

bool Note4Store::AdvanceTransactionStage(const char *tx_id,
                                         RenderStage stage,
                                         const char *refresh_type,
                                         const char *fb_hash,
                                         int page,
                                         int page_count,
                                         int64_t now_epoch,
                                         int64_t now_ms,
                                         const char *err_code,
                                         const char *err_msg)
{
    if (!tx_id || tx_id[0] == '\0') return false;
    DisplayTransaction notify_tx{};
    bool do_notify = false;
    DisplayTxCompleteFn cb = nullptr;
    void *ctx = nullptr;

    Lock();
    cb = tx_complete_fn_;
    ctx = tx_complete_ctx_;
    bool found = false;
    for (size_t i = transactions_.size(); i > 0; --i) {
        auto &t = transactions_[i - 1];
        if (std::strcmp(t.transaction_id, tx_id) == 0) {
            found = true;
            if (t.stage == RenderStage::kSuperseded) {
                break;
            }
            t.stage = stage;
            if (refresh_type && refresh_type[0] != '\0') {
                CopyTrunc(t.refresh_type, sizeof(t.refresh_type), refresh_type);
            }
            if (fb_hash && fb_hash[0] != '\0') {
                CopyTrunc(t.framebuffer_hash, sizeof(t.framebuffer_hash), fb_hash);
            }
            if (page > 0) t.page = page;
            if (page_count > 0) t.page_count = page_count;
            if (err_code) CopyTrunc(t.error_code, sizeof(t.error_code), err_code);
            if (err_msg) CopyTrunc(t.error_message, sizeof(t.error_message), err_msg);

            const bool terminal = (stage == RenderStage::kDisplayed ||
                                   stage == RenderStage::kSuperseded ||
                                   stage == RenderStage::kBlocked ||
                                   stage == RenderStage::kFailed);
            if (terminal) {
                t.completed_at = now_epoch;
                t.completed_ms = now_ms;
                if (stage == RenderStage::kFailed) {
                    ++display_tx_failures_;
                }
                if (active_in_flight_tx_id_ == tx_id) {
                    active_in_flight_tx_id_.clear();
                }
                if (t.command_id[0] != '\0') {
                    const DeliveryState ds = (stage == RenderStage::kDisplayed)
                                                 ? DeliveryState::kDisplayed
                                                 : (stage == RenderStage::kFailed)
                                                       ? DeliveryState::kRejected
                                                       : DeliveryState::kExecuted;
                    UpdateCommandOutcomeStage(t.command_id, ds, stage, t.transaction_id,
                                              now_epoch, now_ms, t.error_code, t.error_message);
                }
                if (t.waiting_async_reply) {
                    t.waiting_async_reply = false;
                    notify_tx = t;
                    do_notify = true;
                }
            }
            break;
        }
    }
    Unlock();

    if (do_notify && cb) {
        cb(notify_tx, ctx);
    }
    return found;
}

bool Note4Store::CompleteBlockedTransaction(const char *tx_id,
                                            const char *blocked_by,
                                            const char *policy_disp,
                                            int64_t now_epoch,
                                            int64_t now_ms)
{
    if (!tx_id || tx_id[0] == '\0') return false;
    DisplayTransaction notify_tx{};
    bool do_notify = false;
    DisplayTxCompleteFn cb = nullptr;
    void *ctx = nullptr;

    Lock();
    cb = tx_complete_fn_;
    ctx = tx_complete_ctx_;
    bool found = false;
    for (size_t i = transactions_.size(); i > 0; --i) {
        auto &t = transactions_[i - 1];
        if (std::strcmp(t.transaction_id, tx_id) == 0) {
            found = true;
            t.stage = RenderStage::kBlocked;
            CopyTrunc(t.refresh_type, sizeof(t.refresh_type), "none");
            CopyTrunc(t.blocked_by, sizeof(t.blocked_by), blocked_by ? blocked_by : "mode_blocked");
            if (policy_disp && policy_disp[0]) {
                CopyTrunc(t.policy_disposition, sizeof(t.policy_disposition), policy_disp);
            }
            CopyTrunc(t.error_code, sizeof(t.error_code), "display_blocked");
            CopyTrunc(t.error_message, sizeof(t.error_message),
                      blocked_by ? blocked_by : "surface blocked by active mode");
            t.completed_at = now_epoch;
            t.completed_ms = now_ms;
            if (t.command_id[0] != '\0') {
                UpdateCommandOutcomeStage(t.command_id, DeliveryState::kExecuted,
                                          RenderStage::kBlocked, t.transaction_id,
                                          now_epoch, now_ms, t.error_code, t.error_message);
            }
            if (t.waiting_async_reply) {
                t.waiting_async_reply = false;
                notify_tx = t;
                do_notify = true;
            }
            break;
        }
    }
    Unlock();

    if (do_notify && cb) {
        cb(notify_tx, ctx);
    }
    return found;
}

bool Note4Store::GetTransaction(const char *tx_id, DisplayTransaction *out) const
{
    if (!tx_id || tx_id[0] == '\0') return false;
    Lock();
    for (size_t i = transactions_.size(); i > 0; --i) {
        if (std::strcmp(transactions_[i - 1].transaction_id, tx_id) == 0) {
            if (out) *out = transactions_[i - 1];
            Unlock();
            return true;
        }
    }
    Unlock();
    return false;
}

bool Note4Store::GetLastTransaction(DisplayTransaction *out) const
{
    Lock();
    if (transactions_.empty()) {
        Unlock();
        return false;
    }
    if (out) *out = transactions_.back();
    Unlock();
    return true;
}

void Note4Store::PushEventLocked(const DeviceEvent &ev)
{
    if (events_.size() >= kMaxPendingEvents) {
        /* First evict oldest acknowledged event */
        bool evicted = false;
        for (size_t i = 0; i < events_.size(); ++i) {
            if (events_[i].acked) {
                events_.erase(events_.begin() + static_cast<std::ptrdiff_t>(i));
                evicted = true;
                break;
            }
        }
        if (!evicted) {
            /* Queue is completely full of unacknowledged events: drop oldest and record overflow */
            events_.erase(events_.begin());
            ++events_dropped_overflow_;
        }
    }
    events_.push_back(ev);
    dirty_mask_ |= kDirtyEvents;
}

bool Note4Store::StartPrompt(const ActivePrompt &prompt,
                             int64_t now_epoch,
                             int64_t now_ms,
                             bool *out_deduplicated,
                             std::string *out_err_code,
                             std::string *out_err_msg)
{
    if (out_deduplicated) *out_deduplicated = false;
    if (prompt.options.size() < 2 || prompt.options.size() > kMaxPromptOptions) {
        if (out_err_code) *out_err_code = "invalid_options";
        if (out_err_msg) *out_err_msg = "prompt requires 2 to 4 options";
        return false;
    }
    if (prompt.body.size() > kMaxPromptBodyBytes) {
        if (out_err_code) *out_err_code = "prompt_too_large";
        if (out_err_msg) *out_err_msg = "prompt body exceeds 2048 bytes";
        return false;
    }
    if (prompt.prompt_id[0] != '\0' && !ValidateSafeId(prompt.prompt_id, 47)) {
        if (out_err_code) *out_err_code = "invalid_prompt_id";
        if (out_err_msg) *out_err_msg = "prompt_id contains invalid characters";
        return false;
    }

    Lock();
    if (prompt.prompt_id[0] != '\0') {
        if (active_prompt_.active && std::strcmp(active_prompt_.prompt_id, prompt.prompt_id) == 0) {
            if (out_deduplicated) *out_deduplicated = true;
            Unlock();
            return true;
        }
        for (const auto &ev : events_) {
            if (std::strcmp(ev.type, "prompt_response") == 0 &&
                std::strcmp(ev.prompt_id, prompt.prompt_id) == 0) {
                if (out_deduplicated) *out_deduplicated = true;
                Unlock();
                return true;
            }
        }
    }

    /* If a previous prompt was still open, resolve it as superseded before showing the new one */
    if (active_prompt_.active) {
        DeviceEvent prev_ev{};
        (void)ResolveActivePrompt("superseded", -1, now_epoch, now_ms, &prev_ev);
    }

    active_prompt_ = prompt;
    active_prompt_.active = true;
    if (active_prompt_.prompt_id[0] == '\0') {
        CopyTrunc(active_prompt_.prompt_id, sizeof(active_prompt_.prompt_id),
                  NextGeneratedId("prm").c_str());
    }
    active_prompt_.boot_id = boot_id_;
    active_prompt_.created_at = now_epoch;
    active_prompt_.created_ms = now_ms;
    if (active_prompt_.default_index < 0 ||
        active_prompt_.default_index >= static_cast<int>(active_prompt_.options.size())) {
        active_prompt_.default_index = 0;
    }
    active_prompt_.selected_index = active_prompt_.default_index;
    active_prompt_.deadline_ms = (active_prompt_.timeout_s > 0)
                                     ? (now_ms + static_cast<int64_t>(active_prompt_.timeout_s) * 1000LL)
                                     : 0;
    dirty_mask_ |= kDirtyPrompt;
    Unlock();
    return true;
}

bool Note4Store::HasActivePrompt() const
{
    Lock();
    const bool a = active_prompt_.active;
    Unlock();
    return a;
}

ActivePrompt Note4Store::GetActivePrompt() const
{
    Lock();
    const ActivePrompt p = active_prompt_;
    Unlock();
    return p;
}

bool Note4Store::MovePromptSelection(int delta, int *out_new_index)
{
    Lock();
    if (!active_prompt_.active || active_prompt_.options.empty()) {
        Unlock();
        return false;
    }
    const int n = static_cast<int>(active_prompt_.options.size());
    int next = (active_prompt_.selected_index + delta) % n;
    if (next < 0) next += n;
    active_prompt_.selected_index = next;
    if (out_new_index) *out_new_index = next;
    Unlock();
    return true;
}

bool Note4Store::ResolveActivePrompt(const char *source,
                                     int chosen_index,
                                     int64_t now_epoch,
                                     int64_t now_ms,
                                     DeviceEvent *out_event)
{
    Lock();
    if (!active_prompt_.active) {
        Unlock();
        return false;
    }
    DeviceEvent ev{};
    CopyTrunc(ev.event_id, sizeof(ev.event_id), NextGeneratedId("ev").c_str());
    CopyTrunc(ev.type, sizeof(ev.type), "prompt_response");
    CopyTrunc(ev.prompt_id, sizeof(ev.prompt_id), active_prompt_.prompt_id);
    CopyTrunc(ev.source, sizeof(ev.source), source ? source : "button_ok");
    if (chosen_index >= 0 && chosen_index < static_cast<int>(active_prompt_.options.size())) {
        ev.selected_index = chosen_index;
        CopyTrunc(ev.selected_option_id, sizeof(ev.selected_option_id),
                  active_prompt_.options[static_cast<size_t>(chosen_index)].id);
        CopyTrunc(ev.selected_label, sizeof(ev.selected_label),
                  active_prompt_.options[static_cast<size_t>(chosen_index)].label);
    } else {
        ev.selected_index = -1;
        ev.selected_option_id[0] = '\0';
        ev.selected_label[0] = '\0';
    }
    ev.timestamp = now_epoch;
    ev.uptime_ms = now_ms;
    ev.boot_id = boot_id_;
    ev.acked = false;
    ev.delivery_count = 0;

    PushEventLocked(ev);
    active_prompt_.active = false;
    dirty_mask_ |= kDirtyPrompt;
    if (out_event) *out_event = ev;
    Unlock();
    return true;
}

bool Note4Store::CheckPromptTimeout(int64_t now_epoch, int64_t now_ms, DeviceEvent *out_event)
{
    Lock();
    if (!active_prompt_.active || active_prompt_.deadline_ms <= 0 || now_ms < active_prompt_.deadline_ms) {
        Unlock();
        return false;
    }
    int chosen = -1;
    const char *src = "timeout_expire";
    if (active_prompt_.timeout_action == PromptTimeoutAction::kSelectDefault) {
        chosen = active_prompt_.default_index;
        src = "timeout_default";
    } else if (active_prompt_.timeout_action == PromptTimeoutAction::kDismiss) {
        chosen = -1;
        src = "timeout_dismiss";
    }
    const bool ok = ResolveActivePrompt(src, chosen, now_epoch, now_ms, out_event);
    Unlock();
    return ok;
}

DeviceEvent Note4Store::EnqueueMemoToggleEvent(int checkbox_index,
                                               bool old_checked,
                                               bool new_checked,
                                               const std::string &line_text,
                                               int64_t now_epoch,
                                               int64_t now_ms)
{
    Lock();
    DeviceEvent ev{};
    CopyTrunc(ev.event_id, sizeof(ev.event_id), NextGeneratedId("ev").c_str());
    CopyTrunc(ev.type, sizeof(ev.type), "memo_checkbox_toggled");
    CopyTrunc(ev.source, sizeof(ev.source), "button_ok");
    ev.checkbox_index = checkbox_index;
    ev.old_checked = old_checked;
    ev.new_checked = new_checked;
    const uint64_t h = Hash64Fnv1a(line_text.data(), line_text.size());
    FormatHash64Hex(h, ev.item_hash);
    CopyTrunc(ev.item_preview, sizeof(ev.item_preview), line_text.c_str());
    ev.timestamp = now_epoch;
    ev.uptime_ms = now_ms;
    ev.boot_id = boot_id_;
    ev.acked = false;
    ev.delivery_count = 0;

    PushEventLocked(ev);
    Unlock();
    return ev;
}

std::vector<DeviceEvent> Note4Store::PollEvents(size_t limit, bool include_acked)
{
    Lock();
    std::vector<DeviceEvent> out;
    for (auto &e : events_) {
        if (!include_acked && e.acked) continue;
        if (!e.acked && e.delivery_count < 65535U) {
            ++e.delivery_count;
            dirty_mask_ |= kDirtyEvents;
        }
        out.push_back(e);
        if (out.size() >= limit) break;
    }
    Unlock();
    return out;
}

size_t Note4Store::AckEvents(const std::vector<std::string> &event_ids, bool ack_all_up_to_last)
{
    Lock();
    size_t acked_now = 0;
    if (ack_all_up_to_last && event_ids.size() == 1) {
        const std::string &target = event_ids[0];
        bool seen = false;
        for (const auto &e : events_) {
            if (target == e.event_id) {
                seen = true;
                break;
            }
        }
        if (seen) {
            for (auto &e : events_) {
                if (!e.acked) {
                    e.acked = true;
                    ++acked_now;
                }
                if (target == e.event_id) break;
            }
        }
    } else {
        for (const auto &id : event_ids) {
            for (auto &e : events_) {
                if (id == e.event_id && !e.acked) {
                    e.acked = true;
                    ++acked_now;
                }
            }
        }
    }
    if (acked_now > 0) {
        dirty_mask_ |= kDirtyEvents;
    }
    Unlock();
    return acked_now;
}

NotificationPolicy Note4Store::GetPolicy() const
{
    Lock();
    const NotificationPolicy p = policy_;
    Unlock();
    return p;
}

void Note4Store::SetPolicy(const NotificationPolicy &pol)
{
    Lock();
    policy_ = pol;
    if (policy_.quiet_start_min >= 1440) policy_.quiet_start_min %= 1440;
    if (policy_.quiet_end_min >= 1440) policy_.quiet_end_min %= 1440;
    dirty_mask_ |= kDirtyPolicy;
    Unlock();
}

bool Note4Store::IsQuietHoursActive(int64_t now_epoch, int tz_offset_min) const
{
    if (now_epoch < kMinSyncedEpoch) return false;
    Lock();
    const NotificationPolicy p = policy_;
    Unlock();
    if (!p.quiet_enabled || p.quiet_start_min == p.quiet_end_min) {
        return false;
    }
    const time_t local_ep = static_cast<time_t>(now_epoch) + static_cast<time_t>(tz_offset_min) * 60;
    struct tm tmv{};
    gmtime_r(&local_ep, &tmv);
    const int cur_min = tmv.tm_hour * 60 + tmv.tm_min;
    if (p.quiet_start_min < p.quiet_end_min) {
        return cur_min >= p.quiet_start_min && cur_min < p.quiet_end_min;
    }
    return cur_min >= p.quiet_start_min || cur_min < p.quiet_end_min;
}

bool Note4Store::IsSnoozed(int64_t now_epoch) const
{
    if (now_epoch < kMinSyncedEpoch) return false;
    Lock();
    const int64_t until = policy_.snooze_until_epoch;
    Unlock();
    return until > now_epoch;
}

std::string Note4Store::EvaluateCardPolicyDisposition(CardPriority prio,
                                                      bool quiet_override,
                                                      bool force_show,
                                                      int64_t now_epoch,
                                                      int tz_offset_min,
                                                      bool *out_allow_interrupt) const
{
    Lock();
    const NotificationPolicy p = policy_;
    Unlock();

    if (quiet_override || force_show) {
        if (out_allow_interrupt) *out_allow_interrupt = true;
        return "shown_immediately";
    }
    if (IsSnoozed(now_epoch) && prio < CardPriority::kUrgent) {
        if (out_allow_interrupt) *out_allow_interrupt = false;
        return "deferred_snoozed";
    }
    if (IsQuietHoursActive(now_epoch, tz_offset_min) && prio < p.quiet_min_priority) {
        if (out_allow_interrupt) *out_allow_interrupt = false;
        return "deferred_quiet_hours";
    }
    if (out_allow_interrupt) *out_allow_interrupt = true;
    return "shown_immediately";
}

void Note4Store::SortCardsLocked()
{
    std::sort(cards_.begin(), cards_.end(), [](const InfoCard &a, const InfoCard &b) {
        if (a.pinned != b.pinned) return a.pinned > b.pinned;
        if (a.priority != b.priority) {
            return static_cast<int>(a.priority) > static_cast<int>(b.priority);
        }
        if (a.updated_at != b.updated_at) return a.updated_at > b.updated_at;
        return a.update_seq > b.update_seq;
    });
}

size_t Note4Store::PurgeExpiredCards(int64_t now_epoch)
{
    if (now_epoch < kMinSyncedEpoch) return 0;
    Lock();
    size_t purged = 0;
    auto it = cards_.begin();
    while (it != cards_.end()) {
        if (it->expires_at >= kMinSyncedEpoch && now_epoch > it->expires_at) {
            ExpiredCardSummary ex{};
            CopyTrunc(ex.card_id, sizeof(ex.card_id), it->card_id);
            CopyTrunc(ex.source, sizeof(ex.source), it->source);
            CopyTrunc(ex.title, sizeof(ex.title), it->title);
            ex.priority = it->priority;
            ex.updated_at = it->updated_at;
            ex.expired_at = now_epoch;
            if (expired_cards_.size() >= kMaxExpiredCardMeta) {
                expired_cards_.erase(expired_cards_.begin());
            }
            expired_cards_.push_back(ex);
            it = cards_.erase(it);
            ++purged;
        } else {
            ++it;
        }
    }
    /* Garbage-collect expired tombstones older than 2 hours */
    auto eit = expired_cards_.begin();
    while (eit != expired_cards_.end()) {
        if (eit->expired_at >= kMinSyncedEpoch && now_epoch > eit->expired_at + 7200) {
            eit = expired_cards_.erase(eit);
            dirty_mask_ |= kDirtyCards;
        } else {
            ++eit;
        }
    }
    if (purged > 0) {
        SortCardsLocked();
        dirty_mask_ |= kDirtyCards;
    }
    Unlock();
    return purged;
}

bool Note4Store::UpsertCard(const InfoCard &input,
                            int64_t now_epoch,
                            bool *out_created,
                            InfoCard *out_stored,
                            std::string *out_err_code,
                            std::string *out_err_msg)
{
    if (!ValidateSafeId(input.card_id, 47)) {
        if (out_err_code) *out_err_code = "invalid_card_id";
        if (out_err_msg) *out_err_msg = "card_id must be 1..47 chars of [A-Za-z0-9._:-]";
        return false;
    }
    if (input.markdown.empty()) {
        if (out_err_code) *out_err_code = "invalid_args";
        if (out_err_msg) *out_err_msg = "card markdown cannot be empty";
        return false;
    }
    if (input.markdown.size() > kMaxCardMarkdownBytes) {
        if (out_err_code) *out_err_code = "card_too_large";
        if (out_err_msg) *out_err_msg = "card markdown exceeds 16 KB limit";
        return false;
    }
    if (input.expires_at >= kMinSyncedEpoch && now_epoch >= kMinSyncedEpoch &&
        now_epoch > input.expires_at) {
        if (out_err_code) *out_err_code = "card_already_expired";
        if (out_err_msg) *out_err_msg = "card expires_at is already in the past";
        return false;
    }

    Lock();
    PurgeExpiredCards(now_epoch);

    int existing_idx = -1;
    size_t total_other_bytes = 0;
    for (size_t i = 0; i < cards_.size(); ++i) {
        if (std::strcmp(cards_[i].card_id, input.card_id) == 0) {
            existing_idx = static_cast<int>(i);
        } else {
            total_other_bytes += cards_[i].markdown.size();
        }
    }

    if (existing_idx < 0 && cards_.size() >= kMaxActiveCards) {
        Unlock();
        if (out_err_code) *out_err_code = "card_store_full";
        if (out_err_msg) *out_err_msg = "card stack reached maximum of 24 active cards";
        return false;
    }
    if (total_other_bytes + input.markdown.size() > kMaxTotalCardBytes) {
        Unlock();
        if (out_err_code) *out_err_code = "card_store_full";
        if (out_err_msg) *out_err_msg = "card stack reached 160 KB storage limit";
        return false;
    }

    InfoCard c = input;
    if (c.expires_at == 0 && policy_.default_card_ttl_s > 0 &&
        !c.pinned && now_epoch >= kMinSyncedEpoch) {
        c.expires_at = now_epoch + static_cast<int64_t>(policy_.default_card_ttl_s);
    }
    uint64_t h = Hash64Fnv1a(c.title, std::strlen(c.title));
    h = Hash64Fnv1a(c.markdown.data(), c.markdown.size(), h);
    FormatHash64Hex(h, c.content_hash);
    c.updated_at = now_epoch;
    c.update_seq = card_update_seq_++;

    if (existing_idx >= 0) {
        c.created_at = cards_[static_cast<size_t>(existing_idx)].created_at;
        cards_[static_cast<size_t>(existing_idx)] = c;
        if (out_created) *out_created = false;
    } else {
        c.created_at = now_epoch;
        /* Remove any expired tombstone with the same card_id */
        expired_cards_.erase(
            std::remove_if(expired_cards_.begin(), expired_cards_.end(),
                           [&](const ExpiredCardSummary &ex) {
                               return std::strcmp(ex.card_id, c.card_id) == 0;
                           }),
            expired_cards_.end());
        cards_.push_back(c);
        if (out_created) *out_created = true;
    }
    SortCardsLocked();
    dirty_mask_ |= kDirtyCards;
    if (out_stored) *out_stored = c;
    Unlock();
    return true;
}

bool Note4Store::UpdateCardPageState(const char *card_id,
                                     int page_index,
                                     int page_count,
                                     RenderStage rstate)
{
    if (!card_id || card_id[0] == '\0') return false;
    Lock();
    for (auto &c : cards_) {
        if (std::strcmp(c.card_id, card_id) == 0) {
            c.page_index = page_index;
            c.page_count = std::max(1, page_count);
            c.render_state = rstate;
            dirty_mask_ |= kDirtyCards;
            Unlock();
            return true;
        }
    }
    Unlock();
    return false;
}

bool Note4Store::GetCard(const char *card_id, InfoCard *out) const
{
    if (!card_id || card_id[0] == '\0') return false;
    Lock();
    for (const auto &c : cards_) {
        if (std::strcmp(c.card_id, card_id) == 0) {
            if (out) *out = c;
            Unlock();
            return true;
        }
    }
    Unlock();
    return false;
}

std::vector<InfoCard> Note4Store::ListActiveCards(int64_t now_epoch, const char *source_filter)
{
    Lock();
    PurgeExpiredCards(now_epoch);
    std::vector<InfoCard> out;
    for (const auto &c : cards_) {
        if (source_filter && source_filter[0] != '\0' && std::strcmp(c.source, source_filter) != 0) {
            continue;
        }
        out.push_back(c);
    }
    Unlock();
    return out;
}

std::vector<ExpiredCardSummary> Note4Store::ListExpiredCards() const
{
    Lock();
    const std::vector<ExpiredCardSummary> out = expired_cards_;
    Unlock();
    return out;
}

bool Note4Store::RemoveCard(const char *card_id, bool *out_was_pinned)
{
    if (!card_id || card_id[0] == '\0') return false;
    Lock();
    for (size_t i = 0; i < cards_.size(); ++i) {
        if (std::strcmp(cards_[i].card_id, card_id) == 0) {
            if (out_was_pinned) *out_was_pinned = cards_[i].pinned;
            cards_.erase(cards_.begin() + static_cast<std::ptrdiff_t>(i));
            dirty_mask_ |= kDirtyCards;
            Unlock();
            return true;
        }
    }
    Unlock();
    return false;
}

size_t Note4Store::ClearCards(const char *source_filter,
                              bool include_pinned,
                              size_t *out_skipped_pinned)
{
    Lock();
    size_t removed = 0;
    size_t skipped = 0;
    auto it = cards_.begin();
    while (it != cards_.end()) {
        const bool match_src = (!source_filter || source_filter[0] == '\0' ||
                                std::strcmp(it->source, source_filter) == 0);
        if (!match_src) {
            ++it;
            continue;
        }
        if (it->pinned && !include_pinned) {
            ++skipped;
            ++it;
            continue;
        }
        it = cards_.erase(it);
        ++removed;
    }
    if (removed > 0) {
        dirty_mask_ |= kDirtyCards;
    }
    if (out_skipped_pinned) *out_skipped_pinned = skipped;
    Unlock();
    return removed;
}

bool Note4Store::TopCard(int64_t now_epoch, InfoCard *out)
{
    Lock();
    PurgeExpiredCards(now_epoch);
    if (cards_.empty()) {
        Unlock();
        return false;
    }
    if (out) *out = cards_.front();
    Unlock();
    return true;
}

bool Note4Store::ShouldNewCardReplaceVisible(const InfoCard &candidate,
                                             const char *visible_card_id,
                                             bool explicit_show_now,
                                             int64_t now_epoch) const
{
    if (explicit_show_now) return true;
    if (!visible_card_id || visible_card_id[0] == '\0') return true;
    if (std::strcmp(candidate.card_id, visible_card_id) == 0) return true;

    Lock();
    for (const auto &v : cards_) {
        if (std::strcmp(v.card_id, visible_card_id) == 0) {
            if (v.expires_at >= kMinSyncedEpoch && now_epoch >= kMinSyncedEpoch &&
                now_epoch > v.expires_at) {
                Unlock();
                return true;
            }
            if (v.pinned && !candidate.pinned) {
                Unlock();
                return false;
            }
            if (static_cast<int>(v.priority) > static_cast<int>(candidate.priority) && !candidate.pinned) {
                Unlock();
                return false;
            }
            Unlock();
            return true;
        }
    }
    Unlock();
    return true;
}

void Note4Store::NoteRendererAllocFailure()
{
    Lock();
    ++renderer_alloc_failures_;
    Unlock();
}

StoreStats Note4Store::GetStats(int64_t now_epoch)
{
    Lock();
    PurgeExpiredCards(now_epoch);
    StoreStats st{};
    st.boot_id = boot_id_;
    st.schema_version = kStoreSchemaVersion;
    st.active_cards = cards_.size();
    st.expired_cards = expired_cards_.size();
    size_t used = 0;
    for (const auto &c : cards_) used += c.markdown.size();
    st.card_bytes_used = used;
    st.card_bytes_max = kMaxTotalCardBytes;
    size_t unacked = 0;
    for (const auto &e : events_) {
        if (!e.acked) ++unacked;
    }
    st.pending_events_unacked = unacked;
    st.pending_events_total = events_.size();
    st.events_max = kMaxPendingEvents;
    st.events_dropped_overflow = events_dropped_overflow_;
    st.outcomes_count = outcomes_.size();
    st.outcomes_max = kMaxCommandOutcomes;
    st.display_tx_failures = display_tx_failures_;
    st.renderer_alloc_failures = renderer_alloc_failures_;
    st.store_recoveries = store_recoveries_;
    st.store_write_errors = store_write_errors_;
    st.panel_retention = panel_retention_;
    Unlock();
    return st;
}

}  // namespace note4
