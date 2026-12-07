#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Unit tests for scripts/x86-mk-uki.py and scripts/x86-mk-appliance.py."""

import importlib.util
import json
from pathlib import Path
import shutil
import struct
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


def _load_mod(name: str, rel: str):
    spec = importlib.util.spec_from_file_location(name, ROOT / rel)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


x86_mk_uki = _load_mod("x86_mk_uki", "scripts/x86-mk-uki.py")
x86_mk_app = _load_mod("x86_mk_appliance", "scripts/x86-mk-appliance.py")


def build_synthetic_pe32plus_stub(text_payload: bytes = b"\xc3") -> bytes:
    """Create a valid minimal PE32+ EFI stub whose SizeOfHeaders == first PointerToRawData == 512."""
    file_align = 0x200
    sec_align = 0x1000
    pe_off = 0x80
    opt_sz = 0xF0
    nsec = 1
    headers_sz = 0x200
    text_rsize = x86_mk_uki.align_up(len(text_payload), file_align)
    size_of_image = x86_mk_uki.align_up(0x1000 + max(len(text_payload), text_rsize), sec_align)

    buf = bytearray(headers_sz + text_rsize)
    buf[0:2] = b"MZ"
    struct.pack_into("<I", buf, 0x3C, pe_off)
    buf[pe_off : pe_off + 4] = b"PE\0\0"
    struct.pack_into("<HHIIIHH", buf, pe_off + 4, 0x8664, nsec, 0, 0, 0, opt_sz, 0x0022)

    opt_off = pe_off + 24
    struct.pack_into("<HBB", buf, opt_off, 0x20B, 1, 0)
    struct.pack_into("<I", buf, opt_off + 16, 0x1000)  # AddressOfEntryPoint
    struct.pack_into("<Q", buf, opt_off + 24, 0x140000000)  # ImageBase
    struct.pack_into("<II", buf, opt_off + 32, sec_align, file_align)
    struct.pack_into("<II", buf, opt_off + 56, size_of_image, headers_sz)
    struct.pack_into("<HH", buf, opt_off + 68, 10, 0)  # EFI_APPLICATION, NX_COMPAT initially unset
    struct.pack_into("<I", buf, opt_off + 108, 16)

    sec_off = opt_off + opt_sz
    sec_hdr = bytearray(40)
    sec_hdr[:5] = b".text"
    struct.pack_into(
        "<IIIIIIHHI",
        sec_hdr,
        8,
        len(text_payload),
        0x1000,
        text_rsize,
        headers_sz,
        0,
        0,
        0,
        0,
        0x60000020,
    )
    buf[sec_off : sec_off + 40] = sec_hdr
    buf[headers_sz : headers_sz + len(text_payload)] = text_payload
    csum = x86_mk_uki.compute_pe_checksum(bytes(buf), opt_off + 64)
    struct.pack_into("<I", buf, opt_off + 64, csum)
    return bytes(buf)


