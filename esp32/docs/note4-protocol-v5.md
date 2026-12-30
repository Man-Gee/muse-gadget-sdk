# ZecTrix NOTE4 Home Link Protocol v5 & 2026-12-27 Incident RCA

This document specifies the v5 command envelope, separated presence telemetry, render-commit acknowledgement protocol, interactive button prompts, persistent event queue, persistent card stack, quiet-hours notification policy, calibrated battery diagnostics, and unlimited EPUB library APIs for the monochrome **ZecTrix NOTE4 Devkit (PCB 1.0)** (`MuseGadget-3FF5D0`).

## 1. Root-Cause Analysis: 2026-12-27 ~10:18 HKT False-Offline Markdown Incident

### Incident Summary
On 2026-12-27 at ~10:18 HKT, during an active live voice call on `MuseGadget-3FF5D0`, Muse attempted to push a Markdown bus timetable via `display.show_markdown`. Discovery reported the command channel as `offline` and invocation returned `node_offline` (`is_wakeup_supported: false`), causing Muse to tell the user the timetable could not be pushed — yet the user saw the rendered Markdown bus timetable on the NOTE4 e-paper screen.

### Proven Code Facts
1. **Mid-Call Wi-Fi Nap Killed the Noise VM Command Session During BLE Live Calls**:
   - In `components/muse/muse_input.c:1204`, `check_sleep()` checked `muse_voice_in_call()` (Wi-Fi WebSocket voice call) and ignored `muse_call_active()` (BLE live call over the phone). Simultaneously, `muse_voice_resting()` (`muse_voice.c:3808`) stayed `true` throughout BLE live calls.
   - Once `sleep_s` (`180 s`) + `WIFI_NAP_MS` elapsed without a physical button press during a hands-free BLE call, `update_wifi_nap()` (`muse_input.c:1382`) invoked `muse_wifi_nap(true)` -> `app_wifi_nap()` (`main/app.c:6533`), executing `disconnect_vm_transports()` and `wifi_mgr_disconnect()` **while the BLE call remained live**.
   - Additionally, `muse_call.c:214` called `muse_state_set_asleep(false)` rather than `muse_input_wake()`, leaving `input_task` sleeping inside `wait_buttons(10000)` for up to 10 seconds at call start before re-evaluating `update_wifi_nap()`.
   - Because `build_register_json()` (`main/noise_control.cpp:2191`) advertises `"is_wakeup_supported": false`, the VM command router immediately returned `node_offline` when `display.show_markdown` was invoked while Wi-Fi was napping.
2. **Dual Render Path Without Source Attribution Rendered the Spoken/Subtitle Table**:
   - Over the still-active BLE live call, Muse streamed the assistant reply containing the pipe-formatted Markdown bus timetable into `note4_companion_on_ble_subs_words()` (`note4_companion.cpp:3780`) / `note4_companion_on_agent_message()`.
   - `MaybeAutoShowRichMarkdownLocked()` (`note4_companion.cpp:1286`) matched `LooksLikeRichMarkdownDocument()` (`pipe_lines >= 2`) and automatically promoted the streamed timetable onto the full-screen `OverlayView::kAgentInfoCard` e-paper renderer — using the exact same layout engine as `display.show_markdown`, with zero `source_command` metadata distinguishing `"voice_transcript_auto"` from `"display.show_markdown"`.
3. **Secondary Result-Drop Window on Session Reconnect**:
   - In `main/noise_control.cpp:3450` (`control_tx_step`), any `link.result` queued into `s_result_q` right as `session_generation` rotates is dropped (`"dropping invoke result from stale control session"`) with no outcome ledger on the device.

### Server/Transport Hypotheses (Outside Device Repo)
- **Hypothesis A (Primary Match)**: `display.show_markdown` never left the VM router (`not_received` on device) because Wi-Fi nap had closed the TLS `/v1/noise` control stream mid-BLE-call, and the visible timetable came from `note4_companion_on_ble_subs_words()` auto-rendering the BLE subtitle Markdown stream.
- **Hypothesis B (Secondary Race)**: If Wi-Fi reconnected within milliseconds of a retry, a synchronous `ok: true` result queued during a TLS/BLE session rotation could be dropped at `noise_control.cpp:3450` while the caller timed out.

### Implemented Fixes
1. `muse_call.c` calls `muse_input_wake("ble live call")` + `muse_wifi_apply()` on call start, and `muse_input.c` vetoes both `check_sleep()` and `update_wifi_nap()` whenever `muse_call_active()` is true plus a 30-second post-call tail.
2. Auto-rendered transcript tables are explicitly tagged `source_command: "voice_transcript_auto"` in `display.get_state`, cleanly separated from explicit `"display.show_markdown"` / `"display.card_upsert"`.
3. `noise_control.cpp` notifies `note4_agent_on_result_ack(request_id, sent_ok)` on actual BodyChunk completion vs stale-session/socket drop, persisting `ack_state: "sent"` or `"dropped_stale_session"` in `cmd_ledger_v1.bin` (`command.get_outcome`).

