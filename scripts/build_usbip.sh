#!/usr/bin/env bash
# Builds the USB/IP server library for Android (libpocketusbip.so) using the NDK.
# This library enables USB device passthrough to Windows via USB/IP protocol.
# Also builds the ring mode implementation (usb_host.c, usb_engine.c).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"

# Find NDK
SDK="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/Library/Android/sdk}}"
NDK="${ANDROID_NDK_HOME:-$(ls -d "$SDK"/ndk/* 2>/dev/null | sort -V | tail -1 || true)}"
[[ -d "$NDK" ]] || { echo "ANDROID_NDK_HOME not set, NDK not found in SDK" >&2; exit 1; }

# Find clang for Android (aarch64, API 26 to match build_apk.sh min-api)
CLANG="$(ls "$NDK"/toolchains/llvm/prebuilt/*/bin/aarch64-linux-android26-clang 2>/dev/null | head -1)"
[[ -x "$CLANG" ]] || { echo "clang not found in NDK: $NDK" >&2; exit 1; }

# USB/IP native library for Android
# Output to build-apk/apk/lib/arm64-v8a so it gets included in the APK
OUT="$ROOT/build-apk/apk/lib/arm64-v8a"

# Create output dir early (before build_apk.sh wipes it)
mkdir -p "$OUT"

echo "[usbip] building libpocketusbip.so..."

$CLANG -O2 -s \
    -Wall -Wno-unused-parameter -Wno-missing-field-initializers -fPIE \
    -I"$NDK/sysroot/usr/include" \
    -D_GNU_SOURCE \
    "$ROOT/app/src/main/cpp/usbipd.c" \
    -o "$OUT/libpocketusbip.so" \
    -llog -landroid

echo "[usbip] $OUT/libpocketusbip.so"

# Also compile ring mode components into the same library
echo "[usbip] building ring mode components..."
$CLANG -O2 -s \
    -Wall -Wno-unused-parameter -Wno-missing-field-initializers -fPIE \
    -I"$NDK/sysroot/usr/include" \
    -D_GNU_SOURCE \
    -c "$ROOT/app/src/main/cpp/usb_engine.c" \
    -o "$OUT/usb_engine.o"

$CLANG -O2 -s \
    -Wall -Wno-unused-parameter -Wno-missing-field-initializers -fPIE \
    -I"$NDK/sysroot/usr/include" \
    -D_GNU_SOURCE \
    -c "$ROOT/app/src/main/cpp/usb_host.c" \
    -o "$OUT/usb_host.o"

echo "[usbip] ring mode objects built"