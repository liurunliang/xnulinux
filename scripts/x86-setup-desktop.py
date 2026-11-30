#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Configure a writable macOS 26.x Intel HFS+ rootfs for full desktop boot (M6),
with zero sudo and zero macOS machine required.

Uses a 1-shot QEMU KVM Linux helper (hfsplus.ko + 9p) to:
  1. Fix /private/var/db/dslocal/nodes/Default mode (0700), copy out admin/staff
     group plists and SystemVersion.plist, and seed /Users/<name> from User Template.
  2. Generate local admin user + auto-login + Setup Assistant skip (matching
     tools/hosted/gui-user.py), stage build/macos26-intel/XnuCpuMetal.bundle into
     /Library/GPUBundles/, enable WindowServer/loginwindow/ScreenSharing, and install
     hosted desktop launchd jobs (awake, nosaver, keyboardtype, sysctl.conf).
  3. Apply the small overlay tar into the HFS+ rootfs and verify with fsck.hfsplus -n.
"""
import argparse
import hashlib
import io
import lzma
import os
import plistlib
import shutil
import subprocess
import sys
import tarfile
import time
import uuid
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

DISABLED_DESKTOP_DAEMONS = [
    # Hardware/firmware services absent on hosted x86_64
    "com.apple.watchdogd",
    "com.apple.iomfb_bics_daemon",
    "com.apple.audiomxd",
    "com.apple.audio.coreaudiod",
    "com.apple.PerfPowerServices",
    "com.apple.PerfPowerServicesExtended",
    "com.apple.oahd",
    "com.apple.oahd-root-helper",
    "com.apple.bluetoothd",
    "com.apple.airportd",
    "com.apple.wifid",
    "com.apple.backupd",
    "com.apple.metadata.mds",
    "com.apple.Spotlight",
    "com.apple.SoftwareUpdateNotificationManager",
    "com.apple.InstallerProgress",
    "com.apple.AirPlayXPCHelper",
    "com.apple.security.cryptexd",
    "com.apple.security.xprotectd",
    # All hosted kexts are prelinked in kc-x86_64.bin; running kernelmanagerd
    # publishes IOUserResources and tries to match absent DriverKit dexts
    # (driverkit.serial), leaving IOUserResources permanently busy=1 and
    # stalling WindowServer's IOKitWaitQuiet() for 240s on start/restart.
    "com.apple.kernelmanagerd",
]


def add_tar_bytes(tf: tarfile.TarFile, arcname: str, data: bytes, mode: int, uid: int = 0, gid: int = 0):
    ti = tarfile.TarInfo(name=arcname)
    ti.size = len(data)
    ti.mode = mode
    ti.uid = uid
    ti.gid = gid
    ti.mtime = int(time.time())
    tf.addfile(ti, io.BytesIO(data))


def add_tar_dir(tf: tarfile.TarFile, arcname: str, mode: int, uid: int = 0, gid: int = 0):
    ti = tarfile.TarInfo(name=arcname)
    ti.type = tarfile.DIRTYPE
    ti.mode = mode
    ti.uid = uid
    ti.gid = gid
    ti.mtime = int(time.time())
    tf.addfile(ti)


def run_hfs_vm(work: Path, hfs_img: Path, share_dir: Path, init_body: str, extra_drive: Path | None = None):
    kver = os.uname().release
    kimg = f"/boot/vmlinuz-{kver}"
    busybox = shutil.which("busybox")
    if not busybox:
        raise RuntimeError("busybox not found")
    initdir = work / "initramfs"
    if initdir.exists():
        shutil.rmtree(initdir)
    for d in ("bin", "sbin", "dev", "proc", "sys", "mnt", "share", "lib/modules"):
        (initdir / d).mkdir(parents=True, exist_ok=True)
    shutil.copy2(busybox, initdir / "bin/busybox")
    for cmd in ("sh", "mount", "umount", "insmod", "tar", "find", "mkdir", "cp", "rm", "mv", "ln", "ls", "sync", "poweroff", "cat", "dmesg", "echo", "chmod", "chown"):
        os.symlink("busybox", initdir / "bin" / cmd)

    mods = [
        f"/lib/modules/{kver}/kernel/drivers/block/virtio_blk.ko.xz",
        f"/lib/modules/{kver}/kernel/fs/nls/nls_utf8.ko.xz",
        f"/lib/modules/{kver}/kernel/drivers/cdrom/cdrom.ko.xz",
        f"/lib/modules/{kver}/kernel/fs/hfsplus/hfsplus.ko.xz",
        f"/lib/modules/{kver}/kernel/fs/netfs/netfs.ko.xz",
        f"/lib/modules/{kver}/kernel/net/9p/9pnet.ko.xz",
        f"/lib/modules/{kver}/kernel/net/9p/9pnet_virtio.ko.xz",
        f"/lib/modules/{kver}/kernel/fs/9p/9p.ko.xz",
    ]
    for m in mods:
        out_ko = initdir / "lib/modules" / Path(m).name[:-3]
        out_ko.write_bytes(lzma.decompress(Path(m).read_bytes()))

    init_sh = initdir / "init"
    init_sh.write_text(f"""#!/bin/sh
