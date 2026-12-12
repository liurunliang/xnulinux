#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Install, inspect, arm one-shot boot, or remove xnulinux x86_64 Direct Boot (Phase 1).
#
# Sets up a desktopless systemd target (xnulinux-direct.target), prebuilt (and
# optionally DKMS-registered) fki.ko + xnu.ko, standalone runtime binaries under
# /usr/local/libexec/xnulinux/, and a standalone GRUB2 boot entry (leaving the
# default Linux entry untouched).
#
# Usage:
#   scripts/x86-direct-install.sh install [--carve-mb N] [--carve-base HEX] [--force-conf]
#   scripts/x86-direct-install.sh boot-once
#   scripts/x86-direct-install.sh status
#   scripts/x86-direct-install.sh remove
set -euo pipefail
export PATH="$PATH:/usr/local/sbin:/usr/local/bin:/usr/sbin:/sbin"

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
if [ -d "$SCRIPT_DIR/../fki-ko" ] || [ -d "$SCRIPT_DIR/../tools/direct" ]; then
  ROOT=$(cd "$SCRIPT_DIR/.." && pwd)
  IN_REPO=1
else
  ROOT="$SCRIPT_DIR"
  IN_REPO=0
fi
KVER=${KVER:-$(uname -r)}
KDIR=${KDIR:-/lib/modules/$KVER/build}

if [ -z "${LIBEXEC_DIR:-}" ]; then
  if [ "$IN_REPO" = "1" ]; then
    LIBEXEC_DIR="/usr/local/libexec/xnulinux"
  else
    LIBEXEC_DIR="$SCRIPT_DIR"
  fi
fi
DIRECT_CONF=${DIRECT_CONF:-/etc/xnulinux-direct.conf}
SYSTEMD_DIR=${SYSTEMD_DIR:-/etc/systemd/system}
NM_CONF_DIR=${NM_CONF_DIR:-/etc/NetworkManager/conf.d}
GRUB_DIR=${GRUB_DIR:-/etc/grub.d}
GRUB_CFG=${GRUB_CFG:-/boot/grub/grub.cfg}
GRUB_ENV=${GRUB_ENV:-/boot/grub/grubenv}
FIRMWARE_DIR=${FIRMWARE_DIR:-/lib/firmware}
MOD_INSTALL_DIR=${MOD_INSTALL_DIR:-/lib/modules/$KVER/extra/xnulinux}
VAR_DIR=${VAR_DIR:-/var/lib/xnulinux}
PROC_ROOT=${PROC_ROOT:-/proc}
SYSFS_ROOT=${SYSFS_ROOT:-/sys}
KEEP_PACKAGE_FILES=${KEEP_PACKAGE_FILES:-auto}

if [ "$IN_REPO" = "1" ]; then
  KC=${KC:-$ROOT/build/macos26-intel/kc-x86_64.bin}
  TRUSTCACHE=${TRUSTCACHE:-$ROOT/build/macos26-intel/macos26-os.tc}
  if [ -z "${ROOTFS:-}" ]; then
    if [ -r "$ROOT/build/macos26-intel/macos26-root.apfs" ]; then
      ROOTFS="$ROOT/build/macos26-intel/macos26-root.apfs"
    else
      ROOTFS="$ROOT/build/macos26-intel/macos26-root.hfs"
    fi
  fi
else
  KC=${KC:-$FIRMWARE_DIR/xnu/kc-x86_64.bin}
  TRUSTCACHE=${TRUSTCACHE:-$FIRMWARE_DIR/xnu/macos26-os.tc}
  if [ -z "${ROOTFS:-}" ]; then
    if [ -r "$VAR_DIR/macos26-root.apfs" ] || [ ! -r "$VAR_DIR/macos26-root.hfs" ]; then
      ROOTFS="$VAR_DIR/macos26-root.apfs"
    else
      ROOTFS="$VAR_DIR/macos26-root.hfs"
    fi
  fi
fi

find_installed_ko() {
  local name="$1" p
  for p in \
    "$MOD_INSTALL_DIR/$name.ko" \
    "$MOD_INSTALL_DIR/$name.ko.xz" \
    "$MOD_INSTALL_DIR/$name.ko.zst" \
    "$MOD_INSTALL_DIR/$name.ko.gz" \
    "/lib/modules/$KVER/updates/dkms/$name.ko" \
    "/lib/modules/$KVER/updates/dkms/$name.ko.xz" \
    "/lib/modules/$KVER/updates/dkms/$name.ko.zst" \
    "/lib/modules/$KVER/updates/dkms/$name.ko.gz" \
    "/lib/modules/$KVER/extra/xnulinux/$name.ko" \
    "/lib/modules/$KVER/extra/xnulinux/$name.ko.xz" \
    "/lib/modules/$KVER/extra/xnulinux/$name.ko.zst" \
    "/lib/modules/$KVER/extra/xnulinux/$name.ko.gz"; do
    if [ -r "$p" ]; then
      echo "$p"
      return 0
    fi
  done
  p=$(modinfo -k "$KVER" -n "$name" 2>/dev/null || true)
  if [ -n "$p" ] && [ -r "$p" ]; then
    echo "$p"
    return 0
  fi
  return 1
}

