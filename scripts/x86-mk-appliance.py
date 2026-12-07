#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build an immutable read-only SquashFS/EROFS + UEFI UKI appliance bundle for x86_64.

Stages a self-contained, Apple-binary-free Linux runtime substrate:
  - Linux 6.12+ kernel + decompressed hardware driver subset + matching firmware
  - Prebuilt fki.ko + xnu.ko, busybox userland, xnud, xnu-extdisk, xnu-direct-boot.sh
  - Optional Mesa Vulkan ICDs + xm2v-server + wireless/Bluetooth helpers (full profile)
  - Read-only zstd-compressed SquashFS or lz4hc EROFS rootfs.img
  - Early initramfs initrd.cpio.zst + dual-slot UKI executables uki-a.efi / uki-b.efi
  - Signed/checksummed A/B bundle manifest.json for scripts/x86-ab-ctl.sh
"""

import argparse
import glob
import hashlib
import importlib.util
import json
import lzma
import os
from pathlib import Path
import re
import shutil
import gzip
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]

# Forbidden Apple filenames that must NEVER appear inside the redistributable appliance rootfs.
FORBIDDEN_APPLE_NAMES = (
    "kc-x86_64.bin",
    "kc-apple.bin",
    "macos26-os.tc",
    "macos26-os.apple.tc",
    "macos26-root.apfs",
    "macos26-root.hfs",
    "BootKernelExtensions.kc",
    "SystemKernelExtensions.kc",
)

EARLY_MODULE_NAMES = (
    "crc32c_generic",
    "crc32c_intel",
    "squashfs",
    "erofs",
    "overlay",
    "loop",
    "ext4",
    "virtio_blk",
    "virtio_pci",
    "nvme",
    "ahci",
    "sd_mod",
    "usb_storage",
    "uas",
    "xhci_pci",
    "ehci_pci",
)

MINIMAL_EXTRA_MODULES = (
    "vfat",
    "fat",
    "nls_cp437",
    "nls_ascii",
    "tun",
    "tap",
    "bridge",
    "xt_MASQUERADE",
    "nft_nat",
)

FULL_EXTRA_MODULES = MINIMAL_EXTRA_MODULES + (
    "drm",
    "i915",
    "xe",
    "amdgpu",
    "nouveau",
    "virtio_gpu",
    "hid",
    "usbhid",
    "hid_generic",
    "hid_multitouch",
    "hid_apple",
    "snd",
    "snd_pcm",
    "snd_hda_intel",
    "snd_hda_codec_realtek",
    "snd_hda_codec_hdmi",
    "snd_sof_pci_intel_tgl",
    "snd_usb_audio",
    "e1000",
    "e1000e",
    "r8169",
    "igc",
    "iwlwifi",
    "iwlmvm",
    "rtw89_pci",
    "ath11k_pci",
    "mt7921e",
    "btusb",
    "btintel",
    "btrtl",
    "bnep",
    "rfcomm",
    "uvcvideo",
)

BUSYBOX_APPLETS = (
    "sh", "ash", "mount", "umount", "insmod", "rmmod", "lsmod", "depmod",
    "modprobe", "blkid", "findfs", "dd", "od", "tr", "sed", "awk", "grep", "egrep",
    "cat", "ls", "mkdir", "mv", "cp", "rm", "ln", "chmod", "chown", "touch",
    "sync", "sleep", "kill", "poweroff", "halt", "reboot", "switch_root",
    "ip", "hostname", "mdev", "ping", "find", "sort", "xargs", "head", "tail",
    "cut", "wc", "printf", "echo", "test", "[", "true", "false", "dirname",
    "basename", "readlink", "stat", "uname", "id", "mountpoint", "seq", "cmp",
    "sha256sum", "date", "tee", "truncate", "ps", "mktemp", "dmesg", "losetup",
)


def _find_cmd(name: str) -> str | None:
    search_path = os.environ.get("PATH", "") + ":/usr/local/sbin:/usr/sbin:/sbin"
    return shutil.which(name, path=search_path)


def query_busybox_applets(busybox_path: Path) -> set[str]:
    cp = subprocess.run([str(busybox_path), "--list"], text=True, capture_output=True)
    if cp.returncode != 0:
        return set(BUSYBOX_APPLETS)
    return {line.strip() for line in cp.stdout.splitlines() if line.strip()}


def install_busybox_applets(
    busybox_path: Path,
    bin_dir: Path,
    sbin_dir: Path,
    available: set[str],
) -> None:
    bb_dst = bin_dir / "busybox"
    shutil.copy2(busybox_path, bb_dst)
    os.chmod(bb_dst, 0o755)
    for app in BUSYBOX_APPLETS:
        if app not in available:
            continue
        lnk = bin_dir / app
        if not lnk.exists():
            os.symlink("busybox", lnk)
    for app in ("modprobe", "insmod", "rmmod", "lsmod", "depmod", "blkid", "findfs", "losetup", "switch_root", "poweroff", "halt", "reboot", "mdev", "ip"):
        if app not in available:
            continue
        lnk = sbin_dir / app
        if not lnk.exists():
            os.symlink("../bin/busybox", lnk)

COMMON_LIB_DIRS = (
    "/lib/x86_64-linux-gnu",
    "/usr/lib/x86_64-linux-gnu",
    "/lib64",
    "/usr/lib64",
    "/lib",
    "/usr/lib",
)

# ELF constants
PT_LOAD = 1
PT_DYNAMIC = 2
PT_INTERP = 3
DT_NULL = 0
DT_NEEDED = 1
DT_STRTAB = 5
DT_RPATH = 15
DT_RUNPATH = 29


def _load_uki_mod():
    spec = importlib.util.spec_from_file_location("x86_mk_uki", ROOT / "scripts/x86-mk-uki.py")
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def normalize_mod_name(name_or_path: str) -> str:
    """Normalize kernel module filename or name (hyphens -> underscores, strip .ko.*)."""
    base = os.path.basename(name_or_path)
    for suf in (".ko.zst", ".ko.xz", ".ko.gz", ".ko"):
        if base.endswith(suf):
            base = base[: -len(suf)]
            break
    return base.replace("-", "_")


def parse_modules_dep(dep_text: str, wanted_names: list[str] | set[str]) -> list[str]:
    """Resolve module dependencies from modules.dep in topological load order (deps first)."""
    deps_of: dict[str, list[str]] = {}
    by_norm: dict[str, str] = {}
    for line in dep_text.splitlines():
        line = line.strip()
        if not line or ":" not in line:
            continue
        mod_rel, dep_str = line.split(":", 1)
        mod_rel = mod_rel.strip()
        deps_of[mod_rel] = [d for d in dep_str.strip().split() if d]
        by_norm.setdefault(normalize_mod_name(mod_rel), mod_rel)

    ordered: list[str] = []
    visited: set[str] = set()
    visiting: set[str] = set()

    def visit(mod_rel: str) -> None:
        if mod_rel in visited or mod_rel in visiting:
            return
        visiting.add(mod_rel)
        # modules.dep lists direct + indirect deps in reverse dependency order on Linux;
        # post-order DFS still emits leaf dependencies strictly before dependents.
        for dep in reversed(deps_of.get(mod_rel, ())):
            visit(dep)
        visiting.remove(mod_rel)
        visited.add(mod_rel)
        ordered.append(mod_rel)

    for w in wanted_names:
        rel = w if w in deps_of else by_norm.get(normalize_mod_name(w))
        if rel:
            visit(rel)
    return ordered


def _vaddr_to_offset(loads: list[tuple[int, int, int, int]], vaddr: int) -> int | None:
    for p_vaddr, p_memsz, p_offset, p_filesz in loads:
        if p_vaddr <= vaddr < p_vaddr + max(p_memsz, p_filesz):
            off = p_offset + (vaddr - p_vaddr)
            return off if off >= 0 else None
    return None


def parse_elf_metadata(data: bytes) -> tuple[str | None, list[str], list[str]]:
    """Parse PT_INTERP, DT_NEEDED, and DT_RPATH/DT_RUNPATH from a 64-bit little-endian ELF."""
    if len(data) < 64 or data[:5] != b"\x7fELF\x02" or data[5] != 1:
        return None, [], []
    e_phoff = struct.unpack_from("<Q", data, 32)[0]
    e_phentsize, e_phnum = struct.unpack_from("<HH", data, 54)
    if e_phoff + e_phentsize * e_phnum > len(data):
        return None, [], []

    loads: list[tuple[int, int, int, int]] = []
    interp: str | None = None
    dyn_off: int | None = None
    dyn_sz = 0
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type, _flags, p_offset, p_vaddr, _paddr, p_filesz, p_memsz, _align = struct.unpack_from(
            "<IIQQQQQQ", data, off
        )
        if p_type == PT_LOAD:
            loads.append((p_vaddr, p_memsz, p_offset, p_filesz))
        elif p_type == PT_INTERP and p_filesz > 0:
            raw = data[p_offset : p_offset + p_filesz].split(b"\0", 1)[0]
            interp = raw.decode("utf-8", errors="replace")
        elif p_type == PT_DYNAMIC:
            dyn_off = p_offset
            dyn_sz = p_filesz

    if dyn_off is None or dyn_sz < 16:
        return interp, [], []

    needed_idxs: list[int] = []
    rpath_idxs: list[int] = []
    strtab_va: int | None = None
    for off in range(dyn_off, min(len(data), dyn_off + dyn_sz) - 15, 16):
        d_tag, d_val = struct.unpack_from("<qQ", data, off)
        if d_tag == DT_NULL:
            break
        if d_tag == DT_NEEDED:
            needed_idxs.append(d_val)
        elif d_tag == DT_STRTAB:
            strtab_va = d_val
        elif d_tag in (DT_RPATH, DT_RUNPATH):
            rpath_idxs.append(d_val)

    if strtab_va is None:
        return interp, [], []
    strtab_off = _vaddr_to_offset(loads, strtab_va)
    if strtab_off is None:
        return interp, [], []

    def read_str(idx: int) -> str:
        s_off = strtab_off + idx
        if s_off < 0 or s_off >= len(data):
            return ""
        end = data.find(b"\0", s_off)
        if end < 0:
            end = len(data)
        return data[s_off:end].decode("utf-8", errors="replace")

    needed = [s for idx in needed_idxs if (s := read_str(idx))]
    rpaths: list[str] = []
    for idx in rpath_idxs:
        for seg in read_str(idx).split(":"):
            if seg and "$ORIGIN" not in seg:
                rpaths.append(seg)
    return interp, needed, rpaths


def resolve_elf_closure(
    binaries: list[Path],
    search_dirs: list[str | Path] | None = None,
    allow_ldd: bool = True,
) -> set[Path]:
    """Return the transitive closure of PT_INTERP + DT_NEEDED ELF libraries (excluding top-level inputs)."""
    dirs = [str(d) for d in (search_dirs or COMMON_LIB_DIRS)]
    roots = {Path(b) for b in binaries}
    deps: set[Path] = set()
    queue = [Path(b) for b in binaries if Path(b).exists()]
    visited: set[Path] = set()

    while queue:
        cur = queue.pop()
        real = cur.resolve()
        if cur in visited and real in visited:
            continue
        visited.add(cur)
        visited.add(real)
        if cur not in roots:
            deps.add(cur)

        if allow_ldd:
            cp = subprocess.run(["ldd", str(cur)], text=True, capture_output=True)
            if cp.returncode == 0:
                for line in cp.stdout.splitlines():
                    m = re.search(r"=>\s+(/\S+)", line)
                    if m:
                        p = Path(m.group(1))
                        if p.exists() and p not in visited:
                            queue.append(p)
                        continue
                    m2 = re.match(r"^\s*(/\S+)\s+\(0x", line)
                    if m2:
                        p = Path(m2.group(1))
                        if p.exists() and p not in visited:
                            queue.append(p)
                continue

        try:
            data = real.read_bytes()
        except OSError:
            continue
        interp, needed, rpaths = parse_elf_metadata(data)
        if interp:
            ip = Path(interp)
            if ip.exists() and ip not in visited:
                queue.append(ip)
        for libname in needed:
            for d in rpaths + dirs:
                cand = Path(d) / libname
                if cand.exists():
                    if cand not in visited:
                        queue.append(cand)
                    break

    return deps


def resolve_vulkan_icds(
    icd_dir: Path,
    selection: str,
    sysfs_root: Path = Path("/sys"),
) -> tuple[list[Path], list[Path]]:
    """Select Vulkan ICD JSON manifests and extract referenced driver .so paths."""
    if selection == "none" or not icd_dir.is_dir():
        return [], []

    want: set[str] | None = None
    if selection == "auto":
        vendors: set[str] = set()
        for vf in sorted(sysfs_root.glob("class/drm/renderD*/device/vendor")):
            try:
                vendors.add(vf.read_text().strip().lower())
            except OSError:
                pass
        auto_names: set[str] = {"virtio"}
        if "0x8086" in vendors:
            auto_names.update(("intel", "intel_hasvk"))
        if "0x1002" in vendors:
            auto_names.add("radeon")
        if "0x10de" in vendors:
            auto_names.add("nouveau")
        if len(auto_names) == 1:
            auto_names.update(("intel", "radeon", "virtio"))
        want = auto_names
    elif selection != "all":
        want = {tok.strip() for tok in selection.split(",") if tok.strip()}

    jsons: list[Path] = []
    libs: list[Path] = []
    for jp in sorted(icd_dir.glob("*.json")):
        stem = jp.name.replace("_vk_icd.json", "").replace("_icd.json", "")
        if want is not None and stem not in want and jp.stem not in want:
            continue
        try:
            obj = json.loads(jp.read_text())
        except (OSError, json.JSONDecodeError):
            continue
        lib_raw = obj.get("ICD", {}).get("library_path", "")
        if not lib_raw:
            continue
        lib_path = Path(lib_raw) if os.path.isabs(lib_raw) else (jp.parent / lib_raw)
        if not lib_path.exists():
            for d in COMMON_LIB_DIRS:
                cand = Path(d) / lib_path.name
                if cand.exists():
                    lib_path = cand
                    break
        if lib_path.exists():
            jsons.append(jp)
            libs.append(lib_path)
    return jsons, libs


def _canon_relpath(host_path: Path) -> Path:
    """Canonicalize Debian merged-/usr paths (/lib, /lib64, /bin, /sbin -> usr/...)."""
    s = host_path.as_posix().lstrip("/")
    for top in ("lib64", "lib", "bin", "sbin"):
        if s == top or s.startswith(top + "/"):
            return Path("usr") / s
    return Path(s)


def stage_file_or_symlink(host_path: Path, stage_root: Path, seen: set[Path] | None = None) -> None:
    """Copy a host file or symlink chain into merged-/usr canonical paths inside stage_root."""
    if seen is None:
        seen = set()
    p = Path(host_path)
    if p in seen:
        return
    seen.add(p)

    rel = _canon_relpath(p)
    dst = stage_root / rel
    dst.parent.mkdir(parents=True, exist_ok=True)
    if dst.is_symlink() and "busybox" in os.readlink(dst) and p.name != "busybox":
        dst.unlink()

    if p.is_symlink():
        raw_target = os.readlink(p)
        target_for_dst = raw_target
        if os.path.isabs(raw_target):
            target_canon = _canon_relpath(Path(raw_target))
            target_for_dst = "/" + target_canon.as_posix()
            next_host = Path(raw_target)
        else:
            next_host = p.parent / raw_target
        if not dst.exists() and not dst.is_symlink():
            os.symlink(target_for_dst, dst)
        if next_host.exists() or next_host.is_symlink():
            stage_file_or_symlink(next_host, stage_root, seen)
    elif p.is_file():
        if not dst.exists():
            shutil.copy2(p, dst)


def decompress_ko(src: Path, dst: Path) -> None:
    """Stage a .ko module decompressed so BusyBox insmod/modprobe can always load it."""
    dst.parent.mkdir(parents=True, exist_ok=True)
    if src.suffix == ".xz":
        dst.write_bytes(lzma.decompress(src.read_bytes()))
    elif src.suffix == ".gz":
        with gzip.open(src, "rb") as f:
            dst.write_bytes(f.read())
    elif src.suffix == ".zst":
        zstd = shutil.which("zstd") or shutil.which("unzstd")
        if not zstd:
            raise RuntimeError(f"cannot decompress {src}: missing zstd")
        cp = subprocess.run([zstd, "-dc", str(src)], check=True, capture_output=True)
        dst.write_bytes(cp.stdout)
    else:
        shutil.copyfile(src, dst)
    os.chmod(dst, 0o644)


def resolve_firmware_closure(ko_paths: list[Path], fw_dir: Path, mode: str) -> list[Path]:
    """Find firmware files required by selected modules (or currently loaded host modules)."""
    if mode == "none" or not fw_dir.is_dir():
        return []
    modinfo = _find_cmd("modinfo")
    if not modinfo:
        return []

    targets = [str(p) for p in ko_paths]
    if mode == "host":
        # Prefer currently loaded kernel modules so we only pull firmware active hardware needs.
        loaded = []
        proc_mods = Path("/proc/modules")
        if proc_mods.is_file():
            for line in proc_mods.read_text().splitlines():
                if line.strip():
                    loaded.append(line.split()[0])
        if loaded:
            targets = loaded

    found: list[Path] = []
    seen: set[Path] = set()
    # Query modinfo in chunks to keep argv short.
    for i in range(0, len(targets), 40):
        chunk = targets[i : i + 40]
        cp = subprocess.run([modinfo, "-F", "firmware", *chunk], text=True, capture_output=True)
        for line in cp.stdout.splitlines():
            fw_rel = line.strip()
            if not fw_rel:
                continue
            for cand in (fw_dir / fw_rel, fw_dir / (fw_rel + ".zst"), fw_dir / (fw_rel + ".xz")):
                if cand.exists() and cand not in seen:
                    seen.add(cand)
                    found.append(cand)
                    break
    return found


def assert_no_apple_files(stage_root: Path) -> None:
    """Fail loudly if any Apple binary or disk payload is present in stage_root."""
    forbidden_lower = {n.lower() for n in FORBIDDEN_APPLE_NAMES}
    for root, dirs, files in os.walk(stage_root):
        for fn in files:
            low = fn.lower()
            if low in forbidden_lower or low.endswith(".apfs") or low.endswith(".kc"):
                raise RuntimeError(f"forbidden Apple file staged in appliance rootfs: {os.path.join(root, fn)}")
        for dn in dirs:
            if dn.lower().endswith(".bundle") and "xnucpumetal" in dn.lower():
                raise RuntimeError(f"forbidden guest bundle staged in appliance rootfs: {os.path.join(root, dn)}")


def build_modules_and_tools(kver: str, skip_mod: bool, skip_tool: bool) -> tuple[Path, Path, Path, Path]:
    kdir = Path(f"/lib/modules/{kver}/build")
    fki_ko = ROOT / "fki-ko/fki.ko"
    xnu_ko = ROOT / "xnu-ko/xnu.ko"
    if not skip_mod:
        if not kdir.is_dir():
            raise FileNotFoundError(f"missing kernel headers {kdir} (or pass --skip-module-build)")
        subprocess.run(["make", "-s", "-C", str(kdir), f"M={ROOT / 'fki-ko'}", "modules"], check=True)
        subprocess.run(
            [
                "make",
                "-s",
                "-C",
                str(kdir),
                f"M={ROOT / 'xnu-ko'}",
                f"KBUILD_EXTRA_SYMBOLS={ROOT / 'fki-ko/Module.symvers'}",
                "modules",
            ],
            check=True,
        )
    if not fki_ko.is_file() or not xnu_ko.is_file():
        raise FileNotFoundError("missing fki-ko/fki.ko or xnu-ko/xnu.ko")

    xnud_bin = ROOT / "build/tools/xnud"
    extdisk_bin = ROOT / "build/tools/xnu-extdisk"
    (ROOT / "build/tools").mkdir(parents=True, exist_ok=True)
    if not skip_tool:
        cc = shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
        if not cc:
            raise RuntimeError("missing host C compiler for xnud/xnu-extdisk")
        subprocess.run(["make", "-s", "-C", str(ROOT / "tools/xnud"), f"OUT={xnud_bin}"], check=True)
        subprocess.run(
            [cc, "-O2", "-Wall", "-Wextra", "-Werror", str(ROOT / "tools/hosted/xnu-extdisk.c"), "-o", str(extdisk_bin)],
            check=True,
        )
    if not xnud_bin.is_file() or not extdisk_bin.is_file():
        raise FileNotFoundError("missing build/tools/xnud or build/tools/xnu-extdisk")
    return fki_ko, xnu_ko, xnud_bin, extdisk_bin


def build_initramfs(
    work_dir: Path,
    kver: str,
    busybox_path: Path,
    early_mod_rels: list[str],
    mod_root: Path,
    output_cpio_zst: Path,
) -> Path:
    """Create minimal zstd-compressed initramfs with early storage/overlay/fs modules."""
    init_dir = work_dir / "initramfs"
    shutil.rmtree(init_dir, ignore_errors=True)
    for d in (
        "usr/bin", "usr/sbin", "usr/lib", "usr/lib64", "usr/lib/modules",
        "etc", "proc", "sys", "dev", "run", "tmp", "newroot",
    ):
        (init_dir / d).mkdir(parents=True, exist_ok=True)
    for link_name, target in (("bin", "usr/bin"), ("sbin", "usr/sbin"), ("lib", "usr/lib"), ("lib64", "usr/lib64")):
        os.symlink(target, init_dir / link_name)
    bb_applets = query_busybox_applets(busybox_path)
    install_busybox_applets(busybox_path, init_dir / "usr/bin", init_dir / "usr/sbin", bb_applets)

    elf_inputs = [busybox_path]
    for needed_tool in ("blkid",):
        if needed_tool not in bb_applets:
            tp = _find_cmd(needed_tool)
            if tp:
                p = Path(tp)
                stage_file_or_symlink(p, init_dir)
                elf_inputs.append(p.resolve())
    for lib in resolve_elf_closure(elf_inputs):
        stage_file_or_symlink(lib, init_dir)

    early_list_lines = []
    for rel in early_mod_rels:
        src = mod_root / rel
        if not src.is_file():
            continue
        out_name = os.path.basename(rel)
        for suf in (".zst", ".xz", ".gz"):
            if out_name.endswith(suf):
                out_name = out_name[: -len(suf)]
                break
        decompress_ko(src, init_dir / "usr/lib/modules" / out_name)
        early_list_lines.append(out_name)

    (init_dir / "etc/early-modules.list").write_text("\n".join(early_list_lines) + "\n")
    shutil.copyfile(ROOT / "tools/appliance/initramfs-init", init_dir / "init")
    os.chmod(init_dir / "init", 0o755)

    cpio = shutil.which("cpio")
    zstd = shutil.which("zstd")
    gzip_bin = shutil.which("gzip")
    if not cpio:
        raise RuntimeError("x86-mk-appliance: missing cpio")
    tmp_out = output_cpio_zst.with_suffix(".tmp")
    tmp_out.parent.mkdir(parents=True, exist_ok=True)
    # Reproducible sorted file list piped into cpio -> zstd (or gzip fallback).
    file_list = sorted(
        str(p.relative_to(init_dir)) for p in [init_dir, *init_dir.rglob("*")]
    )
    cpio_proc = subprocess.Popen(
        [cpio, "-o", "-H", "newc", "--quiet"],
        cwd=str(init_dir),
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
    )
    assert cpio_proc.stdin and cpio_proc.stdout
    comp_cmd = [zstd, "-q", "-15", "-T0", "-o", str(tmp_out)] if zstd else [gzip_bin or "gzip", "-9"]
    if zstd:
        comp_proc = subprocess.Popen(comp_cmd, stdin=cpio_proc.stdout)
    else:
        with open(tmp_out, "wb") as fout:
            comp_proc = subprocess.Popen(comp_cmd, stdin=cpio_proc.stdout, stdout=fout)
    cpio_proc.stdout.close()
    cpio_proc.stdin.write(("\n".join(file_list) + "\n").encode())
    cpio_proc.stdin.close()
    rc_cpio = cpio_proc.wait()
    rc_comp = comp_proc.wait()
    if rc_cpio != 0 or rc_comp != 0:
        raise RuntimeError(f"initramfs archive creation failed (cpio={rc_cpio}, comp={rc_comp})")
    os.replace(tmp_out, output_cpio_zst)
    return output_cpio_zst


def _stage_minimal_python(python_bin: Path, stage_root: Path) -> list[Path]:
    """Copy python3 executable and pure/extension stdlib modules needed by apfs-probe.py."""
    stage_file_or_symlink(python_bin, stage_root)
    real_py = python_bin.resolve()
    staged_elfs = [real_py]
    ver_dir = f"python{sys.version_info.major}.{sys.version_info.minor}"
    host_stdlib = Path("/usr/lib") / ver_dir
    if host_stdlib.is_dir():
        dst_stdlib = stage_root / "usr/lib" / ver_dir
        dst_stdlib.mkdir(parents=True, exist_ok=True)
        for root_dir, dirs, files in os.walk(host_stdlib):
            # Prune bulky unneeded stdlib suites (tests, tkinter, idle, pycache).
            dirs[:] = [
                d for d in dirs
                if d not in ("__pycache__", "test", "tkinter", "idlelib", "turtledemo", "ensurepip", "venv")
            ]
            rel_root = Path(root_dir).relative_to(host_stdlib)
            (dst_stdlib / rel_root).mkdir(parents=True, exist_ok=True)
            for fn in files:
                sp = Path(root_dir) / fn
                if fn.endswith(".pyc"):
                    continue
                shutil.copy2(sp, dst_stdlib / rel_root / fn)
                if fn.endswith(".so"):
                    staged_elfs.append(sp)
    return staged_elfs


def stage_rootfs(
    stage_root: Path,
    version: str,
    kver: str,
    profile: str,
    busybox_path: Path,
    fki_ko: Path,
    xnu_ko: Path,
    xnud_bin: Path,
    extdisk_bin: Path,
    mod_rels: list[str],
    mod_root: Path,
    fw_mode: str,
    vulkan_selection: str,
) -> None:
    """Populate the immutable SquashFS/EROFS staging tree cleanly."""
    shutil.rmtree(stage_root, ignore_errors=True)
    for d in (
        "usr/bin", "usr/sbin", "usr/lib", "usr/lib64", "usr/share/vulkan/icd.d",
        "usr/local/libexec/xnulinux", "usr/local/sbin",
        "etc", "proc", "sys", "dev", "run", "tmp",
        "var/lib/xnulinux", "var/cache/xnulinux", "var/log/xnulinux",
    ):
        (stage_root / d).mkdir(parents=True, exist_ok=True)
    os.chmod(stage_root / "tmp", 0o1777)

    for top, target in (("bin", "usr/bin"), ("sbin", "usr/sbin"), ("lib", "usr/lib"), ("lib64", "usr/lib64")):
        os.symlink(target, stage_root / top)

    # BusyBox + essential CLI applets (verified against busybox --list)
    bb_applets = query_busybox_applets(busybox_path)
    install_busybox_applets(busybox_path, stage_root / "usr/bin", stage_root / "usr/sbin", bb_applets)

    # Core xnulinux supervisor, A/B controller, and binaries
    libexec = stage_root / "usr/local/libexec/xnulinux"
    for rel_src, dst_name, mode in (
        ("tools/appliance/appliance-init", "../sbin/appliance-init", 0o755),
        ("tools/direct/xnu-direct-boot.sh", "xnu-direct-boot.sh", 0o755),
        ("scripts/vm-net-up.sh", "vm-net-up.sh", 0o755),
        ("scripts/apfs-probe.py", "apfs-probe.py", 0o755),
        ("scripts/x86-hfs.sh", "x86-hfs.sh", 0o644),
    ):
        dst = (stage_root / "usr/sbin/appliance-init") if dst_name.startswith("..") else (libexec / dst_name)
        shutil.copyfile(ROOT / rel_src, dst)
        os.chmod(dst, mode)

    shutil.copyfile(ROOT / "scripts/x86-ab-ctl.sh", stage_root / "usr/local/sbin/xnu-ab-ctl")
    os.chmod(stage_root / "usr/local/sbin/xnu-ab-ctl", 0o755)

    elf_inputs: list[Path] = [busybox_path]
    bash_path = _find_cmd("bash")
    if bash_path:
        bp = Path(bash_path)
        stage_file_or_symlink(bp, stage_root)
        elf_inputs.append(bp.resolve())
    for fallback_tool in ("blkid",):
        if fallback_tool not in bb_applets:
            tp = _find_cmd(fallback_tool)
            if tp:
                p = Path(tp)
                stage_file_or_symlink(p, stage_root)
                elf_inputs.append(p.resolve())
    for bin_src, dst in (
        (xnud_bin, libexec / "xnud"),
        (extdisk_bin, libexec / "xnu-extdisk"),
    ):
        shutil.copy2(bin_src, dst)
        os.chmod(dst, 0o755)
        elf_inputs.append(bin_src)

    # Full profile runtime utilities + ALSA/Vulkan/Python
    if profile == "full":
        xm2v = ROOT / "gpu/xnu-m2v-remote/xm2v-server"
        if xm2v.is_file():
            shutil.copy2(xm2v, libexec / "xm2v-server")
            os.chmod(libexec / "xm2v-server", 0o755)
            elf_inputs.append(xm2v)
        m2v_so = ROOT / "gpu/xnu-cpu-metal/src/xnu-m2v-bridge/target/release/libxnu_m2v.so"
        if m2v_so.is_file():
            shutil.copy2(m2v_so, libexec / "libxnu_m2v.so")
            os.chmod(libexec / "libxnu_m2v.so", 0o755)
            elf_inputs.append(m2v_so)

        py_bin = shutil.which("python3")
        if py_bin:
            elf_inputs.extend(_stage_minimal_python(Path(py_bin), stage_root))
        for tool_name in ("ip", "xtables-nft-multi", "iptables", "dnsmasq", "blkid", "losetup", "udevadm", "udevd", "kmod", "efibootmgr"):
            tp = _find_cmd(tool_name)
            if tp:
                p = Path(tp)
                stage_file_or_symlink(p, stage_root)
                elf_inputs.append(p.resolve())
        for extra_bin in ("/lib/systemd/systemd-udevd", "/usr/libexec/iwd", "/usr/libexec/bluetooth/bluetoothd"):
            ep = Path(extra_bin)
            if ep.is_file():
                stage_file_or_symlink(ep, stage_root)
                elf_inputs.append(ep.resolve())

        alsa_share = Path("/usr/share/alsa")
        if alsa_share.is_dir():
            shutil.copytree(alsa_share, stage_root / "usr/share/alsa", dirs_exist_ok=True)
        for alsa_plug in glob.glob("/usr/lib/x86_64-linux-gnu/alsa-lib/*.so"):
            ap = Path(alsa_plug)
            stage_file_or_symlink(ap, stage_root)
            elf_inputs.append(ap)

        icds, icd_libs = resolve_vulkan_icds(Path("/usr/share/vulkan/icd.d"), vulkan_selection)
        for jp in icds:
            shutil.copyfile(jp, stage_root / "usr/share/vulkan/icd.d" / jp.name)
        for lp in icd_libs:
            stage_file_or_symlink(lp, stage_root)
            elf_inputs.append(lp.resolve())

    # Copy transitive ELF shared-library closure cleanly.
    for lib in sorted(resolve_elf_closure(elf_inputs)):
        stage_file_or_symlink(lib, stage_root)

    # Kernel modules (uncompressed for BusyBox compatibility + clean SquashFS/EROFS compression)
    mod_stage = stage_root / "usr/lib/modules" / kver
    (mod_stage / "extra/xnulinux").mkdir(parents=True, exist_ok=True)
    shutil.copyfile(fki_ko, mod_stage / "extra/xnulinux/fki.ko")
    shutil.copyfile(xnu_ko, mod_stage / "extra/xnulinux/xnu.ko")
    os.chmod(mod_stage / "extra/xnulinux/fki.ko", 0o644)
    os.chmod(mod_stage / "extra/xnulinux/xnu.ko", 0o644)

    staged_kos: list[Path] = []
    for rel in mod_rels:
        src = mod_root / rel
        if not src.is_file():
            continue
        out_rel = rel
        for suf in (".zst", ".xz", ".gz"):
            if out_rel.endswith(suf):
                out_rel = out_rel[: -len(suf)]
                break
        dst_ko = mod_stage / out_rel
        decompress_ko(src, dst_ko)
        staged_kos.append(src)

    for meta in ("modules.order", "modules.builtin", "modules.builtin.modinfo"):
        mp = mod_root / meta
        if mp.is_file():
            shutil.copyfile(mp, mod_stage / meta)
    depmod = _find_cmd("depmod")
    if depmod:
        subprocess.run([depmod, "-b", str(stage_root), kver], capture_output=True)

    # Minimal hardware firmware subset
    if fw_mode != "none":
        fw_dir = Path("/lib/firmware")
        for fwp in resolve_firmware_closure(staged_kos, fw_dir, fw_mode):
            stage_file_or_symlink(fwp, stage_root)

    # Base OS metadata (reproducible appliance identity)
    (stage_root / "etc/os-release").write_text(
        f'NAME="xnulinux macOS Appliance"\n'
        f'PRETTY_NAME="xnulinux macOS Appliance ({version})"\n'
        f'ID=xnulinux\n'
        f'VERSION_ID="{version}"\n'
    )
    (stage_root / "etc/passwd").write_text(
        "root:x:0:0:root:/root:/bin/sh\nnobody:x:65534:65534:nobody:/nonexistent:/usr/sbin/nologin\n"
    )
    (stage_root / "etc/group").write_text("root:x:0:\nvideo:x:44:\naudio:x:29:\ninput:x:105:\n")
    (stage_root / "etc/nsswitch.conf").write_text("passwd: files\ngroup: files\nhosts: files dns\n")
    assert_no_apple_files(stage_root)


def pack_readonly_image(stage_root: Path, out_img: Path, fstype: str) -> str:
    """Pack stage_root into a compressed read-only SquashFS or EROFS filesystem image."""
    if fstype == "auto":
        if shutil.which("mksquashfs"):
            fstype = "squashfs"
        elif shutil.which("mkfs.erofs"):
            fstype = "erofs"
        else:
            raise RuntimeError("neither mksquashfs nor mkfs.erofs is installed")

    tmp_img = out_img.with_suffix(".img.tmp")
    tmp_img.unlink(missing_ok=True)
    if fstype == "squashfs":
        mk = shutil.which("mksquashfs")
        if not mk:
            raise RuntimeError("mksquashfs is not installed")
        cp = subprocess.run(
            [mk, str(stage_root), str(tmp_img), "-noappend", "-all-root", "-comp", "zstd", "-Xcompression-level", "15", "-b", "262144", "-quiet"],
            capture_output=True,
            text=True,
        )
        if cp.returncode != 0:
            # Retry gzip if squashfs-tools lacks zstd support.
            tmp_img.unlink(missing_ok=True)
            subprocess.run(
                [mk, str(stage_root), str(tmp_img), "-noappend", "-all-root", "-comp", "gzip", "-b", "262144", "-quiet"],
                check=True,
            )
    elif fstype == "erofs":
        mk = shutil.which("mkfs.erofs")
        if not mk:
            raise RuntimeError("mkfs.erofs is not installed")
        cp = subprocess.run([mk, "-zlz4hc", str(tmp_img), str(stage_root)], capture_output=True, text=True)
        if cp.returncode != 0:
            tmp_img.unlink(missing_ok=True)
            subprocess.run([mk, str(tmp_img), str(stage_root)], check=True)
    else:
        raise ValueError(f"unsupported fstype {fstype!r}")

    os.replace(tmp_img, out_img)
    return fstype


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while chunk := f.read(1 << 20):
            h.update(chunk)
    return h.hexdigest()


def build_appliance(args: argparse.Namespace) -> dict:
    kver = args.kver
    vmlinuz = args.vmlinuz or Path(f"/boot/vmlinuz-{kver}")
    if not vmlinuz.is_file():
        raise FileNotFoundError(f"missing kernel image {vmlinuz}")
    mod_root = Path(f"/lib/modules/{kver}")
    dep_file = mod_root / "modules.dep"
    if not dep_file.is_file():
        raise FileNotFoundError(f"missing {dep_file}")
    dep_text = dep_file.read_text()

    busybox_path = Path(shutil.which("busybox") or "/bin/busybox")
    if not busybox_path.is_file():
        raise FileNotFoundError("missing busybox (install busybox-static or busybox)")

    fki_ko, xnu_ko, xnud_bin, extdisk_bin = build_modules_and_tools(
        kver, args.skip_module_build, args.skip_tool_build
    )

    early_mod_rels = parse_modules_dep(dep_text, list(EARLY_MODULE_NAMES))
    wanted_full = list(EARLY_MODULE_NAMES) + list(
        FULL_EXTRA_MODULES if args.profile == "full" else MINIMAL_EXTRA_MODULES
    )
    rootfs_mod_rels = parse_modules_dep(dep_text, wanted_full)

    out_dir = args.out_dir
    out_dir.mkdir(parents=True, exist_ok=True)
    fw_mode = args.firmware if args.firmware != "auto" else ("host" if args.profile == "full" else "none")
    vk_mode = args.vulkan_icds if args.vulkan_icds != "default" else ("auto" if args.profile == "full" else "none")

    with tempfile.TemporaryDirectory(prefix="xnu-appliance-stage-") as td:
        work = Path(td)
        stage = work / "rootfs"
        stage_rootfs(
            stage_root=stage,
            version=args.version,
            kver=kver,
            profile=args.profile,
            busybox_path=busybox_path,
            fki_ko=fki_ko,
            xnu_ko=xnu_ko,
            xnud_bin=xnud_bin,
            extdisk_bin=extdisk_bin,
            mod_rels=rootfs_mod_rels,
            mod_root=mod_root,
            fw_mode=fw_mode,
            vulkan_selection=vk_mode,
        )
        rootfs_img = out_dir / "rootfs.img"
        used_fstype = pack_readonly_image(stage, rootfs_img, args.fstype)

        initrd_path = out_dir / "initrd.cpio.zst"
        build_initramfs(work, kver, busybox_path, early_mod_rels, mod_root, initrd_path)

    # Build slot A and slot B UKIs sharing the same stub + kernel + initramfs.
    uki_mod = _load_uki_mod()
    stub_bytes = uki_mod.resolve_stub(args.stub, cache_dir=out_dir)
    linux_bytes = vmlinuz.read_bytes()
    initrd_bytes = initrd_path.read_bytes()
    osrel_bytes = (
        f'NAME="xnulinux macOS Appliance"\nID=xnulinux\nVERSION_ID="{args.version}"\n'.encode()
    )

    extra = args.cmdline_extra.strip()
    if "no5lvl" not in extra.split():
        extra = f"no5lvl {extra}".strip()

    uki_paths: dict[str, Path] = {}
    for slot in ("a", "b"):
        cmd = f"xnu.slot={slot} xnu.state=LABEL=XNULINUX-STATE xnu.ro_fstype={used_fstype} {extra}".strip()
        efi_path = out_dir / f"uki-{slot}.efi"
        uki_mod.pack_uki(
            stub_bytes,
            [
                (".osrel", osrel_bytes),
                (".cmdline", cmd.encode("utf-8") + b"\x00"),
                (".initrd", initrd_bytes),
                (".linux", linux_bytes),
            ],
            output_path=efi_path,
        )
        uki_paths[slot] = efi_path

    manifest = {
        "format_version": 1,
        "arch": "x86_64",
        "profile": args.profile,
        "image_version": args.version,
        "kver": kver,
        "fstype": used_fstype,
        "rootfs_file": rootfs_img.name,
        "rootfs_size": rootfs_img.stat().st_size,
        "rootfs_sha256": sha256_file(rootfs_img),
        "initrd_file": initrd_path.name,
        "initrd_size": initrd_path.stat().st_size,
        "initrd_sha256": sha256_file(initrd_path),
        "uki_a_file": uki_paths["a"].name,
        "uki_a_size": uki_paths["a"].stat().st_size,
        "uki_a_sha256": sha256_file(uki_paths["a"]),
        "uki_b_file": uki_paths["b"].name,
        "uki_b_size": uki_paths["b"].stat().st_size,
        "uki_b_sha256": sha256_file(uki_paths["b"]),
    }
    (out_dir / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")

    total_bytes = manifest["rootfs_size"] + manifest["uki_a_size"]
    print(
        f"x86-mk-appliance: bundle ready in {out_dir} "
        f"(profile={args.profile} fstype={used_fstype} "
        f"rootfs={manifest['rootfs_size'] >> 20} MiB "
        f"uki={manifest['uki_a_size'] >> 20} MiB "
        f"single-slot-total={total_bytes >> 20} MiB)"
    )
    if args.profile == "full" and total_bytes > (550 << 20):
        print(f"x86-mk-appliance: WARNING total single-slot footprint {total_bytes >> 20} MiB exceeds 550 MiB budget", file=sys.stderr)
    return manifest


def _default_version() -> str:
    cp = subprocess.run(["git", "-C", str(ROOT), "rev-parse", "--short", "HEAD"], text=True, capture_output=True)
    if cp.returncode == 0 and cp.stdout.strip():
        return cp.stdout.strip()
    return "dev"


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Build immutable SquashFS/EROFS + UKI A/B appliance bundle.")
    ap.add_argument("--out-dir", type=Path, default=ROOT / "build/appliance")
    ap.add_argument("--version", default=_default_version())
    ap.add_argument("--kver", default=os.uname().release)
    ap.add_argument("--vmlinuz", type=Path, default=None)
    ap.add_argument("--fstype", choices=("auto", "squashfs", "erofs"), default="auto")
    ap.add_argument("--profile", choices=("full", "minimal"), default="full")
    ap.add_argument("--firmware", choices=("auto", "host", "common", "none"), default="auto")
    ap.add_argument("--vulkan-icds", default="default")
    ap.add_argument("--stub", default="auto")
    ap.add_argument("--cmdline-extra", default="quiet loglevel=3 vt.global_cursor_default=0")
    ap.add_argument("--skip-module-build", action="store_true")
    ap.add_argument("--skip-tool-build", action="store_true")
    args = ap.parse_args(argv)
    build_appliance(args)
    return 0


if __name__ == "__main__":
    sys.exit(main())
