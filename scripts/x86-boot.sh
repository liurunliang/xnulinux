#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Native / bare-metal x86_64 Linux runner for hosted macOS 26.x (Intel).
#
# Builds fki.ko and xnu.ko against the running x86_64 kernel, verifies 4-level
# paging (no nokaslr / ibt=off / pti=off / memmap= boot parameters required on
# 4-level hosts; optional static memmap= carve-out via install-grub), loads
# fki.ko, configures xnu0 networking, installs the linked x86_64 kernel
# collection and trustcache under /lib/firmware/xnu/, and boots macOS 26.x
# natively in Ring 0 / Ring 3 with zero hypervisor.
#
# Usage:
#   scripts/x86-boot.sh check        dry-run host & artifact check (no sudo needed)
#   scripts/x86-boot.sh drm-probe    probe physical DRM monitor resolution/refresh/HiDPI
#   scripts/x86-boot.sh drm-attach   attach fullscreen DRM/KMS direct scanout to running macOS
#   scripts/x86-boot.sh disk-attach [--ro] PATH  hotplug a USB drive/image into running macOS (XnuExtDisk)
#   scripts/x86-boot.sh disk-detach              detach hotplug external disk from running macOS
#   scripts/x86-boot.sh disk-status              show hotplug external disk status
#   scripts/x86-boot.sh share-start [--ro] DIR   expose a Linux directory to macOS Finder (/Volumes/Linux)
#   scripts/x86-boot.sh share-stop               stop the Linux <-> macOS shared folder server
#   scripts/x86-boot.sh share-status             show shared folder server status
#   xnulinux grub install|boot-once|remove  or:
#   scripts/x86-boot.sh install-grub add a standalone GRUB entry + /etc/xnulinux-x86.conf (leaves default entry untouched)
#   scripts/x86-boot.sh boot-once    arm one-shot GRUB next_entry for the xnulinux entry (next reboot only)
#   scripts/x86-boot.sh remove-grub  remove the standalone GRUB entry + /etc/xnulinux-x86.conf
#   scripts/x86-boot.sh              build, sign (if Secure Boot), load, and boot hosted macOS (detached)
#   scripts/x86-boot.sh --wait       wait and log the run (0 halt/stop, 2 panic, 3 other end, 4 guest restart)
#   scripts/x86-boot.sh stop         sync, stop XNU cleanly via stop_run, and unload xnu.ko
#
# Configuration (/etc/xnulinux-x86.conf, then environment overrides):
#   KC          (build/macos26-intel/kc-x86_64.bin)    linked x86_64 MH_FILESET kernel collection
#   ROOTFS      (build/macos26-intel/macos26-root.hfs) HFS+ image, APFS image, or raw APFS block device
#   ROOT_UUID / BOOT_UUID / PREBOOT_UUID  (auto via scripts/apfs-probe.py or sibling .conf for APFS ROOTFS)
#   TRUSTCACHE  (build/macos26-intel/macos26-os.tc)    merged static trustcache
#   DATA_DISK   (empty; optional XnuDisk image/block device passed as disk=)
#   CARVE_BASE  (0x120000000)   optional static carve-out address when memmap=${CARVE_MB}M\$${CARVE_BASE} is active
#   CARVE_MB    (2048)          optional static carve-out size (MiB); omit memmap= for paged fki_pmem DRAM
#   RAM_MB      ($CARVE_MB)     virtual guest RAM ceiling handed to XNU (MiB)
#   RAM_INIT_MB (0)             initial backed RAM working set in MiB (0 = auto ~1408 MiB) in paged mode
#   RAM_MIN_MB  (0)             hard balloon shrink floor in MiB (0 = auto ~1024 MiB) in paged mode
#   HOST_RESERVE_MB (512)       minimum Linux MemAvailable floor in MiB respected by guest growth
#   PAGED_MEM   (auto|1|0)      paged discontiguous DRAM mode (auto = on when no memmap= carve-out is active)
#   CPUS        (4)             hosted XNU SMP CPU count (1..32)
#   DISPLAY_MODE (viewer|drm)   viewer = /dev/xnu-fb zero-copy + xnu-viewer.py; drm = fullscreen DRM/KMS direct scanout
#   DRM_CARD    (auto)          DRM KMS card path for DISPLAY_MODE=drm (e.g. /dev/dri/card0)
#   DRM_CONNECTOR (auto)        DRM connector name (e.g. HDMI-A-1, DP-1, eDP-1)
#   DRM_MODE    (auto)          DRM mode override (e.g. 3840x2160@60, 2560x1440@60)
#   FB_WIDTH    (1280|auto)     XnuFramebuffer width (0 disables; auto probes DRM in DISPLAY_MODE=drm)
#   FB_HEIGHT   (800|auto)      XnuFramebuffer height (0 disables; auto probes DRM in DISPLAY_MODE=drm)
#   FB_HZ       (60|auto)       display refresh rate in Hz (auto probes DRM in DISPLAY_MODE=drm)
#   FB_HIDPI    (auto|1|0)      Retina HiDPI mode hint (auto = 1 when width >= 2560 or high-PPI panel)
#   FB_MM_W     (0)             optional physical display width in mm (auto-probed in DISPLAY_MODE=drm)
#   FB_MM_H     (0)             optional physical display height in mm (auto-probed in DISPLAY_MODE=drm)
#   FB_DUMP     (/dev/shm/xnu-x86-fb.raw)  optional legacy raw BGRA dump (only when FB_DUMP_MS > 0)
#   FB_DUMP_MS  (0)             legacy fb_dump interval in ms (0 = disabled; xnu-viewer/fb2png use zero-copy /dev/xnu-fb)
#   CONSOLE_IN  (/var/tmp/xnu-x86-console-in)
#   INPUT_IN    (/var/tmp/xnu-x86-input)
#   KEYSTORE    (/var/tmp/xnu-x86-keystore.bin)
#   NVRAM       (/var/tmp/xnu-x86-nvram.bin)   persistent 64 KiB NVRAM image across reboots
#   MAC_MODEL / MAC_SERIAL / MAC_SYSTEM_ID  (auto = real Intel Mac /sys/class/dmi/id/*, or explicit override)
#   XNU_SMC_MODE (auto|hw|t2|fake) AppleSMC transport: auto = T2 SMC MMIO window when
#                                APP0001 has one, else the 0x300 port window; fake = emulated SMC
#                                (also on a host with no APP0001 device at all)
#   NET         (auto|off)      configure xnu0 + NAT/DHCP via scripts/vm-net-up.sh
#   NET_BRIDGE  (empty)         optional Linux L2 bridge (e.g. br0) instead of NAT+dnsmasq
#   AUDIO       (auto|on|off)   start xnu-audiod host audio bridge (PipeWire/PulseAudio -> ALSA fallback)
#   AUDIO_BACKEND (auto|pulse|alsa)  host audio backend for xnu-audiod
#   ALSA_DEV    (empty)         optional ALSA PCM device override (e.g. plughw:0,0)
#   CLIPBOARD   (auto|off)      start xnu-clipd bidirectional Wayland/X11 clipboard bridge
#   SHARE_DIR   (empty)         Linux host directory to auto-mount in macOS Finder (/Volumes/Linux)
#   SHARE_PORT  (8765)          TCP port for xnu-shared.py WebDAV server
#   SHARE_RO    (0)             set 1 to expose SHARE_DIR read-only
#   DRM_REL_MOUSE (0)           set 1 to start DRM kiosk in relative mouse mode (toggle live: Ctrl+Alt+M)
#   DRM_NATURAL_SCROLL (1)      set 0 to invert 2-finger touchpad scrolling direction
#   GPU         (auto|local-vk|remote|off)  GPU bridge: local-vk runs host xm2v-server + xm2v-relay
#   VK_ICD      (auto)          Vulkan ICD JSON for GPU=local-vk (auto-picks AMD/NVIDIA/Intel/Lavapipe)
#   XM2V_SOCK   (/run/xnu-m2v.sock)  local AF_UNIX socket for local-vk (set 'tcp' to use 127.0.0.1:$XM2V_PORT)
#   XM2V_PORT   (7001)          localhost TCP port for local-vk when XM2V_SOCK=tcp
#   M2V_CACHE_DIR (/var/cache/xnulinux/m2v-cache)  persistent Vulkan shader/pipeline cache directory
#   GPU_MODEL / GPU_VENDOR / GPU_VRAM_MB (auto)    host GPU identity shown in macOS IORegistry / About This Mac
#   GPU_REMOTE  (host:port)     remote xm2v-server address (required when GPU=remote)
#   FSCK_AUTO   (1)             auto-check/repair HFS+ rootfs with fsck.hfsplus before boot
#   MOK_KEY     (/var/lib/dkms/mok.key)  MOK private key for Secure Boot module signing
#   MOK_CERT    (/var/lib/dkms/mok.pub)  MOK public certificate enrolled in UEFI Secure Boot
#   AMFI        (on|off)        on = enforce AppleMobileFileIntegrity + Static TrustCache (default); off = add amfi_get_out_of_my_way=1
#   SIP         (auto|strict|relaxed|<val>)  auto = 0x802 (2050) when Metal GPU (/Library/GPUBundles) or writable root is used, 0x800 (2048) on split APFS with GPU=off
#   BOOT_ARGS   (default serial/multi-user Intel boot args)
#   XNU_ARGS    (extra xnu.ko module parameters)
set -euo pipefail
export PATH="$PATH:/usr/sbin:/sbin"

GRUB_DIR=${GRUB_DIR:-/etc/grub.d}
GRUB_CFG=${GRUB_CFG:-/boot/grub/grub.cfg}
GRUB_ENV=${GRUB_ENV:-/boot/grub/grubenv}
PROC_ROOT=${PROC_ROOT:-/proc}
OS_RELEASE=${OS_RELEASE:-/etc/os-release}
BOOT_DIR=${BOOT_DIR:-/boot}
KVER_OVERRIDE=${KVER:-}

run_root() {
  if [ "$(id -u)" = 0 ] || [ "${NO_SUDO:-0}" = "1" ]; then
    "$@"
  else
    sudo "$@"
  fi
}

