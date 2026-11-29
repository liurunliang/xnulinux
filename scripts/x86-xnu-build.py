#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build xnu-12377.121.6 for ARCH_CONFIGS=X86_64 natively on x86_64 Linux.

Requires scripts/x86-xnu-fetch.py and scripts/x86-xnu-build-toolchain.py to have succeeded.
Runs completely offline / sandboxed.
"""
import os
from pathlib import Path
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
WORK = ROOT / "build/xnu-x86_64"
TREE = WORK / "xnu"
FAKEROOT = WORK / "fakeroot"
OBJROOT = WORK / "obj"
SYMROOT = WORK / "sym"
DSTROOT = WORK / "dst"
LOGS = WORK / "logs"
LLVM_BIN = Path(os.environ.get("LLVM_BIN", "/usr/lib/llvm-19/bin"))
JOBS = int(os.environ.get("JOBS", str(os.cpu_count() or 8)))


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
    src = X12377 / "xnu-m"
    fresh = not TREE.exists()
    if fresh:
        run(["git", "-C", src, "worktree", "add", "--detach", TREE, "HEAD"])
    # Apply the 5 generic Linux host-build patches + xnulinux xnu-patches-x86_64/*.patch.
    if fresh or os.environ.get("XNU_APPLY_PATCHES") == "1":
        for patch_dir in (DVM / "compat/xnu-linux/linux/patches", ROOT / "xnu-patches-x86_64"):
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
        "SDKVERSION": "26.1",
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
            os.utime(t, None)


def base_env(mk: Path) -> dict:
    env = dict(os.environ)
    env.update({
        "GUNYAH_LINUX": "1",
        "GUNYAH_LINUX_MAKEFILE": str(mk),
        "GUNYAH_LINUX_CC": str(TC / "bin/target-clang"),
        "GUNYAH_LINUX_CXX": str(TC / "bin/target-clang++"),
        "GUNYAH_LINUX_C_SUPPORT": "0",
        "GUNYAH_APPLE_TARGET": "x86_64-apple-macos26.0",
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
        "make", "-C", X12377 / "refer-AvailabilityVersions", "install", f"-j{JOBS}",
        f"OBJROOT={avail_obj}", f"SYMROOT={avail_obj}", f"DSTROOT={FAKEROOT}",
        f"CMAKE={shutil.which('cmake')}", f"NINJA={shutil.which('ninja')}",
    ], env=env, log=LOGS / "01-availability.log")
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
        shutil.copytree(X12377 / "refer-libplatform" / src_sub, FAKEROOT / dst_sub, dirs_exist_ok=True, symlinks=True)

    os_hdrs = FAKEROOT / "usr/local/include/os"
    os_hdrs.mkdir(parents=True, exist_ok=True)
    for h in (X12377 / "refer-libdispatch/os").glob("*.h"):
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
        "DEPLOYMENT_TARGET_FLAGS=-mmacosx-version-min=26.0 -DXNU_TARGET_OS_OSX",
        "RC_DARWIN_KERNEL_VERSION=25.5.0",
        "RC_ProjectSourceVersion=12377.121.6",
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
        "-target", "x86_64-apple-macos26.0",
        "-isysroot", str(SDK),
        "-ffreestanding", "-nostdinc", "-fno-stack-protector", "-mno-implicit-float",
        "-fblocks", "-O2", "-std=gnu11",
        "-DKERNEL=1", "-DDISPATCH_USE_DTRACE=0",
        "-DOS_ATOMIC_CONFIG_MEMORY_ORDER_DEPENDENCY=1",
        "-DOS_ATOMIC_CONFIG_STARVATION_FREE_ONLY=0",
        "-Wno-packed", "-Wno-deprecated-declarations",
        "-I", str(X12377 / "refer-libdispatch"),
        "-I", str(kfw / "PrivateHeaders"),
        "-I", str(kfw / "Headers"),
        "-I", str(FAKEROOT / "usr/local/include/os"),
        "-I", str(FAKEROOT / "usr/local/include/firehose"),
        "-I", str(X12377 / "xnu-m/EXTERNAL_HEADERS"),
        "-I", str(SDK / "usr/include"),
        "-I", f"{res_dir}/include",
        "-c", str(X12377 / "refer-libdispatch/src/firehose/firehose_buffer.c"),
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
        "-target", "x86_64-apple-macos26.0",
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
    cflags_extra = (
        f"-idirafter {FAKEROOT}/usr/local/include "
        f"-idirafter {KDK}/System/Library/Frameworks/Kernel.framework/Versions/A/PrivateHeaders "
        f"-idirafter {KDK}/System/Library/KernelSupport "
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
        "DEPLOYMENT_TARGET_FLAGS=-mmacosx-version-min=26.0 -DXNU_TARGET_OS_OSX",
        "DEPLOYMENT_LINKER_FLAGS=-Wl,-macosx_version_min,26.0",
        "RC_DARWIN_KERNEL_VERSION=25.5.0",
        "RC_ProjectSourceVersion=12377.121.6",
        "BUILD_LTO=0", "BOUND_CHECKS=0", "BUILD_WERROR=0",
        f"MAKEJOBS=-j{JOBS}",
        f"OBJROOT={OBJROOT}", f"SYMROOT={SYMROOT}", f"DSTROOT={DSTROOT}",
    ], env=env, log=LOGS / "04-xnu-build.log")


def main():
    prepare_tree()
    mk = write_linux_mk()
    build_fakeroot(mk)
    build_kernel(mk)
    print("XNU 12377 X86_64 build succeeded!", flush=True)


if __name__ == "__main__":
    main()
