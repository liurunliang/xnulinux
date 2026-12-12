#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Run hosted macOS as a system service. It starts at boot, is stopped cleanly (its disk synced) when the host shuts down, and is
# started again after a panic or a run that ended by itself; each run's kernel log is in /var/log/xnulinux/.
#   sudo systemctl status xnulinux     journalctl -u xnulinux
#   scripts/install-service.sh remove    stop the hosted system (its disk synced first) and take the service away again
set -euo pipefail
P=$(cd "$(dirname "$0")/.." && pwd)
ARCH=$(uname -m)
case "$ARCH" in
  aarch64)
    BOOT=scripts/xnulinux-boot.sh
    CONF=/etc/xnulinux.conf
    REMOVE_FKI='scripts/vm-install-fki-service.sh remove'
    FKI_SERVICE=xnulinux-fki.service
    ;;
  x86_64)
    if [ -f "$P/scripts/x86-boot.sh" ]; then
      BOOT=scripts/x86-boot.sh
    elif [ -f "$(dirname "$0")/x86-boot.sh" ]; then
      P=$(cd "$(dirname "$0")" && pwd)
      BOOT=x86-boot.sh
    elif [ -f /usr/libexec/xnulinux/x86-boot.sh ]; then
      P=/usr/libexec/xnulinux
      BOOT=x86-boot.sh
    else
      BOOT=scripts/x86-boot.sh
    fi
    CONF=/etc/xnulinux-x86.conf
    REMOVE_FKI='scripts/x86-boot.sh remove-grub'
    FKI_SERVICE=
    ;;
  *) echo "install-service: unsupported host architecture: $ARCH" >&2; exit 1 ;;
esac
if [ "${1:-}" = remove ]; then
  # Stop through the unit when installed, or use the same boot script for a manually started system.
  if [ -f /etc/systemd/system/xnulinux.service ]; then sudo systemctl disable --now xnulinux.service; fi
  [ ! -d /sys/module/xnu ] || (cd "$P" && "$BOOT" stop)
  sudo rm -f /etc/systemd/system/xnulinux.service
  sudo systemctl daemon-reload
  echo "removed: xnulinux.service (kept: $CONF, the logs in /var/log/xnulinux, the disk; to remove the boot configuration: $REMOVE_FKI)"
  exit 0
fi
U=root
CONDITION=
if [ "$ARCH" = x86_64 ]; then
  # The default Linux entry may lack the x86 carve-out. Let systemd skip those boots.
  CONDITION="ExecCondition=\"$P/$BOOT\" check"
else
  U=$(id -un)
  # The arm64 unit runs as this user without a terminal. Check sudo without a cached password.
  [ "$(id -u)" = 0 ] || sudo -k -n true 2>/dev/null || {
    echo "$U cannot use sudo without a password, and the service runs scripts/xnulinux-boot.sh as $U with no terminal to ask on:" >&2
    echo "give $U a NOPASSWD rule (sudo visudo -f /etc/sudoers.d/xnulinux: '$U ALL=(ALL) NOPASSWD:ALL') or run this as root" >&2
    exit 1
  }
  # The arm64 runner reads the disk's UUIDs from MAC_CONF.
  M=$(unset MAC_CONF; [ -f "$CONF" ] && . "$CONF" >/dev/null; echo "${MAC_CONF:-/var/tmp/mac.conf}")
  (cd "$P" && [ -f "$M" ]) || { echo "no $M: make the disk first (scripts/mk-macvm-disk.sh, scripts/mk-puredarwin-disk.sh)" >&2; exit 1; }
  [ -f "$CONF" ] || sudo tee "$CONF" >/dev/null <<'CONF'
# The hosted macOS (scripts/xnulinux-boot.sh reads this, then /var/tmp/mac.conf for the disk's UUIDs); the environment
# overrides what is written as ${NAME:-default}
CPUS=${CPUS:-2}		# its CPUs (the Linux CPUs from 0 up; Linux keeps the rest and its device interrupts)
RAM_MB=${RAM_MB:-7900}	# its memory, within fki's carve-out
#DISK=/var/tmp/mac.img
GPU=${GPU:-auto}	# auto: the host GPU when the VM has a render node; off: CPU rendering only; remote: another machine's (GPU_REMOTE)
#GPU_REMOTE=10.0.0.2:7001	# with GPU=remote: the machine that runs xm2v-server (gpu/xnu-m2v-remote)
#XNU_ARGS="model=VirtualMac2,1"
#BOOTARGS="amfi_get_out_of_my_way=1 lp-sip0=2050 bt-transport-override=10"
CONF
fi
# Wants=, not Requires=, the unit that loads fki.ko at boot: after a kernel update that load fails (fki.ko is still the old
# kernel's), and a required unit that failed keeps this one from ever starting. xnulinux-boot.sh builds both modules for
# the running kernel and loads fki.ko itself when it is not loaded, with that unit's arguments.
sudo tee /etc/systemd/system/xnulinux.service >/dev/null <<UNIT
[Unit]
Description=xnulinux: the hosted macOS
After=network-online.target${FKI_SERVICE:+ $FKI_SERVICE}
Wants=network-online.target${FKI_SERVICE:+ $FKI_SERVICE}
StartLimitIntervalSec=600
StartLimitBurst=5

[Service]
Type=simple
User=$U
WorkingDirectory=$P
$CONDITION
ExecStart="$P/$BOOT" --wait
ExecStop="$P/$BOOT" stop
TimeoutStartSec=infinity
TimeoutStopSec=180
Restart=on-failure
RestartSec=10

[Install]
WantedBy=multi-user.target
UNIT
sudo systemctl daemon-reload
sudo systemctl enable xnulinux.service
echo "installed: sudo systemctl start xnulinux (and at every eligible boot); settings in $CONF"
