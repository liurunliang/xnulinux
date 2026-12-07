#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Atomic A/B slot manager & OTA upgrade tool for immutable xnulinux x86_64 appliances.
#
# Manages two rootfs slots (A/B) — either raw GPT partitions (SLOT_{A,B}_DEV or
# PARTLABEL=XNULINUX-{A,B}) or file-backed loop images on persistent STATE — paired
# with two UEFI UKI executables under $ESP_DIR/EFI/xnulinux/xnulinux-{a,b}.efi.
#
# Subcommands:
#   x86-ab-ctl.sh init-layout [--esp DIR] [--state DIR] [--default-slot a|b]
#   x86-ab-ctl.sh status
#   x86-ab-ctl.sh upgrade <bundle_dir_or_tarball> [--slot a|b] [--tries N] [--bootstrap] [--force-slot]
#   x86-ab-ctl.sh mark-good [--slot a|b]
#   x86-ab-ctl.sh rollback
set -euo pipefail
export PATH="$PATH:/usr/local/sbin:/usr/local/bin:/usr/sbin:/sbin"

ESP_DIR=${ESP_DIR:-/boot/efi}
STATE_DIR=${STATE_DIR:-/var/lib/xnulinux}
AB_STATE_FILE=${AB_STATE_FILE:-$STATE_DIR/slots/ab-state.env}
SLOT_A_DEV=${SLOT_A_DEV:-}
SLOT_B_DEV=${SLOT_B_DEV:-}
DEV_ROOT=${DEV_ROOT:-/dev}
PROC_ROOT=${PROC_ROOT:-/proc}
SYSFS_ROOT=${SYSFS_ROOT:-/sys}
EFIBOOTMGR_BIN=${EFIBOOTMGR_BIN:-efibootmgr}
FORCE_EFIBOOTMGR=${FORCE_EFIBOOTMGR:-0}

die() {
  echo "x86-ab-ctl: ERROR: $*" >&2
  exit 1
}

run_root() {
  if [ "$(id -u)" -eq 0 ] || [ -n "${NO_SUDO:-}" ]; then
    "$@"
  else
    sudo "$@"
  fi
}

load_ab_state() {
  ACTIVE_SLOT="a"
  LAST_GOOD_SLOT="a"
  PENDING_SLOT=""
  TRIES_LEFT="0"
  SLOT_A_VERSION=""
  SLOT_A_SHA256=""
  SLOT_B_VERSION=""
  SLOT_B_SHA256=""
  if [ -r "$AB_STATE_FILE" ]; then
    # shellcheck disable=SC1090
    . "$AB_STATE_FILE"
  fi
}

write_ab_state_atomic() {
  local dir tmp
  dir=$(dirname "$AB_STATE_FILE")
  tmp="$AB_STATE_FILE.tmp.$$"
  run_root mkdir -p "$dir"
  run_root tee "$tmp" >/dev/null <<EOF
# SPDX-License-Identifier: GPL-2.0-only
ACTIVE_SLOT=$ACTIVE_SLOT
LAST_GOOD_SLOT=$LAST_GOOD_SLOT
PENDING_SLOT=$PENDING_SLOT
TRIES_LEFT=$TRIES_LEFT
SLOT_A_VERSION=$SLOT_A_VERSION
SLOT_A_SHA256=$SLOT_A_SHA256
SLOT_B_VERSION=$SLOT_B_VERSION
SLOT_B_SHA256=$SLOT_B_SHA256
EOF
  run_root sync "$tmp" 2>/dev/null || sync || true
  run_root mv -f "$tmp" "$AB_STATE_FILE"
}

detect_booted_slot() {
  if [ -r "$PROC_ROOT/cmdline" ]; then
    local tok
    for tok in $(cat "$PROC_ROOT/cmdline" 2>/dev/null || true); do
      case "$tok" in
        xnu.slot=a|xnu.slot=A|xnu.slot=0) echo "a"; return 0 ;;
        xnu.slot=b|xnu.slot=B|xnu.slot=1) echo "b"; return 0 ;;
      esac
    done
  fi
  echo "${ACTIVE_SLOT:-a}"
}

other_slot() {
  case "$1" in
    a) echo "b" ;;
    b) echo "a" ;;
    *) die "invalid slot '$1' (expected a or b)" ;;
  esac
}