detect_cmdline_memmap() {
  [ -r "$PROC_ROOT/cmdline" ] || return 1
  local tok
  for tok in $(cat "$PROC_ROOT/cmdline" 2>/dev/null || true); do
    tok=${tok#\"}; tok=${tok%\"}; tok=${tok#\'}; tok=${tok%\'}
    if [[ "$tok" =~ ^memmap=([0-9]+)[Mm]\$(0x[0-9a-fA-F]+)$ ]]; then
      echo "${BASH_REMATCH[1]} ${BASH_REMATCH[2]}"
      return 0
    fi
  done
  return 1
}

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
if [ -d "$SCRIPT_DIR/../fki-ko" ] || [ -f "$SCRIPT_DIR/../scripts/x86-boot.sh" ]; then
  ROOT=$(cd "$SCRIPT_DIR/.." && pwd)
  IN_REPO=1
else
  ROOT="$SCRIPT_DIR"
  IN_REPO=0
fi
_ENV_CARVE_BASE=${CARVE_BASE:-}
_ENV_CARVE_MB=${CARVE_MB:-}
_ENV_RAM_MB=${RAM_MB:-}
XNU_CONF=${XNU_CONF:-/etc/xnulinux-x86.conf}
[ -f "$XNU_CONF" ] && . "$XNU_CONF"

if [ -z "${LIBEXEC_DIR:-}" ]; then
  if [ -x "$SCRIPT_DIR/xnud" ]; then
    LIBEXEC_DIR="$SCRIPT_DIR"
  elif [ "$IN_REPO" = "1" ]; then
    LIBEXEC_DIR="$ROOT/build/tools"
  elif [ -d /usr/libexec/xnulinux ]; then
    LIBEXEC_DIR="/usr/libexec/xnulinux"
  elif [ -d /usr/local/libexec/xnulinux ]; then
    LIBEXEC_DIR="/usr/local/libexec/xnulinux"
  else
    LIBEXEC_DIR="$ROOT/build/tools"
  fi
fi

MACOS_VERSION=${MACOS_VERSION:-26}
_OS_PREFIX="macos${MACOS_VERSION}"
_INTEL_DIR="$ROOT/build/${_OS_PREFIX}-intel"

if [ -z "${GUEST_DIR:-}" ]; then
  if [ -d "$_INTEL_DIR/XnuCpuMetal.bundle" ]; then
    GUEST_DIR="$_INTEL_DIR"
  elif [ -d "$ROOT/build/macos26-intel/XnuCpuMetal.bundle" ]; then
    GUEST_DIR="$ROOT/build/macos26-intel"
  elif [ -d /usr/share/xnulinux/guest/x86_64/XnuCpuMetal.bundle ]; then
    GUEST_DIR="/usr/share/xnulinux/guest/x86_64"
  elif [ -d /usr/local/share/xnulinux/guest/x86_64/XnuCpuMetal.bundle ]; then
    GUEST_DIR="/usr/local/share/xnulinux/guest/x86_64"
  else
    GUEST_DIR="$_INTEL_DIR"
  fi
fi

if [ -z "${KC:-}" ]; then
  if [ -r "$_INTEL_DIR/kc-x86_64.bin" ]; then
    KC="$_INTEL_DIR/kc-x86_64.bin"
  elif [ -r /lib/firmware/xnu/kc-x86_64.bin ]; then
    KC="/lib/firmware/xnu/kc-x86_64.bin"
  elif [ "$IN_REPO" = "1" ]; then
    KC="$_INTEL_DIR/kc-x86_64.bin"
  else
    KC="/lib/firmware/xnu/kc-x86_64.bin"
  fi
fi

if [ -z "${ROOTFS:-}" ]; then
  if [ -r "$_INTEL_DIR/${_OS_PREFIX}-root.apfs" ]; then
    ROOTFS="$_INTEL_DIR/${_OS_PREFIX}-root.apfs"
  elif [ -r "$_INTEL_DIR/${_OS_PREFIX}-root.hfs" ]; then
    ROOTFS="$_INTEL_DIR/${_OS_PREFIX}-root.hfs"
  elif [ -r "/var/lib/xnulinux/${_OS_PREFIX}-root.apfs" ]; then
    ROOTFS="/var/lib/xnulinux/${_OS_PREFIX}-root.apfs"
  elif [ -r "/var/lib/xnulinux/${_OS_PREFIX}-root.hfs" ]; then
    ROOTFS="/var/lib/xnulinux/${_OS_PREFIX}-root.hfs"
  elif [ "$IN_REPO" = "1" ]; then
    ROOTFS="$_INTEL_DIR/${_OS_PREFIX}-root.apfs"
  else
    ROOTFS="/var/lib/xnulinux/${_OS_PREFIX}-root.apfs"
  fi
fi
ROOT_UUID=${ROOT_UUID:-}
BOOT_UUID=${BOOT_UUID:-}
PREBOOT_UUID=${PREBOOT_UUID:-}
DATA_UUID=${DATA_UUID:-}
VOLUME_GROUP_UUID=${VOLUME_GROUP_UUID:-}
APFS_LAYOUT=${APFS_LAYOUT:-}
if [ -z "${TRUSTCACHE:-}" ]; then
  if [ -r "$_INTEL_DIR/${_OS_PREFIX}-os.tc" ]; then
    TRUSTCACHE="$_INTEL_DIR/${_OS_PREFIX}-os.tc"
  elif [ -r "/lib/firmware/xnu/${_OS_PREFIX}-os.tc" ]; then
    TRUSTCACHE="/lib/firmware/xnu/${_OS_PREFIX}-os.tc"
  elif [ "$IN_REPO" = "1" ]; then
    TRUSTCACHE="$_INTEL_DIR/${_OS_PREFIX}-os.tc"
  else
    TRUSTCACHE="/lib/firmware/xnu/${_OS_PREFIX}-os.tc"
  fi
fi
DATA_DISK=${DATA_DISK:-}
if [ -z "$_ENV_CARVE_BASE" ] && [ -z "$_ENV_CARVE_MB" ]; then
  if _cmd_mm=$(detect_cmdline_memmap 2>/dev/null); then
    read -r CARVE_MB CARVE_BASE <<< "$_cmd_mm"
  fi
fi
CARVE_BASE=${CARVE_BASE:-0x120000000}
CARVE_MB=${CARVE_MB:-2048}
RAM_MB=${RAM_MB:-$CARVE_MB}
RAM_INIT_MB=${RAM_INIT_MB:-0}
RAM_MIN_MB=${RAM_MIN_MB:-0}
HOST_RESERVE_MB=${HOST_RESERVE_MB:-512}
PAGED_MEM=${PAGED_MEM:-auto}
CPUS=${CPUS:-4}
DISPLAY_MODE=${DISPLAY_MODE:-viewer}
DRM_CARD=${DRM_CARD:-}
DRM_CONNECTOR=${DRM_CONNECTOR:-}
DRM_MODE=${DRM_MODE:-}
_USER_FB_WIDTH=${FB_WIDTH:-}
_USER_FB_HEIGHT=${FB_HEIGHT:-}
_USER_FB_HZ=${FB_HZ:-}
_USER_FB_DUMP_MS=${FB_DUMP_MS:-}
FB_WIDTH=${FB_WIDTH:-$([ "$DISPLAY_MODE" = "drm" ] && echo auto || echo 1280)}
FB_HEIGHT=${FB_HEIGHT:-$([ "$DISPLAY_MODE" = "drm" ] && echo auto || echo 800)}
FB_HZ=${FB_HZ:-$([ "$DISPLAY_MODE" = "drm" ] && echo auto || echo 60)}
FB_HIDPI=${FB_HIDPI:-auto}
FB_MM_W=${FB_MM_W:-0}
FB_MM_H=${FB_MM_H:-0}
FB_DUMP=${FB_DUMP:-/dev/shm/xnu-x86-fb.raw}
FB_DUMP_MS=${FB_DUMP_MS:-0}
if [ -z "${XNUD_BIN:-}" ]; then
  if [ -x "$ROOT/tools/xnud/xnud" ]; then
    XNUD_BIN="$ROOT/tools/xnud/xnud"
  else
    XNUD_BIN="$LIBEXEC_DIR/xnud"
  fi
fi
XNUD_CTL_SOCK=${XNUD_CTL_SOCK:-/run/xnu-x86-xnud.sock}
XNUD_DMABUF_SOCK=${XNUD_DMABUF_SOCK:-/run/xnu-x86-dmabuf.sock}
XNUD_SHM_SOCK=${XNUD_SHM_SOCK:-/run/xnu-x86-xm2v-shm.sock}
XNUD_READY_FILE=${XNUD_READY_FILE:-/run/xnu-x86-xnud.ready}
DRM_KIOSK_BIN=${DRM_KIOSK_BIN:-$LIBEXEC_DIR/xnu-drm-kiosk}
AUDIOD_BIN=${AUDIOD_BIN:-$LIBEXEC_DIR/xnu-audiod}
CLIPD_BIN=${CLIPD_BIN:-$LIBEXEC_DIR/xnu-clipd}
EXTDISK_BIN=${EXTDISK_BIN:-$LIBEXEC_DIR/xnu-extdisk}
if [ -z "${XM2V_SERVER_BIN:-}" ]; then
  if [ -x "$ROOT/gpu/xnu-m2v-remote/xm2v-server" ]; then
    XM2V_SERVER_BIN="$ROOT/gpu/xnu-m2v-remote/xm2v-server"
  else
    XM2V_SERVER_BIN="$LIBEXEC_DIR/xm2v-server"
  fi
fi
if [ -z "${XM2V_RELAY_BIN:-}" ]; then
  if [ -x "$ROOT/gpu/xnu-m2v-remote/xm2v-relay" ]; then
    XM2V_RELAY_BIN="$ROOT/gpu/xnu-m2v-remote/xm2v-relay"
  else
    XM2V_RELAY_BIN="$LIBEXEC_DIR/xm2v-relay"
  fi
fi

find_helper() {
  local name="$1" d
  for d in "$ROOT/scripts" "$ROOT/tools/hosted" "$SCRIPT_DIR" "$LIBEXEC_DIR" /usr/libexec/xnulinux; do
    if [ -e "$d/$name" ]; then
      echo "$d/$name"
      return 0
    fi
  done
  return 1
}

APFS_PROBE_PY=$(find_helper apfs-probe.py || true)
NET_UP_SH=$(find_helper vm-net-up.sh || true)
X86_HFS_SH=$(find_helper x86-hfs.sh || true)
TRUSTCACHE_PY=$(find_helper x86-trustcache.py || true)
SHARED_PY=$(find_helper xnu-shared.py || true)
VIEWER_PY=$(find_helper xnu-viewer.py || true)
INPUT_PY=$(find_helper xnu-input.py || true)
FB2PNG_PY=$(find_helper fb2png.py || true)
_USER_CONSOLE_IN=${CONSOLE_IN:-}
_USER_INPUT_IN=${INPUT_IN:-}
CONSOLE_IN=${CONSOLE_IN:-/var/tmp/xnu-x86-console-in}
INPUT_IN=${INPUT_IN:-/var/tmp/xnu-x86-input}
KEYSTORE=${KEYSTORE:-/var/tmp/xnu-x86-keystore.bin}
NVRAM=${NVRAM:-/var/tmp/xnu-x86-nvram.bin}
MAC_MODEL=${MAC_MODEL:-auto}
MAC_SERIAL=${MAC_SERIAL:-auto}
MAC_SYSTEM_ID=${MAC_SYSTEM_ID:-auto}
NET=${NET:-auto}
NET_BRIDGE=${NET_BRIDGE:-}
AUDIO=${AUDIO:-auto}
AUDIO_BACKEND=${AUDIO_BACKEND:-auto}
ALSA_DEV=${ALSA_DEV:-}
CLIPBOARD=${CLIPBOARD:-auto}
SHARE_DIR=${SHARE_DIR:-}
SHARE_PORT=${SHARE_PORT:-8765}
SHARE_BIND=${SHARE_BIND:-auto}
SHARE_RO=${SHARE_RO:-0}
DRM_REL_MOUSE=${DRM_REL_MOUSE:-0}
DRM_NATURAL_SCROLL=${DRM_NATURAL_SCROLL:-1}
GPU=${GPU:-auto}
VK_ICD=${VK_ICD:-}
XM2V_SOCK=${XM2V_SOCK:-/run/xnu-m2v.sock}
XM2V_PORT=${XM2V_PORT:-7001}
M2V_CACHE_DIR=${M2V_CACHE_DIR:-/var/cache/xnulinux/m2v-cache}
GPU_MODEL=${GPU_MODEL:-auto}
GPU_VENDOR=${GPU_VENDOR:-auto}
GPU_VRAM_MB=${GPU_VRAM_MB:-auto}
GPU_REMOTE=${GPU_REMOTE:-}
FSCK_AUTO=${FSCK_AUTO:-1}
MOK_KEY=${MOK_KEY:-/var/lib/dkms/mok.key}
MOK_CERT=${MOK_CERT:-/var/lib/dkms/mok.pub}
SIGN_MODULES=${SIGN_MODULES:-auto}
AMFI=${AMFI:-on}
SIP=${SIP:-auto}
_USER_BOOT_ARGS=${BOOT_ARGS:-}
XNU_ARGS=${XNU_ARGS:-}

# Resolve relative paths against caller's working directory before cd $ROOT
for v in KC ROOTFS TRUSTCACHE DATA_DISK SHARE_DIR; do
  val=${!v:-}
  if [ -n "$val" ] && [[ "$val" != /* ]]; then
    printf -v "$v" %s "$PWD/$val"
  fi
done
# Auto-load sibling .conf (ROOT_UUID/BOOT_UUID/PREBOOT_UUID/DATA_UUID) or auto-probe APFS container UUIDs
if [ -z "$ROOT_UUID" ]; then
  if [ -f "${ROOTFS}.conf" ]; then
    . "${ROOTFS}.conf"
  elif [[ "$ROOTFS" != *.hfs ]] && [ -f "${ROOTFS%.*}.conf" ]; then
    . "${ROOTFS%.*}.conf"
  fi
fi
if [ -z "$ROOT_UUID" ] && [ -r "$ROOTFS" ] && [ -n "$APFS_PROBE_PY" ] && [ -f "$APFS_PROBE_PY" ]; then
  if _apfs_out=$(python3 "$APFS_PROBE_PY" "$ROOTFS" 2>/dev/null); then
    eval "$_apfs_out"
  fi
fi
if [ -z "$APFS_LAYOUT" ] && [ -n "$ROOT_UUID" ]; then
  if [ -n "$DATA_UUID" ] && [ -n "$VOLUME_GROUP_UUID" ]; then
    APFS_LAYOUT="split"
  else
    APFS_LAYOUT="single"
  fi
fi

resolve_sip_value() {
  case "$SIP" in
    auto)
      # Apple's Metal.framework only trusts /Library/GPUBundles/XnuCpuMetal.bundle
      # when CSR_ALLOW_UNRESTRICTED_FS (0x2) is set (lp-sip0=2050 = 0x802).
      if [ "$GPU" != "off" ]; then
        echo 2050
      elif [ "$APFS_LAYOUT" = "split" ]; then
        echo 2048
      else
        echo 2050
      fi
      ;;
    strict)  echo 2048 ;;
    relaxed) echo 2050 ;;
    0x*|0X*) printf '%d\n' "$((SIP))" ;;
    *[!0-9]*|"")
      echo "x86-boot: unsupported SIP=$SIP (use auto, strict, relaxed, or integer/hex)" >&2
      return 1
      ;;
    *) echo "$SIP" ;;
  esac
}

if [ -z "$_USER_BOOT_ARGS" ]; then
  _SIP_VAL=$(resolve_sip_value)
  _AMFI_FLAG=""
  case "$AMFI" in
    on|strict|1) _AMFI_FLAG="" ;;
    off|relaxed|0)
      _AMFI_FLAG="amfi_get_out_of_my_way=1"
      # macOS 26 AMFI ignores amfi_get_out_of_my_way unless CSR_ALLOW_KERNEL_DEBUGGER (0x8) is set.
      [ "$SIP" = "auto" ] && _SIP_VAL=$((_SIP_VAL | 8))
      ;;
    *)
      echo "x86-boot: unsupported AMFI=$AMFI (use on or off)" >&2
      exit 1
      ;;
  esac
  if [ -n "$ROOT_UUID" ]; then
    BOOT_ARGS="debug=0x14e serial=3 -v cpus=$CPUS ${_AMFI_FLAG:+$_AMFI_FLAG }lp-sip0=$_SIP_VAL bt-transport-override=10"
  else
    BOOT_ARGS="debug=0x14e serial=3 -v cpus=$CPUS rd=md0 ${_AMFI_FLAG:+$_AMFI_FLAG }lp-sip0=$_SIP_VAL bt-transport-override=10"
  fi
fi
_CALLER_PWD="$PWD"
cd "$ROOT"

irqs_back() {
  local f v
  [ -s /run/xnu-x86-irq-affinity ] || return 0
  while read -r f v; do
    [ -n "$v" ] && [ -e "$f" ] && echo "$v" | sudo tee "$f" >/dev/null 2>&1 || true
  done < /run/xnu-x86-irq-affinity
  sudo rm -f /run/xnu-x86-irq-affinity
}

cpuidle_back() {
  local f
  for f in /sys/devices/system/cpu/cpu*/cpuidle/state[1-9]*/disable; do
    [ -e "$f" ] && echo 0 | sudo tee "$f" >/dev/null 2>&1 || true
  done
}

nmi_watchdog_off() {
  local f=/proc/sys/kernel/nmi_watchdog cur
  [ -r "$f" ] || return 0
  cur=$(cat "$f" 2>/dev/null || echo 0)
  if [ "$cur" = "1" ]; then
    echo "$cur" | sudo tee /run/xnu-x86-nmi-watchdog >/dev/null 2>&1 || true
    echo 0 | sudo tee "$f" >/dev/null 2>&1 || true
  fi
}

nmi_watchdog_back() {
  local f=/proc/sys/kernel/nmi_watchdog prev
  [ -s /run/xnu-x86-nmi-watchdog ] || return 0
  prev=$(cat /run/xnu-x86-nmi-watchdog 2>/dev/null || true)
  [ -n "$prev" ] && [ -w "$f" ] && echo "$prev" | sudo tee "$f" >/dev/null 2>&1 || true
  sudo rm -f /run/xnu-x86-nmi-watchdog
}

host_has_5lvl() {
  [ -r /proc/cpuinfo ] && grep -m1 "address sizes" /proc/cpuinfo 2>/dev/null | grep -q "57 bits virtual"
}

host_has_memmap() {
  local cmdline
  cmdline=$(cat "$PROC_ROOT/cmdline" 2>/dev/null || true)
  grep -qiE "(^|[[:space:]'\"])memmap=${CARVE_MB}M\\\$(${CARVE_BASE})([[:space:]'\"]|$)" <<< "$cmdline"
}

gpu_stop() {
  sudo systemctl stop xnud xnu-drm-kiosk xnu-audiod xnu-clipd xnu-shared xnudrmd xnudrm-server 2>/dev/null || true
  sudo rm -f "$XNUD_READY_FILE" "$XNUD_CTL_SOCK" "$XNUD_DMABUF_SOCK" "$XNUD_SHM_SOCK" /run/xnu-x86-xm2v-server.log 2>/dev/null || true
  if [ -n "${XM2V_SOCK:-}" ] && [ "$XM2V_SOCK" != "tcp" ]; then
    sudo rm -f "$XM2V_SOCK" 2>/dev/null || true
  fi
}

start_share_unit() {
  local dir="$1" ro="${2:-0}" bind="$SHARE_BIND"
  [ -d "$dir" ] || { echo "x86-boot: SHARE_DIR not found: $dir" >&2; return 1; }
  [ -n "$SHARED_PY" ] && [ -f "$SHARED_PY" ] || { echo "x86-boot: missing xnu-shared.py" >&2; return 1; }
  if [ "$bind" = "auto" ]; then
    local iface="${NET_BRIDGE:-xnu0}"
    bind=$(ip -4 -o addr show dev "$iface" 2>/dev/null | awk '{print $4}' | cut -d/ -f1 | head -n1 || true)
    [ -n "$bind" ] || bind="10.77.0.1"
  fi
  sudo systemctl stop xnu-shared 2>/dev/null || true
  sudo systemctl reset-failed xnu-shared 2>/dev/null || true
  local args=(--root "$dir" --bind "$bind" --port "$SHARE_PORT")
  [ "$ro" = "1" ] && args+=(--ro)
  sudo systemd-run -q --unit xnu-shared --collect ${HOSTCPUS:+-p CPUAffinity="$HOSTCPUS"} \
    python3 "$SHARED_PY" "${args[@]}"
  echo "share: exposing $dir -> http://$bind:$SHARE_PORT/ (Finder /Volumes/Linux, ro=$ro, unit: xnu-shared)"
}

build_clipd() {
  local src="$ROOT/tools/hosted/xnu-clipd.c"
  if [ -x "$CLIPD_BIN" ] && [ ! -f "$src" ]; then
    return 0
  fi
  [ -f "$src" ] || { [ -x "$CLIPD_BIN" ] && return 0; echo "x86-boot: missing $CLIPD_BIN" >&2; return 1; }
  mkdir -p "$(dirname "$CLIPD_BIN")"
  if [ ! -x "$CLIPD_BIN" ] || [ "$src" -nt "$CLIPD_BIN" ] || [ "$ROOT/tools/hosted/xnu_clip_shm.h" -nt "$CLIPD_BIN" ]; then
    cc -O2 -Wall -Wextra -Werror -I"$ROOT/tools/hosted" "$src" -o "$CLIPD_BIN"
  fi
}

build_extdisk() {
  local src="$ROOT/tools/hosted/xnu-extdisk.c"
  if [ -x "$EXTDISK_BIN" ] && [ ! -f "$src" ]; then
    return 0
  fi
  [ -f "$src" ] || { [ -x "$EXTDISK_BIN" ] && return 0; echo "x86-boot: missing $EXTDISK_BIN" >&2; return 1; }
  mkdir -p "$(dirname "$EXTDISK_BIN")"
  if [ ! -x "$EXTDISK_BIN" ] || [ "$src" -nt "$EXTDISK_BIN" ]; then
    cc -O2 -Wall -Wextra -Werror "$src" -o "$EXTDISK_BIN"
  fi
}

resolve_mac_identity() {
  local vendor=""
  [ -r /sys/class/dmi/id/sys_vendor ] && vendor=$(tr -d '\r\n' < /sys/class/dmi/id/sys_vendor 2>/dev/null || true)
  if [ "$MAC_MODEL" = "auto" ]; then
    if [[ "$vendor" == Apple* ]] && [ -r /sys/class/dmi/id/product_name ]; then
      MAC_MODEL=$(tr -d '\r\n' < /sys/class/dmi/id/product_name 2>/dev/null || true)
    else
      MAC_MODEL="iMac20,1"
    fi
    [ -n "$MAC_MODEL" ] || MAC_MODEL="iMac20,1"
  fi
  if [ "$MAC_SERIAL" = "auto" ]; then
    if [[ "$vendor" == Apple* ]]; then
      MAC_SERIAL=$(sudo cat /sys/class/dmi/id/product_serial 2>/dev/null | tr -d '\r\n' || true)
    else
      MAC_SERIAL=""
    fi
    [ -n "$MAC_SERIAL" ] || MAC_SERIAL="XNULINUX0001"
  fi
  if [ "$MAC_SYSTEM_ID" = "auto" ]; then
    MAC_SYSTEM_ID=$(sudo cat /sys/class/dmi/id/product_uuid 2>/dev/null | tr -d '\r\n' || true)
  fi
}

build_audiod() {
  local src="$ROOT/tools/hosted/xnu-audiod.c"
  if [ -x "$AUDIOD_BIN" ] && [ ! -f "$src" ]; then
    return 0
  fi
  [ -f "$src" ] || { [ -x "$AUDIOD_BIN" ] && return 0; echo "x86-boot: missing $AUDIOD_BIN" >&2; return 1; }
  mkdir -p "$(dirname "$AUDIOD_BIN")"
  if [ ! -x "$AUDIOD_BIN" ] || [ "$src" -nt "$AUDIOD_BIN" ] || [ "$ROOT/tools/hosted/xnu_audio_shm.h" -nt "$AUDIOD_BIN" ]; then
    local cflags libs
    cflags=$(pkg-config --cflags libpulse-simple alsa 2>/dev/null || true)
    libs=$(pkg-config --libs libpulse-simple alsa 2>/dev/null || echo "-lpulse-simple -lpulse -lasound -pthread")
    cc -O2 -Wall -Wextra -Werror -I"$ROOT/tools/hosted" $cflags "$src" $libs -pthread -o "$AUDIOD_BIN"
  fi
}

build_drm_kiosk() {
  local src="$ROOT/tools/hosted/xnu-drm-kiosk.c"
  if [ -x "$DRM_KIOSK_BIN" ] && [ ! -f "$src" ]; then
    return 0
  fi
  [ -f "$src" ] || { [ -x "$DRM_KIOSK_BIN" ] && return 0; echo "x86-boot: missing $DRM_KIOSK_BIN" >&2; return 1; }
  mkdir -p "$(dirname "$DRM_KIOSK_BIN")"
  if [ ! -x "$DRM_KIOSK_BIN" ] || [ "$src" -nt "$DRM_KIOSK_BIN" ]; then
    local cflags libs
    cflags=$(pkg-config --cflags libdrm 2>/dev/null || echo "-I/usr/include/libdrm")
    libs=$(pkg-config --libs libdrm 2>/dev/null || echo "-ldrm")
    cc -O2 -Wall -Wextra -Werror $cflags "$src" $libs -o "$DRM_KIOSK_BIN"
  fi
}

build_xnud() {
  if [ -x "$XNUD_BIN" ] && [ ! -f "$ROOT/tools/xnud/xnud_main.c" ]; then
    return 0
  fi
  if [ ! -f "$ROOT/tools/xnud/Makefile" ]; then
    [ -x "$XNUD_BIN" ] && return 0
    return 1
  fi
  mkdir -p "$(dirname "$XNUD_BIN")"
  make -s -C "$ROOT/tools/xnud" xnud >/dev/null || return 1
  XNUD_BIN="$ROOT/tools/xnud/xnud"
  [ -x "$XNUD_BIN" ]
}

resolve_xm2v_lib_dir() {
  local d srv_dir=""
  [ -n "${XM2V_SERVER_BIN:-}" ] && srv_dir=$(dirname "$XM2V_SERVER_BIN")
  for d in "$srv_dir" "$LIBEXEC_DIR" "$ROOT/gpu/xnu-cpu-metal/src/xnu-m2v-bridge/target/release" "$ROOT/gpu/xnu-m2v-remote"; do
    [ -n "$d" ] && [ -r "$d/libxnu_m2v.so" ] && { echo "$d"; return 0; }
  done
  return 1
}

resolve_display_geometry() {
  local want_probe=0
  if [ "$DISPLAY_MODE" = "drm" ] || [ "$FB_WIDTH" = "auto" ] || [ "$FB_HEIGHT" = "auto" ] || [ "$FB_HZ" = "auto" ]; then
    want_probe=1
  fi
  if [ "$want_probe" = 1 ]; then
    local probe_out args=()
    [ -n "$DRM_CARD" ] && args+=(--card "$DRM_CARD")
    [ -n "$DRM_CONNECTOR" ] && args+=(--connector "$DRM_CONNECTOR")
    [ -n "$DRM_MODE" ] && args+=(--mode "$DRM_MODE")
    if build_xnud 2>/dev/null; then
      probe_out=$("$XNUD_BIN" --probe "${args[@]}") || {
        echo "x86-boot: failed to probe DRM display (connect a monitor or set DISPLAY_MODE=viewer)" >&2
        exit 1
      }
    else
      build_drm_kiosk
      if ! probe_out=$("$DRM_KIOSK_BIN" --probe "${args[@]}"); then
        echo "x86-boot: failed to probe DRM display (connect a monitor or set DISPLAY_MODE=viewer)" >&2
        exit 1
      fi
    fi
    local DRM_WIDTH=0 DRM_HEIGHT=0 DRM_HZ=60 DRM_MM_WIDTH=0 DRM_MM_HEIGHT=0 DRM_HIDPI=0
    eval "$probe_out"
    [ "$FB_WIDTH" = "auto" ] && FB_WIDTH="$DRM_WIDTH"
    [ "$FB_HEIGHT" = "auto" ] && FB_HEIGHT="$DRM_HEIGHT"
    [ "$FB_HZ" = "auto" ] && FB_HZ="$DRM_HZ"
    [ "$FB_MM_W" = "0" ] && FB_MM_W="$DRM_MM_WIDTH"
    [ "$FB_MM_H" = "0" ] && FB_MM_H="$DRM_MM_HEIGHT"
    if [ "$FB_HIDPI" = "auto" ]; then
      FB_HIDPI="$DRM_HIDPI"
    fi
    echo "drm: probed $DRM_CARD $DRM_CONNECTOR (${DRM_WIDTH}x${DRM_HEIGHT}@${DRM_HZ}Hz, ${DRM_MM_WIDTH}x${DRM_MM_HEIGHT}mm, hidpi=$FB_HIDPI)"
  else
    if [ "$FB_HIDPI" = "auto" ]; then
      if [ "$FB_WIDTH" -ge 2560 ]; then
        FB_HIDPI=1
      else
        FB_HIDPI=0
      fi
    fi
  fi
}

vk_icd_for_vendor() {
  local f
  case "$1" in
    0x1002)
      for f in /usr/share/vulkan/icd.d/radeon_icd.json /usr/share/vulkan/icd.d/radeon_icd.x86_64.json; do
        [ -r "$f" ] && { echo "$f"; return 0; }
      done
      ;;
    0x10de)
      for f in /usr/share/vulkan/icd.d/nvidia_icd.json /etc/vulkan/icd.d/nvidia_icd.json \
               /usr/share/vulkan/icd.d/nouveau_icd.json /usr/share/vulkan/icd.d/nouveau_icd.x86_64.json; do
        [ -r "$f" ] && { echo "$f"; return 0; }
      done
      ;;
    0x8086)
      for f in /usr/share/vulkan/icd.d/intel_icd.json /usr/share/vulkan/icd.d/intel_icd.x86_64.json; do
        [ -r "$f" ] && { echo "$f"; return 0; }
      done
      ;;
  esac
  return 1
}

