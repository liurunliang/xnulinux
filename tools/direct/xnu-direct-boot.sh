#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# xnulinux x86_64 Direct-Boot Appliance Supervisor (Phase 2A: unified xnud).
#
# Runs as ExecStart of xnulinux-direct.service on tty1 with zero desktop
# environment and zero runtime kernel-module compilation:
#   1. Auto-detects CPU reservation, RAM sizing (paged discontiguous 4 KiB
#      fki_pmem + dynamic ballooning by default, or legacy static memmap=),
#      laptop/desktop/Intel Mac SMBIOS, AppleSMC (PMIO/T2/fake), APFS UUIDs,
#      DRM display, Vulkan ICD, and ALSA audio.
#   2. Loads prebuilt fki.ko + xnu.ko and runs a single unified C device proxy
#      daemon (xnud) handling DRM/KMS + display hotplug, evdev HID + hotplug,
#      ALSA audio + card hotplug, automatic USB disk hotplug, power telemetry,
#      and the non-blocking GPU hostcall relay supervising isolated xm2v-server.
#   3. Monitors xnu.ko and xnud with wait -n -p + SIGUSR1 (zero polling):
#      - macOS Shutdown (LINUX64_CALL_HALT 0) -> sync & physical poweroff
#      - macOS Restart  (LINUX64_CALL_HALT 1) -> sync & physical reboot
#      - Escape hotkey  (Ctrl+Alt+F12 / Backspace) -> xnud suspends DRM/input
#        (keeping GPU/audio/USB live) and signals SIGUSR1 -> tty1 Control/Rescue menu
#      - Panic / early load failure / FB timeout -> tty1 Rescue menu with logs
#
# Subcommands:
#   xnu-direct-boot.sh          Run direct-boot supervisor loop (default)
#   xnu-direct-boot.sh plan     Print resolved hardware/boot plan and exit
#   xnu-direct-boot.sh stop     Cleanly stop running guest & host helpers
set -euo pipefail
export PATH="$PATH:/usr/local/sbin:/usr/local/bin:/usr/sbin:/sbin"

LIBEXEC_DIR=${LIBEXEC_DIR:-$(cd "$(dirname "$0")" && pwd)}
DIRECT_CONF=${DIRECT_CONF:-/etc/xnulinux-direct.conf}
PROC_ROOT=${PROC_ROOT:-/proc}
SYSFS_ROOT=${SYSFS_ROOT:-/sys}
DEV_ROOT=${DEV_ROOT:-/dev}
RUN_DIR=${RUN_DIR:-/run/xnulinux-direct}
LOG_DIR=${LOG_DIR:-/var/log/xnulinux}
FIRMWARE_DIR=${FIRMWARE_DIR:-/lib/firmware}
KVER=${KVER:-$(uname -r)}
MOD_DIR=${MOD_DIR:-/lib/modules/$KVER/extra/xnulinux}
DIRECT_TTY=${DIRECT_TTY:-/dev/tty1}

[ -r "$DIRECT_CONF" ] && . "$DIRECT_CONF"

KC=${KC:-$FIRMWARE_DIR/xnu/kc-x86_64.bin}
TRUSTCACHE=${TRUSTCACHE:-$FIRMWARE_DIR/xnu/macos26-os.tc}
ROOTFS=${ROOTFS:-/var/lib/xnulinux/macos26-root.apfs}
DATA_DISK=${DATA_DISK:-}
ROOT_UUID=${ROOT_UUID:-}
BOOT_UUID=${BOOT_UUID:-}
PREBOOT_UUID=${PREBOOT_UUID:-}
DATA_UUID=${DATA_UUID:-}
VOLUME_GROUP_UUID=${VOLUME_GROUP_UUID:-}
APFS_LAYOUT=${APFS_LAYOUT:-}

CPUS=${CPUS:-auto}
RAM_MB=${RAM_MB:-auto}
RAM_INIT_MB=${RAM_INIT_MB:-}
RAM_MIN_MB=${RAM_MIN_MB:-}
HOST_RESERVE_MB=${HOST_RESERVE_MB:-}
CARVE_BASE=${CARVE_BASE:-}
CARVE_MB=${CARVE_MB:-0}
FKI_ARGS=${FKI_ARGS:-}
XNU_ARGS=${XNU_ARGS:-}
_USER_BOOT_ARGS=${BOOT_ARGS:-}
BOOT_ARGS=${BOOT_ARGS:-}

AMFI=${AMFI:-on}
SIP=${SIP:-auto}
XNU_SMC_MODE=${XNU_SMC_MODE:-auto}
XNU_SMC_MMIO=${XNU_SMC_MMIO:-}
MAC_MODEL=${MAC_MODEL:-auto}
MAC_SERIAL=${MAC_SERIAL:-auto}
MAC_SYSTEM_ID=${MAC_SYSTEM_ID:-auto}

DRM_CARD=${DRM_CARD:-}
DRM_CONNECTOR=${DRM_CONNECTOR:-}
DRM_MODE=${DRM_MODE:-}
DRM_PROBE_SLEEP=${DRM_PROBE_SLEEP:-0.5}
DRM_REL_MOUSE=${DRM_REL_MOUSE:-0}
DRM_NATURAL_SCROLL=${DRM_NATURAL_SCROLL:-1}
FB_WIDTH=${FB_WIDTH:-auto}
FB_HEIGHT=${FB_HEIGHT:-auto}
FB_HZ=${FB_HZ:-auto}
FB_HIDPI=${FB_HIDPI:-auto}
FB_MM_W=${FB_MM_W:-0}
FB_MM_H=${FB_MM_H:-0}
FB_TIMEOUT=${FB_TIMEOUT:-35}

GPU=${GPU:-auto}
VK_ICD=${VK_ICD:-}
XM2V_SOCK=${XM2V_SOCK:-/run/xnu-m2v.sock}
XM2V_PORT=${XM2V_PORT:-7001}
M2V_CACHE_DIR=${M2V_CACHE_DIR:-/var/cache/xnulinux/m2v-cache}
GPU_MODEL=${GPU_MODEL:-auto}
GPU_VENDOR=${GPU_VENDOR:-auto}
GPU_VRAM_MB=${GPU_VRAM_MB:-auto}
GPU_REMOTE=${GPU_REMOTE:-}

NET=${NET:-auto}
NET_BRIDGE=${NET_BRIDGE:-}
AUDIO=${AUDIO:-auto}
AUDIO_BACKEND=${AUDIO_BACKEND:-alsa}
ALSA_DEV=${ALSA_DEV:-}
AUTO_USB_DISK=${AUTO_USB_DISK:-1}
FSCK_AUTO=${FSCK_AUTO:-1}

KEYSTORE=${KEYSTORE:-/var/lib/xnulinux/keystore.bin}
NVRAM=${NVRAM:-/var/lib/xnulinux/nvram.bin}
CONSOLE_IN=${CONSOLE_IN:-$RUN_DIR/console-in}
INPUT_IN=${INPUT_IN:-$RUN_DIR/input-in}
XNUD_CTL_SOCK=${XNUD_CTL_SOCK:-$RUN_DIR/xnud.sock}
CONLEVEL=${CONLEVEL:-2}

ON_HALT=${ON_HALT:-poweroff}       # poweroff | rescue | exit
ON_RESTART=${ON_RESTART:-reboot}   # reboot | guest-restart | rescue | exit
DEFAULT_GRUB_ENTRY=${DEFAULT_GRUB_ENTRY:-0}

XNUD_BIN=${XNUD_BIN:-$LIBEXEC_DIR/xnud}
XM2V_SERVER_BIN=${XM2V_SERVER_BIN:-$LIBEXEC_DIR/xm2v-server}
APFS_PROBE_BIN=${APFS_PROBE_BIN:-$LIBEXEC_DIR/apfs-probe.py}
NET_UP_BIN=${NET_UP_BIN:-$LIBEXEC_DIR/vm-net-up.sh}
AB_CTL_BIN=${AB_CTL_BIN:-/usr/local/sbin/xnu-ab-ctl}
AB_STATE_FILE=${AB_STATE_FILE:-/var/lib/xnulinux/slots/ab-state.env}

HOSTCPUS=""
EFF_CPUS=1
EFF_RAM_MB=2048
ACTIVE_CARVE_BASE=""
ACTIVE_CARVE_MB=0
EFF_GPU="off"
EFF_ICD=""
SMC_ARGS=""
SMC_EFFECTIVE="none"
PROBED_DRM_CARD=""
PROBED_DRM_CONN=""

XNUD_PID=""
XNU_PID=""
HOTKEY_PRESSED=0
STOPPING=0

log() {
  echo "xnu-direct: $*" >&2
}

tty_print() {
  if [ -w "$DIRECT_TTY" ]; then
    printf '%b' "$*" > "$DIRECT_TTY" 2>/dev/null || printf '%b' "$*" >&2
  else
    printf '%b' "$*" >&2
  fi
}

host_has_5lvl() {
  [ -r "$PROC_ROOT/cpuinfo" ] && grep -m1 "address sizes" "$PROC_ROOT/cpuinfo" 2>/dev/null | grep -q "57 bits virtual"
}

