#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Deterministic stand-in tests for Stage 7 immutable appliance A/B management:
#   - scripts/x86-ab-ctl.sh (init-layout, checksum rejection, upgrade, mark-good, rollback, BootNext/BootOrder)
#   - tools/appliance/initramfs-init (ab_select_slot_and_decrement trial budget + automatic fallback)
#   - tools/direct/xnu-direct-boot.sh (read-only /lib/firmware via firmware_class.path + mark-good)
. "$(dirname "$0")/lib.sh"
export T VM

mkdir -p "$T/esp" "$T/state" "$T/dev" "$T/proc" "$T/sys" "$T/bundles"

# Synthetic UEFI BootXXXX manager stand-in
cat > "$T/efi_state" <<'EOF'
NEXT=
ORDER=0001,0002
EOF
stub efibootmgr <<'EOF'
. "$T/efi_state"
if [ "${1:-}" = "-v" ]; then
  printf 'BootNext: %s\n' "$NEXT"
  printf 'BootOrder: %s\n' "$ORDER"
  printf 'Boot0001* xnulinux-a\tHD(1)/File(\\EFI\\xnulinux\\xnulinux-a.efi)\n'
  printf 'Boot0002* xnulinux-b\tHD(1)/File(\\EFI\\xnulinux\\xnulinux-b.efi)\n'
  exit 0
fi
if [ "${1:-}" = "-n" ]; then
  NEXT="$2"
  printf 'NEXT=%s\nORDER=%s\n' "$NEXT" "$ORDER" > "$T/efi_state"
  exit 0
fi
if [ "${1:-}" = "-o" ]; then
  ORDER="$2"
  printf 'NEXT=%s\nORDER=%s\n' "$NEXT" "$ORDER" > "$T/efi_state"
  exit 0
fi
exit 0
EOF

make_bundle() {
  local dir="$1" ver="$2" fstype="${3:-squashfs}"
  rm -rf "$dir"
  mkdir -p "$dir"
  if [ "$fstype" = "squashfs" ]; then
    printf 'hsqs%-28s' "ver=$ver" > "$dir/rootfs.img"
  else
    dd if=/dev/zero bs=1024 count=2 status=none > "$dir/rootfs.img"
    printf '\xe2\xe1\xf5\xe0' | dd of="$dir/rootfs.img" bs=1 count=4 seek=1024 conv=notrunc status=none
  fi
  printf 'MZ-UKI-A-%s' "$ver" > "$dir/uki-a.efi"
  printf 'MZ-UKI-B-%s' "$ver" > "$dir/uki-b.efi"
  python3 - "$dir" "$ver" "$fstype" <<'PY'
import hashlib, json, os, sys
from pathlib import Path

d = Path(sys.argv[1])
ver, fstype = sys.argv[2], sys.argv[3]
def sha(p): return hashlib.sha256(p.read_bytes()).hexdigest()
mf = {
    "format_version": 1,
    "image_version": ver,
    "fstype": fstype,
    "rootfs_file": "rootfs.img",
    "rootfs_size": (d / "rootfs.img").stat().st_size,
    "rootfs_sha256": sha(d / "rootfs.img"),
    "uki_a_file": "uki-a.efi",
    "uki_a_size": (d / "uki-a.efi").stat().st_size,
    "uki_a_sha256": sha(d / "uki-a.efi"),
    "uki_b_file": "uki-b.efi",
    "uki_b_size": (d / "uki-b.efi").stat().st_size,
    "uki_b_sha256": sha(d / "uki-b.efi"),
}
(d / "manifest.json").write_text(json.dumps(mf, indent=2) + "\n")
PY
}

abctl() {
  NO_SUDO=1 \
  ESP_DIR="$T/esp" \
  STATE_DIR="$T/state" \
  AB_STATE_FILE="$T/state/slots/ab-state.env" \
  DEV_ROOT="$T/dev" \
  PROC_ROOT="$T/proc" \
  SYSFS_ROOT="$T/sys" \
  FORCE_EFIBOOTMGR=1 \
  bash "$REPO/scripts/x86-ab-ctl.sh" "$@"
}