export PATH=/bin:/sbin
mount -t proc none /proc
mount -t sysfs none /sys
mount -t devtmpfs none /dev 2>/dev/null || true
insmod /lib/modules/virtio_blk.ko
insmod /lib/modules/nls_utf8.ko
insmod /lib/modules/cdrom.ko
insmod /lib/modules/hfsplus.ko
insmod /lib/modules/netfs.ko
insmod /lib/modules/9pnet.ko
insmod /lib/modules/9pnet_virtio.ko
insmod /lib/modules/9p.ko
mount -t 9p -o trans=virtio,version=9p2000.L,rw xchg /share || {{ echo "9P_MOUNT_FAIL"; poweroff -f; }}
mount -t hfsplus -o rw,force /dev/vda /mnt || {{ dmesg | tail -n 30; echo "HFS_MOUNT_FAIL"; poweroff -f; }}
{init_body}
sync
umount /mnt
umount /share
echo "=== HFS_VM_OK ==="
poweroff -f
""")
    init_sh.chmod(0o755)
    initrd = work / "initramfs.cpio.gz"
    subprocess.run(
        f"(cd '{initdir}' && find . | cpio -o -H newc --quiet | gzip -1 > '{initrd}')",
        shell=True,
        check=True,
    )
    cmd = [
        "qemu-system-x86_64",
        "-accel", "kvm",
        "-cpu", "host",
        "-smp", "2",
        "-m", "1024",
        "-kernel", kimg,
        "-initrd", str(initrd),
        "-append", "console=ttyS0 quiet panic=-1",
        "-drive", f"file={hfs_img},if=virtio,format=raw,cache=writeback",
        "-virtfs", f"local,path={share_dir},mount_tag=xchg,security_model=none",
        "-nographic",
        "-no-reboot",
    ]
    if extra_drive is not None:
        cmd += ["-drive", f"file={extra_drive},if=virtio,format=raw,readonly=on"]
    res = subprocess.run(cmd, capture_output=True, text=True)
    if "=== HFS_VM_OK ===" not in res.stdout:
        print(res.stdout[-4000:])
        print(res.stderr[-2000:])
        raise RuntimeError("HFS+ setup VM failed")
    return res.stdout


def build_desktop_overlay(out_tar: Path, share_dir: Path, bundle_dir: Path, user: str, pw: str, uid: int):
    # Read real admin.plist, staff.plist, SystemVersion.plist copied from macos26-root.hfs
    sv = plistlib.loads((share_dir / "SystemVersion.plist").read_bytes())
    ver, build = sv["ProductVersion"], sv["ProductBuildVersion"]
    print(f"  Target macOS: {ver} ({build})")

    salt, iters = os.urandom(32), 45000
    shadow = plistlib.dumps(
        {"SALTED-SHA512-PBKDF2": {
            "entropy": hashlib.pbkdf2_hmac("sha512", pw.encode(), salt, iters, 128),
            "iterations": iters,
            "salt": salt,
        }},
        fmt=plistlib.FMT_BINARY,
    )
    guid = str(uuid.uuid5(uuid.NAMESPACE_DNS, "xnulinux.user." + user)).upper()
    user_plist = plistlib.dumps({
        "name": [user], "uid": [str(uid)], "gid": ["20"],
        "home": ["/Users/" + user], "shell": ["/bin/zsh"], "realname": [user],
        "generateduid": [guid], "passwd": ["********"],
        "authentication_authority": [";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>"],
        "ShadowHashData": [shadow],
    }, fmt=plistlib.FMT_BINARY)

    def patch_group(fname: str, gname: str, gid: int, gguid: str) -> bytes:
        p = share_dir / fname
        g = plistlib.loads(p.read_bytes()) if p.exists() else {"name": [gname], "gid": [str(gid)], "generateduid": [gguid]}
        g["users"] = sorted(set(g.get("users", [])) | {user})
        g["groupmembers"] = sorted(set(g.get("groupmembers", [])) | {guid})
        return plistlib.dumps(g, fmt=plistlib.FMT_BINARY)

    admin_plist = patch_group("admin.plist", "admin", 80, "ABCDEFAB-CDEF-ABCD-EFAB-CDEF00000050")
    staff_plist = patch_group("staff.plist", "staff", 20, "ABCDEFAB-CDEF-ABCD-EFAB-CDEF00000014")

    # /etc/kcpassword (loginwindow auto-login XOR key)
    key = bytes([0x7D, 0x89, 0x52, 0x23, 0xD2, 0xBC, 0xDD, 0xEA, 0xA3, 0xB9, 0x1F])
    raw_pw = pw.encode() + b"\x00"
    raw_pw += b"\x00" * (-len(raw_pw) % 12)
    kcpassword = bytes(c ^ key[i % len(key)] for i, c in enumerate(raw_pw))

    lw_sys_path = share_dir / "com.apple.loginwindow.plist"
    lw_sys = plistlib.loads(lw_sys_path.read_bytes()) if lw_sys_path.exists() else {}
    lw_sys.update({"autoLoginUser": user, "autoLoginUserUID": uid, "GuestEnabled": False})
    lw_sys_bytes = plistlib.dumps(lw_sys, fmt=plistlib.FMT_BINARY)

    seen = {k: True for k in [
        "DidSeeCloudSetup", "DidSeePrivacy", "DidSeeSiriSetup", "DidSeeTouchIDSetup", "DidSeeScreenTime",
        "DidSeeAppearanceSetup", "DidSeeAccessibility", "DidSeeActivationLock", "DidSeeTermsOfAddress",
        "DidSeeIntelligence", "DidSeeApplePaySetup", "DidSeeAvatarSetup", "DidSeeiCloudLoginForStorageServices",
        "DidSeeSyncSetup", "DidSeeSyncSetup2", "DidSeeTrueTonePrivacy", "DidSeeWalletSetup",
        "SkipFirstLoginOptimization",
    ]}
    seen.update({k: ver for k in [
        "LastSeenCloudProductVersion", "LastSeenDiagnosticsProductVersion", "LastSeenSiriProductVersion",
        "LastSeenGlassTintUpsellProductVersion", "LastSeenIntelligenceProductVersion", "LastSeenSyncProductVersion",
        "LastSeeniCloudStorageServicesProductVersion", "LastSeenAgeRangeSelectionProductVersion",
        "LastPreLoginTasksPerformedVersion", "PreviousSystemVersion", "InitialSetupProductVersion",
        "LastLaunchedMiniBuddyForStorageServicesVersion",
    ]})
    seen.update({k: build for k in [
        "LastSeenBuddyBuildVersion", "LastPreLoginTasksPerformedBuild",
        "PreviousBuildVersion", "InitialSetupBuildVersion",
    ]})
    seen.update({
        "MiniBuddyLaunchReason": 0, "MiniBuddyShouldLaunchToResumeSetup": False,
        "LastPrivacyBundleVersion": "2", "selectedFDEEscrowType": "DeclinedFDE",
        "InitialAccountOnMac": False,
    })
    setup_assistant_bytes = plistlib.dumps(seen, fmt=plistlib.FMT_BINARY)
    user_lw_bytes = plistlib.dumps({"MiniBuddyLaunch": False}, fmt=plistlib.FMT_BINARY)
    global_prefs_bytes = plistlib.dumps({"WebKit2GPUProcessForDOMRendering": True}, fmt=plistlib.FMT_BINARY)

    disabled_bytes = plistlib.dumps({label: True for label in DISABLED_DESKTOP_DAEMONS})
    awake_bytes = plistlib.dumps({
        "Label": "xnulinux.awake", "RunAtLoad": True,
        "ProgramArguments": ["/usr/bin/pmset", "-a", "displaysleep", "0", "sleep", "0", "disksleep", "0"],
    })
    desktop_plist_bytes = plistlib.dumps({
        "Label": "xnulinux.desktop",
        "RunAtLoad": True,
        "ProcessType": "Interactive",
        "ThrottleInterval": 2,
        "KeepAlive": {"SuccessfulExit": False},
        "ProgramArguments": ["/Library/Application Support/xnulinux/xnu-desktop"],
        "StandardOutPath": "/var/log/xnulinux-desktop.log",
        "StandardErrorPath": "/var/log/xnulinux-desktop.log",
    })
    nosaver_bytes = plistlib.dumps({
        "Label": "xnulinux.nosaver", "RunAtLoad": True, "LimitLoadToSessionType": "Aqua",
        "ProgramArguments": ["/usr/bin/defaults", "-currentHost", "write", "com.apple.screensaver", "idleTime", "-int", "0"],
    })
    kbd_bytes = plistlib.dumps({"keyboardtype": {"22529-4617-0": 40}})
    sysctl_bytes = b"kern.memorystatus_highwater_enabled=0\n"

    with tarfile.open(out_tar, "w", format=tarfile.GNU_FORMAT) as tf:
        # User & groups
        add_tar_bytes(tf, f"private/var/db/dslocal/nodes/Default/users/{user}.plist", user_plist, 0o600)
        add_tar_bytes(tf, "private/var/db/dslocal/nodes/Default/groups/admin.plist", admin_plist, 0o600)
        add_tar_bytes(tf, "private/var/db/dslocal/nodes/Default/groups/staff.plist", staff_plist, 0o600)
        add_tar_bytes(tf, "private/etc/kcpassword", kcpassword, 0o600)
        add_tar_bytes(tf, "Library/Preferences/com.apple.loginwindow.plist", lw_sys_bytes, 0o644)
        add_tar_bytes(tf, "private/var/db/.AppleSetupDone", b"", 0o644)

        # User home preferences (owned by uid:20)
        add_tar_dir(tf, f"Users/{user}", 0o755, uid, 20)
        add_tar_dir(tf, f"Users/{user}/Library", 0o700, uid, 20)
        add_tar_dir(tf, f"Users/{user}/Library/Preferences", 0o700, uid, 20)
        add_tar_bytes(tf, f"Users/{user}/Library/Preferences/com.apple.SetupAssistant.plist", setup_assistant_bytes, 0o644, uid, 20)
        add_tar_bytes(tf, f"Users/{user}/Library/Preferences/com.apple.loginwindow.plist", user_lw_bytes, 0o600, uid, 20)
        add_tar_bytes(tf, f"Users/{user}/Library/Preferences/.GlobalPreferences.plist", global_prefs_bytes, 0o600, uid, 20)
        add_tar_bytes(tf, f"Users/{user}/.skipbuddy", b"", 0o644, uid, 20)

        # System desktop jobs & launchd disabled list (WindowServer/loginwindow/ScreenSharing enabled)
        add_tar_dir(tf, "Library/LaunchAgents", 0o755)
        add_tar_dir(tf, "Library/GPUBundles", 0o755)
        add_tar_bytes(tf, "Library/LaunchDaemons/xnulinux.awake.plist", awake_bytes, 0o644)
        add_tar_bytes(tf, "Library/LaunchAgents/xnulinux.nosaver.plist", nosaver_bytes, 0o644)
        add_tar_bytes(tf, "Library/Preferences/com.apple.keyboardtype.plist", kbd_bytes, 0o644)
        add_tar_bytes(tf, "private/var/db/com.apple.xpc.launchd/disabled.plist", disabled_bytes, 0o644)
        add_tar_bytes(tf, "private/etc/sysctl.conf", sysctl_bytes, 0o644)

        # Stage XnuCpuMetal.bundle into /Library/GPUBundles/XnuCpuMetal.bundle
        if bundle_dir.is_dir():
            for p in sorted(bundle_dir.rglob("*")):
                rel = p.relative_to(bundle_dir.parent)
                arc = f"Library/GPUBundles/{rel.as_posix()}"
                if p.is_dir():
                    add_tar_dir(tf, arc, 0o755)
                elif p.is_file():
                    mode = 0o755 if os.access(p, os.X_OK) else 0o644
                    add_tar_bytes(tf, arc, p.read_bytes(), mode)
            print(f"  Staged Metal bundle: {bundle_dir} -> /Library/GPUBundles/XnuCpuMetal.bundle")

        # Stage native xnu-desktop shell + prelogin helper + LaunchDaemon if built alongside bundle
        desktop_bin = bundle_dir.parent / "xnu-desktop"
        prelogin_dylib = bundle_dir.parent / "libxnu_prelogin_win.dylib"
        if desktop_bin.is_file():
            add_tar_dir(tf, "Library/Application Support", 0o755)
            add_tar_dir(tf, "Library/Application Support/xnulinux", 0o755)
            add_tar_bytes(tf, "Library/Application Support/xnulinux/xnu-desktop", desktop_bin.read_bytes(), 0o755)
            if prelogin_dylib.is_file():
                add_tar_bytes(tf, "Library/Application Support/xnulinux/libxnu_prelogin_win.dylib",
                              prelogin_dylib.read_bytes(), 0o755)
            add_tar_bytes(tf, "Library/LaunchDaemons/xnulinux.desktop.plist", desktop_plist_bytes, 0o644)
            print(f"  Staged desktop shell: {desktop_bin} -> /Library/Application Support/xnulinux/xnu-desktop")


def main():
    ap = argparse.ArgumentParser(description="Configure macOS 26.x Intel HFS+ rootfs for M6 desktop")
    ap.add_argument("--hfs", default=str(ROOT / "build/macos26-intel/macos26-root.hfs"))
    ap.add_argument("--bundle", default=str(ROOT / "build/macos26-intel/XnuCpuMetal.bundle"))
    ap.add_argument("--user", default="xnu")
    ap.add_argument("--password", default="xnulinux")
    ap.add_argument("--uid", type=int, default=501)
    args = ap.parse_args()

    hfs_img = Path(args.hfs).resolve()
    bundle_dir = Path(args.bundle).resolve()
    if not hfs_img.is_file():
        sys.exit(f"x86-setup-desktop: missing {hfs_img}")
    if not bundle_dir.is_dir():
        sys.exit(f"x86-setup-desktop: missing {bundle_dir} (run scripts/x86-build-metal-bundle.sh first)")

    work = hfs_img.parent / ".desktop-setup-work"
    if work.exists():
        shutil.rmtree(work)
    share = work / "share"
    share.mkdir(parents=True, exist_ok=True)

    print("=== [1/3] Reading group/version plists & seeding User Template in HFS+ ===")
    run_hfs_vm(work, hfs_img, share, f"""
