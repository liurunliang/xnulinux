#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Deterministic stand-in tests for Phase 1 x86_64 direct boot:
#   - tools/direct/xnu-direct-boot.sh (plan auto-detection + lifecycle + rescue)
#   - scripts/x86-direct-install.sh   (install, GRUB escaping, boot-once, remove)
. "$(dirname "$0")/lib.sh"
export T VM

# ---- Shared fixtures ----
mk_base_env() {
  local d="$1"
  rm -rf "$d"
  mkdir -p "$d"/{proc/irq,proc/sys/kernel,proc/sys/vm,sys/class/dmi/id,sys/class/power_supply,sys/class/drm/card0/device,sys/class/drm/renderD128/device,sys/module,sys/devices/system/cpu/cpu0/cpuidle/state1,dev,run,log,fw/xnu,mods,libexec,icd,var}
  printf 'address sizes\t: 39 bits physical, 48 bits virtual\n' > "$d/proc/cpuinfo"
  printf 'BOOT_IMAGE=/boot/vmlinuz-6.12 ro quiet no5lvl systemd.unit=xnulinux-direct.target\n' > "$d/proc/cmdline"
  printf 'MemTotal:        7966720 kB\n' > "$d/proc/meminfo"
  cat > "$d/proc/iomem" <<'IOMEM'
00100000-79aaffff : System RAM
100000000-27dffffff : System RAM
IOMEM
  printf '0\n' > "$d/proc/sys/kernel/nmi_watchdog"
  printf 'Intel(R) Client Systems\n' > "$d/sys/class/dmi/id/sys_vendor"
  printf 'NUC8i3BEHS\n' > "$d/sys/class/dmi/id/product_name"
  printf '11111111-2222-3333-4444-555555555555\n' > "$d/sys/class/dmi/id/product_uuid"
  printf '0x8086\n' > "$d/sys/class/drm/card0/device/vendor"
  printf '0x8086\n' > "$d/sys/class/drm/renderD128/device/vendor"
  : > "$d/icd/intel_icd.json"
  : > "$d/fw/xnu/kc-x86_64.bin"
  : > "$d/fw/xnu/macos26-os.tc"
  : > "$d/mods/fki.ko"
  : > "$d/mods/xnu.ko"
  : > "$d/var/macos26-root.apfs"
  cat > "$d/var/macos26-root.apfs.conf" <<'APFS'
ROOT_UUID=11111111-1111-1111-1111-111111111111
BOOT_UUID=22222222-2222-2222-2222-222222222222
PREBOOT_UUID=33333333-3333-3333-3333-333333333333
DATA_UUID=22222222-2222-2222-2222-222222222222
VOLUME_GROUP_UUID=22222222-2222-2222-2222-222222222222
APFS_LAYOUT=split
APFS
  cat > "$d/libexec/xnud" <<'EOF'
#!/bin/bash
echo "xnud $*" >> "$T/calls"
if [ "${1:-}" = "--probe" ]; then
  cat <<PROBE
DRM_CARD=/dev/dri/card0
DRM_CONNECTOR=DP-1
DRM_WIDTH=1920
DRM_HEIGHT=1080
DRM_HZ=60
DRM_MM_WIDTH=527
DRM_MM_HEIGHT=296
DRM_HIDPI=0
PROBE
  exit 0
fi
ready_file=""
hotkey_pid=""
args=("$@")
for ((i=0; i<${#args[@]}; i++)); do
  case "${args[$i]}" in
    --ready-file) ready_file="${args[$((i+1))]}" ;;
    --hotkey-pid) hotkey_pid="${args[$((i+1))]}" ;;
  esac
done
mode=$(cat "$T/xnud_mode" 2>/dev/null || echo wait)
if [ "$mode" = "start-fail" ]; then
  echo "xnud[gpu]: synthetic startup failure" >&2
  exit 1
fi
[ -n "$ready_file" ] && echo "$$" > "$ready_file"
if [ "$mode" = "timeout" ]; then
  while [ ! -f "$T/env/sys/module/xnu/parameters/stop_run" ]; do sleep 0.02; done
  exit 1
fi
reattached=0
trap 'reattached=1; echo "xnud-reattach" >> "$T/calls"' USR1
trap 'exit 0' TERM INT
if [ "$mode" = "hotkey-once" ]; then
  while [ ! -d "$T/env/sys/module/xnu" ]; do sleep 0.02; done
  [ -n "$hotkey_pid" ] && kill -USR1 "$hotkey_pid"
fi
while [ ! -f "$T/guest_done" ]; do sleep 0.02; done
exit 0
EOF
  cat > "$d/libexec/xm2v-server" <<'EOF'
#!/bin/bash
echo "xm2v-server $*" >> "$T/calls"
exit 0
EOF
  cat > "$d/libexec/vm-net-up.sh" <<'EOF'
#!/bin/bash
echo "vm-net-up $*" >> "$T/calls"
EOF
  chmod +x "$d"/libexec/{xnud,xm2v-server,vm-net-up.sh}
}

stub uname <<'EOF'
case "${1:-}" in
  -m) echo x86_64 ;;
  -r) echo 6.12.111-test ;;
  *)  echo Linux ;;
