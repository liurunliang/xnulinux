#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Install XnuAudio.driver CoreAudio HAL plugin and enable coreaudiod/audiomxd
# inside a hosted macOS 26.x (APFS or HFS+) guest.
#
# Run inside macOS (after copying XnuAudio.driver next to this script or passing its path):
#   sudo bash install-audio.sh [path/to/XnuAudio.driver]
set -euo pipefail

DRIVER_SRC="${1:-$(cd "$(dirname "$0")" && pwd)/XnuAudio.driver}"
if [ ! -d "$DRIVER_SRC" ]; then
  echo "install-audio: missing $DRIVER_SRC (build with scripts/x86-build-metal-bundle.sh first)" >&2
  exit 1
fi

DST="/Library/Audio/Plug-Ins/HAL/XnuAudio.driver"
mkdir -p /Library/Audio/Plug-Ins/HAL
rm -rf "$DST"
cp -R "$DRIVER_SRC" "$DST"
chown -R root:wheel "$DST"
chmod -R go-w "$DST"

# Ensure coreaudiod and audiomxd are enabled in launchd
launchctl enable system/com.apple.audio.coreaudiod 2>/dev/null || true
launchctl enable system/com.apple.audiomxd 2>/dev/null || true
launchctl kickstart -k system/com.apple.audio.coreaudiod 2>/dev/null || \
  launchctl bootstrap system /System/Library/LaunchDaemons/com.apple.audio.coreaudiod.plist 2>/dev/null || true
launchctl kickstart -k system/com.apple.audiomxd 2>/dev/null || \
  launchctl bootstrap system /System/Library/LaunchDaemons/com.apple.audiomxd.plist 2>/dev/null || true

echo "Installed $DST and started coreaudiod."
