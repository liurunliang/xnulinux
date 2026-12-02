#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# scripts/mk-macvm-disk.sh, its first step first: which attached disk images it detaches before it makes its clone, and
# that a run stopped there unmounts nothing (it has mounted nothing: what is mounted in $W then is another run's).
# hdiutil is a stand-in: `info -plist` lists five attached images, `detach` is only written down, and `attach` fails,
# which ends the script there (on Linux its `cp -c` does, one line earlier). No image is touched; diskutil and sudo
# are stand-ins that fail, should the script ever get to them. The full runs further down have stand-ins of their own.
. "$(dirname "$0")/lib.sh"
sandbox_repo
check 'mk-macvm-disk.sh syntax ok' bash -n "$REPO/scripts/mk-macvm-disk.sh"
check 'mk-puredarwin-disk.sh syntax ok' bash -n "$REPO/scripts/mk-puredarwin-disk.sh"

V=$HOME/.tart/vms; mkdir -p "$V/xnumac" "$V/xnupoc" "$T/other" "$T/macvm"; printf 'fake-disk\n' > "$V/xnumac/disk.img"; : > "$V/xnupoc/disk.img"; printf 'other-installed\n' > "$HOME/installed.img"; : > "$T/other/mac.img"; printf 'existing-work-img\n' > "$T/macvm/mac.img"
# attached: disk21 an earlier run's clone ($T/macvm/mac.img), disk22 the default SRC ($V/xnumac/disk.img),
# disk23 another VM's disk.img, disk24 another image ($HOME/installed.img), disk25 another directory's mac.img
python3 - "$T/macvm/mac.img" "$V/xnumac/disk.img" "$V/xnupoc/disk.img" "$HOME/installed.img" "$T/other/mac.img" > "$T/info.plist" <<'EOF'
import plistlib, sys
image = lambda path, n: {'image-path': path, 'system-entities': [
    {'dev-entry': f'/dev/disk{n}', 'content-hint': 'GUID_partition_scheme'}, {'dev-entry': f'/dev/disk{n}s2', 'content-hint': 'Apple_APFS'}]}
sys.stdout.buffer.write(plistlib.dumps({'images': [image(p, 21 + i) for i, p in enumerate(sys.argv[1:])]}))
EOF
stub hdiutil <<'EOF'
case $1 in
  info) [ -z "${INFO_FAILS:-}" ] || { echo 'hdiutil: info failed' >&2; exit 1; }; cat "$T/info.plist";;
  detach) [ -z "${DETACH_FAILS:-}" ] || { echo 'hdiutil: detach failed - Resource busy' >&2; exit 1; };;
  attach) exit 1;;
esac
EOF
for c in diskutil sudo; do stub $c <<'EOF'
exit 1
EOF
done
detached() { grep '^hdiutil detach ' "$T/calls" | sed 's|.*/dev/||; s| .*||' | sort | tr '\n' ' '; }

# 1. Missing SRC must fail before deleting existing $W/mac.img
: > "$T/calls"
check 'missing SRC fails fast' not env SRC="$T/no-such-src.img" /bin/bash "$T/repo/scripts/mk-macvm-disk.sh" > "$T/out" 2>&1
check 'missing SRC preserves existing W/mac.img' bash -c '[ "$(cat "$1")" = "existing-work-img" ]' _ "$T/macvm/mac.img"

# 2. Attached SRC must be rejected without calling hdiutil detach on SRC
: > "$T/calls"
check 'attached SRC is refused' not /bin/bash "$T/repo/scripts/mk-macvm-disk.sh" >> "$T/out" 2>&1
check 'attached SRC never calls hdiutil detach' not called '^hdiutil detach '
check 'attached SRC unmounts nothing' not called '^diskutil unmount'

# 2a. ... also when SRC is another name (a hard link) of the attached image
ln "$V/xnumac/disk.img" "$HOME/src-link.img"
: > "$T/calls"
check 'SRC attached under another hard link is refused' not env SRC="$HOME/src-link.img" /bin/bash "$T/repo/scripts/mk-macvm-disk.sh" > "$T/link.out" 2>&1
check 'hard-linked SRC is reported as attached' grep -q "^SRC=$HOME/src-link.img is currently attached" "$T/link.out"
check 'hard-linked SRC never calls hdiutil detach' not called '^hdiutil detach '
check 'hard-linked SRC unmounts nothing' not called '^diskutil unmount'

