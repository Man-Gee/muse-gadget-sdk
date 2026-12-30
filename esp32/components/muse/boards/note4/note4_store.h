/*
 * ZecTrix NOTE4 Crash-Safe Persistent State, Command Outcome Ledger,
 * Display Transaction Engine, Interactive Prompts, Pending Event Queue,
 * Persistent Card Stack & Quiet-Hours Notification Policy (Schema v1).
 */
#ifndef NOTE4_STORE_H_
#define NOTE4_STORE_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace note4 {

constexpr uint16_t kStoreSchemaVersion = 1;

constexpr size_t kMaxCommandOutcomes = 64;
constexpr size_t kMaxDisplayTransactions = 16;
constexpr size_t kMaxPendingEvents = 32;
constexpr size_t kMaxActiveCards = 24;
constexpr size_t kMaxExpiredCardMeta = 8;
constexpr size_t kMaxCardMarkdownBytes = 16384;
constexpr size_t kMaxTotalCardBytes = 163840; /* 160 KB bounded store budget */
constexpr size_t kMaxPromptBodyBytes = 2048;
constexpr size_t kMaxPromptOptions = 4;

enum class DeliveryState : uint8_t {
    kNotSent = 0,
    kQueued,
    kSentUnacknowledged,
    kReceived,
    kAccepted,
    kRejected,
    kExecuted,
    kDisplayed,
    kExpired,
    kUnknown,
    kNotReceived,
};

enum class RenderStage : uint8_t {
    kNone = 0,
    kAccepted,
    kRendered,
    kRefreshStarted,
    kDisplayed,
    kSuperseded,
    kBlocked,
    kFailed,
};

enum class AckState : uint8_t {
    kPending = 0,
    kQueued,
    kSent,
    kDroppedStaleSession,
    kNotApplicable,
};

enum class PanelRetention : uint8_t {
    kUnknown = 0,
    kRetainedFromBeforeReboot,
    kRedrawn,
};

enum class CardPriority : uint8_t {
    kLow = 0,
    kNormal = 1,
    kHigh = 2,
    kUrgent = 3,
};

enum class PromptTimeoutAction : uint8_t {
    kSelectDefault = 0,
    kDismiss = 1,
    kExpire = 2,
};

const char *DeliveryStateName(DeliveryState s);
const char *RenderStageName(RenderStage s);
const char *AckStateName(AckState s);
const char *PanelRetentionName(PanelRetention r);
const char *CardPriorityName(CardPriority p);
bool ParseCardPriority(const char *s, CardPriority *out);
const char *PromptTimeoutActionName(PromptTimeoutAction a);
bool ParsePromptTimeoutAction(const char *s, PromptTimeoutAction *out);

/* Security & deterministic hashing helpers */
bool ValidateSafeId(const char *id, size_t max_len = 48);
std::string SanitizeSafeId(const char *raw, const char *fallback_prefix, uint32_t seq);
uint64_t Hash64Fnv1a(const void *data, size_t len, uint64_t seed = 14695981039346656037ULL);
void FormatHash64Hex(uint64_t h, char out_hex[17]);
uint32_t ComputeCrc32(const void *data, size_t len);

/* Framebuffer chunk / RLE + Base64 encoding for display.get_framebuffer */
std::vector<uint8_t> PackBitsRleEncode(const uint8_t *src, size_t len);
std::vector<uint8_t> PackBitsRleDecode(const uint8_t *src, size_t len, size_t max_out = 65536);
std::string Base64Encode(const uint8_t *src, size_t len);

struct CommandEnvelope {
    char command_id[48] = {0};
    char idempotency_key[48] = {0};
    char content_id[48] = {0};
    char request_id[48] = {0};
    uint64_t session_generation = 0;
    int64_t issued_at = 0;
    int64_t expires_at = 0;
    bool caller_supplied_id = false;
    bool queued_store_forward = false;
};

struct CommandOutcomeRecord {
    char command_id[48] = {0};
    char idempotency_key[48] = {0};
    char request_id[48] = {0};
    char command[36] = {0};
    char content_id[48] = {0};
    char transaction_id[40] = {0};
    char content_hash[17] = {0};
    char error_code[32] = {0};
    char error_message[96] = {0};
    DeliveryState delivery_state = DeliveryState::kReceived;
    RenderStage render_stage = RenderStage::kNone;
    AckState ack_state = AckState::kPending;
    uint32_t boot_id = 0;
    uint64_t session_generation = 0;
    int64_t issued_at = 0;
    int64_t expires_at = 0;
    int64_t received_at = 0;
    int64_t completed_at = 0;
    int64_t received_uptime_ms = 0;
    int64_t completed_uptime_ms = 0;
    bool arrived_late = false;
    bool queued_store_forward = false;
    uint16_t retry_hits = 0;
};

