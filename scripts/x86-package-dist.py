#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build distributable x86_64 xnulinux packages (.deb + DKMS and .tar.zst).

Packages ONLY open-source host runtime binaries, scripts, DKMS kernel-module
sources (fki-ko + xnu-ko), open-source guest plugins (XnuCpuMetal.bundle,
XnuAudio.driver, XnuHostBar.app, xnu-clip-agent, xnu-bluetool, transient
xnu-apfs-helper), and the open-source x86_64 kernel kit (kernel.macho + 13
native kext objects + kit.json).

Never ships Apple kernelcaches (BootKernelExtensions.kc /
SystemKernelExtensions.kc), linked kernel collections (kc-x86_64.bin), Static
TrustCaches (*.tc), macOS disk images (*.apfs / *.hfs), InstallAssistant.pkg,
macOS SDKs, or prebuilt *.ko kernel modules.
"""
from __future__ import annotations

import argparse
import fnmatch
import hashlib
import os
from pathlib import Path
import re
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
from typing import Iterable

SCRIPT_DIR = Path(__file__).resolve().parent
BASE_ROOT = SCRIPT_DIR.parent if SCRIPT_DIR.name == "scripts" else SCRIPT_DIR

DEFAULT_VERSION = "0.6.0"

HOST_SCRIPT_FILES = (
    ("scripts/x86-boot.sh", "x86-boot.sh", 0o755),
    ("scripts/x86-direct-install.sh", "x86-direct-install.sh", 0o755),
    ("scripts/install-service.sh", "install-service.sh", 0o755),
    ("scripts/vm-net-up.sh", "vm-net-up.sh", 0o755),
    ("scripts/x86-hfs.sh", "x86-hfs.sh", 0o644),
    ("scripts/apfs-probe.py", "apfs-probe.py", 0o755),
    ("scripts/x86_host_util.py", "x86_host_util.py", 0o644),
    ("scripts/x86-apple-fetch.py", "x86-apple-fetch.py", 0o755),
    ("scripts/x86-kit.py", "x86-kit.py", 0o755),
    ("scripts/x86-kclink.py", "x86-kclink.py", 0o755),
    ("scripts/x86-trustcache.py", "x86-trustcache.py", 0o755),
    ("scripts/x86-mk-rootfs.py", "x86-mk-rootfs.py", 0o755),
    ("scripts/x86-setup-desktop.py", "x86-setup-desktop.py", 0o755),
    ("scripts/x86-mk-apfs.py", "x86-mk-apfs.py", 0o755),
    ("tools/hosted/gui_user.py", "gui_user.py", 0o644),
    ("tools/hosted/gui-user.py", "gui-user.py", 0o755),
    ("tools/hosted/xnu-share-mount.sh", "xnu-share-mount.sh", 0o755),
    ("tools/hosted/xnu-shared.py", "xnu-shared.py", 0o755),
    ("tools/hosted/xnu-viewer.py", "xnu-viewer.py", 0o755),
    ("tools/hosted/xnu-input.py", "xnu-input.py", 0o755),
    ("tools/hosted/fb2png.py", "fb2png.py", 0o755),
    ("tools/hosted/enable-hidpi.sh", "enable-hidpi.sh", 0o755),
    ("tools/hosted/display-srgb.sh", "display-srgb.sh", 0o755),
    ("tools/direct/xnu-direct-boot.sh", "xnu-direct-boot.sh", 0o755),
    ("tools/direct/xnulinux-direct.service", "xnulinux-direct.service", 0o644),
    ("tools/direct/xnulinux-direct.target", "xnulinux-direct.target", 0o644),
)

LICENSE_FILES = (
    "APSL-2.0.txt",
    "BSD-2-Clause-Patent.txt",
    "GPL-2.0-only.txt",
    "GPL-2.0-or-later.txt",
    "Linux-syscall-note.txt",
    "MIT.txt",
)

FORBIDDEN_FILENAMES = {
    "BootKernelExtensions.kc",
    "SystemKernelExtensions.kc",
    "kc-x86_64.bin",
    "kc-apple.bin",
    "Module.symvers",
    "modules.order",
}

FORBIDDEN_SUFFIXES = (
    ".ko",
    ".ko.xz",
    ".ko.zst",
    ".ko.gz",
    ".mod",
    ".mod.c",
    ".pyc",
    ".kc",
    ".tc",
    ".trustcache",
    ".img4",
    ".im4p",
    ".apfs",
    ".hfs",
    ".pkg",
    ".dmg",
    ".ipsw",
    ".tbd",
)

GUEST_SINGLE_FILE_ALLOWLIST = {
    "usr/share/xnulinux/guest/x86_64/xnu-clip-agent",
    "usr/share/xnulinux/guest/x86_64/xnu-bluetool",
    "usr/share/xnulinux/guest/x86_64/xnu-apfs-helper",
}

GUEST_DIR_ALLOWLIST = (
    "usr/share/xnulinux/guest/x86_64/XnuCpuMetal.bundle/",
    "usr/share/xnulinux/guest/x86_64/XnuAudio.driver/",
    "usr/share/xnulinux/guest/x86_64/XnuHostBar.app/",
)

MH_FILESET = 12
MAX_HOST_GLIBC = (2, 35)


def _excess_glibc_versions(version_info_text: str, max_ver: tuple[int, int] = MAX_HOST_GLIBC) -> list[str]:
    bad: list[str] = []
    seen: set[str] = set()
    for ver in re.findall(r"\bName:\s+GLIBC_([0-9]+(?:\.[0-9]+)*)", version_info_text):
        if ver in seen:
            continue
        seen.add(ver)
        parts = tuple(int(p) for p in ver.split("."))
        norm = (parts[0], parts[1] if len(parts) > 1 else 0, parts[2] if len(parts) > 2 else 0)
        if norm > (max_ver[0], max_ver[1], 0):
            bad.append(f"GLIBC_{ver}")
    return bad


class AuditError(RuntimeError):
    """Raised when clean-room distribution compliance checks fail."""

    def __init__(self, violations: list[str]) -> None:
        self.violations = violations
        msg = "Distribution compliance audit failed:\n  - " + "\n  - ".join(violations)
        super().__init__(msg)


def _sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        while True:
            chunk = fh.read(4 << 20)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def _md5(path: Path) -> str:
    h = hashlib.md5()
    with path.open("rb") as fh:
        while True:
            chunk = fh.read(4 << 20)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def _detect_macho_filetypes(path: Path) -> list[int]:
    """Return Mach-O filetype integers if path is Mach-O or Fat Mach-O, else []."""
    size = path.stat().st_size
    if size < 16:
        return []
    with path.open("rb") as fh:
        hdr = fh.read(16)
        magic = hdr[:4]
        if magic == b"\xcf\xfa\xed\xfe" or magic == b"\xce\xfa\xed\xfe":
            return [struct.unpack_from("<I", hdr, 12)[0]] if size >= 28 else []
        if magic == b"\xfe\xed\xfa\xcf" or magic == b"\xfe\xed\xfa\xce":
            return [struct.unpack_from(">I", hdr, 12)[0]] if size >= 28 else []
        if magic in (b"\xca\xfe\xba\xbe", b"\xca\xfe\xba\xbf") and size >= 8:
            nfat = struct.unpack_from(">I", hdr, 4)[0]
            if not 1 <= nfat <= 16:
                return []
            is_64 = magic == b"\xca\xfe\xba\xbf"
            esz = 32 if is_64 else 20
            if size < 8 + nfat * esz:
                return []
            fh.seek(8)
            tbl = fh.read(nfat * esz)
            types: list[int] = []
            for i in range(nfat):
                off = struct.unpack_from(">Q" if is_64 else ">I", tbl, i * esz + 8)[0]
                if off + 28 > size:
                    continue
                fh.seek(off)
                shdr = fh.read(16)
                smag = shdr[:4]
                if smag in (b"\xcf\xfa\xed\xfe", b"\xce\xfa\xed\xfe"):
                    types.append(struct.unpack_from("<I", shdr, 12)[0])
                elif smag in (b"\xfe\xed\xfa\xcf", b"\xfe\xed\xfa\xce"):
                    types.append(struct.unpack_from(">I", shdr, 12)[0])
            return types
    return []


def _is_allowed_macho_rel(rel: str) -> bool:
    if rel == "usr/share/xnulinux/kit/x86_64/kernel.macho":
        return True
    if re.fullmatch(r"usr/share/xnulinux/kit/x86_64/kexts/[^/]+/[^/]+\.o", rel):
        return True
    if rel in GUEST_SINGLE_FILE_ALLOWLIST:
        return True
    if any(rel.startswith(prefix) for prefix in GUEST_DIR_ALLOWLIST):
        return True
    return False


def audit_staging_tree(stage_dir: Path, forbidden_strings: Iterable[str] = ()) -> dict[str, int]:
    """Enforce zero Apple binaries, zero prebuilt .ko files, and zero leaked developer paths."""
    stage_dir = Path(stage_dir).resolve()
    violations: list[str] = []
    forbidden_bytes = [
        s.encode("utf-8")
        for s in {str(s) for s in forbidden_strings if s}
        if len(s) >= 4
    ]
    home_path_re = re.compile(rb"/home/[A-Za-z0-9_.-]+/")

    n_files = 0
    n_macho = 0
    n_elf = 0

    for root, dirs, files in os.walk(stage_dir):
        root_p = Path(root)
        for d in dirs:
            dp = root_p / d
            rel_d = dp.relative_to(stage_dir).as_posix()
            if d == "__pycache__":
                violations.append(f"forbidden __pycache__ directory: {rel_d}")
            if fnmatch.fnmatch(d, "MacOSX*.sdk"):
                violations.append(f"forbidden macOS SDK directory: {rel_d}")

        for fn in files:
            p = root_p / fn
            if p.is_symlink():
                target = os.readlink(p)
                if any(s and s in target for s in forbidden_strings) or home_path_re.search(target.encode("utf-8")):
                    violations.append(f"symlink leaks local path: {p.relative_to(stage_dir).as_posix()} -> {target}")
                continue
            rel = p.relative_to(stage_dir).as_posix()
            n_files += 1

            if fn in FORBIDDEN_FILENAMES or fnmatch.fnmatch(fn, ".*.cmd") or fn.endswith(FORBIDDEN_SUFFIXES):
                violations.append(f"forbidden artifact filename: {rel}")
                continue

            with p.open("rb") as fh:
                head = fh.read(4)

            if head == b"\x7fELF":
                n_elf += 1
                res = subprocess.run(["readelf", "-d", str(p)], capture_output=True, text=True)
                if res.returncode == 0:
                    for line in res.stdout.splitlines():
                        if "(RPATH)" in line or "(RUNPATH)" in line:
                            m = re.search(r"\[(.*)\]", line)
                            rval = m.group(1) if m else line
                            if any(bad in rval for bad in ("/home/", "/root/", "/tmp/")) or any(
                                str(s) in rval for s in forbidden_strings if s
                            ):
                                violations.append(f"ELF RPATH/RUNPATH leaks local path in {rel}: {rval}")
                vres = subprocess.run(["readelf", "--version-info", str(p)], capture_output=True, text=True)
                if vres.returncode == 0:
                    bad_glibc = _excess_glibc_versions(vres.stdout)
                    if bad_glibc:
                        violations.append(
                            f"ELF requires {', '.join(bad_glibc)} > GLIBC_{MAX_HOST_GLIBC[0]}.{MAX_HOST_GLIBC[1]} "
                            f"(Ubuntu 22.04+ compat): {rel}"
                        )
                continue

            mtypes = _detect_macho_filetypes(p)
            if mtypes:
                n_macho += 1
                if MH_FILESET in mtypes:
                    violations.append(f"forbidden MH_FILESET Mach-O (KernelCollection) in package: {rel}")
                elif not _is_allowed_macho_rel(rel):
                    violations.append(f"unexpected Mach-O binary outside kit/guest allowlist: {rel}")
                continue

            # All remaining non-ELF, non-Mach-O files (scripts, JSON, headers, C/S sources, docs, DEBIAN/*)
            blob = p.read_bytes()
            for fb in forbidden_bytes:
                if fb in blob:
                    violations.append(f"leaked local path {fb.decode('utf-8', 'replace')!r} in {rel}")
                    break
            else:
                hm = home_path_re.search(blob)
                if hm:
                    violations.append(f"leaked home directory path {hm.group(0).decode('utf-8', 'replace')!r} in {rel}")

    doc_dir = stage_dir / "usr/share/doc/xnulinux"
    if not (doc_dir / "LICENSE").is_file() or (doc_dir / "LICENSE").stat().st_size == 0:
        violations.append("missing usr/share/doc/xnulinux/LICENSE")
    for lic in LICENSE_FILES:
        lp = doc_dir / "LICENSES" / lic
        if not lp.is_file() or lp.stat().st_size == 0:
            violations.append(f"missing usr/share/doc/xnulinux/LICENSES/{lic}")

    if violations:
        raise AuditError(violations)
    return {"files": n_files, "macho": n_macho, "elf": n_elf}


def _strip_elf(path: Path) -> None:
    if shutil.which("strip"):
        subprocess.run(["strip", "--strip-unneeded", str(path)], check=False)


def _pkg_config(pkgs: list[str], flag: str) -> list[str]:
    res = subprocess.run(["pkg-config", flag, *pkgs], capture_output=True, text=True)
    if res.returncode != 0:
        return []
    return shlex.split(res.stdout)


def normalize_package_version(raw: str) -> str:
    """Normalize a tag or CLI version string into Debian-policy package version syntax."""
    ver = raw.strip()
    if len(ver) >= 2 and ver[0] in ("v", "V") and ver[1].isdigit():
        ver = ver[1:]
    if not re.fullmatch(r"[0-9][0-9A-Za-z.+:~-]*", ver):
        raise SystemExit(f"x86-package-dist: invalid package version '{raw}'")
    return ver


def build_host_binaries(libexec_dir: Path, host_bins_dir: Path | None = None) -> None:
    libexec_dir.mkdir(parents=True, exist_ok=True)
    expected = (
        "xnud",
        "xnu-drm-kiosk",
        "xnu-audiod",
        "xnu-clipd",
        "xnu-extdisk",
        "xm2v-relay",
        "xm2v-server",
        "libxnu_m2v.so",
    )
    if host_bins_dir is not None:
        src_dir = Path(host_bins_dir).resolve()
        for name in expected:
            sp = src_dir / name
            if not sp.is_file():
                raise SystemExit(f"x86-package-dist: missing prebuilt host binary {sp}")
            dp = libexec_dir / name
            shutil.copy2(sp, dp)
            dp.chmod(0o755)
        return

    cc = os.environ.get("CC", "cc")
    prefix_flags = [
        f"-ffile-prefix-map={BASE_ROOT}=.",
        f"-ffile-prefix-map={Path.home()}=.",
    ]

    with tempfile.TemporaryDirectory(prefix="xnulinux-hostbuild-") as tmp_str:
        tmp = Path(tmp_str)
        # Prevent glibc >= 2.38 C23 symbol redirection (__isoc23_strtol/__isoc23_sscanf)
        # so host ELFs stay compatible with Ubuntu 22.04 (glibc 2.35) as well as 24.04+.
        glibc_compat = tmp / "glibc_compat.h"
        glibc_compat.write_text(
            "/* SPDX-License-Identifier: GPL-2.0-only */\n"
            "#ifndef XNU_GLIBC_COMPAT_H\n"
            "#define XNU_GLIBC_COMPAT_H\n"
            "#ifndef _GNU_SOURCE\n"
            "#define _GNU_SOURCE\n"
            "#endif\n"
            "#include <features.h>\n"
            "#undef __GLIBC_USE_ISOC23\n"
            "#define __GLIBC_USE_ISOC23 0\n"
            "#undef __GLIBC_USE_C23_STRTOL\n"
            "#define __GLIBC_USE_C23_STRTOL 0\n"
            "#endif\n"
        )
        compat_flags = ["-include", str(glibc_compat)]

        # 1. Unified device proxy daemon (xnud)
        cflags_xnud = " ".join(["-O2", "-Wall", "-Wextra", "-Werror", *compat_flags, *prefix_flags])
        subprocess.run(
            ["make", "-s", "-C", str(BASE_ROOT / "tools/xnud"), f"OUT={libexec_dir / 'xnud'}", f"CFLAGS={cflags_xnud}"],
            check=True,
        )
        _strip_elf(libexec_dir / "xnud")

        # 2. Standalone hosted tools (drm-kiosk, audiod, clipd, extdisk)
        drm_cflags = _pkg_config(["libdrm"], "--cflags") or ["-I/usr/include/libdrm"]
        drm_libs = _pkg_config(["libdrm"], "--libs") or ["-ldrm"]
        subprocess.run(
            [
                cc, "-O2", "-Wall", "-Wextra", "-Werror", *compat_flags, *prefix_flags, *drm_cflags,
                str(BASE_ROOT / "tools/hosted/xnu-drm-kiosk.c"), *drm_libs,
                "-o", str(libexec_dir / "xnu-drm-kiosk"),
            ],
            check=True,
        )

        aud_cflags = _pkg_config(["libpulse-simple", "alsa"], "--cflags")
        aud_libs = _pkg_config(["libpulse-simple", "alsa"], "--libs") or ["-lpulse-simple", "-lpulse", "-lasound"]
        subprocess.run(
            [
                cc, "-O2", "-Wall", "-Wextra", "-Werror", *compat_flags, *prefix_flags,
                f"-I{BASE_ROOT / 'tools/hosted'}", *aud_cflags,
                str(BASE_ROOT / "tools/hosted/xnu-audiod.c"), *aud_libs, "-pthread",
                "-o", str(libexec_dir / "xnu-audiod"),
            ],
            check=True,
        )

        subprocess.run(
            [
                cc, "-O2", "-Wall", "-Wextra", "-Werror", *compat_flags, *prefix_flags,
                f"-I{BASE_ROOT / 'tools/hosted'}",
                str(BASE_ROOT / "tools/hosted/xnu-clipd.c"),
                "-o", str(libexec_dir / "xnu-clipd"),
            ],
            check=True,
        )

        subprocess.run(
            [
                cc, "-O2", "-Wall", "-Wextra", "-Werror", *compat_flags, *prefix_flags,
                str(BASE_ROOT / "tools/hosted/xnu-extdisk.c"),
                "-o", str(libexec_dir / "xnu-extdisk"),
            ],
            check=True,
        )

        # 3. libxnu_m2v.so + xm2v-server (linked strictly with $ORIGIN RPATH) + xm2v-relay
        bridge_dir = BASE_ROOT / "gpu/xnu-cpu-metal/src/xnu-m2v-bridge"
        m2v_so = bridge_dir / "target/release/libxnu_m2v.so"
        if not m2v_so.is_file():
            if not (BASE_ROOT / "gpu/xnu-cpu-metal/src/metal2vulkan/Cargo.toml").is_file():
                raise SystemExit(
                    "x86-package-dist: missing gpu/xnu-cpu-metal/src/metal2vulkan "
                    "(run: bash gpu/xnu-cpu-metal/scripts/fetch-sources.sh --m2v-only)"
                )
            cargo = shutil.which("cargo")
            if not cargo:
                raise SystemExit(f"x86-package-dist: missing {m2v_so} and cargo is not in PATH")
            subprocess.run([cargo, "build", "--release"], cwd=str(bridge_dir), check=True)
        shutil.copy2(m2v_so, libexec_dir / "libxnu_m2v.so")
        (libexec_dir / "libxnu_m2v.so").chmod(0o755)
        _strip_elf(libexec_dir / "libxnu_m2v.so")

        remote_src = BASE_ROOT / "gpu/xnu-m2v-remote"
        remote_work = tmp / "xnu-m2v-remote"
        shutil.copytree(
            remote_src,
            remote_work,
            ignore=shutil.ignore_patterns("xm2v-*", "t2-*", "t3-*", "*.so", "*.o", "gen_*.h", "gen_*.inc"),
        )
        subprocess.run(
            [sys.executable, str(remote_work / "gen.py"), str(bridge_dir / "include/xnu_m2v.h")],
            cwd=str(remote_work),
            stdout=subprocess.DEVNULL,
            check=True,
        )

        m2v_warn = ["-O2", "-Wall", "-Wno-discarded-qualifiers", "-Wno-unused-function", *compat_flags, *prefix_flags]
        inc_args = [
            f"-I{remote_work}",
            f"-I{bridge_dir / 'include'}",
            f"-I{BASE_ROOT / 'gpu/xnu-drm'}",
        ]
        subprocess.run(
            [
                "gcc", *m2v_warn, *inc_args,
                str(remote_work / "server.c"),
                f"-L{libexec_dir}", "-lxnu_m2v", "-lpthread",
                "-Wl,-rpath,$ORIGIN",
                "-o", str(libexec_dir / "xm2v-server"),
            ],
            check=True,
        )
        subprocess.run(
            [
                "gcc", *m2v_warn, *inc_args, f"-I{BASE_ROOT / 'fki-ko'}",
                str(remote_work / "relay.c"),
                "-lpthread",
                "-o", str(libexec_dir / "xm2v-relay"),
            ],
            check=True,
        )

    for name in expected:
        p = libexec_dir / name
        p.chmod(0o755)
        if name != "libxnu_m2v.so":
            _strip_elf(p)


def stage_dkms_source(src_root: Path, version: str) -> None:
    src_root.mkdir(parents=True, exist_ok=True)
    for sub in ("fki-ko", "xnu-ko"):
        sdir = BASE_ROOT / sub
        ddir = src_root / sub
        ddir.mkdir(parents=True, exist_ok=True)
        for item in sorted(sdir.iterdir()):
            if not item.is_file():
                continue
            if item.name.startswith(".") or item.name.endswith(".mod.c"):
                continue
            if item.suffix in (".c", ".h", ".S") or item.name == "Makefile":
                shutil.copy2(item, ddir / item.name)
                (ddir / item.name).chmod(0o644)

    abi_dst = src_root / "xnu-patches/include/linux64_abi.h"
    abi_dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(BASE_ROOT / "xnu-patches/include/linux64_abi.h", abi_dst)
    abi_dst.chmod(0o644)

    dkms_makefile = """# SPDX-License-Identifier: GPL-2.0-only
