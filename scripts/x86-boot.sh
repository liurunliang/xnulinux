#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Native / bare-metal x86_64 Linux runner for hosted macOS 26.x (Intel).
#
# Builds fki.ko and xnu.ko against the running x86_64 kernel, checks host
# prerequisites (4-level paging, nokaslr, ibt=off, pti=off, memmap= carve-out),
# loads fki.ko, configures xnu0 networking, installs the linked x86_64 kernel
# collection and trustcache under /lib/firmware/xnu/, and boots macOS 26.x
# natively in Ring 0 / Ring 3 with zero hypervisor.
#
# Usage:
#   scripts/x86-boot.sh check        dry-run host & artifact check (no sudo needed)
#   scripts/x86-boot.sh install-grub add a standalone GRUB entry + /etc/xnulinux-x86.conf (leaves default entry untouched)
#   scripts/x86-boot.sh boot-once    arm one-shot GRUB next_entry for the xnulinux entry (next reboot only)
#   scripts/x86-boot.sh remove-grub  remove the standalone GRUB entry + /etc/xnulinux-x86.conf
#   scripts/x86-boot.sh              build, sign (if Secure Boot), load, and boot hosted macOS (detached)
#   scripts/x86-boot.sh --wait       wait and log the run (0 halt/stop, 2 panic, 3 other end, 4 guest restart)
#   scripts/x86-boot.sh stop         sync, stop XNU cleanly via stop_run, and unload xnu.ko
#
# Configuration (/etc/xnulinux-x86.conf, then environment overrides):
#   KC          (build/macos26-intel/kc-x86_64.bin)    linked x86_64 MH_FILESET kernel collection
#   ROOTFS      (build/macos26-intel/macos26-root.hfs) writable HFS+ macOS 26 rootfs (hostdisk=)
#   TRUSTCACHE  (build/macos26-intel/macos26-os.tc)    merged static trustcache
#   DATA_DISK   (empty; optional XnuDisk image/block device passed as disk=)
#   CARVE_BASE  (0x120000000)   must match Linux boot param memmap=${CARVE_MB}M\$${CARVE_BASE}
#   CARVE_MB    (2048)          physically contiguous DRAM carve-out (MiB)
#   RAM_MB      ($CARVE_MB)     RAM handed to XNU (MiB, <= CARVE_MB)
#   CPUS        (4)             hosted XNU SMP CPU count (1..32)
#   FB_WIDTH    (1280)          XnuFramebuffer width (0 disables framebuffer)
#   FB_HEIGHT   (800)           XnuFramebuffer height (0 disables framebuffer)
#   FB_DUMP     (/dev/shm/xnu-x86-fb.raw)  RAM-backed raw BGRA framebuffer + 8-byte seqlock
#   FB_DUMP_MS  (33)            framebuffer flush interval in ms (~30 FPS)
#   CONSOLE_IN  (/var/tmp/xnu-x86-console-in)
#   INPUT_IN    (/var/tmp/xnu-x86-input)
#   KEYSTORE    (/var/tmp/xnu-x86-keystore.bin)
#   NET         (auto|off)      configure xnu0 + NAT/DHCP via scripts/vm-net-up.sh
#   GPU         (auto|local-vk|remote|off)  GPU bridge: local-vk runs host xm2v-server + xm2v-relay
#   VK_ICD      (auto)          Vulkan ICD JSON for GPU=local-vk (auto-picks AMD/NVIDIA/Intel/Lavapipe)
#   XM2V_PORT   (7001)          localhost TCP port for local xm2v-server <-> xm2v-relay
#   GPU_REMOTE  (host:port)     remote xm2v-server address (required when GPU=remote)
#   FSCK_AUTO   (1)             auto-check/repair HFS+ rootfs with fsck.hfsplus before boot
#   MOK_KEY     (/var/lib/dkms/mok.key)  MOK private key for Secure Boot module signing
#   MOK_CERT    (/var/lib/dkms/mok.pub)  MOK public certificate enrolled in UEFI Secure Boot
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
TRUSTCACHE=${TRUSTCACHE:-$ROOT/build/macos26-intel/macos26-os.tc}
DATA_DISK=${DATA_DISK:-}
CARVE_BASE=${CARVE_BASE:-0x120000000}
CARVE_MB=${CARVE_MB:-2048}
RAM_MB=${RAM_MB:-$CARVE_MB}
CPUS=${CPUS:-4}
FB_WIDTH=${FB_WIDTH:-1280}
FB_HEIGHT=${FB_HEIGHT:-800}
FB_DUMP=${FB_DUMP:-/dev/shm/xnu-x86-fb.raw}
FB_DUMP_MS=${FB_DUMP_MS:-33}
CONSOLE_IN=${CONSOLE_IN:-/var/tmp/xnu-x86-console-in}
INPUT_IN=${INPUT_IN:-/var/tmp/xnu-x86-input}
KEYSTORE=${KEYSTORE:-/var/tmp/xnu-x86-keystore.bin}
NET=${NET:-auto}
GPU=${GPU:-auto}
VK_ICD=${VK_ICD:-}
XM2V_PORT=${XM2V_PORT:-7001}
GPU_REMOTE=${GPU_REMOTE:-}
FSCK_AUTO=${FSCK_AUTO:-1}
MOK_KEY=${MOK_KEY:-/var/lib/dkms/mok.key}
MOK_CERT=${MOK_CERT:-/var/lib/dkms/mok.pub}
SIGN_MODULES=${SIGN_MODULES:-auto}
_USER_BOOT_ARGS=${BOOT_ARGS:-}
BOOT_ARGS=${BOOT_ARGS:-"debug=0x14e serial=3 -v -no_shared_cr3 -pmap_pcid_disable -nomt_core cpus=$CPUS rd=md0 amfi_get_out_of_my_way=1 lp-sip0=2050 bt-transport-override=10"}
XNU_ARGS=${XNU_ARGS:-}

