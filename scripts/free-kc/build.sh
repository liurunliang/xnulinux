#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# In the VM, after scripts/vm-xnu-rebuild.sh: a kernel collection with none of Apple's kexts. The hosted kernel and xnulinux's
# own kexts (XnuCPU, XnuDisk, XnuDrm, XnuChan, XnuEthernet), plus the kexts a Darwin userland needs, built from open-source
# Apple / PureDarwin sources as arm64e with this kernel's own compile flags and headers (scripts/free-kc/kcc.py): a permissive
# AMFI, pthread, IOStorageFamily, HFSEncodings, hfs, IONetworkingFamily, triggers and nfs; and xnulinux's own corecrypto kext
# (kexts/free/corecrypto: Mbed TLS behind the kernel's corecrypto interface). It boots PureDarwin's userland from an HFS+ disk
# (scripts/mk-puredarwin-disk.sh, which prints its pd.conf):
#   MAC_CONF=pd.conf DISK=pd.img IMAGE=xnu/kc-free.bin TRUSTCACHE= GPU=off scripts/xnulinux-boot.sh
# Sources are fetched at pinned revisions (Mbed TLS: kexts/free/corecrypto/mbedtls.rev).
#
# Nothing of Apple's is read: the collection is linked into an empty one that mk-template.py makes from layout numbers
# (layout.json) and XNU's own pseudo-extensions.
set -euo pipefail
POC=$(cd "$(dirname "$0")/../.." && pwd)
. "$POC/scripts/free-kc/lib.sh"	# DVM, W, S, O, KF, kcc, fetch, kernel_framework, nfs_kexts (triggers and nfs)
OUT=${OUT:-/lib/firmware/xnu/kc-free.bin}
PD_URL=https://github.com/AFK-surf/PureDarwin PD_REV=b3b4b2812fdd1c5c251dc3089b5a1a9e00d29970
IONET_URL=https://github.com/apple-oss-distributions/IONetworkingFamily IONET_REV=bb910e2b458939f6b1f53c0fa6907f258b431ea4
MBEDTLS_URL=https://github.com/Mbed-TLS/mbedtls MBEDTLS_REV=$(sed -n 's/^MBEDTLS_REV=//p' "$POC/kexts/free/corecrypto/mbedtls.rev")
F=$POC/kexts/free
E=src/Kernel/Extensions
fetch "$PD_URL" "$PD_REV" "$S/pd" /$E/IOStorageFamily/ /$E/HFSEncodings/ /$E/hfs/ /$E/pthread/ /$E/amfi/ /src/Kernel/xnu/EXTERNAL_HEADERS/ \
	/src/Libraries/libSystem/pthread/include/ /src/Libraries/libSystem/pthread/private/
fetch "$IONET_URL" "$IONET_REV" "$S/IONetworkingFamily" '/*.cpp' '/*.h' '/Info.plist'
fetch "$MBEDTLS_URL" "$MBEDTLS_REV" "$S/mbedtls" /include/ /library/
E=$S/pd/src/Kernel/Extensions
kernel_framework

# the kexts (each step stops the build when a source fails)
# corecrypto: the kernel's own view of its headers (it registers with libkern's and osfmk's interfaces), not the macOS target
C=$F/corecrypto
MBED=(); for f in $(sed -n 's/^MBEDTLS_SOURCES=//p' "$C/mbedtls.rev"); do MBED+=("$S/mbedtls/library/$f"); done
( cd "$C" && python3 "$POC/scripts/free-kc/kcc.py" "$O/corecrypto" -I "$C" -I "$S/mbedtls/include" -I "$S/mbedtls/library" --after "$C/compat" \
	-D 'MBEDTLS_CONFIG_FILE="mbedtls_config_xnulinux.h"' cc_kext.c cc_digest.c cc_aes.c cc_des.c cc_chachapoly.c cc_rsa.c \
	cc_platform.c cc_selftest.c "${MBED[@]}" )
# PureDarwin's AMFI stub, with PureDarwin's CoreEntitlements headers (it declares their coreentitlements_t itself) and
# TrustCache headers (after this kernel's own)
mkdir -p "$W/ce-inc"; ln -sfn "$S/pd/src/Kernel/xnu/EXTERNAL_HEADERS/CoreEntitlements" "$W/ce-inc/CoreEntitlements"
( cd "$E/amfi" && kcc "$O/amfi" --kext-view -I "$F/compat/include" -I "$W/ce-inc" \
	--after "$S/pd/src/Kernel/xnu/EXTERNAL_HEADERS" -D XNU_KERNEL_PRIVATE -D MACH_KERNEL_PRIVATE -D PRIVATE=1 \
	--cflag=-Wno-int-conversion --cflag=-Wno-implicit-function-declaration amfi_kext_main.c amfi_entitlements.cpp )
( cd "$E/pthread" && kcc "$O/pthread" --kext-view -I "$E/pthread/compat" -I "$E/pthread" -I "$S/pd/src/Libraries/libSystem/pthread/include" \
	-I "$S/pd/src/Libraries/libSystem/pthread/private" -D __PTHREAD_EXPOSE_INTERNALS__ -D PRIVATE=1 -D XNU_KERNEL_PRIVATE \
	-D MACH_KERNEL_PRIVATE -D PD_FORCE_LOCAL_STDATOMIC --cflag=-Wno-int-conversion --cflag=-Wno-implicit-function-declaration \
	--cflag=-Wno-incompatible-library-redeclaration "--cflag=-include$S/pd/src/Kernel/xnu/EXTERNAL_HEADERS/stdatomic.h" \
	"--cflag=-include$S/pd/src/Kernel/xnu/EXTERNAL_HEADERS/pd_pthread_sched.h" kern_init.c kern_support.c kern_synch.c )