def build_minimal_elf64(interp: str | None, needed: list[str], rpaths: list[str] | None = None) -> bytes:
    """Create a tiny valid ELF64 file with PT_LOAD, optional PT_INTERP, and PT_DYNAMIC."""
    base_va = 0x400000
    ehdr_sz = 64
    phdr_sz = 56
    n_phdrs = 2 + (1 if interp else 0)
    cur_off = ehdr_sz + n_phdrs * phdr_sz

    strtab = bytearray(b"\x00")
    def add_str(s: str) -> int:
        idx = len(strtab)
        strtab.extend(s.encode("utf-8") + b"\x00")
        return idx

    needed_idxs = [add_str(lib) for lib in needed]
    rpath_idx = add_str(":".join(rpaths)) if rpaths else None

    dyn_entries: list[tuple[int, int]] = []
    for idx in needed_idxs:
        dyn_entries.append((x86_mk_app.DT_NEEDED, idx))
    if rpath_idx is not None:
        dyn_entries.append((x86_mk_app.DT_RUNPATH, rpath_idx))

    interp_bytes = (interp.encode("utf-8") + b"\x00") if interp else b""
    interp_off = cur_off
    cur_off += len(interp_bytes)
    cur_off = (cur_off + 7) & ~7

    dyn_off = cur_off
    # Reserve space for needed + optional runpath + DT_STRTAB + DT_NULL
    n_dyn = len(dyn_entries) + 2
    dyn_sz = n_dyn * 16
    cur_off += dyn_sz
    strtab_off = cur_off
    total_sz = strtab_off + len(strtab)

    dyn_entries.append((x86_mk_app.DT_STRTAB, base_va + strtab_off))
    dyn_entries.append((x86_mk_app.DT_NULL, 0))

    buf = bytearray(total_sz)
    buf[0:16] = b"\x7fELF\x02\x01\x01" + b"\x00" * 9
    struct.pack_into("<HHIQQQIHHHHHH", buf, 16, 3, 62, 1, 0, ehdr_sz, 0, 0, ehdr_sz, phdr_sz, n_phdrs, 0, 0, 0)

    p_cursor = ehdr_sz
    # PT_LOAD covering full file
    struct.pack_into("<IIQQQQQQ", buf, p_cursor, x86_mk_app.PT_LOAD, 5, 0, base_va, base_va, total_sz, total_sz, 0x1000)
    p_cursor += phdr_sz
    if interp:
        struct.pack_into(
            "<IIQQQQQQ", buf, p_cursor,
            x86_mk_app.PT_INTERP, 4, interp_off, base_va + interp_off, base_va + interp_off,
            len(interp_bytes), len(interp_bytes), 1,
        )
        p_cursor += phdr_sz
        buf[interp_off : interp_off + len(interp_bytes)] = interp_bytes
    struct.pack_into(
        "<IIQQQQQQ", buf, p_cursor,
        x86_mk_app.PT_DYNAMIC, 6, dyn_off, base_va + dyn_off, base_va + dyn_off, dyn_sz, dyn_sz, 8,
    )
    for i, (tag, val) in enumerate(dyn_entries):
        struct.pack_into("<qQ", buf, dyn_off + i * 16, tag, val)
    buf[strtab_off : strtab_off + len(strtab)] = strtab
    return bytes(buf)