## 2. Universal Command Envelope & Outcome Lookup (`P0.0`)

All mutating and display commands accept optional envelope fields either top-level in `params` or nested in `params.envelope`:
- `command_id` (string, `[A-Za-z0-9._:-]`, max 47 chars; generated if omitted)
- `idempotency_key` (string; defaults to caller-supplied `command_id`)
- `content_id` / `card_id` (string)
- `issued_at`, `expires_at` (Unix epoch seconds), or `ttl_s` (integer seconds)
- `queued` (boolean; marks store-and-forward delivery for strict freshness checks)

### `command.get_outcome`
Request:
```json
{"command": "command.get_outcome", "params": {"command_id": "cmd-bus-6c-01"}}
```
Response (`payload`):
```json
{
  "found": true,
  "command_id": "cmd-bus-6c-01",
  "idempotency_key": "cmd-bus-6c-01",
  "command": "display.show_markdown",
  "content_id": "eph-2-4",
  "transaction_id": "tx-2-5",
  "canonical_hash": "9f2c08a14d11e7b3",
  "delivery_state": "displayed",
  "stage": "displayed",
  "ack_state": "sent",
  "displayed": true,
  "arrived_late": false,
  "queued_store_forward": false,
  "deduplicated": false,
  "retry_hits": 0,
  "boot_id": 2,
  "received_at": 1798509612,
  "completed_at": 1798509613
}
```
If `command_id` was never received by the device, `found` is `false` and `delivery_state` is `"not_received"`.

## 3. Screen State, Async Render Commit & Framebuffer Readback (`P0.1`)

### `display.show_markdown` / `display.show_text`
Waits asynchronously (via `_async` without blocking audio, buttons, or network) until `epd_worker_task` finishes the physical SSD2683 refresh (`partial_1bpp`, `otp_full_1bpp`, or `gray4_ui_full`).

Request:
```json
{
  "command": "display.show_markdown",
  "params": {
    "title": "九巴 6C 班次",
    "markdown": "| 路線 | 目的地 | 到站 |\n| --- | --- | --- |\n| 6C | 九龍城碼頭 | 3 分鐘 |",
    "command_id": "cmd-bus-6c-01",
    "ttl_s": 300
  }
}
```
Response (`payload`):
```json
{
  "transaction_id": "tx-2-5",
  "command_id": "cmd-bus-6c-01",
  "content_id": "eph-2-4",
  "source_command": "display.show_markdown",
  "title": "九巴 6C 班次",
  "stage": "displayed",
  "displayed": true,
  "refresh_type": "gray4_ui_full",
  "policy_disposition": "shown_immediately",
  "canonical_hash": "9f2c08a14d11e7b3",
  "framebuffer_hash": "41b8e20c77a319f0",
  "page": 1,
  "page_count": 1,
  "boot_id": 2,
  "started_at": 1798509612,
  "completed_at": 1798509613,
  "duration_ms": 920
}
```

### `display.get_state`
Request: `{"command": "display.get_state", "params": {}}`
Response (`payload` excerpt):
```json
{
  "firmware_version": "1.0.0+g...",
  "boot_id": 2,
  "mode": "muse_card",
  "orientation_deg": 0,
  "width": 400,
  "height": 300,
  "visible_surface": "markdown_card",
  "content_id": "eph-2-4",
  "title": "九巴 6C 班次",
  "source_command": "display.show_markdown",
  "page": 1,
  "page_count": 1,
  "canonical_hash": "9f2c08a14d11e7b3",
  "framebuffer_hash": "41b8e20c77a319f0",
  "panel_retention": "redrawn",
  "blocking_surface": "none",
  "voice_active": false,
  "menu_open": false,
  "ebook_mode": false,
  "asleep": false,
  "standby_active": false
}
```
Immediately after a reboot before the panel is refreshed, `panel_retention` reports `"retained_from_before_reboot"`.

### `display.get_framebuffer`
Reads the committed physical `400x300` 2-bpp (`gray4_2bpp_msb`, `30,000` raw bytes) shadow buffer.
Request:
```json
{"command": "display.get_framebuffer", "params": {"encoding": "rle_base64", "offset_bytes": 0, "max_bytes": 12288}}
```
Response (`payload`): dimensions, `pixel_format: "gray4_2bpp_msb"`, `framebuffer_hash`, `total_raw_bytes: 30000`, `total_encoded_bytes`, `offset_bytes`, `chunk_bytes`, `eof`, and `data_b64` (PackBits RLE + Base64).