KDIR ?= /lib/modules/$(shell uname -r)/build
KCONFIG := $(firstword $(wildcard $(KDIR)/.config $(KDIR)/include/config/auto.conf))

ifneq ($(KCONFIG),)
  KCC := $(shell sed -n 's|^CONFIG_CC_VERSION_TEXT="*\\([^" ]*\\) .*|\\1|p' "$(KCONFIG)" 2>/dev/null)
  KCLANG := $(shell grep -qx 'CONFIG_CC_IS_CLANG=y' "$(KCONFIG)" 2>/dev/null && echo 1)
endif

ifneq ($(KCLANG),)
  ifneq ($(shell command -v clang 2>/dev/null),)
    KMAKE_CC := LLVM=1
  endif
else ifneq ($(KCC),)
  ifneq ($(shell command -v "$(KCC)" 2>/dev/null),)
    KMAKE_CC := CC="$(KCC)"
  endif
endif

.PHONY: all modules clean

all: modules

modules:
\t$(MAKE) -C "$(KDIR)" M="$(CURDIR)/fki-ko" $(KMAKE_CC) modules
\t$(MAKE) -C "$(KDIR)" M="$(CURDIR)/xnu-ko" KBUILD_EXTRA_SYMBOLS="$(CURDIR)/fki-ko/Module.symvers" $(KMAKE_CC) modules

