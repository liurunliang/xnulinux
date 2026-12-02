#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# test/test_caps_open.mm, for a system whose GPU is the host's through Venus (the hosted system; a macOS runner has
# lavapipe only, whose device is never opened behind the Metal device). The system needs no compiler:
#   test-caps-open.sh build [arch]      on a Mac: the test's three files, in build/
#   test-caps-open.sh run <dir> [arch]  in the hosted system: the test, from a copy of those files in <dir>
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ARCH="${2:-arm64}"
if [ "${1:-}" = run ]; then
  ARCH="${3:-arm64}"
  exec "$2/test_caps_open_${ARCH}" /Library/GPUBundles/XnuCpuMetal.bundle venus "$2/caps_first_use_${ARCH}.dylib"
fi
[ "${1:-}" = build ] || { sed -n '3,6p' "$0"; exit 2; }
SDK="$(xcrun --show-sdk-path)"
mkdir -p "$ROOT/build"

/usr/bin/clang++ -arch "$ARCH" -O2 -fobjc-arc -isysroot "$SDK" -dynamiclib \
  "$ROOT/test/test_caps_open_hooks.mm" \
  -framework Foundation -framework IOKit \
  -install_name "@executable_path/test_caps_open_hooks_${ARCH}.dylib" \
  -o "$ROOT/build/test_caps_open_hooks_${ARCH}.dylib"
/usr/bin/clang++ -arch "$ARCH" -O2 -fobjc-arc -isysroot "$SDK" \
  "$ROOT/test/test_caps_open.mm" "$ROOT/build/test_caps_open_hooks_${ARCH}.dylib" \
  -framework Foundation -framework Metal -framework IOKit \
  -o "$ROOT/build/test_caps_open_${ARCH}"
/usr/bin/clang -arch "$ARCH" -dynamiclib -isysroot "$SDK" -Wl,-undefined,dynamic_lookup \
  "$ROOT/test/caps_first_use.c" -o "$ROOT/build/caps_first_use_${ARCH}.dylib"
ls "$ROOT/build/test_caps_open_${ARCH}" "$ROOT/build/test_caps_open_hooks_${ARCH}.dylib" "$ROOT/build/caps_first_use_${ARCH}.dylib"