slot_dev_path() {
  local slot="$1"
  if [ "$slot" = "a" ] && [ -n "$SLOT_A_DEV" ]; then
    echo "$SLOT_A_DEV"
    return 0
  fi
  if [ "$slot" = "b" ] && [ -n "$SLOT_B_DEV" ]; then
    echo "$SLOT_B_DEV"
    return 0
  fi
  local upper
  upper=$(echo "$slot" | tr 'ab' 'AB')
  if [ -b "$DEV_ROOT/disk/by-partlabel/XNULINUX-$upper" ]; then
    echo "$DEV_ROOT/disk/by-partlabel/XNULINUX-$upper"
    return 0
  fi
  return 1
}

write_systemd_boot_layout() {
  local default_slot="$1"
  run_root mkdir -p "$ESP_DIR/EFI/xnulinux" "$ESP_DIR/EFI/BOOT" "$ESP_DIR/loader/entries"

  run_root tee "$ESP_DIR/loader/entries/xnulinux-a.conf" >/dev/null <<'EOF'
title xnulinux macOS Appliance (Slot A)
efi /EFI/xnulinux/xnulinux-a.efi
EOF
  run_root tee "$ESP_DIR/loader/entries/xnulinux-b.conf" >/dev/null <<'EOF'
title xnulinux macOS Appliance (Slot B)
efi /EFI/xnulinux/xnulinux-b.efi
EOF
  local tmp_loader="$ESP_DIR/loader/.loader.conf.tmp.$$"
  run_root tee "$tmp_loader" >/dev/null <<EOF
default xnulinux-${default_slot}.conf
timeout 1
console-mode keep
EOF
  run_root mv -f "$tmp_loader" "$ESP_DIR/loader/loader.conf"
}

uefi_active() {
  [ "$FORCE_EFIBOOTMGR" = "1" ] || [ -d "$SYSFS_ROOT/firmware/efi/efivars" ]
}

efi_find_slot_num() {
  local slot="$1"
  command -v "$EFIBOOTMGR_BIN" >/dev/null 2>&1 || return 1
  "$EFIBOOTMGR_BIN" -v 2>/dev/null | awk -v pat="xnulinux-${slot}" '
    $0 ~ /^Boot[0-9A-Fa-f]{4}/ && index(tolower($0), tolower(pat)) > 0 {
      num = substr($1, 5, 4)
      print num
      exit 0
    }
  '
}

arm_efi_boot_next() {
  local slot="$1"
  uefi_active || return 0
  command -v "$EFIBOOTMGR_BIN" >/dev/null 2>&1 || return 0
  local bnum=""
  bnum=$(efi_find_slot_num "$slot" || true)
  if [ -n "$bnum" ]; then
    run_root "$EFIBOOTMGR_BIN" -n "$bnum" >/dev/null
  fi
}

commit_efi_boot_order() {
  local primary="$1" secondary
  secondary=$(other_slot "$primary")
  uefi_active || return 0
  command -v "$EFIBOOTMGR_BIN" >/dev/null 2>&1 || return 0
  local pnum="" snum=""
  pnum=$(efi_find_slot_num "$primary" || true)
  snum=$(efi_find_slot_num "$secondary" || true)
  if [ -n "$pnum" ] && [ -n "$snum" ]; then
    run_root "$EFIBOOTMGR_BIN" -o "${pnum},${snum}" >/dev/null
  elif [ -n "$pnum" ]; then
    run_root "$EFIBOOTMGR_BIN" -o "${pnum}" >/dev/null
  fi
}

install_atomic_file() {
  local src="$1" dst="$2" expected_sha="$3" mode="${4:-0644}"
  local actual_sha dir tmp
  actual_sha=$(sha256sum "$src" | awk '{print $1}')
  [ "$actual_sha" = "$expected_sha" ] || \
    die "checksum mismatch for $src (expected $expected_sha got $actual_sha)"

  dir=$(dirname "$dst")
  tmp="${dir}/.$(basename "$dst").tmp.$$"
  run_root mkdir -p "$dir"
  run_root cp -f "$src" "$tmp"
  run_root chmod "$mode" "$tmp"
  run_root sync "$tmp" 2>/dev/null || sync || true
  local copied_sha
  copied_sha=$(run_root sha256sum "$tmp" | awk '{print $1}')
  if [ "$copied_sha" != "$expected_sha" ]; then
    run_root rm -f "$tmp"
    die "staged write verification failed for $dst"
  fi
  run_root mv -f "$tmp" "$dst"
}

