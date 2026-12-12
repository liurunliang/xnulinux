# SPDX-License-Identifier: GPL-2.0-only

import importlib.util
import plistlib
import subprocess
import tarfile
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("x86_setup_desktop", ROOT / "scripts/x86-setup-desktop.py")
desktop = importlib.util.module_from_spec(spec)
spec.loader.exec_module(desktop)


class DesktopOverlayTest(unittest.TestCase):
    def test_reconfiguration_preserves_preferences_and_configures_the_selected_user(self):
        with tempfile.TemporaryDirectory() as directory:
            work = Path(directory)
            share = work / "share"
            share.mkdir()
            records = {
                "SystemVersion.plist": {"ProductVersion": "26.7.3", "ProductBuildVersion": "25G342"},
                "admin.plist": {"users": ["root"], "groupmembers": ["ROOT-GUID"]},
                "disabled.plist": {
                    "com.example.disabled": True,
                    "com.apple.Spotlight": True,
                    "com.apple.WindowServer": True,
                    "com.apple.loginwindow": True,
                    "com.apple.CoreDisplay": True,
                    "com.apple.screensharingd": True,
                    "com.apple.bluetoothd": True,
                    "com.apple.airportd": True,
                    "com.apple.AirPlayXPCHelper": True,
                },
                "com.apple.loginwindow.plist": {"RetriesUntilHint": 4},
                "user-com.apple.loginwindow.plist": {"KeepThisSetting": True},
                "user-.GlobalPreferences.plist": {"AppleLanguages": ["en"]},
            }
            for name, value in records.items():
                (share / name).write_bytes(plistlib.dumps(value))
            overlay = work / "desktop.tar"
            bundle = work / "XnuCpuMetal.bundle"
            (bundle / "Contents/MacOS").mkdir(parents=True)
            (bundle / "Contents/MacOS/XnuCpuMetal").write_bytes(b"metal")
            desktop.build_desktop_overlay(overlay, share, bundle, "guest", "local-password", 502, True)

            with tarfile.open(overlay) as archive:
                names = set(archive.getnames())
                def read(path):
                    with archive.extractfile(path) as stream:
                        return plistlib.load(stream)

                prefs = "Users/guest/Library/Preferences"
                global_prefs = f"{prefs}/.GlobalPreferences.plist"
                self.assertEqual(archive.getmember(global_prefs).uid, 502)
                self.assertEqual(read(global_prefs), {
                    "AppleLanguages": ["en"], "WebKit2GPUProcessForDOMRendering": True,
                })
                self.assertEqual(read(f"{prefs}/com.apple.loginwindow.plist"), {
                    "KeepThisSetting": True, "MiniBuddyLaunch": False,
                })
                setup = read(f"{prefs}/com.apple.SetupAssistant.plist")
                self.assertEqual(setup["InitialSetupBuildVersion"], "25G342")
                self.assertEqual(setup["LastSeenIntelligenceProductVersion"], "26.7.3")
                self.assertEqual(setup["LastSeenSyncProductVersion"], "26.7.3")
                admin = read("private/var/db/dslocal/nodes/Default/groups/admin.plist")
                self.assertEqual(admin["users"], ["guest", "root"])
                self.assertIn("ROOT-GUID", admin["groupmembers"])
                staff = read("private/var/db/dslocal/nodes/Default/groups/staff.plist")
                self.assertEqual(staff["generateduid"], ["ABCDEFAB-CDEF-ABCD-EFAB-CDEF00000014"])
                login = read("Library/Preferences/com.apple.loginwindow.plist")
                self.assertEqual((login["autoLoginUser"], login["RetriesUntilHint"]), ("guest", 4))
                for obsolete in (
                    "Library/LaunchDaemons/xnulinux.desktop.plist",
                    "Library/LaunchDaemons/xnulinux.pboard.plist",
                    "Library/LaunchDaemons/xnulinux.thumbnails.plist",
                    "Library/LaunchDaemons/xnulinux.quicklook.plist",
                    "Library/LaunchDaemons/xnulinux.windowmanager.plist",
                    "Library/Application Support/xnulinux/xnu-desktop",
                    "Library/Application Support/xnulinux/libxnu_prelogin_win.dylib",
                ):
                    self.assertNotIn(obsolete, names)
                self.assertIn("System/Library/Extensions/XnuCpuMetal.bundle/Contents/MacOS/XnuCpuMetal", names)
                self.assertNotIn("Library/GPUBundles/XnuCpuMetal.bundle/Contents/MacOS/XnuCpuMetal", names)
                disabled = read("private/var/db/com.apple.xpc.launchd/disabled.plist")
                self.assertTrue(disabled["com.example.disabled"])
                self.assertFalse(disabled["com.apple.Spotlight"])
                self.assertFalse(disabled["com.apple.metadata.mds"])
                for label in (
                    "com.apple.WindowServer",
                    "com.apple.loginwindow",
                    "com.apple.CoreDisplay",
                    "com.apple.screensharingd",
                    "com.apple.bluetoothd",
                    "com.apple.airportd",
                    "com.apple.AirPlayXPCHelper",
                ):
                    self.assertNotIn(label, disabled)

    def test_build_prep_script_seeds_user_template_without_cp_acl(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            mnt = root / "mnt"
            shd = root / "share"
            shd.mkdir()
            (mnt / "private/var/db/dslocal/nodes/Default").mkdir(parents=True)
            (mnt / "System/Library/CoreServices").mkdir(parents=True)
            (mnt / "System/Library/CoreServices/SystemVersion.plist").write_bytes(b"sv")
            (mnt / "System/Library/User Template/Non_localized/Library/Preferences").mkdir(parents=True)
            (mnt / "System/Library/User Template/Non_localized/Library").chmod(0o700)
            (mnt / "System/Library/User Template/Non_localized/Library/Preferences/a.plist").write_bytes(b"a")
            (mnt / "System/Library/User Template/English.lproj/Desktop").mkdir(parents=True)
            (mnt / "System/Library/User Template/English.lproj/Desktop/.localized").write_bytes(b"")

            script = desktop.build_prep_script(mnt, shd, "xnu", 501, do_chown=False)
            self.assertNotIn("cp -a", script)
            subprocess.run(["bash", "-euo", "pipefail", "-c", script], check=True)

            self.assertEqual((shd / "SystemVersion.plist").read_bytes(), b"sv")
            self.assertEqual((mnt / "Users/xnu/Library/Preferences/a.plist").read_bytes(), b"a")
            self.assertTrue((mnt / "Users/xnu/Desktop/.localized").is_file())
            self.assertEqual((mnt / "Users/xnu/Library").stat().st_mode & 0o777, 0o700)
            self.assertEqual((mnt / "Users/xnu").stat().st_mode & 0o777, 0o755)