pick_vk_icd() {
  if [ -n "${VK_ICD:-}" ]; then
    [ -r "$VK_ICD" ] && { echo "$VK_ICD"; return 0; }
    return 1
  fi
  local pref_vendor="" card_base="" s
  if [ -n "${DRM_CARD:-}" ]; then
    card_base=$(basename "$DRM_CARD")
    [ -r "/sys/class/drm/$card_base/device/vendor" ] && \
      pref_vendor=$(tr -d '\r\n' < "/sys/class/drm/$card_base/device/vendor" 2>/dev/null || true)
  else
    for s in /sys/class/drm/card*-*/status; do
      [ -r "$s" ] || continue
      [ "$(tr -d '\r\n' < "$s" 2>/dev/null || true)" = "connected" ] || continue
      card_base=$(basename "${s%/status}")
      card_base=${card_base%%-*}
      if [ -r "/sys/class/drm/$card_base/device/vendor" ]; then
        pref_vendor=$(tr -d '\r\n' < "/sys/class/drm/$card_base/device/vendor" 2>/dev/null || true)
        [ -n "$pref_vendor" ] && break
      fi
    done
  fi
  if [ -n "$pref_vendor" ]; then
    vk_icd_for_vendor "$pref_vendor" && return 0
  fi

  local d v has_amd=0 has_nv=0 has_intel=0
  for d in /sys/class/drm/renderD*; do
    [ -r "$d/device/vendor" ] || continue
    v=$(cat "$d/device/vendor" 2>/dev/null || true)
    case "$v" in
      0x1002) has_amd=1 ;;
      0x10de) has_nv=1 ;;
      0x8086) has_intel=1 ;;
    esac
  done
  if [ "$has_amd" = 1 ] && vk_icd_for_vendor 0x1002; then
    return 0
  fi
  if [ "$has_nv" = 1 ] && vk_icd_for_vendor 0x10de; then
    return 0
  fi
  if [ "$has_intel" = 1 ] && vk_icd_for_vendor 0x8086; then
    return 0
  fi
  if [ -r /usr/share/vulkan/icd.d/lvp_icd.json ]; then
    echo /usr/share/vulkan/icd.d/lvp_icd.json; return 0
  fi
  return 1
}

