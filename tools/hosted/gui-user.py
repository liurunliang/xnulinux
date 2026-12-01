#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Make the hosted macOS's local user and automatic login, in a mounted system tree (run as root).

    gui-user.py ROOT TEMPLATE [NAME PASSWORD UID]

ROOT is where the user data lives: the whole system disk (HFS+) or a Mac's Data volume (APFS). TEMPLATE is the system's
"System/Library/User Template" (on APFS, from the System volume). Nothing comes from the host: one local administrator
(default xnu / xnulinux, uid 501) with the password as opendirectoryd keeps it (SALTED-SHA512-PBKDF2), member of admin and
staff, a home from the system's own template, automatic login (loginwindow's autoLoginUser plus /etc/kcpassword), and
Setup Assistant marked done for the system and the user.
"""
import os
import plistlib
import subprocess
import sys
from pathlib import Path

from gui_user import account_files

root, template = map(Path, sys.argv[1:3])
name = sys.argv[3] if len(sys.argv) > 3 else "xnu"
password = sys.argv[4] if len(sys.argv) > 4 else "xnulinux"
uid = int(sys.argv[5]) if len(sys.argv) > 5 else 501


def read_plist(relative_path):
    path = root / relative_path
    return plistlib.loads(path.read_bytes()) if path.exists() else {}


version = plistlib.loads((template.parent / "CoreServices/SystemVersion.plist").read_bytes())
home = root / "Users" / name
if not home.is_dir():
    home.mkdir(parents=True)
    for sub in ("Non_localized", "English.lproj"):
        source = template / sub
        if source.is_dir():
            subprocess.run(["cp", "-a", str(source) + "/.", str(home) + "/"], check=False)

for relative_path, data, mode in account_files(
        read_plist, name, password, uid, version["ProductVersion"], version["ProductBuildVersion"]):
    path = root / relative_path
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    if path.name not in (".AppleSetupDone", ".skipbuddy"):
        path.chmod(mode)

subprocess.run(["chown", "-R", f"{uid}:20", home], check=True)
os.chmod(home, 0o755)
print(f"gui-user: {name} ({uid}), admin, automatic login, home from the template")
