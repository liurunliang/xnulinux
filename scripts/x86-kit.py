#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Package, link, and extract Apple components for the open-source x86_64 xnulinux kit.

Subcommands:
  package       Bundle source-built kernel.macho, 13 native kext objects, and kit.json
                (plus optionally verify/stage open-source macOS guest binaries)
  link          Verify Apple Boot/System KCs against kit.json and link kc-x86_64.bin
  extract-apfs  Extract BootKernelExtensions.kc, SystemKernelExtensions.kc (and Preboot
                StaticTrustCache when present) from a local APFS disk image or partition
"""

from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import zlib

SCRIPT_DIR = Path(__file__).resolve().parent
BASE_ROOT = SCRIPT_DIR.parent if SCRIPT_DIR.name == "scripts" else SCRIPT_DIR

DEFAULT_MACOS_VERSION = "26.7.3"
DEFAULT_MACOS_BUILD = "25G342"
DEFAULT_BOOT_KC_SHA256 = "9bb053cf695957c13ce4b5497490b1f24ab69fea1cdeed57138580a8235ba840"
DEFAULT_SYS_KC_SHA256 = "b4b618bfb835fc761cf59f00904e4ef865a0d2a6dad3cd76dd827f91c1d8b5a7"
DEFAULT_PKG_PRODUCT_ID = "142-54128"
DEFAULT_PKG_SIZE = 18388869343
DEFAULT_PKG_URL = (
    "https://swcdn.apple.com/content/downloads/02/21/142-54128-A_OWMUBNYT6S/"
    "xlorkwl2msc8dgn34ayr8dk2jm8xka68z3/InstallAssistant.pkg"
)
DEFAULT_PKG_INTEGRITY_URL = DEFAULT_PKG_URL + ".integrityDataV1"

MACOS_DEFAULTS = {
    "26": {
        "macos_version": DEFAULT_MACOS_VERSION,
        "macos_build": DEFAULT_MACOS_BUILD,
        "boot_kc_sha256": DEFAULT_BOOT_KC_SHA256,
        "sys_kc_sha256": DEFAULT_SYS_KC_SHA256,
        "pkg_product_id": DEFAULT_PKG_PRODUCT_ID,
        "pkg_size": DEFAULT_PKG_SIZE,
        "pkg_url": DEFAULT_PKG_URL,
        "pkg_integrity_url": DEFAULT_PKG_INTEGRITY_URL,
        "kernel": "build/xnu-x86_64/obj/kernel.development",
        "intel_dir": "build/macos26-intel",
    },
    "15": {
        "macos_version": "15.8.3",
        "macos_build": "24H241",
        "boot_kc_sha256": "de0a024929af4cb287b0933a8ef854e137b08d7fdb1c2c3fe1d1348904dbeb9c",
        "sys_kc_sha256": "ad52d32857cefb2d6a8d6604f34953f5aac08db257fb5a709059f57b1dd0c974",
        "pkg_product_id": "142-54123",
        "pkg_size": 15667278673,
        "pkg_url": (
            "https://swcdn.apple.com/content/downloads/35/30/142-54123-A_L1FDSOKH17/"
            "4v632s6ip8ranyhu7hc09akv6d5239x9tq/InstallAssistant.pkg"
        ),
        "pkg_integrity_url": (
            "https://swcdn.apple.com/content/downloads/35/30/142-54123-A_L1FDSOKH17/"
            "4v632s6ip8ranyhu7hc09akv6d5239x9tq/InstallAssistant.pkg.integrityDataV1"
        ),
        "kernel": "build/xnu-x86_64-15/obj/DEVELOPMENT_X86_64/kernel.development",
        "intel_dir": "build/macos15-intel",
    },
}

NATIVE_KEXT_SPECS = [
    ("XnuBus", "kexts/XnuBus/XnuBus.json"),
    ("XnuDisk", "kexts/XnuDisk/XnuDisk.json"),
    ("XnuEthernet", "kexts/XnuEthernet/XnuEthernet.json"),
    ("XnuInput", "kexts/XnuInput/XnuInput.json"),
    ("XnuFramebuffer", "kexts/XnuFramebuffer/XnuFramebuffer.json"),
    ("XnuDrm", "kexts/XnuDrm/XnuDrm.json"),
    ("XnuCpuMetal", "kexts/XnuCpuMetal/x86_64/XnuCpuMetal.json"),
    ("XnuSmcNub", "kexts/XnuSmcNub/XnuSmcNub.json"),
    ("XnuAudio", "kexts/XnuAudio/XnuAudio.json"),
    ("XnuPower", "kexts/XnuPower/XnuPower.json"),
    ("XnuClipboard", "kexts/XnuClipboard/XnuClipboard.json"),
    ("XnuChan", "kexts/XnuChan/x86_64/XnuChan.json"),
    ("XnuWifi", "kexts/XnuWifi/XnuWifi.json"),
]

GUEST_TRUSTCACHE_TARGETS = (
    "XnuCpuMetal.bundle",
    "XnuAudio.driver",
    "XnuHostBar.app",
    "xnu-clip-agent",
    "xnu-bluetool",
)
GUEST_HELPER_NAME = "xnu-apfs-helper"

MH_MAGIC_64 = 0xFEEDFACF
CPU_TYPE_X86_64 = 0x01000007
MH_EXECUTE = 2


def _find_script(name: str) -> Path:
    for cand in (SCRIPT_DIR / name, BASE_ROOT / "scripts" / name, Path("/usr/libexec/xnulinux") / name):
        if cand.is_file():
            return cand
    raise RuntimeError(f"x86-kit: missing helper script {name}")


def _load_mod(name: str, script_filename: str):
    path = _find_script(script_filename)
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = mod
    spec.loader.exec_module(mod)
    return mod


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        while True:
            chunk = fh.read(4 << 20)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def _verify_x86_kernel_macho(kernel_path: Path) -> None:
    with kernel_path.open("rb") as fh:
        hdr = fh.read(32)
    if len(hdr) < 32:
        raise SystemExit(f"x86-kit: kernel Mach-O too small: {kernel_path}")
    magic, cputype, _cpusub, filetype = struct.unpack_from("<IiII", hdr, 0)
    if magic != MH_MAGIC_64 or cputype != CPU_TYPE_X86_64 or filetype != MH_EXECUTE:
        raise SystemExit(
            f"x86-kit: {kernel_path} is not an x86_64 MH_EXECUTE kernel "
            f"(magic=0x{magic:x}, cputype=0x{cputype:x}, filetype={filetype})"
        )


def _resolve_kc_sha256(
    explicit_sha: str | None,
    explicit_kc: str | None,
    flag_name: str,
    default_local_kc: Path,
    macos_build: str,
    pinned_default_sha: str,
    pinned_build: str = DEFAULT_MACOS_BUILD,
) -> str:
    if explicit_sha:
        return explicit_sha.strip()
    if explicit_kc:
        p = Path(explicit_kc)
        if not p.is_file():
            raise SystemExit(f"x86-kit: {flag_name} not found: {p}")
        return sha256_file(p)
    if default_local_kc.is_file():
        return sha256_file(default_local_kc)
    if macos_build == pinned_build:
        return pinned_default_sha
    return ""


def _git_rev() -> str:
    if not (BASE_ROOT / ".git").exists():
        return "unknown"
    res = subprocess.run(
        ["git", "-C", str(BASE_ROOT), "rev-parse", "HEAD"],
        capture_output=True,
        text=True,
    )
    return res.stdout.strip() if res.returncode == 0 and res.stdout.strip() else "unknown"


def _stage_guest_artifacts(guest_src: Path, guest_dir: Path) -> None:
    tc_mod = _load_mod("x86_trustcache", "x86-trustcache.py")
    if guest_dir.exists():
        shutil.rmtree(guest_dir)
    guest_dir.mkdir(parents=True, exist_ok=True)

    staged_tc_targets: list[str] = []
    for name in GUEST_TRUSTCACHE_TARGETS:
        src = guest_src / name
        if not src.exists():
            raise SystemExit(f"x86-kit: missing guest artifact {src} (run scripts/x86-build-metal-bundle.sh)")
        dst = guest_dir / name
        if src.is_dir():
            shutil.copytree(src, dst, symlinks=True)
        else:
            shutil.copy2(src, dst)
        for mf in tc_mod.discover_macho_files([dst]):
            sigs = tc_mod.parse_macho_code_signatures(mf.read_bytes(), path=mf, verify_pages=True)
            if not sigs or not all(s.pages_verified and s.has_cms_slot for s in sigs):
                raise SystemExit(
                    f"x86-kit: guest binary {mf} lacks valid Apple-compatible ad-hoc CMS signature"
                )
        staged_tc_targets.append(name)

    helper_src = guest_src / GUEST_HELPER_NAME
    if not helper_src.is_file():
        raise SystemExit(
            f"x86-kit: missing {helper_src} (rebuild with scripts/x86-build-metal-bundle.sh)"
        )
    helper_dst = guest_dir / GUEST_HELPER_NAME
    shutil.copy2(helper_src, helper_dst)
    hsigs = tc_mod.parse_macho_code_signatures(helper_dst.read_bytes(), path=helper_dst, verify_pages=True)
    if not hsigs or not hsigs[0].pages_verified or not hsigs[0].has_entitlements:
        raise SystemExit(f"x86-kit: {helper_dst} lacks verified entitlements signature")

    (guest_dir / "guest.json").write_text(
        json.dumps(
            {
                "arch": "x86_64",
                "trustcache_targets": staged_tc_targets,
                "apfs_helper": GUEST_HELPER_NAME,
            },
            indent=2,
        )
        + "\n"
    )
    print(f"x86-kit: staged {len(staged_tc_targets)} guest artifacts + {GUEST_HELPER_NAME} -> {guest_dir}")


def cmd_package(args: argparse.Namespace) -> int:
    kclink_mod = _load_mod("x86_kclink", "x86-kclink.py")
    prof = MACOS_DEFAULTS[getattr(args, "macos", "26")]
    intel_dir = BASE_ROOT / prof["intel_dir"]

    kernel_src = Path(args.kernel or (BASE_ROOT / prof["kernel"])).resolve()
    native_dir = Path(args.native_dir or (intel_dir / "native-kexts")).resolve()
    guest_src_path = Path(args.guest_src or intel_dir).resolve()
    macos_version = args.macos_version or prof["macos_version"]
    macos_build = args.macos_build or prof["macos_build"]
    kit_dir = Path(args.kit_dir).resolve()

    if not kernel_src.is_file():
        raise SystemExit(f"x86-kit: kernel not found: {kernel_src}")
    _verify_x86_kernel_macho(kernel_src)

    tmp_kit = kit_dir.parent / f".{kit_dir.name}.tmp.{os.getpid()}"
    if tmp_kit.exists():
        shutil.rmtree(tmp_kit)
    (tmp_kit / "kexts").mkdir(parents=True, exist_ok=True)
    shutil.copy2(kernel_src, tmp_kit / "kernel.macho")

    native_specs_rel: list[str] = []
    for name, rel_spec in NATIVE_KEXT_SPECS:
        spec_src = BASE_ROOT / rel_spec
        if not spec_src.is_file():
            raise SystemExit(f"x86-kit: missing kext spec {spec_src}")
        objs_json = native_dir / name / "objects.json"
        if not objs_json.is_file():
            raise SystemExit(f"x86-kit: missing {objs_json} (run scripts/x86-build-kexts.py)")

        spec = json.loads(spec_src.read_text())
        raw_objs = json.loads(objs_json.read_text())
        kdir = tmp_kit / "kexts" / name
        kdir.mkdir(parents=True, exist_ok=True)

        rel_objs: list[str] = []
        seen_names: set[str] = set()
        for raw_obj in raw_objs:
            op = Path(raw_obj)
            if not op.is_absolute():
                op = objs_json.parent / op
            if not op.is_file():
                raise SystemExit(f"x86-kit: missing compiled object {op} for {name}")
            if op.name in seen_names:
                raise SystemExit(f"x86-kit: duplicate object basename {op.name} in {name}")
            seen_names.add(op.name)
            shutil.copy2(op, kdir / op.name)
            rel_objs.append(op.name)

        (kdir / "objects.json").write_text(json.dumps(rel_objs, indent=1) + "\n")
        spec["objects"] = f"kexts/{name}/objects.json"
        (kdir / f"{name}.json").write_text(json.dumps(spec, indent=2) + "\n")
        native_specs_rel.append(f"kexts/{name}/{name}.json")

    boot_sha = _resolve_kc_sha256(
        args.boot_kc_sha256,
        args.boot_kc,
        "--boot-kc",
        intel_dir / "BootKernelExtensions.kc",
        macos_build,
        prof["boot_kc_sha256"],
        pinned_build=prof["macos_build"],
    )
    sys_sha = _resolve_kc_sha256(
        args.sys_kc_sha256,
        args.sys_kc,
        "--sys-kc",
        intel_dir / "SystemKernelExtensions.kc",
        macos_build,
        prof["sys_kc_sha256"],
        pinned_build=prof["macos_build"],
    )

    is_pinned = macos_build == prof["macos_build"]
    kit_meta = {
        "format": 1,
        "arch": "x86_64",
        "macos_major": getattr(args, "macos", "26"),
        "macos_version": macos_version,
        "macos_build": macos_build,
        "pkg_product_id": prof["pkg_product_id"] if is_pinned else "",
        "pkg_size": prof["pkg_size"] if is_pinned else 0,
        "pkg_url": args.pkg_url if args.pkg_url is not None else (
            prof["pkg_url"] if is_pinned else ""
        ),
        "pkg_integrity_url": args.pkg_integrity_url if args.pkg_integrity_url is not None else (
            prof["pkg_integrity_url"] if is_pinned else ""
        ),
        "boot_kc_sha256": boot_sha,
        "sys_kc_sha256": sys_sha,
        "xnulinux_rev": _git_rev(),
        "keep": list(kclink_mod.DEFAULT_KEEP),
        "native": native_specs_rel,
    }
    (tmp_kit / "kit.json").write_text(json.dumps(kit_meta, indent=2) + "\n")

    if kit_dir.exists():
        if not (kit_dir / "kit.json").is_file() and any(kit_dir.iterdir()):
            shutil.rmtree(tmp_kit)
            raise SystemExit(f"x86-kit: refusing to replace non-kit directory {kit_dir}")
        shutil.rmtree(kit_dir)
    kit_dir.parent.mkdir(parents=True, exist_ok=True)
    os.replace(tmp_kit, kit_dir)
    print(f"x86-kit: packaged kernel.macho + {len(native_specs_rel)} native kexts -> {kit_dir}")

    if args.guest_dir:
        _stage_guest_artifacts(guest_src_path, Path(args.guest_dir).resolve())
    return 0


def cmd_link(args: argparse.Namespace) -> int:
    if not shutil.which("objdump"):
        raise SystemExit("x86-kit: missing 'objdump' (install binutils)")

    kit_dir = Path(args.kit_dir).resolve()
    kit_json = kit_dir / "kit.json"
    if not kit_json.is_file():
        raise SystemExit(f"x86-kit: missing {kit_json}")
    meta = json.loads(kit_json.read_text())

    kernel_path = kit_dir / "kernel.macho"
    boot_kc = Path(args.boot_kc).resolve()
    sys_kc = Path(args.sys_kc).resolve()
    out_path = Path(args.out).resolve()

    for label, p in (("kernel.macho", kernel_path), ("BootKernelExtensions.kc", boot_kc), ("SystemKernelExtensions.kc", sys_kc)):
        if not p.is_file():
            raise SystemExit(f"x86-kit: missing {label}: {p}")

    if not args.allow_kc_mismatch:
        want_boot = meta.get("boot_kc_sha256") or ""
        want_sys = meta.get("sys_kc_sha256") or ""
        if want_boot:
            have_boot = sha256_file(boot_kc)
            if have_boot != want_boot:
                raise SystemExit(
                    f"x86-kit: BootKernelExtensions.kc SHA-256 mismatch (got {have_boot}, kit expects {want_boot} for macOS {meta.get('macos_version')} {meta.get('macos_build')})"
                )
        if want_sys:
            have_sys = sha256_file(sys_kc)
            if have_sys != want_sys:
                raise SystemExit(
                    f"x86-kit: SystemKernelExtensions.kc SHA-256 mismatch (got {have_sys}, kit expects {want_sys} for macOS {meta.get('macos_version')} {meta.get('macos_build')})"
                )

    kclink_script = _find_script("x86-kclink.py")
    native_args = [str(kit_dir / rel) for rel in meta["native"]]
    keep_args = list(meta.get("keep") or [])

    out_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_out = out_path.with_name(out_path.name + f".tmp.{os.getpid()}")
    cmd = [
        sys.executable,
        str(kclink_script),
        str(boot_kc),
        str(kernel_path),
        str(tmp_out),
        "--sys-kc",
        str(sys_kc),
        "--native-dir",
        str(kit_dir / "kexts"),
    ]
    if keep_args:
        cmd += ["--keep", *keep_args]
    cmd += ["--native", *native_args]

    try:
        subprocess.run(cmd, check=True)
        os.replace(tmp_out, out_path)
    finally:
        if tmp_out.exists():
            tmp_out.unlink()
    return 0


class _ApfsVolumeReader:
    """Minimal read-only O(log N) APFS volume B-tree + extent reader."""

    def __init__(self, apfs_mod, fh, base_off: int, blk_sz: int, nx_xid: int, apsb: bytes):
        self.apfs = apfs_mod
        self.fh = fh
        self.base_off = base_off
        self.blk_sz = blk_sz
        self.nx_xid = nx_xid
        self.apsb = apsb

        vol_omap_paddr = struct.unpack_from("<Q", apsb, 0x80)[0]
        vol_omap = apfs_mod.read_block(fh, base_off, blk_sz, vol_omap_paddr)
        self.vom_tree = struct.unpack_from("<Q", vol_omap, 48)[0]
        self.root_oid = struct.unpack_from("<Q", apsb, 0x88)[0]
        self.fext_paddr = struct.unpack_from("<Q", apsb, 0x408)[0]
        self.root_tree_paddr = apfs_mod.omap_lookup(fh, base_off, blk_sz, self.vom_tree, self.root_oid, nx_xid)

    def _iter_entries(self, paddr: int, fixed_override: bool | None = None):
        b = self.apfs.read_block(self.fh, self.base_off, self.blk_sz, paddr)
        flags, level, nkeys = struct.unpack_from("<HHI", b, 32)
        toc_off, toc_len = struct.unpack_from("<HH", b, 40)
        fixed = fixed_override if fixed_override is not None else bool(flags & 4)
        kbase = 56 + toc_off + toc_len
        vbase = self.blk_sz - (40 if (flags & 1) else 0)
        recs = []
        for i in range(nkeys):
            if fixed:
                ko, vo = struct.unpack_from("<HH", b, 56 + toc_off + i * 4)
                kl = vl = None
            else:
                ko, kl, vo, vl = struct.unpack_from("<HHHH", b, 56 + toc_off + i * 8)
            recs.append((b, kbase + ko, kl, vbase - vo, vl))
        return flags, level, recs

    def lookup_catalog(self, target_oid: int, target_rtype: int) -> list[tuple[bytes, int, int | None, int, int | None]]:
        if self.root_tree_paddr is None:
            return []
        target_k = (target_oid, target_rtype)
        out = []

        def walk(paddr: int) -> None:
            flags, level, recs = self._iter_entries(paddr)
            if not recs:
                return
            keys = []
            for b, koff, kl, voff, vl in recs:
                hdr = struct.unpack_from("<Q", b, koff)[0]
                sk = (hdr & ((1 << 60) - 1), hdr >> 60)
                keys.append((sk, b, koff, kl, voff, vl))
            if level > 0:
                is_hashed = bool(flags & 0x10)
                for idx, (sk, b, _koff, _kl, voff, _vl) in enumerate(keys):
                    nxt_sk = keys[idx + 1][0] if idx + 1 < len(keys) else None
                    if (sk <= target_k or idx == 0) and (nxt_sk is None or nxt_sk >= target_k):
                        child_oid = struct.unpack_from("<Q", b, voff)[0]
                        lookup_oid = (self.root_oid + child_oid) if is_hashed else child_oid
                        cp = self.apfs.omap_lookup(self.fh, self.base_off, self.blk_sz, self.vom_tree, lookup_oid, self.nx_xid)
                        if cp is not None:
                            walk(cp)
            else:
                for sk, b, koff, kl, voff, vl in keys:
                    if sk == target_k:
                        out.append((b, koff, kl, voff, vl))

        walk(self.root_tree_paddr)
        return out

    def lookup_fext(self, priv_id: int) -> list[tuple[int, int, int]]:
        if not self.fext_paddr:
            return []
        out: list[tuple[int, int, int]] = []

        def walk(paddr: int) -> None:
            _flags, level, recs = self._iter_entries(paddr, fixed_override=True)
            if not recs:
                return
            keys = []
            for b, koff, _kl, voff, _vl in recs:
                pid, laddr = struct.unpack_from("<QQ", b, koff)
                keys.append(((pid, laddr), b, voff))
            if level > 0:
                for idx, (sk, b, voff) in enumerate(keys):
                    nxt_sk = keys[idx + 1][0] if idx + 1 < len(keys) else None
                    if (sk[0] <= priv_id or idx == 0) and (nxt_sk is None or nxt_sk[0] >= priv_id):
                        cp = struct.unpack_from("<Q", b, voff)[0]
                        walk(cp)
            else:
                for (pid, laddr), b, voff in keys:
                    if pid == priv_id:
                        len_flags, pblk = struct.unpack_from("<QQ", b, voff)
                        out.append((laddr, pblk, len_flags & 0x00FFFFFFFFFFFFFF))

        walk(self.fext_paddr)
        return out

    @staticmethod
    def _decode_drec_name(b: bytes, koff: int, kl: int | None) -> str:
        # Hashed dir record has u32(hash+len) + UTF8 at +12; unhashed has u16(len) at +8 + UTF8 at +10.
        if kl is not None:
            hashed_len = struct.unpack_from("<I", b, koff + 8)[0] & 0x3FF
            if 12 + hashed_len == kl:
                return b[koff + 12 : koff + 12 + hashed_len].rstrip(b"\x00").decode("utf-8", "replace")
            unhashed_len = struct.unpack_from("<H", b, koff + 8)[0] & 0x3FF
            return b[koff + 10 : koff + 10 + unhashed_len].rstrip(b"\x00").decode("utf-8", "replace")
        nl = struct.unpack_from("<I", b, koff + 8)[0] & 0x3FF
        return b[koff + 12 : koff + 12 + nl].rstrip(b"\x00").decode("utf-8", "replace")

    def list_dir(self, dir_ino: int) -> list[tuple[str, int, int]]:
        entries = []
        for b, koff, kl, voff, _vl in self.lookup_catalog(dir_ino, 9):
            name = self._decode_drec_name(b, koff, kl)
            cino = struct.unpack_from("<Q", b, voff)[0]
            dt = struct.unpack_from("<H", b, voff + 16)[0] & 0xF
            entries.append((name, cino, dt))
        return entries

    def resolve_path(self, rel_path: str) -> tuple[int, int] | None:
        parts = [p for p in rel_path.strip("/").split("/") if p]
        cur = 2
        cur_dt = 4
        for idx, part in enumerate(parts):
            found = None
            for nm, cino, dt in self.list_dir(cur):
                if nm == part:
                    found = (cino, dt)
                    break
            if found is None:
                return None
            cur, cur_dt = found
            if cur_dt == 10 and idx + 1 < len(parts):
                return None
        return cur, cur_dt

    def read_file(self, rel_path: str, *, _depth: int = 0) -> bytes:
        if _depth > 8:
            raise RuntimeError(f"too many symlink levels resolving {rel_path}")
        resolved = self.resolve_path(rel_path)
        if resolved is None:
            raise FileNotFoundError(rel_path)
        ino, dt = resolved
        if dt == 10:
            for b, koff, _kl, voff, _vl in self.lookup_catalog(ino, 4):
                nl = struct.unpack_from("<H", b, koff + 8)[0]
                xn = b[koff + 10 : koff + 10 + nl].rstrip(b"\x00").decode("utf-8", "replace")
                if xn == "com.apple.fs.symlink":
                    _fl, dl = struct.unpack_from("<HH", b, voff)
                    tgt = b[voff + 4 : voff + 4 + dl].rstrip(b"\x00").decode("utf-8", "replace")
                    if tgt.startswith("/"):
                        return self.read_file(tgt, _depth=_depth + 1)
                    parent = "/".join(rel_path.strip("/").split("/")[:-1])
                    return self.read_file(f"{parent}/{tgt}".strip("/"), _depth=_depth + 1)
            raise RuntimeError(f"APFS symlink {rel_path} missing target xattr")

        ino_recs = self.lookup_catalog(ino, 3)
        if not ino_recs:
            raise RuntimeError(f"APFS inode {ino} not found for {rel_path}")
        ib, _koff, _kl, voff, vl = ino_recs[0]
        _parent_id, priv_id = struct.unpack_from("<QQ", ib, voff)
        fsz = 0
        if vl and vl > 92:
            xf_cnt = struct.unpack_from("<H", ib, voff + 92)[0]
            xf_meta = voff + 96
            xf_data = xf_meta + xf_cnt * 4
            for xi in range(xf_cnt):
                xtype, _xfl, xsz = struct.unpack_from("<BBH", ib, xf_meta + xi * 4)
                if xtype == 8:
                    fsz = struct.unpack_from("<Q", ib, xf_data)[0]
                xf_data += (xsz + 7) & ~7

        xattrs: dict[str, tuple[int, bytes]] = {}
        for xb, xkoff, _xkl, xvoff, _xvl in self.lookup_catalog(ino, 4):
            nl = struct.unpack_from("<H", xb, xkoff + 8)[0]
            xn = xb[xkoff + 10 : xkoff + 10 + nl].rstrip(b"\x00").decode("utf-8", "replace")
            fl, dl = struct.unpack_from("<HH", xb, xvoff)
            xattrs[xn] = (fl, bytes(xb[xvoff + 4 : xvoff + 4 + dl]))

        def read_extents(eid: int, size_limit: int) -> bytes:
            exts = self.lookup_fext(eid)
            if not exts:
                for eb, ekoff, _ekl, evoff, _evl in self.lookup_catalog(eid, 8):
                    laddr = struct.unpack_from("<Q", eb, ekoff + 8)[0]
                    len_flags, pblk = struct.unpack_from("<QQ", eb, evoff)
                    exts.append((laddr, pblk, len_flags & 0x00FFFFFFFFFFFFFF))
            exts.sort(key=lambda e: e[0])
            out = bytearray()
            rem = size_limit
            for _laddr, pblk, elen in exts:
                take = min(rem, elen) if rem > 0 else elen
                if pblk == 0:
                    out.extend(b"\x00" * take)
                else:
                    n_full = take // self.blk_sz
                    tail = take % self.blk_sz
                    if n_full:
                        self.fh.seek(self.base_off + pblk * self.blk_sz)
                        out.extend(self.fh.read(n_full * self.blk_sz))
                    if tail:
                        out.extend(self.apfs.read_block(self.fh, self.base_off, self.blk_sz, pblk + n_full)[:tail])
                rem -= take
                if size_limit > 0 and rem <= 0:
                    break
            if size_limit > 0 and len(out) < size_limit:
                out.extend(b"\x00" * (size_limit - len(out)))
            return bytes(out[:size_limit] if size_limit > 0 else out)

        dcmp = xattrs.get("com.apple.decmpfs")
        if dcmp is not None and len(dcmp[1]) >= 16:
            _magic, ct, usz = struct.unpack_from("<IIQ", dcmp[1], 0)
            payload = dcmp[1][16:]
            if ct in (3, 7, 9):
                mk = _load_mod("x86_mk_rootfs", "x86-mk-rootfs.py")
                if ct == 9 and payload and payload[0] == 0xCC and len(payload) == usz + 1:
                    return payload[1:]
                if ct == 3:
                    return payload[1:] if (payload and payload[0] == 0xFF) else zlib.decompress(payload)
                if ct == 7:
                    return payload[1:] if (payload and payload[0] == 0x06) else mk.lzvn_decompress(payload, usz)
            rsrc = xattrs.get("com.apple.ResourceFork")
            if ct in (4, 8) and rsrc is not None and (rsrc[0] & 1):
                r_oid = struct.unpack_from("<Q", rsrc[1], 0)[0]
                r_raw = read_extents(r_oid, 0)
                if ct == 4:
                    # Standard zlib compressed ResourceFork blocks
                    off_tbl = struct.unpack_from(">II", r_raw, 0)[0]
                    data_len = struct.unpack_from(">I", r_raw, 8)[0]
                    comp_blob = r_raw[off_tbl : off_tbl + data_len]
                    return zlib.decompress(comp_blob) if comp_blob else b""

        return read_extents(priv_id, fsz)

    def find_trustcache_path(self) -> str | None:
        """Walk small Preboot volume looking for StaticTrustCache.img4 or *.trustcache."""
        stack = [(2, "")]
        seen_inos: set[int] = set()
        while stack:
            ino, prefix = stack.pop()
            if ino in seen_inos:
                continue
            seen_inos.add(ino)
            for nm, cino, dt in self.list_dir(ino):
                if nm in (".", ".."):
                    continue
                rel = f"{prefix}/{nm}" if prefix else nm
                if dt == 8 and (nm == "StaticTrustCache.img4" or nm.endswith(".trustcache")):
                    return rel
                if dt == 4:
                    stack.append((cino, rel))
        return None


def cmd_extract_apfs(args: argparse.Namespace) -> int:
    apfs_mod = _load_mod("apfs_probe", "apfs-probe.py")
    mk_mod = _load_mod("x86_mk_rootfs", "x86-mk-rootfs.py")
    tc_mod = _load_mod("x86_trustcache", "x86-trustcache.py")

    apfs_path = Path(args.apfs).resolve()
    out_dir = Path(args.out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    with apfs_path.open("rb") as fh:
        base_off = apfs_mod.find_apfs_container_offset(fh)
        if base_off is None:
            raise SystemExit(f"x86-kit: {apfs_path} is not an APFS container or GPT Apple_APFS image")
        blk_sz, nx_xid, nxsb = apfs_mod.find_latest_nxsb(fh, base_off)
        nx_omap_oid = struct.unpack_from("<Q", nxsb, 160)[0]
        omap = apfs_mod.read_block(fh, base_off, blk_sz, nx_omap_oid)
        om_tree_oid = struct.unpack_from("<Q", omap, 48)[0]

        sys_apsb = None
        preboot_apsb = None
        fallback_apsb = None
        for idx in range(100):
            fs_oid = struct.unpack_from("<Q", nxsb, 184 + idx * 8)[0]
            if fs_oid == 0:
                continue
            paddr = apfs_mod.omap_lookup(fh, base_off, blk_sz, om_tree_oid, fs_oid, nx_xid)
            if paddr is None:
                continue
            apsb = apfs_mod.read_block(fh, base_off, blk_sz, paddr)
            if apsb[32:36] != b"APSB":
                continue
            role = struct.unpack_from("<H", apsb, 964)[0]
            if role == apfs_mod.APFS_VOL_ROLE_SYSTEM and sys_apsb is None:
                sys_apsb = apsb
            elif role == apfs_mod.APFS_VOL_ROLE_PREBOOT and preboot_apsb is None:
                preboot_apsb = apsb
            elif fallback_apsb is None:
                fallback_apsb = apsb

        target_sys = sys_apsb or fallback_apsb
        if target_sys is None:
            raise SystemExit(f"x86-kit: no System APFS volume found in {apfs_path}")

        sys_reader = _ApfsVolumeReader(apfs_mod, fh, base_off, blk_sz, nx_xid, target_sys)
        for kc_name in ("BootKernelExtensions.kc", "SystemKernelExtensions.kc"):
            kc_rel = f"System/Library/KernelCollections/{kc_name}"
            data = sys_reader.read_file(kc_rel)
            dst = out_dir / kc_name
            tmp = dst.with_name(dst.name + ".tmp")
            tmp.write_bytes(data)
            os.replace(tmp, dst)
            print(f"x86-kit: extracted {kc_rel} -> {dst} ({len(data) // (1024 * 1024)} MiB)")

        if preboot_apsb is not None:
            pre_reader = _ApfsVolumeReader(apfs_mod, fh, base_off, blk_sz, nx_xid, preboot_apsb)
            tc_rel = pre_reader.find_trustcache_path()
            if tc_rel:
                raw_tc = pre_reader.read_file(tc_rel)
                payload = mk_mod.unwrap_im4p_trustcache(raw_tc)
                tc_mod.parse_trustcache(payload)
                dst_tc = out_dir / "macos26-os.apple.tc"
                tmp_tc = dst_tc.with_name(dst_tc.name + ".tmp")
                tmp_tc.write_bytes(payload)
                os.replace(tmp_tc, dst_tc)
                print(f"x86-kit: extracted Preboot {tc_rel} -> {dst_tc} ({len(payload)} bytes)")
            else:
                print("x86-kit: note: Preboot volume contains no StaticTrustCache.img4 (use --pkg or Apple CDN Range fetch)")
    return 0


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Open-source x86_64 kit packager, offline KC linker, and APFS KC extractor.")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_pkg = sub.add_parser("package", help="Export clean-room x86_64 kit (kernel.macho + 13 kext objects + kit.json)")
    p_pkg.add_argument("--macos", choices=("26", "15"), default=os.environ.get("MACOS_VERSION", "26"),
                       help="Target macOS major version defaults (default: 26)")
    p_pkg.add_argument("--kit-dir", required=True, help="Output kit directory")
    p_pkg.add_argument("--guest-dir", default=None, help="Optional output directory for verified open-source guest artifacts")
    p_pkg.add_argument("--kernel", default=None)
    p_pkg.add_argument("--native-dir", default=None)
    p_pkg.add_argument("--guest-src", default=None)
    p_pkg.add_argument("--boot-kc", default=None, help="Optional BootKernelExtensions.kc to record expected SHA-256")
    p_pkg.add_argument("--sys-kc", default=None, help="Optional SystemKernelExtensions.kc to record expected SHA-256")
    p_pkg.add_argument("--boot-kc-sha256", default=None)
    p_pkg.add_argument("--sys-kc-sha256", default=None)
    p_pkg.add_argument("--macos-version", default=None)
    p_pkg.add_argument("--macos-build", default=None)
    p_pkg.add_argument("--pkg-url", default=None)
    p_pkg.add_argument("--pkg-integrity-url", default=None)
    p_pkg.set_defaults(func=cmd_package)

    p_lnk = sub.add_parser("link", help="Verify Apple Boot/System KCs against kit.json and link kc-x86_64.bin")
    p_lnk.add_argument("--kit-dir", required=True, help="Path to open-source x86_64 kit directory")
    p_lnk.add_argument("--boot-kc", required=True, help="Path to Apple BootKernelExtensions.kc")
    p_lnk.add_argument("--sys-kc", required=True, help="Path to Apple SystemKernelExtensions.kc")
    p_lnk.add_argument("--out", required=True, help="Output linked kc-x86_64.bin path")
    p_lnk.add_argument("--allow-kc-mismatch", action="store_true", help="Skip SHA-256 verification against kit.json")
    p_lnk.set_defaults(func=cmd_link)

    p_ext = sub.add_parser("extract-apfs", help="Extract BootKC/SystemKC (and Preboot TrustCache) from an APFS disk/image")
    p_ext.add_argument("--apfs", required=True, help="APFS disk image or block device")
    p_ext.add_argument("--out-dir", required=True, help="Output directory for extracted KCs")
    p_ext.set_defaults(func=cmd_extract_apfs)

    args = ap.parse_args(argv)
    return int(args.func(args) or 0)


if __name__ == "__main__":
    raise SystemExit(main())
