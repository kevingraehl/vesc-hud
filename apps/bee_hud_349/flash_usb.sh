#!/bin/bash
# USB flash for the BeeDash HUD 3.49" with a full-flash backup first.
#   ./flash_usb.sh /dev/cu.usbmodemXXXX
# Refuses to touch anything that isn't an ESP32-S3 with 16 MB flash, and refuses a port
# another program has open (another chat's monitor). The backup goes to backups/ and
# restores with:  esptool.py --port <port> write_flash 0 backups/<file>.bin
set -euo pipefail
PORT="${1:?usage: $0 /dev/cu.usbmodemXXXX}"
cd "$(dirname "$0")"
export IDF_PYTHON_ENV_PATH="$HOME/.espressif/python_env/idf5.5_py3.14_env"
export IDF_PATH="$HOME/.espressif/v5.5.2/esp-idf"
. "$IDF_PATH/export.sh" >/dev/null 2>&1

if lsof "$PORT" >/dev/null 2>&1; then echo "port $PORT is open in another program; stopping"; lsof "$PORT"; exit 1; fi
INFO=$(esptool.py --port "$PORT" flash_id 2>&1)
echo "$INFO" | grep -q "Chip is ESP32-S3" || { echo "not an ESP32-S3"; echo "$INFO" | tail -5; exit 1; }
echo "$INFO" | grep -q "Detected flash size: 16MB" || { echo "flash is not 16 MB"; exit 1; }
MAC=$(echo "$INFO" | awk '/^MAC:/{gsub(":","",$2); print $2; exit}')
mkdir -p backups
OUT="backups/flash_${MAC}_$(date +%Y%m%d-%H%M%S).bin"
if ls backups/flash_${MAC}_*.bin >/dev/null 2>&1; then
  echo "backup for $MAC already exists; skipping a second backup"
else
  echo "backing up 16 MB to $OUT"
  esptool.py --port "$PORT" -b 921600 read_flash 0 0x1000000 "$OUT"
fi
idf.py -p "$PORT" flash
