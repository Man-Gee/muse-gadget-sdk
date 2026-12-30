# ZecTrix NOTE4 (Monochrome Devkit, PCB 1.0)

> **Critical Hardware Warning:** This port targets **only** the monochrome **ZecTrix NOTE4 Devkit (PCB 1.0)** with the 4.2" 400x300 SSD2683 4-grayscale e-paper panel. **Never** flash this image onto the four-color **NOTE4C**. Always back up your 16 MB factory flash before your first USB flash.

## Hardware

| Item | Specification |
| --- | --- |
| Chip | ESP32-S3-N16R8 (240 MHz <-> 40 MHz DFS, native USB Serial/JTAG `303a:1001`) |
| Memory | 16 MB SPI flash (dual 4 MB OTA + 4 MB LittleFS `/files` + 2 MB LittleFS `/books_ext`), 8 MB octal PSRAM |
| Display | 4.2" 400x300 SSD2683 e-paper on SPI3 (`PWR=6, BUSY=8, RST=9, DC=10, CS=11, SCLK=12, MOSI=13`), 1-bpp OTP partial/full refresh + calibrated 2-bpp 4-grayscale LUT for HD CJK/Latin typography & images |
| Audio | ES8311 codec (`PWR=42, PA=46` zero-hiss gated, `MCLK=14, BCLK=15, DIN=16, WS=38, DOUT=45`) + 320 Hz Butterworth HPF & vocal compressor |
| Shared I2C | `I2C_NUM_0` (`SDA=47, SCL=48`) — ES8311 (`0x18`), PCF8563 RTC (`0x51`), two-way NT3H2111 NFC (`0x55`, `FD=GPIO7`, `PWR=GPIO21`) |
| Controls | Front circular `OK/BOOT` (`GPIO0`), side `UP` (`GPIO39`), side `DOWN` (`GPIO18`) — active low, orientation-mapped across `0°/90°/180°/270°` |
| Power | `GPIO17` battery power latch, `GPIO3` green LED (active low), `GPIO4` 2x battery ADC (11-point calibrated LiPo curve), `GPIO2` `CHRG_L`, `GPIO1` `STDBY_H` |

## Controls, Gestures & Prompt Precedence

- **`1x OK` (single press)**: Confirms the highlighted option when an interactive `display.prompt` is active; toggles `- [ ]` tasks in Desk Memo; dismisses a full-screen Markdown/image card; wakes from Zero-Wake Standby; or toggles `FACE` <-> `TEXT` layout in Muse mode.
- **`2x OK` (double press)**: Switches between **Muse Mode** and **Offline eBook Reader Mode** (cleanly dismisses any active prompt with `source: "mode_switch"`).
- **`Hold OK` (`>= 240 ms`)**: Push-to-Talk to Muse anywhere (including while a prompt, card, or eBook page is open; attaches the current book page excerpt in eBook mode).
- **`UP / DOWN` (orientation-mapped)**: Steps prompt options, menu items, or memo tasks; turns pages in `TEXT`, Markdown cards, and `eBook` mode; or adjusts speaker volume in `FACE` mode.
- **`Hold UP + OK` (`450 ms`)**: Opens or closes the Main Menu (dismisses an active prompt with `source: "menu_dismissed"`).
- **`Hold UP + DOWN` (`650 ms`)**: Clean software reboot (`esp_restart()` keeping `GPIO17` latch held; any unfinished prompt records `source: "reboot_interrupted"` on next boot).

## Unlimited EPUB Upload & Storage Limits (No Partition Change Required)

- **Partition Layout Unchanged (`partitions_muse.csv`)**: Preserves 100% wireless `/api/ota` compatibility while mounting both the `4 MB` `files` partition (`/files`) and the unused `2 MB` `apps` partition (`/books_ext`) for **6 MB of dedicated book & state storage**.
- **Unlimited Input EPUB Size**: Both the Web Portal (`http://<NOTE4-IP>/`, browser-side JS media stripper) and the firmware HTTP endpoints (`PUT /api/books?name=...`, `PUT /book`, including `Transfer-Encoding: chunked`) stream uploads through `note4::EpubStreamCompactor`, stripping heavy embedded fonts, images, audio, and video on the fly (including `bit 3` streaming ZIP Data Descriptors) while keeping all UTF-8 / Traditional Chinese OPF, NCX, and XHTML chapters intact. A 50–100 MB image/font-heavy EPUB compacts automatically to ~150–600 KB of pure text chapters.
- **Bounded Crash-Safe Persistent Stores (`/files/state/`, schema v1, CRC32 `.tmp` -> `.bak` atomic commit)**:
  - Card stack (`cards_v1.bin`): max **24 active cards**, **24 KB** per card, **160 KB** total payload, plus 8 recently expired metadata tombstones.
  - Device event queue (`events_v1.bin`): max **32 events** (survives reboot until `device.events.ack`).
  - Command outcome ledger (`cmd_ledger_v1.bin`): **64 recent command outcomes** (`command.get_outcome`).

## Sleep Battery & Power Behavior