chmod 0700 /mnt/private/var/db/dslocal/nodes/Default
rm -f /mnt/private/var/db/dslocal/nodes/Default/sqlindex*
cp /mnt/System/Library/CoreServices/SystemVersion.plist /share/SystemVersion.plist
cp /mnt/private/var/db/dslocal/nodes/Default/groups/admin.plist /share/admin.plist 2>/dev/null || true
cp /mnt/private/var/db/dslocal/nodes/Default/groups/staff.plist /share/staff.plist 2>/dev/null || true
cp /mnt/Library/Preferences/com.apple.loginwindow.plist /share/com.apple.loginwindow.plist 2>/dev/null || true
mkdir -p /mnt/Users/{args.user}
for sub in Non_localized English.lproj; do
  if [ -d "/mnt/Library/User Template/$sub" ]; then
    cp -a "/mnt/Library/User Template/$sub/." "/mnt/Users/{args.user}/"
  fi
done
chown -R {args.uid}:20 /mnt/Users/{args.user}
chmod 0755 /mnt/Users/{args.user}
rm -rf /mnt/Library/GPUBundles/XnuCpuMetal.bundle
""")

    print("=== [2/3] Building desktop overlay tar (gui-user + XnuCpuMetal.bundle + WindowServer enabled) ===")
    overlay_tar = work / "desktop-overlay.tar"
    build_desktop_overlay(overlay_tar, share, bundle_dir, args.user, args.password, args.uid)

    print("=== [3/3] Extracting desktop overlay into HFS+ rootfs ===")
    run_hfs_vm(work, hfs_img, share, f"""
umask 0
tar -x --numeric-owner --overwrite -f /dev/vdb -C /mnt
ls -la /mnt/Library/GPUBundles/XnuCpuMetal.bundle/Contents/MacOS /mnt/Library/GPUBundles/XnuCpuMetal.bundle/Contents/Frameworks
ls -ld /mnt/private/var/db/dslocal/nodes/Default /mnt/Users/{args.user}
""", extra_drive=overlay_tar)

    fsck = ROOT / "build/tools/root/usr/sbin/fsck.hfsplus"
    if not fsck.is_file():
        fsck = Path(shutil.which("fsck.hfsplus") or "")
    if fsck.is_file():
        print("=== Verifying HFS+ volume integrity ===")
        r = subprocess.run([str(fsck), "-n", str(hfs_img)], capture_output=True, text=True)
        print(r.stdout.strip())
        if r.returncode != 0:
            print(r.stderr.strip())
            sys.exit(r.returncode)

    shutil.rmtree(work)
    print(f"=== Desktop setup complete: user={args.user} (uid={args.uid}), auto-login enabled, XnuCpuMetal.bundle installed ===")


if __name__ == "__main__":
    main()
