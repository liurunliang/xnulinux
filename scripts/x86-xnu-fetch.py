#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Fetch pinned public sources required to build xnu-12377.121.6 (X86_64) on Linux.

Reads pins and SHA-256 checksums from build/dvm/configs/env.lock.json and
build/dvm/compat/xnu-linux/linux/sources.json. Skips anything already present
and verified. Does not execute any build steps (run build scripts sandboxed).
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
DVM = ROOT / "build/dvm"
DVM_URL = "https://github.com/Droid-VM/macOS-DroidVM.git"
DVM_REV = "524d27bf57ae92375aa39e3a81e11727c08973ff"

MACOS15_REPOS = {
    "xnu": (
        "https://github.com/apple-oss-distributions/xnu.git",
        "43a90889846e00bfb5cf1d255cdc0a701a1e05a4",  # xnu-11417.140.69
        "out/x11417/xnu-m",
    ),
    "refer-libdispatch": (
        "https://github.com/apple-oss-distributions/libdispatch.git",
        "934ff27e48ab7a6ee799442c5f19ebbb990567e8",  # libdispatch-1521.140.2
        "out/x11417/refer-libdispatch",
    ),
    "refer-libplatform": (
        "https://github.com/apple-oss-distributions/libplatform.git",
        "8b02fc711d41a40477bfe857dd39755f250d1d7e",  # libplatform-349.140.6
        "out/x11417/refer-libplatform",
    ),
    "refer-AvailabilityVersions": (
        "https://github.com/apple-oss-distributions/AvailabilityVersions.git",
        "80d3cf03b6e9a9eebe90be15bea964dfa10c476e",  # AvailabilityVersions-151
        "out/x11417/refer-AvailabilityVersions",
    ),
}

PARSER_URL = (
    "https://files.pythonhosted.org/packages/b5/29/"
    "c8212e5b3f7e0f164b425e19f0b58780751d744773805dc35c5b16487a30/"
    "openstep_parser-2.0.3-py3-none-any.whl"
)
PARSER_SHA256 = "f219954501e92ced2d3589781201786a930e9a8738128f193b4a425bbee517be"


def sha256(path: Path) -> str:
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def run(*args):
    print("+", " ".join(str(a) for a in args), flush=True)
    subprocess.run([str(a) for a in args], check=True)


def download(url: str, target: Path, expected_sha256: str):
    if target.exists() and sha256(target) == expected_sha256:
        print(f"cached: {target.relative_to(ROOT)}", flush=True)
        return target
    target.parent.mkdir(parents=True, exist_ok=True)
    part = target.with_name(target.name + ".download")
    print(f"downloading {url} -> {target.relative_to(ROOT)}", flush=True)
    req = urllib.request.Request(url, headers={"User-Agent": "xnulinux-x86-fetch/1.0"})
    with urllib.request.urlopen(req, timeout=300) as resp, part.open("wb") as out:
        shutil.copyfileobj(resp, out, 1 << 20)
    got = sha256(part)
    if got != expected_sha256:
        part.unlink(missing_ok=True)
        raise SystemExit(f"{url}: sha256 mismatch (got {got}, want {expected_sha256})")
    part.replace(target)
    return target


def git_fetch_pinned(url: str, commit: str, path: Path):
    if (path / ".git").exists():
        head = subprocess.check_output(["git", "-C", str(path), "rev-parse", "HEAD"], text=True).strip()
        if head == commit:
            print(f"cached git: {path.relative_to(ROOT)} ({commit[:12]})", flush=True)
            return
    path.mkdir(parents=True, exist_ok=True)
    if not (path / ".git").exists():
        run("git", "-C", path, "init", "-q")
        run("git", "-C", path, "remote", "add", "origin", url)
    run("git", "-C", path, "fetch", "-q", "--depth", "1", "origin", commit)
    run("git", "-C", path, "checkout", "-q", "--detach", "FETCH_HEAD")


def main():
    ap = argparse.ArgumentParser(description="Fetch pinned public XNU/toolchain sources for x86_64.")
    ap.add_argument(
        "--macos",
        choices=("26", "15"),
        default=os.environ.get("MACOS_VERSION", "26"),
        help="Target macOS major version (26 = xnu-12377.121.6, 15 = xnu-11417.140.69; default: 26)",
    )
    args = ap.parse_args()

    # 0. Pinned DroidVM manifest & XNU-Linux shim metadata
    git_fetch_pinned(DVM_URL, DVM_REV, DVM)
    lock = json.loads((DVM / "configs/env.lock.json").read_text())
    tc_lock = json.loads((DVM / "compat/xnu-linux/linux/sources.json").read_text())

    # 1. Linux Mach-O toolchain sources (mig + cctools-port + openstep_parser wheel)
    tc_src = DVM / "toolchains/linux-sources"
    for name in ("bootstrap_cmds-linux", "cctools-port-linux"):
        e = tc_lock[name]
        git_fetch_pinned(e["url"], e["commit"], tc_src / name)
    download(PARSER_URL, DVM / "toolchains/linux/openstep_parser-2.0.3-py3-none-any.whl", PARSER_SHA256)

    # 2. MacOSX 26.1 SDK (also provides headers/availability for -mmacosx-version-min=15.0)
    sdk_e = lock["downloads"]["macosx-sdk"]
    download(sdk_e["url"], DVM / sdk_e["to"], sdk_e["sha256"])

    # 3. XNU + Apple OSS header/library dependencies
    # Note: macOS 15 also uses xnu-12377's EXTERNAL_HEADERS/libDER for the shared KDK CoreEntitlements V2 headers.
    for name in ("xnu", "refer-libdispatch", "refer-libplatform", "refer-AvailabilityVersions"):
        e = lock["git"][name]
        git_fetch_pinned(e["url"], e["commit"], DVM / e["path"])

    if args.macos == "15":
        for name, (url, commit, rel_path) in MACOS15_REPOS.items():
            git_fetch_pinned(url, commit, DVM / rel_path)

    # 4. KDK headers script + DMG (CoreEntitlements / TrustCache / CodeSignature headers)
    for key in ("kdk-headers.py", "kdk"):
        e = lock["downloads"][key]
        download(e["url"], DVM / e["to"], e["sha256"])

    tag = "XNU-11417 (macOS 15)" if args.macos == "15" else "XNU-12377 (macOS 26)"
    print(f"All x86_64 {tag} build inputs fetched and verified.", flush=True)


if __name__ == "__main__":
    main()
