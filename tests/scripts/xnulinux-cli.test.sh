#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Deterministic stand-in tests for scripts/xnulinux unified CLI and portable tar bundle install.sh.
. "$(dirname "$0")/lib.sh"
export T VM

CLI="$REPO/scripts/xnulinux"

LIBEXEC="$T/libexec"
SHARE="$T/share"
KIT="$SHARE/kit/x86_64"
GUEST="$SHARE/guest/x86_64"
ETC="$T/etc"
VAR="$T/var"
FW="$T/fw"
CACHE="$T/cache"
mkdir -p "$LIBEXEC" "$KIT" "$GUEST/XnuCpuMetal.bundle" "$GUEST/XnuAudio.driver" "$ETC" "$VAR" "$FW" "$CACHE"
printf '{"format":1,"macos_build":"25G342"}\n' > "$KIT/kit.json"
: > "$GUEST/xnu-apfs-helper"
: > "$T/InstallAssistant.pkg"
: > "$T/existing.apfs"

export NO_SUDO=1 XNULINUX_SKIP_DKMS=1
export XNULINUX_LIBEXEC="$LIBEXEC" XNULINUX_SHARE="$SHARE"
export XNULINUX_KIT_DIR="$KIT" XNULINUX_GUEST_DIR="$GUEST"
export XNULINUX_ETC="$ETC" XNULINUX_VAR="$VAR"
export XNULINUX_FIRMWARE="$FW" XNULINUX_CACHE="$CACHE"

cat > "$LIBEXEC/x86-mk-rootfs.py" <<'EOF'
import os, sys
from pathlib import Path
Path(os.environ["T"], "calls").open("a").write("x86-mk-rootfs.py " + " ".join(sys.argv[1:]) + "\n")
out_dir = Path(sys.argv[sys.argv.index("--out-dir") + 1])
hfs = Path(sys.argv[sys.argv.index("--hfs") + 1])
out_dir.mkdir(parents=True, exist_ok=True)
hfs.parent.mkdir(parents=True, exist_ok=True)
hfs.write_bytes(b"HFS")
(out_dir / "BootKernelExtensions.kc").write_bytes(b"BOOTKC")
(out_dir / "SystemKernelExtensions.kc").write_bytes(b"SYSKC")
macos = sys.argv[sys.argv.index("--macos") + 1] if "--macos" in sys.argv else "26"
(out_dir / f"macos{macos}-os.apple.tc").write_bytes(b"APPLETC")
EOF

cat > "$LIBEXEC/x86-kit.py" <<'EOF'
import os, sys
from pathlib import Path
Path(os.environ["T"], "calls").open("a").write("x86-kit.py " + " ".join(sys.argv[1:]) + "\n")
sub = sys.argv[1]
if sub == "link":
    out = Path(sys.argv[sys.argv.index("--out") + 1])
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(b"KC")
elif sub == "extract-apfs":
    out_dir = Path(sys.argv[sys.argv.index("--out-dir") + 1])
    out_dir.mkdir(parents=True, exist_ok=True)
    (out_dir / "BootKernelExtensions.kc").write_bytes(b"BOOTKC")
    (out_dir / "SystemKernelExtensions.kc").write_bytes(b"SYSKC")
EOF

cat > "$LIBEXEC/x86-setup-desktop.py" <<'EOF'
import os, sys
from pathlib import Path
Path(os.environ["T"], "calls").open("a").write("x86-setup-desktop.py " + " ".join(sys.argv[1:]) + "\n")
tc_out = Path(sys.argv[sys.argv.index("--tc-out") + 1])
tc_out.parent.mkdir(parents=True, exist_ok=True)
tc_out.write_bytes(b"MERGEDTC")
EOF

cat > "$LIBEXEC/x86-mk-apfs.py" <<'EOF'
import os, sys
from pathlib import Path
Path(os.environ["T"], "calls").open("a").write("x86-mk-apfs.py " + " ".join(sys.argv[1:]) + "\n")
out = Path(sys.argv[sys.argv.index("--out") + 1])
out.parent.mkdir(parents=True, exist_ok=True)
out.write_bytes(b"APFS")
Path(f"{out}.conf").write_text(
    "ROOT_UUID=11111111-1111-1111-1111-111111111111\n"
    "BOOT_UUID=22222222-2222-2222-2222-222222222222\n"
    "PREBOOT_UUID=33333333-3333-3333-3333-333333333333\n"
    "DATA_UUID=22222222-2222-2222-2222-222222222222\n"
    "VOLUME_GROUP_UUID=22222222-2222-2222-2222-222222222222\n"
    "APFS_LAYOUT=split\n"
)
EOF

