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
export PATH="/usr/sbin:/sbin:$PATH"

ROOT=$(cd "$(dirname "$0")/.." && pwd)
_ENV_CARVE_BASE=${CARVE_BASE:-}
_ENV_CARVE_MB=${CARVE_MB:-}
[ -f /etc/xnulinux-x86.conf ] && . /etc/xnulinux-x86.conf

KC=${KC:-$ROOT/build/macos26-intel/kc-x86_64.bin}
ROOTFS=${ROOTFS:-$ROOT/build/macos26-intel/macos26-root.hfs}
ROOT_UUID=${ROOT_UUID:-}
BOOT_UUID=${BOOT_UUID:-}
PREBOOT_UUID=${PREBOOT_UUID:-}
DATA_UUID=${DATA_UUID:-}
VOLUME_GROUP_UUID=${VOLUME_GROUP_UUID:-}
APFS_LAYOUT=${APFS_LAYOUT:-}
TRUSTCACHE=${TRUSTCACHE:-$ROOT/build/macos26-intel/macos26-os.tc}
DATA_DISK=${DATA_DISK:-}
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
DRM_KIOSK_BIN="$ROOT/build/tools/xnu-drm-kiosk"
AUDIOD_BIN="$ROOT/build/tools/xnu-audiod"
CLIPD_BIN="$ROOT/build/tools/xnu-clipd"
EXTDISK_BIN="$ROOT/build/tools/xnu-extdisk"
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
if [ -z "$ROOT_UUID" ] && [ -r "$ROOTFS" ] && [ -f "$ROOT/scripts/apfs-probe.py" ]; then
  if _apfs_out=$(python3 "$ROOT/scripts/apfs-probe.py" "$ROOTFS" 2>/dev/null); then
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
  cmdline=$(cat /proc/cmdline 2>/dev/null || true)
  grep -qiE "memmap=${CARVE_MB}M\\\$(${CARVE_BASE})" <<< "$cmdline"
}

gpu_stop() {
  sudo systemctl stop xnu-drm-kiosk xnu-audiod xnu-clipd xnu-shared xnudrmd xnudrm-server 2>/dev/null || true
  if [ -n "${XM2V_SOCK:-}" ] && [ "$XM2V_SOCK" != "tcp" ]; then
    sudo rm -f "$XM2V_SOCK" 2>/dev/null || true
  fi
}

start_share_unit() {
  local dir="$1" ro="${2:-0}" bind="$SHARE_BIND"
  [ -d "$dir" ] || { echo "x86-boot: SHARE_DIR not found: $dir" >&2; return 1; }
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
    python3 "$ROOT/tools/hosted/xnu-shared.py" "${args[@]}"
  echo "share: exposing $dir -> http://$bind:$SHARE_PORT/ (Finder /Volumes/Linux, ro=$ro, unit: xnu-shared)"
}

build_clipd() {
  local src="$ROOT/tools/hosted/xnu-clipd.c"
  mkdir -p "$(dirname "$CLIPD_BIN")"
  if [ ! -x "$CLIPD_BIN" ] || [ "$src" -nt "$CLIPD_BIN" ] || [ "$ROOT/tools/hosted/xnu_clip_shm.h" -nt "$CLIPD_BIN" ]; then
    cc -O2 -Wall -Wextra -Werror -I"$ROOT/tools/hosted" "$src" -o "$CLIPD_BIN"
  fi
}

build_extdisk() {
  local src="$ROOT/tools/hosted/xnu-extdisk.c"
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
  mkdir -p "$(dirname "$DRM_KIOSK_BIN")"
  if [ ! -x "$DRM_KIOSK_BIN" ] || [ "$src" -nt "$DRM_KIOSK_BIN" ]; then
    local cflags libs
    cflags=$(pkg-config --cflags libdrm 2>/dev/null || echo "-I/usr/include/libdrm")
    libs=$(pkg-config --libs libdrm 2>/dev/null || echo "-ldrm")
    cc -O2 -Wall -Wextra -Werror $cflags "$src" $libs -o "$DRM_KIOSK_BIN"
  fi
}

