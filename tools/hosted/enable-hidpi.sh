#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Enable native macOS Retina / HiDPI display scaling overrides for XnuFramebuffer
# (EDID Vendor "XNU" = 0x61d5, Product = 0x2600).
#
# Run directly inside hosted macOS Tahoe (APFS or HFS+):
#   sudo bash enable-hidpi.sh
#
# Or apply offline to a mounted macOS Data/root volume:
#   bash enable-hidpi.sh --root /mnt
set -euo pipefail

ROOT_PREFIX=""
while [ $# -gt 0 ]; do
  case "$1" in
    --root)
      ROOT_PREFIX="${2%/}"
      shift 2
      ;;
    -h|--help)
      echo "Usage: $0 [--root /mount/point]"
      exit 0
      ;;
    *)
      echo "enable-hidpi: unknown argument: $1" >&2
      exit 2
      ;;
  esac
done

PREF_DIR="${ROOT_PREFIX}/Library/Preferences"
OVR_DIR="${ROOT_PREFIX}/Library/Displays/Contents/Resources/Overrides/DisplayVendorID-61d5"
OVR_FILE="${OVR_DIR}/DisplayProductID-2600"
WS_PLIST="${PREF_DIR}/com.apple.windowserver.plist"

mkdir -p "$PREF_DIR" "$OVR_DIR"

python3 - "$WS_PLIST" "$OVR_FILE" <<'PY'
import plistlib
import struct
import sys
from pathlib import Path

ws_path = Path(sys.argv[1])
ovr_path = Path(sys.argv[2])

# 1. Enable HiDPI display resolutions in WindowServer preferences
ws = {}
if ws_path.is_file():
    try:
        ws = plistlib.loads(ws_path.read_bytes())
    except Exception:
        ws = {}
ws["DisplayResolutionEnabled"] = True
ws_path.write_bytes(plistlib.dumps(ws, fmt=plistlib.FMT_BINARY))

# 2. Build CoreDisplay scale-resolutions for XnuFramebuffer (0x61d5 / 0x2600).
# Each HiDPI logical resolution (W, H) needs both the HiDPI entry (flags=1)
# and its 2x backing resolution (2*W, 2*H) so macOS offers crisp 2x Retina
# modes across 1080p, 1440p, 16:10 Retina, 4K, and 5K displays.
logical_hidpi = [
    # 16:9 (1080p, 1440p, 4K, 5K)
    (960, 540),
    (1280, 720),
    (1440, 810),
    (1600, 900),
    (1920, 1080),
    (2048, 1152),
    (2304, 1296),
    (2560, 1440),
    (2880, 1620),
    (3008, 1692),
    (3200, 1800),
    # 16:10 (MacBook / 2560x1600 / 2880x1800 / 3840x2400)
    (1280, 800),
    (1440, 900),
    (1680, 1050),
    (1920, 1200),
]

scale_res = []
seen = set()

def add_entry(w, h, hidpi):
    key = (w, h, hidpi)
    if key in seen:
        return
    seen.add(key)
    if hidpi:
        scale_res.append(struct.pack(">IIII", w, h, 1, 0x00200000))
    else:
        scale_res.append(struct.pack(">II", w, h))

for w, h in logical_hidpi:
    add_entry(w, h, True)
    add_entry(w * 2, h * 2, True)
    add_entry(w * 2, h * 2, False)

override = {
    "DisplayVendorID": 0x61d5,
    "DisplayProductID": 0x2600,
    "DisplayProductName": "XnuRetina Display",
    "scale-resolutions": scale_res,
}
ovr_path.write_bytes(plistlib.dumps(override, fmt=plistlib.FMT_XML))
print(f"Wrote {ws_path}")
print(f"Wrote {ovr_path} ({len(scale_res)} scale-resolution entries)")
PY

chmod 0644 "$WS_PLIST" "$OVR_FILE"
echo "HiDPI overrides installed. Reboot (or restart WindowServer) and select a Retina/HiDPI mode in System Settings -> Displays."