cat > "$LIBEXEC/x86-apple-fetch.py" <<'EOF'
import os, sys
from pathlib import Path
Path(os.environ["T"], "calls").open("a").write("x86-apple-fetch.py " + " ".join(sys.argv[1:]) + "\n")
out = Path(sys.argv[sys.argv.index("--out") + 1])
out.parent.mkdir(parents=True, exist_ok=True)
out.write_bytes(b"PKG" if sys.argv[1] == "download" else b"APPLETC")
EOF

cat > "$LIBEXEC/x86-trustcache.py" <<'EOF'
import os, sys
from pathlib import Path
Path(os.environ["T"], "calls").open("a").write("x86-trustcache.py " + " ".join(sys.argv[1:]) + "\n")
out = Path(sys.argv[sys.argv.index("--out") + 1])
out.parent.mkdir(parents=True, exist_ok=True)
out.write_bytes(b"MERGEDTC")
EOF

cat > "$LIBEXEC/apfs-probe.py" <<'EOF'
import os, sys
from pathlib import Path
Path(os.environ["T"], "calls").open("a").write("apfs-probe.py " + " ".join(sys.argv[1:]) + "\n")
print("ROOT_UUID=aaaaaaaa-aaaa-aaaa-aaaa-aaaaaaaaaaaa")
print("BOOT_UUID=bbbbbbbb-bbbb-bbbb-bbbb-bbbbbbbbbbbb")
print("PREBOOT_UUID=cccccccc-cccc-cccc-cccc-cccccccccccc")
print("APFS_LAYOUT=single")
EOF