resolve_display_geometry() {
  local want_probe=0
  if [ "$DISPLAY_MODE" = "drm" ] || [ "$FB_WIDTH" = "auto" ] || [ "$FB_HEIGHT" = "auto" ] || [ "$FB_HZ" = "auto" ]; then
    want_probe=1
  fi
  if [ "$want_probe" = 1 ]; then
    build_drm_kiosk
    local probe_out args=()
    [ -n "$DRM_CARD" ] && args+=(--card "$DRM_CARD")
    [ -n "$DRM_CONNECTOR" ] && args+=(--connector "$DRM_CONNECTOR")
    [ -n "$DRM_MODE" ] && args+=(--mode "$DRM_MODE")
    if ! probe_out=$("$DRM_KIOSK_BIN" --probe "${args[@]}"); then
      echo "x86-boot: failed to probe DRM display (connect a monitor or set DISPLAY_MODE=viewer)" >&2
      exit 1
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

pick_vk_icd() {
  if [ -n "${VK_ICD:-}" ]; then
    [ -r "$VK_ICD" ] && { echo "$VK_ICD"; return 0; }
    return 1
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
  if [ "$has_amd" = 1 ] && [ -r /usr/share/vulkan/icd.d/radeon_icd.json ]; then
    echo /usr/share/vulkan/icd.d/radeon_icd.json; return 0
  fi
  if [ "$has_nv" = 1 ]; then
    for f in /usr/share/vulkan/icd.d/nvidia_icd.json /etc/vulkan/icd.d/nvidia_icd.json /usr/share/vulkan/icd.d/nouveau_icd.json; do
      [ -r "$f" ] && { echo "$f"; return 0; }
    done
  fi
  if [ "$has_intel" = 1 ] && [ -r /usr/share/vulkan/icd.d/intel_icd.json ]; then
    echo /usr/share/vulkan/icd.d/intel_icd.json; return 0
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
    elif [ -x "$ROOT/gpu/xnu-m2v-remote/xm2v-server" ] && pick_vk_icd >/dev/null 2>&1; then
      echo "local-vk"
    else
      echo "off"
    fi
  else
    echo "$GPU"
  fi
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
  local want_mb="$1" want_base="${2:-}"
  sudo cat /proc/iomem | python3 -c "
import re, sys

want_mb = int(sys.argv[1])
want_len = want_mb << 20
want_base_s = sys.argv[2]
ram = []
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
        ram.append((lo, hi))
    else:
        other.append((lo, hi, name))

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
" "$want_mb" "$want_base"
}

install_grub() {
  local kver root_uuid base mb grub_file=/etc/grub.d/42_xnulinux conf_file=/etc/xnulinux-x86.conf
  [ "$(uname -m)" = "x86_64" ] || { echo "x86-boot: install-grub requires x86_64 Linux" >&2; exit 1; }
  [ -d /etc/grub.d ] && command -v update-grub >/dev/null || { echo "x86-boot: GRUB2 (update-grub) not found" >&2; exit 1; }
  kver=$(uname -r)
  [ -r "/boot/vmlinuz-$kver" ] && [ -r "/boot/initrd.img-$kver" ] || {
    echo "x86-boot: missing /boot/vmlinuz-$kver or /boot/initrd.img-$kver" >&2
    exit 1
  }
  root_uuid=$(findmnt -no UUID /)
  [ -n "$root_uuid" ] || { echo "x86-boot: could not determine root filesystem UUID" >&2; exit 1; }

  mb=${_ENV_CARVE_MB:-$CARVE_MB}
  echo "=== Inspecting /proc/iomem for a ${mb} MiB contiguous DRAM carve-out ==="
  sudo grep -E '^[0-9a-fA-F]+-[0-9a-fA-F]+ : System RAM$' /proc/iomem | sed 's/^/  /'
  base=$(pick_carve_base "$mb" "$_ENV_CARVE_BASE")
  echo "  Selected carve-out: ${mb} MiB at ${base}"

  sudo tee "$conf_file" >/dev/null <<EOF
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
  echo "Wrote $conf_file"

  local extra_opts=""
  if grep -qw "la57" /proc/cpuinfo 2>/dev/null; then
    extra_opts="no5lvl "
  fi

  sudo tee "$grub_file" >/dev/null <<EOF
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
menuentry 'Debian GNU/Linux (xnulinux x86_64, Linux \${KVER})' --class debian --class gnu-linux --class gnu --class os \\\$menuentry_id_option 'xnulinux-x86_64-\${KVER}' {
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
  sudo chmod 0755 "$grub_file"
  echo "Wrote $grub_file"

  echo "=== Running update-grub ==="
  sudo update-grub

  echo "=== Verifying generated GRUB entry in /boot/grub/grub.cfg ==="
  sudo awk "/'xnulinux-x86_64-$kver'/{flag=1} flag{print} /^\}/{if(flag){exit}}" /boot/grub/grub.cfg
  if ! sudo grep -qF "'memmap=${mb}M\$${base}'" /boot/grub/grub.cfg; then
    echo "x86-boot: ERROR: expected 'memmap=${mb}M\$${base}' not found in /boot/grub/grub.cfg" >&2
    exit 1
  fi
  echo ""
  echo "=== Standalone GRUB entry installed (default Debian entry untouched) ==="
  echo "  1. Arm one-shot boot (next reboot only; auto-reverts to default Debian after):"
  echo "       scripts/x86-boot.sh boot-once && sudo reboot"
  echo "     (Or select 'Debian GNU/Linux (xnulinux x86_64, Linux $kver)' manually in GRUB.)"
  echo "  2. After reboot, verify with: scripts/x86-boot.sh check"
  echo "  3. Boot macOS 26.7.3 natively: scripts/x86-boot.sh"
  echo "  4. To remove this entry later: scripts/x86-boot.sh remove-grub"
}

boot_once() {
  local kver entry_id
  kver=$(uname -r)
  entry_id="xnulinux-x86_64-$kver"
  sudo grep -qF "'$entry_id'" /boot/grub/grub.cfg || {
    echo "x86-boot: GRUB entry '$entry_id' not found in /boot/grub/grub.cfg (run 'scripts/x86-boot.sh install-grub' first)" >&2
    exit 1
  }
  sudo /usr/sbin/grub-reboot "$entry_id"
  echo "Armed one-shot GRUB boot entry:"
  grub-editenv /boot/grub/grubenv list
  echo "Next reboot will boot '$entry_id' once, then automatically revert to default Debian."
}

remove_grub() {
  sudo /usr/sbin/grub-reboot "" 2>/dev/null || true
  sudo rm -f /etc/grub.d/42_xnulinux /etc/xnulinux-x86.conf
  sudo update-grub
  echo "Removed /etc/grub.d/42_xnulinux and /etc/xnulinux-x86.conf"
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
  if [ -d "/lib/modules/$(uname -r)/build" ]; then
    echo "  [OK]   kernel headers: /lib/modules/$(uname -r)/build"
  else
    echo "  [FAIL] missing kernel headers: /lib/modules/$(uname -r)/build" >&2
    ok=0
  fi
  if secure_boot_enabled; then
    if [ -x "/lib/modules/$(uname -r)/build/scripts/sign-file" ] && [ -r "$MOK_CERT" ] && \
       command -v mokutil >/dev/null && { mokutil --test-key "$MOK_CERT" 2>&1 || true; } | grep -q "is already enrolled"; then
      echo "  [OK]   SecureBoot: enabled (enrolled MOK $MOK_CERT; fki.ko/xnu.ko will be signed)"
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
    if [ -r "$TRUSTCACHE" ] && [ -d "$ROOT/build/macos26-intel/XnuCpuMetal.bundle" ] && [ -f "$ROOT/scripts/x86-trustcache.py" ]; then
      local tc_targets=("$ROOT/build/macos26-intel/XnuCpuMetal.bundle")
      [ -d "$ROOT/build/macos26-intel/XnuAudio.driver" ] && tc_targets+=("$ROOT/build/macos26-intel/XnuAudio.driver")
      [ -f "$ROOT/build/macos26-intel/xnu-clip-agent" ] && tc_targets+=("$ROOT/build/macos26-intel/xnu-clip-agent")
      [ -d "$ROOT/build/macos26-intel/XnuHostBar.app" ] && tc_targets+=("$ROOT/build/macos26-intel/XnuHostBar.app")
      if python3 "$ROOT/scripts/x86-trustcache.py" verify --tc "$TRUSTCACHE" "${tc_targets[@]}" >/dev/null 2>&1; then
        echo "  [OK]   TrustCache: all local guest binaries signed and registered in $(basename "$TRUSTCACHE")"
      else
        echo "  [WARN] TrustCache: local guest binaries are unsigned or out of sync with $TRUSTCACHE (run scripts/x86-build-metal-bundle.sh)" >&2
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
    if [ -x "$ROOT/gpu/xnu-m2v-remote/xm2v-server" ] && icd=$(pick_vk_icd); then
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
      echo "  [FAIL] GPU=local-vk requires gpu/xnu-m2v-remote/xm2v-server and a Vulkan ICD" >&2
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
    echo "  [OK]   GPU=off (framebuffer only; build gpu/xnu-m2v-remote/xm2v-server for Metal)"
  else
    echo "  [FAIL] unsupported GPU=$GPU (use auto, local-vk, remote, or off)" >&2
    ok=0
  fi
  [ "$ok" = 1 ] && echo "=== Host ready for scripts/x86-boot.sh ===" || return 1
}

if [ "${1:-}" = "check" ]; then
  check_host
  exit $?
fi

if [ "${1:-}" = "drm-probe" ]; then
  build_drm_kiosk
  args=()
  [ -n "$DRM_CARD" ] && args+=(--card "$DRM_CARD")
  [ -n "$DRM_CONNECTOR" ] && args+=(--connector "$DRM_CONNECTOR")
  [ -n "$DRM_MODE" ] && args+=(--mode "$DRM_MODE")
  exec "$DRM_KIOSK_BIN" --probe "${args[@]}"
fi

if [ "${1:-}" = "drm-attach" ]; then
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
  build_extdisk
  exec sudo "$EXTDISK_BIN" attach "$@"
fi

if [ "${1:-}" = "disk-detach" ]; then
  build_extdisk
  exec sudo "$EXTDISK_BIN" detach
fi

if [ "${1:-}" = "disk-status" ]; then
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
  if [ ! -d /sys/module/xnu ]; then
    gpu_stop
    nmi_watchdog_back
    cpuidle_back
    irqs_back
    echo "no hosted x86_64 system is running"
    exit 0
  fi
  STOP_CONS="$CONSOLE_IN"
  [ -w /dev/xnu-console ] && STOP_CONS="/dev/xnu-console"
  if [ -w "$STOP_CONS" ]; then
    printf 'sync; halt -q\n' >> "$STOP_CONS"
    for _ in $(seq 1 25); do
      pgrep -f "insmod xnu-ko/xnu.ko" >/dev/null || break
      sleep 0.2
    done
  fi
  if pgrep -f "insmod xnu-ko/xnu.ko" >/dev/null && [ -e /sys/module/xnu/parameters/stop_run ]; then
    echo 1 | sudo tee /sys/module/xnu/parameters/stop_run >/dev/null
  fi
  for _ in $(seq 1 300); do
    pgrep -f "insmod xnu-ko/xnu.ko" >/dev/null || break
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
  echo "hosted x86_64 system stopped"
  exit 0
fi

WAIT=0
[ "${1:-}" = "--wait" ] && WAIT=1

[ "$(uname -m)" = "x86_64" ] || { echo "x86-boot: must run on x86_64 Linux" >&2; exit 1; }
[ ! -d /sys/module/xnu ] || { echo "x86-boot: xnu.ko is already loaded (run 'scripts/x86-boot.sh stop' first)" >&2; exit 1; }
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
  log=$(make -s -C "$KDIR" M="$ROOT/$1" ${2:-} modules 2>&1) || {
    { echo "$log" | grep -iE "error|\*\*\*" || echo "$log" | tail -10; } | head -25 >&2
    exit 1
  }
}
echo "=== Building fki.ko and xnu.ko for $(uname -r) ==="
build_mod fki-ko
build_mod xnu-ko "KBUILD_EXTRA_SYMBOLS=$ROOT/fki-ko/Module.symvers"
if [ "$SIGN_MODULES" = "1" ] || { [ "$SIGN_MODULES" = "auto" ] && secure_boot_enabled; }; then
  echo "=== Signing fki.ko and xnu.ko with MOK ($MOK_CERT) ==="
  sign_mod "$ROOT/fki-ko/fki.ko"
  sign_mod "$ROOT/xnu-ko/xnu.ko"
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

# Load or reload fki.ko (use static memmap= carve-out if active, else paged fki_pmem)
FKI_CARVE_ARGS=""
if host_has_memmap; then
  FKI_CARVE_ARGS="carve_base=$CARVE_BASE carve_mb=$CARVE_MB"
fi
FKI_SHA=$(sha256sum fki-ko/fki.ko | awk '{print $1}')
FKI_STAMP="$FKI_SHA:${FKI_CARVE_ARGS}:${FKI_ARGS:-}"
if [ ! -d /sys/module/fki ] || [ "$(cat /run/xnu-x86-fki.stamp 2>/dev/null || true)" != "$FKI_STAMP" ]; then
  [ ! -d /sys/module/fki ] || sudo rmmod fki
  sudo insmod fki-ko/fki.ko $FKI_CARVE_ARGS ${FKI_ARGS:-}
  echo "$FKI_STAMP" | sudo tee /run/xnu-x86-fki.stamp >/dev/null
fi
nmi_watchdog_off

if [ "$NET" != "off" ]; then
  NET_BRIDGE="$NET_BRIDGE" bash scripts/vm-net-up.sh
fi

# Host communication files (world-readable FB / writable input so unprivileged xnu-viewer.py works)
sudo truncate -s 0 "$CONSOLE_IN" "$INPUT_IN" "$FB_DUMP" /var/tmp/xnu-x86-insmod.log
sudo chmod 0666 "$CONSOLE_IN" "$INPUT_IN" /var/tmp/xnu-x86-insmod.log
sudo chmod 0644 "$FB_DUMP"
[ -f "$KEYSTORE" ] || sudo truncate -s 1M "$KEYSTORE"
[ -f "$NVRAM" ] || sudo truncate -s 64K "$NVRAM"

# Pre-flight HFS+ dirty-bit check so an abrupt reset never blocks macOS root mount.
if [ -z "$ROOT_UUID" ] && [ "$FSCK_AUTO" = "1" ]; then
  . "$ROOT/scripts/x86-hfs.sh"
  FSCK_BIN=$(command -v fsck.hfsplus || true)
  [ -n "$FSCK_BIN" ] || [ ! -x "$ROOT/build/tools/root/usr/sbin/fsck.hfsplus" ] || FSCK_BIN="$ROOT/build/tools/root/usr/sbin/fsck.hfsplus"
  if [ -n "$FSCK_BIN" ] && { hfs_is_dirty "$ROOTFS" || ! "$FSCK_BIN" -n "$ROOTFS" >/dev/null 2>&1; }; then
    echo "=== Repairing dirty HFS+ rootfs ($ROOTFS) with $(basename "$FSCK_BIN") -fy ==="
    "$FSCK_BIN" -fy "$ROOTFS" >/dev/null 2>&1 || true
  fi
fi

# Move Linux device IRQs off XNU's CPUs (0..CPUS-1) and disable deep C-states on them
NCPU=$(nproc --all)
HOSTCPUS=""
if [ "$NCPU" -gt "$CPUS" ]; then
  HOSTCPUS="${CPUS}-$((NCPU - 1))"
  MASK=$(python3 -c "
m = ((1 << $NCPU) - 1) & ~((1 << $CPUS) - 1)
h = format(m, 'x')
print(','.join(reversed([h[max(i - 8, 0):i] for i in range(len(h), 0, -8)])))
")
  if [ ! -s /run/xnu-x86-irq-affinity ]; then
    for f in /proc/irq/default_smp_affinity /proc/irq/*/smp_affinity; do
      [ -r "$f" ] && echo "$f $(cat "$f" 2>/dev/null)"
    done | sudo tee /run/xnu-x86-irq-affinity >/dev/null
  fi
  echo "$MASK" | sudo tee /proc/irq/default_smp_affinity >/dev/null 2>&1 || true
  for f in /proc/irq/*/smp_affinity; do
    echo "$MASK" | sudo tee "$f" >/dev/null 2>&1 || true
  done
fi
for c in $(seq 0 $((CPUS - 1))); do
  for f in /sys/devices/system/cpu/cpu"$c"/cpuidle/state[1-9]*/disable; do
    [ -e "$f" ] && echo 1 | sudo tee "$f" >/dev/null 2>&1 || true
  done
done

# Start Metal/Vulkan GPU bridge BEFORE insmod xnu.ko when GPU=local-vk or GPU=remote
gpu_stop
sudo systemctl reset-failed xnudrmd xnudrm-server 2>/dev/null || true
EFF_GPU=$(resolve_gpu_mode)
RELAY_ARGS=()
ICD=""
if [ "$EFF_GPU" = "local-vk" ]; then
  [ -x "$ROOT/gpu/xnu-m2v-remote/xm2v-server" ] || {
    echo "gpu: missing $ROOT/gpu/xnu-m2v-remote/xm2v-server" >&2
    cpuidle_back; irqs_back; exit 1
  }
  ICD=$(pick_vk_icd) || {
    echo "gpu: no host Vulkan ICD found (set VK_ICD=... or GPU=off)" >&2
    cpuidle_back; irqs_back; exit 1
  }
  sudo mkdir -p "$M2V_CACHE_DIR"
  if [ -n "$XM2V_SOCK" ] && [ "$XM2V_SOCK" != "tcp" ]; then
    SRV_ADDR="unix:${XM2V_SOCK}"
    RELAY_ARGS=("unix:${XM2V_SOCK}")
  else
    SRV_ADDR="127.0.0.1:${XM2V_PORT}"
    RELAY_ARGS=("127.0.0.1" "$XM2V_PORT")
  fi
  sudo systemd-run -q --unit xnudrm-server --collect ${HOSTCPUS:+-p CPUAffinity="$HOSTCPUS"} \
    "$ROOT/gpu/xnu-m2v-remote/xm2v-server" "$SRV_ADDR" libvulkan.so.1 "$ICD" "$M2V_CACHE_DIR"
  SRV_READY=0
  SRV_INV=$(systemctl show -p InvocationID --value xnudrm-server 2>/dev/null || true)
  for _ in $(seq 1 50); do
    if [ -n "$SRV_INV" ] && sudo journalctl _SYSTEMD_INVOCATION_ID="$SRV_INV" -q --no-pager 2>/dev/null | grep -q "xm2v-server:"; then
      SRV_READY=1
      break
    fi
    SRV_STATE=$(systemctl show -p ActiveState --value xnudrm-server 2>/dev/null || true)
    [ "$SRV_STATE" = "active" ] || [ "$SRV_STATE" = "activating" ] || break
    sleep 0.1
  done
  if [ "$SRV_READY" != 1 ]; then
    echo "gpu: xm2v-server did not start (journalctl -u xnudrm-server)" >&2
    gpu_stop; cpuidle_back; irqs_back; exit 1
  fi
elif [ "$EFF_GPU" = "remote" ]; then
  : "${GPU_REMOTE:?GPU=remote needs GPU_REMOTE=host:port or unix:/path (the machine running xm2v-server)}"
  if [[ "$GPU_REMOTE" == unix:* ]]; then
    RELAY_ARGS=("$GPU_REMOTE")
  else
    RELAY_ARGS=("${GPU_REMOTE%:*}" "${GPU_REMOTE##*:}")
  fi
elif [ "$EFF_GPU" != "off" ]; then
  echo "x86-boot: unsupported GPU=$GPU (use auto, local-vk, remote, or off)" >&2
  cpuidle_back; irqs_back; exit 1
fi

if [ "${#RELAY_ARGS[@]}" -gt 0 ]; then
  [ -x "$ROOT/gpu/xnu-m2v-remote/xm2v-relay" ] || bash gpu/xnu-m2v-remote/build.sh relay
  sudo systemd-run -q --unit xnudrmd --collect ${HOSTCPUS:+-p CPUAffinity="$HOSTCPUS"} \
    "$ROOT/gpu/xnu-m2v-remote/xm2v-relay" "${RELAY_ARGS[@]}"
  DRM_READY=0
  DRM_INV=$(systemctl show -p InvocationID --value xnudrmd 2>/dev/null || true)
  for _ in $(seq 1 50); do
    if [ -n "$DRM_INV" ] && sudo journalctl _SYSTEMD_INVOCATION_ID="$DRM_INV" -q --no-pager 2>/dev/null | grep -q "xm2v-relay: serving"; then
      DRM_READY=1
      break
    fi
    DRM_STATE=$(systemctl show -p ActiveState --value xnudrmd 2>/dev/null || true)
    [ "$DRM_STATE" = "active" ] || [ "$DRM_STATE" = "activating" ] || break
    sleep 0.1
  done
  if [ "$DRM_READY" != 1 ]; then
    echo "gpu: xm2v-relay did not start (journalctl -u xnudrmd)" >&2
    gpu_stop; cpuidle_back; irqs_back; exit 1
  fi
  if [ "$EFF_GPU" = "local-vk" ]; then
    echo "gpu: local Vulkan Metal acceleration ready ($SRV_ADDR, ICD=$(basename "$ICD"), cache=$M2V_CACHE_DIR, units: xnudrm-server + xnudrmd)"
  else
    echo "gpu: remote renderer $GPU_REMOTE (xm2v-relay: journalctl -u xnudrmd)"
  fi
  BOOT_ARGS="$BOOT_ARGS xm2v-remote=1"
fi

DISK_ARGS=""
if [ -n "$ROOT_UUID" ]; then
  DISK_ARGS="disk=$ROOTFS root_uuid=$ROOT_UUID"
  [ -n "$BOOT_UUID" ] && DISK_ARGS="$DISK_ARGS boot_uuid=$BOOT_UUID"
  [ -n "$PREBOOT_UUID" ] && DISK_ARGS="$DISK_ARGS preboot_uuid=$PREBOOT_UUID"
else
  DISK_ARGS="hostdisk=$ROOTFS hostdisk_rw=1"
  [ -n "$DATA_DISK" ] && DISK_ARGS="$DISK_ARGS disk=$DATA_DISK"
fi
resolve_display_geometry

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
    auto) ;;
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
ID_ARGS=(model="$MAC_MODEL" serial="$MAC_SERIAL")
[ -n "$MAC_SYSTEM_ID" ] && ID_ARGS+=(system_id="$MAC_SYSTEM_ID")
[ -n "$GPU_MODEL" ] && ID_ARGS+=(gpu_model="$GPU_MODEL")
[ -n "$GPU_VENDOR" ] && [ "$GPU_VENDOR" != "0" ] && ID_ARGS+=(gpu_vendor="$GPU_VENDOR")
[ -n "$GPU_VRAM_MB" ] && [ "$GPU_VRAM_MB" != "0" ] && ID_ARGS+=(gpu_vram_mb="$GPU_VRAM_MB")

PMEM_ARGS=(ram_init_mb="$RAM_INIT_MB" ram_min_mb="$RAM_MIN_MB" host_reserve_mb="$HOST_RESERVE_MB")
case "$PAGED_MEM" in
  1|on|true) PMEM_ARGS+=(paged_mem=1) ;;
  0|off|false) PMEM_ARGS+=(paged_mem=0) ;;