write_block_slot() {
  local src="$1" blk="$2" size="$3" expected_sha="$4"
  local blk_bytes actual_sha
  if command -v blockdev >/dev/null 2>&1; then
    blk_bytes=$(run_root blockdev --getsize64 "$blk" 2>/dev/null || echo 0)
    if [ "$blk_bytes" -gt 0 ] && [ "$size" -gt "$blk_bytes" ]; then
      die "image ($size B) exceeds partition $blk ($blk_bytes B)"
    fi
  fi
  run_root dd if="$src" of="$blk" bs=4M conv=fsync status=none
  run_root sync "$blk" 2>/dev/null || sync || true
  actual_sha=$(run_root head -c "$size" "$blk" | sha256sum | awk '{print $1}')
  [ "$actual_sha" = "$expected_sha" ] || \
    die "raw slot write readback checksum mismatch on $blk (expected $expected_sha got $actual_sha)"
}

cmd_init_layout() {
  local def_slot="a"
  while [ $# -gt 0 ]; do
    case "$1" in
      --esp)          ESP_DIR="$2"; shift 2 ;;
      --state)        STATE_DIR="$2"; AB_STATE_FILE="$STATE_DIR/slots/ab-state.env"; shift 2 ;;
      --default-slot) def_slot="$2"; shift 2 ;;
      *)              die "unknown init-layout option '$1'" ;;
    esac
  done
  case "$def_slot" in a|b) ;; *) die "invalid --default-slot '$def_slot'" ;; esac

  run_root mkdir -p "$STATE_DIR/slots" "$STATE_DIR/firmware/xnu" \
                    "$STATE_DIR/cache/m2v-cache" "$STATE_DIR/log" \
                    "$STATE_DIR/network/iwd" "$STATE_DIR/network/nm" "$STATE_DIR/network/bluetooth"
  write_systemd_boot_layout "$def_slot"
  if [ ! -e "$AB_STATE_FILE" ]; then
    ACTIVE_SLOT="$def_slot"
    LAST_GOOD_SLOT="$def_slot"
    PENDING_SLOT=""
    TRIES_LEFT="0"
    SLOT_A_VERSION=""
    SLOT_A_SHA256=""
    SLOT_B_VERSION=""
    SLOT_B_SHA256=""
    write_ab_state_atomic
  fi
  echo "Initialized A/B layout (esp=$ESP_DIR state=$STATE_DIR default=$def_slot)"
}

cmd_status() {
  load_ab_state
  local booted inactive health uki_a uki_b
  booted=$(detect_booted_slot)
  inactive=$(other_slot "$ACTIVE_SLOT")
  if [ -n "$PENDING_SLOT" ]; then
    health="trial-pending"
  else
    health="good"
  fi
  uki_a=0; [ -r "$ESP_DIR/EFI/xnulinux/xnulinux-a.efi" ] && uki_a=1
  uki_b=0; [ -r "$ESP_DIR/EFI/xnulinux/xnulinux-b.efi" ] && uki_b=1
  cat <<EOF
BOOTED_SLOT=$booted
ACTIVE_SLOT=$ACTIVE_SLOT
LAST_GOOD_SLOT=$LAST_GOOD_SLOT
PENDING_SLOT=$PENDING_SLOT
TRIES_LEFT=$TRIES_LEFT
INACTIVE_SLOT=$inactive
HEALTH_STATE=$health
SLOT_A_VERSION=$SLOT_A_VERSION
SLOT_A_SHA256=$SLOT_A_SHA256
SLOT_B_VERSION=$SLOT_B_VERSION
SLOT_B_SHA256=$SLOT_B_SHA256
UKI_A_PRESENT=$uki_a
UKI_B_PRESENT=$uki_b
EOF
}

