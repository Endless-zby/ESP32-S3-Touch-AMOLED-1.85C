#!/usr/bin/env bash
# Compile the firmware with the arduino-cli bundled in Arduino IDE 2.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CLI="${ARDUINO_CLI:-/Applications/Arduino IDE.app/Contents/Resources/app/lib/backend/resources/arduino-cli}"
export ARDUINO_DIRECTORIES_DATA="${ARDUINO_DIRECTORIES_DATA:-$HOME/Library/Arduino15}"
export ARDUINO_DIRECTORIES_USER="${ARDUINO_DIRECTORIES_USER:-$HOME/Documents/Arduino}"
FQBN="esp32:esp32:waveshare_esp32_s3_touch_lcd_185:PSRAM=enabled,FlashMode=qio,PartitionScheme=app3M_fat9M_16MB,USBMode=hwcdc,CDCOnBoot=cdc,UploadSpeed=921600"
OUT="$ROOT/build"
mkdir -p "$OUT"
# ESP-SR (AEC + WakeNet9 wake word) comes from the core's precompiled esp-sr
# component now, so libs/ESP_SR_AEC is no longer linked: mixing two esp-sr
# versions in one image would resolve aec_*/afe_* symbols from whichever archive
# the linker happens to pick first. The sketch's partitions.csv adds the "model"
# partition used by esp_srmodel_init("model").
"$CLI" compile --fqbn "$FQBN" --build-path "$OUT" --library "$ROOT/libs/WebSockets" --library "$ROOT/libs/helix-mp3" "$ROOT/aicc_phone" "$@"
echo
echo "Binaries: $OUT/aicc_phone.ino.bin  (merged: $OUT/aicc_phone.ino.merged.bin)"
