#!/usr/bin/env bash
# Safely store your personal Meta Muse Gadget SDK token outside Git with
# 0700 / 0600 permissions as required by `meta/muse-gadget-sdk`.
set -euo pipefail

TOKEN_DIR="$HOME/.config/muse-gadgets"
TOKEN_FILE="$TOKEN_DIR/sdkconfig.sdk_token"

mkdir -p "$TOKEN_DIR"
chmod 700 "$TOKEN_DIR"

if [ -f "$TOKEN_FILE" ]; then
    echo "Existing SDK token file found at: $TOKEN_FILE"
    read -r -p "Overwrite it? [y/N] " ans
    case "$ans" in
        [yY]*) ;;
        *) echo "Keeping existing token file."; exit 0 ;;
    esac
fi

echo "Paste your SDK token from gadgets.muse.ai (Account -> SDK tokens):"
read -r -s RAW_TOKEN
echo ""

RAW_TOKEN="$(printf '%s' "$RAW_TOKEN" | tr -d '[:space:]"')"
if [ -z "$RAW_TOKEN" ]; then
    echo "ERROR: Empty token; nothing written." >&2
    exit 1
fi

umask 077
printf 'CONFIG_GADGET_SDK_TOKEN="%s"\n' "$RAW_TOKEN" > "$TOKEN_FILE"
chmod 600 "$TOKEN_FILE"
echo "Saved SDK token to $TOKEN_FILE (permissions 0600, outside Git)."