esac
EOF
stub nproc <<'EOF'
cat "$T/nproc" 2>/dev/null || echo 4
EOF
stub taskset <<'EOF'
shift 2
exec "$@"
EOF
stub dmesg <<'EOF'
cat "$T/klog" 2>/dev/null || true
EOF
stub journalctl <<'EOF'
cat "$T/klog" 2>/dev/null || true
EOF
stub systemctl <<'EOF'
case "${1:-}" in
  is-enabled)
    grep -qxF "${2:-}" "$T/enabled_svcs" 2>/dev/null
    ;;
  show)
    printf '/lib/systemd/system/%s\n' "${@: -1}"
    ;;
  *)
    exit 0
    ;;
esac
EOF
stub grub-reboot <<'EOF'
exit 0
EOF
stub grub-editenv <<'EOF'
echo "next_entry=xnulinux-direct-6.12.111-test"
EOF
stub modprobe <<'EOF'
exit 0
EOF
stub depmod <<'EOF'
exit 0
EOF
stub rmmod <<'EOF'
rm -rf "$T/env/sys/module/xnu"
exit 0
EOF
stub insmod <<'EOF'
mod="$1"
case "$mod" in
  *fki.ko*)
    mkdir -p "$T/env/sys/module/fki"
    exit 0
    ;;
  *xnu.ko*)
    printf '%s\n' "$*" > "$T/xnu_insmod_args"
    mkdir -p "$T/env/sys/module/xnu/parameters"
    : > "$T/env/sys/module/xnu/parameters/stop_run"
    if [ -r "$T/env/sys/class/drm/card0/gt/gt0/rps_up_threshold_pct" ] && \
       [ -r "$T/env/sys/class/drm/card0/gt/gt0/rps_down_threshold_pct" ]; then
      printf '%s %s\n' \
        "$(tr -d '[:space:]' < "$T/env/sys/class/drm/card0/gt/gt0/rps_up_threshold_pct")" \
        "$(tr -d '[:space:]' < "$T/env/sys/class/drm/card0/gt/gt0/rps_down_threshold_pct")" \
        > "$T/rps_during_run"
    fi
    mode=$(cat "$T/xnu_mode" 2>/dev/null || echo halt)
    if [ "$mode" = "wait-hotkey" ]; then
      # Stay alive until xnud receives SIGUSR1 re-attach signal, then halt cleanly
      while ! grep -qxF 'xnud-reattach' "$T/calls" 2>/dev/null; do sleep 0.02; done
      printf 'fki: xnu: hosted system halted\n' > "$T/klog"
      touch "$T/guest_done"
      exit 0
    fi
    if [ "$mode" = "stay-until-stop" ]; then
      while [ "$(cat "$T/env/sys/module/xnu/parameters/stop_run" 2>/dev/null)" != "1" ]; do sleep 0.02; done
      printf 'fki: run stopped by the host\n' > "$T/klog"
      exit 0
    fi
    case "$mode" in
      halt)    printf 'fki: xnu: hosted system halted\n' > "$T/klog" ;;
      restart) printf 'fki: xnu: hosted system asked for restart\n' > "$T/klog" ;;
      panic)   printf 'fki: XNU panic: synthetic fault\n' > "$T/klog" ;;
    esac
    touch "$T/guest_done"
    exit 0
    ;;
esac
EOF