clean:
\t$(MAKE) -C "$(KDIR)" M="$(CURDIR)/fki-ko" clean
\t$(MAKE) -C "$(KDIR)" M="$(CURDIR)/xnu-ko" clean
"""
    (src_root / "Makefile").write_text(dkms_makefile)
    (src_root / "Makefile").chmod(0o644)

    dkms_conf = f"""# SPDX-License-Identifier: GPL-2.0-only
PACKAGE_NAME="xnulinux"
PACKAGE_VERSION="{version}"
AUTOINSTALL="yes"
MAKE[0]="make -C ${{dkms_tree}}/${{PACKAGE_NAME}}/${{PACKAGE_VERSION}}/build KDIR=${{kernel_source_dir}} modules"
CLEAN="make -C ${{dkms_tree}}/${{PACKAGE_NAME}}/${{PACKAGE_VERSION}}/build KDIR=${{kernel_source_dir}} clean"
BUILT_MODULE_NAME[0]="fki"
BUILT_MODULE_LOCATION[0]="fki-ko"
DEST_MODULE_LOCATION[0]="/extra/xnulinux"
BUILT_MODULE_NAME[1]="xnu"
BUILT_MODULE_LOCATION[1]="xnu-ko"
DEST_MODULE_LOCATION[1]="/extra/xnulinux"
"""
    (src_root / "dkms.conf").write_text(dkms_conf)
    (src_root / "dkms.conf").chmod(0o644)


def stage_docs(doc_dir: Path, version: str) -> None:
    doc_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(BASE_ROOT / "LICENSE", doc_dir / "LICENSE")
    lic_dst = doc_dir / "LICENSES"
    lic_dst.mkdir(parents=True, exist_ok=True)
    for lic in LICENSE_FILES:
        shutil.copy2(BASE_ROOT / "LICENSES" / lic, lic_dst / lic)

    rev = "unknown"
    if (BASE_ROOT / ".git").exists():
        res = subprocess.run(["git", "-C", str(BASE_ROOT), "rev-parse", "HEAD"], capture_output=True, text=True)
        if res.returncode == 0 and res.stdout.strip():
            rev = res.stdout.strip()

    source_md = f"""<!-- SPDX-License-Identifier: GPL-2.0-only -->
