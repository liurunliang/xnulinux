#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Scripts that are given a path relative to where the caller stands, and work somewhere else: console-send-file.sh
# (LOCAL), xnulinux-boot.sh (MAC_CONF, DISK), free-kc/build.sh (FREE_KC_WORK, DVM, both with a space) and build-host.sh (W). Each runs as
# it is from $T/there, a directory that is not the repository's, on stand-ins for what it calls.
. "$(dirname "$0")/lib.sh"
sandbox_repo kexts
R=$T/repo; mkdir -p "$T/there"; cd "$T/there" || exit 1

# console-send-file.sh: the hosted console gets the caller's file, whatever the repository has under that name
echo 127.0.0.1 > "$T/vm.ip"; : > "$T/vmkey"; stub_ssh	# scripts/vm.sh's, next to the repository; the VM's console channel
vmstub sudo <<'EOF'
exec "$@"
EOF
echo "the caller's notes" > notes.txt; echo "the repository's notes" > "$R/notes.txt"; echo 'only here' > here.txt
typed() { sed -n 's/^echo \(.*\) >> .*/\1/p' "$VM/dev/xnu-chan0" | python3 -c 'import base64, sys; sys.stdout.write(base64.b64decode(sys.stdin.read()).decode())'; }
/bin/bash "$R/scripts/console-send-file.sh" here.txt /tmp/h > "$T/out" 2>&1; s=$?
check 'console-send-file.sh FILE (a file where the caller is): it is what gets typed' [ "$s $(typed)" = '0 only here' ]
: > "$VM/dev/xnu-chan0"; /bin/bash "$R/scripts/console-send-file.sh" notes.txt /tmp/n >> "$T/out" 2>&1
check "... also when the repository has a file of that name" [ "$(typed)" = "the caller's notes" ]
: > "$VM/dev/xnu-chan0"; /bin/bash "$R/scripts/console-send-file.sh" nothing.txt /tmp/precious >> "$T/out" 2>&1; s=$?
check '... and a file that is not there is an error, with nothing typed (the first line typed removes REMOTE)' [ $s != 0 -a ! -s "$VM/dev/xnu-chan0" ]
stub base64 <<'EOF'
printf aGFsZiBvZiBp; exit 1	# half of it, then an error (the file could not be read to its end)
EOF
: > "$VM/dev/xnu-chan0"; /bin/bash "$R/scripts/console-send-file.sh" here.txt /tmp/precious >> "$T/out" 2>&1; s=$?; rm "$T/bin/base64"
check '... a file that cannot be read and encoded to its end is an error too, with nothing typed' [ $s != 0 -a ! -s "$VM/dev/xnu-chan0" ]
rm -f "$VM/dev/xnu-chan0"; mkdir "$VM/dev/xnu-chan0"	# a console channel that does not open (on the host: somebody has it, EBUSY)
/bin/bash "$R/scripts/console-send-file.sh" here.txt /tmp/h >> "$T/out" 2>&1; s=$?
check '... a console channel that cannot be opened is an error' [ $s != 0 ]
rmdir "$VM/dev/xnu-chan0"; mkfifo "$VM/dev/xnu-chan0"; ( : < "$VM/dev/xnu-chan0" ) &	# one that is read no more (on the host: the run over, EPIPE)
/bin/bash "$R/scripts/console-send-file.sh" here.txt /tmp/h >> "$T/out" 2>&1; s=$?; wait
check '... and one that stops taking the lines is an error' [ $s != 0 ]
rm -f "$VM/dev/xnu-chan0"
[ $FAILED = 0 ] || sed 's/^/    | /' "$T/out"