host_waiting_for_pci_gpu() {
  local pdev cls v rdev have_pci_gpu=0
  for pdev in "$SYSFS_ROOT"/bus/pci/devices/*; do
    [ -r "$pdev/class" ] && [ -r "$pdev/vendor" ] || continue
    cls=$(tr -d '[:space:]' < "$pdev/class" 2>/dev/null || true)
    v=$(tr -d '[:space:]' < "$pdev/vendor" 2>/dev/null || true)
    case "${cls,,}:${v,,}" in
      0x03*:0x1002|0x03*:0x10de|0x03*:0x8086)
        have_pci_gpu=1
        break
        ;;
    esac
  done
  [ "$have_pci_gpu" = 1 ] || return 1
  for rdev in "$SYSFS_ROOT"/class/drm/renderD*; do
    [ -r "$rdev/device/vendor" ] && return 1
  done
  return 0
}

find_module_ko() {
  local name="$1"
  if [ -r "$MOD_DIR/$name.ko" ]; then
    echo "$MOD_DIR/$name.ko"
    return 0
  fi
  if [ -r "$MOD_DIR/$name.ko.xz" ]; then
    echo "$MOD_DIR/$name.ko.xz"
    return 0
  fi
  if [ -r "$MOD_DIR/$name.ko.zst" ]; then
    echo "$MOD_DIR/$name.ko.zst"
    return 0
  fi
  local alt
  alt=$(modinfo -n "$name" 2>/dev/null || true)
  if [ -n "$alt" ] && [ -r "$alt" ]; then
    echo "$alt"
    return 0
  fi
  return 1
}

resolve_cpus() {
  local ncpu
  ncpu=$(nproc --all 2>/dev/null || echo 1)
  if [ "$CPUS" = "auto" ]; then
    if [ "$ncpu" -le 2 ]; then
      EFF_CPUS="$ncpu"
      HOSTCPUS=""
    elif [ "$ncpu" -eq 3 ]; then
      EFF_CPUS=2
      HOSTCPUS="2"
    elif [ "$ncpu" -le 7 ]; then
      EFF_CPUS=$((ncpu - 1))
      HOSTCPUS="$((ncpu - 1))"
    else
      EFF_CPUS=$((ncpu - 2))
      HOSTCPUS="$((ncpu - 2))-$((ncpu - 1))"
    fi
  else
    EFF_CPUS="$CPUS"
    if [ "$EFF_CPUS" -lt 1 ]; then
      EFF_CPUS=1
    elif [ "$EFF_CPUS" -gt "$ncpu" ]; then
      EFF_CPUS="$ncpu"
    fi
    if [ "$ncpu" -gt "$EFF_CPUS" ]; then
      HOSTCPUS="${EFF_CPUS}-$((ncpu - 1))"
    else
      HOSTCPUS=""
    fi
  fi
}

resolve_memory() {
  local cmdline="" tok stripped
  [ -r "$PROC_ROOT/cmdline" ] && cmdline=$(cat "$PROC_ROOT/cmdline" 2>/dev/null || true)
  ACTIVE_CARVE_MB=0
  ACTIVE_CARVE_BASE=""

  for tok in $cmdline; do
    stripped=$(printf '%s' "$tok" | tr -d "'\"")
    if [[ "$stripped" =~ ^memmap=([0-9]+)[Mm]\$(0x[0-9a-fA-F]+)$ ]]; then
      ACTIVE_CARVE_MB="${BASH_REMATCH[1]}"
      ACTIVE_CARVE_BASE="${BASH_REMATCH[2]}"
      break
    fi
  done

  if [ "$ACTIVE_CARVE_MB" -gt 0 ] && [ -n "$ACTIVE_CARVE_BASE" ]; then
    if [ "$RAM_MB" = "auto" ]; then
      EFF_RAM_MB="$ACTIVE_CARVE_MB"
    else
      EFF_RAM_MB="$RAM_MB"
      [ "$EFF_RAM_MB" -gt "$ACTIVE_CARVE_MB" ] && EFF_RAM_MB="$ACTIVE_CARVE_MB"
    fi
    return 0
  fi

  if [ "$RAM_MB" != "auto" ]; then
    EFF_RAM_MB="$RAM_MB"
    return 0
  fi

  local total_kb=0 total_mb=0 host_res=1536 cand=2048
  if [ -r "$PROC_ROOT/meminfo" ]; then
    total_kb=$(awk '/^MemTotal:/ {print $2; exit}' "$PROC_ROOT/meminfo" 2>/dev/null || echo 0)
    total_mb=$((total_kb / 1024))
  fi
  if [ "$total_mb" -le 0 ]; then
    EFF_RAM_MB=2048
    return 0
  fi

  host_res=$((total_mb * 20 / 100))
  [ "$host_res" -lt 1536 ] && host_res=1536
  [ "$host_res" -gt 3072 ] && host_res=3072
  cand=$((total_mb - host_res))

  # Paged fki_pmem allocates discontiguous 4 KiB pages on demand and balloons
  # dynamically, so no contiguous iomem span cap is needed. Round to 256 MiB.
  cand=$(( (cand / 256) * 256 ))
  if [ "$total_mb" -ge 3072 ]; then
    [ "$cand" -lt 2048 ] && cand=2048
  else
    [ "$cand" -lt 1024 ] && cand=$((total_mb / 2))
  fi
  EFF_RAM_MB="$cand"
}

host_has_battery() {
  local d t base
  for d in "$SYSFS_ROOT"/class/power_supply/*; do
    [ -e "$d" ] || continue
    base=$(basename "$d")
    if [ -r "$d/type" ]; then
      t=$(tr -d '\r\n' < "$d/type" 2>/dev/null || true)
      if [ "$t" = "Battery" ]; then
        return 0
      fi
    fi
    case "$base" in
      BAT*|CMB*|macsmc-battery) return 0 ;;
    esac
  done
  return 1
}

resolve_mac_identity() {
  local vendor=""
  [ -r "$SYSFS_ROOT/class/dmi/id/sys_vendor" ] && \
    vendor=$(tr -d '\r\n' < "$SYSFS_ROOT/class/dmi/id/sys_vendor" 2>/dev/null || true)

  if [ "$MAC_MODEL" = "auto" ]; then
    if [[ "$vendor" == Apple* ]] && [ -r "$SYSFS_ROOT/class/dmi/id/product_name" ]; then
      MAC_MODEL=$(tr -d '\r\n' < "$SYSFS_ROOT/class/dmi/id/product_name" 2>/dev/null || true)
    elif host_has_battery; then
      MAC_MODEL="MacBookPro16,1"
    else
      MAC_MODEL="iMac20,1"
    fi
    [ -n "$MAC_MODEL" ] || MAC_MODEL="iMac20,1"
  fi

  if [ "$MAC_SERIAL" = "auto" ]; then
    if [[ "$vendor" == Apple* ]] && [ -r "$SYSFS_ROOT/class/dmi/id/product_serial" ]; then
      MAC_SERIAL=$(tr -d '\r\n' < "$SYSFS_ROOT/class/dmi/id/product_serial" 2>/dev/null || true)
    else
      MAC_SERIAL=""
    fi
    [ -n "$MAC_SERIAL" ] || MAC_SERIAL="XNULINUX0001"
  fi

  if [ "$MAC_SYSTEM_ID" = "auto" ]; then
    if [ -r "$SYSFS_ROOT/class/dmi/id/product_uuid" ]; then
      MAC_SYSTEM_ID=$(tr -d '\r\n' < "$SYSFS_ROOT/class/dmi/id/product_uuid" 2>/dev/null || true)
    else
      MAC_SYSTEM_ID=""
    fi
  fi
}

resolve_apfs() {
  if [ -z "$ROOT_UUID" ]; then
    if [ -r "${ROOTFS}.conf" ]; then
      . "${ROOTFS}.conf"
    elif [[ "$ROOTFS" != *.hfs ]] && [ -r "${ROOTFS%.*}.conf" ]; then
      . "${ROOTFS%.*}.conf"
    fi
  fi
  if [ -z "$ROOT_UUID" ] && [ -r "$ROOTFS" ] && [ -f "$APFS_PROBE_BIN" ]; then
    local apfs_out=""
    if apfs_out=$(python3 "$APFS_PROBE_BIN" "$ROOTFS" 2>/dev/null); then
      eval "$apfs_out"
    fi
  fi
  if [ -z "$APFS_LAYOUT" ] && [ -n "$ROOT_UUID" ]; then
    if [ -n "$DATA_UUID" ] && [ -n "$VOLUME_GROUP_UUID" ]; then
      APFS_LAYOUT="split"
    else
      APFS_LAYOUT="single"
    fi
  fi
}

resolve_sip_value() {
  case "$SIP" in
    auto)
      # Apple's Metal.framework only loads /Library/GPUBundles/XnuCpuMetal.bundle
      # when CSR_ALLOW_UNRESTRICTED_FS (0x2) is set (lp-sip0=2050 = 0x802).
      # Strict AMFI (no amfi_get_out_of_my_way) and RO System APFS remain active.
      if [ "${EFF_GPU:-off}" != "off" ]; then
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
      log "unsupported SIP=$SIP (use auto, strict, relaxed, or integer/hex)"
      return 1
      ;;
    *) echo "$SIP" ;;
  esac
}

resolve_smc() {
  local smc_mode="${XNU_SMC_MODE:-auto}"
  case "$smc_mode" in
    auto|hw|t2|fake|off) ;;
    *)
      log "unknown XNU_SMC_MODE=$smc_mode (auto|hw|t2|fake|off), using auto"
      smc_mode=auto
      ;;
  esac

  SMC_ARGS=""
  SMC_EFFECTIVE="none"
  [ "$smc_mode" = "off" ] && return 0

  local smc_dev="$SYSFS_ROOT/bus/acpi/devices/APP0001:00"
  if [ -d "$smc_dev" ]; then
    local smc_mmio="${XNU_SMC_MMIO:-}"
    if [ -z "$smc_mmio" ] && { [ "$smc_mode" = "auto" ] || [ "$smc_mode" = "t2" ]; }; then
      smc_mmio=$(python3 -c '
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
' "$smc_dev/resources" 2>/dev/null || true)
    fi

    if [ "$smc_mode" = "auto" ]; then
      if [ -n "$smc_mmio" ]; then
        smc_mode="t2"
      else
        local legacy_st=""
        legacy_st=$(dd if="$DEV_ROOT/port" bs=1 skip=$((0x304)) count=1 2>/dev/null | od -An -tu1 | tr -d '[:space:]' || true)
        if [ "$legacy_st" = "255" ]; then
          smc_mode="t2"
        else
          smc_mode="hw"
        fi
      fi
    fi

    case "$smc_mode" in
      hw)
        SMC_ARGS="xnu_hw_smc=1"
        SMC_EFFECTIVE="hw"
        ;;
      t2)
        SMC_ARGS="xnu_hw_smc=2"
        [ -n "$smc_mmio" ] && SMC_ARGS="$SMC_ARGS xnu_hw_smc_mmio=$smc_mmio"
        SMC_EFFECTIVE="t2${smc_mmio:+ $smc_mmio}"
        ;;
      fake)
        SMC_ARGS="xnu_hw_smc=3"
        SMC_EFFECTIVE="fake"
        ;;
    esac
  else
    # On non-Apple x86_64 PCs/laptops with an APFS rootfs, emulated SMC enables
    # native loginwindow decryption & full Aqua auto-login (docs/x86_64.md #6).
    if [ "$smc_mode" = "fake" ] || { [ "$smc_mode" = "auto" ] && [ -n "$ROOT_UUID" ]; }; then
      SMC_ARGS="xnu_hw_smc=3"
      SMC_EFFECTIVE="fake"
    fi
  fi
}

resolve_display() {
  if [ "$FB_WIDTH" = "auto" ] || [ "$FB_HEIGHT" = "auto" ] || [ "$FB_HZ" = "auto" ]; then
    local args=() probe_out="" tries="${DRM_PROBE_RETRIES:-1}" i=0
    local DRM_CARD_P="" DRM_CONNECTOR_P="" DRM_WIDTH=0 DRM_HEIGHT=0 DRM_HZ=60 DRM_MM_WIDTH=0 DRM_MM_HEIGHT=0 DRM_HIDPI=0
    [ -n "$DRM_CARD" ] && args+=(--card "$DRM_CARD")
    [ -n "$DRM_CONNECTOR" ] && args+=(--connector "$DRM_CONNECTOR")
    [ -n "$DRM_MODE" ] && args+=(--mode "$DRM_MODE")
    if [ ! -x "$XNUD_BIN" ]; then
      log "missing xnud binary: $XNUD_BIN"
      return 1
    fi
    while true; do
      i=$((i + 1))
      DRM_CARD_P="" DRM_CONNECTOR_P="" DRM_WIDTH=0 DRM_HEIGHT=0 DRM_HZ=60 DRM_MM_WIDTH=0 DRM_MM_HEIGHT=0 DRM_HIDPI=0
      if probe_out=$("$XNUD_BIN" --probe "${args[@]}"); then
        while IFS='=' read -r k v; do
          case "$k" in
            DRM_CARD)      DRM_CARD_P="$v" ;;
            DRM_CONNECTOR) DRM_CONNECTOR_P="$v" ;;
            DRM_WIDTH)     DRM_WIDTH="$v" ;;
            DRM_HEIGHT)    DRM_HEIGHT="$v" ;;
            DRM_HZ)        DRM_HZ="$v" ;;
            DRM_MM_WIDTH)  DRM_MM_WIDTH="$v" ;;
            DRM_MM_HEIGHT) DRM_MM_HEIGHT="$v" ;;
            DRM_HIDPI)     DRM_HIDPI="$v" ;;
          esac
        done <<< "$probe_out"
        local card_base="" is_platform=0
        card_base=$(basename "${DRM_CARD_P:-}")
        if [ -z "$DRM_CARD" ] && { [[ "$DRM_CONNECTOR_P" == Unknown-* ]] || [ -z "$card_base" ] || [ ! -r "$SYSFS_ROOT/class/drm/$card_base/device/vendor" ]; }; then
          is_platform=1
        fi
        if [ "$is_platform" = 1 ] && [ "$i" -lt "$tries" ] && host_waiting_for_pci_gpu; then
          sleep "$DRM_PROBE_SLEEP"
          continue
        fi
        break
      fi
      if [ "$i" -ge "$tries" ]; then
        log "failed to probe connected DRM KMS display after $tries attempt(s)"
        return 1
      fi
      sleep "$DRM_PROBE_SLEEP"
    done
    PROBED_DRM_CARD="$DRM_CARD_P"
    PROBED_DRM_CONN="$DRM_CONNECTOR_P"
    [ "$FB_WIDTH" = "auto" ] && FB_WIDTH="$DRM_WIDTH"
    [ "$FB_HEIGHT" = "auto" ] && FB_HEIGHT="$DRM_HEIGHT"
    [ "$FB_HZ" = "auto" ] && FB_HZ="$DRM_HZ"
    [ "$FB_MM_W" = "0" ] && FB_MM_W="$DRM_MM_WIDTH"
    [ "$FB_MM_H" = "0" ] && FB_MM_H="$DRM_MM_HEIGHT"
    [ "$FB_HIDPI" = "auto" ] && FB_HIDPI="$DRM_HIDPI"
  else
    PROBED_DRM_CARD="${DRM_CARD:-}"
    PROBED_DRM_CONN="${DRM_CONNECTOR:-}"
    if [ "$FB_HIDPI" = "auto" ]; then
      [ "$FB_WIDTH" -ge 2560 ] && FB_HIDPI=1 || FB_HIDPI=0
    fi
  fi
  return 0
}

pick_vk_icd() {
  if [ -n "${VK_ICD:-}" ]; then
    [ -r "$VK_ICD" ] && { echo "$VK_ICD"; return 0; }
    return 1
  fi
  local icd_dir="${VK_ICD_DIR:-/usr/share/vulkan/icd.d}"
  local pref_vendor="" card_base=""
  if [ -n "$PROBED_DRM_CARD" ]; then
    card_base=$(basename "$PROBED_DRM_CARD")
    if [ -r "$SYSFS_ROOT/class/drm/$card_base/device/vendor" ]; then
      pref_vendor=$(tr -d '\r\n' < "$SYSFS_ROOT/class/drm/$card_base/device/vendor" 2>/dev/null || true)
    fi
  fi

  if command -v python3 >/dev/null 2>&1; then
    local picked=""
    picked=$(python3 -c '
import glob, os, sys

icd_dir, sysfs, pref_vendor = sys.argv[1], sys.argv[2], sys.argv[3].lower()

def icd_for_vendor(v):
    if v == "0x1002":
        cands = [os.path.join(icd_dir, "radeon_icd.json")]
    elif v == "0x10de":
        cands = [
            os.path.join(icd_dir, "nvidia_icd.json"),
            "/etc/vulkan/icd.d/nvidia_icd.json",
            os.path.join(icd_dir, "nouveau_icd.json"),
        ]
    elif v == "0x8086":
        cands = [
            os.path.join(icd_dir, "intel_icd.json"),
            os.path.join(icd_dir, "intel_hasvk_icd.json"),
        ]
    else:
        return ""
    for p in cands:
        if os.access(p, os.R_OK):
            return p
    return ""

# Vulkan rendering (xm2v-server) is decoupled from DRM scanout (xnu-drm-kiosk),
# so always prefer a discrete GPU over an integrated display GPU on hybrid systems.
best = None
for dev in sorted(glob.glob(os.path.join(sysfs, "class/drm/renderD*/device"))):
    try:
        v = open(os.path.join(dev, "vendor")).read().strip().lower()
    except OSError:
        continue
    icd = icd_for_vendor(v)
    if not icd:
        continue
    bdf = os.path.basename(os.path.realpath(dev))
    boot_vga = ""
    try:
        boot_vga = open(os.path.join(dev, "boot_vga")).read().strip()
    except OSError:
        pass
    vram_mb = 0
    is_discrete = False
    if v == "0x10de":
        is_discrete = True
        vram_mb = 4096
    elif v == "0x1002":
        try:
            vram_mb = int(open(os.path.join(dev, "mem_info_vram_total")).read().strip()) >> 20
        except (OSError, ValueError):
            pass
        if vram_mb >= 4096 or (vram_mb >= 2048 and boot_vga == "0"):
            is_discrete = True
    elif v == "0x8086":
        try:
            vram_mb = int(open(os.path.join(dev, "lmem_total_bytes")).read().strip()) >> 20
        except (OSError, ValueError):
            pass
        if vram_mb >= 1024 or (bdf and bdf != "0000:00:02.0" and ":" in bdf):
            is_discrete = True
    # Lower tuple wins: discrete first, then higher VRAM, then display vendor, then vendor order.
    v_order = {"0x1002": 0, "0x10de": 1, "0x8086": 2}.get(v, 3)
    key = (0 if is_discrete else 1, -vram_mb, 0 if (pref_vendor and v == pref_vendor) else 1, v_order, bdf)
    if best is None or key < best[0]:
        best = (key, icd)

if best:
    print(best[1])
    sys.exit(0)
if pref_vendor:
    icd = icd_for_vendor(pref_vendor)
    if icd:
        print(icd)
        sys.exit(0)
lvp = os.path.join(icd_dir, "lvp_icd.json")
if os.access(lvp, os.R_OK):
    print(lvp)
    sys.exit(0)
sys.exit(1)
' "$icd_dir" "$SYSFS_ROOT" "$pref_vendor" 2>/dev/null || true)
    if [ -n "$picked" ]; then
      echo "$picked"
      return 0
    fi
    return 1
  fi

  local v
  for v in 0x10de 0x1002 "$pref_vendor" 0x8086; do
    [ -n "$v" ] || continue
    if [ "$v" != "$pref_vendor" ]; then
      local found=0 d
      for d in "$SYSFS_ROOT"/class/drm/renderD*; do
        [ -r "$d/device/vendor" ] || continue
        if [ "$(tr -d '\r\n' < "$d/device/vendor" 2>/dev/null || true)" = "$v" ]; then
          found=1
          break
        fi
      done
      [ "$found" = 1 ] || continue
    fi
    case "$v" in
      0x1002)
        [ -r "$icd_dir/radeon_icd.json" ] && { echo "$icd_dir/radeon_icd.json"; return 0; }
        ;;
      0x10de)
        local f
        for f in "$icd_dir/nvidia_icd.json" /etc/vulkan/icd.d/nvidia_icd.json "$icd_dir/nouveau_icd.json"; do
          [ -r "$f" ] && { echo "$f"; return 0; }
        done
        ;;
      0x8086)
        [ -r "$icd_dir/intel_icd.json" ] && { echo "$icd_dir/intel_icd.json"; return 0; }
        [ -r "$icd_dir/intel_hasvk_icd.json" ] && { echo "$icd_dir/intel_hasvk_icd.json"; return 0; }
        ;;
    esac
  done
  [ -r "$icd_dir/lvp_icd.json" ] && { echo "$icd_dir/lvp_icd.json"; return 0; }
  return 1
}

