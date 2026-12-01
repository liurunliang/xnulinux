#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Runs on the console inside the disposable macOS test VM.

wait_for_desktop() {
    old_pid=$1
    old_frames=$2
    attempt=0
    while [ "$attempt" -lt 90 ]; do
        ws_pid=$(/usr/bin/pgrep -x WindowServer | head -n 1)
        frames=$(/usr/sbin/ioreg -r -c XnuIntelFramebuffer | awk '/"XnuPipeFrames"/ {print $NF; exit}')
        finder_pid=$(/usr/bin/pgrep -x Finder | head -n 1)
        if [ -n "$ws_pid" ] && [ "$ws_pid" != "$old_pid" ] &&
           [ "${frames:-0}" -gt "$old_frames" ] && [ -n "$finder_pid" ]; then
            return 0
        fi
        sleep 1
        attempt=$((attempt + 1))
    done
    printf 'm7: last observed WindowServer=%s Finder=%s DisplayPipe frames=%s\n' \
        "${ws_pid:-missing}" "${finder_pid:-missing}" "${frames:-missing}"
    if [ -r /var/log/xnulinux-desktop.log ]; then
        tail -n 15 /var/log/xnulinux-desktop.log
    fi
    return 1
}

if wait_for_desktop '' 0; then
    printf 'm7: WindowServer PID %s, DisplayPipe frames %s\n' "$ws_pid" "$frames"
    if kill -KILL "$ws_pid" && wait_for_desktop "$ws_pid" "$frames"; then
        printf 'm7: WindowServer restarted at PID %s, DisplayPipe frames %s\n' "$ws_pid" "$frames"
        printf 'm7: %s\n' 'desktop passed'
    else
        printf 'm7: %s\n' 'desktop did not recover after WindowServer restart'
    fi
else
    printf 'm7: %s\n' 'WindowServer, Finder or DisplayPipe did not become ready'
fi
sync
/sbin/halt -q
