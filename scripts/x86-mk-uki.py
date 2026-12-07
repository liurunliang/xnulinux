#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build and inspect x86_64 Unified Kernel Images (UKI PE32+).

Packs `.osrel`, `.cmdline`, `.initrd`, and `.linux` sections into an x86_64
UEFI PE32+ executable backed either by xnulinux's freestanding stub
(`tools/uki/xnu-uki-stub.c`, compiled with clang + lld-link) or an external
UEFI stub binary (such as systemd-boot's `linuxx64.efi.stub`).
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_STUB_SRC = ROOT / "tools/uki/xnu-uki-stub.c"
SYSTEMD_STUB_CANDIDATES = (
    Path("/usr/lib/systemd/boot/efi/linuxx64.efi.stub"),
    Path("/lib/systemd/boot/efi/linuxx64.efi.stub"),
)

IMAGE_FILE_MACHINE_AMD64 = 0x8664
PE32PLUS_MAGIC = 0x20B
EFI_SUBSYSTEM_APPLICATION = 10
IMAGE_DLLCHARACTERISTICS_NX_COMPAT = 0x0100
IMAGE_SCN_CNT_INITIALIZED_DATA = 0x00000040
IMAGE_SCN_MEM_READ = 0x40000000


def align_up(val: int, align: int) -> int:
    if align <= 1:
        return val
    return (val + align - 1) & ~(align - 1)


def compute_pe_checksum(image: bytes, checksum_offset: int) -> int:
    """Compute the standard 16-bit carry-folded PE/COFF checksum."""
    buf = bytearray(image)
    if len(buf) % 2:
        buf.append(0)
    csum = 0
    for off in range(0, len(buf), 2):
        if checksum_offset <= off < checksum_offset + 4:
            continue
        csum += struct.unpack_from("<H", buf, off)[0]
        csum = (csum & 0xFFFF) + (csum >> 16)
    csum = (csum & 0xFFFF) + (csum >> 16)
    return (csum + len(image)) & 0xFFFFFFFF


def _find_tool(candidates: tuple[str, ...]) -> str | None:
    for name in candidates:
        found = shutil.which(name)
        if found:
            return found
    return None


def compile_builtin_stub(out_efi: Path, src: Path = DEFAULT_STUB_SRC) -> Path:
    """Compile tools/uki/xnu-uki-stub.c into a standalone PE32+ EFI app."""
    clang = _find_tool(("clang", "clang-19"))
    lld_link = _find_tool(("lld-link", "lld-link-19"))
    if not clang or not lld_link:
        raise RuntimeError(
            "x86-mk-uki: clang and lld-link are required to compile the built-in UEFI UKI stub"
        )
    if not src.is_file():
        raise FileNotFoundError(f"x86-mk-uki: missing UKI stub source {src}")

    out_efi = Path(out_efi)
    out_efi.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="xnu-uki-stub-") as td:
        obj = Path(td) / "xnu-uki-stub.obj"
        tmp_efi = Path(td) / "xnu-uki-stub.efi"
        subprocess.run(
            [
                clang,
                "-target",
                "x86_64-unknown-windows",
                "-ffreestanding",
                "-fno-builtin",
                "-fno-stack-protector",
                "-mno-stack-arg-probe",
                "-mno-red-zone",
                "-mno-sse",
                "-fshort-wchar",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-O2",
                "-c",
                str(src),
                "-o",
                str(obj),
            ],
            check=True,
        )
        subprocess.run(
            [
                lld_link,
                "-subsystem:efi_application",
                "-nodefaultlib",
                "-entry:efi_main",
                f"-out:{tmp_efi}",
                str(obj),
            ],
            check=True,
        )
        shutil.copyfile(tmp_efi, out_efi)
    return out_efi


def resolve_stub(stub_mode: str, cache_dir: Path | None = None) -> bytes:
    """Resolve the UEFI stub bytes from mode (auto|builtin|systemd|PATH)."""
    if stub_mode == "builtin":
        target = (cache_dir or Path(tempfile.gettempdir())) / "xnu-uki-stub.efi"
        compile_builtin_stub(target)
        return target.read_bytes()
    if stub_mode == "systemd":
        for p in SYSTEMD_STUB_CANDIDATES:
            if p.is_file():
                return p.read_bytes()
        raise FileNotFoundError("x86-mk-uki: systemd-boot linuxx64.efi.stub not found")
    if stub_mode == "auto":
        clang = _find_tool(("clang", "clang-19"))
        lld_link = _find_tool(("lld-link", "lld-link-19"))
        if clang and lld_link and DEFAULT_STUB_SRC.is_file():
            with tempfile.TemporaryDirectory(prefix="xnu-uki-auto-") as td:
                efi_path = Path(td) / "xnu-uki-stub.efi"
                compile_builtin_stub(efi_path)
                return efi_path.read_bytes()
        for p in SYSTEMD_STUB_CANDIDATES:
            if p.is_file():
                return p.read_bytes()
        raise RuntimeError(
            "x86-mk-uki: neither clang/lld-link (builtin stub) nor systemd linuxx64.efi.stub found"
        )
    p = Path(stub_mode)
    if not p.is_file():
        raise FileNotFoundError(f"x86-mk-uki: stub file not found: {p}")
    return p.read_bytes()


