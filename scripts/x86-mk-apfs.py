#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build a native, bootable multi-volume Intel macOS 26.x APFS disk image
entirely on x86_64 Linux (zero macOS machine, zero sudo required).

Supports two APFS layouts:
  --layout split (default):
    Native Apple Read-Only System Volume (ROSV) + Read-Write Data Volume Group:
      - "Macintosh HD"        (Role: System,  RO at /)        — immutable OS (/System, /usr, /bin, /sbin)
      - "Macintosh HD - Data" (Role: Data,    RW at /System/Volumes/Data) — writable /Users, /Library,
                                                                /Applications, /private, etc.
      - Native APFS Volume Group pairing System + Data (shared apfs_volume_group_id)
      - All 19 native APFS Firmlinks from /usr/share/firmlinks (SF_FIRMLINK + com.apple.fs.firmlink)
      - "Preboot"             (Role: Preboot) — /System/Volumes/Preboot/Cryptexes/{OS,App}
      - "VM"                  (Role: VM)      — /System/Volumes/VM native swap volume
  --layout single:
    Legacy single writable System volume + Preboot + VM.

Usage:
    python3 scripts/x86-mk-apfs.py
    python3 scripts/x86-mk-apfs.py --layout split --verify-boot
    python3 scripts/x86-mk-apfs.py --layout split --empty-only --out /tmp/smoke.apfs --size-gb 2
"""
from __future__ import annotations

import argparse
import base64
import gzip
import importlib.util
import os
import plistlib
import re
import selectors
import shutil
import struct
import subprocess
import sys
import threading
import time
import uuid
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SCRIPT_DIR = Path(__file__).resolve().parent
BASE_ROOT = ROOT if SCRIPT_DIR.name == "scripts" else SCRIPT_DIR
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from x86_host_util import find_hfs_tool, find_installed_fki_xnu_ko, stage_kernel_modules  # noqa: E402

APFS_GPT_TYPE = bytes.fromhex("ef57347c0000aa11aa1100306543ecac")


def _find_script(name: str) -> Path:
    for cand in (SCRIPT_DIR / name, BASE_ROOT / "scripts" / name, Path("/usr/libexec/xnulinux") / name):
        if cand.is_file():
            return cand
    raise RuntimeError(f"x86-mk-apfs: missing helper script {name}")


def _load_trustcache_mod():
    tc_path = _find_script("x86-trustcache.py")
    spec = importlib.util.spec_from_file_location("x86_trustcache", tc_path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = mod
    spec.loader.exec_module(mod)
    return mod


def uuid_to_gpt_bytes(u: uuid.UUID) -> bytes:
    """Encode a UUID in GPT mixed-endian layout."""
    b = u.bytes
    return b[0:4][::-1] + b[4:6][::-1] + b[6:8][::-1] + b[8:16]


def create_gpt_apfs_image(path: Path, size_bytes: int) -> None:
    """Create a sparse raw disk image with Protective MBR + GPT containing one Apple_APFS partition."""
    sector_size = 512
    size_bytes = (size_bytes // 4096) * 4096
    total_lbas = size_bytes // sector_size
    if total_lbas < 16384:
        raise ValueError("APFS image must be at least 8 MiB")

    first_usable = 34
    last_usable = total_lbas - 34
    part_start = 4096  # 2 MiB aligned
    part_end = ((last_usable + 1) // 8) * 8 - 1  # 4 KiB-aligned partition length

    disk_guid = uuid_to_gpt_bytes(uuid.uuid4())
    part_guid = uuid_to_gpt_bytes(uuid.uuid4())

    num_parts = 128
    part_entry_size = 128
    entries = bytearray(num_parts * part_entry_size)
    part_name = "Apple_APFS".encode("utf-16le")
    struct.pack_into("<16s16sQQQ", entries, 0, APFS_GPT_TYPE, part_guid, part_start, part_end, 0)
    entries[56 : 56 + len(part_name)] = part_name
    entries_crc = zlib.crc32(entries) & 0xFFFFFFFF

    def build_gpt_header(current_lba: int, backup_lba: int, entries_lba: int) -> bytes:
        hdr = bytearray(sector_size)
        struct.pack_into(
            "<8sIIIIQQQQ16sQIII",
            hdr,
            0,
            b"EFI PART",
            0x00010000,
            92,
            0,
            0,
            current_lba,
            backup_lba,
            first_usable,
            last_usable,
            disk_guid,
            entries_lba,
            num_parts,
            part_entry_size,
            entries_crc,
        )
        hdr_crc = zlib.crc32(hdr[:92]) & 0xFFFFFFFF
        struct.pack_into("<I", hdr, 16, hdr_crc)
        return bytes(hdr)

    mbr = bytearray(sector_size)
    mbr_lba_cnt = min(total_lbas - 1, 0xFFFFFFFF)
    struct.pack_into(
        "<BBBBBBBBII",
        mbr,
        446,
        0x00,
        0x00,
        0x02,
        0x00,
        0xEE,
        0xFF,
        0xFF,
        0xFF,
        1,
        mbr_lba_cnt,
    )
    mbr[510] = 0x55
    mbr[511] = 0xAA

    primary_hdr = build_gpt_header(1, total_lbas - 1, 2)
    backup_hdr = build_gpt_header(total_lbas - 1, 1, total_lbas - 33)

    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, "wb") as f:
        f.truncate(size_bytes)
        f.seek(0)
        f.write(mbr)
        f.write(primary_hdr)
        f.write(entries)
        f.seek((total_lbas - 33) * sector_size)
        f.write(entries)
        f.write(backup_hdr)


def hfs_is_dirty(path: Path) -> bool:
    with open(path, "rb") as f:
        f.seek(1024)
        hdr = f.read(8)
    if len(hdr) == 8:
        sig, _ver, attrs = struct.unpack(">2sHI", hdr)
        if sig == b"H+" and (((attrs & 0x100) == 0) or ((attrs & 0x800) != 0)):
            return True
    return False


def ensure_clean_hfs(src: Path) -> None:
    if not hfs_is_dirty(src):
        return
    fsck = find_hfs_tool("fsck.hfsplus", BASE_ROOT)
    if not fsck:
        raise RuntimeError(f"{src} is dirty and fsck.hfsplus was not found")
    print(f"=== Repairing dirty HFS+ source ({src}) with fsck.hfsplus -fy ===")
    subprocess.run([fsck, "-fy", str(src)], check=True)
    if hfs_is_dirty(src):
        raise RuntimeError(f"{src} is still marked dirty after fsck.hfsplus -fy")


def resolve_apfs_helper(work: Path, explicit: Path | None = None) -> Path:
    """Resolve prebuilt entitlement-signed xnu-apfs-helper, or cross-compile from source."""
    candidates: list[Path] = []
    if explicit is not None:
        if not explicit.is_file():
            raise SystemExit(f"x86-mk-apfs: --apfs-helper not found: {explicit}")
        candidates.append(explicit)
    else:
        candidates.extend([
            Path("/usr/share/xnulinux/guest/x86_64/xnu-apfs-helper"),
            Path("/usr/local/share/xnulinux/guest/x86_64/xnu-apfs-helper"),
            BASE_ROOT / "build/macos26-intel/xnu-apfs-helper",
        ])

    for cand in candidates:
        if cand.is_file():
            tc_mod = _load_trustcache_mod()
            sigs = tc_mod.parse_macho_code_signatures(cand.read_bytes(), path=cand, verify_pages=True)
            if not sigs or not sigs[0].pages_verified or not sigs[0].has_entitlements:
                raise SystemExit(
                    f"x86-mk-apfs: invalid or un-entitled xnu-apfs-helper at {cand} "
                    "(rebuild with scripts/x86-build-metal-bundle.sh)"
                )
            print(f"=== Using prebuilt xnu-apfs-helper: {cand} ===")
            return cand

    print("=== Building transient xnu-apfs-helper (Volume Group + Firmlinks) ===")
    return build_apfs_helper(work)


def build_apfs_helper(work: Path) -> Path:
    """Cross-compile and entitlement-sign the transient xnu-apfs-helper Mach-O binary."""
    src = BASE_ROOT / "tools/hosted/xnu-apfs-helper.c"
    sdk = Path(os.environ.get("SDK", str(BASE_ROOT / "build/dvm/toolchains/sdks/MacOSX26.1.sdk")))
    if not src.is_file():
        raise RuntimeError(f"missing {src}")
    if not sdk.is_dir():
        raise RuntimeError(f"missing macOS SDK at {sdk} (needed to compile xnu-apfs-helper)")

    out = work / "xnu-apfs-helper"
    ent = work / "apfs-helper.entitlements.plist"
    ent.write_bytes(plistlib.dumps({"com.apple.private.apfs.set-firmlink": True}, fmt=plistlib.FMT_XML))

    subprocess.run(
        [
            "clang",
            "-target",
            "x86_64-apple-macos15",
            "-fuse-ld=lld",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-isysroot",
            str(sdk),
            "-framework",
            "CoreFoundation",
            "-framework",
            "IOKit",
            "-Wl,-adhoc_codesign",
            str(src),
            "-o",
            str(out),
        ],
        check=True,
    )
    subprocess.run(
        [
            sys.executable,
            str(_find_script("x86-trustcache.py")),
            "sign",
            "--identifier",
            "com.xnulinux.apfs-helper",
            "--entitlements",
            str(ent),
            str(out),
        ],
        check=True,
    )
    return out


def _encode_helper_payload(helper_bin: Path) -> str:
    gz = gzip.compress(helper_bin.read_bytes(), compresslevel=9)
    b64 = base64.b64encode(gz).decode("ascii")
    lines = [b64[i : i + 72] for i in range(0, len(b64), 72)]
    return "\n".join(lines)


def _preboot_plist_snippet(dst_var: str) -> str:
    return f"""mkdir -p "{dst_var}/Library/LaunchDaemons"
