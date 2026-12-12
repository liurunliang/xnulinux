#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Prepare a native Intel macOS 26.x APFS installation (Data volume, live macOS root,
# or raw APFS disk image on a macOS host) for zero-hypervisor xnulinux x86_64 boot.
#
# Installs:
#   - XnuCpuMetal.bundle   (/Library/GPUBundles/)
#   - XnuAudio.driver      (/Library/Audio/Plug-Ins/HAL/)
#   - xnu-clip-agent       (/Library/Application Support/xnulinux/ + LaunchAgent)
#   - Retina HiDPI display overrides (DisplayVendorID-61d5/DisplayProductID-2600)
#   - Hosted LaunchDaemons (xnulinux.shell, xnulinux.awake, xnulinux.preboot)
#     and LaunchAgents (xnulinux.nosaver, xnulinux.clipboard)
#   - ANSI keyboard type, sysctl.conf, and launchd disabled.plist
#   - Optional: local admin auto-login user (--create-user) and keybag reset (--clear-keybags)
#
# Usage:
#   # Run directly inside macOS 26.7.3 (or against a mounted Data volume):
#   sudo bash scripts/x86-prep-apfs.sh --target / [--artifacts build/macos26-intel]
#   sudo bash scripts/x86-prep-apfs.sh --target "/Volumes/Macintosh HD - Data" --sys "/Volumes/Macintosh HD"
#
#   # Run on a macOS host against a raw APFS disk image (attaches, configures, writes .conf, detaches):
#   sudo bash scripts/x86-prep-apfs.sh --image /path/to/macos26-root.apfs [--create-user] [--clear-keybags]
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
ARTIFACTS="$ROOT/build/macos26-intel"
TARGET=""
SYS_ROOT=""
IMAGE=""
CREATE_USER=0
CLEAR_KEYBAGS=0