# xnulinux x86_64 Package Source & License Inventory

- **Version**: `{version}`
- **Revision**: `{rev}`
- **Architecture**: `x86_64` (`amd64`)

## Included Components & Licenses

| Path | License | Notes |
|---|---|---|
| `/usr/src/xnulinux-{version}/fki-ko/` | `GPL-2.0-only` | Foreign Kernel Interface (`fki.ko`) DKMS source |
| `/usr/src/xnulinux-{version}/xnu-ko/` | `APSL-2.0` | Non-GPL XNU loader (`xnu.ko`) DKMS source; depends only on `fki_*` |
| `/usr/bin/xnulinux`, `/usr/libexec/xnulinux/` | `GPL-2.0-only` (`xnud`, CLI, scripts), `GPL-2.0-or-later` (`xm2v-*`) | Host runtime daemons and management tools |
| `/usr/share/xnulinux/kit/x86_64/` | `APSL-2.0` / `GPL-2.0-only` | Open-source `kernel.macho` + 13 native kext objects |
| `/usr/share/xnulinux/guest/x86_64/` | `GPL-2.0-or-later` / `MIT` / `GPL-2.0-only` | Open-source Metal, Audio, Clipboard, BlueTool, HostBar, APFS helper |

## Apple Software Notice

No Apple binaries (`BootKernelExtensions.kc`, `SystemKernelExtensions.kc`, Static
TrustCaches, macOS disk images, or `InstallAssistant.pkg`) are included in this
package. Run `xnulinux setup` to link `kc-x86_64.bin` and prepare a local disk
from your own macOS installation or Apple's Software Update downloads.
"""
    (doc_dir / "SOURCE.md").write_text(source_md)


def render_portable_install_sh(version: str) -> str:
    return f"""#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Install, inspect, or remove the xnulinux x86_64 distribution bundle.