run_direct() {
  local envdir="$1"; shift
  DIRECT_CONF="$envdir/direct.conf" \
  LIBEXEC_DIR="$envdir/libexec" \
  PROC_ROOT="$envdir/proc" \
  SYSFS_ROOT="$envdir/sys" \
  DEV_ROOT="$envdir/dev" \
  RUN_DIR="$envdir/run" \
  LOG_DIR="$envdir/log" \
  FIRMWARE_DIR="$envdir/fw" \
  MOD_DIR="$envdir/mods" \
  VK_ICD_DIR="$envdir/icd" \
  DIRECT_TTY="$envdir/no-tty" \
  ROOTFS="$envdir/var/macos26-root.apfs" \
  KEYSTORE="$envdir/var/keystore.bin" \
  NVRAM="$envdir/var/nvram.bin" \
  XM2V_SOCK="$envdir/run/m2v.sock" \
  M2V_CACHE_DIR="$envdir/var/m2v-cache" \
  bash "$REPO/tools/direct/xnu-direct-boot.sh" "$@"
}

# ---- 1. Hardware auto-detection (plan) ----
mk_base_env "$T/env"
echo 4 > "$T/nproc"
plan=$(run_direct "$T/env" plan)
check "4-core desktop reserves 1 host CPU (3+1)" grep -qx 'CPUS=3' <<< "$plan"
check "4-core desktop sets HOSTCPUS=3" grep -qx 'HOSTCPUS=3' <<< "$plan"
check "7.6 GiB desktop sizes paged RAM to 6144 MiB (no contiguous span cap)" grep -qx 'RAM_MB=6144' <<< "$plan"
check "non-Apple desktop picks iMac20,1" grep -qx 'MAC_MODEL=iMac20,1' <<< "$plan"
check "non-Apple APFS auto-enables emulated SMC for native loginwindow" grep -qx 'SMC_EFFECTIVE=fake' <<< "$plan"
check "split APFS with Metal GPU sets SIP 2050 (allows /Library/GPUBundles) and strict AMFI" bash -c 'grep -q "lp-sip0=2050" <<< "$1" && ! grep -q "amfi_get_out_of_my_way" <<< "$1"' _ "$plan"
plan_nogpu=$(GPU=off run_direct "$T/env" plan)
check "split APFS with GPU=off uses strict SIP 2048" grep -q "lp-sip0=2048" <<< "$plan_nogpu"
check "Intel DRM card selects intel_icd.json" grep -q 'intel_icd\.json$' <<< "$plan"
check "Intel iGPU on 7.6 GiB host caps shared VRAM at 2048 MiB" grep -qx 'GPU_VRAM_MB=2048' <<< "$plan"
printf 'MemTotal:        3200000 kB\n' > "$T/env/proc/meminfo"
plan_igpu_carved=$(run_direct "$T/env" plan)
check "Intel iGPU on 3.1 GiB post-carve host aligns shared VRAM to 1536 MiB (ANV 50% heap)" grep -qx 'GPU_VRAM_MB=1536' <<< "$plan_igpu_carved"
printf 'MemTotal:        7895040 kB\n' > "$T/env/proc/meminfo"
check "direct boot defaults audio backend to ALSA" grep -qx 'AUDIO_BACKEND=alsa' <<< "$plan"

# Hybrid GPU (Intel iGPU driving display + NVIDIA dGPU) prefers discrete GPU
mkdir -p "$T/env/sys/devices/pci0000:00/0000:00:02.0" "$T/env/sys/devices/pci0000:00/0000:01:00.0"
rm -rf "$T/env/sys/class/drm/renderD128/device" "$T/env/sys/class/drm/renderD129"
mkdir -p "$T/env/sys/class/drm/renderD129"
ln -s "$T/env/sys/devices/pci0000:00/0000:00:02.0" "$T/env/sys/class/drm/renderD128/device"
ln -s "$T/env/sys/devices/pci0000:00/0000:01:00.0" "$T/env/sys/class/drm/renderD129/device"
printf '0x8086\n' > "$T/env/sys/devices/pci0000:00/0000:00:02.0/vendor"
printf '0x10de\n' > "$T/env/sys/devices/pci0000:00/0000:01:00.0/vendor"
: > "$T/env/icd/nvidia_icd.json"
stub nvidia-smi <<'EOF'
echo "00000000:01:00.0, 8192"
EOF
plan_hyb=$(run_direct "$T/env" plan)
check "hybrid Intel display + NVIDIA dGPU selects nvidia_icd.json" grep -q 'nvidia_icd\.json$' <<< "$plan_hyb"
check "NVIDIA dGPU reports VRAM via nvidia-smi (8192 MiB)" grep -qx 'GPU_VRAM_MB=8192' <<< "$plan_hyb"