resolve_gpu_mode() {
  if [ "$GPU" = "auto" ]; then
    if [ -n "$GPU_REMOTE" ]; then
      echo "remote"
    elif [ -x "$XM2V_SERVER_BIN" ] && pick_vk_icd >/dev/null 2>&1; then
      echo "local-vk"
    else
      echo "off"
    fi
  else
    echo "$GPU"
  fi
}

find_installed_ko() {
  local name="$1" kver p
  kver=$(uname -r)
  for p in \
    "/lib/modules/$kver/extra/xnulinux/$name.ko" \
    "/lib/modules/$kver/extra/xnulinux/$name.ko.xz" \
    "/lib/modules/$kver/extra/xnulinux/$name.ko.zst" \
    "/lib/modules/$kver/extra/xnulinux/$name.ko.gz" \
    "/lib/modules/$kver/updates/dkms/$name.ko" \
    "/lib/modules/$kver/updates/dkms/$name.ko.xz" \
    "/lib/modules/$kver/updates/dkms/$name.ko.zst" \
    "/lib/modules/$kver/updates/dkms/$name.ko.gz"; do
    if [ -r "$p" ]; then
      echo "$p"
      return 0
    fi
  done
  p=$(modinfo -n "$name" 2>/dev/null || true)
  if [ -n "$p" ] && [ -r "$p" ]; then
    echo "$p"
    return 0
  fi
  return 1
}

