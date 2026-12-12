#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Compile native x86_64 IOKit kext object(s) against the locally built xnu-12377 X86_64 tree.

Usage:
    scripts/x86-build-kexts.py [NAME ...]

Without arguments, compiles XnuDisk, XnuEthernet, XnuInput, XnuFramebuffer, XnuDrm, and XnuCpuMetal into:
    build/macos26-intel/native-kexts/<NAME>/<stem>.o
    build/macos26-intel/native-kexts/<NAME>/objects.json

Compiler flags are inherited from build/xnu-x86_64/obj/DEVELOPMENT_X86_64/
iokit/DEVELOPMENT/IOPlatformExpert.cpo.json so ABI, kalloc_type, and C++ runtime
details match the hosted x86_64 kernel exactly, with MacOSX26.1.sdk Kernel.framework
headers appended via -idirafter for IOKit family headers (IOKit/network, IOKit/storage,
IOKit/hid, IOKit/graphics).
"""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
OBJ_TREE = ROOT / "build/xnu-x86_64/obj/DEVELOPMENT_X86_64"
SDK = ROOT / "build/dvm/toolchains/sdks/MacOSX26.1.sdk"
OUT_ROOT = ROOT / "build/macos26-intel/native-kexts"

DEFAULT_KEXTS = {
    "XnuBus": [ROOT / "kexts/XnuBus/XnuBus.cpp"],
    "XnuDisk": [ROOT / "kexts/XnuDisk/XnuDisk.cpp"],
    "XnuEthernet": [ROOT / "kexts/XnuEthernet/XnuEthernet.cpp"],
    "XnuInput": [ROOT / "kexts/XnuInput/XnuInput.cpp"],
    "XnuFramebuffer": [ROOT / "kexts/XnuFramebuffer/XnuFramebuffer.cpp"],
    "XnuDrm": [ROOT / "kexts/XnuDrm/XnuDrm.cpp"],
    "XnuCpuMetal": [ROOT / "kexts/XnuCpuMetal/XnuCpuMetal.cpp"],
    "XnuSmcNub": [ROOT / "kexts/XnuSmcNub/XnuSmcNub.cpp"],
    "XnuAudio": [ROOT / "kexts/XnuAudio/XnuAudio.cpp"],
    "XnuPower": [ROOT / "kexts/XnuPower/XnuPower.cpp"],
    "XnuClipboard": [ROOT / "kexts/XnuClipboard/XnuClipboard.cpp"],
    "XnuChan": [ROOT / "kexts/XnuChan/XnuChan.cpp"],
    "XnuWifi": [ROOT / "kexts/XnuWifi/XnuWifi.cpp"],
}


def load_recipe(rel_path: str) -> dict:
    p = OBJ_TREE / rel_path
    if not p.exists():
        sys.exit(f"x86-build-kexts: missing recipe {p} (run scripts/x86-xnu-build.py first)")
    return json.JSONDecoder().raw_decode(p.read_text())[0]


def build_object(source: Path, dest: Path, record: dict, extra_includes: list[str], extra_defines: list[str]):
    cmd = []
    args = record["arguments"]
    i = 0
    while i < len(args):
        val = args[i]
        if val == record["file"]:
            cmd.append(str(source))
        elif val == "-o":
            cmd += ["-o", str(dest)]
            i += 1
        elif val in ("-MF", "-MJ", "-MT", "-MQ"):
            i += 1
        elif val == "-Xclang" and i + 1 < len(args) and args[i + 1].startswith("-W"):
            i += 1
        elif val not in ("-MD", "-MMD", "-MP", "-g") and not val.startswith("-W"):
            cmd.append(val)
        i += 1

    # Add MacOSX26.1 SDK Kernel.framework headers AFTER XNU's own headers, plus
    # TargetConditionals.h only (never SDK/usr/include, whose userspace MacTypes.h
    # conflicts with libkern/OSTypes.h in IOHIDDescriptorParser.h).
    sdk_kf = SDK / "System/Library/Frameworks/Kernel.framework/Headers"
    shim_inc = OUT_ROOT / "inc"
    shim_inc.mkdir(parents=True, exist_ok=True)
    tc_dst = shim_inc / "TargetConditionals.h"
    tc_src = SDK / "usr/include/TargetConditionals.h"
    if not tc_dst.exists():
        tc_dst.symlink_to(tc_src)
    cmd += ["-idirafter", str(sdk_kf), "-idirafter", str(shim_inc)]
    for inc in extra_includes:
        cmd += ["-I", inc]
    for d in extra_defines:
        cmd += ["-U", d[2:]] if d.startswith("U:") else ["-D", d]

    cmd += [
        "-Wall", "-Wextra", "-Werror",
        "-Wno-unused-parameter",
        "-Wno-c99-designator",
        "-Wno-reorder-init-list",
        "-Wno-deprecated-enum-enum-conversion",
        "-Wno-missing-designated-field-initializers",
    ]
    env = dict(os.environ, CCC_OVERRIDE_OPTIONS="+-Wno-error=missing-designated-field-initializers")
    res = subprocess.run(cmd, cwd=record["directory"], capture_output=True, text=True, env=env)
    if res.returncode != 0:
        sys.stderr.write(f"FAILED compiling {source}:\n{res.stdout}{res.stderr}\n")
        sys.exit(res.returncode)


def main():
    global OBJ_TREE, OUT_ROOT
    ap = argparse.ArgumentParser(description="Compile native x86_64 kext objects for xnulinux.")
    ap.add_argument(
        "--macos",
        choices=("26", "15"),
        default=os.environ.get("MACOS_VERSION", "26"),
        help="Target macOS major version (default: 26)",
    )
    ap.add_argument("names", nargs="*", default=list(DEFAULT_KEXTS.keys()),
                    help="Kext names to build (default: all native x86_64 kexts)")
    ap.add_argument("-I", dest="includes", action="append", default=[])
    ap.add_argument("-D", dest="defines", action="append", default=[])
    args = ap.parse_args()

    if args.macos == "15":
        OBJ_TREE = ROOT / "build/xnu-x86_64-15/obj/DEVELOPMENT_X86_64"
        OUT_ROOT = ROOT / "build/macos15-intel/native-kexts"
        xnu_tree = ROOT / "build/xnu-x86_64-15/xnu"
        if "XNU_MACOS15" not in args.defines:
            args.defines.append("XNU_MACOS15")
    else:
        xnu_tree = ROOT / "build/xnu-x86_64/xnu"

    # Keep EXTERNAL_HEADERS/linux64 in sync with xnu-patches/include/linux64*.h on incremental builds.
    l64_src = ROOT / "xnu-patches/include"
    l64_dst = xnu_tree / "EXTERNAL_HEADERS/linux64"
    if l64_dst.is_dir():
        for hdr in l64_src.glob("linux64*.h"):
            dst = l64_dst / hdr.name
            if not dst.exists() or hdr.read_bytes() != dst.read_bytes():
                shutil.copy2(hdr, dst)

    cpp_recipe = load_recipe("iokit/DEVELOPMENT/IOPlatformExpert.cpo.json")
    c_recipe = load_recipe("bsd/DEVELOPMENT/bsd_init.o.json")

    for name in args.names:
        if name not in DEFAULT_KEXTS:
            sys.exit(f"x86-build-kexts: unknown kext '{name}' (known: {', '.join(DEFAULT_KEXTS)})")
        out_dir = OUT_ROOT / name
        out_dir.mkdir(parents=True, exist_ok=True)
        objs = []
        for src in DEFAULT_KEXTS[name]:
            dest = out_dir / (src.stem + ".o")
            rec = c_recipe if src.suffix == ".c" else cpp_recipe
            build_object(src.resolve(), dest, rec, args.includes, args.defines)
            objs.append(str(dest))
        (out_dir / "objects.json").write_text(json.dumps(objs, indent=1) + "\n")
        print(f"x86-build-kexts: {name} -> {len(objs)} object(s) in {out_dir}")


if __name__ == "__main__":
    main()