resolve_gpu() {
  if [ "$GPU" = "auto" ]; then
    if [ -n "$GPU_REMOTE" ]; then
      EFF_GPU="remote"
    elif [ -x "$XM2V_SERVER_BIN" ] && EFF_ICD=$(pick_vk_icd); then
      EFF_GPU="local-vk"
    else
      EFF_GPU="off"
    fi
  elif [ "$GPU" = "local-vk" ]; then
    EFF_GPU="local-vk"
    EFF_ICD=$(pick_vk_icd) || {
      log "GPU=local-vk requested but no Vulkan ICD found"
      return 1
    }
  elif [ "$GPU" = "remote" ] || [ "$GPU" = "off" ]; then
    EFF_GPU="$GPU"
  else
    log "unsupported GPU=$GPU (use auto, local-vk, remote, or off)"
    return 1
  fi

  local want_vendor=""
  case "$(basename "${EFF_ICD:-}")" in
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
  if [ "$EFF_GPU" = "local-vk" ] && command -v python3 >/dev/null 2>&1; then
    local info=""
    info=$(python3 -c '
import glob, os, re, shutil, subprocess, sys
want, sysfs, proc = sys.argv[1], sys.argv[2], sys.argv[3]

total_host_mb = 0
try:
    for line in open(os.path.join(proc, "meminfo")):
        if line.startswith("MemTotal:"):
            total_host_mb = int(line.split()[1]) // 1024
            break
except (OSError, ValueError):
    pass

def nvidia_vram_mb(dev_path, bdf):
    if shutil.which("nvidia-smi"):
        try:
            out = subprocess.check_output(
                ["nvidia-smi", "--query-gpu=pci.bus_id,memory.total", "--format=csv,noheader,nounits"],
                text=True, stderr=subprocess.DEVNULL
            )
            short_bdf = bdf.lower()[-7:]
            for line in out.splitlines():
                parts = [p.strip() for p in line.split(",")]
                if len(parts) == 2 and parts[0].lower().endswith(short_bdf):
                    return int(float(parts[1]))
        except Exception:
            pass
    # Fallback: largest 64-bit prefetchable BAR in sysfs resource (covers ReBAR cards)
    best_mb = 0
    try:
        for line in open(os.path.join(dev_path, "resource")):
            cols = line.split()
            if len(cols) >= 3:
                s, e, fl = int(cols[0], 16), int(cols[1], 16), int(cols[2], 16)
                if e > s and (fl & 0x2000):  # IORESOURCE_PREFETCH
                    mb = (e - s + 1) >> 20
                    if mb > best_mb:
                        best_mb = mb
    except (OSError, ValueError):
        pass
    return best_mb if best_mb >= 512 else 0

best = None
for dev_path in sorted(glob.glob(os.path.join(sysfs, "class/drm/renderD*/device"))):
    try:
        v = open(os.path.join(dev_path, "vendor")).read().strip().lower()
    except OSError:
        continue
    if want and v != want:
        continue
    bdf = os.path.basename(os.path.realpath(dev_path))
    vram_mb = 0
    is_discrete = False
    if v == "0x1002":
        vp = os.path.join(dev_path, "mem_info_vram_total")
        if os.path.exists(vp):
            try:
                vram_mb = int(open(vp).read().strip()) >> 20
            except (OSError, ValueError):
                pass
        boot_vga = ""
        try:
            boot_vga = open(os.path.join(dev_path, "boot_vga")).read().strip()
        except OSError:
            pass
        is_discrete = (vram_mb >= 4096 or (vram_mb >= 2048 and boot_vga == "0"))
    elif v == "0x10de":
        is_discrete = True
        vram_mb = nvidia_vram_mb(dev_path, bdf)
    elif v == "0x8086":
        lp = os.path.join(dev_path, "lmem_total_bytes")
        if os.path.exists(lp):
            try:
                vram_mb = int(open(lp).read().strip()) >> 20
            except (OSError, ValueError):
                pass
        if vram_mb >= 1024 or (bdf and bdf != "0000:00:02.0" and ":" in bdf):
            is_discrete = True
        else:
            # Intel integrated GPU shares host RAM and Mesa ANV caps its Vulkan
            # heap to 50% of Linux MemTotal; report a matching 256 MiB-aligned budget.
            anv_heap_mb = ((total_host_mb // 2) // 256) * 256 if total_host_mb > 0 else 1536
            vram_mb = max(1024, min(2048, anv_heap_mb))
    key = (0 if is_discrete else 1, -vram_mb, bdf)
    if best is None or key < best[0]:
        best = (key, v, bdf, vram_mb)
if not best:
    sys.exit(0)
_, vendor_hex, bdf, vram_mb = best
vendor_int = int(vendor_hex, 16)
model = ""
try:
    out = subprocess.check_output(["lspci", "-s", bdf], text=True, stderr=subprocess.DEVNULL).strip()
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
    for pfx in ("AMD AMD ", "NVIDIA NVIDIA ", "Intel Intel "):
        if model.startswith(pfx):
            model = model[len(pfx)//2:]
    model = model[:60].strip()
except Exception:
    pass
print(f"{vendor_int}\t{vram_mb}\t{model}")
' "$want_vendor" "$SYSFS_ROOT" "$PROC_ROOT" 2>/dev/null || true)
    if [ -n "$info" ]; then
      local det_vendor="" det_vram="" det_model=""
      IFS=$'\t' read -r det_vendor det_vram det_model <<< "$info"
      [ "$GPU_MODEL" = "auto" ] && GPU_MODEL="${det_model:-}"
      [ "$GPU_VENDOR" = "auto" ] && GPU_VENDOR="${det_vendor:-0}"
      [ "$GPU_VRAM_MB" = "auto" ] && GPU_VRAM_MB="${det_vram:-0}"
    fi
  fi
  [ "$GPU_MODEL" = "auto" ] && GPU_MODEL=""
  [ "$GPU_VENDOR" = "auto" ] && GPU_VENDOR="0"
  [ "$GPU_VRAM_MB" = "auto" ] && GPU_VRAM_MB="0"
  return 0
}

resolve_boot_args() {
  if [ -n "$_USER_BOOT_ARGS" ]; then
    BOOT_ARGS="$_USER_BOOT_ARGS"
    return 0
  fi
  local sip_val amfi_flag=""
  sip_val=$(resolve_sip_value)
  case "$AMFI" in
    on|strict|1) amfi_flag="" ;;
    off|relaxed|0)
      amfi_flag="amfi_get_out_of_my_way=1"
      [ "$SIP" = "auto" ] && sip_val=$((sip_val | 8))
      ;;
    *)
      log "unsupported AMFI=$AMFI (use on or off)"
      return 1
      ;;
  esac
  local bt_override=10
  if ls "$SYSFS_ROOT/class/bluetooth"/hci* >/dev/null 2>&1; then
    bt_override=1
  fi
  if [ -n "$ROOT_UUID" ]; then
    BOOT_ARGS="debug=0x14e serial=3 -v cpus=$EFF_CPUS ${amfi_flag:+$amfi_flag }lp-sip0=$sip_val bt-transport-override=$bt_override"
  else
    BOOT_ARGS="debug=0x14e serial=3 -v cpus=$EFF_CPUS rd=md0 ${amfi_flag:+$amfi_flag }lp-sip0=$sip_val bt-transport-override=$bt_override"
  fi
  [ "$EFF_GPU" != "off" ] && BOOT_ARGS="$BOOT_ARGS xm2v-remote=1"
  if [ "$FB_WIDTH" -gt 0 ] && [ "$FB_HEIGHT" -gt 0 ]; then
    BOOT_ARGS="$BOOT_ARGS xnu_fb_hz=$FB_HZ xnu_hidpi=$FB_HIDPI"
    [ "$FB_MM_W" -gt 0 ] && [ "$FB_MM_H" -gt 0 ] && BOOT_ARGS="$BOOT_ARGS xnu_fb_mm_w=$FB_MM_W xnu_fb_mm_h=$FB_MM_H"
  fi
  [ -n "$SMC_ARGS" ] && BOOT_ARGS="$BOOT_ARGS $SMC_ARGS"
  return 0
}

resolve_all() {
  resolve_cpus
  resolve_memory
  resolve_mac_identity
  resolve_apfs
  resolve_smc
  resolve_display
  resolve_gpu
  resolve_boot_args
}

pin_exec() {
  if [ -n "$HOSTCPUS" ] && command -v taskset >/dev/null 2>&1; then
    exec taskset -c "$HOSTCPUS" "$@"
  else
    exec "$@"
  fi
}

host_tuning_apply() {
  mkdir -p "$RUN_DIR"
  local f cur
  f="$PROC_ROOT/sys/kernel/nmi_watchdog"
  if [ -r "$f" ]; then
    cur=$(cat "$f" 2>/dev/null || echo 0)
    if [ "$cur" = "1" ]; then
      echo "$cur" > "$RUN_DIR/nmi-watchdog" 2>/dev/null || true
      echo 0 > "$f" 2>/dev/null || true
    fi
  fi

  local ncpu mask
  ncpu=$(nproc --all 2>/dev/null || echo 1)
  if [ "$ncpu" -gt "$EFF_CPUS" ]; then
    mask=$(python3 -c "
m = ((1 << $ncpu) - 1) & ~((1 << $EFF_CPUS) - 1)
h = format(m, 'x')
print(','.join(reversed([h[max(i - 8, 0):i] for i in range(len(h), 0, -8)])))
" 2>/dev/null || true)
    if [ -n "$mask" ]; then
      if [ ! -s "$RUN_DIR/irq-affinity" ]; then
        for f in "$PROC_ROOT"/irq/default_smp_affinity "$PROC_ROOT"/irq/*/smp_affinity; do
          [ -r "$f" ] && printf '%s %s\n' "$f" "$(cat "$f" 2>/dev/null)"
        done > "$RUN_DIR/irq-affinity" 2>/dev/null || true
      fi
      [ -w "$PROC_ROOT/irq/default_smp_affinity" ] && echo "$mask" > "$PROC_ROOT/irq/default_smp_affinity" 2>/dev/null || true
      for f in "$PROC_ROOT"/irq/*/smp_affinity; do
        [ -w "$f" ] && echo "$mask" > "$f" 2>/dev/null || true
      done
    fi
  fi

  local c
  for c in $(seq 0 $((EFF_CPUS - 1))); do
    for f in "$SYSFS_ROOT"/devices/system/cpu/cpu"$c"/cpuidle/state[1-9]*/disable; do
      [ -w "$f" ] && echo 1 > "$f" 2>/dev/null || true
    done
  done

  if [ "$EFF_GPU" != "off" ]; then
    local gt cur_up cur_down want_up want_down save_rps=0
    [ ! -s "$RUN_DIR/i915-rps" ] && save_rps=1
    for gt in "$SYSFS_ROOT"/class/drm/card*/gt/gt*; do
      [ -w "$gt/rps_up_threshold_pct" ] && [ -w "$gt/rps_down_threshold_pct" ] || continue
      cur_up=$(tr -d '[:space:]' < "$gt/rps_up_threshold_pct" 2>/dev/null || true)
      cur_down=$(tr -d '[:space:]' < "$gt/rps_down_threshold_pct" 2>/dev/null || true)
      [[ "$cur_up" =~ ^[0-9]+$ && "$cur_down" =~ ^[0-9]+$ ]] || continue
      want_up=25
      want_down=10
      [ "$cur_up" -lt "$want_up" ] && want_up="$cur_up"
      [ "$cur_down" -lt "$want_down" ] && want_down="$cur_down"
      [ "$want_down" -gt "$want_up" ] && want_down="$want_up"
      if [ "$cur_up" -gt "$want_up" ] || [ "$cur_down" -gt "$want_down" ]; then
        if [ "$save_rps" = 1 ]; then
          # Save up before down so restore preserves down <= up.
          printf '%s %s\n' "$gt/rps_up_threshold_pct" "$cur_up" >> "$RUN_DIR/i915-rps"
          printf '%s %s\n' "$gt/rps_down_threshold_pct" "$cur_down" >> "$RUN_DIR/i915-rps"
        fi
        # Write down before up so lowering preserves down <= up.
        echo "$want_down" > "$gt/rps_down_threshold_pct" 2>/dev/null || true
        echo "$want_up" > "$gt/rps_up_threshold_pct" 2>/dev/null || true
      fi
    done
  fi

  if [ -d "$SYSFS_ROOT/bus/acpi/devices/APP0001:00" ] && [ "$SMC_EFFECTIVE" != "none" ] && [ "$SMC_EFFECTIVE" != "fake" ]; then
    local smc_mod
    for smc_mod in applesmc t2smc; do
      [ -d "$SYSFS_ROOT/module/$smc_mod" ] && modprobe -r "$smc_mod" 2>/dev/null || true
    done
  fi
}

host_tuning_restore() {
  local f v
  if [ -s "$RUN_DIR/irq-affinity" ]; then
    while read -r f v; do
      [ -n "$v" ] && [ -w "$f" ] && echo "$v" > "$f" 2>/dev/null || true
    done < "$RUN_DIR/irq-affinity"
    rm -f "$RUN_DIR/irq-affinity"
  fi
  for f in "$SYSFS_ROOT"/devices/system/cpu/cpu*/cpuidle/state[1-9]*/disable; do
    [ -w "$f" ] && echo 0 > "$f" 2>/dev/null || true
  done
  if [ -s "$RUN_DIR/nmi-watchdog" ]; then
    v=$(cat "$RUN_DIR/nmi-watchdog" 2>/dev/null || true)
    [ -n "$v" ] && [ -w "$PROC_ROOT/sys/kernel/nmi_watchdog" ] && echo "$v" > "$PROC_ROOT/sys/kernel/nmi_watchdog" 2>/dev/null || true
    rm -f "$RUN_DIR/nmi-watchdog"
  fi
  if [ -s "$RUN_DIR/i915-rps" ]; then
    while read -r f v; do
      [ -n "$v" ] && [ -w "$f" ] && echo "$v" > "$f" 2>/dev/null || true
    done < "$RUN_DIR/i915-rps"
    rm -f "$RUN_DIR/i915-rps"
  fi
  if [ -d "$SYSFS_ROOT/bus/acpi/devices/APP0001:00" ] && [ ! -d "$SYSFS_ROOT/module/applesmc" ]; then
    modprobe applesmc 2>/dev/null || true
  fi
}

kill_pid() {
  local pid="${1:-}"
  [ -n "$pid" ] || return 0
  if kill -0 "$pid" 2>/dev/null; then
    kill -TERM "$pid" 2>/dev/null || true
    local i
    for i in $(seq 1 30); do
      kill -0 "$pid" 2>/dev/null || break
      sleep 0.1
    done
    kill -0 "$pid" 2>/dev/null && kill -KILL "$pid" 2>/dev/null || true
  fi
  wait "$pid" 2>/dev/null || true
}

stop_helpers() {
  kill_pid "$XNUD_PID"; XNUD_PID=""
  rm -f "$RUN_DIR/xnud.ready" "$XNUD_CTL_SOCK" 2>/dev/null || true
  if [ "$PROC_ROOT" = "/proc" ] && [ -r /run/dnsmasq-xnu0.pid ]; then
    local dpid=""
    dpid=$(cat /run/dnsmasq-xnu0.pid 2>/dev/null || true)
    if [[ "$dpid" =~ ^[0-9]+$ ]] && kill -0 "$dpid" 2>/dev/null; then
      kill -TERM "$dpid" 2>/dev/null || true
    fi
    rm -f /run/dnsmasq-xnu0.pid 2>/dev/null || true
  fi
  if [ -n "${XM2V_SOCK:-}" ] && [ "$XM2V_SOCK" != "tcp" ]; then
    rm -f "$XM2V_SOCK" 2>/dev/null || true
  fi
}

stop_guest() {
  if [ -d "$SYSFS_ROOT/module/xnu" ] || { [ -n "$XNU_PID" ] && kill -0 "$XNU_PID" 2>/dev/null; }; then
    if [ -w "$DEV_ROOT/xnu-console" ]; then
      printf '\nsync\n' > "$DEV_ROOT/xnu-console" 2>/dev/null || true
      sleep 1
    fi
    local i signaled=0
    if [ -w "$SYSFS_ROOT/module/xnu/parameters/stop_run" ]; then
      echo 1 > "$SYSFS_ROOT/module/xnu/parameters/stop_run" 2>/dev/null || true
      signaled=1
    fi
    for i in $(seq 1 150); do
      if [ "$signaled" = 0 ] && [ -w "$SYSFS_ROOT/module/xnu/parameters/stop_run" ]; then
        echo 1 > "$SYSFS_ROOT/module/xnu/parameters/stop_run" 2>/dev/null || true
        signaled=1
      fi
      if [ -n "$XNU_PID" ]; then
        kill -0 "$XNU_PID" 2>/dev/null || break
      elif [ ! -d "$SYSFS_ROOT/module/xnu" ]; then
        break
      fi
      sleep 0.1
    done
    [ -n "$XNU_PID" ] && wait "$XNU_PID" 2>/dev/null || true
    XNU_PID=""
    if [ -d "$SYSFS_ROOT/module/xnu" ]; then
      rmmod xnu 2>/dev/null || true
    fi
  fi
  stop_helpers
  host_tuning_restore
}

start_xnud() {
  local eff_input="$INPUT_IN"
  if [ -e "$DEV_ROOT/fki-bus" ]; then
    eff_input="$DEV_ROOT/fki-bus"
  elif [ -e "$DEV_ROOT/xnu-input" ]; then
    eff_input="$DEV_ROOT/xnu-input"
  fi
  local ready_file="$RUN_DIR/xnud.ready"
  rm -f "$ready_file" 2>/dev/null || true

  local args=(
    --early-black
    --tty "$DIRECT_TTY"
    --wait "$FB_TIMEOUT"
    --input "$eff_input"
    --ctl-sock "$XNUD_CTL_SOCK"
    --ready-file "$ready_file"
    --hotkey-pid "$$"
    --rootfs "$ROOTFS"
  )
  local eff_card="${DRM_CARD:-$PROBED_DRM_CARD}"
  [ -e "$DEV_ROOT/fki-bus" ] && args+=(--bus-dev "$DEV_ROOT/fki-bus")
  [ -n "$eff_card" ] && args+=(--card "$eff_card")
  [ -n "$DRM_CONNECTOR" ] && args+=(--connector "$DRM_CONNECTOR")
  [ -n "$DRM_MODE" ] && args+=(--mode "$DRM_MODE")
  [ "$DRM_REL_MOUSE" = "1" ] && args+=(--relative-mouse)
  [ "$DRM_NATURAL_SCROLL" = "0" ] && args+=(--no-natural-scroll)
  [ "$AUTO_USB_DISK" = "0" ] && args+=(--no-auto-usb-disk)

  if [ "$AUDIO" = "off" ]; then
    args+=(--audio-backend off)
  else
    args+=(--audio-backend "$AUDIO_BACKEND")
    [ -n "$ALSA_DEV" ] && args+=(--alsa-dev "$ALSA_DEV")
  fi

  if [ "$EFF_GPU" = "local-vk" ]; then
    mkdir -p "$M2V_CACHE_DIR"
    local gpu_target=""
    if [ -n "$XM2V_SOCK" ] && [ "$XM2V_SOCK" != "tcp" ]; then
      rm -f "$XM2V_SOCK" 2>/dev/null || true
      gpu_target="unix:${XM2V_SOCK}"
    else
      gpu_target="127.0.0.1:${XM2V_PORT}"
    fi
    args+=(
      --gpu-mode local-vk
      --gpu-server-bin "$XM2V_SERVER_BIN"
      --gpu-lib-dir "$LIBEXEC_DIR"
      --gpu-icd "$EFF_ICD"
      --gpu-cache-dir "$M2V_CACHE_DIR"
      --gpu-target "$gpu_target"
      --gpu-log "$RUN_DIR/xm2v-server.log"
    )
    if [ "${DMABUF:-1}" = "0" ]; then
      args+=(--dmabuf-sock none)
    else
      args+=(--dmabuf-sock "$RUN_DIR/xnud-dmabuf.sock")
    fi
  elif [ "$EFF_GPU" = "remote" ]; then
    [ -n "$GPU_REMOTE" ] || { log "GPU=remote requires GPU_REMOTE"; return 1; }
    args+=(--gpu-mode remote --gpu-target "$GPU_REMOTE")
  else
    args+=(--gpu-mode off)
  fi

  HOTKEY_PRESSED=0
  pin_exec "$XNUD_BIN" "${args[@]}" > "$RUN_DIR/xnud.log" 2>&1 &
  XNUD_PID=$!

  local ready=0 i
  for i in $(seq 1 100); do
    if [ -f "$ready_file" ]; then
      ready=1
      break
    fi
    kill -0 "$XNUD_PID" 2>/dev/null || break
    sleep 0.1
  done
  if [ "$ready" != 1 ]; then
    log "xnud failed to initialize ($(tail -5 "$RUN_DIR/xnud.log" 2>/dev/null | tr '\n' ' '))"
    return 1
  fi
}

collect_run_log() {
  local start_ts="$1"
  mkdir -p "$LOG_DIR"
  local log_file="$LOG_DIR/direct-$(date -d @"$start_ts" +%Y%m%d-%H%M%S 2>/dev/null || date +%Y%m%d-%H%M%S).log"
  {
    [ -r "$RUN_DIR/xnu-insmod.log" ] && cat "$RUN_DIR/xnu-insmod.log"
    [ -r "$RUN_DIR/xnud.log" ] && sed 's/^/[xnud] /' "$RUN_DIR/xnud.log"
    [ -r "$RUN_DIR/xm2v-server.log" ] && sed 's/^/[xm2v-server] /' "$RUN_DIR/xm2v-server.log"
    if command -v journalctl >/dev/null 2>&1; then
      journalctl -k -q -o short-monotonic --no-pager --since @"$start_ts" 2>/dev/null | grep -a "fki:" || true
    else
      dmesg 2>/dev/null | grep -a "fki:" | tail -200 || true
    fi
  } > "$log_file"
  ls -1t "$LOG_DIR"/direct-*.log 2>/dev/null | tail -n +21 | xargs -r rm -f || true
  echo "$log_file"
}

classify_run_log() {
  local log_file="$1"
  awk '
    !/fki: xnu-cons\]/ {
      if (index($0, "XNU panic"))                            { panic = 1 }
      if (index($0, "xnu: hosted system halted"))            { halt = 1 }
      if (index($0, "xnu: hosted system asked for restart")) { restart = 1 }
      if (index($0, "run stopped by the host"))              { stopped = 1 }
    }
    END {
      if (panic)        print "panic"
      else if (halt)    print "halt"
      else if (restart) print "restart"
      else if (stopped) print "stopped"
      else              print "failed"
    }
  ' "$log_file" 2>/dev/null || echo "failed"
}

tty_ensure_text() {
  if [ "$PROC_ROOT" = "/proc" ] && command -v plymouth >/dev/null 2>&1; then
    plymouth quit 2>/dev/null || true
  fi
  if [ -c "$DIRECT_TTY" ] && [ "$DIRECT_TTY" != "/dev/null" ]; then
    if command -v python3 >/dev/null 2>&1; then
      python3 -c '
import fcntl, os, sys
try:
    fd = os.open(sys.argv[1], os.O_RDWR | os.O_NOCTTY)
    try:
        # Cycle KD_GRAPHICS -> KD_TEXT so fbcon re-commits its CRTC even if VT
        # was already in KD_TEXT when a DRM master exited without restoring it.
        if sys.argv[2] == "1":
            try:
                fcntl.ioctl(fd, 0x4B3A, 1)  # KD_GRAPHICS
            except OSError:
                pass
        fcntl.ioctl(fd, 0x4B3A, 0)  # KD_TEXT
    finally:
        os.close(fd)
except OSError:
    pass
' "$DIRECT_TTY" "$([ "$PROC_ROOT" = "/proc" ] && echo 1 || echo 0)" 2>/dev/null || true
    fi
    local fb_blank
    for fb_blank in "$SYSFS_ROOT"/class/graphics/fb*/blank; do
      [ -w "$fb_blank" ] && printf '0\n' > "$fb_blank" 2>/dev/null || true
    done
    command -v chvt >/dev/null 2>&1 && chvt 1 2>/dev/null || true
    stty sane < "$DIRECT_TTY" 2>/dev/null || true
    tty_print "\033[?25h"
  fi
}

rescue_menu() {
  local reason="$1" log_file="${2:-}" guest_alive="${3:-0}"
  local choice=""

  trap 'exit 0' TERM INT
  log "entering rescue console (guest_alive=$guest_alive): $reason"
  tty_ensure_text

  while true; do
    tty_print "\033[2J\033[H"
    tty_print "============================================================\n"
    tty_print "  xnulinux Direct Boot — Rescue / Control Console\n"
    tty_print "============================================================\n"
    tty_print "  Reason : $reason\n"
    [ -n "$log_file" ] && tty_print "  Log    : $log_file\n"
    tty_print "  Guest  : $([ "$guest_alive" = 1 ] && echo 'RUNNING (background)' || echo 'STOPPED')\n"
    tty_print "------------------------------------------------------------\n"
    if [ -n "$log_file" ] && [ -r "$log_file" ]; then
      tty_print "Recent log lines:\n"
      tty_print "$(tail -n 15 "$log_file" 2>/dev/null)\n"
      tty_print "------------------------------------------------------------\n"
    fi
    [ "$guest_alive" = 1 ] && tty_print "  [A] Return to macOS display (re-attach DRM/KMS)\n"
    tty_print "  [R] Restart macOS\n"
    [ -n "$log_file" ] && tty_print "  [L] View full log\n"
    tty_print "  [S] Linux Rescue Shell (/bin/bash)\n"
    tty_print "  [P] Power Off machine\n"
    tty_print "  [D] Reboot into default Linux\n"
    tty_print "============================================================\n"
    tty_print "Select action: "

    if [ -c "$DIRECT_TTY" ] && [ -r "$DIRECT_TTY" ] && [ "$DIRECT_TTY" != "/dev/null" ]; then
      local rrc=0
      while true; do
        rrc=0
        IFS= read -r -t 2 -n 1 choice < "$DIRECT_TTY" || rrc=$?
        [ "$rrc" -eq 0 ] && break
        # read timeout (>128) keeps looping so SIGTERM interrupts promptly
        [ "$rrc" -gt 128 ] && continue
        echo "eof"
        return 1
      done
    elif [ -r "$DIRECT_TTY" ] && [ "$DIRECT_TTY" != "/dev/null" ]; then
      IFS= read -r -n 1 choice < "$DIRECT_TTY" || { echo "eof"; return 1; }
    else
      IFS= read -r -n 1 choice || { echo "eof"; return 1; }
    fi
    tty_print "\n"

    case "${choice,,}" in
      a)
        if [ "$guest_alive" = 1 ]; then
          echo "reattach"
          return 0
        fi
        ;;
      r)
        echo "restart-guest"
        return 0
        ;;
      l)
        if [ -n "$log_file" ] && [ -r "$log_file" ]; then
          if [ -r "$DIRECT_TTY" ] && [ -w "$DIRECT_TTY" ]; then
            less "$log_file" < "$DIRECT_TTY" > "$DIRECT_TTY" 2>&1 || cat "$log_file" > "$DIRECT_TTY"
          else
            cat "$log_file"
          fi
        fi
        ;;
      s)
        tty_print "Starting Linux rescue shell (type 'exit' to return to menu)...\n"
        if [ -r "$DIRECT_TTY" ] && [ -w "$DIRECT_TTY" ]; then
          /bin/bash -l < "$DIRECT_TTY" > "$DIRECT_TTY" 2>&1 || true
        else
          /bin/bash || true
        fi
        ;;
      p)
        echo "poweroff"
        return 0
        ;;
      d)
        echo "reboot-default"
        return 0
        ;;
    esac
  done
}