resolve_gpu_identity() {
  local icd_path="${1:-}" want_vendor=""
  case "$(basename "${icd_path:-}")" in
    radeon_icd*.json) want_vendor="0x1002" ;;
    nvidia_icd*.json|nouveau_icd*.json) want_vendor="0x10de" ;;
    intel*_icd*.json) want_vendor="0x8086" ;;
    lvp_icd*.json) want_vendor="lvp" ;;
  esac
  if [ "$want_vendor" = "lvp" ]; then
    [ "$GPU_MODEL" = "auto" ] && GPU_MODEL="XnuCpuMetal (lavapipe)"
    [ "$GPU_VENDOR" = "auto" ] && GPU_VENDOR="0"
    [ "$GPU_VRAM_MB" = "auto" ] && GPU_VRAM_MB="0"
    return 0
  fi
  local info
  info=$(python3 -c '
import glob, os, re, subprocess, sys

want = sys.argv[1]
best = None
for dev in sorted(glob.glob("/sys/class/drm/renderD*/device")):
    try:
        v = open(os.path.join(dev, "vendor")).read().strip().lower()
    except OSError:
        continue
    if want and v != want:
        continue
    real = os.path.realpath(dev)
    bdf = os.path.basename(real)
    vram_mb = 0
    vp = os.path.join(dev, "mem_info_vram_total")
    if os.path.exists(vp):
        try:
            vram_mb = int(open(vp).read().strip()) // (1024 * 1024)
        except (OSError, ValueError):
            pass
    # Prefer discrete GPU (AMD/NVIDIA) over integrated when want is empty
    prio = 0 if v in ("0x1002", "0x10de") else 1
    if best is None or prio < best[0]:
        best = (prio, v, bdf, vram_mb)

if not best:
    sys.exit(0)
_, vendor_hex, bdf, vram_mb = best
vendor_int = int(vendor_hex, 16)
model = ""
try:
    out = subprocess.check_output(["lspci", "-s", bdf], text=True, stderr=subprocess.DEVNULL).strip()
    # Format: "02:00.0 VGA compatible controller: Advanced Micro Devices, Inc. [AMD/ATI] Polaris 20 XL [Radeon RX 580 2048SP] (rev ef)"
    desc = out.split(": ", 1)[1] if ": " in out else out
    desc = re.sub(r"\s*\(rev [^)]+\)\s*$", "", desc).strip()
    brackets = re.findall(r"\[([^\]]+)\]", desc)
    if vendor_int == 0x1002:
        cand = [b for b in brackets if "AMD/ATI" not in b]
        model = ("AMD " + cand[-1]) if cand else ("AMD " + desc)
    elif vendor_int == 0x10de:
        model = ("NVIDIA " + brackets[-1]) if brackets else ("NVIDIA " + desc)
    elif vendor_int == 0x8086:
        model = ("Intel " + brackets[-1]) if brackets else ("Intel " + desc)
    else:
        model = desc
    # Clean duplicate prefix and cap to 60 chars
    for pfx in ("AMD AMD ", "NVIDIA NVIDIA ", "Intel Intel "):
        if model.startswith(pfx):
            model = model[len(pfx)//2:]
    model = model[:60].strip()
except Exception:
    pass
print(f"{vendor_int}\t{vram_mb}\t{model}")
' "$want_vendor" 2>/dev/null || true)
  local det_vendor="" det_vram="" det_model=""
  if [ -n "$info" ]; then
    IFS=$'\t' read -r det_vendor det_vram det_model <<< "$info"
  fi
  if [ "$GPU_MODEL" = "auto" ]; then
    GPU_MODEL="${det_model:-}"
  fi
  if [ "$GPU_VENDOR" = "auto" ]; then
    GPU_VENDOR="${det_vendor:-0}"
  fi
  if [ "$GPU_VRAM_MB" = "auto" ]; then
    GPU_VRAM_MB="${det_vram:-0}"
  fi
}

secure_boot_enabled() {
  local f=/sys/firmware/efi/efivars/SecureBoot-8be4df61-93ca-11d2-aa0d-00e098032b8c
  [ -r "$f" ] && [ "$(od -An -j4 -N1 -t u1 "$f" 2>/dev/null | tr -d ' \n')" = "1" ]
}

sign_mod() {
  local ko="$1"
  local sf="$KDIR/scripts/sign-file"
  [ -x "$sf" ] || { echo "x86-boot: Secure Boot enabled but missing $sf" >&2; exit 1; }
  sudo test -r "$MOK_KEY" || { echo "x86-boot: Secure Boot enabled but missing MOK key $MOK_KEY (set MOK_KEY/MOK_CERT)" >&2; exit 1; }
  [ -r "$MOK_CERT" ] || { echo "x86-boot: Secure Boot enabled but missing MOK cert $MOK_CERT" >&2; exit 1; }
  sudo "$sf" sha256 "$MOK_KEY" "$MOK_CERT" "$ko"
}

pick_carve_base() {
  local want_mb="$1" want_base="${2:-}" cmdline=""
  [ -r "$PROC_ROOT/cmdline" ] && cmdline=$(cat "$PROC_ROOT/cmdline" 2>/dev/null || true)
  run_root cat "$PROC_ROOT/iomem" | python3 -c "
import re, sys

want_mb = int(sys.argv[1])
want_len = want_mb << 20
want_base_s = sys.argv[2]
cmdline = sys.argv[3]

active_carve = None
for tok in cmdline.split():
    tok = tok.strip('\"\x27')
    m = re.match(r'^memmap=(\d+)[Mm]\\\$(0x[0-9a-fA-F]+)\$', tok)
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
    m = re.match(r'^([0-9a-fA-F]+)-([0-9a-fA-F]+)\s*:\s*(.+?)\s*$', line)
    if not m:
        continue
    lo = int(m.group(1), 16)
    hi = int(m.group(2), 16) + 1
    name = m.group(3)
    if name == 'System RAM':
        ram_raw.append((lo, hi))
    elif active_carve and name == 'Reserved' and active_carve[0] <= lo and hi <= active_carve[1]:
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
        sys.exit(f'CARVE_BASE {hex(b)} is not 2 MiB aligned')
    in_ram = any(lo <= b and e <= hi for lo, hi in ram)
    if not in_ram:
        sys.exit(f'CARVE_BASE [{hex(b)}, {hex(e)}) is not fully inside a System RAM region in /proc/iomem')
    ov = overlaps_other(b, e)
    if ov:
        sys.exit(f'CARVE_BASE [{hex(b)}, {hex(e)}) overlaps {ov}')
    print(hex(b))
    sys.exit(0)

# Prefer the largest contiguous System RAM region at or above 4 GiB, 1 GiB aligned with safety margins.
cands = sorted([r for r in ram if r[1] > (4 << 30)], key=lambda r: r[1] - r[0], reverse=True)
for lo, hi in cands:
    s_min = max(lo + (512 << 20), 4 << 30)
    e_max = hi - (256 << 20)
    for align in (1 << 30, 2 << 20):
        b = (s_min + align - 1) & ~(align - 1)
        if b + want_len <= e_max and not overlaps_other(b, b + want_len):
            print(hex(b))
            sys.exit(0)
sys.exit(f'No suitable {want_mb} MiB contiguous System RAM range >= 4 GiB found in /proc/iomem')
" "$want_mb" "$want_base" "$cmdline"
}

install_grub() {
  local kver root_uuid base mb grub_file="$GRUB_DIR/42_xnulinux" conf_file="$XNU_CONF"
  local distro_name="Linux" distro_class="gnu-linux" preserved_lines=""
  [ "$(uname -m)" = "x86_64" ] || { echo "x86-boot: install-grub requires x86_64 Linux" >&2; exit 1; }
  [ -d "$GRUB_DIR" ] && command -v update-grub >/dev/null || { echo "x86-boot: GRUB2 (update-grub) not found" >&2; exit 1; }
  kver=${KVER_OVERRIDE:-$(uname -r)}
  if [ -z "${NO_SUDO:-}" ]; then
    [ -r "$BOOT_DIR/vmlinuz-$kver" ] && [ -r "$BOOT_DIR/initrd.img-$kver" ] || {
      echo "x86-boot: missing $BOOT_DIR/vmlinuz-$kver or $BOOT_DIR/initrd.img-$kver" >&2
      exit 1
    }
  fi
  root_uuid=$(findmnt -no UUID /)
  [ -n "$root_uuid" ] || { echo "x86-boot: could not determine root filesystem UUID" >&2; exit 1; }

  if [ -r "$OS_RELEASE" ]; then
    local _os_name="" _os_id=""
    _os_name=$(sed -n 's/^NAME="\?\([^"]*\)"\?$/\1/p' "$OS_RELEASE" | head -n1)
    _os_id=$(sed -n 's/^ID="\?\([^"]*\)"\?$/\1/p' "$OS_RELEASE" | head -n1)
    [ -n "$_os_name" ] && distro_name="$_os_name"
    [ -n "$_os_id" ] && distro_class=$(printf '%s' "$_os_id" | tr '[:upper:]' '[:lower:]' | tr -cd 'a-z0-9-')
    [ -n "$distro_class" ] || distro_class="gnu-linux"
  fi

  mb=${_ENV_CARVE_MB:-$CARVE_MB}
  echo "=== Inspecting $PROC_ROOT/iomem for a ${mb} MiB contiguous DRAM carve-out ==="
  run_root grep -E '^[0-9a-fA-F]+-[0-9a-fA-F]+ : System RAM$' "$PROC_ROOT/iomem" | sed 's/^/  /'
  base=$(pick_carve_base "$mb" "$_ENV_CARVE_BASE")
  echo "  Selected carve-out: ${mb} MiB at ${base}"

  if [ -f "$conf_file" ]; then
    preserved_lines=$(grep -E '^[A-Za-z_][A-Za-z0-9_]*=' "$conf_file" \
      | grep -Ev '^(CARVE_BASE|CARVE_MB|RAM_MB|CPUS|XNU_SMC_MODE|XNU_SMC_MMIO)=' || true)
  fi
  run_root mkdir -p "$(dirname "$conf_file")"
  {
    cat <<EOF
# Generated by scripts/x86-boot.sh install-grub (environment variables still override)
CARVE_BASE=\${CARVE_BASE:-$base}
CARVE_MB=\${CARVE_MB:-$mb}
RAM_MB=\${RAM_MB:-\$CARVE_MB}
CPUS=\${CPUS:-$CPUS}
# AppleSMC transport: auto = T2 SMC MMIO window when APP0001 publishes one,
# else the 0x300 port window. hw|t2|fake force the port window, the MMIO probe
# or the emulated SMC.
XNU_SMC_MODE=\${XNU_SMC_MODE:-auto}
# Optional explicit T2 SMC MMIO window (default: the APP0001 _CRS entry).
# XNU_SMC_MMIO=0xfef00000,0x4006
EOF
    if [ -n "$preserved_lines" ]; then
      printf '%s\n' "$preserved_lines"
    fi
  } | run_root tee "$conf_file" >/dev/null
  echo "Wrote $conf_file"

  local extra_opts=""
  if grep -qw "la57" "$PROC_ROOT/cpuinfo" 2>/dev/null; then
    extra_opts="no5lvl "
  fi

  run_root tee "$grub_file" >/dev/null <<EOF
#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Standalone GRUB menu entry for bare-metal xnulinux x86_64 (macOS 26.x).
# Leaves the default Linux entry (GRUB_DEFAULT=0) untouched.
set -e
. /usr/share/grub/grub-mkconfig_lib

KVER="$kver"
ROOT_UUID="$root_uuid"
CARVE_MB="$mb"
CARVE_BASE="$base"
EXTRA_OPTS="$extra_opts"
BOOT_DEV="\$(\${grub_probe:-grub-probe} --target=device /boot)"
VMLINUZ="\$(make_system_path_relative_to_its_root "/boot/vmlinuz-\${KVER}")"
INITRD="\$(make_system_path_relative_to_its_root "/boot/initrd.img-\${KVER}")"

cat <<ENTRY
menuentry '${distro_name} (xnulinux x86_64, Linux \${KVER})' --class ${distro_class} --class gnu-linux --class gnu --class os \\\$menuentry_id_option 'xnulinux-x86_64-\${KVER}' {
	load_video
	insmod gzio
\$(prepare_grub_to_access_device "\${BOOT_DEV}" | sed 's/^/\t/')
	echo	'Loading Linux \${KVER} (xnulinux x86_64: \${EXTRA_OPTS}memmap=\${CARVE_MB}M\\\$\${CARVE_BASE}) ...'
	linux	\${VMLINUZ} root=UUID=\${ROOT_UUID} ro quiet \${EXTRA_OPTS}'memmap=\${CARVE_MB}M\\\$\${CARVE_BASE}'
	echo	'Loading initial ramdisk ...'
	initrd	\${INITRD}
}
ENTRY
EOF
  run_root chmod 0755 "$grub_file"
  echo "Wrote $grub_file"

  echo "=== Running update-grub ==="
  run_root update-grub

  echo "=== Verifying generated GRUB entry in $GRUB_CFG ==="
  run_root awk "/'xnulinux-x86_64-$kver'/{flag=1} flag{print} /^\}/{if(flag){exit}}" "$GRUB_CFG"
  if ! run_root grep -qF "'memmap=${mb}M\$${base}'" "$GRUB_CFG"; then
    echo "x86-boot: ERROR: expected 'memmap=${mb}M\$${base}' not found in $GRUB_CFG" >&2
    exit 1
  fi
  echo ""
  echo "=== Standalone GRUB entry installed (default $distro_name entry untouched) ==="
  echo "  1. Arm one-shot boot (next reboot only; auto-reverts to default $distro_name after):"
  echo "       xnulinux grub boot-once && sudo reboot"
  echo "     (Or select '${distro_name} (xnulinux x86_64, Linux $kver)' manually in GRUB.)"
  echo "  2. After reboot, verify with: xnulinux status"
  echo "  3. Boot macOS 26.7.3 natively: sudo xnulinux start"
  echo "  4. To remove this entry later: sudo xnulinux grub remove"
}

boot_once() {
  local kver entry_id grub_reboot_bin grub_editenv_bin
  kver=${KVER_OVERRIDE:-$(uname -r)}
  entry_id="xnulinux-x86_64-$kver"
  run_root grep -qF "'$entry_id'" "$GRUB_CFG" || {
    echo "x86-boot: GRUB entry '$entry_id' not found in $GRUB_CFG (run 'xnulinux grub install' first)" >&2
    exit 1
  }
  grub_reboot_bin=$(command -v grub-reboot || echo /usr/sbin/grub-reboot)
  grub_editenv_bin=$(command -v grub-editenv || echo grub-editenv)
  run_root "$grub_reboot_bin" "$entry_id"
  echo "Armed one-shot GRUB boot entry:"
  run_root "$grub_editenv_bin" "$GRUB_ENV" list
  echo "Next reboot will boot '$entry_id' once, then automatically revert to default OS."
}

remove_grub() {
  local conf_file="$XNU_CONF" grub_file="$GRUB_DIR/42_xnulinux" grub_reboot_bin
  grub_reboot_bin=$(command -v grub-reboot || echo /usr/sbin/grub-reboot)
  run_root "$grub_reboot_bin" "" 2>/dev/null || true
  run_root rm -f "$grub_file"
  if [ -f "$conf_file" ]; then
    local kept
    kept=$(grep -Ev '^(CARVE_BASE|CARVE_MB|RAM_MB)=' "$conf_file" \
      | grep -E '^[A-Za-z_][A-Za-z0-9_]*=' || true)
    if [ -n "$kept" ]; then
      local tmp_conf
      tmp_conf=$(mktemp)
      grep -Ev '^(CARVE_BASE|CARVE_MB|RAM_MB|CPUS|XNU_SMC_MODE|XNU_SMC_MMIO)=' "$conf_file" > "$tmp_conf" || true
      run_root tee "$conf_file" < "$tmp_conf" >/dev/null
      rm -f "$tmp_conf"
      echo "Removed $grub_file and carve-out settings from $conf_file (preserved setup config)"
    else
      run_root rm -f "$conf_file"
      echo "Removed $grub_file and $conf_file"
    fi
  else
    echo "Removed $grub_file"
  fi
  run_root update-grub
}

check_host() {
  local ok=1 cmdline
  echo "=== xnulinux x86_64 host & artifact check ==="
  echo "  arch:   $(uname -m) ($(uname -r))"
  if [ "$(uname -m)" != "x86_64" ]; then
    echo "  [FAIL] host architecture must be x86_64" >&2
    ok=0
  fi
  for flag in fsgsbase rdtscp; do
    if grep -qw "$flag" /proc/cpuinfo; then
      echo "  [OK]   CPU feature: $flag"
    else
      echo "  [FAIL] missing required CPU feature: $flag" >&2
      ok=0
    fi
  done
  local use_prebuilt_mods=0 _fki_ko="" _xnu_ko=""
  if [ ! -d "$ROOT/fki-ko" ] || [ "${PREBUILT_MODULES:-0}" = "1" ]; then
    use_prebuilt_mods=1
  fi
  if [ "$use_prebuilt_mods" = "0" ]; then
    if [ -d "/lib/modules/$(uname -r)/build" ]; then
      echo "  [OK]   kernel headers: /lib/modules/$(uname -r)/build"
    elif _fki_ko=$(find_installed_ko fki) && _xnu_ko=$(find_installed_ko xnu); then
      echo "  [OK]   kernel modules: $_fki_ko, $_xnu_ko"
    else
      echo "  [FAIL] missing kernel headers: /lib/modules/$(uname -r)/build" >&2
      ok=0
    fi
  else
    if _fki_ko=$(find_installed_ko fki) && _xnu_ko=$(find_installed_ko xnu); then
      echo "  [OK]   kernel modules: $_fki_ko, $_xnu_ko"
    else
      echo "  [FAIL] missing installed fki/xnu modules for $(uname -r) (run: sudo dkms autoinstall)" >&2
      ok=0
    fi
  fi
  if secure_boot_enabled; then
    local _sb_ok=0
    if [ -x "/lib/modules/$(uname -r)/build/scripts/sign-file" ] && [ -r "$MOK_CERT" ] && \
       command -v mokutil >/dev/null && { mokutil --test-key "$MOK_CERT" 2>&1 || true; } | grep -q "is already enrolled"; then
      _sb_ok=1
    elif [ "$use_prebuilt_mods" = "1" ] && [ -n "$_fki_ko" ] && \
         [ -n "$(modinfo -F signer "$_fki_ko" 2>/dev/null || true)" ]; then
      _sb_ok=1
    fi
    if [ "$_sb_ok" = "1" ]; then
      echo "  [OK]   SecureBoot: enabled (enrolled MOK $MOK_CERT / signed modules)"
    else
      echo "  [FAIL] SecureBoot enabled, but MOK cert $MOK_CERT is not enrolled or sign-file is missing" >&2
      ok=0
    fi
  else
    echo "  [OK]   SecureBoot: disabled"
  fi

  if host_has_5lvl; then
    echo "  [FAIL] 5-level paging (LA57, 57-bit virtual) is active; XNU x86_64 requires 4-level paging (boot with no5lvl)" >&2
    ok=0
  else
    echo "  [OK]   paging: 4-level (48-bit virtual; no special KASLR/IBT/PTI boot flags required)"
  fi
  if host_has_memmap; then
    echo "  [OK]   RAM: static carve-out memmap=${CARVE_MB}M\$${CARVE_BASE}"
  else
    echo "  [OK]   RAM: paged discontiguous 4K memory (fki_pmem: max=${RAM_MB} MiB, init=${RAM_INIT_MB} MiB, min=${RAM_MIN_MB} MiB, reserve=${HOST_RESERVE_MB} MiB; no memmap= needed)"
  fi

  for item in "KC:$KC" "ROOTFS:$ROOTFS" "TRUSTCACHE:$TRUSTCACHE"; do
    local k=${item%%:*} p=${item#*:}
    if [ -r "$p" ]; then
      echo "  [OK]   $k: $p ($(du -h "$p" | awk '{print $1}'))"
    else
      echo "  [FAIL] missing $k: $p" >&2
      ok=0
    fi
  done
  local sip_val
  sip_val=$(resolve_sip_value 2>/dev/null || echo "?")
  if [ -n "$ROOT_UUID" ]; then
    if [ "$APFS_LAYOUT" = "split" ]; then
      echo "  [OK]   APFS: split Volume Group (RO System=$ROOT_UUID + RW Data=$DATA_UUID, Group=$VOLUME_GROUP_UUID)"
    else
      echo "  [OK]   APFS: single System volume (ROOT_UUID=$ROOT_UUID${PREBOOT_UUID:+, Preboot=$PREBOOT_UUID})"
    fi
  else
    echo "  [OK]   ROOTFS mode: HFS+ hostdisk (rd=md0)"
  fi
  if [ "$AMFI" = "off" ] || [ "$AMFI" = "relaxed" ] || [ "$AMFI" = "0" ]; then
    echo "  [WARN] security: AMFI=off (amfi_get_out_of_my_way=1), SIP lp-sip0=$sip_val"
  else
    echo "  [OK]   security: AMFI=on (AppleMobileFileIntegrity + Static TrustCache), SIP lp-sip0=$sip_val"
    if [ -r "$TRUSTCACHE" ] && [ -d "$GUEST_DIR/XnuCpuMetal.bundle" ] && [ -n "$TRUSTCACHE_PY" ] && [ -f "$TRUSTCACHE_PY" ]; then
      local tc_targets=("$GUEST_DIR/XnuCpuMetal.bundle")
      [ -d "$GUEST_DIR/XnuAudio.driver" ] && tc_targets+=("$GUEST_DIR/XnuAudio.driver")
      [ -f "$GUEST_DIR/xnu-clip-agent" ] && tc_targets+=("$GUEST_DIR/xnu-clip-agent")
      [ -d "$GUEST_DIR/XnuHostBar.app" ] && tc_targets+=("$GUEST_DIR/XnuHostBar.app")
      [ -f "$GUEST_DIR/xnu-bluetool" ] && tc_targets+=("$GUEST_DIR/xnu-bluetool")
      if python3 "$TRUSTCACHE_PY" verify --tc "$TRUSTCACHE" "${tc_targets[@]}" >/dev/null 2>&1; then
        echo "  [OK]   TrustCache: all local guest binaries signed and registered in $(basename "$TRUSTCACHE")"
      else
        echo "  [WARN] TrustCache: local guest binaries are unsigned or out of sync with $TRUSTCACHE (run xnulinux setup or scripts/x86-build-metal-bundle.sh)" >&2
      fi
    fi
  fi
  if [ -n "$DATA_DISK" ]; then
    if [ -r "$DATA_DISK" ]; then
      echo "  [OK]   DATA_DISK: $DATA_DISK"
    else
      echo "  [FAIL] missing DATA_DISK: $DATA_DISK" >&2
      ok=0
    fi
  fi
  local eff_gpu icd ep
  eff_gpu=$(resolve_gpu_mode)
  if [ "$eff_gpu" = "local-vk" ]; then
    if [ -x "$XM2V_SERVER_BIN" ] && icd=$(pick_vk_icd); then
      if [ -n "$XM2V_SOCK" ] && [ "$XM2V_SOCK" != "tcp" ]; then
        ep="unix:$XM2V_SOCK"
      else
        ep="127.0.0.1:$XM2V_PORT"
      fi
      resolve_gpu_identity "$icd"
      local vram_txt=""
      [ -n "$GPU_VRAM_MB" ] && [ "$GPU_VRAM_MB" != "0" ] && vram_txt=" (${GPU_VRAM_MB} MiB)"
      echo "  [OK]   GPU=local-vk ($ep, ICD=$(basename "$icd"), cache=$M2V_CACHE_DIR${GPU_MODEL:+, model=$GPU_MODEL}${vram_txt})"
    else
      echo "  [FAIL] GPU=local-vk requires $XM2V_SERVER_BIN and a Vulkan ICD" >&2
      ok=0
    fi
  elif [ "$eff_gpu" = "remote" ]; then
    if [[ "$GPU_REMOTE" == unix:* ]] || { [[ "$GPU_REMOTE" == *:* ]] && [ -n "${GPU_REMOTE%:*}" ] && [ -n "${GPU_REMOTE##*:}" ]; }; then
      echo "  [OK]   GPU=remote ($GPU_REMOTE via xm2v-relay)"
    else
      echo "  [FAIL] GPU=remote requires GPU_REMOTE=host:port or unix:/path" >&2
      ok=0
    fi
  elif [ "$eff_gpu" = "off" ]; then
    echo "  [OK]   GPU=off (framebuffer only; install/build xm2v-server for Metal)"
  else
    echo "  [FAIL] unsupported GPU=$GPU (use auto, local-vk, remote, or off)" >&2
    ok=0
  fi
  [ "$ok" = 1 ] && echo "=== Host ready for x86_64 xnulinux ===" || return 1
}

if [ "${1:-}" = "check" ]; then
  check_host
  exit $?
fi

if [ "${1:-}" = "drm-probe" ]; then
  args=()
  [ -n "$DRM_CARD" ] && args+=(--card "$DRM_CARD")
  [ -n "$DRM_CONNECTOR" ] && args+=(--connector "$DRM_CONNECTOR")
  [ -n "$DRM_MODE" ] && args+=(--mode "$DRM_MODE")
  if build_xnud 2>/dev/null; then
    exec "$XNUD_BIN" --probe "${args[@]}"
  fi
  build_drm_kiosk
  exec "$DRM_KIOSK_BIN" --probe "${args[@]}"
fi

if [ "${1:-}" = "drm-attach" ]; then
  if [ -S "$XNUD_CTL_SOCK" ] && [ -x "$XNUD_BIN" ] && \
     sudo "$XNUD_BIN" ctl --sock "$XNUD_CTL_SOCK" attach 2>/dev/null; then
    exit 0
  fi
  build_drm_kiosk
  drm_in="$INPUT_IN"
  [ -z "$_USER_INPUT_IN" ] && [ -w /dev/xnu-input ] && drm_in="/dev/xnu-input"
  args=(--input "$drm_in")
  [ -n "$DRM_CARD" ] && args+=(--card "$DRM_CARD")
  [ -n "$DRM_CONNECTOR" ] && args+=(--connector "$DRM_CONNECTOR")
  [ -n "$DRM_MODE" ] && args+=(--mode "$DRM_MODE")
  [ "$DRM_REL_MOUSE" = "1" ] && args+=(--relative-mouse)
  [ "$DRM_NATURAL_SCROLL" = "0" ] && args+=(--no-natural-scroll)
  exec sudo "$DRM_KIOSK_BIN" "${args[@]}"
fi

if [ "${1:-}" = "disk-attach" ]; then
  shift
  if [ -S "$XNUD_CTL_SOCK" ] && [ -x "$XNUD_BIN" ]; then
    exec sudo "$XNUD_BIN" ctl --sock "$XNUD_CTL_SOCK" disk-attach "$@"
  fi
  build_extdisk
  exec sudo "$EXTDISK_BIN" attach "$@"
fi

if [ "${1:-}" = "disk-detach" ]; then
  shift
  if [ -S "$XNUD_CTL_SOCK" ] && [ -x "$XNUD_BIN" ]; then
    exec sudo "$XNUD_BIN" ctl --sock "$XNUD_CTL_SOCK" disk-detach "$@"
  fi
  build_extdisk
  exec sudo "$EXTDISK_BIN" detach "$@"
fi

if [ "${1:-}" = "disk-status" ]; then
  if [ -S "$XNUD_CTL_SOCK" ] && [ -x "$XNUD_BIN" ]; then
    exec sudo "$XNUD_BIN" ctl --sock "$XNUD_CTL_SOCK" disk-status
  fi
  build_extdisk
  exec sudo "$EXTDISK_BIN" status
fi

if [ "${1:-}" = "share-start" ]; then
  shift
  ro="$SHARE_RO"
  if [ "${1:-}" = "--ro" ]; then
    ro=1
    shift
  fi
  target="${1:-$SHARE_DIR}"
  [ -n "$target" ] || { echo "Usage: scripts/x86-boot.sh share-start [--ro] /path/to/dir" >&2; exit 2; }
  [[ "$target" = /* ]] || target="$_CALLER_PWD/$target"
  start_share_unit "$target" "$ro"
  exit $?
fi

if [ "${1:-}" = "share-stop" ]; then
  sudo systemctl stop xnu-shared 2>/dev/null || true
  echo "share: stopped"
  exit 0
fi

if [ "${1:-}" = "share-status" ]; then
  systemctl status --no-pager xnu-shared || true
  exit 0
fi

if [ "${1:-}" = "install-grub" ]; then
  install_grub
  exit $?
fi

if [ "${1:-}" = "boot-once" ]; then
  boot_once
  exit $?
fi

if [ "${1:-}" = "remove-grub" ]; then
  remove_grub
  exit $?
fi

if [ "${1:-}" = "stop" ]; then
  clear_shutdown_guard() {
    if [ "${XNU_FROM_SHUTDOWN_GUARD:-0}" != "1" ] && command -v systemctl >/dev/null 2>&1 && [ -d /run/systemd/system ]; then
      sudo systemctl stop xnu-shutdown-guard 2>/dev/null || true
      sudo systemctl reset-failed xnu-shutdown-guard 2>/dev/null || true
    fi
  }
  if [ ! -d /sys/module/xnu ]; then
    gpu_stop
    nmi_watchdog_back
    cpuidle_back
    irqs_back
    clear_shutdown_guard
    echo "no hosted x86_64 system is running"
    exit 0
  fi
  STOP_CONS="$CONSOLE_IN"
  [ -w /dev/xnu-console ] && STOP_CONS="/dev/xnu-console"
  if [ -w "$STOP_CONS" ]; then
    printf 'sync; halt -q\n' >> "$STOP_CONS"
    for _ in $(seq 1 25); do
      pgrep -f "insmod (.*/)?xnu\.ko" >/dev/null || break
      sleep 0.2
    done
  fi
  if pgrep -f "insmod (.*/)?xnu\.ko" >/dev/null && [ -e /sys/module/xnu/parameters/stop_run ]; then
    echo 1 | sudo tee /sys/module/xnu/parameters/stop_run >/dev/null
  fi
  for _ in $(seq 1 300); do
    pgrep -f "insmod (.*/)?xnu\.ko" >/dev/null || break
    sleep 0.2
  done
  if [ -d /sys/module/xnu ]; then
    e=$(sudo rmmod xnu 2>&1) || [ ! -d /sys/module/xnu ] || { echo "$e" >&2; exit 1; }
  fi
  gpu_stop
  nmi_watchdog_back
  cpuidle_back
  irqs_back
  if [ -d /sys/bus/acpi/devices/APP0001:00 ] && [ ! -d /sys/module/applesmc ]; then
    sudo modprobe applesmc 2>/dev/null || true
  fi
  clear_shutdown_guard
  echo "hosted x86_64 system stopped"
  exit 0
fi

WAIT=0
[ "${1:-}" = "--wait" ] && WAIT=1

[ "$(uname -m)" = "x86_64" ] || { echo "x86-boot: must run on x86_64 Linux" >&2; exit 1; }
[ ! -d /sys/module/xnu ] || { echo "x86-boot: xnu.ko is already loaded (run 'x86-boot.sh stop' first)" >&2; exit 1; }
[ -r "$KC" ] || { echo "x86-boot: missing kernel collection $KC" >&2; exit 1; }
[ -r "$ROOTFS" ] || { echo "x86-boot: missing rootfs $ROOTFS" >&2; exit 1; }
[ -z "$TRUSTCACHE" ] || [ -r "$TRUSTCACHE" ] || { echo "x86-boot: missing trustcache $TRUSTCACHE" >&2; exit 1; }

# Only 4-level paging is a hard architectural prerequisite (XNU x86_64 pmap is 4-level).
if host_has_5lvl; then
  echo "x86-boot: 5-level paging (LA57) is active; XNU x86_64 requires 4-level paging (boot with no5lvl)" >&2
  exit 1
fi

KDIR=/lib/modules/$(uname -r)/build
build_mod() {
  local log
  [ -d "$KDIR" ] || { echo "x86-boot: missing kernel headers $KDIR" >&2; exit 1; }
  log=$(make -s -C "$KDIR" M="$ROOT/$1" ${2:-} modules 2>&1) || {
    { echo "$log" | grep -iE "error|\*\*\*" || echo "$log" | tail -10; } | head -25 >&2
    exit 1
  }
}
if [ -d "$ROOT/fki-ko" ] && [ "${PREBUILT_MODULES:-0}" != "1" ]; then
  echo "=== Building fki.ko and xnu.ko for $(uname -r) ==="
  build_mod fki-ko
  build_mod xnu-ko "KBUILD_EXTRA_SYMBOLS=$ROOT/fki-ko/Module.symvers"
  FKI_KO_PATH="$ROOT/fki-ko/fki.ko"
  XNU_KO_PATH="$ROOT/xnu-ko/xnu.ko"
  if [ "$SIGN_MODULES" = "1" ] || { [ "$SIGN_MODULES" = "auto" ] && secure_boot_enabled; }; then
    echo "=== Signing fki.ko and xnu.ko with MOK ($MOK_CERT) ==="
    sign_mod "$FKI_KO_PATH"
    sign_mod "$XNU_KO_PATH"
  fi
else
  FKI_KO_PATH=$(find_installed_ko fki) || {
    echo "x86-boot: missing installed fki kernel module for $(uname -r) (run: sudo dkms autoinstall)" >&2
    exit 1
  }
  XNU_KO_PATH=$(find_installed_ko xnu) || {
    echo "x86-boot: missing installed xnu kernel module for $(uname -r) (run: sudo dkms autoinstall)" >&2
    exit 1
  }
fi

# Install firmware files if changed
sudo mkdir -p /lib/firmware/xnu
cmp -s "$KC" /lib/firmware/xnu/kc-x86_64.bin 2>/dev/null || sudo cp "$KC" /lib/firmware/xnu/kc-x86_64.bin
TC_ARG=""
if [ -n "$TRUSTCACHE" ]; then
  cmp -s "$TRUSTCACHE" /lib/firmware/xnu/macos26-os.tc 2>/dev/null || sudo cp "$TRUSTCACHE" /lib/firmware/xnu/macos26-os.tc
  TC_ARG="trustcache=xnu/macos26-os.tc"
fi

sudo dmesg -n "${CONLEVEL:-2}"

# Compute SMT-aware CPU placement before loading fki.ko so XNU vCPUs get distinct
# physical cores and host IRQs/daemons run on unshared cores (leaving XNU HT siblings quiet).
NCPU=$(nproc --all)
HOSTCPUS=""
IRQ_MASK=""
CPUIDLE_CPUS=""
FKI_CPU_LIST=""
IFS=$'\t' read -r HOSTCPUS IRQ_MASK CPUIDLE_CPUS FKI_CPU_LIST <<< "$(python3 -c '
import glob, os, re, sys

ncpu = max(1, int(sys.argv[1]))
want = max(1, min(int(sys.argv[2]), ncpu))
cpu_root = sys.argv[3]

def parse_cpulist(spec):
    out = []
    for part in spec.strip().split(","):
        part = part.strip()
        if not part:
            continue
        if "-" in part:
            lo, hi = part.split("-", 1)
            out.extend(range(int(lo), int(hi) + 1))
        else:
            out.append(int(part))
    return out

def compact_ranges(cpus):
    if not cpus:
        return ""
    cpus = sorted(set(cpus))
    ranges = []
    s = e = cpus[0]
    for c in cpus[1:]:
        if c == e + 1:
            e = c
        else:
            ranges.append(f"{s}-{e}" if s != e else str(s))
            s = e = c
    ranges.append(f"{s}-{e}" if s != e else str(s))
    return ",".join(ranges)

groups = {}
for p in sorted(glob.glob(os.path.join(cpu_root, "cpu[0-9]*/topology/thread_siblings_list"))):
    try:
        sibs = sorted(c for c in parse_cpulist(open(p).read()) if 0 <= c < ncpu)
    except OSError:
        continue
    if sibs:
        groups[sibs[0]] = sibs

if groups:
    ordered_groups = [groups[k] for k in sorted(groups)]
    seen = set()
    phys_first = []
    for g in ordered_groups:
        if g[0] not in seen:
            phys_first.append(g[0])
            seen.add(g[0])
    for g in ordered_groups:
        for c in g[1:]:
            if c not in seen:
                phys_first.append(c)
                seen.add(c)
    online = sorted(seen) if len(seen) >= ncpu else list(range(ncpu))
    for c in online:
        if c not in seen:
            phys_first.append(c)
            seen.add(c)
    xnu_cpus = phys_first[:want]
    xnu_set = set(xnu_cpus)
    sib_set = set()
    for g in ordered_groups:
        if any(c in xnu_set for c in g):
            sib_set.update(g)
else:
    online = list(range(ncpu))
    xnu_cpus = online[:want]
    xnu_set = set(xnu_cpus)
    sib_set = set(xnu_cpus)

unshared = [c for c in online if c not in sib_set]
host_cpus = unshared if unshared else [c for c in online if c not in xnu_set]

mask = 0
for c in host_cpus:
    mask |= 1 << c
irq_mask = ""
if mask:
    h = format(mask, "x")
    irq_mask = ",".join(reversed([h[max(i - 8, 0):i] for i in range(len(h), 0, -8)]))

fki_list = ""
if xnu_cpus != list(range(len(xnu_cpus))):
    fki_list = ",".join(str(c) for c in (xnu_cpus + [c for c in online if c not in xnu_set]))

print("\t".join([
    compact_ranges(host_cpus),
    irq_mask,
    " ".join(str(c) for c in sorted(sib_set)),
    fki_list,
]))
' "$NCPU" "$CPUS" /sys/devices/system/cpu 2>/dev/null || true)"
if [ -z "$CPUIDLE_CPUS" ]; then
  CPUIDLE_CPUS=$(seq 0 $((CPUS - 1)) | tr '\n' ' ')
  if [ "$NCPU" -gt "$CPUS" ]; then
    HOSTCPUS="${CPUS}-$((NCPU - 1))"
    IRQ_MASK=$(python3 -c "
m = ((1 << $NCPU) - 1) & ~((1 << $CPUS) - 1)
h = format(m, 'x')
print(','.join(reversed([h[max(i - 8, 0):i] for i in range(len(h), 0, -8)])))
")
  fi
fi

# Load or reload fki.ko (use static memmap= carve-out if active, else paged fki_pmem)
FKI_CARVE_ARGS=""
if host_has_memmap; then
  FKI_CARVE_ARGS="carve_base=$CARVE_BASE carve_mb=$CARVE_MB"
fi
FKI_CPU_ARG=""
if [ -n "$FKI_CPU_LIST" ] && [[ " ${FKI_ARGS:-} " != *" cpu_list="* ]]; then
  FKI_CPU_ARG="cpu_list=$FKI_CPU_LIST"
fi
FKI_SHA=$(sha256sum "$FKI_KO_PATH" | awk '{print $1}')
FKI_STAMP="$FKI_SHA:${FKI_CARVE_ARGS}:${FKI_CPU_ARG}:${FKI_ARGS:-}"
if [ ! -d /sys/module/fki ] || [ "$(cat /run/xnu-x86-fki.stamp 2>/dev/null || true)" != "$FKI_STAMP" ]; then
  [ ! -d /sys/module/fki ] || sudo rmmod fki
  sudo insmod "$FKI_KO_PATH" $FKI_CARVE_ARGS $FKI_CPU_ARG ${FKI_ARGS:-}
  echo "$FKI_STAMP" | sudo tee /run/xnu-x86-fki.stamp >/dev/null
fi
nmi_watchdog_off

if [ "$NET" != "off" ]; then
  [ -n "$NET_UP_SH" ] && [ -f "$NET_UP_SH" ] || { echo "x86-boot: missing vm-net-up.sh" >&2; exit 1; }
  NET_BRIDGE="$NET_BRIDGE" bash "$NET_UP_SH"
fi

# Host communication files (world-readable FB/cursor / writable input so unprivileged xnu-viewer.py works)
sudo truncate -s 0 "$CONSOLE_IN" "$INPUT_IN" "$FB_DUMP" /var/tmp/xnu-x86-insmod.log
sudo chmod 0666 "$CONSOLE_IN" "$INPUT_IN" /var/tmp/xnu-x86-insmod.log
sudo chmod 0644 "$FB_DUMP"
[ -c /dev/xnu-fb ] && sudo chmod 0644 /dev/xnu-fb
[ -c /dev/xnu-cursor ] && sudo chmod 0444 /dev/xnu-cursor
[ -c /dev/xnu-input ] && sudo chmod 0666 /dev/xnu-input
[ -f "$KEYSTORE" ] || sudo truncate -s 1M "$KEYSTORE"
[ -f "$NVRAM" ] || sudo truncate -s 64K "$NVRAM"

# Pre-flight HFS+ dirty-bit check so an abrupt reset never blocks macOS root mount.
if [ -z "$ROOT_UUID" ] && [ "$FSCK_AUTO" = "1" ]; then
  [ -n "$X86_HFS_SH" ] && [ -f "$X86_HFS_SH" ] && . "$X86_HFS_SH"
  FSCK_BIN=$(command -v fsck.hfsplus || true)
  [ -n "$FSCK_BIN" ] || [ ! -x "$ROOT/build/tools/root/usr/sbin/fsck.hfsplus" ] || FSCK_BIN="$ROOT/build/tools/root/usr/sbin/fsck.hfsplus"
  if [ -n "$FSCK_BIN" ] && { ! type hfs_is_dirty >/dev/null 2>&1 || hfs_is_dirty "$ROOTFS" || ! "$FSCK_BIN" -n "$ROOTFS" >/dev/null 2>&1; }; then
    echo "=== Repairing dirty HFS+ rootfs ($ROOTFS) with $(basename "$FSCK_BIN") -fy ==="
    "$FSCK_BIN" -fy "$ROOTFS" >/dev/null 2>&1 || true
  fi
fi

# Move Linux device IRQs off XNU's cores + HT siblings and disable deep C-states on them
if [ -n "$IRQ_MASK" ]; then
  if [ ! -s /run/xnu-x86-irq-affinity ]; then
    for f in /proc/irq/default_smp_affinity /proc/irq/*/smp_affinity; do
      [ -r "$f" ] && echo "$f $(cat "$f" 2>/dev/null)"
    done | sudo tee /run/xnu-x86-irq-affinity >/dev/null
  fi
  echo "$IRQ_MASK" | sudo tee /proc/irq/default_smp_affinity >/dev/null 2>&1 || true
  for f in /proc/irq/*/smp_affinity; do
    echo "$IRQ_MASK" | sudo tee "$f" >/dev/null 2>&1 || true
  done
fi
for c in $CPUIDLE_CPUS; do
  for f in /sys/devices/system/cpu/cpu"$c"/cpuidle/state[1-9]*/disable; do
    [ -e "$f" ] && echo 1 | sudo tee "$f" >/dev/null 2>&1 || true
  done
done

# Probe display geometry and start unified host daemon xnud (GPU + Audio + Storage + Power/Wi-Fi/BT [+ DRM/evdev])
gpu_stop
sudo systemctl reset-failed xnud xnudrmd xnudrm-server xnu-audiod xnu-drm-kiosk 2>/dev/null || true
EFF_GPU=$(resolve_gpu_mode)
ICD=""
SRV_ADDR=""
if [ "$EFF_GPU" = "local-vk" ]; then
  [ -x "$XM2V_SERVER_BIN" ] || {
    echo "gpu: missing $XM2V_SERVER_BIN" >&2
    cpuidle_back; irqs_back; exit 1
  }
  ICD=$(pick_vk_icd) || {
    echo "gpu: no host Vulkan ICD found (set VK_ICD=... or GPU=off)" >&2
    cpuidle_back; irqs_back; exit 1
  }
  sudo mkdir -p "$M2V_CACHE_DIR"
  if [ -n "$XM2V_SOCK" ] && [ "$XM2V_SOCK" != "tcp" ]; then
    sudo rm -f "$XM2V_SOCK" 2>/dev/null || true
    SRV_ADDR="unix:${XM2V_SOCK}"
  else
    SRV_ADDR="127.0.0.1:${XM2V_PORT}"
  fi
  BOOT_ARGS="$BOOT_ARGS xm2v-remote=1"
elif [ "$EFF_GPU" = "remote" ]; then
  : "${GPU_REMOTE:?GPU=remote needs GPU_REMOTE=host:port or unix:/path (the machine running xm2v-server)}"
  BOOT_ARGS="$BOOT_ARGS xm2v-remote=1"
elif [ "$EFF_GPU" != "off" ]; then
  echo "x86-boot: unsupported GPU=$GPU (use auto, local-vk, remote, or off)" >&2
  cpuidle_back; irqs_back; exit 1
fi

DISK_ARGS=()
if [ -n "$ROOT_UUID" ]; then
  DISK_ARGS=(disk="\"$ROOTFS\"" root_uuid="$ROOT_UUID")
  [ -n "$BOOT_UUID" ] && DISK_ARGS+=(boot_uuid="$BOOT_UUID")
  [ -n "$PREBOOT_UUID" ] && DISK_ARGS+=(preboot_uuid="$PREBOOT_UUID")
else
  DISK_ARGS=(hostdisk="\"$ROOTFS\"" hostdisk_rw=1)
  [ -n "$DATA_DISK" ] && DISK_ARGS+=(disk="\"$DATA_DISK\"")
fi
resolve_display_geometry

EFF_INPUT="$INPUT_IN"
[ -z "$_USER_INPUT_IN" ] && [ -e /dev/xnu-input ] && EFF_INPUT="/dev/xnu-input"
EFF_CONSOLE="$CONSOLE_IN"
[ -z "$_USER_CONSOLE_IN" ] && [ -e /dev/xnu-console ] && EFF_CONSOLE="/dev/xnu-console"

USE_XNUD=0
if build_xnud 2>/dev/null; then
  USE_XNUD=1
  XNUD_ARGS=(
    --wait "${XNUD_WAIT_SEC:-120}"
    --ctl-sock "$XNUD_CTL_SOCK"
    --ready-file "$XNUD_READY_FILE"
    --rootfs "$ROOTFS"
  )
  [ -c /dev/fki-bus ] && XNUD_ARGS+=(--bus-dev /dev/fki-bus)
  if [ "$DISPLAY_MODE" = "drm" ]; then
    XNUD_ARGS+=(--early-black --input "$EFF_INPUT")
    [ -n "$DRM_CARD" ] && XNUD_ARGS+=(--card "$DRM_CARD")
    [ -n "$DRM_CONNECTOR" ] && XNUD_ARGS+=(--connector "$DRM_CONNECTOR")
    [ -n "$DRM_MODE" ] && XNUD_ARGS+=(--mode "$DRM_MODE")
    [ "$DRM_REL_MOUSE" = "1" ] && XNUD_ARGS+=(--relative-mouse)
    [ "$DRM_NATURAL_SCROLL" = "0" ] && XNUD_ARGS+=(--no-natural-scroll)
  else
    XNUD_ARGS+=(--no-drm --no-input)
  fi
  if [ "$AUDIO" = "off" ]; then
    XNUD_ARGS+=(--audio-backend off)
  else
    XNUD_ARGS+=(--audio-backend "$AUDIO_BACKEND")
    [ -n "$ALSA_DEV" ] && XNUD_ARGS+=(--alsa-dev "$ALSA_DEV")
  fi
  if [ "$EFF_GPU" = "local-vk" ]; then
    XM2V_LIB_DIR=$(resolve_xm2v_lib_dir || true)
    XNUD_ARGS+=(
      --gpu-mode local-vk
      --gpu-server-bin "$XM2V_SERVER_BIN"
      ${XM2V_LIB_DIR:+--gpu-lib-dir "$XM2V_LIB_DIR"}
      --gpu-icd "$ICD"
      --gpu-cache-dir "$M2V_CACHE_DIR"
      --gpu-target "$SRV_ADDR"
      --gpu-log /run/xnu-x86-xm2v-server.log
    )
    if [ "$DISPLAY_MODE" = "drm" ]; then
      XNUD_ARGS+=(--dmabuf-sock "$XNUD_DMABUF_SOCK")
    fi
  elif [ "$EFF_GPU" = "remote" ]; then
    XNUD_ARGS+=(--gpu-mode remote --gpu-target "$GPU_REMOTE")
  else
    XNUD_ARGS+=(--gpu-mode off)
  fi

  XNUD_ENV=(-E "XNUD_SHM_SOCK=$XNUD_SHM_SOCK")
  [ -n "${PULSE_SERVER:-}" ] && XNUD_ENV+=(-E "PULSE_SERVER=$PULSE_SERVER")
  [ -n "${XDG_RUNTIME_DIR:-}" ] && XNUD_ENV+=(-E "XDG_RUNTIME_DIR=$XDG_RUNTIME_DIR")

  sudo rm -f "$XNUD_READY_FILE" 2>/dev/null || true
  sudo systemd-run -q --unit xnud --collect ${HOSTCPUS:+-p CPUAffinity="$HOSTCPUS"} \
    "${XNUD_ENV[@]}" "$XNUD_BIN" "${XNUD_ARGS[@]}"

  XNUD_READY=0
  for _ in $(seq 1 80); do
    if [ -e "$XNUD_READY_FILE" ]; then
      XNUD_READY=1
      break
    fi
    XNUD_STATE=$(systemctl show -p ActiveState --value xnud 2>/dev/null || true)
    if [ -z "$XNUD_STATE" ]; then
      XNUD_READY=1
      break
    fi
    [ "$XNUD_STATE" = "active" ] || [ "$XNUD_STATE" = "activating" ] || break
    sleep 0.1
  done
  if [ "$XNUD_READY" != 1 ]; then
    echo "x86-boot: xnud did not start (journalctl -u xnud)" >&2
    gpu_stop; cpuidle_back; irqs_back; exit 1
  fi
  if [ "$EFF_GPU" = "local-vk" ]; then
    echo "gpu: unified xnud + local Vulkan ready ($SRV_ADDR, ICD=$(basename "$ICD"), cache=$M2V_CACHE_DIR, unit: xnud)"
  elif [ "$EFF_GPU" = "remote" ]; then
    echo "gpu: unified xnud + remote renderer $GPU_REMOTE (unit: xnud)"
  fi
elif [ "$EFF_GPU" != "off" ] || [ "$DISPLAY_MODE" = "drm" ] || [ "$AUDIO" = "on" ]; then
  echo "x86-boot: missing unified host daemon $XNUD_BIN (build tools/xnud)" >&2
  cpuidle_back; irqs_back; exit 1
fi

FB_ARGS=""
if [ "$FB_WIDTH" -gt 0 ] && [ "$FB_HEIGHT" -gt 0 ]; then
  FB_SCALE_VAL=1
  [ "$FB_HIDPI" = "1" ] && FB_SCALE_VAL=2
  FB_ARGS="fb_width=$FB_WIDTH fb_height=$FB_HEIGHT fb_hz=$FB_HZ fb_scale=$FB_SCALE_VAL"
  if [ "$FB_DUMP_MS" -gt 0 ] && [ -n "$FB_DUMP" ]; then
    FB_ARGS="$FB_ARGS fb_dump=$FB_DUMP fb_dump_ms=$FB_DUMP_MS"
  else
    FB_ARGS="$FB_ARGS fb_dump_ms=0"
  fi
  BOOT_ARGS="$BOOT_ARGS xnu_fb_hz=$FB_HZ xnu_hidpi=$FB_HIDPI"
  [ "$FB_MM_W" -gt 0 ] && [ "$FB_MM_H" -gt 0 ] && BOOT_ARGS="$BOOT_ARGS xnu_fb_mm_w=$FB_MM_W xnu_fb_mm_h=$FB_MM_H"
fi

# Apple SMC. Pre-T2 Macs expose the SMC command window at I/O ports
# 0x300..0x31f. T2 Macs keep that window for events only and move the key
# interface into an MMIO window (data 0x0000, key 0x0078, command 0x007f,
# status 0x4005) that AppleSMC.kext drives directly when the firmware answers;
# older T2 machines on later bridgeOS refuse the requests newer AppleSMC
# issues, so the nub falls back to its own emulated SMC there.
# XNU_SMC_MODE=auto picks MMIO on T2 and the port window elsewhere; hw forces
# the port window, t2 forces the MMIO probe, fake forces the emulated SMC.
# Without an APP0001 ACPI SMC device only fake does anything: the nub then
# serves the v1 PMIO protocol from its own keystore instead of hardware.
SMC_MODE=${XNU_SMC_MODE:-auto}
case "$SMC_MODE" in
  auto|hw|t2|fake) ;;
  *)
    echo "smc: unknown XNU_SMC_MODE=$SMC_MODE (auto|hw|t2|fake), using auto"
    SMC_MODE=auto
    ;;
esac

SMC_DEV=/sys/bus/acpi/devices/APP0001:00
SMC_ARGS=""
SMC_EFFECTIVE=none
if [ -d "$SMC_DEV" ]; then
  for smc_mod in applesmc t2smc; do
    if [ -d "/sys/module/$smc_mod" ]; then
      sudo modprobe -r "$smc_mod" 2>/dev/null || true
    fi
  done

  SMC_MMIO=${XNU_SMC_MMIO:-}
  if [ -z "$SMC_MMIO" ] && { [ "$SMC_MODE" = "auto" ] || [ "$SMC_MODE" = "t2" ]; }; then
    SMC_MMIO=$(sudo python3 -c '
import re, sys
try:
    text = open(sys.argv[1]).read()
except OSError:
    sys.exit(0)
m = re.search(r"memory32fixed(.*)", text, re.I | re.S)
if not m:
    sys.exit(0)
nums = [int(v, 16) for v in re.findall(r"0x([0-9a-fA-F]{4,16})", m.group(1))[:2]]
if len(nums) < 2:
    sys.exit(0)
base, size = nums
if size < 0x4000 and base >= 0x4000:
    base, size = size, base
if base and size >= 0x4006:
    print("0x%x,0x%x" % (base, size))
' "$SMC_DEV/resources" 2>/dev/null || true)
  fi

  if [ "$SMC_MODE" = "auto" ]; then
    if [ -n "$SMC_MMIO" ]; then
      SMC_MODE=t2
    else
      # No MMIO window: a pre-T2 SMC still answers the legacy 0x304 status
      # read, while a T2 one only serves events there and reads 0xff.
      SMC_LEGACY_STATUS=$(sudo dd if=/dev/port bs=1 skip=$((0x304)) count=1 2>/dev/null | od -An -tu1 | tr -d '[:space:]' || true)
      if [ "$SMC_LEGACY_STATUS" = "255" ]; then
        SMC_MODE=t2
      else
        SMC_MODE=hw
      fi
    fi
  fi

  SMC_ARGS=""
  SMC_EFFECTIVE=none
  case "$SMC_MODE" in
    hw)
      if [ -d /sys/module/applesmc ] || sudo grep -q '0300-031f : applesmc' /proc/ioports 2>/dev/null; then
        echo "smc: Linux still owns ports 0x300..0x31f, AppleSMC gets no SMC"
      else
        SMC_ARGS="xnu_hw_smc=1"
        SMC_EFFECTIVE="hw"
        echo "smc: AppleSMC over the physical 0x300..0x31f port window"
      fi
      ;;
    t2)
      SMC_ARGS="xnu_hw_smc=2"
      if [ -n "$SMC_MMIO" ]; then
        SMC_ARGS="$SMC_ARGS xnu_hw_smc_mmio=$SMC_MMIO"
      fi
      SMC_EFFECTIVE="t2 ${SMC_MMIO:-unparsed}"
      echo "smc: T2 SMC MMIO ${SMC_MMIO:-unparsed} exposed to AppleSMC (emulated fallback)"
      ;;
    fake)
      SMC_ARGS="xnu_hw_smc=3"
      SMC_EFFECTIVE="fake"
      echo "smc: AppleSMC over the emulated SMC (no SMC hardware access)"
      ;;
  esac