# Supports staged packaging checks via --destdir DIR and --no-dkms.
set -euo pipefail

BUNDLE_DIR=$(cd "$(dirname "$0")" && pwd)
ROOTFS="$BUNDLE_DIR/rootfs"
VERSION="{version}"
DESTDIR="${{DESTDIR:-}}"
NO_DKMS=0
CMD=""

usage() {{
  cat <<USAGE
Usage: $0 {{install|uninstall|status}} [--destdir DIR] [--no-dkms]
USAGE
}}

while [ $# -gt 0 ]; do
  case "$1" in
    install|uninstall|status)
      [ -z "$CMD" ] || {{ usage >&2; exit 2; }}
      CMD="$1"
      shift
      ;;
    --destdir)
      [ $# -ge 2 ] || {{ usage >&2; exit 2; }}
      DESTDIR="$2"
      shift 2
      ;;
    --no-dkms)
      NO_DKMS=1
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "install.sh: unknown argument '$1'" >&2
      exit 2
      ;;
  esac
done

[ -n "$CMD" ] || CMD="install"
DESTDIR="${{DESTDIR%/}}"
[ "$DESTDIR" = "/" ] && DESTDIR=""

run_root() {{
  if [ -n "$DESTDIR" ] || [ "$(id -u)" -eq 0 ] || [ -n "${{NO_SUDO:-}}" ]; then
    "$@"
  else
    sudo "$@"
  fi
}}

do_install() {{
  [ -d "$ROOTFS/usr" ] || {{ echo "install.sh: missing rootfs in $BUNDLE_DIR" >&2; exit 1; }}
  if [ -z "$DESTDIR" ] && [ "$(uname -m)" != "x86_64" ]; then
    echo "install.sh: x86_64 Linux required" >&2
    exit 1
  fi
  run_root mkdir -p \
    "$DESTDIR/usr/bin" \
    "$DESTDIR/usr/libexec" \
    "$DESTDIR/usr/share/xnulinux" \
    "$DESTDIR/usr/share/doc" \
    "$DESTDIR/usr/src" \
    "$DESTDIR/var/lib/xnulinux" \
    "$DESTDIR/var/log/xnulinux" \
    "$DESTDIR/var/cache/xnulinux" \
    "$DESTDIR/lib/firmware/xnu" \
    "$DESTDIR/etc"

  run_root cp -a "$ROOTFS/usr/." "$DESTDIR/usr/"

  if [ -z "$DESTDIR" ] && [ "$NO_DKMS" != "1" ]; then
    local kver kdir
    kver=$(uname -r)
    kdir="/lib/modules/$kver/build"
    if command -v dkms >/dev/null 2>&1; then
      run_root dkms remove -m xnulinux -v "$VERSION" --all >/dev/null 2>&1 || true
      run_root dkms add -m xnulinux -v "$VERSION" || true
      if [ -d "$kdir" ]; then
        run_root dkms build -m xnulinux -v "$VERSION" -k "$kver" && \
          run_root dkms install -m xnulinux -v "$VERSION" -k "$kver"
      else
        echo "xnulinux: WARNING: missing kernel headers $kdir; install linux-headers-$kver and run 'sudo dkms autoinstall'" >&2
      fi
    elif [ -d "$kdir" ]; then
      local mod_dst="/lib/modules/$kver/extra/xnulinux"
      echo "=== dkms not found; compiling fki.ko + xnu.ko into $mod_dst ==="
      run_root make -s -C "$DESTDIR/usr/src/xnulinux-$VERSION" KDIR="$kdir" modules
      run_root mkdir -p "$mod_dst"
      run_root install -m 0644 "$DESTDIR/usr/src/xnulinux-$VERSION/fki-ko/fki.ko" "$mod_dst/fki.ko"
      run_root install -m 0644 "$DESTDIR/usr/src/xnulinux-$VERSION/xnu-ko/xnu.ko" "$mod_dst/xnu.ko"
      run_root depmod -a "$kver"
    else
      echo "xnulinux: WARNING: neither dkms nor $kdir present; kernel modules not compiled yet" >&2
    fi
  fi
  echo "Installed xnulinux $VERSION -> ${{DESTDIR:-/}} (next: xnulinux setup --fetch-apple)"
}}