CARVE_MB=${CARVE_MB:-0}
CARVE_BASE=${CARVE_BASE:-}
INSTALL_DKMS=${INSTALL_DKMS:-auto}
SIGN_MODULES=${SIGN_MODULES:-auto}
MOK_KEY=${MOK_KEY:-/var/lib/dkms/mok.key}
MOK_CERT=${MOK_CERT:-/var/lib/dkms/mok.pub}
SKIP_MODULE_BUILD=${SKIP_MODULE_BUILD:-0}
SKIP_TOOL_BUILD=${SKIP_TOOL_BUILD:-0}
FORCE_CONF=0

# Resolve relative paths against caller's working directory
for _v in KC ROOTFS TRUSTCACHE; do
  _val=${!_v:-}
  if [ -n "$_val" ] && [[ "$_val" != /* ]]; then
    printf -v "$_v" %s "$PWD/$_val"
  fi
done

run_root() {
  if [ "$(id -u)" -eq 0 ] || [ -n "${NO_SUDO:-}" ]; then
    "$@"
  else
    sudo "$@"
  fi
}

secure_boot_enabled() {
  local f=/sys/firmware/efi/efivars/SecureBoot-8be4df61-93ca-11d2-aa0d-00e098032b8c
  [ -r "$f" ] && [ "$(od -An -j4 -N1 -t u1 "$f" 2>/dev/null | tr -d ' \n')" = "1" ]
}

sign_mod() {
  local ko="$1"
  local sf="$KDIR/scripts/sign-file"
  [ -x "$sf" ] || { echo "x86-direct-install: Secure Boot enabled but missing $sf" >&2; exit 1; }
  run_root test -r "$MOK_KEY" || { echo "x86-direct-install: missing MOK key $MOK_KEY" >&2; exit 1; }
  [ -r "$MOK_CERT" ] || { echo "x86-direct-install: missing MOK cert $MOK_CERT" >&2; exit 1; }
  run_root "$sf" sha256 "$MOK_KEY" "$MOK_CERT" "$ko"
}

pick_auto_carve() {
  local total_kb=0 cmdline=""
  [ -r "$PROC_ROOT/meminfo" ] && total_kb=$(awk '/^MemTotal:/ {print $2; exit}' "$PROC_ROOT/meminfo" 2>/dev/null || echo 0)
  [ -r "$PROC_ROOT/cmdline" ] && cmdline=$(cat "$PROC_ROOT/cmdline" 2>/dev/null || true)
  run_root cat "$PROC_ROOT/iomem" | python3 -c '
import glob, os, re, sys

total_mb = int(sys.argv[1]) // 1024
sysfs_root = sys.argv[2]
cmdline = sys.argv[3]

active_carve = None
for tok in cmdline.split():
    tok = tok.strip("\"\x27")
    m = re.match(r"^memmap=(\d+)[Mm]\$(0x[0-9a-fA-F]+)$", tok)
    if m:
        sz = int(m.group(1)) << 20
        base = int(m.group(2), 16)
        active_carve = (base, base + sz)
        break

def detect_dgpu(sysfs):
    for dev in sorted(glob.glob(os.path.join(sysfs, "class/drm/renderD*/device"))):
        try:
            vendor = open(os.path.join(dev, "vendor")).read().strip().lower()
        except OSError:
            continue
        if vendor == "0x10de":
            return True
        if vendor == "0x1002":
            vram_mb = 0
            try:
                vram_mb = int(open(os.path.join(dev, "mem_info_vram_total")).read().strip()) >> 20
            except (OSError, ValueError):
                pass
            boot_vga = ""
            try:
                boot_vga = open(os.path.join(dev, "boot_vga")).read().strip()
            except OSError:
                pass
            if vram_mb >= 4096 or (vram_mb >= 2048 and boot_vga == "0"):
                return True
        if vendor == "0x8086":
            lmem_mb = 0
            try:
                lmem_mb = int(open(os.path.join(dev, "lmem_total_bytes")).read().strip()) >> 20
            except (OSError, ValueError):
                pass
            bdf = os.path.basename(os.path.realpath(dev))
            if lmem_mb >= 1024 or (bdf and bdf != "0000:00:02.0" and ":" in bdf):
                return True
    return False

ram_raw = []
other = []
reclaimed_mb = 0
for line in sys.stdin:
    if not line or line[0].isspace():
        continue
    m = re.match(r"^([0-9a-fA-F]+)-([0-9a-fA-F]+)\s*:\s*(.+?)\s*$", line)
    if not m:
        continue
    lo = int(m.group(1), 16)
    hi = int(m.group(2), 16) + 1
    name = m.group(3)
    if name == "System RAM":
        ram_raw.append((lo, hi))
    elif active_carve and name == "Reserved" and active_carve[0] <= lo and hi <= active_carve[1]:
        # Re-running install while booted with memmap= sees the carve-out as Reserved.
        ram_raw.append((lo, hi))
        reclaimed_mb += (hi - lo) >> 20
    else:
        other.append((lo, hi, name))

ram = []
for lo, hi in sorted(ram_raw):
    if ram and ram[-1][1] >= lo:
        ram[-1] = (ram[-1][0], max(ram[-1][1], hi))
    else:
        ram.append((lo, hi))

def overlaps_other(b, e):
    for lo, hi, name in other:
        if b < hi and lo < e:
            return name
    return None

if total_mb > 0:
    total_mb += reclaimed_mb
else:
    total_mb = sum((hi - lo) for lo, hi in ram) >> 20
low_ram_mb = sum((min(hi, 4 << 30) - lo) for lo, hi in ram if lo < (4 << 30)) >> 20
has_dgpu = detect_dgpu(sysfs_root)
# Desktopless Linux host (no X11/Wayland/DE) needs less RAM than a full desktop:
# keep 1.5-2.5 GiB when a discrete GPU has its own VRAM, or 3-4.5 GiB when an iGPU
# shares system RAM for i915/AMDGPU GEM buffers and Vulkan shader compilation
# (Intel ANV also caps its Vulkan heap to 50% of Linux MemTotal).
if has_dgpu:
    host_res = max(1536, min(2560, (total_mb * 12) // 100))
else:
    host_res = max(3072, min(4608, (total_mb * 28) // 100))
target_mb = max(0, total_mb - host_res)
head_pad = (64 << 20) if low_ram_mb >= 1024 else (512 << 20)
tail_pad = 64 << 20

cands = sorted([r for r in ram if r[1] > (4 << 30)], key=lambda r: r[1] - r[0], reverse=True)
for lo, hi in cands:
    s_min = max(lo + head_pad, 4 << 30)
    e_max = hi - tail_pad
    if e_max <= s_min:
        continue
    avail_mb = (e_max - s_min) >> 20
    want_mb = min(target_mb, avail_mb) if target_mb > 0 else avail_mb
    want_mb = (want_mb // 256) * 256
    if want_mb < 2048:
        continue
    want_len = want_mb << 20
    for align in (1 << 30, 2 << 20):
        b = (s_min + align - 1) & ~(align - 1)
        if b + want_len <= e_max and not overlaps_other(b, b + want_len):
            print(f"{want_mb} {hex(b)}")
            sys.exit(0)
print("0 ")
' "$total_kb" "$SYSFS_ROOT" "$cmdline"
}

pick_carve_base() {
  local want_mb="$1" want_base="${2:-}" cmdline=""
  [ -r "$PROC_ROOT/cmdline" ] && cmdline=$(cat "$PROC_ROOT/cmdline" 2>/dev/null || true)
  run_root cat "$PROC_ROOT/iomem" | python3 -c '
import re, sys

want_mb = int(sys.argv[1])
want_len = want_mb << 20
want_base_s = sys.argv[2]
cmdline = sys.argv[3]

active_carve = None
for tok in cmdline.split():
    tok = tok.strip("\"\x27")
    m = re.match(r"^memmap=(\d+)[Mm]\$(0x[0-9a-fA-F]+)$", tok)
    if m:
        sz = int(m.group(1)) << 20
        base = int(m.group(2), 16)
        active_carve = (base, base + sz)
        break

ram_raw = []
other = []
for line in sys.stdin:
    if not line or line[0].isspace():
        continue
    m = re.match(r"^([0-9a-fA-F]+)-([0-9a-fA-F]+)\s*:\s*(.+?)\s*$", line)
    if not m:
        continue
    lo = int(m.group(1), 16)
    hi = int(m.group(2), 16) + 1
    name = m.group(3)
    if name == "System RAM":
        ram_raw.append((lo, hi))
    elif active_carve and name == "Reserved" and active_carve[0] <= lo and hi <= active_carve[1]:
        ram_raw.append((lo, hi))
    else:
        other.append((lo, hi, name))

ram = []
for lo, hi in sorted(ram_raw):
    if ram and ram[-1][1] >= lo:
        ram[-1] = (ram[-1][0], max(ram[-1][1], hi))
    else:
        ram.append((lo, hi))

def overlaps_other(b, e):
    for lo, hi, name in other:
        if b < hi and lo < e:
            return name
    return None

if want_base_s:
    b = int(want_base_s, 0)
    e = b + want_len
    if b & ((2 << 20) - 1):
        sys.exit(f"CARVE_BASE {hex(b)} is not 2 MiB aligned")
    if not any(lo <= b and e <= hi for lo, hi in ram):
        sys.exit(f"CARVE_BASE [{hex(b)}, {hex(e)}) is not inside a System RAM region")
    ov = overlaps_other(b, e)
    if ov:
        sys.exit(f"CARVE_BASE [{hex(b)}, {hex(e)}) overlaps {ov}")
    print(hex(b))
    sys.exit(0)

low_ram_mb = sum((min(hi, 4 << 30) - lo) for lo, hi in ram if lo < (4 << 30)) >> 20
head_pad = (64 << 20) if low_ram_mb >= 1024 else (512 << 20)
tail_pad = 64 << 20
cands = sorted([r for r in ram if r[1] > (4 << 30)], key=lambda r: r[1] - r[0], reverse=True)
for lo, hi in cands:
    s_min = max(lo + head_pad, 4 << 30)
    e_max = hi - tail_pad
    for align in (1 << 30, 2 << 20):
        b = (s_min + align - 1) & ~(align - 1)
        if b + want_len <= e_max and not overlaps_other(b, b + want_len):
            print(hex(b))
            sys.exit(0)
sys.exit(f"No suitable {want_mb} MiB contiguous System RAM range >= 4 GiB found in /proc/iomem")
' "$want_mb" "$want_base" "$cmdline"
}

build_and_install_modules() {
  if [ "$IN_REPO" = "0" ] || [ "${PREBUILT_MODULES:-0}" = "1" ]; then
    local fki_ko xnu_ko
    fki_ko=$(find_installed_ko fki || true)
    xnu_ko=$(find_installed_ko xnu || true)
    if { [ -z "$fki_ko" ] || [ -z "$xnu_ko" ]; } && command -v dkms >/dev/null 2>&1 && [ -d "$KDIR" ]; then
      echo "=== Building xnulinux DKMS modules for $KVER ==="
      run_root dkms autoinstall -k "$KVER" || true
      fki_ko=$(find_installed_ko fki || true)
      xnu_ko=$(find_installed_ko xnu || true)
    fi
    [ -n "$fki_ko" ] && [ -r "$fki_ko" ] || {
      echo "x86-direct-install: missing installed fki kernel module for $KVER (run: sudo dkms autoinstall)" >&2
      exit 1
    }
    [ -n "$xnu_ko" ] && [ -r "$xnu_ko" ] || {
      echo "x86-direct-install: missing installed xnu kernel module for $KVER (run: sudo dkms autoinstall)" >&2
      exit 1
    }
    echo "Using installed kernel modules -> $fki_ko, $xnu_ko"
    return 0
  fi

  if [ "$SKIP_MODULE_BUILD" != "1" ]; then
    [ -d "$KDIR" ] || { echo "x86-direct-install: missing kernel headers $KDIR" >&2; exit 1; }
    echo "=== Building fki.ko and xnu.ko for $KVER ==="
    make -s -C "$KDIR" M="$ROOT/fki-ko" modules
    make -s -C "$KDIR" M="$ROOT/xnu-ko" KBUILD_EXTRA_SYMBOLS="$ROOT/fki-ko/Module.symvers" modules
    if [ "$SIGN_MODULES" = "1" ] || { [ "$SIGN_MODULES" = "auto" ] && secure_boot_enabled; }; then
      echo "=== Signing fki.ko and xnu.ko with MOK ($MOK_CERT) ==="
      sign_mod "$ROOT/fki-ko/fki.ko"
      sign_mod "$ROOT/xnu-ko/xnu.ko"
    fi
  fi

  [ -r "$ROOT/fki-ko/fki.ko" ] || { echo "x86-direct-install: missing $ROOT/fki-ko/fki.ko" >&2; exit 1; }
  [ -r "$ROOT/xnu-ko/xnu.ko" ] || { echo "x86-direct-install: missing $ROOT/xnu-ko/xnu.ko" >&2; exit 1; }

  run_root mkdir -p "$MOD_INSTALL_DIR"
  run_root install -m 0644 "$ROOT/fki-ko/fki.ko" "$MOD_INSTALL_DIR/fki.ko"
  run_root install -m 0644 "$ROOT/xnu-ko/xnu.ko" "$MOD_INSTALL_DIR/xnu.ko"
  run_root depmod -a "$KVER"
  echo "Installed kernel modules -> $MOD_INSTALL_DIR/{fki,xnu}.ko"

  if [ "$INSTALL_DKMS" = "1" ] || { [ "$INSTALL_DKMS" = "auto" ] && command -v dkms >/dev/null 2>&1; }; then
    local dkms_src="/usr/src/xnulinux-1.0"
    echo "=== Registering DKMS source tree ($dkms_src) ==="
    run_root dkms remove -m xnulinux -v 1.0 --all >/dev/null 2>&1 || true
    run_root rm -rf "$dkms_src"
    run_root mkdir -p "$dkms_src/xnu-patches/include"
    run_root cp -a "$ROOT/fki-ko" "$dkms_src/"
    run_root cp -a "$ROOT/xnu-ko" "$dkms_src/"
    run_root cp -a "$ROOT/xnu-patches/include/linux64_abi.h" "$dkms_src/xnu-patches/include/"
    run_root make -s -C "$KDIR" M="$dkms_src/fki-ko" clean >/dev/null 2>&1 || true
    run_root make -s -C "$KDIR" M="$dkms_src/xnu-ko" clean >/dev/null 2>&1 || true
    run_root tee "$dkms_src/dkms.conf" >/dev/null <<'DKMS'
PACKAGE_NAME="xnulinux"
PACKAGE_VERSION="1.0"
AUTOINSTALL="yes"
MAKE[0]="make -C ${kernel_source_dir} M=${dkms_tree}/${PACKAGE_NAME}/${PACKAGE_VERSION}/build/fki-ko modules && make -C ${kernel_source_dir} M=${dkms_tree}/${PACKAGE_NAME}/${PACKAGE_VERSION}/build/xnu-ko KBUILD_EXTRA_SYMBOLS=${dkms_tree}/${PACKAGE_NAME}/${PACKAGE_VERSION}/build/fki-ko/Module.symvers modules"
CLEAN="make -C ${kernel_source_dir} M=${dkms_tree}/${PACKAGE_NAME}/${PACKAGE_VERSION}/build/fki-ko clean; make -C ${kernel_source_dir} M=${dkms_tree}/${PACKAGE_NAME}/${PACKAGE_VERSION}/build/xnu-ko clean"
BUILT_MODULE_NAME[0]="fki"
BUILT_MODULE_LOCATION[0]="fki-ko"
DEST_MODULE_LOCATION[0]="/extra/xnulinux"
BUILT_MODULE_NAME[1]="xnu"
BUILT_MODULE_LOCATION[1]="xnu-ko"
DEST_MODULE_LOCATION[1]="/extra/xnulinux"
DKMS
    run_root dkms add -m xnulinux -v 1.0 >/dev/null 2>&1 || true
    echo "DKMS registered (future kernel upgrades will auto-rebuild fki.ko + xnu.ko)"
  fi
}

build_and_install_tools() {
  if [ "$IN_REPO" = "0" ]; then
    [ -x "$SCRIPT_DIR/xnud" ] || { echo "x86-direct-install: missing $SCRIPT_DIR/xnud" >&2; exit 1; }
    [ -r "$SCRIPT_DIR/xnu-direct-boot.sh" ] || { echo "x86-direct-install: missing $SCRIPT_DIR/xnu-direct-boot.sh" >&2; exit 1; }
    if [ "$(readlink -f "$LIBEXEC_DIR" 2>/dev/null || echo "$LIBEXEC_DIR")" = "$(readlink -f "$SCRIPT_DIR" 2>/dev/null || echo "$SCRIPT_DIR")" ]; then
      echo "Using installed runtime tools -> $LIBEXEC_DIR"
      return 0
    fi
    run_root mkdir -p "$LIBEXEC_DIR"
    for f in xnu-direct-boot.sh vm-net-up.sh apfs-probe.py x86-hfs.sh xnud xnu-extdisk xm2v-server libxnu_m2v.so; do
      if [ -e "$SCRIPT_DIR/$f" ]; then
        if [ -x "$SCRIPT_DIR/$f" ]; then
          run_root install -m 0755 "$SCRIPT_DIR/$f" "$LIBEXEC_DIR/$f"
        else
          run_root install -m 0644 "$SCRIPT_DIR/$f" "$LIBEXEC_DIR/$f"
        fi
      fi
    done
    echo "Installed runtime tools -> $LIBEXEC_DIR"
    return 0
  fi

  mkdir -p "$ROOT/build/tools"
  if [ "$SKIP_TOOL_BUILD" != "1" ]; then
    echo "=== Building unified host device daemon (xnud) ==="
    make -s -C "$ROOT/tools/xnud" OUT="$ROOT/build/tools/xnud"
    cc -O2 -Wall -Wextra -Werror "$ROOT/tools/hosted/xnu-extdisk.c" -o "$ROOT/build/tools/xnu-extdisk"
  fi

  run_root mkdir -p "$LIBEXEC_DIR"
  run_root install -m 0755 "$ROOT/tools/direct/xnu-direct-boot.sh" "$LIBEXEC_DIR/xnu-direct-boot.sh"
  run_root install -m 0755 "$ROOT/scripts/vm-net-up.sh" "$LIBEXEC_DIR/vm-net-up.sh"
  run_root install -m 0755 "$ROOT/scripts/apfs-probe.py" "$LIBEXEC_DIR/apfs-probe.py"
  run_root install -m 0644 "$ROOT/scripts/x86-hfs.sh" "$LIBEXEC_DIR/x86-hfs.sh"
  [ -r "$ROOT/docs/x86_64-direct-boot-plan.md" ] && \
    run_root install -m 0644 "$ROOT/docs/x86_64-direct-boot-plan.md" "$LIBEXEC_DIR/x86_64-direct-boot-plan.md"

  [ -x "$ROOT/build/tools/xnud" ] || { echo "x86-direct-install: missing $ROOT/build/tools/xnud" >&2; exit 1; }
  run_root install -m 0755 "$ROOT/build/tools/xnud" "$LIBEXEC_DIR/xnud"
  [ -x "$ROOT/build/tools/xnu-extdisk" ] && run_root install -m 0755 "$ROOT/build/tools/xnu-extdisk" "$LIBEXEC_DIR/xnu-extdisk"
  [ -x "$ROOT/gpu/xnu-m2v-remote/xm2v-server" ] && run_root install -m 0755 "$ROOT/gpu/xnu-m2v-remote/xm2v-server" "$LIBEXEC_DIR/xm2v-server"

  # Remove superseded Phase 1 per-subsystem daemons if upgrading in place
  if [ "$LIBEXEC_DIR" != "/usr/libexec/xnulinux" ]; then
    run_root rm -f "$LIBEXEC_DIR/xnu-drm-kiosk" "$LIBEXEC_DIR/xnu-audiod" "$LIBEXEC_DIR/xm2v-relay"
  fi

  local m2v_so="$ROOT/gpu/xnu-cpu-metal/src/xnu-m2v-bridge/target/release/libxnu_m2v.so"
  if [ -r "$m2v_so" ]; then
    run_root install -m 0755 "$m2v_so" "$LIBEXEC_DIR/libxnu_m2v.so"
  fi
  echo "Installed runtime tools -> $LIBEXEC_DIR"
}

install_firmware() {
  [ -r "$KC" ] || { echo "x86-direct-install: missing KC $KC" >&2; exit 1; }
  [ -z "$TRUSTCACHE" ] || [ -r "$TRUSTCACHE" ] || { echo "x86-direct-install: missing TRUSTCACHE $TRUSTCACHE" >&2; exit 1; }

  run_root mkdir -p "$FIRMWARE_DIR/xnu"
  if ! cmp -s "$KC" "$FIRMWARE_DIR/xnu/kc-x86_64.bin" 2>/dev/null; then
    run_root install -m 0644 "$KC" "$FIRMWARE_DIR/xnu/kc-x86_64.bin"
  fi
  if [ -n "$TRUSTCACHE" ] && ! cmp -s "$TRUSTCACHE" "$FIRMWARE_DIR/xnu/macos26-os.tc" 2>/dev/null; then
    run_root install -m 0644 "$TRUSTCACHE" "$FIRMWARE_DIR/xnu/macos26-os.tc"
  fi
  echo "Installed firmware -> $FIRMWARE_DIR/xnu/"
}

install_systemd_units() {
  local unit_src_dir="$ROOT/tools/direct"
  [ -r "$unit_src_dir/xnulinux-direct.target" ] || unit_src_dir="$SCRIPT_DIR"
  [ -r "$unit_src_dir/xnulinux-direct.target" ] || { echo "x86-direct-install: missing xnulinux-direct.target" >&2; exit 1; }
  [ -r "$unit_src_dir/xnulinux-direct.service" ] || { echo "x86-direct-install: missing xnulinux-direct.service" >&2; exit 1; }

  run_root mkdir -p "$SYSTEMD_DIR" "$SYSTEMD_DIR/xnulinux-direct.target.wants"
  run_root install -m 0644 "$unit_src_dir/xnulinux-direct.target" "$SYSTEMD_DIR/xnulinux-direct.target"
  sed "s|/usr/local/libexec/xnulinux|$LIBEXEC_DIR|g" "$unit_src_dir/xnulinux-direct.service" | \
    run_root tee "$SYSTEMD_DIR/xnulinux-direct.service" >/dev/null
  run_root chmod 0644 "$SYSTEMD_DIR/xnulinux-direct.service"

  # Clear previous wants so removed/disabled host services do not linger
  run_root rm -f "$SYSTEMD_DIR"/xnulinux-direct.target.wants/*.service "$SYSTEMD_DIR"/xnulinux-direct.target.wants/*.socket
  run_root ln -sf "$SYSTEMD_DIR/xnulinux-direct.service" \
    "$SYSTEMD_DIR/xnulinux-direct.target.wants/xnulinux-direct.service"

  # Wire ONLY currently-enabled essential network and SSH units so direct boot
  # keeps Wi-Fi/Ethernet and remote SSH working without launching any desktop.
  local svc unit_path real_path seen_paths=" " linked=()
  for svc in dbus.service NetworkManager.service systemd-networkd.service iwd.service \
             wpa_supplicant.service networking.service systemd-resolved.service \
             ssh.socket ssh.service sshd.service; do
    if systemctl is-enabled "$svc" >/dev/null 2>&1; then
      unit_path=$(systemctl show -p FragmentPath --value "$svc" 2>/dev/null || true)
      [ -n "$unit_path" ] && [ -e "$unit_path" ] || unit_path="/lib/systemd/system/$svc"
      real_path=$(readlink -f "$unit_path" 2>/dev/null || echo "$unit_path")
      case "$seen_paths" in
        *" $real_path "*) continue ;;
      esac
      if [ -e "$unit_path" ] || [ -n "${NO_SUDO:-}" ]; then
        seen_paths="${seen_paths}${real_path} "
        run_root ln -sf "$unit_path" "$SYSTEMD_DIR/xnulinux-direct.target.wants/$svc"
        linked+=("$svc")
      fi
    fi
  done

  run_root systemctl daemon-reload
  echo "Installed systemd target -> $SYSTEMD_DIR/xnulinux-direct.target (wants: ${linked[*]:-none})"
}

install_config() {
  run_root mkdir -p "$(dirname "$DIRECT_CONF")" "$VAR_DIR"
  if [ -f "$DIRECT_CONF" ] && [ "$FORCE_CONF" != "1" ]; then
    echo "Keeping existing config $DIRECT_CONF (pass --force-conf to overwrite)"
    return 0
  fi

  local tc_line=""
  [ -n "$TRUSTCACHE" ] && tc_line="$FIRMWARE_DIR/xnu/macos26-os.tc"

  run_root tee "$DIRECT_CONF" >/dev/null <<CONF
# SPDX-License-Identifier: GPL-2.0-only
# Generated by scripts/x86-direct-install.sh (environment overrides take precedence).
KC=\${KC:-$FIRMWARE_DIR/xnu/kc-x86_64.bin}
TRUSTCACHE=\${TRUSTCACHE:-$tc_line}
ROOTFS=\${ROOTFS:-$ROOTFS}
CPUS=\${CPUS:-auto}
RAM_MB=\${RAM_MB:-auto}
RAM_INIT_MB=\${RAM_INIT_MB:-}
RAM_MIN_MB=\${RAM_MIN_MB:-}
HOST_RESERVE_MB=\${HOST_RESERVE_MB:-}
CARVE_MB=\${CARVE_MB:-$CARVE_MB}
CARVE_BASE=\${CARVE_BASE:-$CARVE_BASE}
AMFI=\${AMFI:-on}
SIP=\${SIP:-auto}
XNU_SMC_MODE=\${XNU_SMC_MODE:-auto}
MAC_MODEL=\${MAC_MODEL:-auto}
GPU=\${GPU:-auto}
AUDIO=\${AUDIO:-auto}
AUDIO_BACKEND=\${AUDIO_BACKEND:-alsa}
AUTO_USB_DISK=\${AUTO_USB_DISK:-1}
NET=\${NET:-auto}
NET_BRIDGE=\${NET_BRIDGE:-}
KEYSTORE=\${KEYSTORE:-$VAR_DIR/keystore.bin}
NVRAM=\${NVRAM:-$VAR_DIR/nvram.bin}
ON_HALT=\${ON_HALT:-poweroff}
ON_RESTART=\${ON_RESTART:-reboot}
CONF
  echo "Wrote $DIRECT_CONF"
}

install_grub_entry() {
  [ -d "$GRUB_DIR" ] && command -v update-grub >/dev/null 2>&1 || {
    echo "x86-direct-install: GRUB2 (update-grub / $GRUB_DIR) not found" >&2
    exit 1
  }
  [ -r "/boot/vmlinuz-$KVER" ] && [ -r "/boot/initrd.img-$KVER" ] || [ -n "${NO_SUDO:-}" ] || {
    echo "x86-direct-install: missing /boot/vmlinuz-$KVER or /boot/initrd.img-$KVER" >&2
    exit 1
  }
  local root_uuid
  root_uuid=$(findmnt -no UUID / 2>/dev/null || true)
  [ -n "$root_uuid" ] || { echo "x86-direct-install: could not determine root filesystem UUID" >&2; exit 1; }

  if [ "$CARVE_MB" = "auto" ]; then
    local auto_mb auto_base
    read -r auto_mb auto_base <<< "$(pick_auto_carve)"
    CARVE_MB="${auto_mb:-0}"
    CARVE_BASE="${auto_base:-}"
    if [ "$CARVE_MB" -gt 0 ] && [ -n "$CARVE_BASE" ]; then
      echo "Auto-selected static carve-out: ${CARVE_MB} MiB at ${CARVE_BASE} (pass --carve-mb 0 for paged fki_pmem)"
    else
      echo "No >= 2048 MiB high-RAM carve-out available; using paged fki_pmem"
      CARVE_MB=0
      CARVE_BASE=""
    fi
  elif [ "$CARVE_MB" -gt 0 ]; then
    CARVE_BASE=$(pick_carve_base "$CARVE_MB" "$CARVE_BASE")
    echo "Selected static carve-out: ${CARVE_MB} MiB at ${CARVE_BASE}"
  fi

  local grub_file="$GRUB_DIR/43_xnulinux_direct"
  run_root tee "$grub_file" >/dev/null <<EOF
#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Standalone GRUB2 menu entry for xnulinux x86_64 Direct Boot (macOS userspace).
# Leaves the default Linux entry untouched.
set -e
. /usr/share/grub/grub-mkconfig_lib

KVER="$KVER"
ROOT_UUID="$root_uuid"
CARVE_MB="$CARVE_MB"
CARVE_BASE="$CARVE_BASE"
MEMMAP_OPT=""
if [ -n "\$CARVE_MB" ] && [ "\$CARVE_MB" -gt 0 ] && [ -n "\$CARVE_BASE" ]; then
  MEMMAP_OPT=" 'memmap=\${CARVE_MB}M\\\$\${CARVE_BASE}'"
fi
BOOT_DEV="\$(\${grub_probe:-grub-probe} --target=device /boot)"
VMLINUZ="\$(make_system_path_relative_to_its_root "/boot/vmlinuz-\${KVER}")"
INITRD="\$(make_system_path_relative_to_its_root "/boot/initrd.img-\${KVER}")"

cat <<ENTRY
menuentry 'macOS (xnulinux direct boot, Linux \${KVER})' --class darwin --class macosx --class os \\\$menuentry_id_option 'xnulinux-direct-\${KVER}' {
	load_video
	insmod gzio
\$(prepare_grub_to_access_device "\${BOOT_DEV}" | sed 's/^/\t/')
	echo	'Booting macOS (xnulinux direct boot, Linux \${KVER}) ...'
	linux	\${VMLINUZ} root=UUID=\${ROOT_UUID} ro quiet loglevel=2 vt.global_cursor_default=0 no5lvl systemd.unit=xnulinux-direct.target\${MEMMAP_OPT}
	initrd	\${INITRD}
}
ENTRY
EOF
  run_root chmod 0755 "$grub_file"
  echo "Wrote $grub_file"

  echo "=== Running update-grub ==="
  run_root update-grub

  if [ -r "$GRUB_CFG" ] && ! run_root grep -qF "'xnulinux-direct-$KVER'" "$GRUB_CFG"; then
    echo "x86-direct-install: ERROR: entry 'xnulinux-direct-$KVER' not found in $GRUB_CFG" >&2
    exit 1
  fi
}

install_nm_unmanaged() {
  if [ -d "$(dirname "$NM_CONF_DIR")" ]; then
    run_root mkdir -p "$NM_CONF_DIR"
    run_root tee "$NM_CONF_DIR/99-xnulinux-unmanaged.conf" >/dev/null <<'NM'
# SPDX-License-Identifier: GPL-2.0-only
# Keep NetworkManager from running DHCP on fki.ko's xnu0 host link.
[keyfile]
unmanaged-devices=interface-name:xnu0;interface-name:xnu-wifi0
NM
    echo "Installed NetworkManager rule -> $NM_CONF_DIR/99-xnulinux-unmanaged.conf"
  fi
}

cmd_install() {
  [ "$(uname -m)" = "x86_64" ] || { echo "x86-direct-install: requires x86_64 Linux" >&2; exit 1; }
  [ -r "$ROOTFS" ] || { echo "x86-direct-install: missing ROOTFS $ROOTFS (set ROOTFS=...)" >&2; exit 1; }

  build_and_install_modules
  install_firmware
  build_and_install_tools
  install_grub_entry
  install_config
  install_systemd_units
  install_nm_unmanaged

  echo ""
  echo "=== xnulinux Direct Boot installed (default Linux entry untouched) ==="
  echo "  1. Verify dry-run boot plan:"
  echo "       scripts/x86-direct-install.sh status"
  echo "  2. Test safely once (reverts to default Linux automatically after reboot):"
  echo "       scripts/x86-direct-install.sh boot-once && sudo reboot"
  echo "  3. Escape hotkey inside macOS display: Ctrl+Alt+F12 (or Ctrl+Alt+Backspace)"
  echo "  4. Remove later: scripts/x86-direct-install.sh remove"
}

cmd_boot_once() {
  local entry_id="xnulinux-direct-$KVER"
  if ! run_root grep -qF "'$entry_id'" "$GRUB_CFG" 2>/dev/null; then
    echo "x86-direct-install: GRUB entry '$entry_id' not found in $GRUB_CFG (run 'install' first)" >&2
    exit 1
  fi
  run_root grub-reboot "$entry_id"
  echo "Armed one-shot GRUB direct boot entry: $entry_id"
  grub-editenv "$GRUB_ENV" list 2>/dev/null || true
  echo "Next reboot enters macOS direct boot once, then reverts to default Linux."
}

cmd_status() {
  local ok=1 m fki_ko xnu_ko
  echo "=== xnulinux x86_64 Direct Boot status ($KVER) ==="
  for m in fki xnu; do
    if fki_ko=$(find_installed_ko "$m"); then
      echo "  [OK]   $fki_ko"
    else
      echo "  [MISS] $MOD_INSTALL_DIR/$m.ko (or DKMS)"
      ok=0
    fi
  done
  for f in "$FIRMWARE_DIR/xnu/kc-x86_64.bin" \
           "$LIBEXEC_DIR/xnu-direct-boot.sh" "$LIBEXEC_DIR/xnud" \
           "$SYSTEMD_DIR/xnulinux-direct.target" "$SYSTEMD_DIR/xnulinux-direct.service" \
           "$GRUB_DIR/43_xnulinux_direct" "$DIRECT_CONF"; do
    if [ -r "$f" ]; then
      echo "  [OK]   $f"
    else
      echo "  [MISS] $f"
      ok=0
    fi
  done
  if run_root test -r "$GRUB_CFG" && run_root grep -qF "'xnulinux-direct-$KVER'" "$GRUB_CFG" 2>/dev/null; then
    echo "  [OK]   GRUB entry xnulinux-direct-$KVER present in $GRUB_CFG"
  else
    echo "  [MISS] GRUB entry xnulinux-direct-$KVER not in $GRUB_CFG"
    ok=0
  fi
  if [ -x "$LIBEXEC_DIR/xnu-direct-boot.sh" ] && [ -r "$DIRECT_CONF" ]; then
    echo "=== Resolved hardware & boot plan ==="
    DIRECT_CONF="$DIRECT_CONF" LIBEXEC_DIR="$LIBEXEC_DIR" MOD_DIR="$MOD_INSTALL_DIR" \
      FIRMWARE_DIR="$FIRMWARE_DIR" "$LIBEXEC_DIR/xnu-direct-boot.sh" plan || ok=0
  fi
  [ "$ok" = 1 ]
}

cmd_remove() {
  local keep_pkg=0
  if [ "$KEEP_PACKAGE_FILES" = "1" ]; then
    keep_pkg=1
  elif [ "$KEEP_PACKAGE_FILES" = "auto" ]; then
    if [ "$IN_REPO" = "0" ] || [ "$LIBEXEC_DIR" = "/usr/libexec/xnulinux" ]; then
      keep_pkg=1
    elif command -v dpkg >/dev/null 2>&1 && dpkg -S "$LIBEXEC_DIR/xnud" >/dev/null 2>&1; then
      keep_pkg=1
    fi
  fi

  run_root grub-reboot "" 2>/dev/null || true
  run_root rm -f "$GRUB_DIR/43_xnulinux_direct"
  if command -v update-grub >/dev/null 2>&1; then
    run_root update-grub
  fi
  run_root rm -rf "$SYSTEMD_DIR/xnulinux-direct.target.wants" \
    "$SYSTEMD_DIR/xnulinux-direct.target" "$SYSTEMD_DIR/xnulinux-direct.service" \
    "$NM_CONF_DIR/99-xnulinux-unmanaged.conf"
  run_root systemctl daemon-reload 2>/dev/null || true
  if [ "$keep_pkg" != "1" ]; then
    run_root rm -rf "$LIBEXEC_DIR"
    run_root rm -rf "$MOD_INSTALL_DIR"
    run_root depmod -a "$KVER" 2>/dev/null || true
    if command -v dkms >/dev/null 2>&1; then
      run_root dkms remove -m xnulinux -v 1.0 --all >/dev/null 2>&1 || true
      run_root rm -rf /usr/src/xnulinux-1.0
    fi
    echo "Removed xnulinux Direct Boot (kept: $DIRECT_CONF, /var/log/xnulinux, macOS disk image)"
  else
    echo "Removed xnulinux Direct Boot configuration (kept package runtime, DKMS modules, $DIRECT_CONF, /var/log/xnulinux, macOS disk image)"
  fi
}

CMD="${1:-}"
[ -n "$CMD" ] && shift || true

while [ $# -gt 0 ]; do
  case "$1" in
    --carve-mb)   CARVE_MB="$2"; shift 2 ;;
    --carve-base) CARVE_BASE="$2"; shift 2 ;;
    --force-conf) FORCE_CONF=1; shift ;;
    --no-dkms)    INSTALL_DKMS=0; shift ;;
    -h|--help)
      sed -n '2,14p' "$0" | sed 's/^# \{0,1\}//'
      exit 0
      ;;
    *)
      echo "x86-direct-install: unknown option '$1'" >&2
      exit 2
      ;;
  esac
done

case "$CMD" in
  install)   cmd_install ;;
  boot-once) cmd_boot_once ;;
  status)    cmd_status ;;
  remove)    cmd_remove ;;
  *)
    echo "Usage: $0 {install|boot-once|status|remove} [options]" >&2
    exit 2
    ;;
esac
