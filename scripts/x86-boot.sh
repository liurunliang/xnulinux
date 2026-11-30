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
#   scripts/x86-boot.sh check    dry-run host & artifact check (no sudo needed)
#   scripts/x86-boot.sh          build, load, and boot hosted macOS (detached)
#   scripts/x86-boot.sh --wait   boot and wait until halt/stop/panic (logs to /var/log/xnulinux/)
#   scripts/x86-boot.sh stop     sync, stop XNU cleanly via stop_run, and unload xnu.ko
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
#   FB_DUMP     (/var/tmp/xnu-x86-fb.raw)
#   FB_DUMP_MS  (500)
#   CONSOLE_IN  (/var/tmp/xnu-x86-console-in)
#   INPUT_IN    (/var/tmp/xnu-x86-input)
#   KEYSTORE    (/var/tmp/xnu-x86-keystore.bin)
#   NET         (auto|off)      configure xnu0 + NAT/DHCP via scripts/vm-net-up.sh
#   GPU         (off|remote)    GPU bridge mode; GPU=remote runs xm2v-relay (gpu/xnu-m2v-remote)
#   GPU_REMOTE  (host:port)     remote xm2v-server address (required when GPU=remote)
#   BOOT_ARGS   (default serial/multi-user Intel boot args)
#   XNU_ARGS    (extra xnu.ko module parameters)
set -euo pipefail
export PATH="/usr/sbin:/sbin:$PATH"

ROOT=$(cd "$(dirname "$0")/.." && pwd)
[ -f /etc/xnulinux-x86.conf ] && . /etc/xnulinux-x86.conf

KC=${KC:-$ROOT/build/macos26-intel/kc-x86_64.bin}
ROOTFS=${ROOTFS:-$ROOT/build/macos26-intel/macos26-root.hfs}
TRUSTCACHE=${TRUSTCACHE:-$ROOT/build/macos26-intel/macos26-os.tc}
DATA_DISK=${DATA_DISK:-}
CARVE_BASE=${CARVE_BASE:-0x120000000}
CARVE_MB=${CARVE_MB:-2048}
RAM_MB=${RAM_MB:-$CARVE_MB}
CPUS=${CPUS:-4}
FB_WIDTH=${FB_WIDTH:-1280}
FB_HEIGHT=${FB_HEIGHT:-800}
FB_DUMP=${FB_DUMP:-/var/tmp/xnu-x86-fb.raw}
FB_DUMP_MS=${FB_DUMP_MS:-500}
CONSOLE_IN=${CONSOLE_IN:-/var/tmp/xnu-x86-console-in}
INPUT_IN=${INPUT_IN:-/var/tmp/xnu-x86-input}
KEYSTORE=${KEYSTORE:-/var/tmp/xnu-x86-keystore.bin}
NET=${NET:-auto}
GPU=${GPU:-off}
GPU_REMOTE=${GPU_REMOTE:-}
BOOT_ARGS=${BOOT_ARGS:-"debug=0x14e serial=3 -v -no_shared_cr3 -pmap_pcid_disable -nomt_core cpus=$CPUS rd=md0 amfi_get_out_of_my_way=1 lp-sip0=2050"}
XNU_ARGS=${XNU_ARGS:-}