struct DisplayTransaction {
    char transaction_id[40] = {0};
    char command_id[48] = {0};
    char request_id[48] = {0};
    uint64_t session_generation = 0;
    char content_id[48] = {0};
    char source_command[36] = {0};
    char title[96] = {0};
    char canonical_hash[17] = {0};
    char framebuffer_hash[17] = {0};
    char refresh_type[24] = {0};
    char superseded_by[40] = {0};
    char blocked_by[32] = {0};
    char policy_disposition[28] = {0};
    char error_code[32] = {0};
    char error_message[96] = {0};
    RenderStage stage = RenderStage::kAccepted;
    uint32_t boot_id = 0;
    int64_t started_at = 0;
    int64_t completed_at = 0;
    int64_t started_ms = 0;
    int64_t completed_ms = 0;
    int page = 1;
    int page_count = 1;
    bool waiting_async_reply = false;
};

struct PersistedPanelMeta {
    uint32_t boot_id = 0;
    int rotation_deg = 0;
    char surface_type[24] = {0};
    char content_id[48] = {0};
    char title[96] = {0};
    char source_command[36] = {0};
    char canonical_hash[17] = {0};
    char framebuffer_hash[17] = {0};
    char last_transaction_id[40] = {0};
    int page = 1;
    int page_count = 1;
    int64_t updated_at = 0;
};

struct PromptOption {
    char id[32] = {0};
    char label[80] = {0};
};

struct ActivePrompt {
    bool active = false;
    char prompt_id[48] = {0};
    char command_id[48] = {0};
    char transaction_id[40] = {0};
    char title[96] = {0};
    std::string body;
    std::vector<PromptOption> options;
    int default_index = 0;
    int selected_index = 0;
    int timeout_s = 120;
    PromptTimeoutAction timeout_action = PromptTimeoutAction::kSelectDefault;
    uint32_t boot_id = 0;
    int64_t created_at = 0;
    int64_t created_ms = 0;
    int64_t deadline_ms = 0;
};

struct DeviceEvent {
    char event_id[40] = {0};
    char type[28] = {0}; /* "prompt_response" | "memo_checkbox_toggled" */
    char prompt_id[48] = {0};
    char selected_option_id[32] = {0};
    char selected_label[80] = {0};
    int selected_index = -1;
    char source[24] = {0}; /* "button_ok", "timeout_default", "timeout_dismiss", "timeout_expire", "mode_switch", "menu_dismissed", "reboot_interrupted" */
    int checkbox_index = -1;
    bool old_checked = false;
    bool new_checked = false;
    char item_hash[17] = {0};
    char item_preview[48] = {0};
    int64_t timestamp = 0;
    int64_t uptime_ms = 0;
    uint32_t boot_id = 0;
    bool acked = false;
    uint16_t delivery_count = 0;
};

struct InfoCard {
    char card_id[48] = {0};
    char source[32] = {0};
    char title[96] = {0};
    std::string markdown;
    CardPriority priority = CardPriority::kNormal;
    int64_t created_at = 0;
    int64_t updated_at = 0;
    int64_t expires_at = 0; /* 0 = no expiry */
    uint32_t update_seq = 0;
    bool pinned = false;
    bool quiet_override = false;
    char prompt_id[48] = {0};
    char content_hash[17] = {0};
    RenderStage render_state = RenderStage::kAccepted;
    int page_index = 0;
    int page_count = 1;
};

struct ExpiredCardSummary {
    char card_id[48] = {0};
    char source[32] = {0};
    char title[96] = {0};
    CardPriority priority = CardPriority::kNormal;
    int64_t updated_at = 0;
    int64_t expired_at = 0;
};

struct NotificationPolicy {
    bool quiet_enabled = false;
    uint16_t quiet_start_min = 23 * 60; /* 23:00 local */
    uint16_t quiet_end_min = 7 * 60;    /* 07:00 local */
    CardPriority quiet_min_priority = CardPriority::kUrgent;
    uint8_t sound_priority_mask = 0x00; /* Default 0: cards never play unexpected sound */
    uint32_t default_card_ttl_s = 0;    /* 0 = persistent until removed */
    bool hide_stale_cards = true;
    int64_t snooze_until_epoch = 0;
};

