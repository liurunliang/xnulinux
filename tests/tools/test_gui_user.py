# SPDX-License-Identifier: GPL-2.0-only

import importlib.util
import plistlib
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
                "disabled.plist": {"com.example.disabled": True, "com.apple.Spotlight": True},
                "com.apple.loginwindow.plist": {"RetriesUntilHint": 4},
                "user-com.apple.loginwindow.plist": {"KeepThisSetting": True},
                "user-.GlobalPreferences.plist": {"AppleLanguages": ["en"]},
            }
            for name, value in records.items():
                (share / name).write_bytes(plistlib.dumps(value))
            overlay = work / "desktop.tar"
            bundle = work / "XnuCpuMetal.bundle"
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
                disabled = read("private/var/db/com.apple.xpc.launchd/disabled.plist")
                self.assertTrue(disabled["com.example.disabled"])
                self.assertFalse(disabled["com.apple.Spotlight"])
                self.assertFalse(disabled["com.apple.metadata.mds"])