else
  case "$SMC_MODE" in
    fake)
      SMC_ARGS="xnu_hw_smc=3"
      SMC_EFFECTIVE="fake"
      echo "smc: no APP0001 SMC device; AppleSMC over the emulated SMC"
      ;;
    auto)
      if [ -n "$ROOT_UUID" ]; then
        SMC_ARGS="xnu_hw_smc=3"
        SMC_EFFECTIVE="fake"
        echo "smc: non-Apple PC with APFS rootfs; AppleSMC over the emulated SMC"
      fi
      ;;
    *)
      echo "smc: no APP0001 SMC device, XNU_SMC_MODE=$SMC_MODE ignored"
      ;;
  esac
fi
if [ -n "$SMC_ARGS" ]; then
  BOOT_ARGS="$BOOT_ARGS $SMC_ARGS"
fi

resolve_mac_identity
resolve_gpu_identity "$ICD"
ID_ARGS=(model="\"$MAC_MODEL\"" serial="\"$MAC_SERIAL\"")
[ -n "$MAC_SYSTEM_ID" ] && ID_ARGS+=(system_id="\"$MAC_SYSTEM_ID\"")
[ -n "$GPU_MODEL" ] && ID_ARGS+=(gpu_model="\"$GPU_MODEL\"")
[ -n "$GPU_VENDOR" ] && [ "$GPU_VENDOR" != "0" ] && ID_ARGS+=(gpu_vendor="$GPU_VENDOR")
[ -n "$GPU_VRAM_MB" ] && [ "$GPU_VRAM_MB" != "0" ] && ID_ARGS+=(gpu_vram_mb="$GPU_VRAM_MB")