do_poweroff() {
  sync || true
  if command -v systemctl >/dev/null 2>&1; then
    systemctl poweroff && return 0
  fi
  poweroff -f
}

do_reboot() {
  sync || true
  if command -v systemctl >/dev/null 2>&1; then
    systemctl reboot && return 0
  fi
  reboot -f
}

do_reboot_default() {
  if command -v grub-reboot >/dev/null 2>&1; then
    grub-reboot "$DEFAULT_GRUB_ENTRY" 2>/dev/null || true
  fi
  sync || true
  if command -v systemctl >/dev/null 2>&1; then
    systemctl reboot && return 0
  fi
  reboot -f
}

stage_firmware_blobs() {
  local kc_fw="xnu/kc-x86_64.bin" tc_fw=""
  if [ "$KC" = "$FIRMWARE_DIR/$kc_fw" ] && \
     { [ -z "$TRUSTCACHE" ] || [ "$(dirname "$TRUSTCACHE")" = "$FIRMWARE_DIR/xnu" ]; }; then
    [ -n "$TRUSTCACHE" ] && tc_fw="xnu/$(basename "$TRUSTCACHE")"
    STAGE_KC_FW="$kc_fw"
    STAGE_TC_FW="$tc_fw"
    return 0
  fi

  if mkdir -p "$FIRMWARE_DIR/xnu" 2>/dev/null && \
     { : > "$FIRMWARE_DIR/xnu/.write_probe"; } 2>/dev/null; then
    rm -f "$FIRMWARE_DIR/xnu/.write_probe"
    if [ "$KC" != "$FIRMWARE_DIR/$kc_fw" ]; then
      cmp -s "$KC" "$FIRMWARE_DIR/$kc_fw" 2>/dev/null || cp "$KC" "$FIRMWARE_DIR/$kc_fw"
    fi
    if [ -n "$TRUSTCACHE" ]; then
      tc_fw="xnu/macos26-os.tc"
      if [ "$TRUSTCACHE" != "$FIRMWARE_DIR/$tc_fw" ]; then
        cmp -s "$TRUSTCACHE" "$FIRMWARE_DIR/$tc_fw" 2>/dev/null || cp "$TRUSTCACHE" "$FIRMWARE_DIR/$tc_fw"
      fi
    fi
    STAGE_KC_FW="$kc_fw"
    STAGE_TC_FW="$tc_fw"
    return 0
  fi

  # Read-only /lib/firmware (SquashFS/EROFS appliance): route kernel request_firmware()
  # directly to persistent state directory via firmware_class.path.
  local fw_param="$SYSFS_ROOT/module/firmware_class/parameters/path"
  [ -w "$fw_param" ] || return 1

  local kc_dir kc_parent alt_root=""
  kc_dir=$(dirname "$KC")
  kc_parent=$(dirname "$kc_dir")
  if [ "$(basename "$kc_dir")" = "xnu" ] && \
     { [ -z "$TRUSTCACHE" ] || [ "$(dirname "$TRUSTCACHE")" = "$kc_dir" ]; }; then
    alt_root="$kc_parent"
    kc_fw="xnu/$(basename "$KC")"
    [ -n "$TRUSTCACHE" ] && tc_fw="xnu/$(basename "$TRUSTCACHE")"
  else
    alt_root="$RUN_DIR/firmware"
    mkdir -p "$alt_root/xnu"
    ln -sfn "$KC" "$alt_root/$kc_fw" 2>/dev/null || cp -f "$KC" "$alt_root/$kc_fw"
    if [ -n "$TRUSTCACHE" ]; then
      tc_fw="xnu/macos26-os.tc"
      ln -sfn "$TRUSTCACHE" "$alt_root/$tc_fw" 2>/dev/null || cp -f "$TRUSTCACHE" "$alt_root/$tc_fw"
    fi
  fi

  printf '%s' "$alt_root" > "$fw_param"
  STAGE_KC_FW="$kc_fw"
  STAGE_TC_FW="$tc_fw"
  return 0
}