# ---- 1. init-layout & bootstrap v1 into slot A ----
printf 'xnu.slot=a no5lvl\n' > "$T/proc/cmdline"
make_bundle "$T/bundles/v1" "1.0.0" squashfs
abctl init-layout >/dev/null
check "init-layout creates systemd-boot entries and ab-state" bash -c '
  test -f "$T/esp/loader/entries/xnulinux-a.conf" &&
  test -f "$T/esp/loader/entries/xnulinux-b.conf" &&
  grep -qx "ACTIVE_SLOT=a" "$T/state/slots/ab-state.env"
'

abctl upgrade "$T/bundles/v1" --bootstrap >/dev/null
st=$(abctl status)
check "bootstrap v1 marks slot A active and good" bash -c '
  grep -qx "ACTIVE_SLOT=a" <<< "$1" &&
  grep -qx "SLOT_A_VERSION=1.0.0" <<< "$1" &&
  grep -qx "HEALTH_STATE=good" <<< "$1" &&
  cmp -s "$T/bundles/v1/uki-a.efi" "$T/esp/EFI/BOOT/BOOTX64.EFI"
' _ "$st"

# ---- 2. Corrupt bundle rejected cleanly before touching slot B ----
make_bundle "$T/bundles/bad" "1.9.9" squashfs
printf 'TAMPERED' >> "$T/bundles/bad/rootfs.img"
rc=0; abctl upgrade "$T/bundles/bad" >/dev/null 2>&1 || rc=$?
check "tampered rootfs SHA-256 aborts non-zero without writing slot B" bash -c '
  test "$1" -ne 0 &&
  test ! -e "$T/state/slots/rootfs-b.img" &&
  test ! -e "$T/esp/EFI/xnulinux/xnulinux-b.efi"
' _ "$rc"

# ---- 3. Live overwrite of active slot A refused without --force-slot ----
rc=0; abctl upgrade "$T/bundles/v1" --slot a >/dev/null 2>&1 || rc=$?
check "live overwrite of booted slot A refused" test "$rc" -ne 0

# ---- 4. Trial upgrade v2 onto inactive slot B ----
make_bundle "$T/bundles/v2" "2.0.0" squashfs
: > "$T/calls"
abctl upgrade "$T/bundles/v2" --tries 3 >/dev/null
st=$(abctl status)
check "trial upgrade stages v2 in slot B, keeps A active, sets TRIES_LEFT=3" bash -c '
  grep -qx "ACTIVE_SLOT=a" <<< "$1" &&
  grep -qx "LAST_GOOD_SLOT=a" <<< "$1" &&
  grep -qx "PENDING_SLOT=b" <<< "$1" &&
  grep -qx "TRIES_LEFT=3" <<< "$1" &&
  grep -qx "SLOT_B_VERSION=2.0.0" <<< "$1" &&
  grep -qx "default xnulinux-b.conf" "$T/esp/loader/loader.conf"
' _ "$st"
check "trial upgrade arms one-shot BootNext 0002 without mutating BootOrder" bash -c '
  grep -qx "efibootmgr -n 0002" "$T/calls" &&
  ! grep -q "^efibootmgr -o " "$T/calls"
'

# ---- 5. initramfs-init trial countdown & fallback exhaustion ----
check_trial_countdown() {
  (
    XNU_INITRAMFS_LIB_ONLY=1 . "$REPO/tools/appliance/initramfs-init"
    s1=$(ab_select_slot_and_decrement "$T/state/slots/ab-state.env" b 2>/dev/null)
    s2=$(ab_select_slot_and_decrement "$T/state/slots/ab-state.env" b 2>/dev/null)
    s3=$(ab_select_slot_and_decrement "$T/state/slots/ab-state.env" b 2>/dev/null)
    s4=$(ab_select_slot_and_decrement "$T/state/slots/ab-state.env" b 2>/dev/null)
    [ "$s1$s2$s3$s4" = "bbba" ]
  )
}
check "initramfs ab_select_slot_and_decrement counts 3->2->1->0 then falls back to A" check_trial_countdown
check "exhausted trial budget clears PENDING_SLOT and restores ACTIVE_SLOT=a" bash -c '
  grep -qx "ACTIVE_SLOT=a" "$T/state/slots/ab-state.env" &&
  grep -qx "PENDING_SLOT=" "$T/state/slots/ab-state.env"