- **Zero-Wake Battery Standby**: On battery sleep/standby, NOTE4 draws a clean static Sleeping Muse screen once, stops the periodic 60-second timer (`0` periodic CPU or e-paper boost-converter wakeups while sleeping), powers down `GPIO6` (SSD2683 VDD), parks `SCLK` (`GPIO12`) and `MOSI` (`GPIO13`) strictly `LOW` with `BUSY` (`GPIO8`) pull-up disabled to eliminate SPI ESD back-feed leakage, cuts `GPIO42` (ES8311), `GPIO46` (PA), and `GPIO21` (NFC), throttles sleep battery ADC reads to once per 60 seconds, and enters FreeRTOS tickless automatic light sleep + Wi-Fi/BLE modem sleep.
- **Live Voice Call Protection**: During active BLE live calls (+30 s tail), Wi-Fi nap is vetoed so Home Link display/card/prompt commands remain online without false `node_offline` errors.

## Privacy & Known SDK Limitations

- **Privacy**: Device logs and diagnostics record only command/transaction/card/event IDs, 64-bit FNV-1a hashes, byte lengths, and timestamps — never raw Markdown, memo, transcript, or book text. No credentials or tokens are hardcoded.
- **Known SDK Limitations**:
  1. **No Device-Initiated Push Events (`is_wakeup_supported: false`)**: Home Link's Noise control stream (`main/noise_control.cpp`) only allows gadget-initiated `link.register`, `link.heartbeat`, `link.error_report`, and `link.result`. Button prompts and memo checkbox toggles therefore use the persistent `device.events.poll` / `device.events.ack` queue. *Smallest SDK change*: allow a gadget-originated `{"method":"link.event","event":...}` frame on `CTRL_STREAM_ID`.
  2. **`link.register` 8,192-Byte Cap & `device.guide` Cap**: `build_register_json()` caps `link.register` at `8,192` bytes (NOTE4 v5 uses `7,116` bytes worst-case including `boot`), and `cmake/device_guide.cmake` caps `device.guide` (`devices/guides/zectrix-note4.md`) at `4,096` bytes (`2,048` bytes repo policy). Full protocol examples live in `docs/note4-protocol-v5.md`.
  3. **Framebuffer Readback Payload Sizing**: Control-stream messages cap inbound holds at `32 KB`, so `display.get_framebuffer` encodes the `30,000`-byte 2-bpp committed framebuffer with PackBits RLE + Base64 (`~2–10 KB` typical single call) plus chunked `offset_bytes`/`max_bytes` pagination.
  4. **Battery Curve Verification**: The 11-point LiPo OCV curve (`3.40 V–4.20 V` + `-65 mV` CC charge compensation + ESP32-S3 eFuse curve-fitting ADC) reports `percentage_status: "measured"` on battery and `"estimated"` while charging; bench multimeter sweep across specific cell batches remains recommended in the hardware checklist.

## Build, Flash, Wireless OTA & Rollback (ESP-IDF v6.0.3)

```bash
cd ~/Documents/esp32/muse-gadget-sdk/esp32
./tools/muse/board.sh build note4
```

- **Wireless OTA (preserves all books, cards, memo & pairing)**: Upload `build-muse-zectrix-note4/muse-gadget.bin` via `http://<NOTE4-IP>/` or `curl -X POST --data-binary @build-muse-zectrix-note4/muse-gadget.bin http://<NOTE4-IP>/api/ota`.
- **USB Flash & Monitor**: `baud=115200 ./tools/muse/board.sh flash note4` and `./tools/muse/board.sh monitor note4`.
- **Automated Host Verification**: `python3 tools/muse/run_note4_v5_tests.py`
- **Recovery / Rollback**: Dual `ota_0`/`ota_1` partitions + `CONFIG_MUSE_BOOTGUARD=y` automatically roll back or enter SAFE mode on repeated boot panics; corrupted `.bin` files in `/files/state/` auto-recover from CRC32-verified `.bak` or reset cleanly without blocking boot.

## Manual Hardware Acceptance Checklist

- [ ] Verify wireless `/api/ota` boots `v5`, increments `boot_id`, and reports `panel_retention: "retained_from_before_reboot"` before first refresh and `"redrawn"` after refresh.
- [ ] Push Traditional Chinese Markdown table during an active BLE live call; confirm `stage: "displayed"`, crisp 4-gray Noto Sans CJK HK rendering, and zero `node_offline`.
- [ ] Invoke `display.prompt`, test `UP`/`DOWN` + `1x OK`, timeout, and `Hold UP+DOWN` reboot mid-prompt; confirm `device.events.poll` returns each event once until `device.events.ack`.
- [ ] Upload a `> 30 MB` media/font-heavy Chinese `.epub` via `http://<NOTE4-IP>/` or `curl -T`; verify streaming compaction, `ebook.list`, `ebook.open`, bookmarks, and reboot progress persistence.
- [ ] Compare `device.diagnostics` `battery.voltage_mv` against a multimeter on battery and USB charging, and confirm zero 60-second screen flashes during battery Standby sleep.