maybe_mark_ab_good() {
  [ -r "$AB_STATE_FILE" ] || return 0
  [ -x "$AB_CTL_BIN" ] || return 0
  local pending=""
  pending=$(awk -F= '$1=="PENDING_SLOT"{print $2; exit}' "$AB_STATE_FILE" 2>/dev/null || true)
  [ -n "$pending" ] || return 0

  # Wait briefly until xnu.ko has registered /sys/module/xnu and xnud stays alive
  local i=0
  while [ "$i" -lt 30 ]; do
    if [ -d "$SYSFS_ROOT/module/xnu" ]; then
      if [ -n "$XNUD_PID" ] && kill -0 "$XNUD_PID" 2>/dev/null; then
        AB_STATE_FILE="$AB_STATE_FILE" PROC_ROOT="$PROC_ROOT" "$AB_CTL_BIN" mark-good >/dev/null 2>&1 || true
      fi
      return 0
    fi
    [ -n "$XNU_PID" ] && kill -0 "$XNU_PID" 2>/dev/null || return 0
    i=$((i + 1))
    sleep 0.1
  done
}

print_plan() {
  resolve_all
  cat <<PLAN
ARCH=$(uname -m)
KVER=$KVER
CPUS=$EFF_CPUS
HOSTCPUS=$HOSTCPUS
RAM_MB=$EFF_RAM_MB
CARVE_BASE=$ACTIVE_CARVE_BASE
CARVE_MB=$ACTIVE_CARVE_MB
MAC_MODEL=$MAC_MODEL
MAC_SERIAL=$MAC_SERIAL
MAC_SYSTEM_ID=$MAC_SYSTEM_ID
SMC_EFFECTIVE=$SMC_EFFECTIVE
SMC_ARGS=$SMC_ARGS
ROOTFS=$ROOTFS
APFS_LAYOUT=$APFS_LAYOUT
ROOT_UUID=$ROOT_UUID
BOOT_UUID=$BOOT_UUID
PREBOOT_UUID=$PREBOOT_UUID
DRM_CARD=$PROBED_DRM_CARD
DRM_CONNECTOR=$PROBED_DRM_CONN
FB_WIDTH=$FB_WIDTH
FB_HEIGHT=$FB_HEIGHT
FB_HZ=$FB_HZ
FB_HIDPI=$FB_HIDPI
GPU=$EFF_GPU
VK_ICD=$EFF_ICD
GPU_MODEL=$GPU_MODEL
GPU_VENDOR=$GPU_VENDOR
GPU_VRAM_MB=$GPU_VRAM_MB
AUDIO=$AUDIO
AUDIO_BACKEND=$AUDIO_BACKEND
ON_HALT=$ON_HALT
ON_RESTART=$ON_RESTART
BOOT_ARGS=$BOOT_ARGS
PLAN
}

