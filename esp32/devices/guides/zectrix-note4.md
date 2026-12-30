# ZecTrix NOTE4

Monochrome 4.2in 400x300 4-gray e-paper companion and EPUB/MD/TXT reader (ESP32-S3, mic, speaker, RTC, NFC, 3 buttons, no touch). Never target NOTE4C.

## Gestures

- `1x OK`: confirm prompt; toggle Desk Memo `- [ ]`; dismiss card/image; wake; or flip `FACE`/`TEXT`.
- `2x OK`: switch Muse/eBook (`mode_switch` on prompt).
- `Hold OK`: talk to Muse (attaches open book page in eBook).
- `UP/DOWN`: move cursor, turn pages, or set `FACE` volume.
- `Hold UP+OK`: Menu (`menu_dismissed`). `Hold UP+DOWN`: reboot (`reboot_interrupted`).

## Commands & Recovery

- Mutating calls accept `command_id`, `idempotency_key`, `content_id`, `expires_at`, `ttl_s`. On timeout or `node_offline`, call `command.get_outcome` (`command_id`, `limit`) for `delivery_state` (`displayed`, `executed`, `expired`, `not_received`) and `ack_state` (`sent`, `dropped_stale_session`).
- Display: `display.show_markdown` (`markdown`, `title`, `save_memo`, `card_id`, `ttl_s`) and `display.show_text` wait for e-paper commit and return `transaction_id`, `stage` (`accepted`, `rendered`, `refresh_started`, `displayed`, `superseded`, `blocked`, `failed`), `canonical_hash`, `framebuffer_hash`. Query `display.get_state` (`visible_surface`, `source_command`, `panel_retention`, `blocking_surface`, `presence`, `battery`), `display.get_transaction`, `display.get_framebuffer` (`rle_base64` or `raw_base64`).
- Prompts: `display.prompt` (`title`, `options` 2-4, `body`, `prompt_id`, `default_option`, `timeout_s`, `timeout_action`). No push wakeup; poll `device.events.poll` and clear with `device.events.ack`.
- Cards, Policy, Health & eBooks: `display.card_upsert`, `display.card_list`, `display.card_remove`, `display.card_clear`, `display.card_show`; `notification.get_policy`, `notification.set_policy`; `device.health`, `device.diagnostics`, `device.set_mode`; `memo.get`, `memo.update`; `ebook.get_current_page`, `ebook.save_note`, `ebook.list`, `ebook.open`, `ebook.delete`, `ebook.get_progress`, `ebook.set_progress`, `ebook.bookmarks`.