cat > "{dst_var}/Library/LaunchDaemons/xnulinux.preboot.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key>
  <string>xnulinux.preboot</string>
  <key>RunAtLoad</key>
  <true/>
  <key>ProgramArguments</key>
  <array>
    <string>/sbin/mount</string>
    <string>-u</string>
    <string>-o</string>
    <string>rw,nobrowse</string>
    <string>/System/Volumes/Preboot</string>
  </array>
</dict>
</plist>
PLIST
chmod 0644 "{dst_var}/Library/LaunchDaemons/xnulinux.preboot.plist"
chown 0:0 "{dst_var}/Library/LaunchDaemons/xnulinux.preboot.plist"
# Strip any legacy pre-login dummy desktop shims copied from older HFS+ roots
rm -f "{dst_var}/Library/LaunchDaemons/xnulinux.desktop.plist" \
      "{dst_var}/Library/LaunchDaemons/xnulinux.pboard.plist" \
      "{dst_var}/Library/LaunchDaemons/xnulinux.thumbnails.plist" \
      "{dst_var}/Library/LaunchDaemons/xnulinux.quicklook.plist" \
      "{dst_var}/Library/LaunchDaemons/xnulinux.windowmanager.plist" \
      "{dst_var}/Library/Application Support/xnulinux/xnu-desktop" \
      "{dst_var}/Library/Application Support/xnulinux/libxnu_prelogin_win.dylib"
"""


def build_guest_script_single(vol_name: str, empty_only: bool) -> str:
    """Return the /bin/sh script for legacy single-System-volume APFS creation."""
    if not empty_only:
        copy_block = (
            r"""
