# ZecTrix NOTE4 (Monochrome Devkit, PCB 1.0)

> **Critical Hardware Warning:** This port targets **only** the black-and-white **ZecTrix NOTE4 Devkit (PCB 1.0)** with the 4.2" 400x300 SSD2683 monochrome panel. **Never** flash this image onto the four-color **NOTE4C** (its 2bpp BWRY display waveform and panel framing are incompatible). Always back up your 16 MB factory flash before your first flash.

## Hardware

| Item | Specification |
| --- | --- |
| Chip | ESP32-S3-N16R8 (240 MHz, native USB Serial/JTAG `303a:1001`) |
| Memory | 16 MB SPI flash (DIO 80 MHz), 8 MB octal PSRAM (80 MHz) |
| Display | 4.2" 400x300 monochrome e-paper, SSD2683 on SPI3 (`PWR=6, BUSY=8, RST=9, DC=10, CS=11, SCLK=12, MOSI=13`) |
| Audio | ES8311 full-duplex codec (`PWR=42, PA=46, MCLK=14, BCLK=15, DIN=16, WS=38, DOUT=45`) |
| Shared I2C | `I2C_NUM_0` (`SDA=47, SCL=48`) — ES8311 (`0x18`), PCF8563 RTC (`0x51`), NT3H2111 NFC (`0x55`) |
| Controls | Front circular `OK/BOOT` (`GPIO0`), right-upper `UP` (`GPIO39`), right-lower `DOWN` (`GPIO18`) — all active low |
| Power | `GPIO17` battery power latch, `GPIO3` green LED (active low), `GPIO4` 2x battery ADC, `GPIO2` `CHRG_L`, `GPIO1` `STDBY_H` |

## Controls & Modes

- **Muse Voice Mode (boot default)**:
  - **Hold `OK` (front button)**: Push-to-talk over ES8311 microphone; confirms BLE pairing when prompted.
  - **Click `UP`**: Switch to **Companion / EPUB Reader Mode**.
  - **Click `DOWN`**: Muse auxiliary / menu step (`Hold DOWN 1.2s` = Escape).
- **Companion / EPUB Reader Mode**:
  - **Click `UP` / `DOWN`**: Previous / Next page (or scroll lists).
  - **Click `OK`**: Return to **Muse Voice Mode** (performs full anti-ghosting refresh).
  - **Hold `OK` (1.0 s)**: Open **Companion Quick Menu** (Table of Contents, Bookmarks, Multi-Book Library, Desk Status & Sticky Memo, 25/5 Pomodoro Timer, Clean Refresh).
  - **Hold `DOWN` (1.1–2.8 s, green LED cue)**: Toggle `1x` / `2x` font scale with exact character-offset reflow.
- **Global Gestures (both modes)**:
  - **Hold `UP` (1.2 s)**: Cycle `0° -> 90° -> 180° -> 270°` logical rotation (persisted in NVS).
  - **Hold `DOWN` (3.0 s)**: Wipe e-paper to clean white, power down SSD2683 & ES8311 rails, and cut `GPIO17` battery latch (enters deep sleep on `GPIO0` wake if USB-C VBUS is attached).

## Build & Flash (macOS / Linux, ESP-IDF v6.0.3)

```bash
cd esp32
# Standard 16 MB OTA + 4 MB LittleFS (/files) build:
tools/muse/board.sh build note4

# With CJK caption fonts enabled in Muse UI:
MUSE_CJK=1 tools/muse/board.sh build note4

# Flash & verify boot over native USB (/dev/cu.usbmodem*):
tools/muse/board.sh flash note4
```