PMEM_ARGS=(ram_init_mb="$RAM_INIT_MB" ram_min_mb="$RAM_MIN_MB" host_reserve_mb="$HOST_RESERVE_MB")
case "$PAGED_MEM" in
  1|on|true) PMEM_ARGS+=(paged_mem=1) ;;
  0|off|false) PMEM_ARGS+=(paged_mem=0) ;;
esac

START=$(date +%s)
sudo truncate -s 0 /var/tmp/xnu-x86-insmod.log
sudo setsid nohup insmod "$XNU_KO_PATH" mode=4 image=xnu/kc-x86_64.bin \
  ram_mb="$RAM_MB" "${PMEM_ARGS[@]}" cpus="$CPUS" idle_max=0 \
  "${DISK_ARGS[@]}" $TC_ARG \
  console_in="\"$CONSOLE_IN\"" input_in="\"$INPUT_IN\"" keystore="\"$KEYSTORE\"" nvram="\"$NVRAM\"" \
  "${ID_ARGS[@]}" $FB_ARGS \
  boot_args="\"$BOOT_ARGS\"" \
  $XNU_ARGS \
  > /var/tmp/xnu-x86-insmod.log 2>&1 < /dev/null &
sleep 3

if ! pgrep -f "insmod (.*/)?xnu\.ko" >/dev/null && [ ! -d /sys/module/xnu ]; then
  echo "xnu.ko failed to load: $(cat /var/tmp/xnu-x86-insmod.log)" >&2
  sudo dmesg | grep -a "fki:" | tail -10 >&2 || true
  if [ "$WAIT" = 0 ]; then
    gpu_stop
    cpuidle_back
    irqs_back
    exit 1
  fi