## 4. Physical-Button Prompts & Persistent Event Queue (`P0.2`)

### `display.prompt`
Request:
```json
{
  "command": "display.prompt",
  "params": {
    "prompt_id": "prm-tea-01",
    "title": "下午茶選擇",
    "body": "請用上下鍵揀選，按 OK 確認：",
    "options": [
      {"id": "milk_tea", "label": "港式熱奶茶"},
      {"id": "lemon_tea", "label": "少甜凍檸茶"},
      {"id": "skip", "label": "唔使喇"}
    ],
    "default_option": "lemon_tea",
    "timeout_s": 90,
    "timeout_action": "select_default"
  }
}
```

### `device.events.poll` & `device.events.ack`
Because Home Link v1 has no gadget-to-VM unsolicited event RPC (`is_wakeup_supported: false`), button selections and Desk Memo `- [ ]` toggles are persisted in `events_v1.bin` (capped at 32 entries, oldest-acked evicted first, surviving reboot).
- Poll: `{"command": "device.events.poll", "params": {"limit": 16}}`
  Returns `events[]` with `event_id`, `type` (`"prompt_response"` or `"memo_checkbox_toggled"`), `prompt_id`, `selected_option_id`, `selected_label`, `source` (`"button_ok"`, `"timeout_default"`, `"timeout_dismiss"`, `"timeout_expired"`, `"menu_dismissed"`, `"mode_switch"`, `"reboot_interrupted"`, `"button_ok_memo"`), `checkbox_index`, `old_checked`, `new_checked`, `item_hash`, `timestamp`, `boot_id`, `delivery_count`.
- Acknowledge: `{"command": "device.events.ack", "params": {"up_to_event_id": "ev-2-8"}}` (or `"event_id"` / `"event_ids"`).

## 5. Persistent Card Stack & Quiet-Hours Policy (`P0.3` & `P1.1`)

- `display.card_upsert`: `{"card_id": "bus-6c", "title": "6C 班次", "markdown": "3 分鐘到站", "source": "transit", "priority": "high", "pinned": true, "ttl_s": 600, "show_now": true}`
  - Bounded at **24 cards** and **160 KB** total UTF-8 payload (`card_too_large` > 24 KB per card, `card_store_full` at cap).
  - Deterministic ordering: `pinned` first -> higher `priority` (`urgent > high > normal > low`) -> newest `updated_at`.
  - A lower-priority background upsert never hides a visible pinned or higher-priority card (`stage: "blocked"`, `blocked_by: "higher_priority_pinned_card"`).
  - Crash-safe persistence (`cards_v1.bin` + `.tmp` + `.bak` with IEEE CRC32 header verification).
- `display.card_list`, `display.card_remove`, `display.card_clear` (`include_pinned` defaults to `false`), `display.card_show`.
- `notification.get_policy` / `notification.set_policy`: `{"quiet_enabled": true, "quiet_start": "23:00", "quiet_end": "07:30", "quiet_min_priority": "urgent", "default_ttl_s": 3600, "snooze_s": 1800}`. Sound mask defaults to `0` (silent e-paper companion).

## 6. Separated Presence, Calibrated Battery & Unlimited EPUB Library (`P1.2` & `P1.3`)

- `device.health` & `device.diagnostics`:
  - `presence`: independent `wifi` (`enabled`, `napping`, `state`, `lan_ip`, `rssi_dbm`), `command_session` (`online`, `session_id`, `session_transitions`, `last_connected_age_s`), `voice_session` (`muse_mode`, `ble_connected`, `ble_live_call_active`), `last_command` (`last_command_id`, `delivery_state`, `ack_state`, ages), and `sleep_state`.
  - `battery`: `voltage_mv`, `raw_voltage_mv`, `raw_adc`, `percentage`, `charging`, `charge_full`, `usb_power`, `calibration_method` (`"efuse_curve_fitting_2x_divider_lipo_11pt"`), `percentage_status` (`"measured" | "estimated" | "stale" | "uncalibrated"`), `low_battery`, `critical_battery`.
  - `memory_and_storage`: internal SRAM + PSRAM free/largest blocks, `/files` (`4 MB`) + `/books_ext` (`2 MB` `apps` LittleFS) usage (`6 MB` combined book storage), `storage_full`.
- `ebook.list`, `ebook.open`, `ebook.delete`, `ebook.get_progress`, `ebook.set_progress`, `ebook.bookmarks` (`list | add | jump | delete`), preserving full compatibility with `ebook.get_current_page` and `ebook.save_note`.