printf 'fresh-src\n' > "$HOME/fresh.img"	# an SRC that is not attached
# 2b. hdiutil info failing ends the run with nothing detached or unmounted
: > "$T/calls"
check 'failing hdiutil info fails the run' not env INFO_FAILS=1 SRC="$HOME/fresh.img" /bin/bash "$T/repo/scripts/mk-macvm-disk.sh" >> "$T/out" 2>&1
check 'failing hdiutil info never calls hdiutil detach' not called '^hdiutil detach '
check 'failing hdiutil info unmounts nothing' not called '^diskutil unmount'

# 2c. A busy old $W/mac.img (its detach fails) ends the run with W/mac.img as it was and nothing unmounted
: > "$T/calls"
check 'busy old W/mac.img fails the run' not env DETACH_FAILS=1 SRC="$HOME/fresh.img" /bin/bash "$T/repo/scripts/mk-macvm-disk.sh" >> "$T/out" 2>&1
check 'busy old W/mac.img is detached once, without -force, and not attached again' [ "$(grep -c '^hdiutil ' "$T/calls") $(grep '^hdiutil detach' "$T/calls")" = '2 hdiutil detach /dev/disk21' ]
check 'busy old W/mac.img is preserved' bash -c '[ "$(cat "$1")" = "existing-work-img" ]' _ "$T/macvm/mac.img"
check 'busy old W/mac.img unmounts nothing' not called '^diskutil unmount'

# 3. Unattached SRC + attached old $W/mac.img + attached /other/mac.img: detach only $W/mac.img (without -force)
: > "$T/calls"
SRC="$HOME/fresh.img" /bin/bash "$T/repo/scripts/mk-macvm-disk.sh" >> "$T/out" 2>&1
check 'detaches only this run W/mac.img (not /other/mac.img or other VMs)' [ "$(detached)" = 'disk21 ' ]
check 'hdiutil detach on old W/mac.img does not use -force' not called '^hdiutil detach .* -force'

# 4. Existing OUT_DIR must be rejected without modifying its contents
mkdir -p "$T/existing-out"
printf 'keep-me\n' > "$T/existing-out/sentinel"
check 'existing OUT_DIR is refused' not env SRC="$HOME/fresh.img" OUT_DIR="$T/existing-out" /bin/bash "$T/repo/scripts/mk-macvm-disk.sh" >> "$T/out" 2>&1
check 'existing OUT_DIR contents remain intact' bash -c '[ "$(cat "$1/sentinel")" = "keep-me" ]' _ "$T/existing-out"

# Fast fail on an SRC that an output would overwrite (including mac.conf / trustcache.bin)
mkdir -p "$T/overlap"
: > "$T/overlap/mac.img"; : > "$T/overlap/mac.conf"; : > "$T/overlap/trustcache.bin"
check 'SRC overlapping W/mac.img fails fast' not env SRC="$T/overlap/mac.img" W="$T/overlap" /bin/bash "$T/repo/scripts/mk-macvm-disk.sh" >> "$T/out" 2>&1
check 'SRC overlapping W/mac.conf fails fast' not env SRC="$T/overlap/mac.conf" W="$T/overlap" /bin/bash "$T/repo/scripts/mk-macvm-disk.sh" >> "$T/out" 2>&1
check 'SRC overlapping OUT_DIR/trustcache.bin fails fast' not env SRC="$T/overlap/trustcache.bin" W="$T/overlap" /bin/bash "$T/repo/scripts/mk-macvm-disk.sh" >> "$T/out" 2>&1

# A full run with OUT_DIR, on stand-ins for the macOS disk tools and three directories for the image's volumes. The
# user's setup, the trust cache and the VM are stand-ins too: what is checked of them is that they are called, or not.
mkdir -p "$T/pywrap" "$T/vols/data/private/var/keybags" "$T/vols/data/private/etc" "$T/vols/data/Library/LaunchDaemons" \
  "$T/vols/sys/System/Library/User Template" "$T/vols/sys/System/Library/CoreServices" \
  "$T/vols/preboot/11111111-2222-3333-4444-555555555555/cryptex1/current" "$T/fake-apps/Example.app" "$T/repo/tools/hosted"