# xnulinux-boot.sh: stopped at its first build step by a make that fails, after it has read its configuration and before
# it does anything as root (sudo fails too). The stand-in make writes down the DISK the script would boot from (the
# caller exported it, so make inherits it). One change is made to the script: the kernel build directory whose
# Module.symvers it reads (/lib/modules/...) is under $T, with an empty one (no fki in vmlinux), so the test does not
# depend on the host having kernel headers.
f=$FAILED
stub sudo <<'EOF'
exit 1
EOF
stub make <<'EOF'
echo "$PWD" > "$T/make.cwd"; echo "${DISK:-}" > "$T/make.disk"; echo "make (stand-in): stops the boot here" >&2; exit 2
EOF
printf 'ROOT_UUID=1111\nBOOT_UUID=2222\n' > pd.conf; : > pd.img
sed "s|/lib/modules|$T/lib/modules|g" "$REPO/scripts/xnulinux-boot.sh" > "$R/scripts/xnulinux-boot.sh"
mkdir -p "$T/lib/modules/$(uname -r)/build"; : > "$T/lib/modules/$(uname -r)/build/Module.symvers"
if [ -e /etc/xnulinux.conf ] || [ -d /sys/module/xnu ]; then
  echo 'skip  xnulinux-boot.sh: this host has a hosted system of its own (/etc/xnulinux.conf would be read)'
else
  MAC_CONF=pd.conf DISK=pd.img /bin/bash "$R/scripts/xnulinux-boot.sh" > "$T/out" 2>&1
  check 'xnulinux-boot.sh with MAC_CONF=pd.conf (docs/free-kc.md): the UUIDs are read from the file where the caller is' called '^make '
  check '... and DISK=pd.img is that directory'"'"'s pd.img, from where xnu.ko is loaded' \
    eval '[ -s "$T/make.cwd" ] && cd "$(cat "$T/make.cwd")" && [ "$(cat "$T/make.disk")" -ef "$T/there/pd.img" ]'
  cd "$T/there" || exit 1
  [ $FAILED = $f ] || sed 's/^/    | /' "$T/out"
fi