# Hybrid Ryzen APU (AMD 512M boot_vga=1) + NVIDIA dGPU still prefers NVIDIA dGPU
printf '0x1002\n' > "$T/env/sys/devices/pci0000:00/0000:00:02.0/vendor"
printf '536870912\n' > "$T/env/sys/devices/pci0000:00/0000:00:02.0/mem_info_vram_total"
printf '1\n' > "$T/env/sys/devices/pci0000:00/0000:00:02.0/boot_vga"
: > "$T/env/icd/radeon_icd.json"
plan_apu_nv=$(run_direct "$T/env" plan)
check "hybrid AMD APU + NVIDIA dGPU selects nvidia_icd.json" grep -q 'nvidia_icd\.json$' <<< "$plan_apu_nv"
rm -f "$T/bin/nvidia-smi" "$T/env/icd/nvidia_icd.json" "$T/env/icd/radeon_icd.json"
rm -rf "$T/env/sys/class/drm/renderD129" "$T/env/sys/class/drm/renderD128/device"
mkdir -p "$T/env/sys/class/drm/renderD128/device"
printf '0x8086\n' > "$T/env/sys/class/drm/renderD128/device/vendor"

# Laptop (battery + 8 cores + static memmap)
echo 8 > "$T/nproc"
mkdir -p "$T/env/sys/class/power_supply/BAT0"
printf 'Battery\n' > "$T/env/sys/class/power_supply/BAT0/type"
printf "BOOT_IMAGE=/vmlinuz quiet no5lvl 'memmap=12288M\$0x140000000' systemd.unit=xnulinux-direct.target\n" > "$T/env/proc/cmdline"
plan_lap=$(run_direct "$T/env" plan)
check "8-core laptop reserves 2 host CPUs (6+2)" grep -qx 'CPUS=6' <<< "$plan_lap"
check "8-core laptop sets HOSTCPUS=6-7" grep -qx 'HOSTCPUS=6-7' <<< "$plan_lap"
check "battery presence selects MacBookPro16,1" grep -qx 'MAC_MODEL=MacBookPro16,1' <<< "$plan_lap"
check "static memmap carve-out detected and sized" bash -c 'grep -qx "CARVE_MB=12288" <<< "$1" && grep -qx "CARVE_BASE=0x140000000" <<< "$1" && grep -qx "RAM_MB=12288" <<< "$1"' _ "$plan_lap"

# Genuine Intel Mac DMI + APP0001
rm -rf "$T/env/sys/class/power_supply/BAT0"
printf 'Apple Inc.\n' > "$T/env/sys/class/dmi/id/sys_vendor"
printf 'Macmini7,1\n' > "$T/env/sys/class/dmi/id/product_name"
printf 'C07TESTMAC01\n' > "$T/env/sys/class/dmi/id/product_serial"
mkdir -p "$T/env/sys/bus/acpi/devices/APP0001:00"
printf '\000' > "$T/env/dev/port"
# Pad port file so offset 0x304 reads 0x00 (pre-T2 hw SMC)
python3 -c "open('$T/env/dev/port', 'wb').write(b'\\x00' * 0x310)"
plan_mac=$(run_direct "$T/env" plan)
check "genuine Intel Mac keeps real DMI model" grep -qx 'MAC_MODEL=Macmini7,1' <<< "$plan_mac"
check "genuine Intel Mac keeps real DMI serial" grep -qx 'MAC_SERIAL=C07TESTMAC01' <<< "$plan_mac"
check "genuine pre-T2 Intel Mac selects hw SMC" grep -qx 'SMC_EFFECTIVE=hw' <<< "$plan_mac"

# Early-boot simpledrm (card0:Unknown-1) waits for PCI GPU DRM (card1:eDP-1 + renderD128)
mk_base_env "$T/env_race"
rm -rf "$T/env_race/sys/class/drm/card0/device/vendor" "$T/env_race/sys/class/drm/renderD128"
mkdir -p "$T/env_race/sys/bus/pci/devices/0000:07:00.0" "$T/env_race/sys/class/drm/card1/device"
printf '0x030000\n' > "$T/env_race/sys/bus/pci/devices/0000:07:00.0/class"
printf '0x1002\n' > "$T/env_race/sys/bus/pci/devices/0000:07:00.0/vendor"
: > "$T/env_race/icd/radeon_icd.json"
: > "$T/env_race/icd/lvp_icd.json"
rm -f "$T/env_race/probe_count"
cat > "$T/env_race/libexec/xnud" <<'EOF'
#!/bin/bash
[ "${1:-}" = "--probe" ] || exit 0
n=0
[ -r "$T/env_race/probe_count" ] && n=$(cat "$T/env_race/probe_count")
n=$((n + 1))
echo "$n" > "$T/env_race/probe_count"
if [ "$n" -eq 1 ]; then
  cat <<PROBE
