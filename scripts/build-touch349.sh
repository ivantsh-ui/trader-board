#!/usr/bin/env bash
# Build the 3.49" firmware and produce a single merged factory
# image that can be flashed from Windows.
#
# The board is on the Windows host and this machine has no usbipd, so WSL
# cannot reach the USB device directly. The image is therefore built here
# and handed to scripts/flash-touch349.ps1 on the Windows side.
#
# USAGE
#   scripts/build-touch349.sh [ENV]          # build + merge (default env: trader-349)
#   scripts/build-touch349.sh [ENV] --flash  # build + merge + hand to Windows
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PIO="${PIO:-$HOME/.venvs/pio/bin/pio}"
ENV_NAME="${1:-trader-349}"
OUT="$REPO/.pio/build/$ENV_NAME"

cd "$REPO"

echo "=== building $ENV_NAME ==="
"$PIO" run -e "$ENV_NAME"

echo
echo "=== merging into one factory image ==="
# PlatformIO's own merger keeps the offsets consistent with the
# partition table, which is what the board expects after a full flash.
if "$PIO" run -e "$ENV_NAME" -t merged-bin >/dev/null 2>&1; then
  MERGED="$(find "$OUT" -maxdepth 1 -name 'firmware-merged*.bin' | head -1)"
else
  echo "  (pio merged-bin unavailable; merging by hand)"
  BOOTLOADER="$OUT/bootloader.bin"
  PARTITIONS="$OUT/partitions.bin"
  MERGED="$OUT/firmware-merged.bin"
  "$PIO" pkg exec -- esptool.py --chip esp32s3 merge_bin \
    -o "$MERGED" \
    --flash_mode dio --flash_freq 80m --flash_size 16MB \
    0x0 "$BOOTLOADER" \
    0x8000 "$PARTITIONS" \
    0xe000 "$HOME/.platformio/packages/framework-arduinoespressif32/tools/partitions/boot_app0.bin" \
    0x10000 "$OUT/firmware.bin"
fi

if [ -z "${MERGED:-}" ] || [ ! -f "$MERGED" ]; then
  echo "MERGE FAILED - no merged image produced" >&2
  exit 1
fi

echo
echo "built: $MERGED ($(stat -c%s "$MERGED") bytes)"

if [ "${2:-}" = "--flash" ]; then
  WIN_PATH="$(wslpath -w "$MERGED")"
  SCRIPT_WIN="$(wslpath -w "$REPO/scripts/flash-touch349.ps1")"
  echo
  echo "=== handing to Windows ==="
  powershell.exe -NoProfile -ExecutionPolicy Bypass -File "$SCRIPT_WIN" -Image "$WIN_PATH"
fi
