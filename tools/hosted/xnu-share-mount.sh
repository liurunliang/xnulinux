#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# macOS guest helper: auto-mounts the Linux host shared folder (xnu-shared.py)
# into /Volumes/Linux via macOS's native mount_webdav when available.
#
# Installed at /Library/Application Support/xnulinux/xnu-share-mount.sh
# and managed by /Library/LaunchDaemons/xnulinux.share.plist.

MOUNT_POINT="/Volumes/Linux"
URL_FILE="/Library/Application Support/xnulinux/share.url"
DEFAULT_PORT=8765

resolve_url() {
  if [ -r "$URL_FILE" ]; then
    u=$(tr -d '\r\n' < "$URL_FILE")
    [ -n "$u" ] && { echo "$u"; return 0; }
  fi
  # Prefer xnu0 NAT gateway (10.77.0.1), else current default route gateway
  gw=$(/sbin/route -n get default 2>/dev/null | /usr/bin/awk '/gateway:/{print $2; exit}')
  if [ -n "$gw" ]; then
    echo "http://${gw}:${DEFAULT_PORT}/"
  else
    echo "http://10.77.0.1:${DEFAULT_PORT}/"
  fi
}

while true; do
  if ! /sbin/mount | /usr/bin/grep -q " on ${MOUNT_POINT} "; then
    URL=$(resolve_url)
    # Probe WebDAV OPTIONS quickly (1s timeout); stay silent when host share is disabled
    if /usr/bin/curl -fsS -m 1 -X OPTIONS -o /dev/null "$URL" 2>/dev/null; then
      /bin/mkdir -p "$MOUNT_POINT"
      /sbin/mount_webdav -S -v "Linux" "$URL" "$MOUNT_POINT" >/dev/null 2>&1 || true
    fi
  fi
  /bin/sleep 4
done