struct StoreStats {
    uint32_t boot_id = 0;
    uint16_t schema_version = kStoreSchemaVersion;
    size_t active_cards = 0;
    size_t expired_cards = 0;
    size_t card_bytes_used = 0;
    size_t card_bytes_max = kMaxTotalCardBytes;
    size_t pending_events_unacked = 0;
    size_t pending_events_total = 0;
    size_t events_max = kMaxPendingEvents;
    uint32_t events_dropped_overflow = 0;
    size_t outcomes_count = 0;
    size_t outcomes_max = kMaxCommandOutcomes;
    uint32_t display_tx_failures = 0;
    uint32_t renderer_alloc_failures = 0;
    uint32_t store_recoveries = 0;
    uint32_t store_write_errors = 0;
    PanelRetention panel_retention = PanelRetention::kUnknown;
};

/* Callback invoked when a pending display transaction finishes (displayed/superseded/blocked/failed) */
typedef void (*DisplayTxCompleteFn)(const DisplayTransaction &tx, void *user_ctx);

class Note4Store {
public:
    Note4Store();
    ~Note4Store();

    /* Initializes directory, increments/loads boot_id, loads all schema-v1 stores with CRC recovery */
    bool Init(const std::string &state_dir, uint32_t explicit_boot_id = 0);

    /* Flushes any dirty stores atomically via .tmp -> rename (call from internal-SRAM worker task) */
    bool FlushDirtyToDisk();
    bool HasDirtyStores() const;

    uint32_t BootId() const { return boot_id_; }
    PanelRetention GetPanelRetention() const { return panel_retention_; }
    PersistedPanelMeta LastPersistedPanel() const;
    void RecordPanelRedrawn(const PersistedPanelMeta &meta, bool persist_to_disk = true);

    /* ---- P0.0 Command Envelope, Deduplication & Outcome Ledger ---- */
    std::string NextGeneratedId(const char *prefix);
    bool CheckDuplicateCommand(const CommandEnvelope &env,
                               int64_t now_epoch,
                               CommandOutcomeRecord *out_existing);
    bool IsEnvelopeExpired(const CommandEnvelope &env,
                           int64_t now_epoch,
                           bool strict_side_effect_cmd,
                           int64_t default_freshness_s = 120) const;
    void RecordCommandOutcome(const CommandOutcomeRecord &rec);
    bool UpdateCommandOutcomeStage(const char *command_id,
                                   DeliveryState dstate,
                                   RenderStage rstage,
                                   const char *tx_id,
                                   int64_t now_epoch,
                                   int64_t now_ms,
                                   const char *err_code = nullptr,
                                   const char *err_msg = nullptr);
    void MarkRequestAckState(const char *request_id, AckState ack_state);
    bool GetCommandOutcome(const char *id_or_idem, CommandOutcomeRecord *out) const;
    std::vector<CommandOutcomeRecord> ListRecentOutcomes(size_t limit = 16) const;

    /* ---- P0.1 Display Transaction State Machine ---- */
    void SetTxCompletionCallback(DisplayTxCompleteFn fn, void *user_ctx);
    DisplayTransaction BeginDisplayTransaction(const CommandEnvelope &env,
                                               const char *source_cmd,
                                               const char *title,
                                               const char *canonical_hash,
                                               int64_t now_epoch,
                                               int64_t now_ms,
                                               bool waiting_async_reply);
    void SupersedeInFlightTransactions(const char *newer_tx_id,
                                       int64_t now_epoch,
                                       int64_t now_ms);
    bool AdvanceTransactionStage(const char *tx_id,
                                 RenderStage stage,
                                 const char *refresh_type,
                                 const char *fb_hash,
                                 int page,
                                 int page_count,
                                 int64_t now_epoch,
                                 int64_t now_ms,
                                 const char *err_code = nullptr,
                                 const char *err_msg = nullptr);
    bool CompleteBlockedTransaction(const char *tx_id,
                                    const char *blocked_by,
                                    const char *policy_disp,
                                    int64_t now_epoch,
                                    int64_t now_ms);
    bool GetTransaction(const char *tx_id, DisplayTransaction *out) const;
    bool GetLastTransaction(DisplayTransaction *out) const;

    /* ---- P0.2 Interactive Prompts & Persistent Event Queue ---- */
    bool StartPrompt(const ActivePrompt &prompt,
                     int64_t now_epoch,
                     int64_t now_ms,
                     bool *out_deduplicated,
                     std::string *out_err_code,
                     std::string *out_err_msg);
    bool HasActivePrompt() const;
    ActivePrompt GetActivePrompt() const;
    bool MovePromptSelection(int delta, int *out_new_index);
    bool ResolveActivePrompt(const char *source,
                             int chosen_index,
                             int64_t now_epoch,
                             int64_t now_ms,
                             DeviceEvent *out_event);
    bool CheckPromptTimeout(int64_t now_epoch, int64_t now_ms, DeviceEvent *out_event);

