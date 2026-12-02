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
import struct
import subprocess
import sys
import tarfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/hosted"))

from gui_user import account_files

DISABLED_DESKTOP_DAEMONS = [
    # Hardware/firmware services absent on hosted x86_64
    "com.apple.watchdogd",
    "com.apple.iomfb_bics_daemon",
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


def build_desktop_overlay(
    out_tar: Path, share_dir: Path, bundle_dir: Path, user: str, pw: str, uid: int,
    enable_spotlight: bool = False, include_prelogin_shell: bool = True,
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

    disabled = read_plist("disabled.plist")
    disabled.update({label: True for label in DISABLED_DESKTOP_DAEMONS})
    audio_driver_dir = bundle_dir.parent / "XnuAudio.driver"
    for label in ("com.apple.audio.coreaudiod", "com.apple.audiomxd"):
        disabled[label] = False if audio_driver_dir.is_dir() else True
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
    ws_prefs = read_plist("com.apple.windowserver.plist")
    ws_prefs["DisplayResolutionEnabled"] = True
    ws_prefs_bytes = plistlib.dumps(ws_prefs, fmt=plistlib.FMT_BINARY)
    hidpi_logical = [
        (960, 540), (1280, 720), (1440, 810), (1600, 900), (1920, 1080),
        (2048, 1152), (2304, 1296), (2560, 1440), (2880, 1620), (3008, 1692),
        (3200, 1800), (1280, 800), (1440, 900), (1680, 1050), (1920, 1200),
    ]
    scale_res = []
    seen_res = set()
    for w, h in hidpi_logical:
        for entry in (
            (w, h, True),
            (w * 2, h * 2, True),
            (w * 2, h * 2, False),
        ):
            if entry in seen_res:
                continue
            seen_res.add(entry)
            ew, eh, is_hi = entry
            scale_res.append(struct.pack(">IIII", ew, eh, 1, 0x00200000) if is_hi else struct.pack(">II", ew, eh))
    hidpi_override_bytes = plistlib.dumps({
        "DisplayVendorID": 0x61d5,
        "DisplayProductID": 0x2600,
        "DisplayProductName": "XnuRetina Display",
        "scale-resolutions": scale_res,
    }, fmt=plistlib.FMT_XML)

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
        add_tar_dir(tf, "Library/LaunchAgents", 0o755)
        add_tar_dir(tf, "Library/GPUBundles", 0o755)
        add_tar_bytes(tf, "Library/LaunchDaemons/xnulinux.awake.plist", awake_bytes, 0o644)
        add_tar_bytes(tf, "Library/LaunchAgents/xnulinux.nosaver.plist", nosaver_bytes, 0o644)
        add_tar_bytes(tf, "Library/Preferences/com.apple.keyboardtype.plist", kbd_bytes, 0o644)
        add_tar_bytes(tf, "Library/Preferences/com.apple.windowserver.plist", ws_prefs_bytes, 0o644)
        add_tar_dir(tf, "Library/Displays", 0o755)
        add_tar_dir(tf, "Library/Displays/Contents", 0o755)
        add_tar_dir(tf, "Library/Displays/Contents/Resources", 0o755)
        add_tar_dir(tf, "Library/Displays/Contents/Resources/Overrides", 0o755)
        add_tar_dir(tf, "Library/Displays/Contents/Resources/Overrides/DisplayVendorID-61d5", 0o755)
        add_tar_bytes(
            tf,
            "Library/Displays/Contents/Resources/Overrides/DisplayVendorID-61d5/DisplayProductID-2600",
            hidpi_override_bytes,
            0o644,
        )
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

        # Stage XnuAudio.driver CoreAudio HAL plugin into /Library/Audio/Plug-Ins/HAL/XnuAudio.driver
        if audio_driver_dir.is_dir():
            add_tar_dir(tf, "Library/Audio", 0o755)
            add_tar_dir(tf, "Library/Audio/Plug-Ins", 0o755)
            add_tar_dir(tf, "Library/Audio/Plug-Ins/HAL", 0o755)
            add_tar_dir(tf, "Library/Audio/Plug-Ins/HAL/XnuAudio.driver", 0o755)
            for p in sorted(audio_driver_dir.rglob("*")):
                rel = p.relative_to(audio_driver_dir.parent)
                arc = f"Library/Audio/Plug-Ins/HAL/{rel.as_posix()}"
                if p.is_dir():
                    add_tar_dir(tf, arc, 0o755)
                elif p.is_file():
                    mode = 0o755 if os.access(p, os.X_OK) else 0o644
                    add_tar_bytes(tf, arc, p.read_bytes(), mode)
            print(f"  Staged CoreAudio plugin: {audio_driver_dir} -> /Library/Audio/Plug-Ins/HAL/XnuAudio.driver")

        # Stage xnu-clip-agent LaunchAgent for bidirectional Linux <-> macOS clipboard
        clip_agent = bundle_dir.parent / "xnu-clip-agent"
        if clip_agent.is_file():
            clip_plist_bytes = plistlib.dumps({
                "Label": "xnulinux.clipboard",
                "LimitLoadToSessionType": "Aqua",
                "RunAtLoad": True,
                "KeepAlive": True,
                "ProgramArguments": ["/Library/Application Support/xnulinux/xnu-clip-agent"],
            })
            add_tar_dir(tf, "Library/Application Support", 0o755)
            add_tar_dir(tf, "Library/Application Support/xnulinux", 0o755)
            add_tar_bytes(tf, "Library/Application Support/xnulinux/xnu-clip-agent", clip_agent.read_bytes(), 0o755)
            add_tar_bytes(tf, "Library/LaunchAgents/xnulinux.clipboard.plist", clip_plist_bytes, 0o644)
            print(f"  Staged clipboard agent: {clip_agent} -> /Library/Application Support/xnulinux/xnu-clip-agent")

        # Stage Linux <-> macOS Finder shared folder auto-mounter (mount_webdav /Volumes/Linux)
        share_helper = ROOT / "tools/hosted/xnu-share-mount.sh"
        if share_helper.is_file():
            share_plist_bytes = plistlib.dumps({
                "Label": "xnulinux.share",
                "RunAtLoad": True,
                "KeepAlive": True,
                "ProgramArguments": ["/bin/sh", "/Library/Application Support/xnulinux/xnu-share-mount.sh"],
            })
            add_tar_dir(tf, "Library/Application Support", 0o755)
            add_tar_dir(tf, "Library/Application Support/xnulinux", 0o755)
            add_tar_bytes(tf, "Library/Application Support/xnulinux/xnu-share-mount.sh", share_helper.read_bytes(), 0o755)
            add_tar_bytes(tf, "Library/LaunchDaemons/xnulinux.share.plist", share_plist_bytes, 0o644)
            print("  Staged shared folder auto-mounter: /Library/LaunchDaemons/xnulinux.share.plist")

        # Stage native xnu-desktop shell + prelogin helper + LaunchDaemons if requested
        desktop_bin = bundle_dir.parent / "xnu-desktop"
        prelogin_dylib = bundle_dir.parent / "libxnu_prelogin_win.dylib"
        if include_prelogin_shell and desktop_bin.is_file():
            add_tar_dir(tf, "Library/Application Support", 0o755)
            add_tar_dir(tf, "Library/Application Support/xnulinux", 0o755)
            add_tar_bytes(tf, "Library/Application Support/xnulinux/xnu-desktop", desktop_bin.read_bytes(), 0o755)
            if prelogin_dylib.is_file():
                add_tar_bytes(tf, "Library/Application Support/xnulinux/libxnu_prelogin_win.dylib",
                              prelogin_dylib.read_bytes(), 0o755)
            add_tar_bytes(tf, "Library/LaunchDaemons/xnulinux.desktop.plist", desktop_plist_bytes, 0o644)
            add_tar_bytes(tf, "Library/LaunchDaemons/xnulinux.pboard.plist", pboard_plist_bytes, 0o644)
            add_tar_bytes(tf, "Library/LaunchDaemons/xnulinux.thumbnails.plist", thumbnails_plist_bytes, 0o644)
            add_tar_bytes(tf, "Library/LaunchDaemons/xnulinux.quicklook.plist", quicklook_plist_bytes, 0o644)
            add_tar_bytes(tf, "Library/LaunchDaemons/xnulinux.windowmanager.plist", windowmanager_plist_bytes, 0o644)
            print(f"  Staged desktop shell: {desktop_bin} -> /Library/Application Support/xnulinux/xnu-desktop")


def main():
    ap = argparse.ArgumentParser(description="Configure macOS 26.x Intel HFS+ rootfs for desktop boot")
    ap.add_argument("--hfs", default=str(ROOT / "build/macos26-intel/macos26-root.hfs"))
    ap.add_argument("--bundle", default=str(ROOT / "build/macos26-intel/XnuCpuMetal.bundle"))
    ap.add_argument("--user", default="xnu")
    ap.add_argument("--password", default="xnulinux")
    ap.add_argument("--uid", type=int, default=501)
    ap.add_argument("--enable-spotlight", action="store_true", help="Enable the guest metadata indexer and Spotlight jobs")
    ap.add_argument("--no-prelogin-shell", action="store_true",
                    help="Configure pure native macOS desktop (omit xnu-desktop and system-domain prelogin LaunchDaemons; for genuine Intel Macs with hardware Apple SMC)")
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
cp /mnt/Library/Preferences/com.apple.windowserver.plist /share/com.apple.windowserver.plist 2>/dev/null || true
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
rm -rf /mnt/Library/GPUBundles/XnuCpuMetal.bundle
""")

    print("=== [2/3] Building desktop overlay tar (gui-user + XnuCpuMetal.bundle + WindowServer enabled) ===")
    overlay_tar = work / "desktop-overlay.tar"
    build_desktop_overlay(
        overlay_tar, share, bundle_dir, args.user, args.password, args.uid,
        args.enable_spotlight, include_prelogin_shell=not args.no_prelogin_shell,
    )

    clean_prelogin_sh = ""
    if args.no_prelogin_shell:
        clean_prelogin_sh = """
rm -f /mnt/Library/LaunchDaemons/xnulinux.desktop.plist \
      /mnt/Library/LaunchDaemons/xnulinux.pboard.plist \
      /mnt/Library/LaunchDaemons/xnulinux.thumbnails.plist \
      /mnt/Library/LaunchDaemons/xnulinux.quicklook.plist \
      /mnt/Library/LaunchDaemons/xnulinux.windowmanager.plist
rm -rf "/mnt/Library/Application Support/xnulinux"
"""

    print("=== [3/3] Extracting desktop overlay into HFS+ rootfs ===")
    run_hfs_vm(work, hfs_img, share, f"""
umask 0
{clean_prelogin_sh}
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
    # Keep build/macos26-intel/macos26-os.tc synchronized with the staged signed Mach-O binaries
    tc_tool = ROOT / "scripts/x86-trustcache.py"
    tc_out = bundle_dir.parent / "macos26-os.tc"
    tc_base = bundle_dir.parent / "macos26-os.apple.tc"
    if tc_tool.is_file() and (tc_base.is_file() or tc_out.is_file()):
        tc_targets = [str(bundle_dir)]
        for extra in ("XnuAudio.driver", "xnu-clip-agent", "xnu-desktop", "libxnu_prelogin_win.dylib"):
            ep = bundle_dir.parent / extra
            if ep.exists():
                tc_targets.append(str(ep))
        subprocess.run(
            [sys.executable, str(tc_tool), "merge", "--base", str(tc_base), "--out", str(tc_out), *tc_targets],
            check=True,
        )
    print(f"=== Desktop setup complete: user={args.user} (uid={args.uid}), auto-login enabled, XnuCpuMetal.bundle installed ===")


if __name__ == "__main__":
    main()
