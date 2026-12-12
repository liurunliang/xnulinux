#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Configure a writable macOS 26.x Intel HFS+ rootfs for desktop boot,
with zero sudo and zero macOS machine required.

Uses a 1-shot QEMU KVM Linux helper (hfsplus.ko + 9p) to:
  1. Fix /private/var/db/dslocal/nodes/Default mode (0700), copy out admin/staff
     group plists and SystemVersion.plist, and seed /Users/<name> from User Template.
  2. Generate local admin user + auto-login + Setup Assistant skip (matching
     tools/hosted/gui-user.py), stage build/macos26-intel/XnuCpuMetal.bundle into
     /System/Library/Extensions/, enable WindowServer/loginwindow/ScreenSharing, and install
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
SCRIPT_DIR = Path(__file__).resolve().parent
BASE_ROOT = ROOT if SCRIPT_DIR.name == "scripts" else SCRIPT_DIR
for _p in (str(SCRIPT_DIR), str(BASE_ROOT / "tools/hosted")):
    if _p not in sys.path:
        sys.path.insert(0, _p)

from gui_user import account_files  # noqa: E402
from x86_host_util import can_loop_mount_hfsplus, find_hfs_tool, stage_kernel_modules  # noqa: E402


def _default_guest_dir() -> Path:
    repo_guest = BASE_ROOT / "build/macos26-intel"
    if (repo_guest / "XnuCpuMetal.bundle").is_dir():
        return repo_guest
    for d in (
        Path("/usr/share/xnulinux/guest/x86_64"),
        Path("/usr/local/share/xnulinux/guest/x86_64"),
    ):
        if (d / "XnuCpuMetal.bundle").is_dir():
            return d
    return repo_guest


def _find_share_helper() -> Path | None:
    for p in (
        BASE_ROOT / "tools/hosted/xnu-share-mount.sh",
        SCRIPT_DIR / "xnu-share-mount.sh",
        Path("/usr/libexec/xnulinux/xnu-share-mount.sh"),
        Path("/usr/libexec/xnulinux/tools/hosted/xnu-share-mount.sh"),
    ):
        if p.is_file():
            return p
    return None


def _find_trustcache_tool() -> Path | None:
    for p in (
        SCRIPT_DIR / "x86-trustcache.py",
        BASE_ROOT / "scripts/x86-trustcache.py",
        Path("/usr/libexec/xnulinux/x86-trustcache.py"),
    ):
        if p.is_file():
            return p
    return None

DISABLED_DESKTOP_DAEMONS = [
    # Hardware/firmware services absent on hosted x86_64
    "com.apple.watchdogd",
    "com.apple.iomfb_bics_daemon",
    "com.apple.PerfPowerServices",
    "com.apple.PerfPowerServicesExtended",
    "com.apple.oahd",
    "com.apple.oahd-root-helper",
    "com.apple.wifid",
    "com.apple.backupd",
    "com.apple.SoftwareUpdateNotificationManager",
    "com.apple.InstallerProgress",
    "com.apple.security.cryptexd",
    "com.apple.security.xprotectd",
    # All hosted kexts are prelinked in kc-x86_64.bin; running kernelmanagerd
    # publishes IOUserResources and tries to match absent DriverKit dexts
    # (driverkit.serial), leaving IOUserResources permanently busy=1 and
    # stalling WindowServer's IOKitWaitQuiet() for 240s on start/restart.
    "com.apple.kernelmanagerd",
    # Host Linux already initializes host Bluetooth controller firmware;
    # xnulinux.bluetool serves the com.apple.BlueTool XPC Mach service instead.
    "com.apple.BlueTool",
]