DRM_CARD=/dev/dri/card0
DRM_CONNECTOR=Unknown-1
DRM_WIDTH=1920
DRM_HEIGHT=1080
DRM_HZ=60
DRM_MM_WIDTH=508
DRM_MM_HEIGHT=285
DRM_HIDPI=0
PROBE
else
  mkdir -p "$T/env_race/sys/class/drm/renderD128/device"
  printf '0x1002\n' > "$T/env_race/sys/class/drm/card1/device/vendor"
  printf '0x1002\n' > "$T/env_race/sys/class/drm/renderD128/device/vendor"
  cat <<PROBE
DRM_CARD=/dev/dri/card1
DRM_CONNECTOR=eDP-1
DRM_WIDTH=1920
DRM_HEIGHT=1080
DRM_HZ=60
DRM_MM_WIDTH=294
DRM_MM_HEIGHT=165
DRM_HIDPI=1
PROBE
fi
EOF
chmod +x "$T/env_race/libexec/xnud"
plan_race=$(DRM_PROBE_RETRIES=4 DRM_PROBE_SLEEP=0.01 run_direct "$T/env_race" plan)
check "early simpledrm waits for PCI GPU and switches to card1:eDP-1" bash -c '
  grep -qx "DRM_CARD=/dev/dri/card1" <<< "$1" &&
  grep -qx "DRM_CONNECTOR=eDP-1" <<< "$1" &&
  grep -qx "FB_HIDPI=1" <<< "$1"
' _ "$plan_race"
check "early simpledrm wait yields radeon_icd.json instead of lvp_icd.json" grep -q 'radeon_icd\.json$' <<< "$plan_race"

# ---- 2. Lifecycle: clean halt -> poweroff ----
mk_base_env "$T/env"
echo 4 > "$T/nproc"
: > "$T/calls"; rm -f "$T/guest_done" "$T/klog"
echo halt > "$T/xnu_mode"; echo wait > "$T/xnud_mode"
rc=0; run_direct "$T/env" run || rc=$?
check "clean macOS halt exits 0" test "$rc" -eq 0
check "clean macOS halt triggers systemctl poweroff" called '^systemctl poweroff$'
check "unified xnud launched with --early-black and --audio-backend alsa" called '^xnud --early-black .*--audio-backend alsa'
check "unified xnud supervises local-vk xm2v-server directly" called '^xnud .*--gpu-mode local-vk --gpu-server-bin '
check "xnu.ko insmod embeds double quotes around boot_args for kmod" grep -qE 'boot_args="[^"]+"' "$T/xnu_insmod_args"

# ---- 2b. Intel i915 RPS threshold tuning + restore ----
mk_base_env "$T/env"
echo 4 > "$T/nproc"
mkdir -p "$T/env/sys/class/drm/card0/gt/gt0"
printf '95\n' > "$T/env/sys/class/drm/card0/gt/gt0/rps_up_threshold_pct"
printf '85\n' > "$T/env/sys/class/drm/card0/gt/gt0/rps_down_threshold_pct"
: > "$T/calls"; rm -f "$T/guest_done" "$T/klog" "$T/rps_during_run"
echo halt > "$T/xnu_mode"; echo wait > "$T/xnud_mode"
rc=0; run_direct "$T/env" run || rc=$?
check "i915 RPS tuning lowers thresholds to 25/10 while running" test "$(cat "$T/rps_during_run" 2>/dev/null)" = "25 10"
check_rps_restored() {
  [ "$(tr -d '[:space:]' < "$T/env/sys/class/drm/card0/gt/gt0/rps_up_threshold_pct")" = "95" ] &&
  [ "$(tr -d '[:space:]' < "$T/env/sys/class/drm/card0/gt/gt0/rps_down_threshold_pct")" = "85" ] &&
  [ ! -e "$T/env/run/i915-rps" ]
}
check "host_tuning_restore restores original 95/85 i915 RPS thresholds" check_rps_restored

: > "$T/calls"; rm -f "$T/guest_done" "$T/klog" "$T/rps_during_run"
rc=0; GPU=off run_direct "$T/env" run || rc=$?
check "GPU=off leaves i915 RPS thresholds untouched at 95/85" test "$(cat "$T/rps_during_run" 2>/dev/null)" = "95 85"