: > "$T/vols/data/private/var/keybags/old.kb"
: > "$T/vols/preboot/11111111-2222-3333-4444-555555555555/cryptex1/current/os.dmg"
: > "$T/vols/preboot/11111111-2222-3333-4444-555555555555/cryptex1/current/app.dmg"
printf 'an app\n' > "$T/fake-apps/Example.app/marker"
cat > "$T/vols/sys/System/Library/CoreServices/SystemVersion.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>ProductVersion</key><string>27.2</string>
  <key>ProductBuildVersion</key><string>26B123</string>
</dict></plist>
EOF
cat > "$T/pywrap/sitecustomize.py" <<'EOF'
import os
if os.geteuid() != 0:
    os.chown = lambda *a, **kw: None
EOF
cat > "$T/repo/tools/hosted/gui-user.py" <<'EOF'
print('gui-user: the stand-in')
EOF
cat > "$T/repo/scripts/extract-trustcache.py" <<'EOF'
import os, sys
if os.environ.get('TRUSTCACHE_FAILS'):
    sys.exit('extract-trustcache: the stand-in was told to fail')
open(sys.argv[1], 'wb').write(b'FAKE-TC')
EOF
cat > "$T/repo/scripts/vm.sh" <<'EOF'
#!/bin/bash
echo "vm.sh $*" >> "$T/calls"
exit 99
EOF
chmod +x "$T/repo/scripts/vm.sh"

stub sleep <<'EOF'
exit 0
EOF
stub chown <<'EOF'
exit 0
EOF
stub cp <<'EOF'
if [ "${1:-}" = "-c" ]; then shift; fi
exec /bin/cp "$@"
EOF
stub ditto <<'EOF'
[ -z "${DITTO_CX_FAILS:-}" ] || [ "${1##*/}" != cx ] || { echo 'ditto: the stand-in was told to fail on a cryptex' >&2; exit 1; }
mkdir -p "$2"
exec /bin/cp -Rp "$1/." "$2/"
EOF
stub sudo <<'EOF'
if [ "${1:-}" = "-n" ]; then shift; fi
env_vars=()
while [[ "${1:-}" == *=* ]]; do env_vars+=("$1"); shift; done
PYTHONPATH="$T/pywrap${PYTHONPATH:+:$PYTHONPATH}" env "${env_vars[@]}" "$@"
EOF
stub hdiutil <<'EOF'
case $1 in
  info) printf '<?xml version="1.0"?><plist version="1.0"><dict><key>images</key><array/></dict></plist>\n' ;;
  attach)
    if [[ "$*" == *"-mountpoint"* ]]; then
      mp=""; while [ $# -gt 0 ]; do [ "$1" = "-mountpoint" ] && { mp="$2"; break; }; shift; done
      mkdir -p "$mp"
    else
      echo "/dev/disk25          GUID_partition_scheme"
    fi ;;
  detach) [[ "hdiutil $*" != ${RELEASE_FAILS:-} ]] || exit 1 ;;
esac
EOF
stub diskutil <<'EOF'
case $1 in
  # (answers in one write, as the real one's are: under the script's pipefail, a `diskutil info | grep -q` whose grep
  # has its match and is gone before a second write would end as a failed pipeline, now and then)
  list)
    exec cat <<'X'
   1: APFS Volume Macintosh HD disk25s1
   2: APFS Volume Data disk25s2
   3: APFS Volume Preboot disk25s3
X
    ;;
  info)
    case $2 in
      disk25s1) exec cat <<'X'
   APFS Physical Store: disk25s2
   Volume Name: Macintosh HD
   Volume UUID: AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE
X
      ;;
      disk25s2) exec cat <<'X'
   APFS Physical Store: disk25s2
   Volume Name: Data
X
      ;;
      disk25s3) exec cat <<'X'
   APFS Physical Store: disk25s2
   Volume Name: Preboot
X
      ;;
    esac ;;
  mount)
    mp=""; dev=""; while [ $# -gt 0 ]; do
      case $1 in -mountPoint) mp="$2"; shift 2;; readOnly) shift;; *) dev="$1"; shift;; esac
    done
    case "$dev" in
      disk25s1) rmdir "$mp" 2>/dev/null || true; ln -s "$T/vols/sys" "$mp" ;;
      disk25s2) rmdir "$mp" 2>/dev/null || true; ln -s "$T/vols/data" "$mp" ;;
      disk25s3) rmdir "$mp" 2>/dev/null || true; ln -s "$T/vols/preboot" "$mp" ;;
    esac ;;
  unmount)
    [[ "diskutil $*" != ${RELEASE_FAILS:-} ]] || exit 1
    mp="${2:-}"; [ "$mp" = "force" ] && mp="${3:-}"
    if [ -L "$mp" ]; then rm -f "$mp"; mkdir -p "$mp"; fi ;;
  enableOwnership) exit 0 ;;