do_uninstall() {{
  if [ -z "$DESTDIR" ]; then
    if command -v systemctl >/dev/null 2>&1 && [ -d /run/systemd/system ]; then
      run_root systemctl disable --now xnulinux.service >/dev/null 2>&1 || true
    fi
    if [ -d /sys/module/xnu ] && [ -x /usr/libexec/xnulinux/x86-boot.sh ]; then
      run_root /usr/libexec/xnulinux/x86-boot.sh stop >/dev/null 2>&1 || true
    fi
    if [ -x /usr/libexec/xnulinux/x86-direct-install.sh ] && \
       {{ [ -f /etc/grub.d/43_xnulinux_direct ] || [ -f /etc/systemd/system/xnulinux-direct.service ]; }}; then
      KEEP_PACKAGE_FILES=1 run_root /usr/libexec/xnulinux/x86-direct-install.sh remove >/dev/null 2>&1 || true
    fi
    if [ "$NO_DKMS" != "1" ] && command -v dkms >/dev/null 2>&1; then
      run_root dkms remove -m xnulinux -v "$VERSION" --all >/dev/null 2>&1 || true
    fi
    run_root rm -rf "/lib/modules/$(uname -r)/extra/xnulinux"
    run_root depmod -a "$(uname -r)" >/dev/null 2>&1 || true
  fi
  run_root rm -rf \
    "$DESTDIR/usr/bin/xnulinux" \
    "$DESTDIR/usr/libexec/xnulinux" \
    "$DESTDIR/usr/share/xnulinux" \
    "$DESTDIR/usr/src/xnulinux-$VERSION" \
    "$DESTDIR/usr/share/doc/xnulinux"
  echo "Uninstalled xnulinux $VERSION from ${{DESTDIR:-/}} (kept /var/lib/xnulinux, /etc, /lib/firmware/xnu)"
}}

do_status() {{
  local ok=1 p
  for p in \
    "$DESTDIR/usr/bin/xnulinux" \
    "$DESTDIR/usr/libexec/xnulinux/x86-boot.sh" \
    "$DESTDIR/usr/share/xnulinux/kit/x86_64/kit.json" \
    "$DESTDIR/usr/share/xnulinux/guest/x86_64/guest.json" \
    "$DESTDIR/usr/src/xnulinux-$VERSION/dkms.conf"; do
    if [ -e "$p" ]; then
      echo "  [OK]   $p"
    else
      echo "  [MISS] $p"
      ok=0
    fi
  done
  if [ -z "$DESTDIR" ] && command -v dkms >/dev/null 2>&1; then
    dkms status -m xnulinux || true
  fi
  [ "$ok" = "1" ]
}}

case "$CMD" in
  install)   do_install ;;
  uninstall) do_uninstall ;;
  status)    do_status ;;
esac
"""


def _detect_deb_pulse_dep(libexec_dir: Path) -> bool:
    for b in ("xnud", "xnu-audiod"):
        p = libexec_dir / b
        if p.is_file():
            with p.open("rb") as fh:
                magic = fh.read(4)
            if magic != b"\x7fELF":
                continue
            res = subprocess.run(["ldd", str(p)], capture_output=True, text=True)
            if res.returncode == 0 and "libpulse" in res.stdout:
                return True
    return False


def build_deb_package(
    stage_dir: Path,
    out_deb: Path,
    version: str,
    forbidden_strings: list[str],
) -> None:
    if not shutil.which("dpkg-deb"):
        raise SystemExit("x86-package-dist: missing 'dpkg-deb' (install dpkg)")

    with tempfile.TemporaryDirectory(prefix="xnulinux-deb-") as tmp_str:
        deb_root = Path(tmp_str) / "pkg"
        shutil.copytree(stage_dir, deb_root, symlinks=True)
        debian_dir = deb_root / "DEBIAN"
        debian_dir.mkdir(parents=True, exist_ok=True)

        total_bytes = sum(
            p.stat().st_size
            for p in deb_root.rglob("*")
            if p.is_file() and not p.is_symlink() and "DEBIAN" not in p.relative_to(deb_root).parts
        )
        installed_kb = max(1, total_bytes // 1024)

        depends = [
            "libc6 (>= 2.35)",
            "python3 (>= 3.10)",
            "dkms",
            "kmod",
            "binutils",
            "systemd",
            "iproute2",
            "libdrm2",
            "libasound2t64 | libasound2",
        ]
        if _detect_deb_pulse_dep(deb_root / "usr/libexec/xnulinux"):
            depends.append("libpulse0")

        recommends = [
            "dnsmasq-base | dnsmasq",
            "nftables | iptables",
            "hfsprogs",
            "python3-gi",
            "gir1.2-gtk-3.0",
            "mesa-vulkan-drivers",
            "wl-clipboard | xclip",
            "cpio",
        ]

        control_txt = (
            "Package: xnulinux\n"
            f"Version: {version}\n"
            "Section: misc\n"
            "Priority: optional\n"
            "Architecture: amd64\n"
            "Maintainer: xnulinux contributors <noreply@example.com>\n"
            f"Installed-Size: {installed_kb}\n"
            f"Depends: {', '.join(depends)}\n"
            f"Recommends: {', '.join(recommends)}\n"
            "Suggests: qemu-system-x86\n"
            "Description: Run Intel macOS userspace natively on x86_64 Linux\n"
            " Builds XNU (APSL-2.0) and FKI (GPL-2.0-only) on the host via DKMS and\n"
            " links Apple's user-provided macOS 26.x kernel extensions and rootfs locally.\n"
        )
        (debian_dir / "control").write_text(control_txt)
        (debian_dir / "control").chmod(0o644)

        postinst_txt = f"""#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
