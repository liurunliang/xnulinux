#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Shared host kernel-module resolution and HFS+ tool helpers for x86_64 scripts."""

from __future__ import annotations

import gzip
import lzma
import os
from pathlib import Path
import shutil
import subprocess
from typing import Iterable


def normalize_mod_name(name_or_path: str) -> str:
    """Normalize kernel module filename or name (hyphens -> underscores, strip .ko.*)."""
    base = os.path.basename(name_or_path)
    for suf in (".ko.zst", ".ko.xz", ".ko.gz", ".ko"):
        if base.endswith(suf):
            base = base[: -len(suf)]
            break
    return base.replace("-", "_")


def decompress_ko_bytes(path: Path) -> bytes:
    """Read a Linux kernel module (.ko, .ko.xz, .ko.gz, .ko.zst) as raw ELF bytes."""
    name = path.name
    if name.endswith(".ko"):
        return path.read_bytes()
    if name.endswith(".ko.xz"):
        return lzma.decompress(path.read_bytes())
    if name.endswith(".ko.gz"):
        return gzip.decompress(path.read_bytes())
    if name.endswith(".ko.zst"):
        try:
            import zstandard  # type: ignore

            return zstandard.ZstdDecompressor().decompress(path.read_bytes())
        except ImportError:
            zstd = shutil.which("zstd", path=os.environ.get("PATH", "") + ":/usr/bin:/bin")
            if not zstd:
                raise RuntimeError(f"cannot decompress {path}: install zstd or python3-zstandard")
            return subprocess.check_output([zstd, "-dc", str(path)])
    raise RuntimeError(f"unsupported kernel module format: {path}")


def _parse_modules_builtin(builtin_path: Path) -> set[str]:
    builtins: set[str] = set()
    if not builtin_path.is_file():
        return builtins
    for line in builtin_path.read_text(errors="replace").splitlines():
        line = line.strip()
        if line:
            builtins.add(normalize_mod_name(line))
    return builtins


def resolve_kernel_modules(
    wanted: Iterable[str],
    kver: str | None = None,
    mod_root: Path = Path("/lib/modules"),
) -> list[tuple[str, bytes]]:
    """Resolve wanted kernel modules and their dependencies into [(name.ko, bytes), ...].

    Skips modules already built into the kernel (modules.builtin) and resolves
    transitive dependencies from modules.dep in topological load order (deps first).
    """
    kver = kver or os.uname().release
    kdir = mod_root / kver
    builtins = _parse_modules_builtin(kdir / "modules.builtin")

    dep_file = kdir / "modules.dep"
    if not dep_file.is_file():
        raise RuntimeError(f"missing {dep_file} (install kernel modules for {kver})")

    deps_of: dict[str, list[str]] = {}
    by_norm: dict[str, str] = {}
    for line in dep_file.read_text(errors="replace").splitlines():
        line = line.strip()
        if not line or ":" not in line:
            continue
        lhs, rhs = line.split(":", 1)
        lhs = lhs.strip()
        norm = normalize_mod_name(lhs)
        by_norm[norm] = lhs
        deps_of[lhs] = [d for d in rhs.split() if d]

    ordered: list[str] = []
    seen: set[str] = set()

    def visit(mod_rel: str) -> None:
        if mod_rel in seen:
            return
        seen.add(mod_rel)
        for dep in deps_of.get(mod_rel, []):
            visit(dep)
        ordered.append(mod_rel)

    for w in wanted:
        norm = normalize_mod_name(w)
        if norm in builtins:
            continue
        rel = by_norm.get(norm)
        if not rel:
            raise RuntimeError(
                f"kernel module '{w}' not found in {dep_file} or {kdir / 'modules.builtin'}"
            )
        visit(rel)

    out: list[tuple[str, bytes]] = []
    seen_out: set[str] = set()
    for rel in ordered:
        if normalize_mod_name(rel) in builtins:
            continue
        src = kdir / rel
        if not src.is_file():
            raise RuntimeError(f"missing kernel module file listed in modules.dep: {src}")
        base = src.name
        for suf in (".xz", ".zst", ".gz"):
            if base.endswith(suf):
                base = base[: -len(suf)]
                break
        if base not in seen_out:
            seen_out.add(base)
            out.append((base, decompress_ko_bytes(src)))
    return out