usage() {
  cat <<'EOF'
Usage: scripts/x86-prep-apfs.sh [options]

Target (pick one):
  --target DIR       Writable APFS Data volume mount point (or "/" when running inside macOS)
  --image FILE       Raw APFS disk image (macOS host only; mounts via hdiutil/diskutil and writes FILE.conf)

Options:
  --sys DIR          Read-only System volume mount point (used with --create-user for User Template; default: /)
  --artifacts DIR    Directory containing XnuCpuMetal.bundle, XnuAudio.driver, xnu-clip-agent
                     (default: build/macos26-intel)
  --create-user      Create local auto-login admin user (xnu/xnulinux) and skip Setup Assistant
  --clear-keybags    Remove private/var/keybags/* so applekeystored creates a fresh keybag for hosted boot
  -h, --help         Show this help
EOF
}

while [ $# -gt 0 ]; do
  case "$1" in
    --target)         TARGET="${2%/}"; [ -z "$TARGET" ] && TARGET="/"; shift 2 ;;
    --sys)            SYS_ROOT="${2%/}"; [ -z "$SYS_ROOT" ] && SYS_ROOT="/"; shift 2 ;;
    --image)          IMAGE="$2"; shift 2 ;;
    --artifacts)      ARTIFACTS="$2"; shift 2 ;;
    --create-user)    CREATE_USER=1; shift ;;
    --clear-keybags)  CLEAR_KEYBAGS=1; shift ;;
    -h|--help)        usage; exit 0 ;;
    *)                echo "x86-prep-apfs: unknown option: $1" >&2; usage >&2; exit 2 ;;
  esac
done

if [ -n "$IMAGE" ] && [ -n "$TARGET" ]; then
  echo "x86-prep-apfs: pass either --target or --image, not both" >&2
  exit 2
fi
if [ -z "$IMAGE" ] && [ -z "$TARGET" ]; then
  usage >&2
  exit 2
fi

DEV=""
TMP_MNT=""
cleanup() {
  if [ -n "$TMP_MNT" ]; then
    for m in "$TMP_MNT/data" "$TMP_MNT/sys"; do
      [ -d "$m" ] && diskutil unmount force "$m" >/dev/null 2>&1 || true
    done
    rmdir "$TMP_MNT/data" "$TMP_MNT/sys" "$TMP_MNT" 2>/dev/null || true
  fi
  if [ -n "$DEV" ]; then
    hdiutil detach "$DEV" -force >/dev/null 2>&1 || true
  fi
}
trap cleanup EXIT

if [ -n "$IMAGE" ]; then
  if [ "$(uname -s)" != "Darwin" ]; then
    echo "x86-prep-apfs: --image requires a macOS host (hdiutil/diskutil)." >&2
    echo "On Linux, build a native APFS image directly with: python3 scripts/x86-mk-apfs.py" >&2
    exit 1
  fi
  [ -f "$IMAGE" ] || { echo "x86-prep-apfs: image not found: $IMAGE" >&2; exit 1; }
  echo "=== Attaching $IMAGE ==="
  DEV=$(hdiutil attach -imagekey diskimage-class=CRawDiskImage -nomount "$IMAGE" 2>/dev/null \
    | awk '/GUID_partition_scheme|Apple_APFS/{print $1; exit}')
  [ -n "$DEV" ] || { echo "x86-prep-apfs: failed to attach $IMAGE" >&2; exit 1; }
  sleep 2
  BASE_DEV=$(basename "$DEV")

  # Locate APFS container volumes synthesized from this disk
  DATA_DEV=""
  SYS_DEV=""
  for v in $(diskutil list | awk '/APFS Volume/ {print $NF}'); do
    info=$(diskutil info "$v" 2>/dev/null || true)
    echo "$info" | grep -Eq "APFS Physical Store: *${BASE_DEV}(s[0-9]+)?$" || continue
    if echo "$info" | grep -qi "Role.*Data"; then
      DATA_DEV="$v"
    elif echo "$info" | grep -qi "Role.*System"; then
      SYS_DEV="$v"
    elif [ -z "$DATA_DEV" ] && ! echo "$info" | grep -qiE "Role.*(Preboot|Recovery|VM)"; then
      DATA_DEV="$v"
    fi
  done
  if [ -z "$DATA_DEV" ] && [ -n "$SYS_DEV" ]; then
    DATA_DEV="$SYS_DEV"
  fi
  [ -n "$DATA_DEV" ] || { echo "x86-prep-apfs: no writable APFS Data/System volume found on $DEV" >&2; exit 1; }

  TMP_MNT=$(mktemp -d /tmp/xnu-prep-apfs.XXXXXX)
  mkdir -p "$TMP_MNT/data" "$TMP_MNT/sys"
  diskutil mount -mountPoint "$TMP_MNT/data" "$DATA_DEV" >/dev/null
  diskutil enableOwnership "$TMP_MNT/data" >/dev/null 2>&1 || true
  TARGET="$TMP_MNT/data"
  if [ -n "$SYS_DEV" ] && [ "$SYS_DEV" != "$DATA_DEV" ]; then
    diskutil mount readOnly -mountPoint "$TMP_MNT/sys" "$SYS_DEV" >/dev/null
    SYS_ROOT="$TMP_MNT/sys"
  else
    SYS_ROOT="$TARGET"
  fi
  echo "Mounted writable volume $DATA_DEV -> $TARGET (system=${SYS_DEV:-same})"
fi

[ -d "$TARGET" ] || { echo "x86-prep-apfs: target directory not found: $TARGET" >&2; exit 1; }
[ -n "$SYS_ROOT" ] || SYS_ROOT="$TARGET"
[ "$TARGET" = "/" ] && TPREFIX="" || TPREFIX="$TARGET"

echo "=== Preparing APFS volume at $TARGET (artifacts: $ARTIFACTS) ==="

# 1. Optional keybag clear (for cloned VM/Mac disks)
if [ "$CLEAR_KEYBAGS" = 1 ]; then
  echo "Clearing $TPREFIX/private/var/keybags/* ..."
  rm -f "$TPREFIX"/private/var/keybags/*
fi

# 2. Optional auto-login user creation
if [ "$CREATE_USER" = 1 ]; then
  USER_TMPL="$SYS_ROOT/System/Library/User Template"
  [ -d "$USER_TMPL" ] || USER_TMPL="/System/Library/User Template"
  echo "Configuring local admin user (xnu/xnulinux) via tools/hosted/gui-user.py ..."
  python3 "$ROOT/tools/hosted/gui-user.py" "$TARGET" "$USER_TMPL"
fi

# 3. Stage XnuCpuMetal.bundle
mkdir -p "$TPREFIX/Library/GPUBundles" \
         "$TPREFIX/Library/Audio/Plug-Ins/HAL" \
         "$TPREFIX/Library/Application Support/xnulinux" \
         "$TPREFIX/Library/LaunchDaemons" \
         "$TPREFIX/Library/LaunchAgents" \
         "$TPREFIX/Library/Preferences" \
         "$TPREFIX/private/etc" \
         "$TPREFIX/private/var/db/com.apple.xpc.launchd"

if [ -d "$ARTIFACTS/XnuCpuMetal.bundle" ]; then
  if [ -d "$TPREFIX/System/Library/Extensions" ] && [ -w "$TPREFIX/System/Library/Extensions" ]; then
    rm -rf "$TPREFIX/System/Library/Extensions/XnuCpuMetal.bundle" "$TPREFIX/Library/GPUBundles/XnuCpuMetal.bundle"
    cp -R "$ARTIFACTS/XnuCpuMetal.bundle" "$TPREFIX/System/Library/Extensions/XnuCpuMetal.bundle"
    chown -R 0:0 "$TPREFIX/System/Library/Extensions/XnuCpuMetal.bundle" 2>/dev/null || true
    chmod -R go-w "$TPREFIX/System/Library/Extensions/XnuCpuMetal.bundle"
    echo "  [OK] XnuCpuMetal.bundle -> /System/Library/Extensions/"
  else
    rm -rf "$TPREFIX/Library/GPUBundles/XnuCpuMetal.bundle"
    cp -R "$ARTIFACTS/XnuCpuMetal.bundle" "$TPREFIX/Library/GPUBundles/XnuCpuMetal.bundle"
    chown -R 0:0 "$TPREFIX/Library/GPUBundles/XnuCpuMetal.bundle" 2>/dev/null || true
    chmod -R go-w "$TPREFIX/Library/GPUBundles/XnuCpuMetal.bundle"
    echo "  [OK] XnuCpuMetal.bundle -> /Library/GPUBundles/"
  fi
else
  echo "  [WARN] missing $ARTIFACTS/XnuCpuMetal.bundle (build with scripts/x86-build-metal-bundle.sh)"
fi

# 4. Stage XnuAudio.driver (bidirectional CoreAudio)
HAS_AUDIO=0
if [ -d "$ARTIFACTS/XnuAudio.driver" ]; then
  rm -rf "$TPREFIX/Library/Audio/Plug-Ins/HAL/XnuAudio.driver"
  cp -R "$ARTIFACTS/XnuAudio.driver" "$TPREFIX/Library/Audio/Plug-Ins/HAL/XnuAudio.driver"
  chown -R 0:0 "$TPREFIX/Library/Audio/Plug-Ins/HAL/XnuAudio.driver" 2>/dev/null || true
  chmod -R go-w "$TPREFIX/Library/Audio/Plug-Ins/HAL/XnuAudio.driver"
  HAS_AUDIO=1
  echo "  [OK] XnuAudio.driver"
else
  echo "  [WARN] missing $ARTIFACTS/XnuAudio.driver (build with scripts/x86-build-metal-bundle.sh)"
fi

# 5. Stage xnu-clip-agent (bidirectional clipboard)
if [ -f "$ARTIFACTS/xnu-clip-agent" ]; then
  cp -f "$ARTIFACTS/xnu-clip-agent" "$TPREFIX/Library/Application Support/xnulinux/xnu-clip-agent"
  chmod 0755 "$TPREFIX/Library/Application Support/xnulinux/xnu-clip-agent"
  chown 0:0 "$TPREFIX/Library/Application Support/xnulinux/xnu-clip-agent" 2>/dev/null || true
  cat > "$TPREFIX/Library/LaunchAgents/xnulinux.clipboard.plist" <<'PLIST'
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
  chmod 0644 "$TPREFIX/Library/LaunchAgents/xnulinux.clipboard.plist"
  echo "  [OK] xnu-clip-agent + LaunchAgent"
else
  echo "  [WARN] missing $ARTIFACTS/xnu-clip-agent (build with scripts/x86-build-metal-bundle.sh)"
fi

# 5b. Stage XnuHostBar.app (Host Control Bridge menu bar app over /dev/xnuchan1)
if [ -d "$ARTIFACTS/XnuHostBar.app" ]; then
  rm -rf "$TPREFIX/Library/Application Support/xnulinux/XnuHostBar.app"
  cp -R "$ARTIFACTS/XnuHostBar.app" "$TPREFIX/Library/Application Support/xnulinux/XnuHostBar.app"
  chown -R 0:0 "$TPREFIX/Library/Application Support/xnulinux/XnuHostBar.app" 2>/dev/null || true
  chmod -R go-w "$TPREFIX/Library/Application Support/xnulinux/XnuHostBar.app"
  chmod 0755 "$TPREFIX/Library/Application Support/xnulinux/XnuHostBar.app/Contents/MacOS/XnuHostBar"
  cat > "$TPREFIX/Library/LaunchAgents/xnulinux.hostbar.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key>
  <string>xnulinux.hostbar</string>
  <key>LimitLoadToSessionType</key>
  <string>Aqua</string>
  <key>RunAtLoad</key>
  <true/>
  <key>KeepAlive</key>
  <true/>
  <key>ProgramArguments</key>
  <array>
    <string>/Library/Application Support/xnulinux/XnuHostBar.app/Contents/MacOS/XnuHostBar</string>
  </array>
</dict>
</plist>
PLIST
  chmod 0644 "$TPREFIX/Library/LaunchAgents/xnulinux.hostbar.plist"
  echo "  [OK] XnuHostBar.app + LaunchAgent"
fi

# 5c. Stage xnu-bluetool LaunchDaemon (com.apple.BlueTool XPC responder for H4 bluetoothd)
BLUETOOL_SRC="$ARTIFACTS/xnu-bluetool"
if [ -f "$BLUETOOL_SRC" ]; then
  mkdir -p "$TPREFIX/Library/Application Support/xnulinux" "$TPREFIX/Library/LaunchDaemons"
  cp -f "$BLUETOOL_SRC" "$TPREFIX/Library/Application Support/xnulinux/xnu-bluetool"
  chmod 0755 "$TPREFIX/Library/Application Support/xnulinux/xnu-bluetool"
  chown 0:0 "$TPREFIX/Library/Application Support/xnulinux/xnu-bluetool" 2>/dev/null || true
  cat > "$TPREFIX/Library/LaunchDaemons/xnulinux.bluetool.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key>
  <string>xnulinux.bluetool</string>
  <key>RunAtLoad</key>
  <true/>
  <key>MachServices</key>
  <dict>
    <key>com.apple.BlueTool</key>
    <true/>
  </dict>
  <key>POSIXSpawnType</key>
  <string>Adaptive</string>
  <key>ProgramArguments</key>
  <array>
    <string>/Library/Application Support/xnulinux/xnu-bluetool</string>
  </array>
</dict>
</plist>
PLIST
  chmod 0644 "$TPREFIX/Library/LaunchDaemons/xnulinux.bluetool.plist"
  echo "  [OK] xnu-bluetool + xnulinux.bluetool.plist (com.apple.BlueTool XPC)"
fi

# 6. Stage Linux <-> macOS Finder shared folder auto-mounter (/Volumes/Linux)
if [ -f "$ROOT/tools/hosted/xnu-share-mount.sh" ]; then
  cp -f "$ROOT/tools/hosted/xnu-share-mount.sh" "$TPREFIX/Library/Application Support/xnulinux/xnu-share-mount.sh"
  chmod 0755 "$TPREFIX/Library/Application Support/xnulinux/xnu-share-mount.sh"
  chown 0:0 "$TPREFIX/Library/Application Support/xnulinux/xnu-share-mount.sh" 2>/dev/null || true
  cat > "$TPREFIX/Library/LaunchDaemons/xnulinux.share.plist" <<'PLIST'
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
  chmod 0644 "$TPREFIX/Library/LaunchDaemons/xnulinux.share.plist"
  echo "  [OK] xnu-share-mount.sh + xnulinux.share.plist (/Volumes/Linux)"
fi

# 7. Enable Retina HiDPI display overrides & remove any legacy pre-login dummy desktop shims
bash "$ROOT/tools/hosted/enable-hidpi.sh" --root "$TARGET"
rm -f "$TPREFIX/Library/LaunchDaemons/xnulinux.desktop.plist" \
      "$TPREFIX/Library/LaunchDaemons/xnulinux.pboard.plist" \
      "$TPREFIX/Library/LaunchDaemons/xnulinux.thumbnails.plist" \
      "$TPREFIX/Library/LaunchDaemons/xnulinux.quicklook.plist" \
      "$TPREFIX/Library/LaunchDaemons/xnulinux.windowmanager.plist" \
      "$TPREFIX/Library/Application Support/xnulinux/xnu-desktop" \
      "$TPREFIX/Library/Application Support/xnulinux/libxnu_prelogin_win.dylib"

# 8. Hosted LaunchDaemons, LaunchAgents, keyboardtype, sysctl.conf, and disabled.plist
TPREFIX="$TPREFIX" HAS_AUDIO="$HAS_AUDIO" python3 - <<'PY'
import os
import plistlib
from pathlib import Path

root = Path(os.environ["TPREFIX"]) if os.environ["TPREFIX"] else Path("/")
has_audio = os.environ["HAS_AUDIO"] == "1"

def write_plist(rel: str, obj: dict, mode: int = 0o644):
    p = root / rel
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_bytes(plistlib.dumps(obj))
    os.chmod(p, mode)

write_plist("Library/LaunchDaemons/xnulinux.shell.plist", {
    "Label": "xnulinux.shell",
    "ProgramArguments": ["/bin/bash", "-i"],
    "RunAtLoad": True,
    "StandardInPath": "/dev/console",
    "StandardOutPath": "/dev/console",
    "StandardErrorPath": "/dev/console",
    "EnvironmentVariables": {
        "HOME": "/var/root",
        "LOGNAME": "root",
        "USER": "root",
        "SHELL": "/bin/bash",
        "TERM": "dumb",
        "PATH": "/bin:/usr/bin:/sbin:/usr/sbin",
        "PS1": "xnulinux# ",
    },
})

write_plist("Library/LaunchDaemons/xnulinux.awake.plist", {
    "Label": "xnulinux.awake",
    "RunAtLoad": True,
    "ProgramArguments": ["/usr/bin/pmset", "-a", "displaysleep", "0", "sleep", "0", "disksleep", "0"],
})

write_plist("Library/LaunchDaemons/xnulinux.preboot.plist", {
    "Label": "xnulinux.preboot",
    "RunAtLoad": True,
    "ProgramArguments": ["/sbin/mount", "-u", "-o", "rw,nobrowse", "/System/Volumes/Preboot"],
})

write_plist("Library/LaunchAgents/xnulinux.nosaver.plist", {
    "Label": "xnulinux.nosaver",
    "RunAtLoad": True,
    "LimitLoadToSessionType": "Aqua",
    "ProgramArguments": ["/usr/bin/defaults", "-currentHost", "write", "com.apple.screensaver", "idleTime", "-int", "0"],
})

write_plist("Library/Preferences/com.apple.keyboardtype.plist", {
    "keyboardtype": {"22529-4617-0": 40},
})

sysctl_p = root / "private/etc/sysctl.conf"
sysctl_line = "kern.memorystatus_highwater_enabled=0\n"
existing_sysctl = sysctl_p.read_text() if sysctl_p.is_file() else ""
if "kern.memorystatus_highwater_enabled" not in existing_sysctl:
    sysctl_p.write_text(existing_sysctl + sysctl_line)
    os.chmod(sysctl_p, 0o644)

disabled_p = root / "private/var/db/com.apple.xpc.launchd/disabled.plist"
disabled = {}
if disabled_p.is_file():
    try:
        disabled = plistlib.loads(disabled_p.read_bytes())
    except Exception:
        disabled = {}

disable_list = [
    "com.apple.watchdogd",
    "com.apple.iomfb_bics_daemon",
    "com.apple.PerfPowerServices",
    "com.apple.PerfPowerServicesExtended",
    "com.apple.oahd",
    "com.apple.oahd-root-helper",
    "com.apple.wifid",
    "com.apple.kernelmanagerd",
    "com.apple.BlueTool",
]
for label in disable_list:
    disabled[label] = True
# Native Bluetooth runs via bluetoothd H4 UART (/dev/cu.BLTH <-> xnud_bt).
disabled.pop("com.apple.bluetoothd", None)
# Native Wi-Fi runs via airportd + IO80211Family + XnuWifi.kext (/dev/xnu-chan3 <-> xnud_wifi).
disabled.pop("com.apple.airportd", None)

if has_audio:
    disabled.pop("com.apple.audio.coreaudiod", None)
    disabled.pop("com.apple.audiomxd", None)
    disabled.pop("com.apple.AirPlayXPCHelper", None)
else:
    disabled["com.apple.audio.coreaudiod"] = True
    disabled["com.apple.audiomxd"] = True

write_plist("private/var/db/com.apple.xpc.launchd/disabled.plist", disabled)
print(f"  [OK] launchd jobs, keyboardtype, sysctl.conf, disabled.plist ({len(disabled)} entries, audio={'enabled' if has_audio else 'disabled'})")
PY

# 9. Refresh Static TrustCache if local signed binaries & base trustcache exist alongside ARTIFACTS
if [ -f "$ROOT/scripts/x86-trustcache.py" ]; then
  TC_OUT="${TRUSTCACHE:-$ARTIFACTS/macos26-os.tc}"
  TC_BASE="${TRUSTCACHE_BASE:-${TC_OUT%.tc}.apple.tc}"
  if [ -f "$TC_BASE" ] || [ -f "$TC_OUT" ]; then
    TC_TARGETS=()
    [ -d "$ARTIFACTS/XnuCpuMetal.bundle" ] && TC_TARGETS+=("$ARTIFACTS/XnuCpuMetal.bundle")
    [ -d "$ARTIFACTS/XnuAudio.driver" ] && TC_TARGETS+=("$ARTIFACTS/XnuAudio.driver")
    [ -f "$ARTIFACTS/xnu-clip-agent" ] && TC_TARGETS+=("$ARTIFACTS/xnu-clip-agent")
    [ -d "$ARTIFACTS/XnuHostBar.app" ] && TC_TARGETS+=("$ARTIFACTS/XnuHostBar.app")
    if [ "${#TC_TARGETS[@]}" -gt 0 ]; then
      python3 "$ROOT/scripts/x86-trustcache.py" merge --base "$TC_BASE" --out "$TC_OUT" "${TC_TARGETS[@]}" || \
        echo "  [WARN] x86-trustcache.py merge skipped (ensure binaries are built with scripts/x86-build-metal-bundle.sh)" >&2
    fi
  fi
fi

# 10. If running on an image, probe UUIDs and emit sibling .conf after syncing/unmounting
if [ -n "$IMAGE" ]; then
  sync
  cleanup
  DEV=""
  TMP_MNT=""
  CONF="${IMAGE}.conf"
  if python3 "$ROOT/scripts/apfs-probe.py" "$IMAGE" > "$CONF.tmp"; then
    mv "$CONF.tmp" "$CONF"
    echo "=== Wrote $CONF ==="
    cat "$CONF"
  else
    rm -f "$CONF.tmp"
    echo "x86-prep-apfs: warning: apfs-probe.py could not read UUIDs from $IMAGE" >&2
  fi
fi

echo "=== APFS preparation complete ==="