# ---- 3. Lifecycle: clean restart -> reboot ----
mk_base_env "$T/env"
: > "$T/calls"; rm -f "$T/guest_done" "$T/klog"
echo restart > "$T/xnu_mode"; echo wait > "$T/xnud_mode"
rc=0; run_direct "$T/env" run || rc=$?
check "clean macOS restart exits 0" test "$rc" -eq 0
check "clean macOS restart triggers systemctl reboot" called '^systemctl reboot$'

# ---- 4. Lifecycle: XNU panic -> rescue menu -> [D] reboot default ----
mk_base_env "$T/env"
: > "$T/calls"; rm -f "$T/guest_done" "$T/klog"
echo panic > "$T/xnu_mode"; echo wait > "$T/xnud_mode"
rc=0; printf 'd' | run_direct "$T/env" run 2>"$T/panic.err" || rc=$?
check "XNU panic opens rescue menu without immediate poweroff" not called '^systemctl poweroff$'
check "rescue menu displays XNU kernel panic reason" grep -q 'XNU kernel panic' "$T/panic.err"
test_rescue_d() { called '^grub-reboot 0$' && called '^systemctl reboot$'; }
check "rescue menu [D] arms default GRUB entry and reboots" test_rescue_d

# ---- 5. Lifecycle: escape hotkey (SIGUSR1) -> [A] live re-attach -> later halt ----
mk_base_env "$T/env"
: > "$T/calls"; rm -f "$T/guest_done" "$T/klog"
echo wait-hotkey > "$T/xnu_mode"; echo hotkey-once > "$T/xnud_mode"
rc=0; printf 'a' | run_direct "$T/env" run 2>"$T/hotkey.err" || rc=$?
check "hotkey menu shows guest RUNNING (background)" grep -q 'RUNNING (background)' "$T/hotkey.err"
check_reattach() {
  local n
  n=$(grep -c '^xnud --early-black' "$T/calls")
  [ "$n" -eq 1 ] && grep -qxF 'xnud-reattach' "$T/calls"
}
check_halt_after_hotkey() {
  [ "$1" -eq 0 ] && called '^systemctl poweroff$'
}
check "selecting [A] resumes display in-place via SIGUSR1 without restarting xnud" check_reattach
check "guest later halts cleanly and powers off" check_halt_after_hotkey "$rc"

# ---- 6. Lifecycle: display timeout (exit 1) -> stops guest & opens rescue ----
mk_base_env "$T/env"
: > "$T/calls"; rm -f "$T/guest_done" "$T/klog"
echo stay-until-stop > "$T/xnu_mode"; echo timeout > "$T/xnud_mode"
rc=0; printf 'p' | run_direct "$T/env" run 2>"$T/timeout.err" || rc=$?
check "xnud timeout stops running guest via stop_run" grep -q 'timed out waiting for /dev/xnu-fb' "$T/timeout.err"
check "xnud timeout rescue [P] calls poweroff" called '^systemctl poweroff$'

# ---- 7. Missing prebuilt .ko fails cleanly without calling make ----
mk_base_env "$T/env"
rm -f "$T/env/mods/xnu.ko"
: > "$T/calls"
stub make <<'EOF'
exit 1
EOF
stub modinfo <<'EOF'
exit 1
EOF
rc=0; printf 'p' | run_direct "$T/env" run 2>"$T/noko.err" || rc=$?
check "missing prebuilt xnu.ko reports error to rescue menu" grep -q 'missing prebuilt xnu.ko' "$T/noko.err"
check "missing prebuilt xnu.ko never invokes make at boot" not called '^make '

# ---- 8. Installer (install, GRUB memmap escaping, boot-once, remove) ----
sandbox_repo tools/direct docs/x86_64-direct-boot-plan.md
mkdir -p "$T/repo/fki-ko" "$T/repo/xnu-ko" "$T/repo/build/macos26-intel" "$T/repo/build/tools" \
         "$T/repo/gpu/xnu-m2v-remote" "$T/repo/gpu/xnu-cpu-metal/src/xnu-m2v-bridge/target/release" \
         "$T/inst"/{libexec,etc,systemd,nm/conf.d,grub.d,boot/grub,fw,mods,var,proc,sys/class/drm/renderD128/device}