# free-kc/build.sh: kcc.py and genspec.py are the repository's; the compiler (the k27 recipes' "cc"), mk-template.py and
# kclink.py are stand-ins that write their output, PureDarwin and Mbed TLS are a few empty files "fetched already"
f=$FAILED
stub sudo <<'EOF'
exec "$@"
EOF
stub cc <<'EOF'
while [ $# -gt 1 ]; do [ "$1" != -o ] || : > "$2"; shift; done
EOF
stub git <<'EOF'
[ "$1 $3 $4" != '-C rev-parse HEAD' ] || cat "$2/.rev"
EOF
echo 'import sys; open(sys.argv[4], "w").write("template\n")' > "$R/scripts/free-kc/mk-template.py"
rm -rf "$R/scripts/kclink"; mkdir -p "$R/scripts/kclink"
cat > "$R/scripts/kclink/kclink.py" <<'EOF'
import json, sys
natives = sys.argv[sys.argv.index('--native') + 1:]
for n in natives: json.load(open(json.load(open(n))['objects']))	# as kclink reads a kext's description and its object list
open(sys.argv[3], 'w').write('collection\n'); print('wrote', sys.argv[3], 'with', len(natives), 'kexts')
EOF
E=free-kc/src/pd/src/Kernel/Extensions; O=dvm/out/x12377; X=dvm/out/k27
mkdir -p $E/amfi $E/pthread $E/IOStorageFamily $E/HFSEncodings $E/hfs/core \
  free-kc/src/IONetworkingFamily free-kc/src/autofs/triggers free-kc/src/autofs/headers free-kc/src/autofs/mig \
  free-kc/src/nfs/kext/gss free-kc/src/nfs/kext/iokit free-kc/src/mbedtls $O/native-kexts \
  $O/build/xnu/k27-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT $O/build/xnu/k27-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT \
  $O/build/xnu/k27h-dst/System/Library/Frameworks/Kernel.framework/Versions/A/PrivateHeaders $X/xnu/bsd \
  dvm/toolchains/linux/toolchain/bin "$T/out.d"
sed -n 's/.* PD_REV=\([0-9a-f]*\).*/\1/p' "$R/scripts/free-kc/build.sh" > free-kc/src/pd/.rev
sed -n 's/.* IONET_REV=\([0-9a-f]*\).*/\1/p' "$R/scripts/free-kc/build.sh" > free-kc/src/IONetworkingFamily/.rev
sed -n 's/.* AUTOFS_REV=\([0-9a-f]*\).*/\1/p' "$R/scripts/free-kc/lib.sh" > free-kc/src/autofs/.rev
sed -n 's/.* NFS_REV=\([0-9a-f]*\).*/\1/p' "$R/scripts/free-kc/lib.sh" > free-kc/src/nfs/.rev
sed -n 's/^MBEDTLS_REV=//p' "$R/kexts/free/corecrypto/mbedtls.rev" > free-kc/src/mbedtls/.rev
for k in amfi/Info pthread/pthread-Info IOStorageFamily/Info HFSEncodings/Info hfs/Info; do
  printf '<plist version="1.0"><dict><key>CFBundleIdentifier</key><string>org.test.%s</string></dict></plist>\n' "${k%%/*}" > "$E/$k.plist"
done
printf '<plist version="1.0"><dict><key>CFBundleIdentifier</key><string>$(PRODUCT_BUNDLE_IDENTIFIER)</string><key>OSBundleCompatibleVersion</key><string>1.0.0b1</string></dict></plist>\n' > free-kc/src/IONetworkingFamily/Info.plist
printf '<plist version="1.0"><dict><key>CFBundleIdentifier</key><string>$(PRODUCT_BUNDLE_IDENTIFIER)</string><key>OSBundleCompatibleVersion</key><string>1.0.0d1</string></dict></plist>\n' > free-kc/src/autofs/triggers/Info.plist
printf '<plist version="1.0"><dict><key>CFBundleIdentifier</key><string>$(PRODUCT_BUNDLE_IDENTIFIER)</string></dict></plist>\n' > free-kc/src/nfs/kext/macosx-Info.plist
: > $E/IOStorageFamily/a.cpp; : > $E/HFSEncodings/a.c; : > $E/HFSEncodings/b.cpp; : > $E/hfs/core/a.c; : > $E/hfs/core/b.cpp; : > $E/hfs/core/kext-config.h
for src in IOEthernetController IOEthernetInterface IOKernelDebugger IOMbufMemoryCursor IONetworkController IONetworkData IONetworkInterface IONetworkMedium IONetworkStack IONetworkUserClient IOOutputQueue IOPacketQueue; do
  : > "free-kc/src/IONetworkingFamily/$src.cpp"
done
: > free-kc/src/autofs/triggers/triggers.c; : > free-kc/src/autofs/mig/autofs_prot.defs
for src in kext nfs4_subs nfs4_vnops nfs_bio nfs_gss nfs_kdebug nfs_lock nfs_node nfs_socket nfs_subs nfs_syscalls nfs_vfsops nfs_vnops; do
  : > "free-kc/src/nfs/kext/$src.c"
done
: > free-kc/src/nfs/kext/gss/gss_krb5_mech.c; : > free-kc/src/nfs/kext/iokit/iokit.cpp
cat > dvm/toolchains/linux/toolchain/bin/migcom <<'EOF'
#!/bin/sh
while [ $# -gt 1 ]; do
  case "$1" in -user|-header) : > "$2"; shift 2 ;; *) shift ;; esac
done
EOF
chmod +x dvm/toolchains/linux/toolchain/bin/migcom
for r in iokit/DEVELOPMENT/IOPlatformExpert.cpo.json bsd/DEVELOPMENT/bsd_init.o.json; do
  echo '{"directory": "/", "file": "x.c", "arguments": ["cc", "-c", "x.c", "-o", "x.o"]}' > "$O/build/xnu/k27-obj/DEVELOPMENT_ARM64_BCM2837/$r"