class TestUkiAndAppliance(unittest.TestCase):
    def test_pack_and_inspect_uki_header_expansion(self):
        # 512B header stub (104B room < 200B for 5 sections) forces raw offset shift of .text
        text_magic = b"\x48\x89\xf8\xc3" * 20
        stub = build_synthetic_pe32plus_stub(text_magic)
        with tempfile.TemporaryDirectory() as td:
            out_efi = Path(td) / "out.efi"
            packed = x86_mk_uki.pack_uki(
                stub,
                [
                    (".osrel", b"ID=xnulinux\n"),
                    (".cmdline", b"xnu.slot=b no5lvl quiet\x00"),
                    (".initrd", b"INITRD_PAYLOAD_1234"),
                    (".linux", b"MZ" + b"\x90" * 100),
                ],
                output_path=out_efi,
            )
            info = x86_mk_uki.inspect_uki(out_efi)
            self.assertEqual(info["machine"], "0x8664")
            self.assertEqual(info["subsystem"], 10)
            self.assertTrue(info["nx_compat"])
            self.assertTrue(info["checksum_valid"])
            self.assertEqual(info["size_of_headers"], 0x400)
            self.assertEqual([s["name"] for s in info["sections"]], [".text", ".osrel", ".cmdline", ".initrd", ".linux"])
            self.assertEqual(info["cmdline"], "xnu.slot=b no5lvl quiet")
            # Confirm original .text bytes survived the header expansion shift intact
            text_sec = info["sections"][0]
            self.assertEqual(packed[text_sec["raw_offset"] : text_sec["raw_offset"] + text_sec["virtual_size"]], text_magic)

            # Corrupt 1 byte -> checksum check must catch it
            corrupt = bytearray(packed)
            corrupt[-1] ^= 0x55
            bad_efi = Path(td) / "bad.efi"
            bad_efi.write_bytes(corrupt)
            self.assertFalse(x86_mk_uki.inspect_uki(bad_efi)["checksum_valid"])

    def test_compile_builtin_uki_stub_if_available(self):
        if not (shutil.which("clang") and shutil.which("lld-link")):
            self.skipTest("clang/lld-link not installed")
        with tempfile.TemporaryDirectory() as td:
            stub_efi = Path(td) / "stub.efi"
            x86_mk_uki.compile_builtin_stub(stub_efi)
            packed_efi = Path(td) / "app.efi"
            x86_mk_uki.pack_uki(
                stub_efi.read_bytes(),
                [
                    (".osrel", b"ID=xnulinux\n"),
                    (".cmdline", b"xnu.slot=a no5lvl\x00"),
                    (".initrd", b"cpio-bytes"),
                    (".linux", b"MZ" + b"\x00" * 512),
                ],
                output_path=packed_efi,
            )
            info = x86_mk_uki.inspect_uki(packed_efi)
            self.assertTrue(info["checksum_valid"])
            self.assertEqual(info["subsystem"], 10)
            self.assertTrue(info["nx_compat"])
            self.assertEqual(info["cmdline"], "xnu.slot=a no5lvl")

    def test_parse_modules_dep_topological_order(self):
        dep_text = """
kernel/fs/ext4/ext4.ko.zst: kernel/fs/mbcache.ko.zst kernel/fs/jbd2/jbd2.ko.zst kernel/crypto/crc16.ko.zst
kernel/fs/jbd2/jbd2.ko.zst: kernel/crypto/crc16.ko.zst
kernel/fs/mbcache.ko.zst:
kernel/crypto/crc16.ko.zst:
kernel/fs/overlayfs/overlay.ko.xz:
"""
        order = x86_mk_app.parse_modules_dep(dep_text, ["ext4", "overlay"])
        self.assertEqual(len(order), 5)
        self.assertEqual(len(set(order)), 5)
        idx = {x86_mk_app.normalize_mod_name(p): i for i, p in enumerate(order)}
        self.assertLess(idx["crc16"], idx["jbd2"])
        self.assertLess(idx["jbd2"], idx["ext4"])
        self.assertLess(idx["mbcache"], idx["ext4"])
        self.assertIn("overlay", idx)

    def test_pure_elf_closure_and_no_apple_files(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            libdir = root / "lib"
            libdir.mkdir()
            interp = libdir / "ld-linux-x86-64.so.2"
            libfoo = libdir / "libfoo.so.1"
            libbar = libdir / "libbar.so.2"
            appbin = root / "app"

            interp.write_bytes(build_minimal_elf64(None, []))
            libbar.write_bytes(build_minimal_elf64(None, []))
            libfoo.write_bytes(build_minimal_elf64(None, ["libbar.so.2"]))
            appbin.write_bytes(build_minimal_elf64(str(interp), ["libfoo.so.1"]))

            deps = x86_mk_app.resolve_elf_closure([appbin], search_dirs=[libdir], allow_ldd=False)
            self.assertEqual(deps, {interp, libfoo, libbar})
            self.assertNotIn(appbin, deps)

            # Check forbidden Apple binary guard
            stage = root / "stage"
            (stage / "usr/bin").mkdir(parents=True)
            (stage / "usr/bin/xnud").write_text("ok")
            x86_mk_app.assert_no_apple_files(stage)

            (stage / "usr/lib/kc-x86_64.bin").mkdir(parents=True, exist_ok=True)
            (stage / "usr/lib/kc-x86_64.bin").rmdir()
            (stage / "usr/lib/kc-x86_64.bin").write_bytes(b"macho")
            with self.assertRaises(RuntimeError):
                x86_mk_app.assert_no_apple_files(stage)

    def test_resolve_vulkan_icds_auto(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            icd_dir = root / "icd.d"
            lib_dir = root / "libs"
            sysfs = root / "sys"
            icd_dir.mkdir()
            lib_dir.mkdir()
            (sysfs / "class/drm/renderD128/device").mkdir(parents=True)
            (sysfs / "class/drm/renderD128/device/vendor").write_text("0x8086\n")

            intel_so = lib_dir / "libvulkan_intel.so"
            radeon_so = lib_dir / "libvulkan_radeon.so"
            virtio_so = lib_dir / "libvulkan_virtio.so"
            for p in (intel_so, radeon_so, virtio_so):
                p.write_bytes(b"\x7fELF")

            for name, so in (("intel_icd.json", intel_so), ("radeon_icd.json", radeon_so), ("virtio_icd.json", virtio_so)):
                (icd_dir / name).write_text(json.dumps({"ICD": {"library_path": str(so)}}))

            jsons, libs = x86_mk_app.resolve_vulkan_icds(icd_dir, "auto", sysfs_root=sysfs)
            self.assertEqual([p.name for p in jsons], ["intel_icd.json", "virtio_icd.json"])
            self.assertEqual(libs, [intel_so, virtio_so])


if __name__ == "__main__":
    unittest.main()