cat > "$LIBEXEC/x86-boot.sh" <<'EOF'
#!/bin/bash
echo "x86-boot.sh DISPLAY_MODE=${DISPLAY_MODE:-} XNU_CONF=${XNU_CONF:-} LIBEXEC_DIR=${LIBEXEC_DIR:-} $*" >> "$T/calls"
EOF
chmod +x "$LIBEXEC"/*.py "$LIBEXEC/x86-boot.sh"

# ---- 1. xnulinux setup --pkg ----
: > "$T/calls"
python3 "$CLI" setup --pkg "$T/InstallAssistant.pkg" > "$T/out" 2>&1; rc=$?
check "xnulinux setup --pkg exits 0" [ "$rc" = 0 ]
chk_pkg_flow() {
  called "^x86-mk-rootfs\.py " &&
  called "^x86-kit\.py link " &&
  called "^x86-setup-desktop\.py " &&
  called "^x86-mk-apfs\.py .*--apfs-helper "
}
chk_pkg_conf() {
  grep -Fq 'KC=${KC:-'"$FW/xnu/kc-x86_64.bin"'}' "$ETC/xnulinux-x86.conf" &&
  grep -Fq 'ROOTFS=${ROOTFS:-'"$VAR/macos26-root.apfs"'}' "$ETC/xnulinux-x86.conf" &&
  grep -Fq 'ROOT_UUID=${ROOT_UUID:-11111111-1111-1111-1111-111111111111}' "$ETC/xnulinux-x86.conf"
}
check "... invokes x86-mk-rootfs.py -> x86-kit.py link -> x86-setup-desktop.py -> x86-mk-apfs.py" chk_pkg_flow
check "... writes xnulinux-x86.conf with KC, TRUSTCACHE, ROOTFS, and APFS UUIDs" chk_pkg_conf

# ---- 2. xnulinux setup --fetch-apple --rm-pkg ----
: > "$T/calls"
python3 "$CLI" setup --fetch-apple --rm-pkg > "$T/out" 2>&1; rc=$?
check "xnulinux setup --fetch-apple --rm-pkg exits 0" [ "$rc" = 0 ]
check "... downloads InstallAssistant-25G342.pkg via x86-apple-fetch.py" called "^x86-apple-fetch\.py download "
check "... removes downloaded .pkg when --rm-pkg is passed" [ ! -e "$CACHE/InstallAssistant-25G342.pkg" ]

# ---- 2b. xnulinux setup --macos 15 --fetch-apple --rm-pkg ----
KIT15="$T/kit15"
mkdir -p "$KIT15"
printf '{"macos_major":"15","macos_version":"15.8.3","macos_build":"24H241"}\n' > "$KIT15/kit.json"
: > "$T/calls"
python3 "$CLI" setup --macos 15 --kit-dir "$KIT15" --fetch-apple --rm-pkg > "$T/out15" 2>&1; rc=$?
check "xnulinux setup --macos 15 --fetch-apple --rm-pkg exits 0" [ "$rc" = 0 ]
check "... downloads macOS 15 InstallAssistant-24H241.pkg with --major 15" called "^x86-apple-fetch\.py download .*--major 15 .*InstallAssistant-24H241\.pkg"
chk_macos15_conf() {
  grep -Fq 'TRUSTCACHE=${TRUSTCACHE:-'"$FW/xnu/macos15-os.tc"'}' "$ETC/xnulinux-x86.conf" &&
  grep -Fq 'ROOTFS=${ROOTFS:-'"$VAR/macos15-root.apfs"'}' "$ETC/xnulinux-x86.conf"
}
check "... writes macos15-os.tc and macos15-root.apfs to xnulinux-x86.conf" chk_macos15_conf

# ---- 3. xnulinux setup --apfs ----
: > "$T/calls"
python3 "$CLI" setup --apfs "$T/existing.apfs" --pkg "$T/InstallAssistant.pkg" > "$T/out" 2>&1; rc=$?
check "xnulinux setup --apfs exits 0" [ "$rc" = 0 ]
chk_apfs_flow() {
  called "^x86-kit\.py extract-apfs " &&
  called "^x86-apple-fetch\.py extract-trustcache " &&
  called "^x86-trustcache\.py merge "
}
chk_apfs_no_helper() {
  local line
  line=$(grep "^x86-trustcache\.py merge " "$T/calls")
  [[ "$line" == *"XnuCpuMetal.bundle"* ]] && [[ "$line" != *"xnu-apfs-helper"* ]]
}
check "... extracts KCs via x86-kit.py extract-apfs and base trustcache via x86-apple-fetch.py" chk_apfs_flow
check "... excludes xnu-apfs-helper from trustcache merge while keeping XnuCpuMetal.bundle" chk_apfs_no_helper
check "... writes APFS ROOTFS path to xnulinux-x86.conf" grep -Fq 'ROOTFS=${ROOTFS:-'"$T/existing.apfs"'}' "$ETC/xnulinux-x86.conf"

# ---- 4. start / stop / status ----
: > "$T/calls"
python3 "$CLI" start --viewer > "$T/out" 2>&1
python3 "$CLI" start --drm > "$T/out" 2>&1
python3 "$CLI" stop > "$T/out" 2>&1
python3 "$CLI" status > "$T/out" 2>&1; rc=$?
chk_boot_ops() {
  called "^x86-boot\.sh DISPLAY_MODE=viewer XNU_CONF=$ETC/xnulinux-x86\.conf LIBEXEC_DIR=$LIBEXEC *$" &&
  called "^x86-boot\.sh DISPLAY_MODE=drm XNU_CONF=$ETC/xnulinux-x86\.conf LIBEXEC_DIR=$LIBEXEC *$" &&
  called "^x86-boot\.sh .* stop$" &&
  called "^x86-boot\.sh .* check$" &&
  [ "$rc" = 0 ]
}
check "xnulinux start/stop/status delegate with DISPLAY_MODE and XNU_CONF" chk_boot_ops

# ---- 5. xnulinux direct enable/disable with KEEP_PACKAGE_FILES=1 ----
LIBEXEC_DIRECT="$T/libexec-direct"
mkdir -p "$LIBEXEC_DIRECT" "$T/d-grub.d" "$T/d-boot/grub" "$T/d-systemd" "$T/d-nm/conf.d" "$T/d-mods" "$T/d-proc" "$T/d-sys/class/drm/renderD128/device"
cp "$REPO/scripts/x86-direct-install.sh" "$LIBEXEC_DIRECT/"
cp "$REPO/tools/direct/xnu-direct-boot.sh" "$REPO/tools/direct/xnulinux-direct.service" "$REPO/tools/direct/xnulinux-direct.target" "$LIBEXEC_DIRECT/"
cp "$REPO/scripts/vm-net-up.sh" "$REPO/scripts/apfs-probe.py" "$REPO/scripts/x86-hfs.sh" "$LIBEXEC_DIRECT/"
printf '#!/bin/bash\nexit 0\n' > "$LIBEXEC_DIRECT/xnud"
printf '#!/bin/bash\nexit 0\n' > "$LIBEXEC_DIRECT/x86-boot.sh"
chmod +x "$LIBEXEC_DIRECT"/*.sh "$LIBEXEC_DIRECT/xnud"
: > "$T/d-mods/fki.ko"; : > "$T/d-mods/xnu.ko"
printf '0x8086\n' > "$T/d-sys/class/drm/renderD128/device/vendor"
printf 'MemTotal:        7966720 kB\n' > "$T/d-proc/meminfo"
cat > "$T/d-proc/iomem" <<'IOMEM'
00100000-79aaffff : System RAM
100000000-27dffffff : System RAM
IOMEM

stub uname <<'EOF'
case "${1:-}" in -m) echo x86_64;; -r) echo 6.12.111-test;; *) echo Linux;; esac
EOF
stub findmnt <<'EOF'
echo "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee"
EOF
stub grub-probe <<'EOF'
echo "/dev/sda2"
EOF
stub grub-reboot <<'EOF'
exit 0
EOF
stub depmod <<'EOF'
exit 0
EOF
stub systemctl <<'EOF'
case "${1:-}" in
  is-enabled) exit 1 ;;
  *) exit 0 ;;
esac
EOF
cat > "$T/fake_grub_lib" <<'EOF'
grub_probe="$T/bin/grub-probe"
make_system_path_relative_to_its_root() { echo "$1"; }
prepare_grub_to_access_device() { echo "search --set=root aaaa"; }
EOF
stub update-grub <<'EOF'
if [ -x "$T/d-grub.d/43_xnulinux_direct" ]; then
  sed "s|/usr/share/grub/grub-mkconfig_lib|$T/fake_grub_lib|" "$T/d-grub.d/43_xnulinux_direct" > "$T/run_43.sh"
  sh "$T/run_43.sh" > "$T/d-boot/grub/grub.cfg"
else
  : > "$T/d-boot/grub/grub.cfg"
fi
EOF

XNULINUX_LIBEXEC="$LIBEXEC_DIRECT" \
KVER="6.12.111-test" \
SYSTEMD_DIR="$T/d-systemd" \
NM_CONF_DIR="$T/d-nm/conf.d" \
GRUB_DIR="$T/d-grub.d" \
GRUB_CFG="$T/d-boot/grub/grub.cfg" \
GRUB_ENV="$T/d-boot/grub/grubenv" \
MOD_INSTALL_DIR="$T/d-mods" \
PROC_ROOT="$T/d-proc" \
SYSFS_ROOT="$T/d-sys" \
python3 "$CLI" direct enable --carve-mb 0 > "$T/direct-en.out" 2>&1; rc=$?
[ "$rc" = 0 ] || { echo "--- direct enable failed (rc=$rc) ---"; cat "$T/direct-en.out"; }
check "xnulinux direct enable installs GRUB + systemd direct units from installed LIBEXEC" bash -c '
  [ "'"$rc"'" = 0 ] &&
  test -x "'"$T/d-grub.d/43_xnulinux_direct"'" &&
  grep -qF "'"$LIBEXEC_DIRECT"'/xnu-direct-boot.sh" "'"$T/d-systemd/xnulinux-direct.service"'"
'

XNULINUX_LIBEXEC="$LIBEXEC_DIRECT" \
KVER="6.12.111-test" \
SYSTEMD_DIR="$T/d-systemd" \
NM_CONF_DIR="$T/d-nm/conf.d" \
GRUB_DIR="$T/d-grub.d" \
GRUB_CFG="$T/d-boot/grub/grub.cfg" \
GRUB_ENV="$T/d-boot/grub/grubenv" \
MOD_INSTALL_DIR="$T/d-mods" \
PROC_ROOT="$T/d-proc" \
SYSFS_ROOT="$T/d-sys" \
python3 "$CLI" direct disable > "$T/direct-dis.out" 2>&1; rc=$?
check "xnulinux direct disable removes GRUB + units while preserving package LIBEXEC files" bash -c '
  [ "'"$rc"'" = 0 ] &&
  test ! -e "'"$T/d-grub.d/43_xnulinux_direct"'" &&
  test ! -e "'"$T/d-systemd/xnulinux-direct.service"'" &&
  test -x "'"$LIBEXEC_DIRECT/xnud"'" &&
  test -x "'"$LIBEXEC_DIRECT/x86-direct-install.sh"'"
'

# ---- 6. Portable tar.zst install.sh lifecycle ----
BUNDLE="$T/bundle"
DEST="$T/dest"
mkdir -p "$BUNDLE/rootfs/usr/bin" "$BUNDLE/rootfs/usr/libexec/xnulinux" \
         "$BUNDLE/rootfs/usr/share/xnulinux/kit/x86_64" \
         "$BUNDLE/rootfs/usr/share/xnulinux/guest/x86_64" \
         "$BUNDLE/rootfs/usr/src/xnulinux-0.6.0" \
         "$BUNDLE/rootfs/usr/share/doc/xnulinux"
: > "$BUNDLE/rootfs/usr/bin/xnulinux"
: > "$BUNDLE/rootfs/usr/libexec/xnulinux/x86-boot.sh"
: > "$BUNDLE/rootfs/usr/share/xnulinux/kit/x86_64/kit.json"
: > "$BUNDLE/rootfs/usr/share/xnulinux/guest/x86_64/guest.json"
: > "$BUNDLE/rootfs/usr/src/xnulinux-0.6.0/dkms.conf"
: > "$BUNDLE/rootfs/usr/share/doc/xnulinux/LICENSE"
python3 -c '
import importlib.util
from pathlib import Path
spec = importlib.util.spec_from_file_location("pkg_dist", Path("'"$REPO/scripts/x86-package-dist.py"'"))
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
Path("'"$BUNDLE/install.sh"'").write_text(mod.render_portable_install_sh("0.6.0"))
'
chmod +x "$BUNDLE/install.sh"

bash "$BUNDLE/install.sh" install --destdir "$DEST" --no-dkms > "$T/inst.out" 2>&1; rc1=$?
bash "$BUNDLE/install.sh" status --destdir "$DEST" > "$T/stat.out" 2>&1; rc2=$?
: > "$DEST/var/lib/xnulinux/macos26-root.apfs"
bash "$BUNDLE/install.sh" uninstall --destdir "$DEST" --no-dkms > "$T/uninst.out" 2>&1; rc3=$?
check "portable install.sh install/status/uninstall --destdir preserves user /var/lib/xnulinux" bash -c '
  [ "'"$rc1"'" = 0 ] && [ "'"$rc2"'" = 0 ] && [ "'"$rc3"'" = 0 ] &&
  test ! -e "'"$DEST/usr/bin/xnulinux"'" &&
  test ! -e "'"$DEST/usr/libexec/xnulinux"'" &&
  test ! -e "'"$DEST/usr/share/xnulinux"'" &&
  test -f "'"$DEST/var/lib/xnulinux/macos26-root.apfs"'"
'

# ---- 7. xnulinux grub install/boot-once/remove and setup conf preservation ----
LIBEXEC_GRUB="$T/libexec-grub"
ETC_GRUB="$T/g-etc"
mkdir -p "$LIBEXEC_GRUB" "$ETC_GRUB" "$T/g-grub.d" "$T/g-boot/grub" "$T/g-proc"
cp "$LIBEXEC"/*.py "$LIBEXEC_GRUB/"
cp "$REPO/scripts/x86-boot.sh" "$LIBEXEC_GRUB/x86-boot.sh"
chmod +x "$LIBEXEC_GRUB/x86-boot.sh" "$LIBEXEC_GRUB"/*.py
printf 'NAME="Ubuntu"\nID=ubuntu\n' > "$T/g-os-release"
printf 'BOOT_IMAGE=/boot/vmlinuz root=UUID=aaaaaaaa ro quiet\n' > "$T/g-proc/cmdline"
printf 'processor\t: 0\naddress sizes\t: 48 bits physical, 48 bits virtual\n' > "$T/g-proc/cpuinfo"
cat > "$T/g-proc/iomem" <<'IOMEM'
00100000-79aaffff : System RAM
100000000-27dffffff : System RAM
IOMEM

stub grub-reboot <<'EOF'
printf '%s\n' "$*" > "$T/grub-reboot-call"
EOF
stub grub-editenv <<'EOF'
echo "next_entry=$(cat "$T/grub-reboot-call" 2>/dev/null || true)"
EOF
stub update-grub <<'EOF'
if [ -x "$T/g-grub.d/42_xnulinux" ]; then
  sed "s|/usr/share/grub/grub-mkconfig_lib|$T/fake_grub_lib|" "$T/g-grub.d/42_xnulinux" > "$T/run_42.sh"
  sh "$T/run_42.sh" > "$T/g-boot/grub/grub.cfg"
else
  : > "$T/g-boot/grub/grub.cfg"
fi
EOF

XNULINUX_LIBEXEC="$LIBEXEC_GRUB" \
XNULINUX_ETC="$ETC_GRUB" \
KVER="6.12.111-test" \
GRUB_DIR="$T/g-grub.d" \
GRUB_CFG="$T/g-boot/grub/grub.cfg" \
GRUB_ENV="$T/g-boot/grub/grubenv" \
PROC_ROOT="$T/g-proc" \
OS_RELEASE="$T/g-os-release" \
python3 "$CLI" grub install --carve-mb 4096 > "$T/grub-inst.out" 2>&1; rc=$?
[ "$rc" = 0 ] || { echo "--- grub install failed (rc=$rc) ---"; cat "$T/grub-inst.out"; }
check "xnulinux grub install --carve-mb 4096 creates distro-aware GRUB entry and conf" bash -c '
  [ "'"$rc"'" = 0 ] &&
  test -x "'"$T/g-grub.d/42_xnulinux"'" &&
  grep -Fq "Ubuntu (xnulinux x86_64, Linux 6.12.111-test)" "'"$T/g-boot/grub/grub.cfg"'" &&
  grep -Fq "memmap=4096M\$0x140000000" "'"$T/g-boot/grub/grub.cfg"'" &&
  grep -Fq "CARVE_MB=\${CARVE_MB:-4096}" "'"$ETC_GRUB/xnulinux-x86.conf"'" &&
  grep -Fq "CARVE_BASE=\${CARVE_BASE:-0x140000000}" "'"$ETC_GRUB/xnulinux-x86.conf"'"
'

XNULINUX_LIBEXEC="$LIBEXEC_GRUB" \
XNULINUX_ETC="$ETC_GRUB" \
python3 "$CLI" setup --pkg "$T/InstallAssistant.pkg" > "$T/grub-setup.out" 2>&1; rc=$?
check "... xnulinux setup preserves CARVE_MB / CARVE_BASE in xnulinux-x86.conf" bash -c '
  [ "'"$rc"'" = 0 ] &&
  grep -Fq "CARVE_MB=\${CARVE_MB:-4096}" "'"$ETC_GRUB/xnulinux-x86.conf"'" &&
  grep -Fq "CARVE_BASE=\${CARVE_BASE:-0x140000000}" "'"$ETC_GRUB/xnulinux-x86.conf"'" &&
  grep -Fq "ROOT_UUID=\${ROOT_UUID:-11111111-1111-1111-1111-111111111111}" "'"$ETC_GRUB/xnulinux-x86.conf"'"
'

XNULINUX_LIBEXEC="$LIBEXEC_GRUB" \
XNULINUX_ETC="$ETC_GRUB" \
KVER="6.12.111-test" \
GRUB_CFG="$T/g-boot/grub/grub.cfg" \
GRUB_ENV="$T/g-boot/grub/grubenv" \
python3 "$CLI" grub boot-once > "$T/grub-once.out" 2>&1; rc=$?
check "... xnulinux grub boot-once arms xnulinux-x86_64-6.12.111-test" bash -c '
  [ "'"$rc"'" = 0 ] &&
  [ "$(cat "'"$T/grub-reboot-call"'")" = "xnulinux-x86_64-6.12.111-test" ]
'

XNULINUX_LIBEXEC="$LIBEXEC_GRUB" \
XNULINUX_ETC="$ETC_GRUB" \
KVER="6.12.111-test" \
GRUB_DIR="$T/g-grub.d" \
GRUB_CFG="$T/g-boot/grub/grub.cfg" \
GRUB_ENV="$T/g-boot/grub/grubenv" \
python3 "$CLI" grub remove > "$T/grub-rm.out" 2>&1; rc=$?
check "... xnulinux grub remove cleans 42_xnulinux and CARVE_* while preserving ROOTFS/UUIDs" bash -c '
  [ "'"$rc"'" = 0 ] &&
  test ! -e "'"$T/g-grub.d/42_xnulinux"'" &&
  ! grep -Fq "CARVE_MB=" "'"$ETC_GRUB/xnulinux-x86.conf"'" &&
  grep -Fq "ROOT_UUID=\${ROOT_UUID:-11111111-1111-1111-1111-111111111111}" "'"$ETC_GRUB/xnulinux-x86.conf"'"
'

finish
