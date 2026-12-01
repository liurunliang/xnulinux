# SPDX-License-Identifier: GPL-2.0-only
# fsck.hfsplus -n can report success even when XNU will refuse the dirty volume.
hfs_is_dirty() {
  python3 -c '
import struct, sys
with open(sys.argv[1], "rb") as f:
    f.seek(1024)
    hdr = f.read(8)
if len(hdr) == 8:
    sig, _ver, attrs = struct.unpack(">2sHI", hdr)
    if sig == b"H+" and (((attrs & 0x100) == 0) or ((attrs & 0x800) != 0)):
        sys.exit(0)
sys.exit(1)
' "$1" 2>/dev/null
}