def stage_kernel_modules(
    wanted: Iterable[str],
    dest_dir: Path,
    kver: str | None = None,
    mod_root: Path = Path("/lib/modules"),
) -> list[str]:
    """Decompress wanted kernel modules (+ deps) into dest_dir and return filenames in load order."""
    dest_dir.mkdir(parents=True, exist_ok=True)
    mods = resolve_kernel_modules(wanted, kver=kver, mod_root=mod_root)
    names: list[str] = []
    for fname, raw in mods:
        (dest_dir / fname).write_bytes(raw)
        names.append(fname)
    return names


def _find_installed_single_ko(
    name: str,
    kver: str,
    mod_root: Path,
    repo_root: Path | None,
) -> Path | None:
    search_dirs = [
        mod_root / kver / "extra/xnulinux",
        mod_root / kver / "updates/dkms",
        mod_root / kver / "updates",
        mod_root / kver / "extra",
    ]
    for d in search_dirs:
        for suf in (".ko", ".ko.xz", ".ko.zst", ".ko.gz"):
            cand = d / f"{name}{suf}"
            if cand.is_file():
                return cand
    modinfo = shutil.which("modinfo", path=os.environ.get("PATH", "") + ":/usr/sbin:/sbin")
    if modinfo:
        res = subprocess.run([modinfo, "-k", kver, "-n", name], capture_output=True, text=True)
        if res.returncode == 0:
            p = Path(res.stdout.strip())
            if p.is_file():
                return p
    if repo_root is not None:
        cand = repo_root / f"{name}-ko" / f"{name}.ko"
        if cand.is_file():
            return cand
    return None


def find_installed_fki_xnu_ko(
    kver: str | None = None,
    mod_root: Path = Path("/lib/modules"),
    repo_root: Path | None = None,
) -> tuple[bytes, bytes] | None:
    """Locate installed fki and xnu modules for kver and return raw (fki_bytes, xnu_bytes) or None."""
    kver = kver or os.uname().release
    fki_p = _find_installed_single_ko("fki", kver, mod_root, repo_root)
    xnu_p = _find_installed_single_ko("xnu", kver, mod_root, repo_root)
    if not fki_p or not xnu_p:
        return None
    return decompress_ko_bytes(fki_p), decompress_ko_bytes(xnu_p)


def find_hfs_tool(name: str, repo_root: Path | None = None) -> str:
    """Locate mkfs.hfsplus or fsck.hfsplus across PATH, libexec dirs, and build/tools."""
    candidates: list[Path] = []
    if repo_root is not None:
        candidates.append(repo_root / "build/tools/root/usr/sbin" / name)
    for d in ("/usr/libexec/xnulinux", "/usr/local/libexec/xnulinux"):
        candidates.append(Path(d) / name)
    for c in candidates:
        if c.is_file() and os.access(c, os.X_OK):
            return str(c)
    search_path = os.environ.get("PATH", "") + ":/usr/local/sbin:/usr/local/bin:/usr/sbin:/sbin"
    return shutil.which(name, path=search_path) or ""


def can_loop_mount_hfsplus() -> bool:
    """Return True if root can loop-mount an HFS+ disk image directly without QEMU."""
    if os.geteuid() != 0:
        return False
    if not Path("/dev/loop-control").exists():
        return False
    fs_text = ""
    try:
        fs_text = Path("/proc/filesystems").read_text(errors="replace")
    except OSError:
        return False
    if "hfsplus" in fs_text.split():
        return True
    modprobe = shutil.which("modprobe", path=os.environ.get("PATH", "") + ":/usr/sbin:/sbin")
    if not modprobe:
        return False
    res = subprocess.run([modprobe, "hfsplus"], capture_output=True)
    return res.returncode == 0