def pack_uki(
    stub_bytes: bytes,
    sections: list[tuple[str, bytes]],
    output_path: Path | None = None,
) -> bytes:
    """Append PE sections (e.g. .osrel, .cmdline, .initrd, .linux) to an EFI stub."""
    if len(stub_bytes) < 0x100 or stub_bytes[:2] != b"MZ":
        raise ValueError("x86-mk-uki: stub does not start with MZ header")

    pe_off = struct.unpack_from("<I", stub_bytes, 0x3C)[0]
    if pe_off + 24 > len(stub_bytes) or stub_bytes[pe_off : pe_off + 4] != b"PE\0\0":
        raise ValueError("x86-mk-uki: invalid PE signature in stub")

    mach, nsec, timedate, symtab, nsyms, opt_sz, chars = struct.unpack_from(
        "<HHIIIHH", stub_bytes, pe_off + 4
    )
    if mach != IMAGE_FILE_MACHINE_AMD64:
        raise ValueError(f"x86-mk-uki: unsupported COFF machine {hex(mach)} (expected x86_64)")
    opt_off = pe_off + 24
    magic = struct.unpack_from("<H", stub_bytes, opt_off)[0]
    if magic != PE32PLUS_MAGIC or opt_sz < 112:
        raise ValueError(f"x86-mk-uki: unsupported OptionalHeader magic {hex(magic)}")

    sec_align, file_align = struct.unpack_from("<II", stub_bytes, opt_off + 32)
    size_of_image, size_of_headers = struct.unpack_from("<II", stub_bytes, opt_off + 56)
    subsys, dll_chars = struct.unpack_from("<HH", stub_bytes, opt_off + 68)
    sec_table_off = opt_off + opt_sz

    existing_secs = []
    min_raw_ptr = len(stub_bytes)
    max_va_end = align_up(size_of_headers, sec_align)
    for i in range(nsec):
        off = sec_table_off + i * 40
        raw_hdr = bytearray(stub_bytes[off : off + 40])
        name = bytes(raw_hdr[:8]).rstrip(b"\0").decode("ascii", errors="replace")
        vsize, va, rsize, rptr = struct.unpack_from("<IIII", raw_hdr, 8)
        payload = stub_bytes[rptr : rptr + rsize] if rptr and rsize else b""
        if rptr and rptr < min_raw_ptr:
            min_raw_ptr = rptr
        span = max(vsize, rsize)
        if va + span > max_va_end:
            max_va_end = va + span
        existing_secs.append([name, vsize, va, rsize, rptr, raw_hdr, payload])

    append_list = [(n, d) for n, d in sections if d is not None]
    existing_names = {s[0] for s in existing_secs}
    for name, _ in append_list:
        if len(name.encode("ascii")) > 8:
            raise ValueError(f"x86-mk-uki: PE section name too long: {name!r}")
        if name in existing_names:
            raise ValueError(f"x86-mk-uki: stub already contains section {name!r}")

    total_nsec = nsec + len(append_list)
    new_sec_table_end = sec_table_off + total_nsec * 40
    new_headers_size = align_up(max(size_of_headers, new_sec_table_end), file_align)
    raw_shift = (
        align_up(new_headers_size - min_raw_ptr, file_align)
        if min_raw_ptr < new_headers_size and existing_secs
        else 0
    )

    out = bytearray(new_headers_size)
    out[: min(len(stub_bytes), sec_table_off)] = stub_bytes[: min(len(stub_bytes), sec_table_off)]

    # Rebuild existing section payloads shifted to stay strictly past expanded headers.
    max_raw_end = new_headers_size
    for idx, sec in enumerate(existing_secs):
        name, vsize, va, rsize, rptr, raw_hdr, payload = sec
        if rptr:
            new_rptr = rptr + raw_shift
            padded_end = new_rptr + len(payload)
            if padded_end > len(out):
                out.extend(b"\0" * (padded_end - len(out)))
            out[new_rptr:padded_end] = payload
            struct.pack_into("<I", raw_hdr, 20, new_rptr)
            if padded_end > max_raw_end:
                max_raw_end = padded_end
        hdr_off = sec_table_off + idx * 40
        out[hdr_off : hdr_off + 40] = raw_hdr

    cur_raw = align_up(max(len(out), max_raw_end), file_align)
    if cur_raw > len(out):
        out.extend(b"\0" * (cur_raw - len(out)))
    cur_va = align_up(max_va_end, sec_align)

    for idx_rel, (name, data) in enumerate(append_list):
        idx = nsec + idx_rel
        vsize = len(data)
        rsize = align_up(vsize, file_align)
        if rsize == 0:
            rsize = file_align
        out.extend(data)
        if rsize > vsize:
            out.extend(b"\0" * (rsize - vsize))

        sec_hdr = bytearray(40)
        name_bytes = name.encode("ascii")
        sec_hdr[: len(name_bytes)] = name_bytes
        struct.pack_into(
            "<IIIIIIHHI",
            sec_hdr,
            8,
            vsize,
            cur_va,
            rsize,
            cur_raw,
            0,
            0,
            0,
            0,
            IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ,
        )
        hdr_off = sec_table_off + idx * 40
        out[hdr_off : hdr_off + 40] = sec_hdr

        cur_raw += rsize
        cur_va = align_up(cur_va + max(vsize, rsize), sec_align)

    # Update PE headers, NX_COMPAT, SizeOfImage, and recompute PE checksum.
    struct.pack_into("<H", out, pe_off + 4 + 2, total_nsec)
    struct.pack_into("<II", out, opt_off + 56, cur_va, new_headers_size)
    struct.pack_into("<H", out, opt_off + 70, dll_chars | IMAGE_DLLCHARACTERISTICS_NX_COMPAT)
    checksum_off = opt_off + 64
    csum = compute_pe_checksum(out, checksum_off)
    struct.pack_into("<I", out, checksum_off, csum)

    result = bytes(out)
    if output_path is not None:
        output_path = Path(output_path)
        output_path.parent.mkdir(parents=True, exist_ok=True)
        tmp = output_path.with_suffix(output_path.suffix + ".tmp")
        tmp.write_bytes(result)
        os.replace(tmp, output_path)
    return result


