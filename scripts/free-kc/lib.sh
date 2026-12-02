# SPDX-License-Identifier: GPL-2.0-only
# Sourced by scripts/free-kc/build.sh and scripts/vm-xnu-rebuild.sh: what both need to build open-source kexts against
# the hosted kernel (scripts/free-kc/kcc.py), and the one recipe for the NFS client both link:
#   $DVM, $W, $S, $O   macOS-DroidVM's tree (DVM, ~/w/dvm), the work directory (FREE_KC_WORK, ~/w/free-kc), its sources
#                      and objects (O/NAME/objects.json, O/specs/NAME.json: scripts/free-kc/genspec.py)
#   kcc OUTDIR ...     scripts/free-kc/kcc.py --macos
#   fetch URL REV DIR [PATHS...]   a shallow checkout of one revision, only the paths given
#   kernel_framework   this kernel's Kernel.framework ($KF), what kcc.py --kext-view builds against: xnu installhdrs into
#                      objects of its own (k27h-*) when it is not there yet
#   nfs_kexts          com.apple.kext.triggers and com.apple.filesystems.nfs, compiled from Apple's open-source autofs and
#                      NFS, with their descriptions $O/specs/triggers.json and $O/specs/nfs.json
# Nothing here changes the caller's shell options; a failed step fails as the caller's set -e has it.
FREE_KC_POC=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
DVM=${DVM:-$HOME/w/dvm}; W=${FREE_KC_WORK:-$HOME/w/free-kc}
mkdir -p "$W"; W=$(cd "$W" && pwd); DVM=$(cd "$DVM" && pwd)	# every step runs in another directory: no relative names
S=$W/src; O=$W/obj; mkdir -p "$S" "$O"
export DVM NETINC=${NETINC:-$FREE_KC_POC/build/netinc}
KF=${KERNEL_FRAMEWORK:-$DVM/out/x12377/build/xnu/k27h-dst/System/Library/Frameworks/Kernel.framework/Versions/A}
AUTOFS_URL=https://github.com/apple-oss-distributions/autofs AUTOFS_REV=0e7cc99bb7bf0550e3030881958d8e3ccd75d7b4
NFS_URL=https://github.com/apple-oss-distributions/nfs NFS_REV=93733ffccece4daee73bf6306b291d1ae69130c0

kcc() { python3 "$FREE_KC_POC/scripts/free-kc/kcc.py" --macos "$@"; }

fetch() {
	local url=$1 rev=$2 dir=$3; shift 3
	[ "$(git -C "$dir" rev-parse HEAD 2>/dev/null)" = "$rev" ] && return
	rm -rf "$dir"; git init -q "$dir"
	[ $# -gt 0 ] && { git -C "$dir" sparse-checkout init --no-cone; printf '%s\n' "$@" | git -C "$dir" sparse-checkout set --stdin; }
	git -C "$dir" fetch -q --depth 1 "$url" "$rev" && git -C "$dir" checkout -q FETCH_HEAD
}

kernel_framework() {
	[ -d "$KF/PrivateHeaders" ] && return
	local HO=$DVM/out/x12377/build/xnu/k27h-obj; mkdir -p "$HO"
	( cd "$DVM/k27/iig" && find DEVELOPMENT_ARM64_BCM2837 -type f ) | while read -r f; do	# DriverKit headers come from iig's output
		mkdir -p "$HO/$(dirname "$f")"; [ -e "$HO/$f" ] || cp "$DVM/k27/iig/$f" "$HO/$f"; done
	( cd "$DVM/out/x12377" && . "$DVM/k27/x12377/env.sh" && XNU_ARCH=arm64e XNU_ARM_DT_PLATFORM=1 XNU_ARMCPU=1 XNU_TREE=../k27/xnu KDK=kdk \
		XNU_OBJ=k27h XNU_BUILD_TARGET=installhdrs XNU_DEPLOYMENT_TARGET_FLAGS="-miphoneos-version-min=26.0 -DXNU_TARGET_OS_OSX" \
		bash "$DVM/k27/x12377/build-kernel.sh" > "$W/installhdrs.log" 2>&1 ) || { tail -20 "$W/installhdrs.log"; return 1; }
}

nfs_kexts() {
	fetch "$AUTOFS_URL" "$AUTOFS_REV" "$S/autofs" /triggers/ /headers/ /mig/
	fetch "$NFS_URL" "$NFS_REV" "$S/nfs" /kext/
	kernel_framework
	# com.apple.kext.triggers (autofs-322): what nfs depends on; its MIG client stubs from autofs_prot.defs, preprocessed
	# with the kernel's own compiler
	mkdir -p "$W/autofs-mig"
	local cc_bin
	cc_bin=$(python3 -c 'import json, sys; print(json.JSONDecoder().raw_decode(open(sys.argv[1]).read())[0]["arguments"][0])' \
		"$DVM/out/x12377/build/xnu/k27-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/bsd_init.o.json")
	"$cc_bin" -E -x c -target arm64-apple-macos26.0 \
		-I "$S/autofs/headers" -I "$S/autofs/mig" -I "$KF/PrivateHeaders" -I "$KF/Headers" \
		-DKERNEL -DMACH_KERNEL_PRIVATE "$S/autofs/mig/autofs_prot.defs" \
		| "$DVM/toolchains/linux/toolchain/bin/migcom" \
			-user "$W/autofs-mig/autofs_protUser.c" -header "$W/autofs-mig/autofs_protUser.h" \
			-server /dev/null -sheader /dev/null
	( cd "$S/autofs/triggers" && kcc "$O/triggers" --kext-view -I "$S/autofs/headers" -I "$S/autofs/mig" -I "$W/autofs-mig" \
		triggers.c "$W/autofs-mig/autofs_protUser.c" )
	# com.apple.filesystems.nfs (NFS-343.100.5): the NFSv2/v3/v4.0 client VFS
	mkdir -p "$W/nfs-inc"; ln -sfn "$S/nfs/kext" "$W/nfs-inc/nfs"
	( cd "$S/nfs/kext" && kcc "$O/nfs" --kext-view -I "$S/nfs/kext" -I "$W/nfs-inc" -I "$S/nfs/kext/gss" -I "$S/nfs/kext/iokit" \
		-I "$S/autofs/headers" -D 'CC_ARRAY_LEN(x)=(sizeof(x)/sizeof((x)[0]))' \
		--after "$DVM/out/k27/xnu/bsd" \
		kext.c nfs4_subs.c nfs4_vnops.c nfs_bio.c nfs_gss.c nfs_kdebug.c nfs_lock.c \
		nfs_node.c nfs_socket.c nfs_subs.c nfs_syscalls.c nfs_vfsops.c nfs_vnops.c \
		gss/gss_krb5_mech.c iokit/iokit.cpp )
	python3 "$FREE_KC_POC/scripts/free-kc/genspec.py" "$S" "$O" "$O/specs" triggers nfs
}