( cd "$E/IOStorageFamily" && kcc "$O/IOStorageFamily" -I "$E/IOStorageFamily/include" --after "$NETINC" \
	"--cflag=-include$DVM/out/k27/xnu/libkern/libkern/OSMalloc.h" "--cflag=-include$F/compat/devfs-ready.h" *.cpp )
( cd "$E/HFSEncodings" && kcc "$O/HFSEncodings" -I "$E/HFSEncodings" -I "$E/hfs/core" --after "$NETINC" *.c *.cpp )
# hfs's kext-config.h: its two compatibility declarations clash with this kernel's own headers, and the iOS target the
# kernel builds for would select HFS's iOS configuration (content protection) where the kexts are macOS's
sed -e '/^extern int tsleep(void \*chan/d; /^extern int proc_is_forcing_hfs_case_sensitivity/d' \
	-e 's|^#if (TARGET_OS_IPHONE && !TARGET_OS_SIMULATOR) // iOS (real hardware)|#if 0 // xnulinux: macOS settings|' \
	"$E/hfs/core/kext-config.h" > "$W/hfs-kext-config.h"
( cd "$E/hfs" && kcc "$O/hfs" --kext-view --drop-def CONFIG_PROTECT -I "$E/hfs/shim" -I "$E/hfs/core" -I "$E/hfs/hfs_encodings" \
	-I "$E/IOStorageFamily/include" -I "$NETINC" "--cflag=-include$W/hfs-kext-config.h" core/*.c core/*.cpp )
# IONetworkingFamily-188 (open-source APSL): built with __PRIVATE_SPI__ so IOEthernetController's vtable matches XnuEthernet
mkdir -p "$W/ionet-inc/IOKit"; ln -sfn "$S/IONetworkingFamily" "$W/ionet-inc/IOKit/network"
( cd "$S/IONetworkingFamily" && kcc "$O/IONetworkingFamily" --kext-view --drop-def IOKITSTATS \
	-I "$S/IONetworkingFamily" -I "$W/ionet-inc" -D __PRIVATE_SPI__ \
	IOEthernetController.cpp IOEthernetInterface.cpp IOKernelDebugger.cpp IOMbufMemoryCursor.cpp \
	IONetworkController.cpp IONetworkData.cpp IONetworkInterface.cpp IONetworkMedium.cpp \
	IONetworkStack.cpp IONetworkUserClient.cpp IOOutputQueue.cpp IOPacketQueue.cpp )
# com.apple.kext.triggers and com.apple.filesystems.nfs (scripts/free-kc/lib.sh, as vm-xnu-rebuild.sh links them with Apple's kexts)
nfs_kexts
for c in kmod-start osmalloc loadtag kalloc-type; do ( cd "$F/compat" && kcc "$O/compat/$c" --kext-view $c.c ); done
python3 "$POC/scripts/free-kc/genspec.py" "$S" "$O" "$O/specs" \
	corecrypto amfi pthread IOStorageFamily HFSEncodings hfs IONetworkingFamily
# XnuEthernet's spec patches IOTimeSyncFamily (absent in kc-free.bin); keep its vtable check against native IONetworkingFamily
python3 -c 'import json, sys; d = json.load(open(sys.argv[1])); d.pop("patch_personalities", None); json.dump(d, open(sys.argv[2], "w"), indent=1)' \
	"$POC/kexts/XnuEthernet/XnuEthernet.json" "$O/specs/XnuEthernet.json"

N=(); for k in corecrypto amfi pthread IOStorageFamily HFSEncodings hfs IONetworkingFamily triggers nfs; do N+=("$O/specs/$k.json"); done
for k in XnuCPU XnuDisk XnuDrm XnuChan; do N+=("$POC/kexts/$k/$k.json"); done
N+=("$O/specs/XnuEthernet.json")
# the collection is linked into an empty one made from layout numbers and XNU's own pseudo-extensions (mk-template.py):
# nothing of Apple's kernelcache is read
python3 "$POC/scripts/free-kc/mk-template.py" "$POC/scripts/free-kc/layout.json" "$DVM/out/k27/xnu" \
	"$(strings "$DVM/out/k27/kernel-k27.macho" | sed -n 's/^Darwin Kernel Version \([0-9.]*\):.*/\1/p' | head -1)" "$W/kc-template.bin"
# the link (scripts/kclink, as vm-xnu-rebuild.sh links; the specs' object lists of xnulinux's kexts are relative to $DVM)
( cd "$DVM" && python3 "$POC/scripts/kclink/kclink.py" "$W/kc-template.bin" out/k27/kernel-k27.macho "$W/kc-free.bin" --native "${N[@]}" \
	> "$W/kclink.log" 2>&1 ) || { tail -5 "$W/kclink.log"; exit 1; }
grep -E "^wrote" "$W/kclink.log"
sudo cp "$W/kc-free.bin" "$OUT" && echo "kernel collection without Apple's kexts: $OUT"
