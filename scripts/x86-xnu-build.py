#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build xnu-12377.121.6 for ARCH_CONFIGS=X86_64 natively on x86_64 Linux.

Requires scripts/x86-xnu-fetch.py and scripts/x86-xnu-build-toolchain.py to have succeeded.
Runs completely offline / sandboxed.
"""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
DVM = ROOT / "build/dvm"
TC = DVM / "toolchains/linux-x86"
PREFIX = TC / "toolchain"
SDK = DVM / "toolchains/sdks/MacOSX26.1.sdk"
X12377 = DVM / "out/x12377"
KDK = X12377 / "kdk"

PROFILES = {
    "26": {
        "xnu_dir": DVM / "out/x12377",
        "work": ROOT / "build/xnu-x86_64",
        "patch_dir": ROOT / "xnu-patches-x86_64",
        "macos_min": "26.0",
        "sdk_ver": "26.1",
        "darwin_ver": "25.5.0",
        "xnu_ver": "12377.121.6",
        "strip_26_iig": False,
        "extra_ext_hdrs": None,
        "copy_avail_to_sdk": True,
    },
    "15": {
        "xnu_dir": DVM / "out/x11417",
        "work": ROOT / "build/xnu-x86_64-15",
        "patch_dir": ROOT / "xnu-patches-x86_64/macos15",
        "macos_min": "15.0",
        "sdk_ver": "15.5",
        "darwin_ver": "24.6.0",
        "xnu_ver": "11417.140.69",
        "strip_26_iig": True,
        "extra_ext_hdrs": X12377 / "xnu-m/EXTERNAL_HEADERS",
        "copy_avail_to_sdk": False,
    },
}

PROFILE = PROFILES["26"]
XNU_SRC_ROOT = PROFILE["xnu_dir"]
WORK = PROFILE["work"]
TREE = WORK / "xnu"
FAKEROOT = WORK / "fakeroot"
OBJROOT = WORK / "obj"
SYMROOT = WORK / "sym"
DSTROOT = WORK / "dst"
LOGS = WORK / "logs"
LLVM_BIN_DEFAULT_VERSIONS = (19, 20, 21, 18)
JOBS = int(os.environ.get("JOBS", str(os.cpu_count() or 8)))


def _select_profile(macos: str):
    global PROFILE, XNU_SRC_ROOT, WORK, TREE, FAKEROOT, OBJROOT, SYMROOT, DSTROOT, LOGS
    PROFILE = PROFILES[macos]
    XNU_SRC_ROOT = PROFILE["xnu_dir"]
    WORK = PROFILE["work"]
    TREE = WORK / "xnu"
    FAKEROOT = WORK / "fakeroot"
    OBJROOT = WORK / "obj"
    SYMROOT = WORK / "sym"
    DSTROOT = WORK / "dst"
    LOGS = WORK / "logs"


def _detect_llvm_bin() -> Path:
    req = ("clang", "dsymutil")
    env_bin = os.environ.get("LLVM_BIN")
    if env_bin:
        cand = Path(env_bin)
        if all((cand / t).is_file() for t in req):
            return cand
        raise SystemExit(f"x86-xnu-build: LLVM_BIN={env_bin} is missing {', '.join(req)}")
    for ver in LLVM_BIN_DEFAULT_VERSIONS:
        cand = Path(f"/usr/lib/llvm-{ver}/bin")
        if all((cand / t).is_file() for t in req):
            return cand
    clang_path = shutil.which("clang")
    if clang_path:
        cand = Path(clang_path).resolve().parent
        if all((cand / t).is_file() for t in req):
            return cand
    raise SystemExit("x86-xnu-build: missing LLVM toolchain (install llvm-19 clang-19 lld-19 or set LLVM_BIN)")


LLVM_BIN = _detect_llvm_bin()


def run(argv, cwd=None, env=None, log=None):
    argv = [str(x) for x in argv]
    if log:
        print(f"+ ({log.name}) {' '.join(argv[:8])} ...", flush=True)
        with log.open("w") as stream:
            subprocess.run(argv, cwd=cwd, env=env, stdout=stream, stderr=subprocess.STDOUT, check=True)
    else:
        print("+", " ".join(argv), flush=True)
        subprocess.run(argv, cwd=cwd, env=env, check=True)


def prepare_tree():
    WORK.mkdir(parents=True, exist_ok=True)
    LOGS.mkdir(parents=True, exist_ok=True)
    src = XNU_SRC_ROOT / "xnu-m"
    fresh = not TREE.exists()
    if fresh:
        run(["git", "-C", src, "worktree", "add", "--detach", TREE, "HEAD"])
    # Apply the 5 generic Linux host-build patches + xnulinux patches for the selected macOS profile.
    if fresh or os.environ.get("XNU_APPLY_PATCHES") == "1":
        for patch_dir in (DVM / "compat/xnu-linux/linux/patches", PROFILE["patch_dir"]):
            if not patch_dir.exists():
                continue
            for p in sorted(patch_dir.glob("*.patch")):
                rev = subprocess.run(["git", "-C", str(TREE), "apply", "--reverse", "--check", str(p)], capture_output=True)
                if rev.returncode != 0:
                    run(["git", "-C", TREE, "apply", p])
    # Copy shared LINUX64 headers into EXTERNAL_HEADERS/linux64 so every XNU component can #include <linux64/linux64.h>.
    l64_dst = TREE / "EXTERNAL_HEADERS/linux64"
    l64_dst.mkdir(parents=True, exist_ok=True)
    for hdr in (ROOT / "xnu-patches/include").glob("linux64*.h"):
        dst = l64_dst / hdr.name
        if not dst.exists() or dst.read_bytes() != hdr.read_bytes():
            shutil.copy2(hdr, dst)
    # Fix decomment EOF char signedness just in case.
    decomment = TREE / "SETUP/decomment/decomment.c"
    txt = decomment.read_text()
    if "char bufchar;" in txt:
        decomment.write_text(txt.replace("char bufchar;", "int bufchar;"))


def write_linux_mk() -> Path:
    device_linux = DVM / "compat/xnu-linux/linux"
    cctools_inc = TC / "cctools-work/cctools/include"
    libmacho = TC / "cctools-work/cctools/libmacho/.libs/libmacho.a"
    libstuff = TC / "cctools-work/cctools/libstuff/.libs/libstuff.a"
    host_flags = (
        f"-I{device_linux} -I{cctools_inc} -idirafter {cctools_inc / 'foreign'} "
        "-include bsd/stdlib.h -include bsd/unistd.h -D__private_extern__=extern"
    )
    host_libs = f"{libmacho} {libstuff} -lbsd -lmd -luuid"
    mem_bytes = os.sysconf("SC_PAGE_SIZE") * os.sysconf("SC_PHYS_PAGES")
    ncpu = os.cpu_count() or 8

    variables = {
        "XCRUN": TC / "bin/xcrun",
        "SDKROOT_RESOLVED": SDK,
        "HOST_SDKROOT_RESOLVED": "/",
        "SDKVERSION": PROFILE["sdk_ver"],
        "PLATFORM": "MacOSX",
        "HOST_PLATFORM": "Linux",
        "HOST_OS_VERSION": "",
        "HOST_CC": LLVM_BIN / "clang",
        "HOST_FLEX": shutil.which("flex"),
        "HOST_BISON": shutil.which("bison"),
        "HOST_GM4": shutil.which("m4"),
        "CC": TC / "bin/target-clang",
        "CXX": TC / "bin/target-clang++",
        "PLUTIL": TC / "bin/plutil",
        "PAX": shutil.which("pax"),
        "LINUX_HOST_CFLAGS": host_flags,
        "LINUX_HOST_LIBS": host_libs,
        "MEMORY_SIZE": mem_bytes,
        "SYSCTL_HW_PHYSICALCPU": ncpu,
        "SYSCTL_HW_LOGICALCPU": ncpu,
        "DO_CTFMERGE": "0",
        "IIG": "",
        "SCAN_BUILD": "",
        "CTFINSERT": "",
        "CTFCONVERT": "",
        "CTFMERGE": "",
        "CTFDUMP": "",
        "DOCC": "",
        "HOST_CODESIGN_ALLOCATE": "",
        "LD_KERNEL_LIBS": "",
        "MIG": PREFIX / "bin/mig",
        "MIGCOM": PREFIX / "bin/migcom",
        "STRIP": PREFIX / "bin/x86_64-apple-darwin-strip",
        "LIPO": PREFIX / "bin/x86_64-apple-darwin-lipo",
        "LIBTOOL": PREFIX / "bin/x86_64-apple-darwin-libtool",
        "OTOOL": PREFIX / "bin/x86_64-apple-darwin-otool",
        "NM": PREFIX / "bin/x86_64-apple-darwin-nm",
        "UNIFDEF": shutil.which("unifdef"),
        "DSYMUTIL": LLVM_BIN / "dsymutil",
        "NMEDIT": PREFIX / "bin/x86_64-apple-darwin-nmedit",
        "GIT": shutil.which("git"),
        "PYTHON": sys.executable,
    }
    mk = WORK / "linux-x86_64.mk"
    mk.write_text(
        "# Generated Linux host / x86_64 Darwin target tool selection.\n"
        + "".join(f"override {k} := {v}\n" for k, v in variables.items())
    )
    return mk


def seed_iig(obj_base: Path):
    src_iig = DVM / "k27/iig/DEVELOPMENT_ARM64_BCM2837"
    dst_iig = obj_base / "DEVELOPMENT_X86_64"
    for f in src_iig.rglob("*"):
        if f.is_file():
            rel = f.relative_to(src_iig)
            t = dst_iig / rel
            t.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(f, t)
            if PROFILE["strip_26_iig"] and t.name in ("IOService.iig.cpp", "IOUserServer.iig.cpp"):
                txt = t.read_text()
                if t.name == "IOService.iig.cpp":
                    txt = re.sub(r"#if KERNEL\s+case IOService_CreatePMAssertion_ID:.*?#endif /\* !KERNEL \*/\n", "", txt, flags=re.S)
                    txt = re.sub(r"#if KERNEL\s+case IOService_ReleasePMAssertion_ID:.*?#endif /\* !KERNEL \*/\n", "", txt, flags=re.S)
                else:
                    txt = re.sub(r"#if KERNEL\s+case IOUserServer_Panic_ID:.*?#endif /\* !KERNEL \*/\n", "", txt, flags=re.S)
                t.write_text(txt)
            os.utime(t, None)


def base_env(mk: Path) -> dict:
    env = dict(os.environ)
    env.update({
        "GUNYAH_LINUX": "1",
        "GUNYAH_LINUX_MAKEFILE": str(mk),
        "GUNYAH_LINUX_CC": str(TC / "bin/target-clang"),
        "GUNYAH_LINUX_CXX": str(TC / "bin/target-clang++"),
        "GUNYAH_LINUX_C_SUPPORT": "0",
        "GUNYAH_APPLE_TARGET": f"x86_64-apple-macos{PROFILE['macos_min']}",
        "KERNEL_SDKROOT": str(FAKEROOT),
        "PATH": os.pathsep.join([
            str(DVM / "compat/droidvm-linux/shims"),
            str(TC / "bin"),
            str(LLVM_BIN),
            env.get("PATH", ""),
        ]),
        "PYTHONPATH": os.pathsep.join([
            str(DVM / "compat/droidvm-linux/pyhook"),
            str(TC / "python-deps"),
        ]),
    })
    return env


def build_fakeroot(mk: Path):
    fh_lib = FAKEROOT / "usr/local/lib/kernel-x86_64/libfirehose_kernel.a"
    if fh_lib.exists():
        print("cached: fakeroot-x86_64 + libfirehose_kernel.a", flush=True)
        return

    FAKEROOT.mkdir(parents=True, exist_ok=True)
    env = base_env(mk)

    # 1. AvailabilityVersions
    avail_obj = WORK / "availability"
    run([
        "make", "-C", XNU_SRC_ROOT / "refer-AvailabilityVersions", "install", f"-j{JOBS}",
        f"OBJROOT={avail_obj}", f"SYMROOT={avail_obj}", f"DSTROOT={FAKEROOT}",
        f"CMAKE={shutil.which('cmake')}", f"NINJA={shutil.which('ninja')}",
    ], env=env, log=LOGS / "01-availability.log")
    if PROFILE["copy_avail_to_sdk"]:
        for name in ("usr/local/libexec/availability.pl", "usr/include/AvailabilityVersions.h"):
            dst = SDK / name
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(FAKEROOT / name, dst)

    # 2. libplatform & libdispatch headers
    for src_sub, dst_sub in (
        ("include", "usr/local/include"),
        ("private", "usr/local/include"),
        ("private/platform", "System/Library/Frameworks/Kernel.framework/Versions/A/PrivateHeaders/platform"),
    ):
        shutil.copytree(XNU_SRC_ROOT / "refer-libplatform" / src_sub, FAKEROOT / dst_sub, dirs_exist_ok=True, symlinks=True)

    os_hdrs = FAKEROOT / "usr/local/include/os"
    os_hdrs.mkdir(parents=True, exist_ok=True)
    for h in (XNU_SRC_ROOT / "refer-libdispatch/os").glob("*.h"):
        r = subprocess.run([
            "unifdef", "-DKERNEL=1", "-DOS_FIREHOSE_SPI=1",
            "-DOS_VOUCHER_ACTIVITY_SPI_TYPES=1", "-UOS_VOUCHER_ACTIVITY_SPI", str(h),
        ], capture_output=True)
        if r.returncode not in (0, 1):
            raise SystemExit(r.stderr.decode())
        (os_hdrs / h.name).write_bytes(r.stdout)
    (FAKEROOT / "AppleInternal").mkdir(exist_ok=True)

    # 3. XNU installhdrs for X86_64
    hdr_obj = WORK / "hdrs-obj"
    hdr_sym = WORK / "hdrs-sym"
    hdr_dst = WORK / "hdrs-dst"
    seed_iig(hdr_obj)
    run([
        "make", "-C", TREE, "installhdrs",
        "SDKROOT=macosx",
        "ARCH_CONFIGS=X86_64",
        "MACHINE_CONFIGS=NONE",
        "KERNEL_CONFIGS=DEVELOPMENT",
        f"KDKROOT={KDK}",
        f"DEPLOYMENT_TARGET_FLAGS=-mmacosx-version-min={PROFILE['macos_min']} -DXNU_TARGET_OS_OSX",
        f"RC_DARWIN_KERNEL_VERSION={PROFILE['darwin_ver']}",
        f"RC_ProjectSourceVersion={PROFILE['xnu_ver']}",
        "BUILD_LTO=0", "BOUND_CHECKS=0", "BUILD_WERROR=0",
        f"MAKEJOBS=-j{JOBS}",
        f"OBJROOT={hdr_obj}", f"SYMROOT={hdr_sym}", f"DSTROOT={hdr_dst}",
    ], env=env, log=LOGS / "02-installhdrs.log")
    run(["cp", "-a", f"{hdr_dst}/.", str(FAKEROOT)])

    # 4. libfirehose_kernel.a for x86_64
    fh_build = WORK / "firehose-x86_64"
    fh_build.mkdir(parents=True, exist_ok=True)
    fh_lib.parent.mkdir(parents=True, exist_ok=True)
    kfw = FAKEROOT / "System/Library/Frameworks/Kernel.framework/Versions/A"
    res_dir = subprocess.check_output([str(LLVM_BIN / "clang"), "-print-resource-dir"], text=True).strip()
    run([
        str(TC / "bin/target-clang"),
        "-target", f"x86_64-apple-macos{PROFILE['macos_min']}",
        "-isysroot", str(SDK),
        "-ffreestanding", "-nostdinc", "-fno-stack-protector", "-mno-implicit-float",
        "-fblocks", "-O2", "-std=gnu11",
        "-DKERNEL=1", "-DDISPATCH_USE_DTRACE=0",
        "-DOS_ATOMIC_CONFIG_MEMORY_ORDER_DEPENDENCY=1",
        "-DOS_ATOMIC_CONFIG_STARVATION_FREE_ONLY=0",
        "-Wno-packed", "-Wno-deprecated-declarations",
        "-I", str(XNU_SRC_ROOT / "refer-libdispatch"),
        "-I", str(kfw / "PrivateHeaders"),
        "-I", str(kfw / "Headers"),
        "-I", str(FAKEROOT / "usr/local/include/os"),
        "-I", str(FAKEROOT / "usr/local/include/firehose"),
        "-I", str(XNU_SRC_ROOT / "xnu-m/EXTERNAL_HEADERS"),
        "-I", str(SDK / "usr/include"),
        "-I", f"{res_dir}/include",
        "-c", str(XNU_SRC_ROOT / "refer-libdispatch/src/firehose/firehose_buffer.c"),
        "-o", str(fh_build / "firehose_buffer.o"),
    ], env=env, log=LOGS / "03-firehose.log")
    fh_lib.unlink(missing_ok=True)
    run([str(PREFIX / "bin/x86_64-apple-darwin-ar"), "rcs", str(fh_lib), str(fh_build / "firehose_buffer.o")])
    # Also place under usr/local/lib/kernel/libfirehose_kernel.a (standard XNU macOS path)
    std_lib = FAKEROOT / "usr/local/lib/kernel/libfirehose_kernel.a"
    std_lib.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(fh_lib, std_lib)


def build_x86_rt(mk: Path):
    """Build tiny freestanding x86_64 kernel runtime stubs (no Apple binary cc_kext needed)."""
    rt_dir = WORK / "x86-rt"
    rt_dir.mkdir(parents=True, exist_ok=True)
    rt_lib = FAKEROOT / "usr/local/lib/kernel-x86_64/libxnu_x86_rt.a"
    rt_src = rt_dir / "xnu_x86_rt.c"
    rt_src.write_text(
        "/* SPDX-License-Identifier: APSL-2.0 */\n"
        "typedef unsigned long long uint64_t;\n"
        "int __cxa_atexit(void (*fn)(void *), void *arg, void *dso) { (void)fn; (void)arg; (void)dso; return 0; }\n"
        "uint64_t __llvm_profile_get_size_for_buffer_internal(void) { return 0; }\n"
        "int __llvm_profile_write_buffer_internal(void) { return -1; }\n"
    )
    env = base_env(mk)
    run([
        str(TC / "bin/target-clang"),
        "-target", f"x86_64-apple-macos{PROFILE['macos_min']}",
        "-ffreestanding", "-nostdinc", "-fno-stack-protector", "-mno-implicit-float",
        "-O2", "-c", str(rt_src), "-o", str(rt_dir / "xnu_x86_rt.o"),
    ], env=env)
    rt_lib.unlink(missing_ok=True)
    run([str(PREFIX / "bin/x86_64-apple-darwin-ar"), "rcs", str(rt_lib), str(rt_dir / "xnu_x86_rt.o")])


def build_kernel(mk: Path):
    env = base_env(mk)
    build_x86_rt(mk)
    seed_iig(OBJROOT)
    fh_dir = FAKEROOT / "usr/local/lib/kernel-x86_64"
    extra_ext = f"-idirafter {PROFILE['extra_ext_hdrs']} " if PROFILE["extra_ext_hdrs"] else ""
    cflags_extra = (
        f"-idirafter {FAKEROOT}/usr/local/include "
        f"-idirafter {KDK}/System/Library/Frameworks/Kernel.framework/Versions/A/PrivateHeaders "
        f"-idirafter {KDK}/System/Library/KernelSupport "
        f"{extra_ext}"
        "-Wno-reserved-identifier -Wno-pre-c11-compat -Wno-unsafe-buffer-usage "
        "-Wno-missing-designated-field-initializers -Wno-suggest-override "
        "-Wno-unnecessary-virtual-specifier -Wno-suggest-destructor-override "
        "-Wno-ms-bitfield-padding -Wno-error=unknown-warning-option"
    )
    run([
        "make", "-C", TREE, "build",
        "SDKROOT=macosx",
        "ARCH_CONFIGS=X86_64",
        "MACHINE_CONFIGS=NONE",
        "KERNEL_CONFIGS=DEVELOPMENT",
        f"KDKROOT={KDK}",
        f"CFLAGS_EXTRA={cflags_extra}",
        f"LD_KERNEL_ARCHIVES=-L{fh_dir} -lfirehose_kernel -lxnu_x86_rt",
        f"DEPLOYMENT_TARGET_FLAGS=-mmacosx-version-min={PROFILE['macos_min']} -DXNU_TARGET_OS_OSX",
        f"DEPLOYMENT_LINKER_FLAGS=-Wl,-macosx_version_min,{PROFILE['macos_min']}",
        f"RC_DARWIN_KERNEL_VERSION={PROFILE['darwin_ver']}",
        f"RC_ProjectSourceVersion={PROFILE['xnu_ver']}",
        "BUILD_LTO=0", "BOUND_CHECKS=0", "BUILD_WERROR=0",
        f"MAKEJOBS=-j{JOBS}",
        f"OBJROOT={OBJROOT}", f"SYMROOT={SYMROOT}", f"DSTROOT={DSTROOT}",
    ], env=env, log=LOGS / "04-xnu-build.log")


def main():
    ap = argparse.ArgumentParser(description="Build x86_64 XNU kernel natively on Linux.")
    ap.add_argument(
        "--macos",
        choices=("26", "15"),
        default=os.environ.get("MACOS_VERSION", "26"),
        help="Target macOS major version (26 = xnu-12377.121.6, 15 = xnu-11417.140.69; default: 26)",
    )
    args = ap.parse_args()
    _select_profile(args.macos)
    prepare_tree()
    mk = write_linux_mk()
    build_fakeroot(mk)
    build_kernel(mk)
    print(f"XNU {PROFILE['xnu_ver']} X86_64 build succeeded!", flush=True)


if __name__ == "__main__":
    main()
