# SPDX-License-Identifier: GPL-2.0-only
"""Local account and automatic-login files shared by both system disk builders."""

import hashlib
import os
import plistlib
import uuid


def account_files(read_plist, name, password, uid, version, build):
    """Yield (relative path, bytes, mode) for a hosted user and its preferences."""
    dslocal = "private/var/db/dslocal/nodes/Default"
    home = f"Users/{name}"
    guid = str(uuid.uuid5(uuid.NAMESPACE_DNS, "xnulinux.user." + name)).upper()

    def dumps(value):
        return plistlib.dumps(value, fmt=plistlib.FMT_BINARY)

    salt, iterations = os.urandom(32), 45000
    shadow = dumps({"SALTED-SHA512-PBKDF2": {
        "entropy": hashlib.pbkdf2_hmac("sha512", password.encode(), salt, iterations, 128),
        "iterations": iterations, "salt": salt,
    }})
    yield f"{dslocal}/users/{name}.plist", dumps({
        "name": [name], "uid": [str(uid)], "gid": ["20"], "home": ["/" + home],
        "shell": ["/bin/zsh"], "realname": [name], "generateduid": [guid],
        "passwd": ["********"],
        "authentication_authority": [";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>"],
        "ShadowHashData": [shadow],
    }), 0o600

    for group, gid in (("admin", 80), ("staff", 20)):
        path = f"{dslocal}/groups/{group}.plist"
        record = read_plist(path) or {
            "name": [group], "gid": [str(gid)],
            "generateduid": [f"ABCDEFAB-CDEF-ABCD-EFAB-CDEF{gid:08X}"],
        }
        record["users"] = sorted(set(record.get("users", [])) | {name})
        record["groupmembers"] = sorted(set(record.get("groupmembers", [])) | {guid})
        yield path, dumps(record), 0o600

    # loginwindow expects a NUL-terminated password, padded to a multiple of 12 bytes.
    key = bytes([0x7D, 0x89, 0x52, 0x23, 0xD2, 0xBC, 0xDD, 0xEA, 0xA3, 0xB9, 0x1F])
    raw = password.encode() + b"\0"
    raw += b"\0" * (-len(raw) % 12)
    yield "private/etc/kcpassword", bytes(c ^ key[i % len(key)] for i, c in enumerate(raw)), 0o600

    path = "Library/Preferences/com.apple.loginwindow.plist"
    login = read_plist(path)
    login.update({"autoLoginUser": name, "autoLoginUserUID": uid, "GuestEnabled": False})
    yield path, dumps(login), 0o644
    yield "private/var/db/.AppleSetupDone", b"", 0o644

    # Setup Assistant compares these values with the running system at first login.
    seen = {k: True for k in (
        "DidSeeCloudSetup", "DidSeePrivacy", "DidSeeSiriSetup", "DidSeeTouchIDSetup", "DidSeeScreenTime",
        "DidSeeAppearanceSetup", "DidSeeAccessibility", "DidSeeActivationLock", "DidSeeTermsOfAddress",
        "DidSeeIntelligence", "DidSeeApplePaySetup", "DidSeeAvatarSetup", "DidSeeiCloudLoginForStorageServices",
        "DidSeeSyncSetup", "DidSeeSyncSetup2", "DidSeeTrueTonePrivacy", "DidSeeWalletSetup", "SkipFirstLoginOptimization",
    )}
    seen.update({k: version for k in (
        "LastSeenCloudProductVersion", "LastSeenDiagnosticsProductVersion", "LastSeenSiriProductVersion",
        "LastSeenGlassTintUpsellProductVersion", "LastSeenIntelligenceProductVersion", "LastSeenSyncProductVersion",
        "LastSeeniCloudStorageServicesProductVersion", "LastSeenAgeRangeSelectionProductVersion",
        "LastPreLoginTasksPerformedVersion", "PreviousSystemVersion", "InitialSetupProductVersion",
        "LastLaunchedMiniBuddyForStorageServicesVersion",
    )})
    seen.update({k: build for k in (
        "LastSeenBuddyBuildVersion", "LastPreLoginTasksPerformedBuild", "PreviousBuildVersion", "InitialSetupBuildVersion",
    )})
    seen.update({
        "MiniBuddyLaunchReason": 0, "MiniBuddyShouldLaunchToResumeSetup": False, "LastPrivacyBundleVersion": "2",
        "selectedFDEEscrowType": "DeclinedFDE", "InitialAccountOnMac": False,
    })
    yield f"{home}/Library/Preferences/com.apple.SetupAssistant.plist", dumps(seen), 0o644

    # A first login otherwise starts MiniBuddy and waits on LocalAuthentication.
    path = f"{home}/Library/Preferences/com.apple.loginwindow.plist"
    preferences = read_plist(path)
    preferences["MiniBuddyLaunch"] = False
    yield path, dumps(preferences), 0o600
    yield f"{home}/.skipbuddy", b"", 0o644

    # WebKit's GPU process can create IOSurfaces used by the hosted Metal device.
    path = f"{home}/Library/Preferences/.GlobalPreferences.plist"
    preferences = read_plist(path)
    preferences["WebKit2GPUProcessForDOMRendering"] = True
    yield path, dumps(preferences), 0o600
