#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Fetch pinned public sources required to build xnu-12377.121.6 (X86_64) on Linux.

Reads pins and SHA-256 checksums from build/dvm/configs/env.lock.json and
build/dvm/compat/xnu-linux/linux/sources.json. Skips anything already present
and verified. Does not execute any build steps (run build scripts sandboxed).
"""
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
DVM = ROOT / "build/dvm"
LOCK = json.loads((DVM / "configs/env.lock.json").read_text())
TC_LOCK = json.loads((DVM / "compat/xnu-linux/linux/sources.json").read_text())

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
    # 1. Linux Mach-O toolchain sources (mig + cctools-port + openstep_parser wheel)
    tc_src = DVM / "toolchains/linux-sources"
    for name in ("bootstrap_cmds-linux", "cctools-port-linux"):
        e = TC_LOCK[name]
        git_fetch_pinned(e["url"], e["commit"], tc_src / name)
    download(PARSER_URL, DVM / "toolchains/linux/openstep_parser-2.0.3-py3-none-any.whl", PARSER_SHA256)

    # 2. MacOSX 26.1 SDK
    sdk_e = LOCK["downloads"]["macosx-sdk"]
    download(sdk_e["url"], DVM / sdk_e["to"], sdk_e["sha256"])

    # 3. XNU 12377.121.6 + Apple OSS header/library dependencies
    for name in ("xnu", "refer-libdispatch", "refer-libplatform", "refer-AvailabilityVersions"):
        e = LOCK["git"][name]
        git_fetch_pinned(e["url"], e["commit"], DVM / e["path"])

    # 4. KDK 26.5.2 headers script + DMG (CoreEntitlements / TrustCache / CodeSignature headers)
    for key in ("kdk-headers.py", "kdk"):
        e = LOCK["downloads"][key]
        download(e["url"], DVM / e["to"], e["sha256"])

    print("All x86_64 XNU-12377 build inputs fetched and verified.", flush=True)


if __name__ == "__main__":
    main()
