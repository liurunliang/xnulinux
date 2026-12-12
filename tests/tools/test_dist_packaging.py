#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Unit tests for x86_host_util, x86-apple-fetch, x86-kit, and x86-package-dist."""
from __future__ import annotations

import gzip
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import importlib.util
import io
import json
import lzma
import os
from pathlib import Path
import plistlib
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import unittest
import uuid
import xml.etree.ElementTree as ET
import zipfile
import zlib

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts"))


def _load_mod(name: str, rel_path: str):
    spec = importlib.util.spec_from_file_location(name, ROOT / rel_path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


host_util = _load_mod("x86_host_util", "scripts/x86_host_util.py")
apple_fetch = _load_mod("x86_apple_fetch", "scripts/x86-apple-fetch.py")
x86_kit = _load_mod("x86_kit", "scripts/x86-kit.py")
tc_mod = _load_mod("x86_trustcache", "scripts/x86-trustcache.py")
pkg_dist = _load_mod("x86_package_dist", "scripts/x86-package-dist.py")


def _make_trustcache_v2(hashes: list[bytes]) -> bytes:
    entries = {h[:20]: (2, 0, 0) for h in hashes}
    tc = tc_mod.TrustCacheV2(version=2, tc_uuid=uuid.uuid4().bytes, entries=entries)
    return tc_mod.serialize_trustcache(tc)


def _wrap_im4p_trst(payload: bytes) -> bytes:
    """Minimal DER-like wrapper accepted by unwrap_im4p_trustcache()."""
    def der_len(n: int) -> bytes:
        if n < 0x80:
            return bytes([n])
        b = n.to_bytes((n.bit_length() + 7) // 8, "big")
        return bytes([0x80 | len(b)]) + b

    def ia5(s: bytes) -> bytes:
        return b"\x16" + der_len(len(s)) + s

    def octs(d: bytes) -> bytes:
        return b"\x04" + der_len(len(d)) + d

    return b"\x30\x80" + ia5(b"IM4P") + ia5(b"trst") + ia5(b"tcache") + octs(payload)


def _make_macho(filetype: int, *, signed: bool = False, entitlements: dict | None = None, payload: bytes = b"test") -> bytes:
    """Build minimal valid x86_64 Mach-O (and optionally Apple-compatible ad-hoc signature)."""
    if not signed:
        buf = bytearray(max(64, 32 + len(payload)))
        struct.pack_into("<8I", buf, 0, 0xFEEDFACF, 0x01000007, 3, filetype, 0, 0, 0, 0)
        buf[32 : 32 + len(payload)] = payload
        return bytes(buf)

    code_limit = 4096
    buf = bytearray(code_limit)
    struct.pack_into("<8I", buf, 0, tc_mod.MH_MAGIC_64, 0x01000007, 3, filetype, 3, 72 + 72 + 16, 0, 0)
    struct.pack_into(
        "<2I16s4Q4I",
        buf,
        32,
        tc_mod.LC_SEGMENT_64,
        72,
        b"__TEXT".ljust(16, b"\0"),
        0x100000000,
        4096,
        0,
        4096,
        5,
        5,
        0,
        0,
    )
    struct.pack_into(
        "<2I16s4Q4I",
        buf,
        104,
        tc_mod.LC_SEGMENT_64,
        72,
        b"__LINKEDIT".ljust(16, b"\0"),
        0x100001000,
        4096,
        4096,
        0,
        1,
        1,
        0,
        0,
    )
    buf[256 : 256 + len(payload)] = payload

    ident = b"com.xnulinux.synth\x00"
    cd_hdr = tc_mod.CS_CD_HEADER_SIZE
    cd_len = cd_hdr + len(ident) + 32
    sb_len = 12 + 8 + cd_len
    struct.pack_into("<Q", buf, 104 + 48, sb_len)
    struct.pack_into("<4I", buf, 176, tc_mod.LC_CODE_SIGNATURE, 16, code_limit, sb_len)
    cd = struct.pack(
        tc_mod.CS_CD_HEADER_FMT,
        tc_mod.CSMAGIC_CODEDIRECTORY,
        cd_len,
        tc_mod.CS_CD_VERSION_EXECSEG,
        tc_mod.CS_ADHOC,
        cd_hdr + len(ident),
        cd_hdr,
        0,
        1,
        code_limit,
        32,
        tc_mod.CS_HASHTYPE_SHA256,
        0,
        12,
        0,
        0,
        0,
        0,
        0,
        0,
        4096,
        1 if filetype == 2 else 0,
    ) + ident + hashlib.sha256(bytes(buf[:code_limit])).digest()
    sb = struct.pack(">3I", tc_mod.CSMAGIC_EMBEDDED_SIGNATURE, sb_len, 1) + struct.pack(">2I", tc_mod.CSSLOT_CODEDIRECTORY, 20) + cd
    signed_bytes, _ = tc_mod.sign_macho_adhoc(bytes(buf) + sb, identifier="com.xnulinux.synth", entitlements=entitlements)
    return signed_bytes


def _make_cnkl(data: bytes, chunk_size: int = 1024) -> bytes:
    chunks = []
    for off in range(0, len(data), chunk_size):
        piece = data[off : off + chunk_size]
        chunks.append((len(piece), hashlib.sha256(piece).digest()))
    hdr = struct.pack(
        apple_fetch.CNKL_HEADER_FMT,
        b"CNKL",
        apple_fetch.CNKL_HEADER_SIZE,
        1,
        1,
        0,
        0,
        len(chunks),
        apple_fetch.CNKL_HEADER_SIZE,
        apple_fetch.CNKL_HEADER_SIZE + len(chunks) * apple_fetch.CNKL_ENTRY_SIZE,
    )
    tbl = b"".join(struct.pack(apple_fetch.CNKL_ENTRY_FMT, clen, dig) for clen, dig in chunks)
    return hdr + tbl + b"SIG0" * 4


def _shift_zip_offsets(raw_zip: bytes, prefix_bytes: int) -> bytes:
    """Shift local-header & central-directory offsets inside a small zip by prefix_bytes."""
    eocd_pos = raw_zip.rfind(b"PK\x05\x06")
    assert eocd_pos >= 0
    buf = bytearray(raw_zip)
    cd_count = struct.unpack_from("<H", buf, eocd_pos + 10)[0]
    cd_size, cd_off = struct.unpack_from("<II", buf, eocd_pos + 12)
    struct.pack_into("<I", buf, eocd_pos + 16, cd_off + prefix_bytes)
    pos = cd_off
    for _ in range(cd_count):
        assert buf[pos : pos + 4] == b"PK\x01\x02"
        fn_len, ex_len, cmt_len = struct.unpack_from("<HHH", buf, pos + 28)
        old_lhoff = struct.unpack_from("<I", buf, pos + 42)[0]
        struct.pack_into("<I", buf, pos + 42, old_lhoff + prefix_bytes)
        pos += 46 + fn_len + ex_len + cmt_len
    assert pos == cd_off + cd_size
    return bytes(buf)


def _build_synthetic_pkg(tc_payload: bytes, ver: str = "26.7.3", bld: str = "25G342") -> bytes:
    """Create a tiny valid InstallAssistant.pkg (xar -> UDIF w/ sparse 1 GiB zero run -> HFS+ -> update.zip)."""
    zip_buf = io.BytesIO()
    with zipfile.ZipFile(zip_buf, "w", compression=zipfile.ZIP_STORED) as zf:
        zf.writestr(
            "AssetData/Info.plist",
            plistlib.dumps({"MobileAssetProperties": {"ProductVersion": ver, "Build": bld}}),
        )
        zf.writestr("AssetData/boot/Firmware/test.x86.trustcache", _wrap_im4p_trst(tc_payload))
    raw_zip = zip_buf.getvalue()

    virtual_pad = 1 << 30
    shifted_zip = _shift_zip_offsets(raw_zip, virtual_pad)
    # Pad tail to 4 KiB multiple
    tail_pad = (-len(shifted_zip)) & 4095
    zip_phys = shifted_zip + (b"\x00" * tail_pad)
    zip_total_len = virtual_pad + len(zip_phys)
    assert zip_total_len > (1 << 30)

    blk_sz = 4096
    # Blocks 0..2 physically: 0 = boot/VH, 1 = cat header node, 2 = cat leaf node
    part_head = bytearray(3 * blk_sz)
    # HFSPlusVolumeHeader at 1024
    part_head[1024:1026] = b"H+"
    struct.pack_into(">I", part_head, 1024 + 40, blk_sz)
    struct.pack_into(">Q", part_head, 1024 + 272, 2 * blk_sz)  # catalog logicalSize
    struct.pack_into(">II", part_head, 1024 + 272 + 16, 1, 2)  # startBlock=1, blockCount=2

    # Block 1: Catalog BTHeaderNode
    struct.pack_into(">IIBBHH", part_head, blk_sz, 0, 0, 1, 0, 1, 0)
    struct.pack_into(">I", part_head, blk_sz + 24, 1)  # firstLeafNode = 1
    struct.pack_into(">H", part_head, blk_sz + 32, blk_sz)  # nodeSize = 4096

    # Block 2: Catalog BTLeafNode with 1 file record ("update.zip")
    node1_off = 2 * blk_sz
    struct.pack_into(">IIBBHH", part_head, node1_off, 0, 0, 0xFF, 1, 1, 0)
    rec_rel = 14
    rec_abs = node1_off + rec_rel
    name_u16 = "update.zip".encode("utf-16-be")
    key_len = 6 + len(name_u16)
    struct.pack_into(">H", part_head, rec_abs, key_len)
    struct.pack_into(">H", part_head, rec_abs + 6, len("update.zip"))
    part_head[rec_abs + 8 : rec_abs + 8 + len(name_u16)] = name_u16
    data_abs = rec_abs + 2 + key_len
    struct.pack_into(">H", part_head, data_abs, 2)  # kHFSPlusFileRecord
    struct.pack_into(">Q", part_head, data_abs + 88, zip_total_len)
    struct.pack_into(">II", part_head, data_abs + 88 + 16, 3, zip_total_len // blk_sz)
    struct.pack_into(">H", part_head, node1_off + blk_sz - 2, rec_rel)

    # UDIF mish table: 3 runs
    mish = bytearray(204 + 3 * 40)
    mish[:4] = b"mish"
    struct.pack_into(">I", mish, 200, 3)
    # Run 0: HFS header+cat (3*8 = 24 sectors)
    struct.pack_into(">IIQQQQ", mish, 204, 1, 0, 0, 24, 0, 3 * blk_sz)
    # Run 1: sparse zero run (virtual_pad)
    struct.pack_into(">IIQQQQ", mish, 244, 0, 0, 24, virtual_pad // 512, 0, 0)
    # Run 2: physical zip bytes right after 3*blk_sz
    struct.pack_into(
        ">IIQQQQ",
        mish,
        284,
        1,
        0,
        24 + virtual_pad // 512,
        len(zip_phys) // 512,
        3 * blk_sz,
        len(zip_phys),
    )

    data_fork = bytes(part_head) + zip_phys
    plist_bytes = plistlib.dumps(
        {"resource-fork": {"blkx": [{"Name": "Apple_HFS", "ID": "4", "Data": bytes(mish)}]}}
    )
    xml_off = len(data_fork)
    koly = bytearray(512)
    koly[:4] = b"koly"
    struct.pack_into(">QQ", koly, 216, xml_off, len(plist_bytes))
    dmg_bytes = data_fork + plist_bytes + bytes(koly)

    toc_xml = (
        "<xar><toc><file><name>SharedSupport.dmg</name>"
        "<data><encoding style=\"application/octet-stream\"/>"
        f"<offset>0</offset><length>{len(dmg_bytes)}</length>"
        "</data></file></toc></xar>"
    ).encode("utf-8")
    toc_comp = zlib.compress(toc_xml)
    xar_hdr = struct.pack(">4sHHQQI", b"xar!", 28, 1, len(toc_comp), len(toc_xml), 0)
    return xar_hdr + toc_comp + dmg_bytes


class _RangeHandler(BaseHTTPRequestHandler):
    routes: dict[str, bytes] = {}
    range_requests: list[tuple[int, int]] = []

    def log_message(self, format: str, *args) -> None:
        return

    def do_HEAD(self) -> None:
        data = self.routes.get(self.path)
        if data is None:
            self.send_response(404)
            self.end_headers()
            return
        self.send_response(200)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Accept-Ranges", "bytes")
        self.end_headers()

    def do_GET(self) -> None:
        data = self.routes.get(self.path)
        if data is None:
            self.send_response(404)
            self.end_headers()
            return
        rng = self.headers.get("Range")
        if rng and rng.startswith("bytes="):
            s_str, e_str = rng[6:].split("-", 1)
            start = int(s_str)
            end = min(len(data) - 1, int(e_str)) if e_str else (len(data) - 1)
            self.range_requests.append((start, end))
            chunk = data[start : end + 1]
            self.send_response(206)
            self.send_header("Content-Range", f"bytes {start}-{end}/{len(data)}")
            self.send_header("Content-Length", str(len(chunk)))
            self.end_headers()
            self.wfile.write(chunk)
        else:
            self.send_response(200)
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)


class DistPackagingTests(unittest.TestCase):
    def test_host_util_decompress_and_stage_modules(self) -> None:
        raw = b"ELF-KERNEL-MODULE"
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            (d / "a.ko").write_bytes(raw)
            (d / "a.ko.xz").write_bytes(lzma.compress(raw))
            (d / "a.ko.gz").write_bytes(gzip.compress(raw))
            self.assertEqual(host_util.decompress_ko_bytes(d / "a.ko"), raw)
            self.assertEqual(host_util.decompress_ko_bytes(d / "a.ko.xz"), raw)
            self.assertEqual(host_util.decompress_ko_bytes(d / "a.ko.gz"), raw)
            if shutil.which("zstd"):
                z = subprocess.check_output(["zstd", "-q", "-c"], input=raw)
                (d / "a.ko.zst").write_bytes(z)
                self.assertEqual(host_util.decompress_ko_bytes(d / "a.ko.zst"), raw)

            kver = "6.12.0-test"
            mroot = d / "modules"
            kdir = mroot / kver
            (kdir / "kernel/fs/hfsplus").mkdir(parents=True)
            (kdir / "kernel/fs/nls").mkdir(parents=True)
            (kdir / "modules.builtin").write_text("kernel/fs/ext4/ext4.ko\n")
            (kdir / "modules.dep").write_text(
                "kernel/fs/hfsplus/hfsplus.ko.xz: kernel/fs/nls/nls_utf8.ko.gz\n"
                "kernel/fs/nls/nls_utf8.ko.gz:\n"
            )
            (kdir / "kernel/fs/nls/nls_utf8.ko.gz").write_bytes(gzip.compress(b"NLS-KO"))
            (kdir / "kernel/fs/hfsplus/hfsplus.ko.xz").write_bytes(lzma.compress(b"HFSPLUS-KO"))

            # Hyphenated name normalization + builtin skipping + dependency ordering
            resolved = host_util.resolve_kernel_modules(["ext4", "hfsplus"], kver=kver, mod_root=mroot)
            self.assertEqual(
                [name for name, _ in resolved],
                ["nls_utf8.ko", "hfsplus.ko"],
            )

            out_dir = d / "staged"
            staged = host_util.stage_kernel_modules(["ext4", "hfsplus"], out_dir, kver=kver, mod_root=mroot)
            self.assertEqual(staged, ["nls_utf8.ko", "hfsplus.ko"])
            self.assertEqual((out_dir / "nls_utf8.ko").read_bytes(), b"NLS-KO")
            self.assertEqual((out_dir / "hfsplus.ko").read_bytes(), b"HFSPLUS-KO")

    def test_apple_fetch_cnkl_resumable_download_and_range_trustcache(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            tc_hash = hashlib.sha256(b"guest-bin").digest()[:20]
            tc_raw = _make_trustcache_v2([tc_hash])
            pkg_bytes = _build_synthetic_pkg(tc_raw, ver="26.7.3", bld="25G342")
            cnkl_bytes = _make_cnkl(pkg_bytes, chunk_size=2048)

            # Mutate CNKL verification directly
            chunks = apple_fetch.parse_cnkl(cnkl_bytes)
            pkg_file = d / "local.pkg"
            pkg_file.write_bytes(pkg_bytes)
            self.assertTrue(all(apple_fetch._verify_file_cnkl(pkg_file, chunks, quiet=True)))

            corrupt_file = d / "corrupt.pkg"
            bad_bytes = bytearray(pkg_bytes)
            bad_bytes[2100] ^= 0xFF
            corrupt_file.write_bytes(bytes(bad_bytes))
            self.assertEqual(apple_fetch._verify_file_cnkl(corrupt_file, chunks, quiet=True).index(False), 1)

            port_box: dict[str, int] = {}

            class Handler(_RangeHandler):
                routes: dict[str, bytes] = {}
                range_requests: list[tuple[int, int]] = []

            Handler.routes["/InstallAssistant.pkg"] = pkg_bytes
            Handler.routes["/InstallAssistant.pkg.integrityDataV1"] = cnkl_bytes
            srv = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
            port = srv.server_address[1]
            dist_xml = (
                "<installer-gui-script><auxinfo><dict>"
                "<key>VERSION</key><string>26.7.3</string>"
                "<key>BUILD</key><string>25G342</string>"
                "</dict></auxinfo></installer-gui-script>"
            ).encode("utf-8")
            cat_plist = plistlib.dumps(
                {
                    "Products": {
                        "142-54128": {
                            "ExtendedMetaInfo": {"InstallAssistantPackageIdentifiers": {}},
                            "Packages": [
                                {
                                    "URL": f"http://127.0.0.1:{port}/InstallAssistant.pkg",
                                    "IntegrityDataURL": f"http://127.0.0.1:{port}/InstallAssistant.pkg.integrityDataV1",
                                    "Size": len(pkg_bytes),
                                }
                            ],
                            "Distributions": {"English": f"http://127.0.0.1:{port}/142-54128.dist"},
                        }
                    }
                }
            )
            Handler.routes["/142-54128.dist"] = dist_xml
            Handler.routes["/sucatalog.gz"] = gzip.compress(cat_plist)

            t = threading.Thread(target=srv.serve_forever, daemon=True)
            t.start()
            try:
                # 1. sucatalog discovery
                prods = apple_fetch.fetch_catalog_products(catalog_url=f"http://127.0.0.1:{port}/sucatalog.gz")
                self.assertEqual(len(prods), 1)
                self.assertEqual(prods[0]["build"], "25G342")
                self.assertEqual(prods[0]["version"], "26.7.3")

                # 2. Resumable CNKL download: pre-populate corrupt chunk 1 inside .part file
                out_pkg = d / "downloaded.pkg"
                part = d / "downloaded.pkg.part"
                part_data = bytearray(pkg_bytes)
                part_data[2050] ^= 0x55  # chunk 1 corrupt; chunk 0 valid
                part.write_bytes(bytes(part_data[:3000]))
                rc = apple_fetch.main(
                    [
                        "download",
                        "--build", "25G342",
                        "--catalog-url", f"http://127.0.0.1:{port}/sucatalog.gz",
                        "--out", str(out_pkg),
                    ]
                )
                self.assertEqual(rc, 0)
                self.assertEqual(out_pkg.read_bytes(), pkg_bytes)
                self.assertFalse(part.exists())

                # 3. Verify downloaded pkg against HTTP integrity URL
                self.assertEqual(
                    apple_fetch.main(
                        [
                            "verify",
                            "--pkg", str(out_pkg),
                            "--integrity", f"http://127.0.0.1:{port}/InstallAssistant.pkg.integrityDataV1",
                            "--expect-build", "25G342",
                        ]
                    ),
                    0,
                )

                # 4. Remote HTTP Range extract-trustcache from ~1 GiB virtual UDIF inside ~20 KiB pkg
                Handler.range_requests.clear()
                extracted_tc = d / "extracted.tc"
                self.assertEqual(
                    apple_fetch.main(
                        [
                            "extract-trustcache",
                            "--pkg", f"http://127.0.0.1:{port}/InstallAssistant.pkg",
                            "--out", str(extracted_tc),
                        ]
                    ),
                    0,
                )
                parsed_tc = tc_mod.parse_trustcache(extracted_tc.read_bytes())
                self.assertIn(tc_hash, parsed_tc.entries)
                self.assertGreater(len(Handler.range_requests), 0)
            finally:
                srv.shutdown()
                srv.server_close()

    def _build_synthetic_kit_inputs(self, base: Path):
        base.mkdir(parents=True, exist_ok=True)
        kernel = base / "kernel.macho"
        kernel.write_bytes(_make_macho(2, payload=b"xnu-kernel"))

        native_dir = base / "native-kexts"
        for name, _ in x86_kit.NATIVE_KEXT_SPECS:
            kd = native_dir / name
            kd.mkdir(parents=True, exist_ok=True)
            obj = kd / f"{name}.o"
            obj.write_bytes(_make_macho(1, payload=name.encode("utf-8")))
            # Intentionally write absolute builder path to verify scrubbing
            (kd / "objects.json").write_text(json.dumps([str(obj)]) + "\n")

        guest_src = base / "guest-src"
        for rel, is_bundle, ident, ent in (
            ("XnuCpuMetal.bundle/Contents/MacOS/XnuCpuMetal", True, "org.xnulinux.XnuCpuMetal", None),
            ("XnuAudio.driver/Contents/MacOS/XnuAudio", True, "org.xnulinux.XnuAudio", None),
            ("XnuHostBar.app/Contents/MacOS/XnuHostBar", True, "org.xnulinux.XnuHostBar", None),
            ("xnu-clip-agent", False, "org.xnulinux.xnu-clip-agent", None),
            ("xnu-bluetool", False, "org.xnulinux.xnu-bluetool", None),
            ("xnu-apfs-helper", False, "com.xnulinux.apfs-helper", {"com.apple.private.apfs.set-firmlink": True}),
        ):
            p = guest_src / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(_make_macho(6 if is_bundle else 2, signed=True, entitlements=ent, payload=ident.encode()))
            p.chmod(0o755)

        boot_kc = base / "BootKernelExtensions.kc"
        sys_kc = base / "SystemKernelExtensions.kc"
        boot_kc.write_bytes(_make_macho(12, payload=b"boot-kc"))
        sys_kc.write_bytes(_make_macho(12, payload=b"sys-kc"))
        return kernel, native_dir, guest_src, boot_kc, sys_kc

    def test_kit_package_link_verify_and_extract_apfs(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            kernel, native_dir, guest_src, boot_kc, sys_kc = self._build_synthetic_kit_inputs(d / "in")
            kit_dir = d / "kit"
            guest_dir = d / "guest"

            self.assertEqual(
                x86_kit.main(
                    [
                        "package",
                        "--kit-dir", str(kit_dir),
                        "--guest-dir", str(guest_dir),
                        "--kernel", str(kernel),
                        "--native-dir", str(native_dir),
                        "--guest-src", str(guest_src),
                        "--boot-kc", str(boot_kc),
                        "--sys-kc", str(sys_kc),
                    ]
                ),
                0,
            )

            meta = json.loads((kit_dir / "kit.json").read_text())
            self.assertEqual(meta["boot_kc_sha256"], hashlib.sha256(boot_kc.read_bytes()).hexdigest())
            self.assertEqual(meta["sys_kc_sha256"], hashlib.sha256(sys_kc.read_bytes()).hexdigest())
            for name, _ in x86_kit.NATIVE_KEXT_SPECS:
                objs = json.loads((kit_dir / "kexts" / name / "objects.json").read_text())
                self.assertEqual(objs, [f"{name}.o"])

            # Mismatched BootKC must be rejected before invoking x86-kclink.py
            bad_boot = d / "bad-boot.kc"
            bad_boot.write_bytes(b"corrupted-boot-kc")
            with self.assertRaisesRegex(SystemExit, "BootKernelExtensions.kc SHA-256 mismatch"):
                x86_kit.main(
                    [
                        "link",
                        "--kit-dir", str(kit_dir),
                        "--boot-kc", str(bad_boot),
                        "--sys-kc", str(sys_kc),
                        "--out", str(d / "kc.bin"),
                    ]
                )

            # Synthetic APFS container (NXSB + container OMAP + System/Preboot APSB + volume B-trees)
            apfs_img = d / "test.apfs"
            blk_sz = 4096
            img = bytearray(20 * blk_sz)

            def mk_btree_node(block_idx: int, flags: int, entries: list[tuple[bytes, bytes]]) -> None:
                fixed = bool(flags & 4)
                toc_off = 0
                toc_entry_sz = 4 if fixed else 8
                toc_len = len(entries) * toc_entry_sz
                kbase = 56 + toc_off + toc_len
                vbase = blk_sz - (40 if (flags & 1) else 0)
                kcur = 0
                vcur = 0
                node = bytearray(blk_sz)
                struct.pack_into("<HHI", node, 32, flags, 0, len(entries))
                struct.pack_into("<HHHH", node, 40, toc_off, toc_len, 0, 0)
                for idx, (k, v) in enumerate(entries):
                    vcur += len(v)
                    vo = vcur
                    ko = kcur
                    node[kbase + ko : kbase + ko + len(k)] = k
                    node[vbase - vo : vbase - vo + len(v)] = v
                    kcur += len(k)
                    if fixed:
                        struct.pack_into("<HH", node, 56 + idx * 4, ko, vo)
                    else:
                        struct.pack_into("<HHHH", node, 56 + idx * 8, ko, len(k), vo, len(v))
                img[block_idx * blk_sz : (block_idx + 1) * blk_sz] = node

            def apfs_key(oid: int, rtype: int, extra: bytes = b"") -> bytes:
                return struct.pack("<Q", (rtype << 60) | oid) + extra

            def drec_entry(dir_ino: int, name: str, cino: int, dt: int) -> tuple[bytes, bytes]:
                nb = name.encode("utf-8") + b"\x00"
                k = apfs_key(dir_ino, 9, struct.pack("<H", len(nb)) + nb)
                v = struct.pack("<QQH", cino, 0, dt)
                return k, v

            def inode_entry(ino: int, size: int) -> tuple[bytes, bytes]:
                k = apfs_key(ino, 3)
                v = bytearray(96 + 4 + 8)
                struct.pack_into("<QQ", v, 0, 2, ino)
                struct.pack_into("<H", v, 92, 1)  # xf_cnt = 1
                struct.pack_into("<BBH", v, 96, 8, 0, 8)  # xtype=8 (dstream size)
                struct.pack_into("<Q", v, 100, size)
                return k, bytes(v)

            def fext_entry(priv_id: int, pblk: int, blks: int) -> tuple[bytes, bytes]:
                k = apfs_key(priv_id, 8, struct.pack("<Q", 0))
                v = struct.pack("<QQ", blks * blk_sz, pblk)
                return k, v

            boot_data = b"BOOT-KC-PAYLOAD" * 20
            sys_data = b"SYS-KC-PAYLOAD" * 30
            pre_tc_payload = _make_trustcache_v2([hashlib.sha256(b"preboot").digest()[:20]])
            pre_tc_im4p = _wrap_im4p_trst(pre_tc_payload)

            # Data blocks: 14=boot, 15=sys, 16=preboot tc
            img[14 * blk_sz : 14 * blk_sz + len(boot_data)] = boot_data
            img[15 * blk_sz : 15 * blk_sz + len(sys_data)] = sys_data
            img[16 * blk_sz : 16 * blk_sz + len(pre_tc_im4p)] = pre_tc_im4p

            # Block 0: NXSB -> nx_omap=1, fs_oid=[1001, 1002]
            nxsb = bytearray(blk_sz)
            struct.pack_into("<Q", nxsb, 16, 10)
            nxsb[32:36] = b"NXSB"
            struct.pack_into("<I", nxsb, 36, blk_sz)
            nxsb[72:88] = uuid.uuid4().bytes
            struct.pack_into("<Q", nxsb, 160, 1)
            struct.pack_into("<QQ", nxsb, 184, 1001, 1002)
            img[0:blk_sz] = nxsb

            # Block 1: NX OMAP -> tree blk 2
            omap1 = bytearray(blk_sz)
            struct.pack_into("<Q", omap1, 48, 2)
            img[blk_sz : 2 * blk_sz] = omap1
            mk_btree_node(
                2,
                7,
                [
                    (struct.pack("<QQ", 1001, 10), struct.pack("<IIQ", 0, blk_sz, 3)),
                    (struct.pack("<QQ", 1002, 10), struct.pack("<IIQ", 0, blk_sz, 4)),
                ],
            )

            # Block 3: System APSB (role=1), omap=5, root_oid=2001
            sys_apsb = bytearray(blk_sz)
            sys_apsb[32:36] = b"APSB"
            sys_apsb[240:256] = uuid.uuid4().bytes
            struct.pack_into("<Q", sys_apsb, 0x80, 5)
            struct.pack_into("<Q", sys_apsb, 0x88, 2001)
            struct.pack_into("<H", sys_apsb, 964, 1)
            img[3 * blk_sz : 4 * blk_sz] = sys_apsb
            omap5 = bytearray(blk_sz)
            struct.pack_into("<Q", omap5, 48, 6)
            img[5 * blk_sz : 6 * blk_sz] = omap5
            mk_btree_node(6, 7, [(struct.pack("<QQ", 2001, 10), struct.pack("<IIQ", 0, blk_sz, 7))])
            mk_btree_node(
                7,
                3,
                [
                    drec_entry(2, "System", 10, 4),
                    drec_entry(10, "Library", 11, 4),
                    drec_entry(11, "KernelCollections", 12, 4),
                    drec_entry(12, "BootKernelExtensions.kc", 13, 8),
                    drec_entry(12, "SystemKernelExtensions.kc", 14, 8),
                    inode_entry(13, len(boot_data)),
                    fext_entry(13, 14, 1),
                    inode_entry(14, len(sys_data)),
                    fext_entry(14, 15, 1),
                ],
            )

            # Block 4: Preboot APSB (role=0x10), omap=8, root_oid=3001
            pre_apsb = bytearray(blk_sz)
            pre_apsb[32:36] = b"APSB"
            pre_apsb[240:256] = uuid.uuid4().bytes
            struct.pack_into("<Q", pre_apsb, 0x80, 8)
            struct.pack_into("<Q", pre_apsb, 0x88, 3001)
            struct.pack_into("<H", pre_apsb, 964, 0x10)
            img[4 * blk_sz : 5 * blk_sz] = pre_apsb
            omap8 = bytearray(blk_sz)
            struct.pack_into("<Q", omap8, 48, 9)
            img[8 * blk_sz : 9 * blk_sz] = omap8
            mk_btree_node(9, 7, [(struct.pack("<QQ", 3001, 10), struct.pack("<IIQ", 0, blk_sz, 10))])
            mk_btree_node(
                10,
                3,
                [
                    drec_entry(2, "StaticTrustCache.img4", 20, 8),
                    inode_entry(20, len(pre_tc_im4p)),
                    fext_entry(20, 16, 1),
                ],
            )
            apfs_img.write_bytes(bytes(img))

            ext_out = d / "extracted-apfs"
            self.assertEqual(x86_kit.main(["extract-apfs", "--apfs", str(apfs_img), "--out-dir", str(ext_out)]), 0)
            self.assertEqual((ext_out / "BootKernelExtensions.kc").read_bytes(), boot_data)
            self.assertEqual((ext_out / "SystemKernelExtensions.kc").read_bytes(), sys_data)
            self.assertEqual((ext_out / "macos26-os.apple.tc").read_bytes(), pre_tc_payload)

    def test_pinned_kc_sha256_and_version_normalization(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            missing = Path(td) / "does-not-exist.kc"
            self.assertEqual(
                x86_kit._resolve_kc_sha256(
                    None, None, "--boot-kc", missing, x86_kit.DEFAULT_MACOS_BUILD, x86_kit.DEFAULT_BOOT_KC_SHA256
                ),
                x86_kit.DEFAULT_BOOT_KC_SHA256,
            )
            self.assertEqual(
                x86_kit._resolve_kc_sha256(
                    None, None, "--sys-kc", missing, x86_kit.DEFAULT_MACOS_BUILD, x86_kit.DEFAULT_SYS_KC_SHA256
                ),
                x86_kit.DEFAULT_SYS_KC_SHA256,
            )
            self.assertEqual(
                x86_kit._resolve_kc_sha256(
                    None, None, "--boot-kc", missing, "99Z999", x86_kit.DEFAULT_BOOT_KC_SHA256
                ),
                "",
            )
            p15 = x86_kit.MACOS_DEFAULTS["15"]
            self.assertEqual(p15["macos_version"], "15.8.3")
            self.assertEqual(p15["macos_build"], "24H241")
            self.assertEqual(
                x86_kit._resolve_kc_sha256(
                    None, None, "--boot-kc", missing, p15["macos_build"], p15["boot_kc_sha256"],
                    pinned_build=p15["macos_build"],
                ),
                p15["boot_kc_sha256"],
            )

        self.assertEqual(pkg_dist.normalize_package_version("v0.6.0"), "0.6.0")
        self.assertEqual(pkg_dist.normalize_package_version("V0.6.1-rc1"), "0.6.1-rc1")
        self.assertEqual(pkg_dist.normalize_package_version("0.6.0-test"), "0.6.0-test")
        for bad in ("", "v-1", "bad_ver", "abc"):
            with self.assertRaises(SystemExit):
                pkg_dist.normalize_package_version(bad)

    def test_audit_staging_tree_and_build_synthetic_archives(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            kernel, native_dir, guest_src, _boot_kc, _sys_kc = self._build_synthetic_kit_inputs(d / "in")
            kit_dir = d / "kit-in"
            x86_kit.main(
                [
                    "package",
                    "--kit-dir", str(kit_dir),
                    "--kernel", str(kernel),
                    "--native-dir", str(native_dir),
                ]
            )

            # Build real tiny ELF binaries (one clean with $ORIGIN, one leaking RPATH)
            bins = d / "bins"
            bins.mkdir()
            c_src = d / "dummy.c"
            c_src.write_text("int main(void) { return 0; }\n")
            so_src = d / "dummy_so.c"
            so_src.write_text("int fn(void) { return 1; }\n")
            subprocess.run(["gcc", "-O2", "-shared", "-fPIC", str(so_src), "-o", str(bins / "libxnu_m2v.so")], check=True)
            for name in ("xnud", "xnu-drm-kiosk", "xnu-audiod", "xnu-clipd", "xnu-extdisk", "xm2v-relay", "xm2v-server"):
                extra = ["-Wl,-rpath,$ORIGIN"] if name == "xm2v-server" else []
                subprocess.run(["gcc", "-O2", *extra, str(c_src), "-o", str(bins / name)], check=True)

            out_dist = d / "dist"
            self.assertEqual(
                pkg_dist.main(
                    [
                        "--version", "v0.6.0-test",
                        "--out-dir", str(out_dist),
                        "--format", "all",
                        "--kit-dir", str(kit_dir),
                        "--guest-src", str(guest_src),
                        "--host-bins-dir", str(bins),
                    ]
                ),
                0,
            )

            deb = out_dist / "xnulinux_0.6.0-test_amd64.deb"
            tar = out_dist / "xnulinux-0.6.0-test-x86_64.tar.zst"
            self.assertTrue(deb.is_file())
            self.assertTrue(tar.is_file())
            self.assertTrue((out_dist / "SHA256SUMS").is_file())

            deb_list = subprocess.check_output(["dpkg-deb", "-c", str(deb)], text=True)
            self.assertIn("usr/bin/xnulinux", deb_list)
            self.assertIn("usr/src/xnulinux-0.6.0-test/dkms.conf", deb_list)
            self.assertIn("usr/src/xnulinux-0.6.0-test/Makefile", deb_list)
            self.assertIn("usr/share/xnulinux/kit/x86_64/kit.json", deb_list)
            self.assertNotIn("BootKernelExtensions.kc", deb_list)
            self.assertNotIn("fki.ko", deb_list)

            deb_depends = subprocess.check_output(["dpkg-deb", "-f", str(deb), "Depends"], text=True)
            self.assertIn("libc6 (>= 2.35)", deb_depends)

            tar_list = subprocess.check_output(["tar", "--zstd", "-tf", str(tar)], text=True)
            self.assertIn("xnulinux-0.6.0-test-x86_64/install.sh", tar_list)
            self.assertIn("xnulinux-0.6.0-test-x86_64/rootfs/usr/libexec/xnulinux/x86-boot.sh", tar_list)

            # Negative audit tests on mutated staging tree
            stage = d / "audit-stage"
            subprocess.run(["tar", "--zstd", "-xf", str(tar), "-C", str(d)], check=True)
            shutil.copytree(d / "xnulinux-0.6.0-test-x86_64/rootfs", stage)
            pkg_dist.audit_staging_tree(stage, forbidden_strings=["/home/leakedbuilder"])

            # Verify staged DKMS Makefile, dkms.conf, and compiler propagation
            src_pkg = stage / "usr/src/xnulinux-0.6.0-test"
            dkms_mk = src_pkg / "Makefile"
            self.assertTrue(dkms_mk.is_file())
            self.assertTrue(dkms_mk.read_text().splitlines()[0].startswith("# SPDX-License-Identifier:"))
            dkms_conf = (src_pkg / "dkms.conf").read_text()
            self.assertIn("KDIR=${kernel_source_dir} modules", dkms_conf)

            fake_kdir = d / "fake-kdir"
            fake_bin = d / "fake-bin"
            fake_kdir.mkdir()
            fake_bin.mkdir()
            fake_cc = fake_bin / "x86_64-test-gcc-12"
            fake_cc.write_text("#!/bin/sh\nexit 0\n")
            fake_cc.chmod(0o755)
            (fake_kdir / ".config").write_text('CONFIG_CC_VERSION_TEXT="x86_64-test-gcc-12 (Ubuntu 12.3.0) 12.3.0"\n')
            kbuild_calls = d / "kbuild-calls.log"
            (fake_kdir / "Makefile").write_text(
                f"modules clean:\n\t@echo \"M=$(M) CC=$(CC) KBUILD_EXTRA_SYMBOLS=$(KBUILD_EXTRA_SYMBOLS) $@\" >> {kbuild_calls}\n"
            )
            mk_env = dict(os.environ, PATH=f"{fake_bin}:{os.environ.get('PATH', '')}")
            subprocess.run(["make", "-s", "-C", str(src_pkg), f"KDIR={fake_kdir}", "modules"], env=mk_env, check=True)
            recorded = kbuild_calls.read_text().splitlines()
            self.assertEqual(len(recorded), 2)
            self.assertIn("CC=x86_64-test-gcc-12", recorded[0])
            self.assertIn("fki-ko", recorded[0])
            self.assertIn("CC=x86_64-test-gcc-12", recorded[1])
            self.assertIn("xnu-ko", recorded[1])
            self.assertIn("fki-ko/Module.symvers", recorded[1])

            # Verify GLIBC ceiling parser & live ELF check (when host glibc >= 2.38)
            self.assertEqual(pkg_dist._excess_glibc_versions("  0x0010: Name: GLIBC_2.34 Flags: none\n  0x0020: Name: GLIBC_2.35 Flags: none\n"), [])
            self.assertEqual(pkg_dist._excess_glibc_versions("  0x0010: Name: GLIBC_2.38 Flags: none\n"), ["GLIBC_2.38"])

            def expect_audit_fail(fn) -> None:
                case_dir = d / f"bad-{uuid.uuid4().hex[:8]}"
                shutil.copytree(stage, case_dir)
                fn(case_dir)
                with self.assertRaises(pkg_dist.AuditError):
                    pkg_dist.audit_staging_tree(case_dir, forbidden_strings=["/home/leakedbuilder"])

            expect_audit_fail(lambda p: (p / "usr/libexec/xnulinux/fki.ko").write_bytes(b"ko"))
            expect_audit_fail(lambda p: (p / "usr/share/xnulinux/macos26-os.tc").write_bytes(b"tc"))
            expect_audit_fail(lambda p: (p / "usr/share/xnulinux/kit/x86_64/kernel.macho").write_bytes(_make_macho(12)))
            expect_audit_fail(lambda p: (p / "usr/libexec/xnulinux/sneaky").write_bytes(_make_macho(2)))
            expect_audit_fail(lambda p: (p / "usr/share/xnulinux/kit/x86_64/kit.json").write_text('{"bad":"/home/leakedbuilder/x"}'))
            expect_audit_fail(
                lambda p: subprocess.run(
                    ["gcc", "-O2", "-Wl,-rpath,/home/leakedbuilder/lib", str(c_src), "-o", str(p / "usr/libexec/xnulinux/xm2v-server")],
                    check=True,
                )
            )
            c23_src = d / "c23_strtol.c"
            c23_src.write_text("#define _GNU_SOURCE\n#include <stdlib.h>\nint main(int c, char **v) { return (int)strtol(v[0], 0, 10) + c; }\n")
            c23_bin = d / "c23_bin"
            subprocess.run(["gcc", "-O2", str(c23_src), "-o", str(c23_bin)], check=True)
            vi_out = subprocess.check_output(["readelf", "--version-info", str(c23_bin)], text=True)
            if pkg_dist._excess_glibc_versions(vi_out):
                expect_audit_fail(lambda p: shutil.copy2(c23_bin, p / "usr/libexec/xnulinux/xnud"))


if __name__ == "__main__":
    unittest.main()