done
for k in XnuCPU XnuDisk XnuDrm XnuChan XnuEthernet; do mkdir -p $O/native-kexts/$k; echo '[]' > $O/native-kexts/$k/objects.json; done	# vm-xnu-rebuild.sh's
echo 'Darwin Kernel Version 27.2.0: a stand-in' > $X/kernel-k27.macho
# run with a space in both names, beside directories named as the part before it: a path split at the space would be
# another directory, which fetch would remove (rm -rf) and the build would write into
mv free-kc 'free kc'; mv dvm 'the dvm'; mkdir free the; echo keep > free/sentinel; echo keep > the/sentinel
DVM='the dvm' FREE_KC_WORK='free kc' OUT=$T/out.d/kc-free.bin /bin/bash "$R/scripts/free-kc/build.sh" > "$T/out" 2>&1; s=$?
mv 'free kc' free-kc; mv 'the dvm' dvm
check "free-kc/build.sh with DVM='the dvm' FREE_KC_WORK='free kc': the collection is built" [ $s = 0 -a -s "$T/out.d/kc-free.bin" ]
check "... and the directories 'free' and 'the' beside them are left as they were" \
  eval '[ "$(ls -A free) $(ls -A the) $(cat free/sentinel the/sentinel)" = "sentinel sentinel keep
keep" ]'
check "... of its nine open-source kexts and xnulinux's five (XnuCPU, XnuDisk, XnuDrm, XnuChan, XnuEthernet): 14" grep -qx 'wrote .* with 14 kexts' "$T/out"
check '... resolves $(PRODUCT_BUNDLE_IDENTIFIER) for IONetworkingFamily, triggers, nfs and strips XnuEthernet patch_personalities' \
  python3 -c '
import json
assert json.load(open("free-kc/obj/specs/IONetworkingFamily.json"))["bundle"] == "com.apple.iokit.IONetworkingFamily"
assert json.load(open("free-kc/obj/specs/IONetworkingFamily.json"))["compatible_version"] == "1.0.0b1"
assert json.load(open("free-kc/obj/specs/triggers.json"))["bundle"] == "com.apple.kext.triggers"
assert json.load(open("free-kc/obj/specs/nfs.json"))["bundle"] == "com.apple.filesystems.nfs"
eth = json.load(open("free-kc/obj/specs/XnuEthernet.json"))
assert "patch_personalities" not in eth and eth["vtable"]["base_kext"] == "com.apple.iokit.IONetworkingFamily"
'
check '... its objects in FREE_KC_WORK, none beside the sources they were compiled from' \
  eval '[ -s free-kc/obj/corecrypto/objects.json ] && [ -z "$(find "$R/kexts" free-kc/src -name objects.json)" ]'
[ $FAILED = $f ] || tail -8 "$T/out" | sed 's/^/    | /'

# build-host.sh: make gets the output directory the header promises ($W/out/linux), whatever directory it runs in
f=$FAILED
mkdir -p w/src/linux/drivers w/src/linux/scripts
echo 'source "drivers/fki/Kconfig"' > w/src/linux/drivers/Kconfig; echo 'obj-$(CONFIG_FKI) += fki/' > w/src/linux/drivers/Makefile
printf '#!/bin/sh\n' > w/src/linux/scripts/config; chmod +x w/src/linux/scripts/config
for c in rsync nproc; do stub $c <<'EOF'
echo 4
EOF
done
stub make <<'EOF'
for a in "$@"; do case $a in O=*) o=${a#O=};; Image) mkdir -p "$o/arch/arm64/boot" && : > "$o/arch/arm64/boot/Image";; esac; done
EOF
W=w /bin/bash "$R/scripts/build-host.sh" > "$T/out" 2>&1; s=$?
check 'build-host.sh with W=w: the kernel is built into w/out/linux, not into the Linux tree' \
  [ $s = 0 -a -e w/out/linux/arch/arm64/boot/Image -a ! -e w/src/linux/w ]
[ $FAILED = $f ] || sed 's/^/    | /' "$T/out"
finish
