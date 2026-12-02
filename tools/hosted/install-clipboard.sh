#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Install xnu-clip-agent LaunchAgent inside a hosted macOS 26.x (APFS or HFS+) guest.
#
# Run inside macOS:
#   sudo bash install-clipboard.sh [path/to/xnu-clip-agent]
set -euo pipefail

BIN_SRC="${1:-$(cd "$(dirname "$0")" && pwd)/xnu-clip-agent}"
if [ ! -f "$BIN_SRC" ]; then
  echo "install-clipboard: missing $BIN_SRC (build with scripts/x86-build-metal-bundle.sh first)" >&2
  exit 1
fi

mkdir -p "/Library/Application Support/xnulinux" /Library/LaunchAgents
cp -f "$BIN_SRC" "/Library/Application Support/xnulinux/xnu-clip-agent"
chmod 0755 "/Library/Application Support/xnulinux/xnu-clip-agent"

cat > /Library/LaunchAgents/xnulinux.clipboard.plist <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key>
  <string>xnulinux.clipboard</string>
  <key>LimitLoadToSessionType</key>
  <string>Aqua</string>
  <key>RunAtLoad</key>
  <true/>
  <key>KeepAlive</key>
  <true/>
  <key>ProgramArguments</key>
  <array>
    <string>/Library/Application Support/xnulinux/xnu-clip-agent</string>
  </array>
</dict>
</plist>
PLIST
chmod 0644 /Library/LaunchAgents/xnulinux.clipboard.plist
echo "Installed xnu-clip-agent LaunchAgent. Log out/in or reboot to activate bidirectional clipboard."