printf '0x8086\n' > "$T/inst/sys/class/drm/renderD128/device/vendor"
: > "$T/repo/fki-ko/fki.ko"
: > "$T/repo/xnu-ko/xnu.ko"
: > "$T/repo/build/macos26-intel/kc-x86_64.bin"
: > "$T/repo/build/macos26-intel/macos26-os.tc"
: > "$T/repo/build/macos26-intel/macos26-root.apfs"
printf '#!/bin/bash\nexit 0\n' > "$T/repo/build/tools/xnud"
printf '#!/bin/bash\nexit 0\n' > "$T/repo/build/tools/xnu-extdisk"
printf '#!/bin/bash\nexit 0\n' > "$T/repo/gpu/xnu-m2v-remote/xm2v-server"
: > "$T/repo/gpu/xnu-cpu-metal/src/xnu-m2v-bridge/target/release/libxnu_m2v.so"
chmod +x "$T/repo/build/tools/"* "$T/repo/gpu/xnu-m2v-remote/xm2v-"*
printf 'MemTotal:        7966720 kB\n' > "$T/inst/proc/meminfo"
cat > "$T/inst/proc/iomem" <<'IOMEM'
00100000-79aaffff : System RAM
100000000-27dffffff : System RAM
IOMEM
printf 'dbus.service\nNetworkManager.service\nssh.service\n' > "$T/enabled_svcs"

stub findmnt <<'EOF'
echo "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee"
EOF
stub update-grub <<'EOF'
# Execute generated 43_xnulinux_direct with a minimal grub-mkconfig_lib stand-in
if [ -x "$T/inst/grub.d/43_xnulinux_direct" ]; then
  sed "s|/usr/share/grub/grub-mkconfig_lib|$T/fake_grub_lib|" "$T/inst/grub.d/43_xnulinux_direct" > "$T/run_43.sh"
  sh "$T/run_43.sh" > "$T/inst/boot/grub/grub.cfg"
else
  : > "$T/inst/boot/grub/grub.cfg"
fi
EOF
cat > "$T/fake_grub_lib" <<'EOF'
grub_probe="$T/bin/grub-probe"
make_system_path_relative_to_its_root() { echo "$1"; }
prepare_grub_to_access_device() { echo "search --set=root aaaa"; }
EOF
stub grub-probe <<'EOF'
echo "/dev/sda2"
EOF

run_install() {
  NO_SUDO=1 \
  SKIP_MODULE_BUILD=1 \
  SKIP_TOOL_BUILD=1 \
  INSTALL_DKMS=0 \
  KVER="6.12.111-test" \
  LIBEXEC_DIR="$T/inst/libexec" \
  DIRECT_CONF="$T/inst/etc/xnulinux-direct.conf" \
  SYSTEMD_DIR="$T/inst/systemd" \
  NM_CONF_DIR="$T/inst/nm/conf.d" \
  GRUB_DIR="$T/inst/grub.d" \
  GRUB_CFG="$T/inst/boot/grub/grub.cfg" \
  GRUB_ENV="$T/inst/boot/grub/grubenv" \
  FIRMWARE_DIR="$T/inst/fw" \
  MOD_INSTALL_DIR="$T/inst/mods" \
  VAR_DIR="$T/inst/var" \
  PROC_ROOT="$T/inst/proc" \
  SYSFS_ROOT="$T/inst/sys" \
  bash "$T/repo/scripts/x86-direct-install.sh" "$@"
}

: > "$T/calls"
run_install install >/dev/null
check "installer copies prebuilt fki.ko and xnu.ko" bash -c 'test -f "$T/inst/mods/fki.ko" && test -f "$T/inst/mods/xnu.ko"'
check "installer copies unified xnud, xm2v-server, and co-located libxnu_m2v.so" bash -c 'test -x "$T/inst/libexec/xnud" && test -x "$T/inst/libexec/xm2v-server" && test -f "$T/inst/libexec/libxnu_m2v.so"'
check "installer config enables automatic USB disk hotplug" grep -qF "AUTO_USB_DISK=" "$T/inst/etc/xnulinux-direct.conf"
check "installer wires enabled network/ssh services only" bash -c '
  test -L "$T/inst/systemd/xnulinux-direct.target.wants/NetworkManager.service" &&
  test -L "$T/inst/systemd/xnulinux-direct.target.wants/ssh.service" &&
  test ! -e "$T/inst/systemd/xnulinux-direct.target.wants/systemd-networkd.service"