esac

START=$(date +%s)
sudo setsid nohup insmod xnu-ko/xnu.ko mode=4 image=xnu/kc-x86_64.bin \
  ram_mb="$RAM_MB" "${PMEM_ARGS[@]}" cpus="$CPUS" idle_max=0 \
  $DISK_ARGS $TC_ARG \
  console_in="$CONSOLE_IN" input_in="$INPUT_IN" keystore="$KEYSTORE" nvram="$NVRAM" \
  "${ID_ARGS[@]}" $FB_ARGS \
  boot_args="$BOOT_ARGS" \
  $XNU_ARGS \
  > /var/tmp/xnu-x86-insmod.log 2>&1 < /dev/null &
sleep 3

if ! pgrep -f "insmod xnu-ko/xnu.ko" >/dev/null && [ ! -d /sys/module/xnu ]; then
  echo "xnu.ko failed to load: $(cat /var/tmp/xnu-x86-insmod.log)" >&2
  sudo dmesg | grep -a "fki:" | tail -10 >&2 || true
  if [ "$WAIT" = 0 ]; then
    gpu_stop
    cpuidle_back
    irqs_back
    exit 1
  fi
else
  if [ "$AUDIO" != "off" ]; then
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

  EFF_INPUT="$INPUT_IN"
  [ -z "$_USER_INPUT_IN" ] && [ -e /dev/xnu-input ] && EFF_INPUT="/dev/xnu-input"
  EFF_CONSOLE="$CONSOLE_IN"
  [ -z "$_USER_CONSOLE_IN" ] && [ -e /dev/xnu-console ] && EFF_CONSOLE="/dev/xnu-console"
  if [ "$DISPLAY_MODE" = "drm" ]; then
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
    echo "hosted macOS 26.x (x86_64, $CPUS CPUs, ${RAM_MB} MiB, GPU=$EFF_GPU, SMC=${SMC_EFFECTIVE:-none}, DRM ${FB_WIDTH}x${FB_HEIGHT}@${FB_HZ}Hz hidpi=$FB_HIDPI) booting:"
    echo "  DRM kiosk unit: journalctl -u xnu-drm-kiosk (Ctrl+Alt+Backspace or Ctrl+Alt+F12 to exit fullscreen)"
    echo "  re-attach DRM:  scripts/x86-boot.sh drm-attach"
    echo "  console output: cat /dev/xnu-console  (or: sudo journalctl -k -f -o cat | sed -un 's/^fki: xnu-cons] //p')"
    echo "  console input:  echo '<cmd>' > $EFF_CONSOLE"
    echo "  stop:           scripts/x86-boot.sh stop"
  else
    EFF_FB="/dev/xnu-fb"
    [ "$FB_DUMP_MS" -gt 0 ] && [ -n "$FB_DUMP" ] && EFF_FB="$FB_DUMP"
    echo "hosted macOS 26.x (x86_64, $CPUS CPUs, ${RAM_MB} MiB, GPU=$EFF_GPU${GPU_MODEL:+ [$GPU_MODEL]}, SMC=${SMC_EFFECTIVE:-none}) booting:"
    echo "  live desktop:   python3 tools/hosted/xnu-viewer.py --fb $EFF_FB --input $EFF_INPUT --width $FB_WIDTH --height $FB_HEIGHT"
    echo "  DRM fullscreen: scripts/x86-boot.sh drm-attach"
    echo "  console output: cat /dev/xnu-console  (or: sudo journalctl -k -f -o cat | sed -un 's/^fki: xnu-cons] //p')"
    echo "  console input:  echo '<cmd>' > $EFF_CONSOLE"
    echo "  HID input:      python3 tools/hosted/xnu-input.py --file $EFF_INPUT --screen ${FB_WIDTH}x${FB_HEIGHT} ..."
    if [ "$EFF_FB" = "/dev/xnu-fb" ]; then
      echo "  screenshot:     python3 tools/hosted/fb2png.py /dev/xnu-fb screen.png"
    else
      echo "  screenshot:     python3 tools/hosted/fb2png.py $EFF_FB $FB_WIDTH $FB_HEIGHT screen.png"
    fi
    echo "  stop:           scripts/x86-boot.sh stop"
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

trap 'while pgrep -f "insmod xnu-ko/xnu.ko" >/dev/null; do sleep 1; done; collect stopped; exit $?' TERM INT
while pgrep -f "insmod xnu-ko/xnu.ko" >/dev/null; do sleep 2 & wait $!; done
collect
exit $?