def inspect_uki(efi_path: Path) -> dict:
    """Parse and verify a PE32+ UKI image, returning metadata and section hashes."""
    data = Path(efi_path).read_bytes()
    if len(data) < 0x100 or data[:2] != b"MZ":
        raise ValueError(f"{efi_path}: missing MZ signature")
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe_off : pe_off + 4] != b"PE\0\0":
        raise ValueError(f"{efi_path}: missing PE signature")
    mach, nsec, _, _, _, opt_sz, _ = struct.unpack_from("<HHIIIHH", data, pe_off + 4)
    opt_off = pe_off + 24
    magic = struct.unpack_from("<H", data, opt_off)[0]
    size_of_image, size_of_headers, recorded_csum = struct.unpack_from("<III", data, opt_off + 56)
    subsys, dll_chars = struct.unpack_from("<HH", data, opt_off + 68)
    expected_csum = compute_pe_checksum(data, opt_off + 64)

    sec_table_off = opt_off + opt_sz
    sections = []
    decoded = {}
    for i in range(nsec):
        off = sec_table_off + i * 40
        name = data[off : off + 8].rstrip(b"\0").decode("ascii", errors="replace")
        vsize, va, rsize, rptr = struct.unpack_from("<IIII", data, off + 8)
        content = data[rptr : rptr + vsize] if rptr and vsize else b""
        sha = hashlib.sha256(content).hexdigest()
        sections.append(
            {
                "name": name,
                "virtual_address": va,
                "virtual_size": vsize,
                "raw_offset": rptr,
                "raw_size": rsize,
                "sha256": sha,
            }
        )
        if name in (".cmdline", ".osrel"):
            decoded[name] = content.rstrip(b"\x00").decode("utf-8", errors="replace").strip()

    return {
        "path": str(efi_path),
        "file_size": len(data),
        "machine": hex(mach),
        "magic": hex(magic),
        "subsystem": subsys,
        "nx_compat": bool(dll_chars & IMAGE_DLLCHARACTERISTICS_NX_COMPAT),
        "size_of_headers": size_of_headers,
        "size_of_image": size_of_image,
        "checksum": recorded_csum,
        "expected_checksum": expected_csum,
        "checksum_valid": recorded_csum == expected_csum,
        "sections": sections,
        "cmdline": decoded.get(".cmdline", ""),
        "osrel": decoded.get(".osrel", ""),
    }