# Resolve relative paths against caller's working directory before cd $ROOT
for v in KC ROOTFS TRUSTCACHE DATA_DISK; do
  val=${!v:-}
  if [ -n "$val" ] && [[ "$val" != /* ]]; then
    printf -v "$v" %s "$PWD/$val"
  fi
done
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
  if grep -qE "memmap=${CARVE_MB}M\\\$(${CARVE_BASE}|0x[0-9a-fA-F]+)" <<< "$cmdline"; then
    echo "  [OK]   kernel cmdline: memmap= carve-out present"
  else
    echo "  [WARN] kernel cmdline missing: memmap=${CARVE_MB}M\$${CARVE_BASE}"
    missing_flags+=("memmap=${CARVE_MB}M\\\$${CARVE_BASE}")
  fi
  if [ "${#missing_flags[@]}" -gt 0 ]; then
    echo ""
    echo "  To boot natively on bare-metal x86_64 Linux, add to GRUB_CMDLINE_LINUX_DEFAULT:"
    echo "    nokaslr no5lvl ibt=off pti=off nmi_watchdog=0 memmap=${CARVE_MB}M\\\$${CARVE_BASE}"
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
  if [ "$GPU" = "remote" ]; then
    if [[ "$GPU_REMOTE" == *:* ]] && [ -n "${GPU_REMOTE%:*}" ] && [ -n "${GPU_REMOTE##*:}" ]; then
      echo "  [OK]   GPU=remote ($GPU_REMOTE via xm2v-relay)"
    else
      echo "  [FAIL] GPU=remote requires GPU_REMOTE=host:port" >&2
      ok=0
    fi
  elif [ "$GPU" != "off" ]; then
    echo "  [FAIL] unsupported GPU=$GPU (use off or remote)" >&2
    ok=0
  fi
  [ "$ok" = 1 ] && echo "=== Host ready for scripts/x86-boot.sh ===" || return 1
}

if [ "${1:-}" = "check" ]; then
  check_host
  exit $?
fi

if [ "${1:-}" = "stop" ]; then
  if [ ! -d /sys/module/xnu ]; then
    sudo systemctl stop xnudrmd 2>/dev/null || true
    cpuidle_back
    irqs_back
    echo "no hosted x86_64 system is running"
    exit 0
  fi
  [ -w "$CONSOLE_IN" ] && printf 'sync\n' >> "$CONSOLE_IN" && sleep 2
  if [ -e /sys/module/xnu/parameters/stop_run ]; then
    echo 1 | sudo tee /sys/module/xnu/parameters/stop_run >/dev/null
  fi
  for _ in $(seq 1 300); do
    pgrep -f "insmod xnu-ko/xnu.ko" >/dev/null || break
    sleep 0.2
  done
  if [ -d /sys/module/xnu ]; then
    e=$(sudo rmmod xnu 2>&1) || [ ! -d /sys/module/xnu ] || { echo "$e" >&2; exit 1; }
  fi
  sudo systemctl stop xnudrmd 2>/dev/null || true
  cpuidle_back
  irqs_back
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
if [ "$(cat /sys/module/fki/srcversion 2>/dev/null || true)" != "$(modinfo -F srcversion fki-ko/fki.ko)" ] || \
   [ ! -d /sys/module/fki ]; then
  [ ! -d /sys/module/fki ] || sudo rmmod fki
  sudo insmod fki-ko/fki.ko carve_base="$CARVE_BASE" carve_mb="$CARVE_MB" ${FKI_ARGS:-}
fi

if [ "$NET" != "off" ]; then
  bash scripts/vm-net-up.sh
fi

# Host communication files
: > "$CONSOLE_IN"
: > "$INPUT_IN"
: > "$FB_DUMP"
[ -f "$KEYSTORE" ] || truncate -s 1M "$KEYSTORE"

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

# Start xm2v-relay on /dev/xnu-hostcall BEFORE insmod xnu.ko when GPU=remote
sudo systemctl stop xnudrmd 2>/dev/null || true
sudo systemctl reset-failed xnudrmd 2>/dev/null || true
if [ "$GPU" = "remote" ]; then
  : "${GPU_REMOTE:?GPU=remote needs GPU_REMOTE=host:port (the machine running xm2v-server)}"
  bash gpu/xnu-m2v-remote/build.sh relay
  sudo systemd-run -q --unit xnudrmd --collect ${HOSTCPUS:+-p CPUAffinity="$HOSTCPUS"} \
    "$ROOT/gpu/xnu-m2v-remote/xm2v-relay" "${GPU_REMOTE%:*}" "${GPU_REMOTE##*:}"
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
    sudo systemctl stop xnudrmd 2>/dev/null || true
    cpuidle_back
    irqs_back
    exit 1
  fi
  echo "gpu: remote renderer $GPU_REMOTE (xm2v-relay: journalctl -u xnudrmd)"
  BOOT_ARGS="$BOOT_ARGS xm2v-remote=1"
elif [ "$GPU" != "off" ]; then
  echo "x86-boot: unsupported GPU=$GPU (use off or remote)" >&2
  cpuidle_back
  irqs_back
  exit 1
fi

DISK_ARG=""
[ -n "$DATA_DISK" ] && DISK_ARG="disk=$DATA_DISK"
FB_ARGS=""
if [ "$FB_WIDTH" -gt 0 ] && [ "$FB_HEIGHT" -gt 0 ]; then
  FB_ARGS="fb_width=$FB_WIDTH fb_height=$FB_HEIGHT fb_dump=$FB_DUMP fb_dump_ms=$FB_DUMP_MS"
fi

START=$(date +%s)
sudo setsid nohup insmod xnu-ko/xnu.ko mode=4 image=xnu/kc-x86_64.bin \
  ram_mb="$RAM_MB" cpus="$CPUS" idle_max=0 \
  hostdisk="$ROOTFS" hostdisk_rw=1 \
  $DISK_ARG $TC_ARG \
  console_in="$CONSOLE_IN" input_in="$INPUT_IN" keystore="$KEYSTORE" \
  $FB_ARGS \
  boot_args="$BOOT_ARGS" \
  $XNU_ARGS \
  > /var/tmp/xnu-x86-insmod.log 2>&1 < /dev/null &
sleep 3

if ! pgrep -f "insmod xnu-ko/xnu.ko" >/dev/null && [ ! -d /sys/module/xnu ]; then
  echo "xnu.ko failed to load: $(cat /var/tmp/xnu-x86-insmod.log)" >&2
  sudo dmesg | grep -a "fki: xnu:" | tail -5 >&2 || true
  sudo systemctl stop xnudrmd 2>/dev/null || true
  cpuidle_back
  irqs_back
  exit 1
fi

echo "hosted macOS 26.x (x86_64, $CPUS CPUs, ${RAM_MB} MiB) booting:"
echo "  console output: sudo journalctl -k -f -o cat | sed -un 's/^fki: xnu-cons] //p'"
echo "  console input:  echo '<cmd>' >> $CONSOLE_IN"
echo "  HID input:      python3 tools/hosted/xnu-input.py --file $INPUT_IN --screen ${FB_WIDTH}x${FB_HEIGHT} ..."
echo "  screenshot:     python3 tools/hosted/fb2png.py $FB_DUMP $FB_WIDTH $FB_HEIGHT screen.png"
echo "  stop:           scripts/x86-boot.sh stop"

[ "$WAIT" = 1 ] || exit 0

collect() {
  local LOGDIR=/var/log/xnulinux LOG
  if [ -d /sys/module/xnu ]; then
    sudo rmmod xnu 2>/dev/null || [ ! -d /sys/module/xnu ] || echo "xnu.ko did not unload" >&2
  fi
  sudo systemctl stop xnudrmd 2>/dev/null || true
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
  if [ "${1:-}" = "stopped" ] || said "run stopped by the host"; then echo "hosted macOS stopped: $LOG"; return 0; fi
  echo "hosted macOS run ended: $LOG" >&2
  return 3
}

trap 'while pgrep -f "insmod xnu-ko/xnu.ko" >/dev/null; do sleep 1; done; collect stopped; exit $?' TERM INT
while pgrep -f "insmod xnu-ko/xnu.ko" >/dev/null; do sleep 2 & wait $!; done
collect
exit $?