echo "=== [APFS 4/6] Cloning root filesystem into Macintosh HD (Apple ditto) ==="
/usr/bin/find /private/var /private/tmp \( -type s -o -type p \) -delete 2>/dev/null || true
/bin/rm -rf /private/var/folders/* /private/tmp/* 2>/dev/null || true

DST=/Volumes/XnuRoot
for entry in /.*; do
  base="${entry#/}"
  case "$base" in
    .|..|.vol|.file|.DS_Store|.Spotlight-V100|.fseventsd|.Trashes|.HFS+*) continue ;;
  esac
  if [ -L "$entry" ]; then
    /bin/cp -P "$entry" "$DST/$base" || { echo "APFS_BUILD_FAILED dotlink_$base"; /sbin/halt -q; exit 1; }
  elif [ -f "$entry" ]; then
    /usr/bin/ditto "$entry" "$DST/$base" || { echo "APFS_BUILD_FAILED dotfile_$base"; /sbin/halt -q; exit 1; }
  fi
done

for entry in /*; do
  base="${entry#/}"
  case "$base" in
    dev|Volumes|System) continue ;;
  esac
  if [ -L "$entry" ]; then
    /bin/cp -P "$entry" "$DST/$base" || { echo "APFS_BUILD_FAILED link_$base"; /sbin/halt -q; exit 1; }
  elif [ -d "$entry" ] || [ -f "$entry" ]; then
    echo "  cloning /$base ..."
    /usr/bin/ditto "$entry" "$DST/$base" || echo "  note: ditto /$base exited $?"
  fi
done

mkdir -p "$DST/System"
for sub in /System/*; do
  sbase="${sub#/System/}"
  if [ "$sbase" = "Volumes" ]; then
    mkdir -p "$DST/System/Volumes"
    for vsub in /System/Volumes/*; do
      [ -e "$vsub" ] || [ -L "$vsub" ] || continue
      vbase="${vsub#/System/Volumes/}"
      case "$vbase" in
        Preboot|VM) continue ;;
      esac
      if [ -L "$vsub" ]; then
        /bin/cp -P "$vsub" "$DST/System/Volumes/$vbase"
      else
        /usr/bin/ditto "$vsub" "$DST/System/Volumes/$vbase" || echo "  note: ditto /System/Volumes/$vbase exited $?"
      fi
    done
    continue
  fi
  if [ -L "$sub" ]; then
    /bin/cp -P "$sub" "$DST/System/$sbase" || { echo "APFS_BUILD_FAILED link_sys_$sbase"; /sbin/halt -q; exit 1; }
  else
    echo "  cloning /System/$sbase ..."
    /usr/bin/ditto "$sub" "$DST/System/$sbase" || echo "  note: ditto /System/$sbase exited $?"
  fi
done

mkdir -p "$DST/dev" "$DST/Volumes" "$DST/System/Volumes/Preboot" "$DST/System/Volumes/VM"
chmod 1777 "$DST/private/tmp" "$DST/private/var/tmp" 2>/dev/null || true
"""
            + _preboot_plist_snippet("$DST")
            + r"""
echo "=== [APFS 5/6] Cloning /System/Volumes/Preboot into Preboot APFS volume ==="
if [ -d /System/Volumes/Preboot/Cryptexes ]; then
  /usr/bin/ditto /System/Volumes/Preboot /Volumes/XnuPreboot || echo "  note: ditto Preboot exited $?"
fi

for req in "$DST/sbin/launchd" "$DST/System/Library/CoreServices/SystemVersion.plist" "$DST/usr/bin/ditto" "$DST/bin/sh"; do
  if [ ! -e "$req" ]; then
    echo "APFS_BUILD_FAILED missing_required_$req"
    /sbin/halt -q
    exit 1
  fi
done
if [ -d /System/Volumes/Preboot/Cryptexes/OS ] && [ ! -d /Volumes/XnuPreboot/Cryptexes/OS/System/Library/dyld ]; then
  echo "APFS_BUILD_FAILED missing_preboot_dyld"
  /sbin/halt -q
  exit 1
fi
"""
        )
    else:
        copy_block = r"""
echo "=== [APFS 4/6] Empty-only smoke mode (single): writing marker files ==="
echo "xnulinux-apfs-smoke" > /Volumes/XnuRoot/xnulinux_apfs_ok
echo "xnulinux-preboot-smoke" > /Volumes/XnuPreboot/xnulinux_preboot_ok
"""

    return f"""set +H
export PATH=/bin:/sbin:/usr/bin:/usr/sbin
echo "=== [APFS 1/6] Remounting snapshot root RW and locating target GPT partition ==="
/sbin/mount -uw /
ls -la /dev/disk*
if [ ! -b /dev/disk0s1 ]; then
  echo "APFS_BUILD_FAILED missing /dev/disk0s1"
  /sbin/halt -q
  exit 1
fi

echo "=== [APFS 2/6] Creating APFS container on /dev/rdisk0s1 ==="
/sbin/newfs_apfs -C -b 4096 /dev/rdisk0s1
RC=$?
echo "newfs_apfs -C rc=$RC"
if [ "$RC" -ne 0 ]; then
  echo "APFS_BUILD_FAILED container=$RC"
  /sbin/halt -q
  exit 1
fi

CONT=""
for _i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do
  if [ -b /dev/disk1 ]; then
    CONT=/dev/disk1
    break
  fi
  sleep 1
done
ls -la /dev/disk*
if [ -z "$CONT" ]; then
  echo "APFS_BUILD_FAILED missing_synthesized_container"
  /sbin/halt -q
  exit 1
fi

echo "=== [APFS 3/6] Creating System, Preboot, and VM volumes inside $CONT (layout=single) ==="
/sbin/newfs_apfs -A -R s -v "{vol_name}" "$CONT" || {{ echo "APFS_BUILD_FAILED sys_vol"; /sbin/halt -q; exit 1; }}
/sbin/newfs_apfs -A -R b -v "Preboot" "$CONT"     || {{ echo "APFS_BUILD_FAILED preboot_vol"; /sbin/halt -q; exit 1; }}
/sbin/newfs_apfs -A -R v -v "VM" "$CONT"          || {{ echo "APFS_BUILD_FAILED vm_vol"; /sbin/halt -q; exit 1; }}

for _i in 1 2 3 4 5 6 7 8 9 10; do
  [ -b /dev/disk1s1 ] && [ -b /dev/disk1s2 ] && break
  sleep 1
done
ls -la /dev/disk1*

mkdir -p /Volumes/XnuRoot /Volumes/XnuPreboot
/sbin/mount_apfs /dev/disk1s1 /Volumes/XnuRoot    || {{ echo "APFS_BUILD_FAILED mount_root"; /sbin/halt -q; exit 1; }}
/sbin/mount_apfs /dev/disk1s2 /Volumes/XnuPreboot || {{ echo "APFS_BUILD_FAILED mount_preboot"; /sbin/halt -q; exit 1; }}
{copy_block}
echo "=== [APFS 6/6] Syncing and cleanly unmounting APFS volumes ==="
df -h /Volumes/XnuRoot /Volumes/XnuPreboot
sync
/sbin/umount /Volumes/XnuPreboot
/sbin/umount /Volumes/XnuRoot
sync
echo "=== APFS_BUILD_SUCCESS ==="
/sbin/halt -q
"""


def build_guest_script_split(vol_name: str, empty_only: bool, helper_b64: str) -> str:
    """Return the /bin/sh script for native Apple RO System + RW Data APFS Volume Group + Firmlinks."""
    data_name = f"{vol_name} - Data"
    if not empty_only:
        copy_block = (
            r"""
echo "=== [APFS 4/7] Populating Data volume (Macintosh HD - Data) with writable firmlink subtrees ==="
/usr/bin/find /private/var /private/tmp \( -type s -o -type p \) -delete 2>/dev/null || true
/bin/rm -rf /private/var/folders/* /private/tmp/* 2>/dev/null || true

SYS=/Volumes/XnuSys
DAT=/Volumes/XnuData

# Top-level firmlinked directories -> Data volume
for d in AppleInternal Applications Library Users cores opt pkg private; do
  if [ -d "/$d" ] && [ ! -L "/$d" ]; then
    echo "  cloning /$d -> Data/$d ..."
    /usr/bin/ditto "/$d" "$DAT/$d" || echo "  note: ditto /$d exited $?"
  else
    mkdir -p "$DAT/$d"
  fi
done
mkdir -p "$DAT/Volumes"
chmod 1777 "$DAT/private/tmp" "$DAT/private/var/tmp" 2>/dev/null || true

# Nested firmlinked directories under /usr and /System/Library -> Data volume
for rel in usr/local usr/libexec/cups usr/share/snmp \
           System/Library/Caches System/Library/Assets System/Library/PreinstalledAssets \
           System/Library/AssetsV2 System/Library/PreinstalledAssetsV2 \
           System/Library/CoreServices/CoreTypes.bundle/Contents/Library \
           System/Library/Speech; do
  mkdir -p "$DAT/$rel"
  if [ -d "/$rel" ] && [ ! -L "/$rel" ]; then
    echo "  cloning /$rel -> Data/$rel ..."
    /usr/bin/ditto "/$rel" "$DAT/$rel" || echo "  note: ditto /$rel exited $?"
  fi
done
"""
            + _preboot_plist_snippet("$DAT")
            + r"""
echo "=== [APFS 5/7] Populating Read-Only System volume (Macintosh HD) with immutable OS ==="
for entry in /.*; do
  base="${entry#/}"
  case "$base" in
    .|..|.vol|.file|.DS_Store|.Spotlight-V100|.fseventsd|.Trashes|.HFS+*) continue ;;
  esac
  if [ -L "$entry" ]; then
    /bin/cp -P "$entry" "$SYS/$base" || { echo "APFS_BUILD_FAILED dotlink_$base"; /sbin/halt -q; exit 1; }
  elif [ -f "$entry" ]; then
    /usr/bin/ditto "$entry" "$SYS/$base" || { echo "APFS_BUILD_FAILED dotfile_$base"; /sbin/halt -q; exit 1; }
  fi
done

# Top-level immutable OS directories & symlinks (/etc -> private/etc, /var -> private/var, /tmp -> private/tmp)
for entry in /*; do
  base="${entry#/}"
  case "$base" in
    dev|Volumes|System|AppleInternal|Applications|Library|Users|cores|opt|pkg|private) continue ;;
  esac
  if [ -L "$entry" ]; then
    /bin/cp -P "$entry" "$SYS/$base" || { echo "APFS_BUILD_FAILED link_$base"; /sbin/halt -q; exit 1; }
  elif [ -d "$entry" ] || [ -f "$entry" ]; then
    echo "  cloning /$base -> System/$base ..."
    /usr/bin/ditto "$entry" "$SYS/$base" || echo "  note: ditto /$base exited $?"
  fi
done

mkdir -p "$SYS/System"
for sub in /System/*; do
  sbase="${sub#/System/}"
  if [ "$sbase" = "Volumes" ]; then
    mkdir -p "$SYS/System/Volumes"
    for vsub in /System/Volumes/*; do
      [ -e "$vsub" ] || [ -L "$vsub" ] || continue
      vbase="${vsub#/System/Volumes/}"
      case "$vbase" in
        Preboot|VM|Data) continue ;;
      esac
      if [ -L "$vsub" ]; then
        /bin/cp -P "$vsub" "$SYS/System/Volumes/$vbase"
      else
        /usr/bin/ditto "$vsub" "$SYS/System/Volumes/$vbase" || echo "  note: ditto /System/Volumes/$vbase exited $?"
      fi
    done
    continue
  fi
  if [ -L "$sub" ]; then
    /bin/cp -P "$sub" "$SYS/System/$sbase" || { echo "APFS_BUILD_FAILED link_sys_$sbase"; /sbin/halt -q; exit 1; }
  else
    echo "  cloning /System/$sbase -> System/System/$sbase ..."
    /usr/bin/ditto "$sub" "$SYS/System/$sbase" || echo "  note: ditto /System/$sbase exited $?"
  fi
done

# Clear contents of nested firmlink mountpoint dirs on System so they are clean empty firmlink stubs
for rel in usr/local usr/libexec/cups usr/share/snmp \
           System/Library/Caches System/Library/Assets System/Library/PreinstalledAssets \
           System/Library/AssetsV2 System/Library/PreinstalledAssetsV2 \
           System/Library/CoreServices/CoreTypes.bundle/Contents/Library \
           System/Library/Speech; do
  /bin/rm -rf "$SYS/$rel"
  mkdir -p "$SYS/$rel"
done

mkdir -p "$SYS/dev" \
         "$SYS/System/Volumes/Data" \
         "$SYS/System/Volumes/Preboot" \
         "$SYS/System/Volumes/VM"

echo "=== [APFS 6/7] Creating native APFS Firmlinks (/usr/share/firmlinks) & cloning Preboot ==="
/Volumes/xnu-apfs-helper firmlink-table "$SYS" "$DAT" /usr/share/firmlinks || { echo "APFS_BUILD_FAILED firmlink_table"; /sbin/halt -q; exit 1; }
/Volumes/xnu-apfs-helper firmlink-get "$SYS/Users" || { echo "APFS_BUILD_FAILED firmlink_verify_Users"; /sbin/halt -q; exit 1; }
/Volumes/xnu-apfs-helper firmlink-get "$SYS/Library" || { echo "APFS_BUILD_FAILED firmlink_verify_Library"; /sbin/halt -q; exit 1; }
/Volumes/xnu-apfs-helper firmlink-get "$SYS/private" || { echo "APFS_BUILD_FAILED firmlink_verify_private"; /sbin/halt -q; exit 1; }

if [ -d /System/Volumes/Preboot/Cryptexes ]; then
  /usr/bin/ditto /System/Volumes/Preboot /Volumes/XnuPreboot || echo "  note: ditto Preboot exited $?"
fi

# Mark dyld shared cache, System LaunchDaemons/xpc, and core immutable OS roots SF_RESTRICTED
# so strict SIP (lp-sip0=2048, CSR_ALLOW_UNRESTRICTED_FS=0) permits shared_region mapping
# and launchd classifies /System/Library/LaunchDaemons with launch-type=1 (AMFI launch constraints).
/usr/bin/chflags restricted "$SYS/System" "$SYS/bin" "$SYS/sbin" "$SYS/usr" 2>/dev/null || true
if [ -d "$SYS/System/Library/dyld" ]; then
  /usr/bin/chflags restricted "$SYS/System/Library/dyld" "$SYS/System/Library/dyld/"* || { echo "APFS_BUILD_FAILED chflags_sys_dyld"; /sbin/halt -q; exit 1; }
fi
if [ -d /Volumes/XnuPreboot/Cryptexes/OS/System/Library/dyld ]; then
  /usr/bin/chflags restricted /Volumes/XnuPreboot/Cryptexes/OS/System/Library/dyld /Volumes/XnuPreboot/Cryptexes/OS/System/Library/dyld/* || { echo "APFS_BUILD_FAILED chflags_preboot_dyld"; /sbin/halt -q; exit 1; }
fi
for _rd in "$SYS/System/Library/LaunchDaemons" "$SYS/System/Library/LaunchAgents" \
           "$SYS/System/Library/xpc" "$SYS/System/Library/Sandbox" \
           "$SYS/usr/libexec" "$SYS/usr/sbin" "$SYS/usr/bin" "$SYS/sbin" "$SYS/bin"; do
  [ -d "$_rd" ] && /usr/bin/chflags -R restricted "$_rd" 2>/dev/null || true
done

for req in "$SYS/sbin/launchd" "$SYS/System/Library/CoreServices/SystemVersion.plist" "$SYS/usr/bin/ditto" "$SYS/bin/sh" "$DAT/private/var/db/com.apple.xpc.launchd/disabled.plist"; do
  if [ ! -e "$req" ]; then
    echo "APFS_BUILD_FAILED missing_required_$req"
    /sbin/halt -q
    exit 1
  fi
done
if [ -d /System/Volumes/Preboot/Cryptexes/OS ] && [ ! -d /Volumes/XnuPreboot/Cryptexes/OS/System/Library/dyld ]; then
  echo "APFS_BUILD_FAILED missing_preboot_dyld"
  /sbin/halt -q
  exit 1
fi
"""
        )
    else:
        copy_block = r"""
echo "=== [APFS 4/7] Empty-only smoke mode (split ROSV): creating Volume Group + Firmlinks ==="
SYS=/Volumes/XnuSys
DAT=/Volumes/XnuData
mkdir -p "$SYS/Users" "$SYS/Library" "$SYS/private" "$SYS/System/Volumes/Data" "$SYS/System/Volumes/Preboot" "$SYS/System/Volumes/VM"
mkdir -p "$DAT/Users" "$DAT/Library" "$DAT/private"
echo "xnulinux-apfs-sys-smoke" > "$SYS/xnulinux_sys_ok"
echo "xnulinux-apfs-data-smoke" > "$DAT/Users/xnulinux_data_ok"
echo "xnulinux-preboot-smoke" > /Volumes/XnuPreboot/xnulinux_preboot_ok
/Volumes/xnu-apfs-helper firmlink "$SYS/Users" Users || { echo "APFS_BUILD_FAILED firmlink_Users"; /sbin/halt -q; exit 1; }
/Volumes/xnu-apfs-helper firmlink "$SYS/Library" Library || { echo "APFS_BUILD_FAILED firmlink_Library"; /sbin/halt -q; exit 1; }
/Volumes/xnu-apfs-helper firmlink "$SYS/private" private || { echo "APFS_BUILD_FAILED firmlink_private"; /sbin/halt -q; exit 1; }
"""

    return f"""set +H
export PATH=/bin:/sbin:/usr/bin:/usr/sbin
echo "=== [APFS 1/7] Remounting snapshot root RW and decoding xnu-apfs-helper ==="
/sbin/mount -uw /
ls -la /dev/disk*
if [ ! -b /dev/disk0s1 ]; then
  echo "APFS_BUILD_FAILED missing /dev/disk0s1"
  /sbin/halt -q
  exit 1
fi

mkdir -p /Volumes
/usr/bin/base64 -D <<'HELPER_B64_EOF' | /usr/bin/gunzip > /Volumes/xnu-apfs-helper
{helper_b64}
HELPER_B64_EOF
chmod 0755 /Volumes/xnu-apfs-helper
ls -la /Volumes/xnu-apfs-helper

echo "=== [APFS 2/7] Creating APFS container on /dev/rdisk0s1 ==="
/sbin/newfs_apfs -C -b 4096 /dev/rdisk0s1
RC=$?
echo "newfs_apfs -C rc=$RC"
if [ "$RC" -ne 0 ]; then
  echo "APFS_BUILD_FAILED container=$RC"
  /sbin/halt -q
  exit 1
fi

CONT=""
for _i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do
  if [ -b /dev/disk1 ]; then
    CONT=/dev/disk1
    break
  fi
  sleep 1
done
ls -la /dev/disk*
if [ -z "$CONT" ]; then
  echo "APFS_BUILD_FAILED missing_synthesized_container"
  /sbin/halt -q
  exit 1
fi

echo "=== [APFS 3/7] Creating System + Data Volume Group, Preboot, and VM inside $CONT (layout=split) ==="
/sbin/newfs_apfs -A -R s -v "{vol_name}" "$CONT"  || {{ echo "APFS_BUILD_FAILED sys_vol"; /sbin/halt -q; exit 1; }}
/sbin/newfs_apfs -A -R d -v "{data_name}" "$CONT" || {{ echo "APFS_BUILD_FAILED data_vol"; /sbin/halt -q; exit 1; }}
/sbin/newfs_apfs -A -R b -v "Preboot" "$CONT"     || {{ echo "APFS_BUILD_FAILED preboot_vol"; /sbin/halt -q; exit 1; }}
/sbin/newfs_apfs -A -R v -v "VM" "$CONT"          || {{ echo "APFS_BUILD_FAILED vm_vol"; /sbin/halt -q; exit 1; }}

for _i in 1 2 3 4 5 6 7 8 9 10; do
  [ -b /dev/disk1s1 ] && [ -b /dev/disk1s2 ] && [ -b /dev/disk1s3 ] && [ -b /dev/disk1s4 ] && break
  sleep 1
done
ls -la /dev/disk1*

/Volumes/xnu-apfs-helper group disk1 0 1 || {{ echo "APFS_BUILD_FAILED volume_group_add"; /sbin/halt -q; exit 1; }}

mkdir -p /Volumes/XnuSys /Volumes/XnuData /Volumes/XnuPreboot
/sbin/mount_apfs /dev/disk1s1 /Volumes/XnuSys     || {{ echo "APFS_BUILD_FAILED mount_sys"; /sbin/halt -q; exit 1; }}
/sbin/mount_apfs /dev/disk1s2 /Volumes/XnuData    || {{ echo "APFS_BUILD_FAILED mount_data"; /sbin/halt -q; exit 1; }}
/sbin/mount_apfs /dev/disk1s3 /Volumes/XnuPreboot || {{ echo "APFS_BUILD_FAILED mount_preboot"; /sbin/halt -q; exit 1; }}
{copy_block}
echo "=== [APFS 7/7] Syncing and cleanly unmounting APFS Volume Group ==="
df -h /Volumes/XnuSys /Volumes/XnuData /Volumes/XnuPreboot
rm -f /Volumes/xnu-apfs-helper
sync
/sbin/umount /Volumes/XnuPreboot
/sbin/umount /Volumes/XnuData
/sbin/umount /Volumes/XnuSys
sync
echo "=== APFS_BUILD_SUCCESS ==="
/sbin/halt -q
"""


def build_guest_script(vol_name: str, empty_only: bool, layout: str = "split", helper_b64: str = "") -> str:
    if layout == "single":
        return build_guest_script_single(vol_name, empty_only)
    if layout == "split":
        return build_guest_script_split(vol_name, empty_only, helper_b64)
    raise ValueError(f"unsupported APFS layout: {layout}")


def _kernel_append_str(carve_base: str, carve_mb: int) -> str:
    if carve_mb > 0:
        return f"console=ttyS0 nokaslr no5lvl ibt=off pti=off nmi_watchdog=0 memmap={carve_mb}M${carve_base} panic=-1"
    return "console=ttyS0 panic=-1"


def ensure_fki_xnu_ko(kver: str) -> tuple[bytes, bytes]:
    """Return raw ELF bytes for (fki.ko, xnu.ko) from DKMS/installed modules or repo build."""
    ko_pair = find_installed_fki_xnu_ko(kver=kver)
    if ko_pair is not None:
        return ko_pair
    if (BASE_ROOT / "fki-ko/Makefile").is_file() and (BASE_ROOT / "xnu-ko/Makefile").is_file():
        kdir = Path(f"/lib/modules/{kver}/build")
        if not kdir.is_dir():
            raise RuntimeError(f"missing installed fki/xnu modules and kernel headers {kdir}")
        print(f"=== Building fki.ko and xnu.ko against {kdir} ===")
        subprocess.run(["make", "-C", str(kdir), f"M={BASE_ROOT / 'fki-ko'}", "modules"], check=True)
        subprocess.run(
            [
                "make",
                "-C",
                str(kdir),
                f"M={BASE_ROOT / 'xnu-ko'}",
                f"KBUILD_EXTRA_SYMBOLS={BASE_ROOT / 'fki-ko/Module.symvers'}",
                "modules",
            ],
            check=True,
        )
        return (BASE_ROOT / "fki-ko/fki.ko").read_bytes(), (BASE_ROOT / "xnu-ko/xnu.ko").read_bytes()
    raise RuntimeError(f"fki.ko and xnu.ko are not installed for kernel {kver}")


def _kver_for_kernel(kernel: Path | None) -> str:
    if kernel is not None:
        name = kernel.name
        if name.startswith("vmlinuz-"):
            return name[len("vmlinuz-"):]
    return os.uname().release


def _default_qemu_kernel() -> Path:
    cur = os.uname().release
    cur_img = Path(f"/boot/vmlinuz-{cur}")
    if cur_img.is_file() and (
        find_installed_fki_xnu_ko(kver=cur) is not None or Path(f"/lib/modules/{cur}/build").is_dir()
    ):
        return cur_img
    boot = Path("/boot")
    if boot.is_dir():
        cands = sorted(boot.glob("vmlinuz-*"), reverse=True)
        for img in cands:
            kv = img.name[len("vmlinuz-"):]
            if find_installed_fki_xnu_ko(kver=kv) is not None or Path(f"/lib/modules/{kv}/build").is_dir():
                return img
    return cur_img


def build_initramfs(
    work: Path,
    kc: Path,
    tc: Path,
    guest_script: str,
    carve_base: str,
    carve_mb: int,
    ram_mb: int,
    cpus: int,
    kver: str | None = None,
) -> Path:
    kver = kver or os.uname().release
    busybox = shutil.which("busybox")
    if not busybox:
        raise RuntimeError("busybox not found (install busybox-static or busybox)")

    fki_bytes, xnu_bytes = ensure_fki_xnu_ko(kver)

    initdir = work / "initramfs"
    if initdir.exists():
        shutil.rmtree(initdir)
    for d in ("bin", "sbin", "dev", "proc", "sys", "tmp", "lib/modules", "lib/firmware/xnu"):
        (initdir / d).mkdir(parents=True, exist_ok=True)

    shutil.copy2(busybox, initdir / "bin/busybox")
    for cmd in (
        "sh", "ash", "mount", "umount", "insmod", "rmmod", "dmesg", "cat", "ls",
        "grep", "sleep", "poweroff", "echo", "tail", "printf", "mkdir", "cp", "sync",
    ):
        os.symlink("busybox", initdir / "bin" / cmd)

    (initdir / "lib/modules/fki.ko").write_bytes(fki_bytes)
    (initdir / "lib/modules/xnu.ko").write_bytes(xnu_bytes)
    shutil.copy2(kc, initdir / "lib/firmware/xnu/kernel.macho")
    shutil.copy2(tc, initdir / "lib/firmware/xnu/trustcache.tc")

    staged_vblk = stage_kernel_modules(["virtio_blk"], initdir / "lib/modules", kver=kver)
    insmod_vblk = "\n".join(f"insmod /lib/modules/{m}" for m in staged_vblk)

    wrapped = "/bin/sh <<'XNU_APFS_EOF'\n" + guest_script + "\nXNU_APFS_EOF\n"
    (initdir / "tmp/xnu_cmd.txt").write_text(wrapped)

    # Builder VM runs transiently in single-user mode (-s) with amfi_get_out_of_my_way=1
    # and lp-sip0=2058 (0x80a: includes CSR_ALLOW_KERNEL_DEBUGGER=0x8 required by AMFI to honor
    # amfi_get_out_of_my_way=1) so the temporary offline xnu-apfs-helper can execute with its
    # com.apple.private.apfs.set-firmlink entitlement.  The helper is never installed into the output image.
    boot_args = f"debug=0x14e serial=3 -v -s cpus={cpus} rd=md0 amfi_get_out_of_my_way=1 lp-sip0=2058"
    fki_params = f"carve_base={carve_base} carve_mb={carve_mb}" if carve_mb > 0 else ""

    init_sh = f"""#!/bin/sh
export PATH=/bin:/sbin
mount -t proc none /proc
mount -t sysfs none /sys
mount -t devtmpfs none /dev 2>/dev/null || true

echo "=== xnulinux APFS builder VM ==="
{insmod_vblk}
ls -la /dev/vd*
insmod /lib/modules/fki.ko {fki_params} || {{ dmesg | tail -n 30; poweroff -f; }}

(
  for _w in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
    [ -c /dev/xnu-console ] && break
    sleep 1
  done
  _t=0
  while [ "$_t" -lt 120 ]; do
    dmesg | grep -q 'To boot the system:' && break
    sleep 1
    _t=$((_t + 1))
  done
  sleep 2
  while IFS= read -r line; do
    printf '%s\\n' "$line" > /dev/xnu-console
    sleep 0.05
  done < /tmp/xnu_cmd.txt
) &

echo 3 > /proc/sys/vm/drop_caches 2>/dev/null || true
echo 1 > /proc/sys/vm/compact_memory 2>/dev/null || true
insmod /lib/modules/xnu.ko image=xnu/kernel.macho mode=4 ram_mb={ram_mb} cpus={cpus} idle_max=0 \\
  hostdisk=/dev/vda hostdisk_rw=1 disk=/dev/vdb \\
  trustcache=xnu/trustcache.tc \\
  'boot_args="{boot_args}"'
RC=$?
echo "=== xnu.ko rc=$RC ==="
rmmod xnu 2>/dev/null || true
rmmod fki 2>/dev/null || true
sync
dmesg | grep -E "APFS_BUILD_|APFS [1-7]/7|APFS [1-6]/6|VOLUME_GROUP_UUID|FIRMLINK|newfs_apfs|mount_apfs|/dev/disk|panic|BUG|Oops" | tail -n 120
poweroff -f
"""
    init_path = initdir / "init"
    init_path.write_text(init_sh)
    init_path.chmod(0o755)

    initrd = work / "initramfs.cpio.gz"
    cmd = f"cd '{initdir}' && find . | cpio -o -H newc --quiet | gzip -1 > '{initrd}'"
    subprocess.run(["bash", "-c", cmd], check=True)
    return initrd


def run_verify_boot(
    work: Path,
    apfs_img: Path,
    kc: Path,
    tc: Path,
    uuids: dict[str, str],
    kernel: Path,
    carve_base: str,
    carve_mb: int,
    ram_mb: int,
    cpus: int,
) -> None:
    """Boot the generated APFS image (snapshot=on) with strict AMFI + tight SIP to verify APFS ROSV + firmlinks."""
    root_uuid = uuids.get("ROOT_UUID", "")
    boot_uuid = uuids.get("BOOT_UUID", root_uuid)
    preboot_uuid = uuids.get("PREBOOT_UUID", "")
    layout = uuids.get("APFS_LAYOUT", "single")
    if not root_uuid:
        raise RuntimeError("verify-boot: missing ROOT_UUID")

    vwork = work / "verify"
    vwork.mkdir(parents=True, exist_ok=True)
    initdir = vwork / "initramfs"
    if initdir.exists():
        shutil.rmtree(initdir)
    shutil.copytree(work / "initramfs", initdir, symlinks=True)

    if layout == "split":
        rosv_checks = (
            "if /sbin/mount | /usr/bin/grep -E ' on / \\(apfs.*read-only'; then echo ROSV_ROOT_RO=OK; else echo ROSV_ROOT_RO=FAIL; fi; "
            "if /sbin/mount | /usr/bin/grep -q ' on /System/Volumes/Data (apfs'; then echo ROSV_DATA_MOUNT=OK; else echo ROSV_DATA_MOUNT=FAIL; fi; "
            "if touch /System/.xnulinux_ro_check 2>/dev/null; then echo ROSV_SYSTEM_RO_WRITE=FAIL; else echo ROSV_SYSTEM_RO_WRITE=OK; fi; "
            "echo firmlink-live-ok > /Users/.xnulinux_fl_test && "
            "if /usr/bin/grep -qx firmlink-live-ok /System/Volumes/Data/Users/.xnulinux_fl_test; then echo ROSV_FIRMLINK_RW=OK; else echo ROSV_FIRMLINK_RW=FAIL; fi; "
        )
        sip_val = 2048  # 0x800: CSR_ALLOW_UNAUTHENTICATED_ROOT only (SIP FS protection ON)
    else:
        rosv_checks = "echo ROSV_SINGLE=OK; "
        sip_val = 2050  # 0x802: writable single System volume

    cmd_txt = (
        "set +H; echo ===VERIFY_START===; /sbin/mount; /usr/bin/sw_vers; "
        "ls -ld /System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld; "
        + rosv_checks
        + "echo ===APFS_BOOT_VERIFIED===; /sbin/halt -q\n"
    )
    (initdir / "tmp/xnu_cmd.txt").write_text(cmd_txt)

    # Strict AMFI (NO amfi_get_out_of_my_way=1!) + hardware PCID + tight SIP
    boot_args = f"debug=0x14e serial=3 -v cpus={cpus} lp-sip0={sip_val}"
    pre_arg = f"preboot_uuid={preboot_uuid}" if preboot_uuid else ""
    fki_params = f"carve_base={carve_base} carve_mb={carve_mb}" if carve_mb > 0 else ""

    init_sh = f"""#!/bin/sh
export PATH=/bin:/sbin
mount -t proc none /proc
mount -t sysfs none /sys
mount -t devtmpfs none /dev 2>/dev/null || true

insmod /lib/modules/virtio_blk.ko
insmod /lib/modules/fki.ko {fki_params} || poweroff -f
(
  for _w in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
    [ -c /dev/xnu-console ] && break
    sleep 1
  done
  _t=0
  while [ "$_t" -lt 200 ]; do
    dmesg | grep -qE 'xnulinux#|sh-3\\.2#|com\\.xnulinux\\.console|loginwindow' && break
    sleep 1
    _t=$((_t + 1))
  done
  sleep 2
  while IFS= read -r line; do
    printf '%s\\n' "$line" > /dev/xnu-console
    sleep 0.1
  done < /tmp/xnu_cmd.txt
) &

echo 3 > /proc/sys/vm/drop_caches 2>/dev/null || true
echo 1 > /proc/sys/vm/compact_memory 2>/dev/null || true
insmod /lib/modules/xnu.ko image=xnu/kernel.macho mode=4 ram_mb={ram_mb} cpus={cpus} idle_max=0 \\
  disk=/dev/vda root_uuid={root_uuid} boot_uuid={boot_uuid} {pre_arg} \\
  trustcache=xnu/trustcache.tc \\
  'boot_args="{boot_args}"'
RC=$?
echo "=== verify xnu.ko rc=$RC ==="
rmmod xnu 2>/dev/null || true
rmmod fki 2>/dev/null || true
dmesg | grep -E "LINUX64: (Data|VM|Preboot)|===VERIFY_START===|===APFS_BOOT_VERIFIED===|ROSV_|ProductVersion|apfs|panic|BUG" | tail -n 80
poweroff -f
"""
    (initdir / "init").write_text(init_sh)
    (initdir / "init").chmod(0o755)
    initrd = vwork / "initramfs.cpio.gz"
    subprocess.run(["bash", "-c", f"cd '{initdir}' && find . | cpio -o -H newc --quiet | gzip -1 > '{initrd}'"], check=True)

    qemu_mem = max(3584, ram_mb + 1536)
    qemu_cmd = [
        "qemu-system-x86_64",
        "-accel", "kvm",
        "-cpu", "host,-kvm-asyncpf,-kvm-asyncpf-int",
        "-smp", str(max(4, cpus)),
        "-m", str(qemu_mem),
        "-kernel", str(kernel),
        "-initrd", str(initrd),
        "-append", _kernel_append_str(carve_base, carve_mb),
        "-drive", f"file={apfs_img},if=virtio,format=raw,cache=writeback,snapshot=on",
        "-nographic",
        "-no-reboot",
    ]
    vlog = vwork / "verify-boot.log"
    print(f"=== Boot-verifying native APFS rootfs ({apfs_img}, layout={layout}, strict AMFI, sip={sip_val}, log: {vlog}) ===")
    verified = False
    rosv_results: dict[str, str] = {}
    with open(vlog, "w") as lf:
        proc = subprocess.Popen(qemu_cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, bufsize=1)
        try:
            assert proc.stdout is not None
            for line in proc.stdout:
                lf.write(line)
                if "xnu-cons] > " in line:
                    continue
                if any(
                    k in line
                    for k in (
                        "LINUX64: Data",
                        "LINUX64: VM",
                        "LINUX64: Preboot",
                        "===VERIFY_START===",
                        "===APFS_BOOT_VERIFIED===",
                        "ROSV_",
                        "ProductVersion",
                        "BuildVersion",
                        " on / (",
                        " on /System/Volumes/",
                    )
                ):
                    print(" ", line.rstrip())
                if "xnu-cons] ===APFS_BOOT_VERIFIED===" in line:
                    verified = True
                for key in ("ROSV_ROOT_RO", "ROSV_DATA_MOUNT", "ROSV_SYSTEM_RO_WRITE", "ROSV_FIRMLINK_RW"):
                    if f"xnu-cons] {key}=OK" in line:
                        rosv_results[key] = "OK"
                    elif f"xnu-cons] {key}=FAIL" in line:
                        rosv_results[key] = "FAIL"
            proc.wait(timeout=300)
        except subprocess.TimeoutExpired:
            proc.kill()
            raise SystemExit(f"x86-mk-apfs: APFS verify-boot timed out (see {vlog})")
    if not verified:
        raise SystemExit(f"x86-mk-apfs: APFS verify-boot failed (see {vlog})")
    if layout == "split":
        missing = [k for k in ("ROSV_ROOT_RO", "ROSV_DATA_MOUNT", "ROSV_SYSTEM_RO_WRITE", "ROSV_FIRMLINK_RW") if rosv_results.get(k) != "OK"]
        if missing:
            raise SystemExit(f"x86-mk-apfs: split ROSV checks failed ({missing}, got {rosv_results}; see {vlog})")
    print(f"=== APFS multi-user boot verification PASSED (layout={layout}, strict AMFI, lp-sip0={sip_val}) ===")


def _mem_available_mb() -> int:
    try:
        for line in Path("/proc/meminfo").read_text(errors="replace").splitlines():
            if line.startswith("MemAvailable:"):
                return int(line.split()[1]) // 1024
    except (OSError, ValueError, IndexError):
        pass
    return 0


def _host_can_run_xnu() -> tuple[bool, str]:
    if os.uname().machine != "x86_64":
        return False, "requires x86_64 host"
    if os.geteuid() != 0:
        return False, "host backend requires root privileges"
    if Path("/sys/module/xnu").is_dir():
        return False, "xnu.ko is already loaded (stop hosted macOS first)"
    try:
        cpuinfo = Path("/proc/cpuinfo").read_text(errors="replace")
        if "57 bits virtual" in cpuinfo:
            return False, "5-level paging (LA57) is active; boot with no5lvl"
    except OSError:
        pass
    return True, ""


def _qemu_usable(kernel: Path) -> bool:
    return bool(
        shutil.which("qemu-system-x86_64")
        and shutil.which("busybox")
        and kernel.is_file()
        and os.access(kernel, os.R_OK)
        and Path("/dev/kvm").exists()
        and os.access("/dev/kvm", os.R_OK | os.W_OK)
    )


def _maybe_sign_ko_bytes(ko_path: Path, kver: str) -> None:
    sb = Path("/sys/firmware/efi/efivars/SecureBoot-8be4df61-93ca-11d2-aa0d-00e098032b8c")
    try:
        raw_sb = sb.read_bytes()
        if len(raw_sb) < 5 or raw_sb[4] != 1:
            return
    except OSError:
        return
    data = ko_path.read_bytes()
    if data.endswith(b"~Module signature appended~\n"):
        return
    sf = Path(f"/lib/modules/{kver}/build/scripts/sign-file")
    mok_key = Path(os.environ.get("MOK_KEY", "/var/lib/dkms/mok.key"))
    mok_cert = Path(os.environ.get("MOK_CERT", "/var/lib/dkms/mok.pub"))
    if sf.is_file() and mok_key.is_file() and mok_cert.is_file():
        subprocess.run([str(sf), "sha256", str(mok_key), str(mok_cert), str(ko_path)], check=True)


def _detect_host_memmap(cmdline_path: Path = Path("/proc/cmdline")) -> tuple[int, str] | None:
    try:
        cmdline = cmdline_path.read_text(errors="replace")
    except OSError:
        return None
    for tok in cmdline.split():
        tok = tok.strip("\"'")
        m = re.match(r"^memmap=(\d+)[Mm]\$(0x[0-9a-fA-F]+)$", tok)
        if m:
            return int(m.group(1)), m.group(2)
    return None


def _classify_apfs_console_line(line: str) -> str | None:
    s = line.replace("\r", "").strip()
    if not s or s.startswith(">") or 'echo "' in s:
        return None
    if s == "=== APFS_BUILD_SUCCESS ===":
        return "success"
    if s.startswith("APFS_BUILD_FAILED"):
        return "failed"
    return None


def run_host_apfs_builder(
    args: argparse.Namespace,
    guest_script: str,
) -> None:
    """Run the one-shot XNU APFS builder directly via host fki.ko + xnu.ko (no QEMU RAM overhead)."""
    ok, reason = _host_can_run_xnu()
    if not ok:
        raise SystemExit(f"x86-mk-apfs: --backend host unavailable ({reason})")

    eff_carve_mb = args.carve_mb
    eff_carve_base = args.carve_base
    if eff_carve_mb <= 0:
        detected = _detect_host_memmap()
        if detected is not None:
            eff_carve_mb, eff_carve_base = detected

    kver = os.uname().release
    fki_bytes, xnu_bytes = ensure_fki_xnu_ko(kver)
    fki_tmp = args.work / "_mkapfs_fki.ko"
    xnu_tmp = args.work / "_mkapfs_xnu.ko"
    fki_tmp.write_bytes(fki_bytes)
    xnu_tmp.write_bytes(xnu_bytes)
    _maybe_sign_ko_bytes(fki_tmp, kver)
    _maybe_sign_ko_bytes(xnu_tmp, kver)

    fw_dir = Path("/lib/firmware/xnu")
    fw_dir.mkdir(parents=True, exist_ok=True)
    pid = os.getpid()
    kc_name = f"_mkapfs_kc_{pid}.bin"
    tc_name = f"_mkapfs_tc_{pid}.bin"
    kc_tmp = fw_dir / kc_name
    tc_tmp = fw_dir / tc_name
    shutil.copy2(args.kc, kc_tmp)
    shutil.copy2(args.trustcache, tc_tmp)

    loaded_fki_here = False
    cons_fd: int | None = None
    sender_stop = threading.Event()
    sender_thread: threading.Thread | None = None
    insmod_proc: subprocess.Popen[str] | None = None
    log_path = args.work / "mk-apfs.log"
    success = False
    failed_line: str | None = None
    saw_enomem = False
    nmi_watchdog_path = Path("/proc/sys/kernel/nmi_watchdog")
    saved_nmi_watchdog: str | None = None

    def _run_cmd(cmd: list[str], check: bool = True) -> subprocess.CompletedProcess[str]:
        return subprocess.run(cmd, capture_output=True, text=True, check=check)

    try:
        try:
            if nmi_watchdog_path.is_file():
                cur_nmi = nmi_watchdog_path.read_text().strip()
                if cur_nmi == "1":
                    saved_nmi_watchdog = cur_nmi
                    nmi_watchdog_path.write_text("0\n")
        except OSError:
            saved_nmi_watchdog = None
        if eff_carve_mb > 0 and Path("/sys/module/fki").is_dir() and not Path("/sys/module/xnu").is_dir():
            try:
                cur_carve = int(Path("/sys/module/fki/parameters/carve_mb").read_text().strip(), 0)
            except (OSError, ValueError):
                cur_carve = 0
            if cur_carve != eff_carve_mb:
                _run_cmd(["rmmod", "fki"], check=True)
        if not Path("/sys/module/fki").is_dir():
            fki_cmd = ["insmod", str(fki_tmp)]
            if eff_carve_mb > 0:
                fki_cmd += [f"carve_base={eff_carve_base}", f"carve_mb={eff_carve_mb}"]
            _run_cmd(fki_cmd, check=True)
            loaded_fki_here = True

        # Reclaim caches before contiguous RAM allocation
        def _reclaim_pagecache() -> None:
            os.sync()
            for sysctl_p, val in (("/proc/sys/vm/drop_caches", "3\n"), ("/proc/sys/vm/compact_memory", "1\n")):
                try:
                    Path(sysctl_p).write_text(val)
                except OSError:
                    pass

        _reclaim_pagecache()

        cons_fd = os.open("/dev/xnu-console", os.O_RDWR | os.O_NONBLOCK)
        boot_args = f"debug=0x14e serial=3 -v -s cpus={args.cpus} rd=md0 amfi_get_out_of_my_way=1 lp-sip0=2058"
        if eff_carve_mb > 0:
            ram_candidates = [min(args.ram_mb, eff_carve_mb)]
        else:
            ram_candidates = [args.ram_mb]
            for fallback_mb in (1536, 1024):
                if fallback_mb < args.ram_mb and fallback_mb not in ram_candidates:
                    ram_candidates.append(fallback_mb)

        wrapped = "/bin/sh <<'XNU_APFS_EOF'\n" + guest_script + "\nXNU_APFS_EOF\n"
        lines_to_send = wrapped.splitlines(keepends=True)

        def _send_script() -> None:
            assert cons_fd is not None
            time.sleep(2.0)
            for ln in lines_to_send:
                if sender_stop.is_set():
                    return
                raw = ln.encode("utf-8")
                pos = 0
                while pos < len(raw) and not sender_stop.is_set():
                    try:
                        wrote = os.write(cons_fd, raw[pos:])
                        pos += wrote
                    except BlockingIOError:
                        time.sleep(0.01)
                time.sleep(0.02)

        rc = 0
        for idx, try_ram_mb in enumerate(ram_candidates):
            while True:
                try:
                    if not os.read(cons_fd, 4096):
                        break
                except BlockingIOError:
                    break

            xnu_cmd = [
                "insmod",
                str(xnu_tmp),
                f"image=xnu/{kc_name}",
                "mode=4",
                f"ram_mb={try_ram_mb}",
                f"cpus={args.cpus}",
                "idle_max=0",
                f'hostdisk="{args.src}"',
                "hostdisk_rw=1",
                f'disk="{args.out}"',
                f"trustcache=xnu/{tc_name}",
                f'boot_args="{boot_args}"',
            ]
            if idx == 0:
                print(f"=== Running hosted XNU APFS builder directly on host (layout={args.layout}, log: {log_path}) ===")
            insmod_proc = subprocess.Popen(xnu_cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)

            buf = ""
            sent_started = False
            deadline = time.monotonic() + args.timeout
            sel = selectors.DefaultSelector()
            sel.register(cons_fd, selectors.EVENT_READ)
            try:
                with open(log_path, "w" if idx == 0 else "a") as logf:
                    if idx > 0:
                        logf.write(f"\n=== retry with ram_mb={try_ram_mb} ===\n")
                    while time.monotonic() < deadline:
                        for _key, _ev in sel.select(timeout=0.25):
                            while True:
                                try:
                                    chunk = os.read(cons_fd, 4096)
                                except BlockingIOError:
                                    break
                                if not chunk:
                                    break
                                text = chunk.decode("utf-8", errors="replace")
                                logf.write(text)
                                logf.flush()
                                buf += text
                                while "\n" in buf:
                                    line, buf = buf.split("\n", 1)
                                    line = line.rstrip("\r")
                                    stripped_line = line.replace("\r", "")
                                    if "To boot the system:" in stripped_line and not sent_started:
                                        sent_started = True
                                        sender_thread = threading.Thread(target=_send_script, daemon=True)
                                        sender_thread.start()
                                    if not stripped_line.lstrip().startswith(">") and any(
                                        k in stripped_line
                                        for k in (
                                            "=== [APFS",
                                            "  cloning /",
                                            "APFS_BUILD_",
                                            "VOLUME_GROUP_UUID=",
                                            "FIRMLINK",
                                            "newfs_apfs",
                                            "mount_apfs",
                                            "Filesystem",
                                            "/dev/disk1",
                                        )
                                    ):
                                        print(" ", stripped_line)
                                    cls = _classify_apfs_console_line(stripped_line)
                                    if cls == "success":
                                        success = True
                                    elif cls == "failed":
                                        failed_line = stripped_line.strip()
                        rc = insmod_proc.poll()
                        if rc is not None:
                            # Drain any remaining console ring bytes after insmod finishes
                            for _ in range(5):
                                try:
                                    chunk = os.read(cons_fd, 4096)
                                except BlockingIOError:
                                    break
                                if not chunk:
                                    break
                                text = chunk.decode("utf-8", errors="replace")
                                logf.write(text)
                                for drain_line in (buf + text).split("\n"):
                                    cls = _classify_apfs_console_line(drain_line)
                                    if cls == "success":
                                        success = True
                                    elif cls == "failed":
                                        failed_line = drain_line.replace("\r", "").strip()
                                buf = ""
                            break
                    else:
                        raise SystemExit(f"x86-mk-apfs: host APFS builder timed out after {args.timeout}s (see {log_path})")
            finally:
                sel.close()

            rc = insmod_proc.returncode or 0
            ins_out = insmod_proc.stdout.read() if insmod_proc.stdout else ""
            if ins_out:
                with open(log_path, "a") as logf:
                    logf.write(f"\n=== insmod rc={rc} ===\n{ins_out}\n")
            if "Cannot allocate memory" in ins_out:
                saw_enomem = True
            if (
                rc != 0
                and not sent_started
                and "Cannot allocate memory" in ins_out
                and idx + 1 < len(ram_candidates)
            ):
                if Path("/sys/module/xnu").is_dir():
                    _run_cmd(["rmmod", "xnu"], check=False)
                print(
                    f"  note: {try_ram_mb} MiB contiguous DRAM unavailable on fragmented host; "
                    f"retrying with {ram_candidates[idx + 1]} MiB..."
                )
                _reclaim_pagecache()
                continue
            break
    finally:
        sender_stop.set()
        if sender_thread is not None:
            sender_thread.join(timeout=2.0)
        if cons_fd is not None:
            os.close(cons_fd)
        if Path("/sys/module/xnu").is_dir():
            _run_cmd(["rmmod", "xnu"], check=False)
        if loaded_fki_here and Path("/sys/module/fki").is_dir():
            _run_cmd(["rmmod", "fki"], check=False)
        if saved_nmi_watchdog is not None:
            try:
                nmi_watchdog_path.write_text(f"{saved_nmi_watchdog}\n")
            except OSError:
                pass
        kc_tmp.unlink(missing_ok=True)
        tc_tmp.unlink(missing_ok=True)
        fki_tmp.unlink(missing_ok=True)
        xnu_tmp.unlink(missing_ok=True)

    with open(args.out, "rb+") as fh:
        os.fsync(fh.fileno())
    ensure_clean_hfs(args.src)

    if not success or failed_line:
        hint = ""
        if saw_enomem and eff_carve_mb == 0:
            hint = "; contiguous RAM unavailable — run 'sudo xnulinux grub install --carve-mb 4096 && sudo xnulinux grub boot-once && sudo reboot' then retry"
        raise SystemExit(f"x86-mk-apfs: build failed ({failed_line or f'insmod rc={rc}'}; see {log_path}{hint})")


def main() -> None:
    ap = argparse.ArgumentParser(description="Build a native multi-volume Intel macOS 26.x APFS disk image on Linux.")
    ap.add_argument("--src", type=Path, default=BASE_ROOT / "build/macos26-intel/macos26-root.hfs", help="Source HFS+ rootfs image")
    ap.add_argument("--out", type=Path, default=BASE_ROOT / "build/macos26-intel/macos26-root.apfs", help="Output APFS GPT disk image")
    ap.add_argument("--kc", type=Path, default=BASE_ROOT / "build/macos26-intel/kc-x86_64.bin", help="Linked x86_64 kernel collection")
    ap.add_argument("--trustcache", type=Path, default=BASE_ROOT / "build/macos26-intel/macos26-os.tc", help="Merged static trustcache")
    ap.add_argument("--apfs-helper", type=Path, default=None, help="Prebuilt entitlement-signed xnu-apfs-helper Mach-O binary")
    ap.add_argument("--backend", choices=("auto", "qemu", "host"), default="auto",
                    help="Execution backend: qemu (KVM VM), host (direct fki.ko+xnu.ko), or auto (default)")
    ap.add_argument("--vol-name", default="Macintosh HD", help="APFS System volume name (default: Macintosh HD)")
    ap.add_argument("--layout", choices=("split", "single"), default="split", help="APFS layout: split (RO System + RW Data Volume Group + Firmlinks, default) or single")
    ap.add_argument("--size-gb", type=int, default=40, help="Target APFS sparse image size in GiB (default: 40)")
    ap.add_argument("--cpus", type=int, default=4, help="Hosted XNU CPU count during conversion (default: 4)")
    ap.add_argument("--ram-mb", type=int, default=2048, help="RAM handed to hosted XNU in MiB (default: 2048)")
    ap.add_argument("--carve-mb", type=int, default=0, help="Optional static memmap= carve-out in MiB (0 = stock cmdline dynamic allocation, default)")
    ap.add_argument("--carve-base", default="0x120000000", help="Optional static carve-out base GPA when --carve-mb > 0")
    ap.add_argument("--kernel", type=Path, default=_default_qemu_kernel(), help="Host Linux kernel image for QEMU")
    ap.add_argument("--timeout", type=int, default=1800, help="Overall APFS conversion timeout in seconds (default: 1800)")
    ap.add_argument(
        "--work",
        type=Path,
        default=(BASE_ROOT / "build/apfs-work") if SCRIPT_DIR.name == "scripts" else None,
        help="Working directory for temporary initramfs/logs",
    )
    ap.add_argument("--empty-only", action="store_true", help="Smoke test: format APFS volumes and write tiny marker files without full OS clone")
    ap.add_argument("--verify-boot", action="store_true", help="After building, boot-test the APFS image in QEMU (snapshot=on) with strict AMFI")
    ap.add_argument("--verify-only", action="store_true", help="Skip image build and boot-verify an existing --out APFS image (snapshot=on)")
    args = ap.parse_args()

    args.src = args.src.resolve()
    args.out = args.out.resolve()
    args.kc = args.kc.resolve()
    args.trustcache = args.trustcache.resolve()
    args.work = (args.work if args.work is not None else (args.out.parent / ".apfs-work")).resolve()
    if args.apfs_helper is not None:
        args.apfs_helper = args.apfs_helper.resolve()
    probe_script = _find_script("apfs-probe.py")

    if args.verify_only:
        if not args.out.is_file():
            raise SystemExit(f"x86-mk-apfs: APFS image not found: {args.out}")
        for label, p in (("kernel collection", args.kc), ("trustcache", args.trustcache)):
            if not p.is_file():
                raise SystemExit(f"x86-mk-apfs: {label} not found: {p}")
        if not args.kernel.is_file():
            raise SystemExit(f"x86-mk-apfs: host kernel not found at {args.kernel} (pass --kernel)")
        args.work.mkdir(parents=True, exist_ok=True)
        if not (args.work / "initramfs").is_dir():
            build_initramfs(
                args.work, args.kc, args.trustcache, "true\n", args.carve_base, args.carve_mb, args.ram_mb, args.cpus
            )
        probe_out = subprocess.check_output([sys.executable, str(probe_script), str(args.out)], text=True)
        uuids = {
            k.strip(): v.strip()
            for ln in probe_out.splitlines()
            if "=" in ln
            for k, v in (ln.split("=", 1),)
        }
        run_verify_boot(
            args.work, args.out, args.kc, args.trustcache, uuids, args.kernel,
            args.carve_base, args.carve_mb, args.ram_mb, args.cpus,
        )
        return

    for label, p in (("source HFS+ rootfs", args.src), ("kernel collection", args.kc), ("trustcache", args.trustcache)):
        if not p.is_file():
            raise SystemExit(f"x86-mk-apfs: missing {label}: {p}")

    eff_backend = args.backend
    if eff_backend == "auto":
        host_ok, _ = _host_can_run_xnu()
        qemu_ok = _qemu_usable(args.kernel)
        if host_ok and ((not qemu_ok) or _mem_available_mb() < max(4096, args.ram_mb + 2048)):
            eff_backend = "host"
        elif qemu_ok:
            eff_backend = "qemu"
        elif host_ok:
            eff_backend = "host"
        else:
            raise SystemExit(
                "x86-mk-apfs: neither QEMU/KVM with readable kernel nor root host execution is available"
            )
    elif eff_backend == "qemu":
        if not args.kernel.is_file():
            raise SystemExit(f"x86-mk-apfs: host kernel not found at {args.kernel} (pass --kernel)")
        if not shutil.which("qemu-system-x86_64"):
            raise SystemExit("x86-mk-apfs: missing qemu-system-x86_64")

    ensure_clean_hfs(args.src)

    if args.size_gb < 2:
        raise SystemExit("x86-mk-apfs: --size-gb must be at least 2 (APFS needs >=2 GiB for System+Data+Preboot+VM volumes)")
    size_bytes = args.size_gb * (1024 ** 3)
    if not args.empty_only:
        src_sz = args.src.stat().st_size
        min_bytes = src_sz + 8 * (1024 ** 3)
        if size_bytes < min_bytes:
            size_bytes = ((min_bytes + (1024 ** 3) - 1) // (1024 ** 3)) * (1024 ** 3)
            print(f"=== Auto-sized APFS image to {size_bytes // (1024 ** 3)} GiB to fit source + Preboot ===")

    args.work.mkdir(parents=True, exist_ok=True)
    print(f"=== Creating {size_bytes // (1024 ** 3)} GiB sparse GPT Apple_APFS image ({args.layout}, backend={eff_backend}): {args.out} ===")
    create_gpt_apfs_image(args.out, size_bytes)

    helper_b64 = ""
    if args.layout == "split":
        helper_bin = resolve_apfs_helper(args.work, args.apfs_helper)
        helper_b64 = _encode_helper_payload(helper_bin)

    guest_script = build_guest_script(args.vol_name, args.empty_only, layout=args.layout, helper_b64=helper_b64)
    if eff_backend == "host":
        run_host_apfs_builder(args, guest_script)
    else:
        initrd = build_initramfs(
            args.work, args.kc, args.trustcache, guest_script, args.carve_base, args.carve_mb, args.ram_mb, args.cpus,
            kver=_kver_for_kernel(args.kernel),
        )

        qemu_mem = max(3584, args.ram_mb + 1536)
        qemu_cmd = [
            "qemu-system-x86_64",
            "-accel", "kvm",
            "-cpu", "host,-kvm-asyncpf,-kvm-asyncpf-int",
            "-smp", str(max(4, args.cpus)),
            "-m", str(qemu_mem),
            "-kernel", str(args.kernel),
            "-initrd", str(initrd),
            "-append", _kernel_append_str(args.carve_base, args.carve_mb),
            "-drive", f"file={args.src},if=virtio,format=raw,cache=unsafe,snapshot=on",
            "-drive", f"file={args.out},if=virtio,format=raw,cache=unsafe",
            "-nographic",
            "-no-reboot",
        ]

        log_path = args.work / "mk-apfs.log"
        print(f"=== Running hosted XNU APFS builder (layout={args.layout}, log: {log_path}) ===")
        success = False
        failed_line = None
        with open(log_path, "w") as logf:
            proc = subprocess.Popen(qemu_cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, bufsize=1)
            try:
                assert proc.stdout is not None
                for line in proc.stdout:
                    logf.write(line)
                    if "xnu-cons] > " in line:
                        continue
                    if any(
                        k in line
                        for k in (
                            "=== [APFS",
                            "  cloning /",
                            "APFS_BUILD_",
                            "VOLUME_GROUP_UUID=",
                            "FIRMLINK",
                            "newfs_apfs",
                            "mount_apfs",
                            "xnu.ko rc=",
                            "Filesystem",
                            "/dev/disk1",
                        )
                    ):
                        print(" ", line.rstrip())
                    if "xnu-cons] === APFS_BUILD_SUCCESS ===" in line:
                        success = True
                    elif "xnu-cons] APFS_BUILD_FAILED" in line:
                        failed_line = line.strip()
                rc = proc.wait(timeout=args.timeout)
            except subprocess.TimeoutExpired:
                proc.kill()
                raise SystemExit(f"x86-mk-apfs: timed out after {args.timeout}s (see {log_path})")

        with open(args.out, "rb+") as fh:
            os.fsync(fh.fileno())

        if not success or failed_line:
            raise SystemExit(f"x86-mk-apfs: build failed ({failed_line or f'qemu rc={rc}'}; see {log_path})")

    print(f"=== Probing generated APFS container ({args.out}) ===")
    subprocess.run([sys.executable, str(probe_script), "--list", str(args.out)], check=True)
    probe_out = subprocess.check_output([sys.executable, str(probe_script), str(args.out)], text=True)
    conf_path = Path(f"{args.out}.conf")
    conf_path.write_text(probe_out)
    print(f"=== Wrote {conf_path} ===")
    print(probe_out.strip())

    if args.verify_boot and not args.empty_only:
        uuids = {}
        for ln in probe_out.splitlines():
            if "=" in ln:
                k, v = ln.split("=", 1)
                uuids[k.strip()] = v.strip()
        run_verify_boot(
            args.work, args.out, args.kc, args.trustcache, uuids, args.kernel,
            args.carve_base, args.carve_mb, args.ram_mb, args.cpus,
        )


if __name__ == "__main__":
    main()
