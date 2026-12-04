#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Cross-compile x86_64 XnuCpuMetal.bundle (Metal plugin + xm2v-remote client.c/switch.c)
# locally on x86_64 Linux using LLVM clang + lld and MacOSX26.1.sdk.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SDK="${SDK:-$ROOT/build/dvm/toolchains/sdks/MacOSX26.1.sdk}"
OUT="${1:-$ROOT/build/macos26-intel/XnuCpuMetal.bundle}"

[ -d "$SDK" ] || { echo "x86-build-metal-bundle: missing SDK at $SDK" >&2; exit 1; }

python3 "$ROOT/gpu/xnu-m2v-remote/gen.py" >/dev/null

rm -rf "$OUT"
mkdir -p "$OUT/Contents/MacOS" "$OUT/Contents/Frameworks" "$OUT/Contents/Resources"
cp -f "$ROOT/gpu/xnu-cpu-metal/src/xnu-cpu-metal-bundle/Info.plist" "$OUT/Contents/Info.plist"

# 1. Build libxnu_m2v.dylib (xm2v-remote client + boot-arg switch, pure C)
clang -target x86_64-apple-macos15 -fuse-ld=lld -O2 -dynamiclib -DXR_SWITCH \
  -isysroot "$SDK" \
  -I"$ROOT/gpu/xnu-m2v-remote" \
  -I"$ROOT/gpu/xnu-cpu-metal/src/xnu-m2v-bridge/include" \
  -I"$ROOT/gpu/xnu-drm" \
  "$ROOT/gpu/xnu-m2v-remote/client.c" \
  "$ROOT/gpu/xnu-m2v-remote/switch.c" \
  -framework IOKit -framework CoreFoundation \
  -install_name @rpath/libxnu_m2v.dylib \
  -Wno-incompatible-pointer-types-discards-qualifiers \
  -o "$OUT/Contents/Frameworks/libxnu_m2v.dylib"

# 2. Build XnuCpuMetal MH_BUNDLE (ObjC++ IOGPUMetalDevice plugin)
clang++ -target x86_64-apple-macos15 -fuse-ld=lld -bundle -O2 -std=c++20 -fobjc-arc \
  -isysroot "$SDK" \
  -F"$SDK/System/Library/PrivateFrameworks" \
  -I"$ROOT/gpu/xnu-cpu-metal/src/xnu-m2v-bridge/include" \
  -I"$ROOT/gpu/xnu-cpu-metal/src/xnu-cpu-metal-bundle" \
  "$ROOT/gpu/xnu-cpu-metal/src/xnu-cpu-metal-bundle/XnuCpuMetalPlugin.mm" \
  -L"$OUT/Contents/Frameworks" -lxnu_m2v \
  -Wl,-rpath,@loader_path/../Frameworks \
  -framework Foundation -framework Metal -framework IOKit -framework IOSurface -framework IOGPU \
  -Wno-deprecated-declarations \
  -o "$OUT/Contents/MacOS/XnuCpuMetal"

echo "=== Built x86_64 Metal bundle: $OUT ==="
ls -lh "$OUT/Contents/MacOS/XnuCpuMetal" "$OUT/Contents/Frameworks/libxnu_m2v.dylib"
file "$OUT/Contents/MacOS/XnuCpuMetal" "$OUT/Contents/Frameworks/libxnu_m2v.dylib"

# 3. Build native x86_64 macOS desktop shell & pre-login window helper alongside the bundle
OUT_DIR="$(dirname "$OUT")"
if [ -f "$ROOT/tools/hosted/xnu-desktop.m" ] && [ -f "$ROOT/tools/hosted/xnu-prelogin-win.m" ]; then
  clang -target x86_64-apple-macos15 -fuse-ld=lld -O2 -fobjc-arc -Wall -Wextra -Werror \
    -isysroot "$SDK" -framework Cocoa -framework ImageIO -framework Metal -framework IOKit -lutil \
    "$ROOT/tools/hosted/xnu-desktop.m" -o "$OUT_DIR/xnu-desktop"
  clang -target x86_64-apple-macos15 -fuse-ld=lld -O2 -fobjc-arc -dynamiclib -Wall -Wextra -Werror \
    -isysroot "$SDK" -framework Cocoa \
    "$ROOT/tools/hosted/xnu-prelogin-win.m" -o "$OUT_DIR/libxnu_prelogin_win.dylib"
  echo "=== Built x86_64 macOS desktop shell: $OUT_DIR/xnu-desktop ==="
  ls -lh "$OUT_DIR/xnu-desktop" "$OUT_DIR/libxnu_prelogin_win.dylib"
fi

# 4. Build x86_64 CoreAudio HAL plugin (XnuAudio.driver) if source is present
if [ -f "$ROOT/tools/hosted/xnu-audio.c" ] && [ -f "$ROOT/tools/hosted/xnu-audio-Info.plist" ]; then
  AUDIO_OUT="$OUT_DIR/XnuAudio.driver"
  rm -rf "$AUDIO_OUT"
  mkdir -p "$AUDIO_OUT/Contents/MacOS"
  cp -f "$ROOT/tools/hosted/xnu-audio-Info.plist" "$AUDIO_OUT/Contents/Info.plist"
  clang -target x86_64-apple-macos15 -fuse-ld=lld -bundle -O2 -Wall -Wextra -Werror \
    -isysroot "$SDK" -framework CoreFoundation -framework CoreAudio \
    "$ROOT/tools/hosted/xnu-audio.c" -o "$AUDIO_OUT/Contents/MacOS/XnuAudio"
  echo "=== Built x86_64 CoreAudio HAL driver: $AUDIO_OUT ==="
  ls -lh "$AUDIO_OUT/Contents/MacOS/XnuAudio"
fi
