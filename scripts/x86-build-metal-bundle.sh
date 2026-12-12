#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Cross-compile x86_64 XnuCpuMetal.bundle (Metal plugin + xm2v-remote client.c/switch.c)
# locally on x86_64 Linux using LLVM clang + lld and MacOSX26.1.sdk.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SDK="${SDK:-$ROOT/build/dvm/toolchains/sdks/MacOSX26.1.sdk}"
OUT="${1:-$ROOT/build/macos26-intel/XnuCpuMetal.bundle}"

if [ -n "${LLVM_BIN:-}" ]; then
  [ -x "$LLVM_BIN/clang" ] || { echo "x86-build-metal-bundle: LLVM_BIN=$LLVM_BIN missing clang" >&2; exit 1; }
  PATH="$LLVM_BIN:$PATH"
else
  for _llvm_ver in 19 20 21 18; do
    if [ -x "/usr/lib/llvm-${_llvm_ver}/bin/clang" ] && [ -x "/usr/lib/llvm-${_llvm_ver}/bin/ld64.lld" ]; then
      PATH="/usr/lib/llvm-${_llvm_ver}/bin:$PATH"
      break
    fi
  done
fi
command -v clang >/dev/null 2>&1 || { echo "x86-build-metal-bundle: missing clang (install clang-19 lld-19 or set LLVM_BIN)" >&2; exit 1; }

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
  -Wl,-adhoc_codesign \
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
  -Wl,-adhoc_codesign \
  -framework Foundation -framework Metal -framework IOKit -framework IOSurface -framework IOGPU \
  -Wno-deprecated-declarations \
  -o "$OUT/Contents/MacOS/XnuCpuMetal"

echo "=== Built x86_64 Metal bundle: $OUT ==="
ls -lh "$OUT/Contents/MacOS/XnuCpuMetal" "$OUT/Contents/Frameworks/libxnu_m2v.dylib"
file "$OUT/Contents/MacOS/XnuCpuMetal" "$OUT/Contents/Frameworks/libxnu_m2v.dylib"

OUT_DIR="$(dirname "$OUT")"
SIGNED_TARGETS=("$OUT")
rm -f "$OUT_DIR/xnu-desktop" "$OUT_DIR/libxnu_prelogin_win.dylib"

# 3. Build x86_64 CoreAudio HAL AudioServerPlugIn (XnuAudio.driver)
if [ -f "$ROOT/tools/hosted/xnu-audio-plugin.c" ] && [ -f "$ROOT/tools/hosted/XnuAudio-Info.plist" ]; then
  AUDIO_DRV="$OUT_DIR/XnuAudio.driver"
  rm -rf "$AUDIO_DRV"
  mkdir -p "$AUDIO_DRV/Contents/MacOS"
  cp -f "$ROOT/tools/hosted/XnuAudio-Info.plist" "$AUDIO_DRV/Contents/Info.plist"
  clang -target x86_64-apple-macos15 -fuse-ld=lld -bundle -O2 -Wall -Wextra -Werror \
    -isysroot "$SDK" \
    -I"$ROOT/tools/hosted" \
    -Wl,-adhoc_codesign \
    "$ROOT/tools/hosted/xnu-audio-plugin.c" \
    -framework CoreAudio -framework CoreFoundation -framework IOKit \
    -o "$AUDIO_DRV/Contents/MacOS/XnuAudio"
  echo "=== Built x86_64 CoreAudio HAL plugin: $AUDIO_DRV ==="
  ls -lh "$AUDIO_DRV/Contents/MacOS/XnuAudio"
  SIGNED_TARGETS+=("$AUDIO_DRV")
fi

# 5. Build x86_64 bidirectional clipboard LaunchAgent (xnu-clip-agent)
if [ -f "$ROOT/tools/hosted/xnu-clip-agent.m" ]; then
  clang -target x86_64-apple-macos15 -fuse-ld=lld -O2 -fobjc-arc -Wall -Wextra -Werror \
    -isysroot "$SDK" \
    -I"$ROOT/tools/hosted" \
    -Wl,-adhoc_codesign \
    "$ROOT/tools/hosted/xnu-clip-agent.m" \
    -framework AppKit -framework IOKit \
    -o "$OUT_DIR/xnu-clip-agent"
  echo "=== Built x86_64 clipboard agent: $OUT_DIR/xnu-clip-agent ==="
  ls -lh "$OUT_DIR/xnu-clip-agent"
  SIGNED_TARGETS+=("$OUT_DIR/xnu-clip-agent")
fi