set -e
mkdir -p /var/lib/xnulinux /var/log/xnulinux /var/cache/xnulinux /lib/firmware/xnu
if [ "$1" = "configure" ] && command -v dkms >/dev/null 2>&1; then
  dkms add -m xnulinux -v "{version}" >/dev/null 2>&1 || true
  kver=$(uname -r)
  if [ -d "/lib/modules/$kver/build" ]; then
    dkms build -m xnulinux -v "{version}" -k "$kver" && \\
      dkms install -m xnulinux -v "{version}" -k "$kver" || \\
      echo "xnulinux: WARNING: DKMS build failed for $kver (run: sudo dkms autoinstall)" >&2
  else
    echo "xnulinux: kernel headers missing for $kver; install linux-headers-$kver and run: sudo dkms autoinstall" >&2
  fi
fi
exit 0
"""
        (debian_dir / "postinst").write_text(postinst_txt)
        (debian_dir / "postinst").chmod(0o755)

        prerm_txt = f"""#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
set -e
case "$1" in
  remove)
    if command -v systemctl >/dev/null 2>&1 && [ -d /run/systemd/system ]; then
      systemctl disable --now xnulinux.service >/dev/null 2>&1 || true
    fi
    if [ -d /sys/module/xnu ] && [ -x /usr/libexec/xnulinux/x86-boot.sh ]; then
      /usr/libexec/xnulinux/x86-boot.sh stop >/dev/null 2>&1 || true
    fi
    if [ -x /usr/libexec/xnulinux/x86-direct-install.sh ] && \\
       {{ [ -f /etc/grub.d/43_xnulinux_direct ] || [ -f /etc/systemd/system/xnulinux-direct.service ]; }}; then
      KEEP_PACKAGE_FILES=1 /usr/libexec/xnulinux/x86-direct-install.sh remove >/dev/null 2>&1 || true
    fi
    if command -v dkms >/dev/null 2>&1; then
      dkms remove -m xnulinux -v "{version}" --all >/dev/null 2>&1 || true
    fi
    ;;
  upgrade|deconfigure)
    if command -v dkms >/dev/null 2>&1; then
      dkms remove -m xnulinux -v "{version}" --all >/dev/null 2>&1 || true
    fi
    ;;
esac
exit 0
"""
        (debian_dir / "prerm").write_text(prerm_txt)
        (debian_dir / "prerm").chmod(0o755)

        md5_lines: list[str] = []
        for p in sorted(deb_root.rglob("*")):
            if not p.is_file() or p.is_symlink():
                continue
            rel = p.relative_to(deb_root).as_posix()
            if rel.startswith("DEBIAN/"):
                continue
            md5_lines.append(f"{_md5(p)}  {rel}")
        (debian_dir / "md5sums").write_text("\n".join(md5_lines) + "\n")
        (debian_dir / "md5sums").chmod(0o644)

        audit_staging_tree(deb_root, forbidden_strings=forbidden_strings)
        tmp_deb = out_deb.with_name(out_deb.name + ".tmp")
        subprocess.run(
            ["dpkg-deb", "--root-owner-group", "-Zxz", "--build", str(deb_root), str(tmp_deb)],
            check=True,
        )
        os.replace(tmp_deb, out_deb)


def build_tar_bundle(
    stage_dir: Path,
    out_tar: Path,
    version: str,
    forbidden_strings: list[str],
) -> None:
    if not shutil.which("zstd"):
        raise SystemExit("x86-package-dist: missing 'zstd'")
    bundle_name = f"xnulinux-{version}-x86_64"
    with tempfile.TemporaryDirectory(prefix="xnulinux-tar-") as tmp_str:
        bdir = Path(tmp_str) / bundle_name
        shutil.copytree(stage_dir, bdir / "rootfs", symlinks=True)

        inst_sh = bdir / "install.sh"
        inst_sh.write_text(render_portable_install_sh(version))
        inst_sh.chmod(0o755)

        readme = f"""xnulinux {version} (x86_64 portable Linux bundle)
================================================

1. Install (builds DKMS modules fki.ko + xnu.ko on the host):
     sudo ./install.sh install

2. Prepare macOS disk + linked kernel collection:
     xnulinux setup --fetch-apple
   Or with an existing local installer or APFS disk:
     xnulinux setup --pkg /path/to/InstallAssistant.pkg
     xnulinux setup --apfs /path/to/macos26-root.apfs

3. Check host readiness and start macOS:
     xnulinux status
     xnulinux start --open-viewer

4. Uninstall:
     sudo ./install.sh uninstall