'

# ---- 6. Read-only /lib/firmware + auto mark-good via xnu-direct-boot.sh ----
abctl upgrade "$T/bundles/v2" --tries 2 >/dev/null
printf 'xnu.slot=b no5lvl\n' > "$T/proc/cmdline"

mkdir -p "$T/db"/{proc/irq,proc/sys/kernel,proc/sys/vm,sys/class/dmi/id,sys/class/drm/card0/device,sys/class/drm/renderD128/device,sys/module/firmware_class/parameters,dev,run,log,fw/xnu,mods,libexec,icd,var/firmware/xnu}
printf 'address sizes\t: 39 bits physical, 48 bits virtual\n' > "$T/db/proc/cpuinfo"
printf 'xnu.slot=b no5lvl\n' > "$T/db/proc/cmdline"
printf 'MemTotal:        7966720 kB\n' > "$T/db/proc/meminfo"
cat > "$T/db/proc/iomem" <<'IOMEM'
00100000-79aaffff : System RAM
100000000-27dffffff : System RAM
IOMEM
printf '0\n' > "$T/db/proc/sys/kernel/nmi_watchdog"
printf 'Intel\n' > "$T/db/sys/class/dmi/id/sys_vendor"
printf 'NUC8i3BEHS\n' > "$T/db/sys/class/dmi/id/product_name"
printf '11111111-2222-3333-4444-555555555555\n' > "$T/db/sys/class/dmi/id/product_uuid"
printf '0x8086\n' > "$T/db/sys/class/drm/card0/device/vendor"
printf '0x8086\n' > "$T/db/sys/class/drm/renderD128/device/vendor"
: > "$T/db/sys/module/firmware_class/parameters/path"
: > "$T/db/icd/intel_icd.json"
: > "$T/db/mods/fki.ko"
: > "$T/db/mods/xnu.ko"
printf 'KC-V2' > "$T/db/var/firmware/xnu/kc-x86_64.bin"
printf 'TC-V2' > "$T/db/var/firmware/xnu/macos26-os.tc"
: > "$T/db/var/macos26-root.apfs"
cat > "$T/db/var/macos26-root.apfs.conf" <<'APFS'
ROOT_UUID=11111111-1111-1111-1111-111111111111
BOOT_UUID=22222222-2222-2222-2222-222222222222
PREBOOT_UUID=33333333-3333-3333-3333-333333333333
APFS_LAYOUT=split
APFS

cat > "$T/db/libexec/xnud" <<'EOF'
#!/bin/bash
if [ "${1:-}" = "--probe" ]; then
  printf 'DRM_CARD=/dev/dri/card0\nDRM_CONNECTOR=DP-1\nDRM_WIDTH=1920\nDRM_HEIGHT=1080\nDRM_HZ=60\nDRM_MM_WIDTH=527\nDRM_MM_HEIGHT=296\nDRM_HIDPI=0\n'
  exit 0
