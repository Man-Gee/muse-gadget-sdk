#!/usr/bin/env bash
# Back up the full 16 MB factory flash of a monochrome ZecTrix NOTE4 on macOS/Linux
# BEFORE flashing custom firmware or changing the partition table.
set -euo pipefail

PORT="${1:-}"

# Auto-Activate ESP-IDF v6.0.3 if esptool isn't on PATH yet
if ! python3 -m esptool version >/dev/null 2>&1; then
    for d in "${IDF_PATH:-}" "$HOME/esp/esp-idf-v6.0.3" "$HOME/.espressif/esp-idf-v6.0.3" "$HOME/esp/esp-idf-v6" "$HOME/esp/esp-idf"; do
        if [ -n "$d" ] && [ -f "$d/export.sh" ]; then
            # shellcheck disable=SC1091
            . "$d/export.sh" >/dev/null 2>&1
            break
        fi
    done
fi

if [ -z "$PORT" ]; then
    SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
    if [ -f "$SCRIPT_DIR/../esp32/tools/muse/ports.py" ]; then
        PORT="$(python3 "$SCRIPT_DIR/../esp32/tools/muse/ports.py" note4 2>/dev/null || true)"
    fi
fi

if [ -z "$PORT" ]; then
    # Fallback scan for macOS /dev/cu.usbmodem* or Linux /dev/ttyACM*
    for cand in /dev/cu.usbmodem* /dev/ttyACM*; do
        if [ -e "$cand" ]; then
            PORT="$cand"
            break
        fi
    done
fi

if [ -z "$PORT" ]; then
    echo "ERROR: Could not find ZecTrix NOTE4 USB serial port." >&2
    echo "Tip: Use a data-capable USB-C cable. If unresponsive, hold the front" >&2
    echo "circular BOOT/OK button, tap the left-side RESET pinhole once, then release BOOT." >&2
    exit 1
fi

BACKUP_DIR="$HOME/.local/share/muse-gadgets/backups"
mkdir -p "$BACKUP_DIR"
chmod 700 "$BACKUP_DIR"

STAMP="$(date +%Y%m%d-%H%M%S)"
OUT_BIN="$BACKUP_DIR/zectrix-note4-factory-16MB-$STAMP.bin"

echo "==> Reading full 16 MB flash from $PORT into:"
echo "    $OUT_BIN"
echo "    (Takes ~2-3 minutes over native USB Serial/JTAG — keep cable connected)"

python3 -m esptool --chip esp32s3 -p "$PORT" -b 460800 read-flash 0x0 0x1000000 "$OUT_BIN"

if command -v shasum >/dev/null 2>&1; then
    shasum -a 256 "$OUT_BIN" | tee "$OUT_BIN.sha256"
elif command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$OUT_BIN" | tee "$OUT_BIN.sha256"
fi

cat <<EOF

Backup complete!
To restore this exact 16 MB factory image later:
  python3 -m esptool --chip esp32s3 -p "$PORT" -b 460800 write-flash 0x0 "$OUT_BIN"
EOF