cmd_upgrade() {
  local bundle="${1:-}"
  [ -n "$bundle" ] || die "upgrade requires <bundle_dir_or_tarball>"
  shift || true

  local target_slot="" tries="3" bootstrap="0" force_slot="0"
  while [ $# -gt 0 ]; do
    case "$1" in
      --slot)       target_slot="$2"; shift 2 ;;
      --tries)      tries="$2"; shift 2 ;;
      --bootstrap)  bootstrap="1"; shift ;;
      --force-slot) force_slot="1"; shift ;;
      *)            die "unknown upgrade option '$1'" ;;
    esac
  done
  [[ "$tries" =~ ^[0-9]+$ ]] && [ "$tries" -ge 1 ] || die "--tries must be >= 1"

  load_ab_state
  local booted
  booted=$(detect_booted_slot)
  if [ -z "$target_slot" ]; then
    if [ "$bootstrap" = "1" ]; then
      target_slot="$ACTIVE_SLOT"
    else
      target_slot=$(other_slot "$ACTIVE_SLOT")
    fi
  fi
  case "$target_slot" in a|b) ;; *) die "invalid --slot '$target_slot'" ;; esac
  if [ "$bootstrap" != "1" ] && [ "$force_slot" != "1" ] && [ "$target_slot" = "$booted" ]; then
    die "refusing to overwrite currently booted slot '$booted' (pass --force-slot or --bootstrap to override)"
  fi

  local bdir="$bundle" unpack_dir=""
  if [ -f "$bundle" ]; then
    run_root mkdir -p "$STATE_DIR/slots"
    unpack_dir="$STATE_DIR/slots/.unpack-$$"
    rm -rf "$unpack_dir"
    mkdir -p "$unpack_dir"
    trap 'rm -rf "$unpack_dir"' EXIT
    tar -xf "$bundle" -C "$unpack_dir"
    bdir="$unpack_dir"
  elif [ ! -d "$bundle" ]; then
    die "bundle not found: $bundle"
  fi
  [ -r "$bdir/manifest.json" ] || die "missing manifest.json in $bdir"

  local mf_vals=()
  while IFS= read -r line; do
    mf_vals+=("$line")
  done < <(python3 - "$bdir/manifest.json" "$target_slot" <<'PY'
import json, sys

mf = json.load(open(sys.argv[1]))
slot = sys.argv[2]
if mf.get("format_version") != 1:
    sys.exit(f"unsupported manifest format_version: {mf.get('format_version')}")
uki_key = f"uki_{slot}_file"
sha_key = f"uki_{slot}_sha256"
for k in ("image_version", "fstype", "rootfs_file", "rootfs_size", "rootfs_sha256", uki_key, sha_key):
    if k not in mf or mf[k] in ("", None):
        sys.exit(f"manifest missing field {k}")
print(mf["image_version"])
print(mf["fstype"])
print(mf["rootfs_file"])
print(mf["rootfs_size"])
print(mf["rootfs_sha256"])
print(mf[uki_key])
print(mf[sha_key])
PY
  )
  [ "${#mf_vals[@]}" -eq 7 ] || die "failed parsing manifest.json"
  local ver="${mf_vals[0]}" fstype="${mf_vals[1]}" rfile="${mf_vals[2]}" rsize="${mf_vals[3]}"
  local rsha="${mf_vals[4]}" ufile="${mf_vals[5]}" usha="${mf_vals[6]}"
  case "$fstype" in squashfs|erofs) ;; *) die "unsupported manifest fstype '$fstype'" ;; esac

  local rpath="$bdir/$rfile" upath="$bdir/$ufile"
  [ -r "$rpath" ] || die "missing rootfs image $rpath"
  [ -r "$upath" ] || die "missing UKI image $upath"

  local actual_rsha actual_usha actual_rsize
  actual_rsha=$(sha256sum "$rpath" | awk '{print $1}')
  [ "$actual_rsha" = "$rsha" ] || die "rootfs checksum mismatch (expected $rsha got $actual_rsha)"
  actual_rsize=$(wc -c < "$rpath" | tr -d '[:space:]')
  [ "$actual_rsize" = "$rsize" ] || die "rootfs size mismatch (expected $rsize got $actual_rsize)"
  actual_usha=$(sha256sum "$upath" | awk '{print $1}')
  [ "$actual_usha" = "$usha" ] || die "UKI checksum mismatch (expected $usha got $actual_usha)"

  # Stage UKI first so a bad ESP fails before writing rootfs slots.
  local target_uki="$ESP_DIR/EFI/xnulinux/xnulinux-${target_slot}.efi"
  install_atomic_file "$upath" "$target_uki" "$usha" 0644

  local blk=""
  if blk=$(slot_dev_path "$target_slot" 2>/dev/null) && [ -b "$blk" ]; then
    write_block_slot "$rpath" "$blk" "$rsize" "$rsha"
  else
    install_atomic_file "$rpath" "$STATE_DIR/slots/rootfs-${target_slot}.img" "$rsha" 0644
  fi

  if [ "$target_slot" = "a" ]; then
    SLOT_A_VERSION="$ver"
    SLOT_A_SHA256="$rsha"
  else
    SLOT_B_VERSION="$ver"
    SLOT_B_SHA256="$rsha"
  fi

  write_systemd_boot_layout "$target_slot"

  if [ "$bootstrap" = "1" ]; then
    ACTIVE_SLOT="$target_slot"
    LAST_GOOD_SLOT="$target_slot"
    PENDING_SLOT=""
    TRIES_LEFT="0"
    install_atomic_file "$upath" "$ESP_DIR/EFI/BOOT/BOOTX64.EFI" "$usha" 0644
    write_ab_state_atomic
    commit_efi_boot_order "$target_slot"
    echo "Bootstrapped slot $target_slot (version=$ver fstype=$fstype)"
  else
    PENDING_SLOT="$target_slot"
    TRIES_LEFT="$tries"
    write_ab_state_atomic
    arm_efi_boot_next "$target_slot"
    echo "Staged trial upgrade -> slot $target_slot (version=$ver fstype=$fstype tries=$tries)"
  fi
}

