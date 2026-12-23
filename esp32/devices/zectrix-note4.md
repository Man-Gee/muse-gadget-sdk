# ZecTrix NOTE4 (Monochrome Devkit, PCB 1.0)

> **Critical Hardware Warning:** This port targets **only** the black-and-white **ZecTrix NOTE4 Devkit (PCB 1.0)** with the 4.2" 400x300 SSD2683 monochrome/4-gray panel. **Never** flash this image onto the four-color **NOTE4C** (its 2bpp BWRY display waveform and panel framing are incompatible). Always back up your 16 MB factory flash before your first flash.

## Hardware

| Item | Specification |
| --- | --- |
| Chip | ESP32-S3-N16R8 (240 MHz, native USB Serial/JTAG `303a:1001`) |
| Memory | 16 MB SPI flash (DIO 80 MHz, dual 4 MB OTA + 4 MB LittleFS `/files`), 8 MB octal PSRAM |
| Display | 4.2" 400x300 SSD2683 e-paper on SPI3 (`PWR=6, BUSY=8, RST=9, DC=10, CS=11, SCLK=12, MOSI=13`), 1bpp OTP partial/disjoint refresh + calibrated 2bpp 4-grayscale LUT for images |
| Audio | ES8311 codec (`PWR=42, PA=46` zero-hiss gated, `MCLK=14, BCLK=15, DIN=16, WS=38, DOUT=45`) + 320 Hz Butterworth HPF & vocal compressor/limiter (`muse_spk_dsp`) |
| Shared I2C | `I2C_NUM_0` (`SDA=47, SCL=48`) — ES8311 (`0x18`), PCF8563 RTC (`0x51`), two-way NT3H2111 NFC (`0x55`, `FD=GPIO7`, `PWR=GPIO21`) |
| Controls | Front circular `OK/BOOT` (`GPIO0`), side `UP` (`GPIO39`), side `DOWN` (`GPIO18`) — active low, orientation-mapped across `0°/90°/180°/270°` |
| Power | `GPIO17` battery power latch, `GPIO3` green LED (active low), `GPIO4` 2x battery ADC, `GPIO2` `CHRG_L`, `GPIO1` `STDBY_H` |

## Controls & Modes

- **`1x OK` (single press in Muse mode)**: Switch directly between **`FACE`** (1:1 pixel avatar + volume bar + live transcript card) and **`TEXT`** (proportional Montserrat rich-Markdown multi-turn conversation history). Also confirms menu items, toggles `- [ ]` tasks in Desk Memo, dismisses full-screen Markdown/image cards, or wakes from Zero-mW Standby.
- **`2x OK` (double press anywhere)**: Switch between **Muse Mode** and **Offline eBook Reader Mode** (EPUB / TXT / Markdown).
- **`Hold OK` (`>= 240 ms`)**: Push-to-Talk in **Muse Mode**, **Full-Screen Markdown**, and **eBook Reader Mode** (automatically attaches the open book title, chapter, page, and excerpt so you can ask questions without leaving your page).
- **`UP / DOWN` (orientation-mapped)**: Adjust volume in `FACE` mode, scroll pages in `TEXT` history / Markdown / `eBook` mode, or step 1 item per press in menus and interactive checklists.
- **`Hold UP + OK` (`450 ms`)**: Open or close the **Unified Menu** (Mode Switch, Mute, Volume, Speaker Voice Boost, FACE/TEXT Layout, Transcripts, Save Reply to Books, Clear History, Screen Orientation, Desk Memo & Checklist, Zero-mW Standby Desk Clock, Clock Timezone, 25/5 Pomodoro Timer, Clean E-Ink, Pairing/System, Power Off).
- **`Hold UP + DOWN` (`650 ms`)**: Clean software reset (`esp_restart()` keeping `GPIO17` battery latch active).

## Web Portal, Two-Way NFC & Wi-Fi OTA (`http://<NOTE4-IP>/`)

- **Tap-to-Open & Tap-to-Beam NFC**: When Wi-Fi connects, `NT3H2111` advertises `http://<NOTE4-IP>/` so tapping a phone opens the Desk Portal; writing any NDEF Text or URL tag from a phone beams it straight onto the Desk Sticky Memo (`GPIO7` RF field detect).
- **Web Portal Endpoints**: EPUB/TXT/MD book upload (`PUT /book`, `PUT /api/books`), live full-screen Markdown push (`POST /api/markdown`), interactive sticky checklist (`POST /api/memo`), conversation export (`GET /api/chat.md`), browser-to-PCF8563 RTC & timezone sync (`POST /api/config`), live BMP frame capture (`GET /api/screen.bmp`), and signed Wi-Fi Firmware OTA (`POST /api/ota` with `homehub.bin`).

## Build & Flash (macOS / Linux, ESP-IDF v6.0.3)

```bash
cd ~/Documents/esp32/muse-gadget-sdk/esp32
rm -f build-muse-zectrix-note4/sdkconfig build-muse-zectrix-note4/sdkconfig.old
idf.py -B build-muse-zectrix-note4 -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;devices/sdkconfig.muse;devices/sdkconfig.muse-zectrix-note4" build
ESPBAUD=115200 idf.py -B build-muse-zectrix-note4 flash
```