esac
EOF


: > "$T/calls"
OUT_STAGE="$T/stage-out"
mkdir -p "$T/work-out"
printf 'keep-w-conf\n' > "$T/work-out/mac.conf"
printf 'keep-w-tc\n' > "$T/work-out/trustcache.bin"
W="$T/work-out" SRC="$V/xnumac/disk.img" APPS="$T/fake-apps" OUT_DIR="$OUT_STAGE" MERGE_OS_CRYPTEX=0 \
  /bin/bash "$T/repo/scripts/mk-macvm-disk.sh" > "$T/staged.out" 2>&1
rc=$?
check 'OUT_DIR staging exits 0' [ "$rc" = 0 ]
check 'scripts/vm.sh not called when OUT_DIR is set' not called '^vm\.sh '
check 'staged mac.img, mac.conf, trustcache.bin exist and are non-empty (no leftover mount or .mk-macvm-disk.* dirs)' bash -c 'test -s "$1/mac.img" -a -s "$1/mac.conf" -a -s "$1/trustcache.bin" && [ "$(ls -A "$1" | sort | tr "\n" " ")" = "mac.conf mac.img trustcache.bin " ] && [ -z "$(ls -A "$(dirname "$1")" | grep "^\.mk-macvm-disk\.")" ]' _ "$OUT_STAGE"
check 'OUT_DIR mode did not overwrite existing W/mac.conf or W/trustcache.bin' bash -c '[ "$(cat "$1/mac.conf")" = "keep-w-conf" ] && [ "$(cat "$1/trustcache.bin")" = "keep-w-tc" ]' _ "$T/work-out"
ST="$T/\.mk-macvm-disk\.[A-Za-z0-9_]*"	# the run's staging directory, as a pattern: its volumes and its work are in it
check "the disk's configuration is the system volume's and Preboot's, with the macOS build" [ "$(tr '\n' ' ' < "$OUT_STAGE/mac.conf")" = \
  'ROOT_UUID=AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE BOOT_UUID=11111111-2222-3333-4444-555555555555 MACOS=26B123 ' ]
check "the user is set up on the Data volume from the system volume's template, with a password as before" called \
  "^sudo -n python3 tools/hosted/gui-user.py $ST/data $ST/sys/System/Library/User Template\$"
check 'the old keybag is gone, and the app of $APPS (taken beside the caller'"'"'s W, not the staging directory) is installed' eval \
  '[ ! -e "$T/vols/data/private/var/keybags/old.kb" ] && [ "$(cat "$T/vols/data/Applications/Example.app/marker")" = "an app" ]'
check 'the console shell job, the other jobs, the disabled daemons, the keyboard type and sysctl.conf are on the disk' python3 - "$T/vols/data" <<'EOF'
import plistlib, sys
D = sys.argv[1]
load = lambda p: plistlib.load(open(f'{D}/{p}', 'rb'))
shell = load('Library/LaunchDaemons/xnulinux.shell.plist')
assert shell['Label'] == 'xnulinux.shell' and shell['ProgramArguments'] == ['/bin/bash', '-i'] and shell['StandardInPath'] == '/dev/console', shell
for p, label in (('Library/LaunchDaemons/xnulinux.awake.plist', 'xnulinux.awake'), ('Library/LaunchDaemons/xnulinux.preboot.plist', 'xnulinux.preboot'),
                 ('Library/LaunchAgents/xnulinux.nosaver.plist', 'xnulinux.nosaver')):
    assert load(p)['Label'] == label, p
dis = load('private/var/db/com.apple.xpc.launchd/disabled.plist')
assert dis.get('com.apple.watchdogd') is True and dis.get('com.apple.bluetoothd') is True, dis
assert 'com.apple.WindowServer' not in dis and 'com.apple.loginwindow' not in dis, dis
assert load('Library/Preferences/com.apple.keyboardtype.plist') == {'keyboardtype': {'22529-4617-0': 40}}
assert open(f'{D}/private/etc/sysctl.conf').read() == 'kern.memorystatus_highwater_enabled=0\n'
EOF