run_one_session() {
  mkdir -p "$RUN_DIR" "$(dirname "$KEYSTORE")" "$(dirname "$NVRAM")"
  rm -f "$RUN_DIR/xnu-insmod.log" "$RUN_DIR/xnud.log" "$RUN_DIR/xm2v-server.log" "$RUN_DIR/xnud.ready"

  if [ "$(uname -m)" != "x86_64" ]; then
    LAST_REASON="host architecture must be x86_64 (found $(uname -m))"
    return 10
  fi
  if host_has_5lvl; then
    LAST_REASON="5-level paging (LA57) is active; kernel must boot with no5lvl"
    return 10
  fi

  local fki_ko xnu_ko
  if ! fki_ko=$(find_module_ko fki); then
    LAST_REASON="missing prebuilt fki.ko for kernel $KVER in $MOD_DIR (run x86-direct-install.sh install)"
    return 10
  fi
  if ! xnu_ko=$(find_module_ko xnu); then
    LAST_REASON="missing prebuilt xnu.ko for kernel $KVER in $MOD_DIR (run x86-direct-install.sh install)"
    return 10
  fi
  [ -r "$KC" ] || { LAST_REASON="missing kernel collection: $KC"; return 10; }
  [ -r "$ROOTFS" ] || { LAST_REASON="missing rootfs: $ROOTFS"; return 10; }
  [ -z "$TRUSTCACHE" ] || [ -r "$TRUSTCACHE" ] || { LAST_REASON="missing trustcache: $TRUSTCACHE"; return 10; }

  # Release Plymouth boot splash and let udev finish coldplug before probing DRM/PCI GPUs.
  if [ "$PROC_ROOT" = "/proc" ]; then
    command -v plymouth >/dev/null 2>&1 && plymouth quit 2>/dev/null || true
    command -v udevadm >/dev/null 2>&1 && udevadm settle --timeout=10 2>/dev/null || true
  fi

  if ! DRM_PROBE_RETRIES="${DRM_PROBE_RETRIES:-16}" resolve_all; then
    LAST_REASON="hardware/display/GPU resolution failed"
    log "ERROR: $LAST_REASON"
    return 10
  fi
  log "resolved: cpus=$EFF_CPUS hostcpus=${HOSTCPUS:-none} ram=${EFF_RAM_MB}MiB carve=${ACTIVE_CARVE_MB}MiB@${ACTIVE_CARVE_BASE:-dynamic} model=$MAC_MODEL smc=$SMC_EFFECTIVE drm=${PROBED_DRM_CARD}:${PROBED_DRM_CONN}(${FB_WIDTH}x${FB_HEIGHT}@${FB_HZ}Hz) gpu=$EFF_GPU audio=$AUDIO_BACKEND"

  # Stage Apple firmware blobs or point firmware_class.path to persistent state when read-only
  STAGE_KC_FW=""
  STAGE_TC_FW=""
  if ! stage_firmware_blobs; then
    LAST_REASON="firmware directory $FIRMWARE_DIR is read-only and firmware_class.path is unavailable"
    log "ERROR: $LAST_REASON"
    return 10
  fi
  local kc_fw="$STAGE_KC_FW" tc_arg=""
  [ -n "$STAGE_TC_FW" ] && tc_arg="trustcache=$STAGE_TC_FW"

  dmesg -n "$CONLEVEL" 2>/dev/null || true

  # Load fki.ko once (or reload if carve parameters changed)
  local fki_carve_args=""
  if [ "$ACTIVE_CARVE_MB" -gt 0 ] && [ -n "$ACTIVE_CARVE_BASE" ]; then
    fki_carve_args="carve_base=$ACTIVE_CARVE_BASE carve_mb=$ACTIVE_CARVE_MB"
  fi
  if [ ! -d "$SYSFS_ROOT/module/fki" ]; then
    if ! insmod "$fki_ko" $fki_carve_args $FKI_ARGS > "$RUN_DIR/xnu-insmod.log" 2>&1; then
      LAST_REASON="insmod $fki_ko failed: $(cat "$RUN_DIR/xnu-insmod.log" 2>/dev/null)"
      return 10
    fi
  fi

  if [ "$NET" != "off" ] && [ -r "$NET_UP_BIN" ]; then
    NET_BRIDGE="$NET_BRIDGE" bash "$NET_UP_BIN" > "$RUN_DIR/net.log" 2>&1 || true
    # Ensure NAT works even when Wi-Fi/DHCP associates after direct boot starts.
    if [ -z "$NET_BRIDGE" ] && command -v iptables >/dev/null 2>&1; then
      iptables -t nat -C POSTROUTING -s 192.168.77.0/24 ! -o xnu0 -j MASQUERADE 2>/dev/null || \
        iptables -t nat -A POSTROUTING -s 192.168.77.0/24 ! -o xnu0 -j MASQUERADE 2>/dev/null || true
    fi
  fi

  truncate -s 0 "$CONSOLE_IN" "$INPUT_IN" 2>/dev/null || true
  chmod 0666 "$CONSOLE_IN" "$INPUT_IN" 2>/dev/null || true
  [ -f "$KEYSTORE" ] || truncate -s 1M "$KEYSTORE"
  [ -f "$NVRAM" ] || truncate -s 64K "$NVRAM"

  if [ -z "$ROOT_UUID" ] && [ "$FSCK_AUTO" = "1" ] && [ -r "$LIBEXEC_DIR/x86-hfs.sh" ]; then
    . "$LIBEXEC_DIR/x86-hfs.sh"
    local fsck_bin
    fsck_bin=$(command -v fsck.hfsplus || true)
    if [ -n "$fsck_bin" ] && { hfs_is_dirty "$ROOTFS" || ! "$fsck_bin" -n "$ROOTFS" >/dev/null 2>&1; }; then
      "$fsck_bin" -fy "$ROOTFS" >/dev/null 2>&1 || true
    fi
  fi

  host_tuning_apply

  local disk_args=()
  if [ -n "$ROOT_UUID" ]; then
    disk_args=(disk="\"$ROOTFS\"" root_uuid="$ROOT_UUID")
    [ -n "$BOOT_UUID" ] && disk_args+=(boot_uuid="$BOOT_UUID")
    [ -n "$PREBOOT_UUID" ] && disk_args+=(preboot_uuid="$PREBOOT_UUID")
  else
    disk_args=(hostdisk="\"$ROOTFS\"" hostdisk_rw=1)
    [ -n "$DATA_DISK" ] && disk_args+=(disk="\"$DATA_DISK\"")
  fi

  local fb_scale=1
  [ "$FB_HIDPI" = "1" ] && fb_scale=2
  local fb_args=(fb_width="$FB_WIDTH" fb_height="$FB_HEIGHT" fb_hz="$FB_HZ" fb_scale="$fb_scale" fb_dump_ms=0)

  local id_args=(model="\"$MAC_MODEL\"" serial="\"$MAC_SERIAL\"")
  [ -n "$MAC_SYSTEM_ID" ] && id_args+=(system_id="\"$MAC_SYSTEM_ID\"")
  [ -n "$GPU_MODEL" ] && id_args+=(gpu_model="\"$GPU_MODEL\"")
  [ -n "$GPU_VENDOR" ] && [ "$GPU_VENDOR" != "0" ] && id_args+=(gpu_vendor="$GPU_VENDOR")
  [ -n "$GPU_VRAM_MB" ] && [ "$GPU_VRAM_MB" != "0" ] && id_args+=(gpu_vram_mb="$GPU_VRAM_MB")

  local xnu_extra=()
  [ -n "$tc_arg" ] && xnu_extra+=("$tc_arg")
  if [ "$ACTIVE_CARVE_MB" -eq 0 ]; then
    [ -n "$RAM_INIT_MB" ] && xnu_extra+=(ram_init_mb="$RAM_INIT_MB")
    [ -n "$RAM_MIN_MB" ] && xnu_extra+=(ram_min_mb="$RAM_MIN_MB")
    [ -n "$HOST_RESERVE_MB" ] && xnu_extra+=(host_reserve_mb="$HOST_RESERVE_MB")
  fi
  if [ -n "$XNU_ARGS" ]; then
    # shellcheck disable=SC2206
    xnu_extra+=($XNU_ARGS)
  fi

  # Launch unified xnud (GPU bridge + supervised xm2v-server + early-black DRM + evdev + audio + USB storage)
  if ! start_xnud; then
    stop_helpers
    host_tuning_restore
    LAST_REASON="xnud startup failed (check $RUN_DIR/xnud.log and $RUN_DIR/xm2v-server.log)"
    return 10
  fi

  local boot_start
  boot_start=$(date +%s)
  insmod "$xnu_ko" mode=4 image="$kc_fw" \
    ram_mb="$EFF_RAM_MB" cpus="$EFF_CPUS" idle_max=0 \
    "${disk_args[@]}" \
    console_in="\"$CONSOLE_IN\"" input_in="\"$INPUT_IN\"" keystore="\"$KEYSTORE\"" nvram="\"$NVRAM\"" \
    "${id_args[@]}" "${fb_args[@]}" \
    boot_args="\"$BOOT_ARGS\"" \
    "${xnu_extra[@]}" \
    > "$RUN_DIR/xnu-insmod.log" 2>&1 &
  XNU_PID=$!
  maybe_mark_ab_good

  # Event-driven monitoring loop (zero polling): react immediately to xnu.ko, xnud, or SIGUSR1 hotkey.
  while true; do
    local exited_pid="" rc=0
    if [ "$HOTKEY_PRESSED" != 1 ]; then
      if [ -n "$XNUD_PID" ] && [ -n "$XNU_PID" ]; then
        rc=0
        wait -n -p exited_pid "$XNU_PID" "$XNUD_PID" || rc=$?
      elif [ -n "$XNU_PID" ]; then
        rc=0
        wait "$XNU_PID" || rc=$?
        exited_pid="$XNU_PID"
      else
        break
      fi
    fi

    if [ "$STOPPING" = 1 ]; then
      LAST_REASON="stopped by host signal"
      LAST_LOG=$(collect_run_log "$boot_start")
      return 3
    fi

    if [ "$HOTKEY_PRESSED" = 1 ]; then
      HOTKEY_PRESSED=0
      # xnud suspended DRM + evdev (keeping GPU/audio/USB live) and sent SIGUSR1
      local live_log action
      live_log=$(collect_run_log "$boot_start")
      action=$(rescue_menu "Escape hotkey pressed (Ctrl+Alt+F12 / Backspace)" "$live_log" 1) || action="eof"
      case "$action" in
        reattach)
          if [ -n "$XNU_PID" ] && kill -0 "$XNU_PID" 2>/dev/null && \
             [ -n "$XNUD_PID" ] && kill -0 "$XNUD_PID" 2>/dev/null; then
            kill -USR1 "$XNUD_PID" 2>/dev/null || true
            continue
          fi
          ;;
        restart-guest)
          stop_guest
          return 5
          ;;
        poweroff)
          stop_guest
          do_poweroff
          return 3
          ;;
        reboot-default)
          stop_guest
          do_reboot_default
          return 3
          ;;
        *)
          stop_guest
          return 3
          ;;
      esac
    fi

    if [ -n "$exited_pid" ] && [ "$exited_pid" = "$XNUD_PID" ]; then
      XNUD_PID=""
      if [ "$rc" -ne 0 ]; then
        stop_guest
        LAST_LOG=$(collect_run_log "$boot_start")
        LAST_REASON="xnud display failed or timed out waiting for /dev/xnu-fb (xnud exit $rc)"
        return 10
      else
        # xnud exited 0 (normally /dev/xnu-fb closed because guest halted); wait for xnu.ko to finish
        continue
      fi
    fi

    if [ -n "$exited_pid" ] && [ "$exited_pid" = "$XNU_PID" ]; then
      XNU_PID=""
      stop_helpers
      if [ -d "$SYSFS_ROOT/module/xnu" ]; then
        rmmod xnu 2>/dev/null || true
      fi
      host_tuning_restore
      LAST_LOG=$(collect_run_log "$boot_start")
      local outcome
      outcome=$(classify_run_log "$LAST_LOG")
      case "$outcome" in
        halt)
          LAST_REASON="macOS shut down cleanly"
          return 0
          ;;
        restart)
          LAST_REASON="macOS requested restart"
          return 4
          ;;
        stopped)
          LAST_REASON="macOS stopped by host"
          return 3
          ;;
        panic)
          LAST_REASON="XNU kernel panic"
          return 2
          ;;
        *)
          LAST_REASON="macOS exited unexpectedly (insmod exit $rc)"
          return 10
          ;;
      esac
    fi
  done
}