# Desktop/hardware services disabled in headless x86-mk-rootfs.py images that must be
# re-enabled when converting an image for graphical desktop boot.
ENABLED_DESKTOP_DAEMONS = (
    "com.apple.WindowServer",
    "com.apple.loginwindow",
    "com.apple.CoreDisplay",
    "com.apple.screensharingd",
    "com.apple.screensharing",
    "com.apple.bluetoothd",
    "com.apple.airportd",
    # Provides com.apple.coremedia.routingcontext.xpc, required by
    # AVSampleBufferAudioRenderer (Safari / WebKit MSE video playback).
    "com.apple.AirPlayXPCHelper",
)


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
    if not Path(kimg).is_file():
        raise RuntimeError(f"host kernel {kimg} not readable (run as root for --backend mount, or provide readable kernel)")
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

    staged_mods = stage_kernel_modules(
        ["virtio_blk", "nls_utf8", "cdrom", "hfsplus", "netfs", "9pnet", "9pnet_virtio", "9p"],
        initdir / "lib/modules",
        kver=kver,
    )
    insmod_lines = "\n".join(f"insmod /lib/modules/{m}" for m in staged_mods)

    init_sh = initdir / "init"
    init_sh.write_text(f"""#!/bin/sh
export PATH=/bin:/sbin
mount -t proc none /proc
mount -t sysfs none /sys
mount -t devtmpfs none /dev 2>/dev/null || true
{insmod_lines}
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
    enable_spotlight: bool = False,
    guest_dir: Path | None = None,
):
    guest_dir = guest_dir or bundle_dir.parent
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
    for label in ENABLED_DESKTOP_DAEMONS:
        disabled.pop(label, None)
    disabled.update({label: True for label in DISABLED_DESKTOP_DAEMONS})
    audio_driver_dir = guest_dir / "XnuAudio.driver"
    for label in ("com.apple.audio.coreaudiod", "com.apple.audiomxd"):
        disabled[label] = False if audio_driver_dir.is_dir() else True
    for label in ("com.apple.metadata.mds", "com.apple.Spotlight"):
        disabled[label] = False if enable_spotlight else disabled.get(label, True)
    disabled_bytes = plistlib.dumps(disabled)
    awake_bytes = plistlib.dumps({
        "Label": "xnulinux.awake", "RunAtLoad": True,
        "ProgramArguments": ["/usr/bin/pmset", "-a", "displaysleep", "0", "sleep", "0", "disksleep", "0"],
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

        # Stage XnuCpuMetal.bundle into /System/Library/Extensions/XnuCpuMetal.bundle
        # (matching Apple's own GPU bundles so WebKit GPU/WebContent sandboxes allow
        # file-map-executable; /Library/GPUBundles only has file-read* in WebKit).
        if bundle_dir.is_dir():
            add_tar_dir(tf, "System/Library/Extensions/XnuCpuMetal.bundle", 0o755)
            for p in sorted(bundle_dir.rglob("*")):
                rel = p.relative_to(bundle_dir.parent)
                arc = f"System/Library/Extensions/{rel.as_posix()}"
                if p.is_dir():
                    add_tar_dir(tf, arc, 0o755)
                elif p.is_file():
                    mode = 0o755 if os.access(p, os.X_OK) else 0o644
                    add_tar_bytes(tf, arc, p.read_bytes(), mode)
            print(f"  Staged Metal bundle: {bundle_dir} -> /System/Library/Extensions/XnuCpuMetal.bundle")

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
        clip_agent = guest_dir / "xnu-clip-agent"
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

        # Stage XnuHostBar.app LaunchAgent for Host Control Bridge (/dev/xnuchan1)
        hostbar_app = guest_dir / "XnuHostBar.app"
        if hostbar_app.is_dir():
            hostbar_plist_bytes = plistlib.dumps({
                "Label": "xnulinux.hostbar",
                "LimitLoadToSessionType": "Aqua",
                "RunAtLoad": True,
                "KeepAlive": True,
                "ProgramArguments": [
                    "/Library/Application Support/xnulinux/XnuHostBar.app/Contents/MacOS/XnuHostBar"
                ],
            })
            add_tar_dir(tf, "Library/Application Support", 0o755)
            add_tar_dir(tf, "Library/Application Support/xnulinux", 0o755)
            add_tar_dir(tf, "Library/Application Support/xnulinux/XnuHostBar.app", 0o755)
            for p in sorted(hostbar_app.rglob("*")):
                rel = p.relative_to(hostbar_app).as_posix()
                arc = f"Library/Application Support/xnulinux/XnuHostBar.app/{rel}"
                if p.is_dir():
                    add_tar_dir(tf, arc, 0o755)
                elif p.is_file():
                    mode = 0o755 if os.access(p, os.X_OK) else 0o644
                    add_tar_bytes(tf, arc, p.read_bytes(), mode)
            add_tar_bytes(tf, "Library/LaunchAgents/xnulinux.hostbar.plist", hostbar_plist_bytes, 0o644)
            print(f"  Staged Host Control menu bar app: {hostbar_app} -> /Library/Application Support/xnulinux/XnuHostBar.app")

        # Stage xnu-bluetool LaunchDaemon (com.apple.BlueTool XPC responder for H4 bluetoothd)
        bluetool_bin = guest_dir / "xnu-bluetool"
        if bluetool_bin.is_file():
            bluetool_plist_bytes = plistlib.dumps({
                "Label": "xnulinux.bluetool",
                "RunAtLoad": True,
                "MachServices": {"com.apple.BlueTool": True},
                "POSIXSpawnType": "Adaptive",
                "ProgramArguments": ["/Library/Application Support/xnulinux/xnu-bluetool"],
            })
            add_tar_dir(tf, "Library/Application Support", 0o755)
            add_tar_dir(tf, "Library/Application Support/xnulinux", 0o755)
            add_tar_bytes(tf, "Library/Application Support/xnulinux/xnu-bluetool", bluetool_bin.read_bytes(), 0o755)
            add_tar_bytes(tf, "Library/LaunchDaemons/xnulinux.bluetool.plist", bluetool_plist_bytes, 0o644)
            print(f"  Staged BlueTool XPC responder: {bluetool_bin} -> /Library/LaunchDaemons/xnulinux.bluetool.plist")

        # Stage Linux <-> macOS Finder shared folder auto-mounter (mount_webdav /Volumes/Linux)
        share_helper = _find_share_helper()
        if share_helper is not None:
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


def build_prep_script(mnt: Path, shd: Path, user: str, uid: int, do_chown: bool = True) -> str:
    """Build shell commands to extract plists and seed Users/<user> without POSIX ACL xattrs."""
    chown_line = f'chown -R {uid}:20 "{mnt}/Users/{user}"\n' if do_chown else ""
    return f"""
chmod 0700 "{mnt}/private/var/db/dslocal/nodes/Default"
rm -f "{mnt}/private/var/db/dslocal/nodes/Default/sqlindex"*
cp "{mnt}/System/Library/CoreServices/SystemVersion.plist" "{shd}/SystemVersion.plist"
cp "{mnt}/private/var/db/dslocal/nodes/Default/groups/admin.plist" "{shd}/admin.plist" 2>/dev/null || true
cp "{mnt}/private/var/db/dslocal/nodes/Default/groups/staff.plist" "{shd}/staff.plist" 2>/dev/null || true
cp "{mnt}/Library/Preferences/com.apple.loginwindow.plist" "{shd}/com.apple.loginwindow.plist" 2>/dev/null || true
cp "{mnt}/Library/Preferences/com.apple.windowserver.plist" "{shd}/com.apple.windowserver.plist" 2>/dev/null || true
cp "{mnt}/private/var/db/com.apple.xpc.launchd/disabled.plist" "{shd}/disabled.plist" 2>/dev/null || true
for name in com.apple.loginwindow.plist .GlobalPreferences.plist; do
  cp "{mnt}/Users/{user}/Library/Preferences/$name" "{shd}/user-$name" 2>/dev/null || true
done
if [ ! -d "{mnt}/Users/{user}" ]; then
  mkdir -p "{mnt}/Users/{user}"
  for sub in Non_localized English.lproj; do
    if [ -d "{mnt}/System/Library/User Template/$sub" ]; then
      tar -cf - -C "{mnt}/System/Library/User Template/$sub" . | tar -xf - -C "{mnt}/Users/{user}"
    elif [ -d "{mnt}/Library/User Template/$sub" ]; then
      tar -cf - -C "{mnt}/Library/User Template/$sub" . | tar -xf - -C "{mnt}/Users/{user}"
    fi
  done
fi
{chown_line}chmod 0755 "{mnt}/Users/{user}"
rm -rf "{mnt}/Library/GPUBundles/XnuCpuMetal.bundle" "{mnt}/System/Library/Extensions/XnuCpuMetal.bundle"
"""


def main():
    default_guest = _default_guest_dir()
    ap = argparse.ArgumentParser(description="Configure macOS 26.x Intel HFS+ rootfs for desktop boot")
    ap.add_argument("--hfs", default=str(BASE_ROOT / "build/macos26-intel/macos26-root.hfs"))
    ap.add_argument("--bundle", default=None, help="Path to XnuCpuMetal.bundle (default: <guest-dir>/XnuCpuMetal.bundle)")
    ap.add_argument("--guest-dir", default=str(default_guest), help="Directory holding prebuilt macOS guest plugins")
    ap.add_argument("--tc-base", default=None, help="Base Apple v2 trustcache (default: <tc-out>.apple.tc)")
    ap.add_argument("--tc-out", default=None, help="Output merged v2 trustcache (default: <hfs-dir>/macos26-os.tc)")
    ap.add_argument("--backend", choices=("auto", "mount", "qemu"), default="auto",
                    help="HFS+ modification backend (default: auto = loop-mount as root, else QEMU)")
    ap.add_argument("--user", default="xnu")
    ap.add_argument("--password", default="xnulinux")
    ap.add_argument("--uid", type=int, default=501)
    ap.add_argument("--enable-spotlight", action="store_true", help="Enable the guest metadata indexer and Spotlight jobs")
    args = ap.parse_args()
    if not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_-]*", args.user) or not 1 <= args.uid <= 2**31 - 1:
        ap.error("--user must be a local account name and --uid must be a positive user ID")

    hfs_img = Path(args.hfs).resolve()
    guest_dir = Path(args.guest_dir).resolve()
    bundle_dir = Path(args.bundle).resolve() if args.bundle else (guest_dir / "XnuCpuMetal.bundle")
    if not hfs_img.is_file():
        sys.exit(f"x86-setup-desktop: missing {hfs_img}")
    if not bundle_dir.is_dir():
        sys.exit(f"x86-setup-desktop: missing {bundle_dir} (run scripts/x86-build-metal-bundle.sh or pass --guest-dir)")

    eff_backend = args.backend
    if eff_backend == "auto":
        eff_backend = "mount" if can_loop_mount_hfsplus() else "qemu"

    work = hfs_img.parent / ".desktop-setup-work"
    if work.exists():
        shutil.rmtree(work)
    share = work / "share"
    share.mkdir(parents=True, exist_ok=True)

    cleanup_legacy = lambda mnt: f"""
rm -f "{mnt}/Library/LaunchDaemons/xnulinux.desktop.plist" \\
      "{mnt}/Library/LaunchDaemons/xnulinux.pboard.plist" \\
      "{mnt}/Library/LaunchDaemons/xnulinux.thumbnails.plist" \\
      "{mnt}/Library/LaunchDaemons/xnulinux.quicklook.plist" \\
      "{mnt}/Library/LaunchDaemons/xnulinux.windowmanager.plist" \\
      "{mnt}/Library/Application Support/xnulinux/xnu-desktop" \\
      "{mnt}/Library/Application Support/xnulinux/libxnu_prelogin_win.dylib"
"""

    if eff_backend == "mount":
        mnt = work / "mnt"
        mnt.mkdir(parents=True, exist_ok=True)
        subprocess.run(["mount", "-t", "hfsplus", "-o", "loop,rw,force", str(hfs_img), str(mnt)], check=True)
        try:
            print("=== [1/3] Reading group/version plists & seeding User Template in HFS+ (loop mount) ===")
            subprocess.run(
                ["bash", "-euo", "pipefail", "-c", build_prep_script(mnt, share, args.user, args.uid)],
                check=True,
            )

            print("=== [2/3] Building desktop overlay tar (gui-user + XnuCpuMetal.bundle + WindowServer enabled) ===")
            overlay_tar = work / "desktop-overlay.tar"
            build_desktop_overlay(
                overlay_tar, share, bundle_dir, args.user, args.password, args.uid,
                args.enable_spotlight, guest_dir=guest_dir,
            )

            print("=== [3/3] Extracting desktop overlay into HFS+ rootfs (loop mount) ===")
            subprocess.run(["bash", "-euo", "pipefail", "-c", cleanup_legacy(mnt)], check=True)
            subprocess.run(["tar", "-x", "--numeric-owner", "--overwrite", "-f", str(overlay_tar), "-C", str(mnt)], check=True)
            subprocess.run(["chown", "-R", f"{args.uid}:20", str(mnt / "Users" / args.user)], check=True)
            subprocess.run(["sync"], check=True)
        finally:
            subprocess.run(["umount", str(mnt)], check=True)
    else:
        print("=== [1/3] Reading group/version plists & seeding User Template in HFS+ ===")
        run_hfs_vm(work, hfs_img, share, build_prep_script(Path("/mnt"), Path("/share"), args.user, args.uid))

        print("=== [2/3] Building desktop overlay tar (gui-user + XnuCpuMetal.bundle + WindowServer enabled) ===")
        overlay_tar = work / "desktop-overlay.tar"
        build_desktop_overlay(
            overlay_tar, share, bundle_dir, args.user, args.password, args.uid,
            args.enable_spotlight, guest_dir=guest_dir,
        )

        print("=== [3/3] Extracting desktop overlay into HFS+ rootfs ===")
        run_hfs_vm(work, hfs_img, share, f"""
umask 0
{cleanup_legacy(Path('/mnt'))}
# BusyBox tar preserves numeric uid/gid and replaces existing files by default,
# but does not accept GNU --numeric-owner/--overwrite flags.
tar -xf /dev/vdb -C /mnt || {{ echo "TAR_EXTRACT_FAIL"; poweroff -f; }}
chown -R {args.uid}:20 "/mnt/Users/{args.user}"
ls -la /mnt/System/Library/Extensions/XnuCpuMetal.bundle/Contents/MacOS /mnt/System/Library/Extensions/XnuCpuMetal.bundle/Contents/Frameworks
ls -la "/mnt/Library/Application Support/xnulinux" /mnt/Library/LaunchDaemons/xnulinux.* 2>/dev/null || true
ls -ld /mnt/private/var/db/dslocal/nodes/Default /mnt/Users/{args.user}
""", extra_drive=overlay_tar)

    fsck_bin = find_hfs_tool("fsck.hfsplus", BASE_ROOT)
    if fsck_bin:
        print("=== Verifying HFS+ volume integrity ===")
        r = subprocess.run([fsck_bin, "-n", str(hfs_img)], capture_output=True, text=True)
        print(r.stdout.strip())
        if r.returncode != 0:
            print(r.stderr.strip())
            sys.exit(r.returncode)

    shutil.rmtree(work)
    # Keep macos26-os.tc synchronized with the staged signed Mach-O binaries
    tc_tool = _find_trustcache_tool()
    tc_out = Path(args.tc_out).resolve() if args.tc_out else (hfs_img.parent / "macos26-os.tc")
    tc_base = Path(args.tc_base).resolve() if args.tc_base else tc_out.with_suffix(".apple.tc")
    if tc_tool is not None and (tc_base.is_file() or tc_out.is_file()):
        tc_targets = [str(bundle_dir)]
        for extra in ("XnuAudio.driver", "xnu-clip-agent", "XnuHostBar.app", "xnu-bluetool"):
            ep = guest_dir / extra
            if ep.exists():
                tc_targets.append(str(ep))
        subprocess.run(
            [sys.executable, str(tc_tool), "merge", "--base", str(tc_base), "--out", str(tc_out), *tc_targets],
            check=True,
        )
    print(f"=== Desktop setup complete: user={args.user} (uid={args.uid}), auto-login enabled, XnuCpuMetal.bundle installed ===")


if __name__ == "__main__":
    main()

