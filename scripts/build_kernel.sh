#!/usr/bin/env bash
# Builds the pocketnt kernel for Android arm64 with the NDK (from macOS or Linux).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
NDK="${ANDROID_NDK_HOME:-}"
if [[ -z "$NDK" ]]; then
  CANDIDATES=()
  [[ -n "${ANDROID_HOME:-}" ]] && CANDIDATES+=("$ANDROID_HOME"/ndk/*)
  [[ -n "${ANDROID_SDK_ROOT:-}" ]] && CANDIDATES+=("$ANDROID_SDK_ROOT"/ndk/*)
  CANDIDATES+=("$HOME"/Library/Android/sdk/ndk/* "$HOME"/Android/Sdk/ndk/* /opt/android-ndk*)
  NDK="$(ls -d "${CANDIDATES[@]}" 2>/dev/null | sort -V | tail -1 || true)"
fi
[[ -d "$NDK" ]] || { echo "Set ANDROID_NDK_HOME" >&2; exit 1; }
OUT="$ROOT/build/android"
GEN="Ninja"
command -v ninja >/dev/null || GEN="Unix Makefiles"
cmake -S "$ROOT/kernel" -B "$OUT" -G "$GEN" \
  -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-31 \
  -DANDROID_SUPPORT_FLEXIBLE_PAGE_SIZES=ON \
  -DCMAKE_BUILD_TYPE="${BUILD_TYPE:-Release}" >/dev/null
cmake --build "$OUT" -j"$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)"
echo "[kernel] $OUT/pocketnt, $OUT/pntgpu, $OUT/pntsound, $OUT/pntsetup"