fi
ready_file=""
args=("$@")
for ((i=0; i<${#args[@]}; i++)); do
  [ "${args[$i]}" = "--ready-file" ] && ready_file="${args[$((i+1))]}"
done
[ -n "$ready_file" ] && echo "$$" > "$ready_file"
while [ ! -f "$T/db_done" ]; do sleep 0.02; done
exit 0
EOF
printf '#!/bin/bash\nexit 0\n' > "$T/db/libexec/xm2v-server"
printf '#!/bin/bash\nexit 0\n' > "$T/db/libexec/vm-net-up.sh"
cat > "$T/db/libexec/xnu-ab-ctl-wrap" <<EOF
#!/bin/bash
exec env NO_SUDO=1 ESP_DIR="$T/esp" STATE_DIR="$T/state" AB_STATE_FILE="$T/state/slots/ab-state.env" \
  DEV_ROOT="$T/dev" PROC_ROOT="$T/proc" SYSFS_ROOT="$T/sys" FORCE_EFIBOOTMGR=1 \
  bash "$REPO/scripts/x86-ab-ctl.sh" "\$@"
EOF
chmod +x "$T/db/libexec"/*

stub uname <<'EOF'
case "${1:-}" in -m) echo x86_64 ;; -r) echo 6.12.111-test ;; *) echo Linux ;; esac
EOF
stub nproc <<'EOF'
echo 4
EOF
stub taskset <<'EOF'
shift 2; exec "$@"
EOF
stub systemctl <<'EOF'
exit 0
EOF
stub rmmod <<'EOF'
rm -rf "$T/db/sys/module/xnu"; exit 0
EOF
stub insmod <<'EOF'
case "$1" in
  *fki.ko*) mkdir -p "$T/db/sys/module/fki"; exit 0 ;;
  *xnu.ko*)
    mkdir -p "$T/db/sys/module/xnu/parameters"
    : > "$T/db/sys/module/xnu/parameters/stop_run"
    while grep -q 'PENDING_SLOT=b' "$T/state/slots/ab-state.env" 2>/dev/null; do sleep 0.02; done
    printf 'fki: xnu: hosted system halted\n' > "$T/db_klog"
    touch "$T/db_done"
    exit 0
    ;;
esac
EOF
stub dmesg <<'EOF'
cat "$T/db_klog" 2>/dev/null || true
EOF
stub journalctl <<'EOF'
cat "$T/db_klog" 2>/dev/null || true
EOF

# Lock down FIRMWARE_DIR as read-only (0555) to simulate SquashFS/EROFS
chmod -R 0555 "$T/db/fw"
: > "$T/calls"
rc=0
DIRECT_CONF="$T/db/none.conf" \
LIBEXEC_DIR="$T/db/libexec" \
PROC_ROOT="$T/db/proc" \
SYSFS_ROOT="$T/db/sys" \
DEV_ROOT="$T/db/dev" \
RUN_DIR="$T/db/run" \
LOG_DIR="$T/db/log" \
FIRMWARE_DIR="$T/db/fw" \
MOD_DIR="$T/db/mods" \
VK_ICD_DIR="$T/db/icd" \
DIRECT_TTY="$T/db/no-tty" \
KC="$T/db/var/firmware/xnu/kc-x86_64.bin" \
TRUSTCACHE="$T/db/var/firmware/xnu/macos26-os.tc" \
ROOTFS="$T/db/var/macos26-root.apfs" \
KEYSTORE="$T/db/var/keystore.bin" \
NVRAM="$T/db/var/nvram.bin" \
XM2V_SOCK="$T/db/run/m2v.sock" \
M2V_CACHE_DIR="$T/db/var/m2v-cache" \
AB_CTL_BIN="$T/db/libexec/xnu-ab-ctl-wrap" \
AB_STATE_FILE="$T/state/slots/ab-state.env" \
  bash "$REPO/tools/direct/xnu-direct-boot.sh" run >/dev/null 2>&1 || rc=$?
chmod -R 0755 "$T/db/fw"

check "xnu-direct-boot succeeds with 0555 read-only FIRMWARE_DIR" test "$rc" -eq 0
check "read-only FIRMWARE_DIR configures firmware_class.path to persistent state" \
  test "$(cat "$T/db/sys/module/firmware_class/parameters/path")" = "$T/db/var/firmware"
check "successful boot marks trial slot B good and sets BootOrder 0002,0001" bash -c '
  grep -qx "ACTIVE_SLOT=b" "$T/state/slots/ab-state.env" &&
  grep -qx "LAST_GOOD_SLOT=b" "$T/state/slots/ab-state.env" &&
  grep -qx "PENDING_SLOT=" "$T/state/slots/ab-state.env" &&
  grep -qx "efibootmgr -o 0002,0001" "$T/calls" &&
  cmp -s "$T/bundles/v2/uki-b.efi" "$T/esp/EFI/BOOT/BOOTX64.EFI"
'

# ---- 7. Explicit rollback switches active slot back to A ----
abctl rollback >/dev/null
check "rollback reverts active target back to slot A" bash -c '
  grep -qx "ACTIVE_SLOT=a" "$T/state/slots/ab-state.env" &&
  grep -qx "default xnulinux-a.conf" "$T/esp/loader/loader.conf" &&
  cmp -s "$T/bundles/v1/uki-a.efi" "$T/esp/EFI/BOOT/BOOTX64.EFI" &&
  grep -qx "efibootmgr -o 0001,0002" "$T/calls"
'

finish