def _read_text_or_at_file(val: str) -> bytes:
    if val.startswith("@"):
        return Path(val[1:]).read_bytes()
    return val.encode("utf-8")


def _sign_pe(efi_path: Path, key: Path, cert: Path) -> None:
    sbsign = shutil.which("sbsign")
    if not sbsign:
        raise RuntimeError("x86-mk-uki: --sign-key requested but sbsign is not installed")
    signed = efi_path.with_suffix(".signed.tmp")
    subprocess.run(
        [sbsign, "--key", str(key), "--cert", str(cert), "--output", str(signed), str(efi_path)],
        check=True,
    )
    os.replace(signed, efi_path)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Build or inspect an x86_64 UEFI UKI PE32+ image.")
    sub = ap.add_subparsers(dest="cmd", required=True)

    bp = sub.add_parser("build", help="Pack a UKI from vmlinuz, initrd, and cmdline")
    bp.add_argument("--linux", required=True, type=Path, help="Path to x86_64 vmlinuz PE image")
    bp.add_argument("--initrd", type=Path, default=None, help="Path to initramfs archive")
    bp.add_argument("--cmdline", required=True, help="Kernel cmdline string or @path/to/file")
    bp.add_argument(
        "--osrel",
        default="NAME=\"xnulinux Appliance\"\nID=xnulinux\n",
        help="os-release string or @path/to/file",
    )
    bp.add_argument("--stub", default="auto", help="Stub mode: auto, builtin, systemd, or path")
    bp.add_argument("--output", required=True, type=Path, help="Output .efi path")
    bp.add_argument("--sign-key", type=Path, default=None, help="Optional sbsign private key")
    bp.add_argument("--sign-cert", type=Path, default=None, help="Optional sbsign X.509 cert")

    ip = sub.add_parser("inspect", help="Inspect and verify a UKI .efi file")
    ip.add_argument("efi", type=Path)
    ip.add_argument("--json", action="store_true")

    args = ap.parse_args(argv)
    if args.cmd == "build":
        if bool(args.sign_key) != bool(args.sign_cert):
            ap.error("--sign-key and --sign-cert must be provided together")
        linux_bytes = args.linux.read_bytes()
        if linux_bytes[:2] != b"MZ":
            raise ValueError(f"x86-mk-uki: --linux {args.linux} lacks CONFIG_EFI_STUB MZ header")
        cmdline_bytes = _read_text_or_at_file(args.cmdline).rstrip(b"\r\n\x00") + b"\x00"
        osrel_bytes = _read_text_or_at_file(args.osrel)
        sections: list[tuple[str, bytes]] = [
            (".osrel", osrel_bytes),
            (".cmdline", cmdline_bytes),
        ]
        if args.initrd is not None:
            sections.append((".initrd", args.initrd.read_bytes()))
        sections.append((".linux", linux_bytes))

        stub_bytes = resolve_stub(args.stub, cache_dir=args.output.parent)
        pack_uki(stub_bytes, sections, output_path=args.output)
        if args.sign_key and args.sign_cert:
            _sign_pe(args.output, args.sign_key, args.sign_cert)
        info = inspect_uki(args.output)
        print(
            f"x86-mk-uki: wrote {args.output} ({info['file_size'] >> 20} MiB, "
            f"{len(info['sections'])} sections, checksum={'ok' if info['checksum_valid'] else 'BAD'})"
        )
        return 0

    if args.cmd == "inspect":
        info = inspect_uki(args.efi)
        if args.json:
            print(json.dumps(info, indent=2))
        else:
            print(
                f"UKI {info['path']}: {info['file_size']} bytes, machine={info['machine']}, "
                f"nx_compat={info['nx_compat']}, checksum={'OK' if info['checksum_valid'] else 'BAD'}"
            )
            for s in info["sections"]:
                print(
                    f"  {s['name']:8s} va={hex(s['virtual_address'])} "
                    f"vsz={s['virtual_size']} sha256={s['sha256'][:16]}..."
                )
            if info["cmdline"]:
                print(f"  cmdline: {info['cmdline']}")
        return 0 if info["checksum_valid"] else 1

    return 2


if __name__ == "__main__":
    sys.exit(main())
