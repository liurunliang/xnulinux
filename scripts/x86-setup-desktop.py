#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Configure a writable macOS 26.x Intel HFS+ rootfs for desktop boot,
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
import io
import lzma
import os
import plistlib
import re
import shutil
import subprocess
import sys
import tarfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/hosted"))

from gui_user import account_files

ENABLED_DESKTOP_DAEMONS = [
    # Re-enable GUI services disabled by scripts/x86-mk-rootfs.py for headless boots
    "com.apple.WindowServer",
    "com.apple.loginwindow",
    "com.apple.CoreDisplay",
    "com.apple.screensharingd",
]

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
    kver = os.environ.get("KVER") or os.uname().release
    kimg = os.environ.get("KERNEL")
    if not kimg:
        for cand in (f"/boot/vmlinuz-{kver}", f"/usr/lib/modules/{kver}/vmlinuz", f"/lib/modules/{kver}/vmlinuz"):
            if os.access(cand, os.R_OK):
                kimg = cand
                break
        else:
            kimg = f"/boot/vmlinuz-{kver}"
    busybox = os.environ.get("BUSYBOX") or shutil.which("busybox")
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

    mod_base = Path(f"/lib/modules/{kver}")
    builtin_path = mod_base / "modules.builtin"
    builtins = set(builtin_path.read_text().splitlines()) if builtin_path.exists() else set()
    mods = [
        "kernel/drivers/block/virtio_blk.ko",
        "kernel/fs/nls/nls_utf8.ko",
        "kernel/drivers/cdrom/cdrom.ko",
        "kernel/fs/hfsplus/hfsplus.ko",
        "kernel/fs/netfs/netfs.ko",
        "kernel/net/9p/9pnet.ko",
        "kernel/net/9p/9pnet_virtio.ko",
        "kernel/fs/9p/9p.ko",
    ]
    insmod_lines = []
    for rel in mods:
        if rel in builtins:
            continue
        p = mod_base / rel
        out_ko = initdir / "lib/modules" / Path(rel).name
        if p.exists():
            shutil.copy2(p, out_ko)
        elif p.with_suffix(".ko.zst").exists():
            out_ko.write_bytes(subprocess.check_output(["zstd", "-dc", str(p.with_suffix(".ko.zst"))]))
        elif p.with_suffix(".ko.xz").exists():
            out_ko.write_bytes(lzma.decompress(p.with_suffix(".ko.xz").read_bytes()))
        elif p.with_suffix(".ko.gz").exists():
            import gzip
            out_ko.write_bytes(gzip.decompress(p.with_suffix(".ko.gz").read_bytes()))
        else:
            raise FileNotFoundError(f"missing kernel module {p}(.zst|.xz|.gz)")
        insmod_lines.append(f"insmod /lib/modules/{out_ko.name}")

    insmod_block = "\n".join(insmod_lines)
    init_sh = initdir / "init"
    init_sh.write_text(f"""#!/bin/sh
export PATH=/bin:/sbin
mount -t proc none /proc
mount -t sysfs none /sys
mount -t devtmpfs none /dev 2>/dev/null || true
{insmod_block}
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


def build_desktop_overlay(
    out_tar: Path, share_dir: Path, bundle_dir: Path, user: str, pw: str, uid: int, enable_spotlight: bool = False,
):
    # Read the existing preferences and the installed macOS version from the image.
    sv = plistlib.loads((share_dir / "SystemVersion.plist").read_bytes())
    ver, build = sv["ProductVersion"], sv["ProductBuildVersion"]
    print(f"  Target macOS: {ver} ({build})")

    home = f"Users/{user}"
    user_preferences = f"{home}/Library/Preferences"

    def read_plist(relative_path):
        name = Path(relative_path).name
        if relative_path.startswith(user_preferences + "/"):
            name = "user-" + name
        path = share_dir / name
        return plistlib.loads(path.read_bytes()) if path.exists() else {}

    audio_driver = bundle_dir.parent / "XnuAudio.driver"
    disabled = read_plist("disabled.plist")
    for label in ENABLED_DESKTOP_DAEMONS:
        disabled.pop(label, None)
    disabled.update({label: True for label in DISABLED_DESKTOP_DAEMONS})
    if audio_driver.is_dir():
        disabled.pop("com.apple.audio.coreaudiod", None)
    for label in ("com.apple.metadata.mds", "com.apple.Spotlight"):
        disabled[label] = False if enable_spotlight else disabled.get(label, True)
    disabled_bytes = plistlib.dumps(disabled)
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
        "ProgramArguments": ["/Library/Application Support/xnulinux/xnu-desktop", "--user", user],
        "StandardOutPath": "/var/log/xnulinux-desktop.log",
        "StandardErrorPath": "/var/log/xnulinux-desktop.log",
    })
    # On-demand real macOS desktop MachServices needed by Finder, Terminal,
    # TextEdit, Preview, etc. when loginwindow does not bootstrap gui/501:
    #   - pboard: system clipboard (pbcopy/pbpaste/NSPasteboard Cmd+C/Cmd+V)
    #   - ThumbnailsAgent + quicklookd: real colorful Finder app/file icons & Quick Look
    #   - WindowManager: macOS window management MachServices
    pboard_plist_bytes = plistlib.dumps({
        "Label": "xnulinux.pboard",
        "POSIXSpawnType": "Interactive",
        "ProgramArguments": ["/usr/libexec/pboard"],
        "MachServices": {
            "com.apple.pasteboard.1": True,
            "com.apple.coreservices.uauseractivitypasteboardclient.xpc": True,
        },
    })
    thumbnails_plist_bytes = plistlib.dumps({
        "Label": "xnulinux.thumbnails",
        "POSIXSpawnType": "Adaptive",
        "Program": "/System/Library/Frameworks/QuickLookThumbnailing.framework/Support/com.apple.quicklook.ThumbnailsAgent",
        "MachServices": {
            "com.apple.quicklook.ThumbnailsAgent": True,
            "com.apple.quicklook.ThumbnailsAgent.CacheDelete": True,
        },
    })
    quicklook_plist_bytes = plistlib.dumps({
        "Label": "xnulinux.quicklook",
        "POSIXSpawnType": "Adaptive",
        "ProgramArguments": [
            "/System/Library/Frameworks/QuickLook.framework/Resources/quicklookd.app/Contents/MacOS/quicklookd",
        ],
        "MachServices": {
            "com.apple.quicklook": True,
            "com.apple.quicklookd.xpc": True,
        },
        "WorkingDirectory": "/tmp",
    })
    windowmanager_plist_bytes = plistlib.dumps({
        "Label": "xnulinux.windowmanager",
        "POSIXSpawnType": "App",
        "Program": "/System/Library/CoreServices/WindowManager.app/Contents/MacOS/WindowManager",
        "EnvironmentVariables": {
            "HOME": f"/Users/{user}",
            "USER": user,
            "LOGNAME": user,
        },
        "MachServices": {
            "com.apple.windowmanager.dragserver": True,
            "com.apple.windowmanager.external": True,
            "com.apple.windowmanager.server": True,
        },
        "ThrottleInterval": 2,
    })
    nosaver_bytes = plistlib.dumps({
        "Label": "xnulinux.nosaver", "RunAtLoad": True, "LimitLoadToSessionType": "Aqua",
        "ProgramArguments": ["/usr/bin/defaults", "-currentHost", "write", "com.apple.screensaver", "idleTime", "-int", "0"],
    })
    kbd_bytes = plistlib.dumps({"keyboardtype": {"22529-4617-0": 40}})
    sysctl_bytes = b"kern.memorystatus_highwater_enabled=0\n"

    with tarfile.open(out_tar, "w", format=tarfile.GNU_FORMAT) as tf:
        add_tar_dir(tf, home, 0o755, uid, 20)
        add_tar_dir(tf, f"{home}/Library", 0o700, uid, 20)
        add_tar_dir(tf, user_preferences, 0o700, uid, 20)
        for path, data, mode in account_files(read_plist, user, pw, uid, ver, build):
            if path.startswith(home + "/"):
                add_tar_bytes(tf, path, data, mode, uid, 20)
            else:
                add_tar_bytes(tf, path, data, mode)

        # System desktop jobs & launchd disabled list (WindowServer/loginwindow/ScreenSharing enabled)
        # On single-volume HFS+ (where mount-phase-2 is skipped), launchd loads
        # /System/Library/LaunchDaemons directly at early boot without waiting on
        # backgroundtaskmanagementd to approve /Library/LaunchDaemons.
        add_tar_dir(tf, "Library/LaunchAgents", 0o755)
        add_tar_dir(tf, "Library/GPUBundles", 0o755)
        add_tar_bytes(tf, "System/Library/LaunchDaemons/xnulinux.awake.plist", awake_bytes, 0o644)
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

        # Stage XnuAudio.driver HAL plugin into /Library/Audio/Plug-Ins/HAL/XnuAudio.driver
        if audio_driver.is_dir():
            for d in ("Library/Audio", "Library/Audio/Plug-Ins", "Library/Audio/Plug-Ins/HAL"):
                add_tar_dir(tf, d, 0o755)
            for p in sorted(audio_driver.rglob("*")):
                rel = p.relative_to(audio_driver.parent)
                arc = f"Library/Audio/Plug-Ins/HAL/{rel.as_posix()}"
                if p.is_dir():
                    add_tar_dir(tf, arc, 0o755)
                elif p.is_file():
                    mode = 0o755 if os.access(p, os.X_OK) else 0o644
                    add_tar_bytes(tf, arc, p.read_bytes(), mode)
            add_tar_bytes(tf, "private/etc/xnu-audio.conf", b"192.168.77.1:4713\n", 0o644)
            print(f"  Staged audio driver: {audio_driver} -> /Library/Audio/Plug-Ins/HAL/XnuAudio.driver (coreaudiod enabled)")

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
            add_tar_bytes(tf, "System/Library/LaunchDaemons/xnulinux.desktop.plist", desktop_plist_bytes, 0o644)
            add_tar_bytes(tf, "System/Library/LaunchDaemons/xnulinux.pboard.plist", pboard_plist_bytes, 0o644)
            add_tar_bytes(tf, "System/Library/LaunchDaemons/xnulinux.thumbnails.plist", thumbnails_plist_bytes, 0o644)
            add_tar_bytes(tf, "System/Library/LaunchDaemons/xnulinux.quicklook.plist", quicklook_plist_bytes, 0o644)
            add_tar_bytes(tf, "System/Library/LaunchDaemons/xnulinux.windowmanager.plist", windowmanager_plist_bytes, 0o644)
            print(f"  Staged desktop shell: {desktop_bin} -> /Library/Application Support/xnulinux/xnu-desktop")


def main():
    ap = argparse.ArgumentParser(description="Configure macOS 26.x Intel HFS+ rootfs for desktop boot")
    ap.add_argument("--hfs", default=str(ROOT / "build/macos26-intel/macos26-root.hfs"))
    ap.add_argument("--bundle", default=str(ROOT / "build/macos26-intel/XnuCpuMetal.bundle"))
    ap.add_argument("--user", default="xnu")
    ap.add_argument("--password", default="xnulinux")
    ap.add_argument("--uid", type=int, default=501)
    ap.add_argument("--enable-spotlight", action="store_true", help="Enable the guest metadata indexer and Spotlight jobs")
    args = ap.parse_args()
    if not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_-]*", args.user) or not 1 <= args.uid <= 2**31 - 1:
        ap.error("--user must be a local account name and --uid must be a positive user ID")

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
cp /mnt/private/var/db/com.apple.xpc.launchd/disabled.plist /share/disabled.plist 2>/dev/null || true
for name in com.apple.loginwindow.plist .GlobalPreferences.plist; do
  cp "/mnt/Users/{args.user}/Library/Preferences/$name" "/share/user-$name" 2>/dev/null || true
done
if [ ! -d /mnt/Users/{args.user} ]; then
  mkdir -p /mnt/Users/{args.user}
  for sub in Non_localized English.lproj; do
    if [ -d "/mnt/System/Library/User Template/$sub" ]; then
      cp -a "/mnt/System/Library/User Template/$sub/." "/mnt/Users/{args.user}/"
    elif [ -d "/mnt/Library/User Template/$sub" ]; then
      cp -a "/mnt/Library/User Template/$sub/." "/mnt/Users/{args.user}/"
    fi
  done
fi
chown -R {args.uid}:20 /mnt/Users/{args.user}
chmod 0755 /mnt/Users/{args.user}
rm -rf /mnt/Library/GPUBundles/XnuCpuMetal.bundle /mnt/Library/Audio/Plug-Ins/HAL/XnuAudio.driver
rm -f /mnt/Library/LaunchDaemons/xnulinux.awake.plist /mnt/Library/LaunchDaemons/xnulinux.desktop.plist /mnt/Library/LaunchDaemons/xnulinux.pboard.plist /mnt/Library/LaunchDaemons/xnulinux.thumbnails.plist /mnt/Library/LaunchDaemons/xnulinux.quicklook.plist /mnt/Library/LaunchDaemons/xnulinux.windowmanager.plist
""")

    print("=== [2/3] Building desktop overlay tar (gui-user + XnuCpuMetal.bundle + WindowServer enabled) ===")
    overlay_tar = work / "desktop-overlay.tar"
    build_desktop_overlay(overlay_tar, share, bundle_dir, args.user, args.password, args.uid, args.enable_spotlight)

    print("=== [3/3] Extracting desktop overlay into HFS+ rootfs ===")
    run_hfs_vm(work, hfs_img, share, f"""
umask 0
# BusyBox tar preserves numeric uid/gid and replaces existing files by default,
# but does not accept GNU --numeric-owner/--overwrite flags.
tar -xf /dev/vdb -C /mnt || {{ echo "TAR_EXTRACT_FAIL"; poweroff -f; }}
chown -R {args.uid}:20 "/mnt/Users/{args.user}"
ls -la /mnt/Library/GPUBundles/XnuCpuMetal.bundle/Contents/MacOS /mnt/Library/GPUBundles/XnuCpuMetal.bundle/Contents/Frameworks
ls -la "/mnt/Library/Application Support/xnulinux" /mnt/Library/LaunchDaemons/xnulinux.* 2>/dev/null || true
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