# OUT_DIR as a relative path with a space in it: the disk is staged there, from the repository
: > "$T/calls"
SRC="$V/xnumac/disk.img" OUT_DIR='Release Images/out' MERGE_OS_CRYPTEX=0 /bin/bash "$T/repo/scripts/mk-macvm-disk.sh" > "$T/relative.out" 2>&1
rc=$?
check 'a relative OUT_DIR that has a space in it exits 0, the disk staged there from the repository' eval \
  '[ "$rc" = 0 ] && [ "$(ls -A "$T/repo/Release Images/out" | sort | tr "\n" " ")" = "mac.conf mac.img trustcache.bin " ]'
check '... and nothing but the disk left beside it' [ "$(ls -A "$T/repo/Release Images")" = out ]

# OUT_DIR=/ is an output directory that exists, not "no OUT_DIR": refused before any disk tool or the VM is reached
: > "$T/calls"
check 'OUT_DIR=/ is refused' not env SRC="$HOME/fresh.img" OUT_DIR=/ /bin/bash "$T/repo/scripts/mk-macvm-disk.sh" > "$T/root.out" 2>&1
check 'OUT_DIR=/ is reported as existing' grep -q '^OUT_DIR=/: already exists$' "$T/root.out"
check 'OUT_DIR=/ never calls hdiutil, diskutil or vm.sh' not called '^(hdiutil|diskutil|vm\.sh) '

# A run that fails with its volumes mounted takes down what it had mounted then (the cryptex images were detached
# already), last first, and its staging directory
: > "$T/calls"
check 'a failing trust cache step fails the run' not env TRUSTCACHE_FAILS=1 SRC="$V/xnumac/disk.img" OUT_DIR="$T/stage-tc" MERGE_OS_CRYPTEX=0 \
  /bin/bash "$T/repo/scripts/mk-macvm-disk.sh" > "$T/tc.out" 2>&1
released() { grep -E '^(diskutil unmount force|hdiutil detach .* -force)' "$T/calls" | sed 's|/[^ ]*/\.mk-macvm-disk\.[^/]*/||' | paste -sd, -; }
staged() { ls -A "$T" | grep '^\.mk-macvm-disk\.'; }	# the staging directory of a run with OUT_DIR=$T/...
volumes='diskutil unmount force preboot,diskutil unmount force sys,diskutil unmount force data,hdiutil detach /dev/disk25 -force'
check '... which force-unmounts exactly the volumes it had mounted and detaches its image' [ "$(released)" = "$volumes" ]
check '... and leaves neither a disk nor its staging directory' eval '[ ! -e "$T/stage-tc" ] && not staged'

# A run failing with a cryptex image attached detaches that first (an unmount would leave Preboot, which has the image's
# file, busy), then removes its staging directory. With something that cannot be released, the directory is kept.
cx_fails() {	# cx_fails [the release that fails too, as a pattern of its command line]
  : > "$T/calls"
  env DITTO_CX_FAILS=1 RELEASE_FAILS="${1:-}" SRC="$V/xnumac/disk.img" OUT_DIR="$T/stage-cx" MERGE_OS_CRYPTEX=0 \
    /bin/bash "$T/repo/scripts/mk-macvm-disk.sh" > "$T/cx.out" 2>&1
}
check 'a failing cryptex copy fails the run' not cx_fails
check '... which force-detaches the cryptex image before it unmounts Preboot' [ "$(released)" = "hdiutil detach cx -force,$volumes" ]
check '... and removes its staging directory' not staged
for held in 'diskutil unmount force */preboot' 'hdiutil detach */cx -force' 'hdiutil detach /dev/disk25 -force'; do
  check "with '$held' failing, the run fails" not cx_fails "$held"
  check '... releases the rest all the same' [ "$(released)" = "hdiutil detach cx -force,$volumes" ]
  check '... and keeps its staging directory, saying so' eval '[ -s "$T/$(staged)/mac.img" ] && grep -q "^cleanup: $T/$(staged) is kept" "$T/cx.out"'
  rm -rf "$T"/.mk-macvm-disk.*
done

[ $FAILED = 0 ] || sed 's/^/    | /' "$T/out" "$T/link.out" "$T/staged.out" "$T/relative.out" "$T/root.out" "$T/tc.out" "$T/cx.out" "$T/calls"
finish