cmd_mark_good() {
  load_ab_state
  local slot=""
  while [ $# -gt 0 ]; do
    case "$1" in
      --slot) slot="$2"; shift 2 ;;
      *)      die "unknown mark-good option '$1'" ;;
    esac
  done
  if [ -z "$slot" ]; then
    if [ -r "$PROC_ROOT/cmdline" ] && grep -q 'xnu\.slot=' "$PROC_ROOT/cmdline" 2>/dev/null; then
      slot=$(detect_booted_slot)
    elif [ -n "$PENDING_SLOT" ]; then
      slot="$PENDING_SLOT"
    else
      slot="$ACTIVE_SLOT"
    fi
  fi
  case "$slot" in a|b) ;; *) die "invalid slot '$slot'" ;; esac

  local uki="$ESP_DIR/EFI/xnulinux/xnulinux-${slot}.efi"
  if [ -d "$ESP_DIR/EFI/xnulinux" ] && [ ! -r "$uki" ]; then
    die "cannot mark slot '$slot' good: missing $uki"
  fi

  ACTIVE_SLOT="$slot"
  LAST_GOOD_SLOT="$slot"
  PENDING_SLOT=""
  TRIES_LEFT="0"
  write_ab_state_atomic

  if [ -r "$uki" ]; then
    write_systemd_boot_layout "$slot"
    local uki_sha
    uki_sha=$(sha256sum "$uki" | awk '{print $1}')
    install_atomic_file "$uki" "$ESP_DIR/EFI/BOOT/BOOTX64.EFI" "$uki_sha" 0644
    commit_efi_boot_order "$slot"
  fi
  echo "Marked slot $slot as good (ACTIVE_SLOT=$ACTIVE_SLOT LAST_GOOD_SLOT=$LAST_GOOD_SLOT)"
}

cmd_rollback() {
  load_ab_state
  local target=""
  if [ -n "$PENDING_SLOT" ]; then
    target="$LAST_GOOD_SLOT"
  else
    local alt
    alt=$(other_slot "$ACTIVE_SLOT")
    if [ -r "$ESP_DIR/EFI/xnulinux/xnulinux-${alt}.efi" ] && \
       { [ -r "$STATE_DIR/slots/rootfs-${alt}.img" ] || slot_dev_path "$alt" >/dev/null 2>&1; }; then
      target="$alt"
    else
      target="$LAST_GOOD_SLOT"
    fi
  fi
  [ -n "$target" ] && [ -r "$ESP_DIR/EFI/xnulinux/xnulinux-${target}.efi" ] || \
    die "no valid rollback target found"

  ACTIVE_SLOT="$target"
  LAST_GOOD_SLOT="$target"
  PENDING_SLOT=""
  TRIES_LEFT="0"
  write_ab_state_atomic

  write_systemd_boot_layout "$target"
  local uki="$ESP_DIR/EFI/xnulinux/xnulinux-${target}.efi"
  local uki_sha
  uki_sha=$(sha256sum "$uki" | awk '{print $1}')
  install_atomic_file "$uki" "$ESP_DIR/EFI/BOOT/BOOTX64.EFI" "$uki_sha" 0644
  commit_efi_boot_order "$target"
  echo "Rolled back active boot target -> slot $target"
}

CMD="${1:-}"
[ -n "$CMD" ] && shift || true

case "$CMD" in
  init-layout) cmd_init_layout "$@" ;;
  status)      cmd_status "$@" ;;
  upgrade)     cmd_upgrade "$@" ;;
  mark-good)   cmd_mark_good "$@" ;;
  rollback)    cmd_rollback "$@" ;;
  -h|--help|"")
    sed -n '2,15p' "$0" | sed 's/^# \{0,1\}//'
    [ -n "$CMD" ] && exit 0 || exit 2
    ;;
  *)
    die "unknown subcommand '$CMD'"
    ;;
esac