'
check "direct target enables user-sessions (clears nologin) and tty2 fallback" bash -c '
  grep -qF "systemd-user-sessions.service" "$T/inst/systemd/xnulinux-direct.target" &&
  grep -qF "getty@tty2.service" "$T/inst/systemd/xnulinux-direct.target"
'
check "installer configures NetworkManager to leave xnu0 unmanaged" grep -qF "unmanaged-devices=interface-name:xnu0" "$T/inst/nm/conf.d/99-xnulinux-unmanaged.conf"
check "generated GRUB entry boots xnulinux-direct.target with no5lvl" bash -c '
  grep -qF "systemd.unit=xnulinux-direct.target" "$T/inst/boot/grub/grub.cfg" &&
  grep -qF "no5lvl" "$T/inst/boot/grub/grub.cfg"
'
check "default install uses paged fki_pmem without memmap= in GRUB" bash -c '
  ! grep -qF "memmap=" "$T/inst/boot/grub/grub.cfg" &&
  grep -qF "CARVE_MB=\${CARVE_MB:-0}" "$T/inst/etc/xnulinux-direct.conf"
'

# Legacy explicit --carve-mb auto still computes static memmap= carve-outs
CARVE_MB=auto run_install install >/dev/null
check "CARVE_MB=auto on 8 GiB iGPU embeds literal \$ 4608M static carve-out (leaves ~3.1 GiB for iGPU/ANV)" grep -qF "'memmap=4608M\$0x140000000'" "$T/inst/boot/grub/grub.cfg"

# Re-running install while booted inside an active memmap= carve-out reclaims it
printf 'BOOT_IMAGE=/vmlinuz quiet no5lvl memmap=5632M$0x104000000\n' > "$T/inst/proc/cmdline"
printf 'MemTotal:        2322088 kB\n' > "$T/inst/proc/meminfo"
cat > "$T/inst/proc/iomem" <<'IOMEM'
00100000-79aaffff : System RAM
100000000-103ffffff : System RAM
104000000-263ffffff : Reserved
264000000-27dffffff : System RAM
IOMEM
CARVE_MB=auto run_install install >/dev/null
check "CARVE_MB=auto while booted with active memmap= reclaims and picks 4608M" grep -qF "'memmap=4608M\$0x140000000'" "$T/inst/boot/grub/grub.cfg"
rm -f "$T/inst/proc/cmdline"

# 32 GiB + discrete GPU reserves <= 2.5 GiB for desktopless Linux (~29 GiB for XNU)
printf 'MemTotal:       32768000 kB\n' > "$T/inst/proc/meminfo"
cat > "$T/inst/proc/iomem" <<'IOMEM'
00100000-7fffffff : System RAM
100000000-87fffffff : System RAM
IOMEM
printf '0x10de\n' > "$T/inst/sys/class/drm/renderD128/device/vendor"
CARVE_MB=auto run_install install >/dev/null
check "CARVE_MB=auto on 32 GiB dGPU embeds 29440M (~29 GiB) static carve-out" grep -qF "'memmap=29440M\$0x140000000'" "$T/inst/boot/grub/grub.cfg"

# Socket-activated OpenSSH (Ubuntu 24.04 ssh.socket without ssh.service)
printf 'dbus.service\nNetworkManager.service\nssh.socket\n' > "$T/enabled_svcs"
run_install install >/dev/null
check "installer wires enabled ssh.socket when ssh.service is socket-activated" bash -c '
  test -L "$T/inst/systemd/xnulinux-direct.target.wants/ssh.socket" &&
  test ! -e "$T/inst/systemd/xnulinux-direct.target.wants/ssh.service"
'

: > "$T/calls"
run_install boot-once >/dev/null
check "boot-once arms xnulinux-direct-6.12.111-test via grub-reboot" called '^grub-reboot xnulinux-direct-6\.12\.111-test$'

run_install remove >/dev/null
check "remove deletes GRUB entry, systemd units, NM rule, libexec, and modules" bash -c '
  test ! -e "$T/inst/grub.d/43_xnulinux_direct" &&
  test ! -e "$T/inst/systemd/xnulinux-direct.target" &&
  test ! -e "$T/inst/nm/conf.d/99-xnulinux-unmanaged.conf" &&
  test ! -e "$T/inst/libexec" &&
  test ! -e "$T/inst/mods"
'
check "remove preserves user /etc/xnulinux-direct.conf" test -f "$T/inst/etc/xnulinux-direct.conf"

finish