"""
        (bdir / "README-INSTALL.txt").write_text(readme)
        (bdir / "README-INSTALL.txt").chmod(0o644)

        audit_staging_tree(bdir / "rootfs", forbidden_strings=forbidden_strings)

        tmp_tar = out_tar.with_name(out_tar.name + ".tmp")
        cmd = (
            f"tar --numeric-owner --owner=0 --group=0 -C {shlex.quote(tmp_str)} -cf - {shlex.quote(bundle_name)} "
            f"| zstd -T0 -19 -q -f -o {shlex.quote(str(tmp_tar))}"
        )
        subprocess.run(["bash", "-euo", "pipefail", "-c", cmd], check=True)
        os.replace(tmp_tar, out_tar)


def stage_distribution_tree(stage_dir: Path, args: argparse.Namespace) -> None:
    usr = stage_dir / "usr"
    bin_dir = usr / "bin"
    libexec_dir = usr / "libexec/xnulinux"
    kit_dst = usr / "share/xnulinux/kit/x86_64"
    guest_dst = usr / "share/xnulinux/guest/x86_64"
    src_dst = usr / "src" / f"xnulinux-{args.version}"
    doc_dst = usr / "share/doc/xnulinux"

    bin_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(BASE_ROOT / "scripts/xnulinux", bin_dir / "xnulinux")
    (bin_dir / "xnulinux").chmod(0o755)

    libexec_dir.mkdir(parents=True, exist_ok=True)
    for src_rel, dst_name, mode in HOST_SCRIPT_FILES:
        src_p = BASE_ROOT / src_rel
        if not src_p.is_file():
            raise SystemExit(f"x86-package-dist: missing {src_p}")
        dst_p = libexec_dir / dst_name
        shutil.copy2(src_p, dst_p)
        dst_p.chmod(mode)

    build_host_binaries(libexec_dir, Path(args.host_bins_dir) if args.host_bins_dir else None)

    if args.kit_dir:
        src_kit = Path(args.kit_dir).resolve()
        if not (src_kit / "kit.json").is_file():
            raise SystemExit(f"x86-package-dist: --kit-dir lacks kit.json: {src_kit}")
        kit_dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copytree(src_kit, kit_dst, symlinks=True)

    pkg_cmd = [
        sys.executable,
        str(BASE_ROOT / "scripts/x86-kit.py"),
        "package",
        "--kit-dir", str(kit_dst),
        "--guest-dir", str(guest_dst),
        "--kernel", str(Path(args.kernel).resolve()),
        "--native-dir", str(Path(args.native_dir).resolve()),
        "--guest-src", str(Path(args.guest_src).resolve()),
    ]
    if args.boot_kc:
        pkg_cmd.extend(["--boot-kc", str(Path(args.boot_kc).resolve())])
    if args.sys_kc:
        pkg_cmd.extend(["--sys-kc", str(Path(args.sys_kc).resolve())])
    if args.pkg_url is not None:
        pkg_cmd.extend(["--pkg-url", args.pkg_url])

    if not args.kit_dir:
        subprocess.run(pkg_cmd, check=True)
    else:
        # Stage and verify guest artifacts using x86-kit.py helper even when --kit-dir was prebuilt.
        import importlib.util

        spec = importlib.util.spec_from_file_location("x86_kit_pkg", BASE_ROOT / "scripts/x86-kit.py")
        assert spec and spec.loader
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        mod._stage_guest_artifacts(Path(args.guest_src).resolve(), guest_dst)

    stage_dkms_source(src_dst, args.version)
    stage_docs(doc_dst, args.version)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Package clean-room xnulinux x86_64 distributions (.deb and .tar.zst).")
    ap.add_argument("--version", default=DEFAULT_VERSION)
    ap.add_argument("--out-dir", default=str(BASE_ROOT / "build/dist"))
    ap.add_argument("--format", choices=("all", "deb", "tar"), default="all")
    ap.add_argument("--kit-dir", default=None, help="Optional prebuilt open-source kit directory")
    ap.add_argument("--kernel", default=str(BASE_ROOT / "build/xnu-x86_64/obj/kernel.development"))
    ap.add_argument("--native-dir", default=str(BASE_ROOT / "build/macos26-intel/native-kexts"))
    ap.add_argument("--guest-src", default=str(BASE_ROOT / "build/macos26-intel"))
    ap.add_argument("--boot-kc", default=None, help="Optional Apple BootKernelExtensions.kc (SHA-256 only, never copied)")
    ap.add_argument("--sys-kc", default=None, help="Optional Apple SystemKernelExtensions.kc (SHA-256 only, never copied)")
    ap.add_argument("--pkg-url", default=None, help="Override pinned InstallAssistant.pkg URL in kit.json")
    ap.add_argument("--host-bins-dir", default=None, help="Use prebuilt host ELFs (for testing)")
    args = ap.parse_args(argv)
    args.version = normalize_package_version(args.version)

    out_dir = Path(args.out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    forbidden_strings = list(
        dict.fromkeys([str(BASE_ROOT), str(Path.home()), f"/home/{os.environ.get('USER', '')}"])
    )
    forbidden_strings = [s for s in forbidden_strings if s and s != "/home/"]

    with tempfile.TemporaryDirectory(prefix="xnulinux-stage-") as stage_tmp:
        stage_dir = Path(stage_tmp) / "stage"
        stage_distribution_tree(stage_dir, args)
        stats = audit_staging_tree(stage_dir, forbidden_strings=forbidden_strings)
        print(
            f"x86-package-dist: compliance audit passed "
            f"({stats['files']} files, {stats['macho']} Mach-O in allowlist, {stats['elf']} ELF)"
        )

        emitted: list[Path] = []
        if args.format in ("all", "deb"):
            deb_path = out_dir / f"xnulinux_{args.version}_amd64.deb"
            build_deb_package(stage_dir, deb_path, args.version, forbidden_strings)
            emitted.append(deb_path)
            print(f"x86-package-dist: wrote {deb_path} ({deb_path.stat().st_size // (1 << 20)} MiB)")

        if args.format in ("all", "tar"):
            tar_path = out_dir / f"xnulinux-{args.version}-x86_64.tar.zst"
            build_tar_bundle(stage_dir, tar_path, args.version, forbidden_strings)
            emitted.append(tar_path)
            print(f"x86-package-dist: wrote {tar_path} ({tar_path.stat().st_size // (1 << 20)} MiB)")

    sums_path = out_dir / "SHA256SUMS"
    existing_sums: dict[str, str] = {}
    if sums_path.is_file():
        for ln in sums_path.read_text().splitlines():
            parts = ln.split(None, 1)
            if len(parts) == 2:
                existing_sums[parts[1].strip()] = parts[0].strip()
    for p in emitted:
        existing_sums[p.name] = _sha256(p)
    lines = [f"{existing_sums[k]}  {k}" for k in sorted(existing_sums)]
    sums_tmp = sums_path.with_name("SHA256SUMS.tmp")
    sums_tmp.write_text("\n".join(lines) + "\n")
    os.replace(sums_tmp, sums_path)
    print(f"x86-package-dist: updated {sums_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