on_term() {
  STOPPING=1
  stop_guest
  exit 0
}

on_hotkey() {
  HOTKEY_PRESSED=1
}

case "${1:-run}" in
  plan)
    print_plan
    exit 0
    ;;
  stop)
    stop_guest
    exit 0
    ;;
  run|"")
    ;;
  *)
    echo "Usage: $0 [run|plan|stop]" >&2
    exit 2
    ;;
esac

trap on_term TERM INT
trap on_hotkey USR1

while true; do
  LAST_REASON=""
  LAST_LOG=""
  session_rc=0
  run_one_session || session_rc=$?

  case "$session_rc" in
    0)
      case "$ON_HALT" in
        poweroff) do_poweroff; exit 0 ;;
        exit)     exit 0 ;;
        rescue)   ;;
        *)        do_poweroff; exit 0 ;;
      esac
      ;;
    3)
      exit 0
      ;;
    4)
      case "$ON_RESTART" in
        reboot)        do_reboot; exit 0 ;;
        guest-restart) continue ;;
        exit)          exit 4 ;;
        rescue)        ;;
        *)             do_reboot; exit 0 ;;
      esac
      ;;
    5)
      # Explicit guest restart from escape hotkey menu
      continue
      ;;
  esac

  # Panic, startup failure, or ON_HALT/ON_RESTART=rescue -> tty1 Rescue Menu
  action=$(rescue_menu "${LAST_REASON:-unknown failure}" "$LAST_LOG" 0) || action="eof"
  case "$action" in
    restart-guest)  continue ;;
    poweroff)       do_poweroff; exit 0 ;;
    reboot-default) do_reboot_default; exit 0 ;;
    *)              exit 1 ;;
  esac
done