# Resolve relative paths against caller's working directory before cd $ROOT
for v in KC ROOTFS TRUSTCACHE DATA_DISK; do
  val=${!v:-}
  if [ -n "$val" ] && [[ "$val" != /* ]]; then
    printf -v "$v" %s "$PWD/$val"
  fi
done
# Auto-load sibling .conf (ROOT_UUID/BOOT_UUID/PREBOOT_UUID) for APFS disk images
if [ -z "$ROOT_UUID" ] && [ -f "${ROOTFS%.*}.conf" ]; then
  . "${ROOTFS%.*}.conf"
fi
if [ -n "$ROOT_UUID" ] && [ -z "$_USER_BOOT_ARGS" ]; then
  BOOT_ARGS="debug=0x14e serial=3 -v -no_shared_cr3 -pmap_pcid_disable -nomt_core cpus=$CPUS amfi_get_out_of_my_way=1 lp-sip0=2050 bt-transport-override=10"
fi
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

gpu_stop() {
  sudo systemctl stop xnudrmd xnudrm-server 2>/dev/null || true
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
EOF
  echo "Wrote $conf_file"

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
BOOT_DEV="\$(\${grub_probe:-grub-probe} --target=device /boot)"
VMLINUZ="\$(make_system_path_relative_to_its_root "/boot/vmlinuz-\${KVER}")"
INITRD="\$(make_system_path_relative_to_its_root "/boot/initrd.img-\${KVER}")"

cat <<ENTRY
menuentry 'Debian GNU/Linux (xnulinux x86_64, Linux \${KVER})' --class debian --class gnu-linux --class gnu --class os \\\$menuentry_id_option 'xnulinux-x86_64-\${KVER}' {
	load_video
	insmod gzio
\$(prepare_grub_to_access_device "\${BOOT_DEV}" | sed 's/^/\t/')
	echo	'Loading Linux \${KVER} (xnulinux x86_64: nokaslr no5lvl ibt=off pti=off memmap=\${CARVE_MB}M\\\$\${CARVE_BASE}) ...'
	linux	\${VMLINUZ} root=UUID=\${ROOT_UUID} ro quiet nokaslr no5lvl ibt=off pti=off nmi_watchdog=0 'memmap=\${CARVE_MB}M\\\$\${CARVE_BASE}'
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

  cmdline=$(cat /proc/cmdline)
  local missing_flags=()
  for opt in nokaslr no5lvl ibt=off pti=off; do
    if grep -qw "$opt" <<< "$cmdline"; then
      echo "  [OK]   kernel cmdline: $opt"
    else
      echo "  [WARN] kernel cmdline missing: $opt"
      missing_flags+=("$opt")
    fi
  done
  if grep -qiE "memmap=${CARVE_MB}M\\\$(${CARVE_BASE})" <<< "$cmdline"; then
    echo "  [OK]   kernel cmdline: memmap=${CARVE_MB}M\$${CARVE_BASE} present"
  else
    echo "  [WARN] kernel cmdline missing: memmap=${CARVE_MB}M\$${CARVE_BASE}"
    missing_flags+=("memmap=${CARVE_MB}M\\\$${CARVE_BASE}")
  fi
  if [ "${#missing_flags[@]}" -gt 0 ]; then
    echo ""
    echo "  To add a standalone bare-metal GRUB entry (without changing your default Linux entry), run:"
    echo "    scripts/x86-boot.sh install-grub"
    echo "  (Or test without modifying host GRUB using scripts/x86-m1-vm.sh under QEMU/KVM.)"
    ok=0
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
  if [ -n "$DATA_DISK" ]; then
    if [ -r "$DATA_DISK" ]; then
      echo "  [OK]   DATA_DISK: $DATA_DISK"
    else
      echo "  [FAIL] missing DATA_DISK: $DATA_DISK" >&2
      ok=0
    fi
  fi
  local eff_gpu icd
  eff_gpu=$(resolve_gpu_mode)
  if [ "$eff_gpu" = "local-vk" ]; then
    if [ -x "$ROOT/gpu/xnu-m2v-remote/xm2v-server" ] && icd=$(pick_vk_icd); then
      echo "  [OK]   GPU=local-vk (xm2v-server + xm2v-relay on 127.0.0.1:$XM2V_PORT, ICD=$(basename "$icd"))"
    else
      echo "  [FAIL] GPU=local-vk requires gpu/xnu-m2v-remote/xm2v-server and a Vulkan ICD" >&2
      ok=0
    fi
  elif [ "$eff_gpu" = "remote" ]; then
    if [[ "$GPU_REMOTE" == *:* ]] && [ -n "${GPU_REMOTE%:*}" ] && [ -n "${GPU_REMOTE##*:}" ]; then
      echo "  [OK]   GPU=remote ($GPU_REMOTE via xm2v-relay)"
    else
      echo "  [FAIL] GPU=remote requires GPU_REMOTE=host:port" >&2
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
    cpuidle_back
    irqs_back
    echo "no hosted x86_64 system is running"
    exit 0
  fi
  if [ -w "$CONSOLE_IN" ]; then
    printf 'sync; halt -q\n' >> "$CONSOLE_IN"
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

# Warn if any required x86_64 host kernel cmdline flags are missing
CMDLINE=$(cat /proc/cmdline)
for opt in nokaslr no5lvl ibt=off pti=off; do
  grep -qw "$opt" <<< "$CMDLINE" || {
    echo "x86-boot: host Linux cmdline lacks '$opt' (run 'scripts/x86-boot.sh check' for GRUB setup)" >&2
    exit 1
  }
done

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

# Load or reload fki.ko with the reserved memmap= carve-out
FKI_SHA=$(sha256sum fki-ko/fki.ko | awk '{print $1}')
FKI_STAMP="$FKI_SHA:$CARVE_BASE:$CARVE_MB:${FKI_ARGS:-}"
if [ ! -d /sys/module/fki ] || [ "$(cat /run/xnu-x86-fki.stamp 2>/dev/null || true)" != "$FKI_STAMP" ]; then
  [ ! -d /sys/module/fki ] || sudo rmmod fki
  sudo insmod fki-ko/fki.ko carve_base="$CARVE_BASE" carve_mb="$CARVE_MB" ${FKI_ARGS:-}
  echo "$FKI_STAMP" | sudo tee /run/xnu-x86-fki.stamp >/dev/null
fi

if [ "$NET" != "off" ]; then
  bash scripts/vm-net-up.sh
fi

# Host communication files (world-readable FB / writable input so unprivileged xnu-viewer.py works)
sudo truncate -s 0 "$CONSOLE_IN" "$INPUT_IN" "$FB_DUMP" /var/tmp/xnu-x86-insmod.log
sudo chmod 0666 "$CONSOLE_IN" "$INPUT_IN" /var/tmp/xnu-x86-insmod.log
sudo chmod 0644 "$FB_DUMP"
[ -f "$KEYSTORE" ] || sudo truncate -s 1M "$KEYSTORE"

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
RELAY_HOST=""
RELAY_PORT=""
if [ "$EFF_GPU" = "local-vk" ]; then
  [ -x "$ROOT/gpu/xnu-m2v-remote/xm2v-server" ] || {
    echo "gpu: missing $ROOT/gpu/xnu-m2v-remote/xm2v-server" >&2
    cpuidle_back; irqs_back; exit 1
  }
  ICD=$(pick_vk_icd) || {
    echo "gpu: no host Vulkan ICD found (set VK_ICD=... or GPU=off)" >&2
    cpuidle_back; irqs_back; exit 1
  }
  sudo systemd-run -q --unit xnudrm-server --collect ${HOSTCPUS:+-p CPUAffinity="$HOSTCPUS"} \
    "$ROOT/gpu/xnu-m2v-remote/xm2v-server" "127.0.0.1:${XM2V_PORT}" libvulkan.so.1 "$ICD"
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
  RELAY_HOST="127.0.0.1"
  RELAY_PORT="$XM2V_PORT"
elif [ "$EFF_GPU" = "remote" ]; then
  : "${GPU_REMOTE:?GPU=remote needs GPU_REMOTE=host:port (the machine running xm2v-server)}"
  RELAY_HOST="${GPU_REMOTE%:*}"
  RELAY_PORT="${GPU_REMOTE##*:}"
elif [ "$EFF_GPU" != "off" ]; then
  echo "x86-boot: unsupported GPU=$GPU (use auto, local-vk, remote, or off)" >&2
  cpuidle_back; irqs_back; exit 1
fi

if [ -n "$RELAY_HOST" ]; then
  [ -x "$ROOT/gpu/xnu-m2v-remote/xm2v-relay" ] || bash gpu/xnu-m2v-remote/build.sh relay
  sudo systemd-run -q --unit xnudrmd --collect ${HOSTCPUS:+-p CPUAffinity="$HOSTCPUS"} \
    "$ROOT/gpu/xnu-m2v-remote/xm2v-relay" "$RELAY_HOST" "$RELAY_PORT"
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
    echo "gpu: local Vulkan Metal acceleration ready (ICD=$(basename "$ICD"), units: xnudrm-server + xnudrmd)"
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
FB_ARGS=""
if [ "$FB_WIDTH" -gt 0 ] && [ "$FB_HEIGHT" -gt 0 ]; then
  FB_ARGS="fb_width=$FB_WIDTH fb_height=$FB_HEIGHT fb_dump=$FB_DUMP fb_dump_ms=$FB_DUMP_MS"
fi

# On genuine Intel Mac hardware (ACPI APP0001 Apple SMC at I/O 0x300..0x31f),
# release Linux's applesmc driver while XNU runs so Apple's unmodified
# AppleSMC.kext + Dont_Steal_Mac_OS_X.kext can talk directly to the physical SMC.
if [ -d /sys/bus/acpi/devices/APP0001:00 ]; then
  if [ -d /sys/module/applesmc ]; then
    sudo modprobe -r applesmc 2>/dev/null || true
  fi
  if [ ! -d /sys/module/applesmc ] && ! sudo grep -q '0300-031f : applesmc' /proc/ioports 2>/dev/null; then
    BOOT_ARGS="$BOOT_ARGS xnu_hw_smc=1"
    echo "smc: genuine Intel Mac hardware SMC (APP0001 @ 0x300..0x31f) exposed to AppleSMC.kext"
  fi
fi

START=$(date +%s)
sudo setsid nohup insmod xnu-ko/xnu.ko mode=4 image=xnu/kc-x86_64.bin \
  ram_mb="$RAM_MB" cpus="$CPUS" idle_max=0 \
  $DISK_ARGS $TC_ARG \
  console_in="$CONSOLE_IN" input_in="$INPUT_IN" keystore="$KEYSTORE" \
  $FB_ARGS \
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
  echo "hosted macOS 26.x (x86_64, $CPUS CPUs, ${RAM_MB} MiB, GPU=$EFF_GPU) booting:"
  echo "  live desktop:   python3 tools/hosted/xnu-viewer.py --fb $FB_DUMP --input $INPUT_IN --width $FB_WIDTH --height $FB_HEIGHT"
  echo "  console output: sudo journalctl -k -f -o cat | sed -un 's/^fki: xnu-cons] //p'"
  echo "  console input:  echo '<cmd>' >> $CONSOLE_IN"
  echo "  HID input:      python3 tools/hosted/xnu-input.py --file $INPUT_IN --screen ${FB_WIDTH}x${FB_HEIGHT} ..."
  echo "  screenshot:     python3 tools/hosted/fb2png.py $FB_DUMP $FB_WIDTH $FB_HEIGHT screen.png"
  echo "  stop:           scripts/x86-boot.sh stop"
fi

[ "$WAIT" = 1 ] || exit 0

collect() {
  local LOGDIR=/var/log/xnulinux LOG
  if [ -d /sys/module/xnu ]; then
    sudo rmmod xnu 2>/dev/null || [ ! -d /sys/module/xnu ] || echo "xnu.ko did not unload" >&2
  fi
  gpu_stop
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