else
  if [ "$WAIT" = 0 ] && command -v systemd-run >/dev/null 2>&1 && [ -d /run/systemd/system ]; then
    sudo systemctl stop xnu-shutdown-guard 2>/dev/null || true
    sudo systemctl reset-failed xnu-shutdown-guard 2>/dev/null || true
    sudo systemd-run -q --unit xnu-shutdown-guard -p RemainAfterExit=yes \
      -p After=local-fs.target -p TimeoutStopSec=90 \
      -p ExecStop="/usr/bin/env XNU_FROM_SHUTDOWN_GUARD=1 $SCRIPT_DIR/$(basename "$0") stop" \
      /bin/true 2>/dev/null || true
  fi

  if [ "$USE_XNUD" = 1 ]; then
    [ "$AUDIO" != "off" ] && echo "audio: unified via xnud (backend=$AUDIO_BACKEND, unit: xnud)"
  elif [ "$AUDIO" != "off" ]; then
    if build_audiod 2>/dev/null; then
      sudo systemctl stop xnu-audiod 2>/dev/null || true
      sudo systemctl reset-failed xnu-audiod 2>/dev/null || true
      AUD_ARGS=(--backend "$AUDIO_BACKEND")
      [ -n "$ALSA_DEV" ] && AUD_ARGS+=(--alsa-dev "$ALSA_DEV")
      AUD_ENV=()
      [ -n "${PULSE_SERVER:-}" ] && AUD_ENV+=(-E "PULSE_SERVER=$PULSE_SERVER")
      [ -n "${XDG_RUNTIME_DIR:-}" ] && AUD_ENV+=(-E "XDG_RUNTIME_DIR=$XDG_RUNTIME_DIR")
      sudo systemd-run -q --unit xnu-audiod --collect ${HOSTCPUS:+-p CPUAffinity="$HOSTCPUS"} \
        "${AUD_ENV[@]}" "$AUDIOD_BIN" "${AUD_ARGS[@]}"
      echo "audio: xnu-audiod ready (backend=$AUDIO_BACKEND, unit: xnu-audiod)"
    elif [ "$AUDIO" = "on" ]; then
      echo "x86-boot: AUDIO=on requested but xnu-audiod failed to build (need libpulse-dev + libasound2-dev)" >&2
    fi
  fi

  if [ "$CLIPBOARD" != "off" ] && { [ -n "${WAYLAND_DISPLAY:-}" ] || [ -n "${DISPLAY:-}" ]; }; then
    if build_clipd 2>/dev/null; then
      sudo systemctl stop xnu-clipd 2>/dev/null || true
      sudo systemctl reset-failed xnu-clipd 2>/dev/null || true
      CLIP_ENV=()
      [ -n "${WAYLAND_DISPLAY:-}" ] && CLIP_ENV+=(-E "WAYLAND_DISPLAY=$WAYLAND_DISPLAY")
      [ -n "${DISPLAY:-}" ] && CLIP_ENV+=(-E "DISPLAY=$DISPLAY")
      [ -n "${XDG_RUNTIME_DIR:-}" ] && CLIP_ENV+=(-E "XDG_RUNTIME_DIR=$XDG_RUNTIME_DIR")
      [ -n "${XAUTHORITY:-}" ] && CLIP_ENV+=(-E "XAUTHORITY=$XAUTHORITY")
      sudo systemd-run -q --unit xnu-clipd --collect ${HOSTCPUS:+-p CPUAffinity="$HOSTCPUS"} \
        "${CLIP_ENV[@]}" "$CLIPD_BIN"
      echo "clipboard: xnu-clipd ready (unit: xnu-clipd)"
    fi
  fi

  if [ -n "$SHARE_DIR" ]; then
    start_share_unit "$SHARE_DIR" "$SHARE_RO"
  fi

  if [ "$DISPLAY_MODE" = "drm" ]; then
    if [ "$USE_XNUD" != 1 ]; then
      sudo systemctl stop xnu-drm-kiosk 2>/dev/null || true
      sudo systemctl reset-failed xnu-drm-kiosk 2>/dev/null || true
      DRM_ARGS=(--input "$EFF_INPUT")
      [ -n "$DRM_CARD" ] && DRM_ARGS+=(--card "$DRM_CARD")
      [ -n "$DRM_CONNECTOR" ] && DRM_ARGS+=(--connector "$DRM_CONNECTOR")
      [ -n "$DRM_MODE" ] && DRM_ARGS+=(--mode "$DRM_MODE")
      [ "$DRM_REL_MOUSE" = "1" ] && DRM_ARGS+=(--relative-mouse)
      [ "$DRM_NATURAL_SCROLL" = "0" ] && DRM_ARGS+=(--no-natural-scroll)
      sudo systemd-run -q --unit xnu-drm-kiosk --collect ${HOSTCPUS:+-p CPUAffinity="$HOSTCPUS"} \
        "$DRM_KIOSK_BIN" "${DRM_ARGS[@]}"
    fi
    echo "hosted macOS 26.x (x86_64, $CPUS CPUs, ${RAM_MB} MiB, GPU=$EFF_GPU, SMC=${SMC_EFFECTIVE:-none}, DRM ${FB_WIDTH}x${FB_HEIGHT}@${FB_HZ}Hz hidpi=$FB_HIDPI) booting:"
    echo "  host daemon:    journalctl -u xnud (Ctrl+Alt+Backspace or Ctrl+Alt+F12 to exit fullscreen)"
    echo "  re-attach DRM:  $0 drm-attach"
    echo "  console output: cat /dev/xnu-console  (or: sudo journalctl -k -f -o cat | sed -un 's/^fki: xnu-cons] //p')"
    echo "  console input:  echo '<cmd>' > $EFF_CONSOLE"
    echo "  stop:           $0 stop"
  else
    EFF_FB="/dev/xnu-fb"
    [ "$FB_DUMP_MS" -gt 0 ] && [ -n "$FB_DUMP" ] && EFF_FB="$FB_DUMP"
    echo "hosted macOS 26.x (x86_64, $CPUS CPUs, ${RAM_MB} MiB, GPU=$EFF_GPU${GPU_MODEL:+ [$GPU_MODEL]}, SMC=${SMC_EFFECTIVE:-none}) booting:"
    echo "  live desktop:   python3 ${VIEWER_PY:-tools/hosted/xnu-viewer.py} --fb $EFF_FB --input $EFF_INPUT --width $FB_WIDTH --height $FB_HEIGHT"
    echo "  DRM fullscreen: $0 drm-attach"
    echo "  console output: cat /dev/xnu-console  (or: sudo journalctl -k -f -o cat | sed -un 's/^fki: xnu-cons] //p')"
    echo "  console input:  echo '<cmd>' > $EFF_CONSOLE"
    echo "  HID input:      python3 ${INPUT_PY:-tools/hosted/xnu-input.py} --file $EFF_INPUT --screen ${FB_WIDTH}x${FB_HEIGHT} ..."
    if [ "$EFF_FB" = "/dev/xnu-fb" ]; then
      echo "  screenshot:     python3 ${FB2PNG_PY:-tools/hosted/fb2png.py} /dev/xnu-fb screen.png"
    else
      echo "  screenshot:     python3 ${FB2PNG_PY:-tools/hosted/fb2png.py} $EFF_FB $FB_WIDTH $FB_HEIGHT screen.png"
    fi
    echo "  stop:           $0 stop"
  fi
fi

[ "$WAIT" = 1 ] || exit 0

collect() {
  local LOGDIR=/var/log/xnulinux LOG
  if [ -d /sys/module/xnu ]; then
    sudo rmmod xnu 2>/dev/null || [ ! -d /sys/module/xnu ] || echo "xnu.ko did not unload" >&2
  fi
  gpu_stop
  nmi_watchdog_back
  cpuidle_back
  irqs_back
  sudo mkdir -p "$LOGDIR"
  LOG=$LOGDIR/x86-run-$(date -d @"$START" +%Y%m%d-%H%M%S).log
  { cat /var/tmp/xnu-x86-insmod.log; sudo journalctl -k -q -o short-monotonic --no-pager --since @"$START" | grep -a "fki:" || true; } |
    sudo tee "$LOG" >/dev/null
  ls -1t "$LOGDIR"/x86-run-*.log | tail -n +21 | xargs -r sudo rm -f
  said() { grep -av "fki: xnu-cons]" "$LOG" | grep -ac "$1" >/dev/null; }
  if said "XNU panic"; then echo "hosted macOS panicked: $LOG" >&2; return 2; fi
  if said "xnu: hosted system halted"; then echo "hosted macOS shut down cleanly: $LOG"; return 0; fi
  if said "xnu: hosted system asked for restart"; then echo "hosted macOS requested a restart: $LOG"; return 4; fi
  if [ "${1:-}" = "stopped" ] || said "run stopped by the host"; then echo "hosted macOS stopped: $LOG"; return 0; fi
  echo "hosted macOS run ended: $LOG" >&2
  return 3
}

trap 'while pgrep -f "insmod (.*/)?xnu\.ko" >/dev/null; do sleep 1; done; collect stopped; exit $?' TERM INT
while pgrep -f "insmod (.*/)?xnu\.ko" >/dev/null; do sleep 2 & wait $!; done
collect
exit $?
