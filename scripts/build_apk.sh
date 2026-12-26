#!/usr/bin/env bash
# Builds the PocketNT Android app without Gradle: aapt2, javac, d8, apksigner.
# Packages build/android/pocketnt as lib/arm64-v8a/libpocketnt.so and pntgpu, which draws for it
# with Vulkan, as libpntgpu.so, and pntsound, which has Android's audio, as libpntsound.so,
# and pntsetup, which unpacks the Windows image, as libpntsetup.so. The Windows
# programs of our own, the shell, the graphics driver and the audio library, are
# assets: the app puts them into its root, so an update brings them along. They need zig.
# POCKETNT_APP_ID=com.pocketnt.app.test makes an app that can be installed beside the usual one.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SDK="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/Library/Android/sdk}}"
BT="$(ls -d "$SDK"/build-tools/* | sort -V | tail -1)"
PLATFORM="$(ls -d "$SDK"/platforms/android-* | sort -V | tail -1)"
ANDROID_JAR="$PLATFORM/android.jar"
if [[ -z "${JAVA_HOME:-}" && -d "/Applications/Android Studio.app/Contents/jbr/Contents/Home" ]]; then
  export JAVA_HOME="/Applications/Android Studio.app/Contents/jbr/Contents/Home"
fi
JAVAC="${JAVA_HOME:+$JAVA_HOME/bin/}javac"

OUT="$ROOT/build-apk"
KERNEL="$ROOT/build/android/pocketnt"
"$ROOT/scripts/build_kernel.sh"
if command -v zig >/dev/null; then
  "$ROOT/scripts/build_shell.sh"
  "$ROOT/scripts/build_driver.sh"
else
  echo "[apk] zig is not installed: the shell and the graphics driver are left out unless they are built" >&2
fi

rm -rf "$OUT"
mkdir -p "$OUT/res" "$OUT/classes" "$OUT/dex" "$OUT/apk/lib/arm64-v8a" "$OUT/apk/assets"

ID="${POCKETNT_APP_ID:-com.pocketnt.app}"
sed "s/com\.pocketnt\.app\.files/$ID.files/" "$ROOT/app/AndroidManifest.xml" > "$OUT/AndroidManifest.xml"
"$BT/aapt2" compile --dir "$ROOT/app/res" -o "$OUT/res/compiled.zip"
"$BT/aapt2" link -o "$OUT/base.apk" -I "$ANDROID_JAR" \
  --manifest "$OUT/AndroidManifest.xml" --rename-manifest-package "$ID" --java "$OUT/gen" \
  $([[ -n "${POCKETNT_RELEASE:-}" ]] || echo --debug-mode) \
  "$OUT/res/compiled.zip"

"$JAVAC" --release 17 -nowarn -classpath "$ANDROID_JAR" -d "$OUT/classes" \
  $(find "$ROOT/app/src" "$OUT/gen" -name '*.java')
"$BT/d8" --release --min-api 26 --lib "$ANDROID_JAR" --output "$OUT/dex" \
  $(find "$OUT/classes" -name '*.class')
[[ ! -f "$PLATFORM/data/api-versions.xml" ]] ||
  "$ROOT/scripts/check_api.py" "$BT/dexdump" "$PLATFORM/data/api-versions.xml" "$OUT/dex/classes.dex"

cp "$KERNEL" "$OUT/apk/lib/arm64-v8a/libpocketnt.so"
cp "$ROOT/build/android/pntgpu" "$OUT/apk/lib/arm64-v8a/libpntgpu.so"
cp "$ROOT/build/android/pntsound" "$OUT/apk/lib/arm64-v8a/libpntsound.so"
cp "$ROOT/build/android/pntsetup" "$OUT/apk/lib/arm64-v8a/libpntsetup.so"
for f in pntshell.exe pntd3d.dll pntaudio.dll; do
  [[ -f "$ROOT/build/guest/$f" ]] && cp "$ROOT/build/guest/$f" "$OUT/apk/assets/"
done
# Without what only a debugger needs; the files in build/android keep it.
NDK="${ANDROID_NDK_HOME:-}"
if [[ -z "$NDK" ]]; then
  NDK="$(ls -d "$SDK"/ndk/* "$HOME"/Library/Android/sdk/ndk/* "$HOME"/Android/Sdk/ndk/* /opt/android-ndk* 2>/dev/null | sort -V | tail -1 || true)"
fi
STRIP="$(ls "$NDK"/toolchains/llvm/prebuilt/*/bin/llvm-strip 2>/dev/null | head -1 || true)"
[[ -n "$STRIP" ]] && "$STRIP" --strip-debug "$OUT"/apk/lib/arm64-v8a/*.so
# Verify 16 KB ELF LOAD segment (and RELRO) alignment required by Android 15/16.
python3 - "$OUT"/apk/lib/arm64-v8a/*.so <<'PY'
import struct, sys
PAGE = 16384
PT_LOAD, PT_GNU_RELRO = 1, 0x6474e552
bad = False
for path in sys.argv[1:]:
    data = open(path, "rb").read()
    if data[:5] != b"\x7fELF\x02":
        print(f"[apk] {path}: not an ELF64 binary", file=sys.stderr)
        bad = True
        continue
    phoff = struct.unpack_from("<Q", data, 32)[0]
    phentsize, phnum = struct.unpack_from("<HH", data, 54)
    loads, relros = [], []
    for i in range(phnum):
        p_type, p_flags, p_offset, p_vaddr, _, p_filesz, p_memsz, p_align = struct.unpack_from(
            "<IIQQQQQQ", data, phoff + i * phentsize
        )
        if p_type == PT_LOAD:
            loads.append((p_offset, p_vaddr, p_memsz, p_align))
            if p_align < PAGE or (p_offset % PAGE) != (p_vaddr % PAGE):
                print(
                    f"[apk] {path}: LOAD segment unaligned for 16 KB "
                    f"(offset={p_offset:#x} vaddr={p_vaddr:#x} align={p_align:#x})",
                    file=sys.stderr,
                )
                bad = True
        elif p_type == PT_GNU_RELRO:
            relros.append((p_vaddr, p_memsz))
    for rv, rms in relros:
        rend = rv + rms
        if rend % PAGE != 0:
            covers_tail = any(lv <= rv and rend == lv + lms for _, lv, lms, _ in loads)
            if not covers_tail:
                print(
                    f"[apk] {path}: GNU_RELRO end {rend:#x} is not 16 KB aligned",
                    file=sys.stderr,
                )
                bad = True
if bad:
    sys.exit(1)
PY
cp "$OUT/base.apk" "$OUT/unsigned.apk"
(cd "$OUT/dex" && zip -q -X "$OUT/unsigned.apk" classes.dex)
(cd "$OUT/apk" && zip -q -X -r "$OUT/unsigned.apk" lib assets)

ZIPALIGN_PAGE=(-p)
if grep -q -- '-P ' <<<"$("$BT/zipalign" 2>&1 || true)"; then
  ZIPALIGN_PAGE=(-P 16)
fi
"$BT/zipalign" -f "${ZIPALIGN_PAGE[@]}" 4 "$OUT/unsigned.apk" "$OUT/aligned.apk"
KS="${POCKETNT_KEYSTORE:-$HOME/.android/debug.keystore}"
"$BT/apksigner" sign --ks "$KS" --ks-pass "pass:${POCKETNT_KS_PASS:-android}" \
  --out "$OUT/PocketNT.apk" "$OUT/aligned.apk"
echo "[apk] $OUT/PocketNT.apk"