# 5b. Build x86_64 macOS Host Control menu bar app (XnuHostBar.app)
if [ -f "$ROOT/tools/hosted/XnuHostBar.m" ] && [ -f "$ROOT/tools/hosted/XnuHostBar-Info.plist" ]; then
  HOSTBAR_APP="$OUT_DIR/XnuHostBar.app"
  rm -rf "$HOSTBAR_APP"
  mkdir -p "$HOSTBAR_APP/Contents/MacOS"
  cp -f "$ROOT/tools/hosted/XnuHostBar-Info.plist" "$HOSTBAR_APP/Contents/Info.plist"
  clang -target x86_64-apple-macos15 -fuse-ld=lld -O2 -fobjc-arc -Wall -Wextra -Werror \
    -isysroot "$SDK" \
    -I"$ROOT/tools/hosted" \
    -Wl,-adhoc_codesign \
    "$ROOT/tools/hosted/XnuHostBar.m" \
    -framework AppKit -framework Foundation \
    -o "$HOSTBAR_APP/Contents/MacOS/XnuHostBar"
  echo "=== Built x86_64 Host Control menu bar app: $HOSTBAR_APP ==="
  ls -lh "$HOSTBAR_APP/Contents/MacOS/XnuHostBar"
  SIGNED_TARGETS+=("$HOSTBAR_APP")
fi

# 5c. Build x86_64 com.apple.BlueTool XPC responder (xnu-bluetool) for native bluetoothd H4
if [ -f "$ROOT/tools/hosted/xnu-bluetool.c" ]; then
  clang -target x86_64-apple-macos15 -fuse-ld=lld -O2 -Wall -Wextra -Werror \
    -isysroot "$SDK" \
    -Wl,-adhoc_codesign \
    "$ROOT/tools/hosted/xnu-bluetool.c" \
    -o "$OUT_DIR/xnu-bluetool"
  echo "=== Built x86_64 BlueTool XPC helper: $OUT_DIR/xnu-bluetool ==="
  ls -lh "$OUT_DIR/xnu-bluetool"
  SIGNED_TARGETS+=("$OUT_DIR/xnu-bluetool")
fi

# 5d. Build transient APFS Volume Group & firmlink helper (xnu-apfs-helper).
# Kept out of SIGNED_TARGETS so it is never merged into macos26-os.tc.
if [ -f "$ROOT/tools/hosted/xnu-apfs-helper.c" ] && [ -f "$ROOT/scripts/x86-trustcache.py" ]; then
  APFS_HELPER="$OUT_DIR/xnu-apfs-helper"
  APFS_ENT=$(mktemp)
  cat > "$APFS_ENT" <<'ENT'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>com.apple.private.apfs.set-firmlink</key>
  <true/>
</dict>
</plist>
ENT
  clang -target x86_64-apple-macos15 -fuse-ld=lld -O2 -Wall -Wextra -Werror \
    -isysroot "$SDK" \
    -framework CoreFoundation -framework IOKit \
    -Wl,-adhoc_codesign \
    "$ROOT/tools/hosted/xnu-apfs-helper.c" \
    -o "$APFS_HELPER"
  python3 "$ROOT/scripts/x86-trustcache.py" sign \
    --identifier com.xnulinux.apfs-helper \
    --entitlements "$APFS_ENT" \
    "$APFS_HELPER"
  rm -f "$APFS_ENT"
  echo "=== Built x86_64 transient APFS helper: $APFS_HELPER ==="
  ls -lh "$APFS_HELPER"
fi

# 6. Finalize Apple-compatible ad-hoc signatures (adds empty 8-byte CSSLOT_SIGNATURESLOT
# required by x86_64 AMFI CoreTrust) and merge CDHashes into the v2 Static TrustCache.
if [ -f "$ROOT/scripts/x86-trustcache.py" ]; then
  echo "=== Finalizing Apple-compatible ad-hoc Mach-O signatures ==="
  python3 "$ROOT/scripts/x86-trustcache.py" sign "${SIGNED_TARGETS[@]}"
  if [ -n "${TRUSTCACHE:-}" ]; then
    TC_OUT="$TRUSTCACHE"
  elif [ "${MACOS_VERSION:-}" = "15" ] || [ -f "$OUT_DIR/macos15-os.apple.tc" ] || [ -f "$OUT_DIR/macos15-os.tc" ]; then
    TC_OUT="$OUT_DIR/macos15-os.tc"
  else
    TC_OUT="$OUT_DIR/macos26-os.tc"
  fi
  TC_BASE="${TRUSTCACHE_BASE:-${TC_OUT%.tc}.apple.tc}"
  if [ -f "$TC_BASE" ] || [ -f "$TC_OUT" ]; then
    echo "=== Merging local Mach-O CDHashes into Static TrustCache: $TC_OUT ==="
    python3 "$ROOT/scripts/x86-trustcache.py" merge \
      --base "$TC_BASE" --out "$TC_OUT" "${SIGNED_TARGETS[@]}"
  fi
fi
