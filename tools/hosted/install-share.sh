#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Install the Linux <-> macOS Finder shared folder auto-mounter (xnulinux.share)
# inside an existing hosted macOS 26.x (APFS or HFS+) guest.
#
# Run inside macOS:
#   sudo bash install-share.sh [http://host:port/]
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
SRC="$SCRIPT_DIR/xnu-share-mount.sh"
if [ ! -f "$SRC" ]; then
  echo "install-share: missing $SRC" >&2
  exit 1
fi

mkdir -p "/Library/Application Support/xnulinux" /Library/LaunchDaemons
cp -f "$SRC" "/Library/Application Support/xnulinux/xnu-share-mount.sh"
chmod 0755 "/Library/Application Support/xnulinux/xnu-share-mount.sh"

if [ -n "${1:-}" ]; then
  printf '%s\n' "$1" > "/Library/Application Support/xnulinux/share.url"
  chmod 0644 "/Library/Application Support/xnulinux/share.url"
fi

cat > /Library/LaunchDaemons/xnulinux.share.plist <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key>
  <string>xnulinux.share</string>
  <key>RunAtLoad</key>
  <true/>
  <key>KeepAlive</key>
  <true/>
  <key>ProgramArguments</key>
  <array>
    <string>/bin/sh</string>
    <string>/Library/Application Support/xnulinux/xnu-share-mount.sh</string>
  </array>
</dict>
</plist>
PLIST
chmod 0644 /Library/LaunchDaemons/xnulinux.share.plist

launchctl bootout system/xnulinux.share 2>/dev/null || true
launchctl bootstrap system /Library/LaunchDaemons/xnulinux.share.plist 2>/dev/null || true
echo "Installed xnulinux.share LaunchDaemon (/Volumes/Linux will auto-mount when host SHARE_DIR is active)."