    DeviceEvent EnqueueMemoToggleEvent(int checkbox_index,
                                       bool old_checked,
                                       bool new_checked,
                                       const std::string &line_text,
                                       int64_t now_epoch,
                                       int64_t now_ms);
    std::vector<DeviceEvent> PollEvents(size_t limit = 16, bool include_acked = false);
    size_t AckEvents(const std::vector<std::string> &event_ids, bool ack_all_up_to_last = false);

    /* ---- P0.3 Persistent Card Stack & P1.1 Quiet-Hours Policy ---- */
    NotificationPolicy GetPolicy() const;
    void SetPolicy(const NotificationPolicy &pol);
    bool IsQuietHoursActive(int64_t now_epoch, int tz_offset_min) const;
    bool IsSnoozed(int64_t now_epoch) const;
    std::string EvaluateCardPolicyDisposition(CardPriority prio,
                                              bool quiet_override,
                                              bool force_show,
                                              int64_t now_epoch,
                                              int tz_offset_min,
                                              bool *out_allow_interrupt) const;

    size_t PurgeExpiredCards(int64_t now_epoch);
    bool UpsertCard(const InfoCard &input,
                    int64_t now_epoch,
                    bool *out_created,
                    InfoCard *out_stored,
                    std::string *out_err_code,
                    std::string *out_err_msg);
    bool UpdateCardPageState(const char *card_id,
                             int page_index,
                             int page_count,
                             RenderStage rstate);
    bool GetCard(const char *card_id, InfoCard *out) const;
    std::vector<InfoCard> ListActiveCards(int64_t now_epoch, const char *source_filter = nullptr);
    std::vector<ExpiredCardSummary> ListExpiredCards() const;
    bool RemoveCard(const char *card_id, bool *out_was_pinned = nullptr);
    size_t ClearCards(const char *source_filter, bool include_pinned, size_t *out_skipped_pinned = nullptr);
    bool TopCard(int64_t now_epoch, InfoCard *out);
    bool ShouldNewCardReplaceVisible(const InfoCard &candidate,
                                     const char *visible_card_id,
                                     bool explicit_show_now,
                                     int64_t now_epoch) const;

    /* Diagnostics & Failure Counters */
    void NoteRendererAllocFailure();
    StoreStats GetStats(int64_t now_epoch);

private:
    enum DirtyBits : uint32_t {
        kDirtyPanel    = 1u << 0,
        kDirtyOutcomes = 1u << 1,
        kDirtyEvents   = 1u << 2,
        kDirtyCards    = 1u << 3,
        kDirtyPolicy   = 1u << 4,
        kDirtyPrompt   = 1u << 5,
    };

    void Lock() const;
    void Unlock() const;

    bool WriteSectionFileLocked(const char *filename, uint32_t magic, const std::vector<uint8_t> &payload);
    bool ReadSectionFileLocked(const char *filename, uint32_t expected_magic, std::vector<uint8_t> *out_payload);

    void SavePanelMetaLocked();
    void LoadPanelMetaLocked();
    void SaveOutcomesLocked();
    void LoadOutcomesLocked();
    void SaveEventsLocked();
    void LoadEventsLocked();
    void SaveCardsLocked();
    void LoadCardsLocked();
    void SavePolicyLocked();
    void LoadPolicyLocked();
    void SaveActivePromptGuardLocked();
    void LoadAndRecoverPromptGuardLocked();

    void PushEventLocked(const DeviceEvent &ev);
    void SortCardsLocked();

    mutable void *mutex_ = nullptr;
    std::string state_dir_;
    uint32_t boot_id_ = 1;
    uint32_t id_seq_ = 1;
    uint32_t card_update_seq_ = 1;
    uint32_t dirty_mask_ = 0;

    PanelRetention panel_retention_ = PanelRetention::kUnknown;
    PersistedPanelMeta last_panel_{};

    std::vector<CommandOutcomeRecord> outcomes_;
    std::vector<DisplayTransaction> transactions_;
    std::string active_in_flight_tx_id_;

    ActivePrompt active_prompt_{};
    std::vector<DeviceEvent> events_;
    uint32_t events_dropped_overflow_ = 0;

    std::vector<InfoCard> cards_;
    std::vector<ExpiredCardSummary> expired_cards_;
    NotificationPolicy policy_{};

    uint32_t display_tx_failures_ = 0;
    uint32_t renderer_alloc_failures_ = 0;
    uint32_t store_recoveries_ = 0;
    uint32_t store_write_errors_ = 0;

    DisplayTxCompleteFn tx_complete_fn_ = nullptr;
    void *tx_complete_ctx_ = nullptr;
};

}  // namespace note4

#endif  /* NOTE4_STORE_H_ */
