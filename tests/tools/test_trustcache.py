#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Unit tests for scripts/x86-trustcache.py."""
from __future__ import annotations

import hashlib
import importlib.util
import struct
import sys
import tempfile
import unittest
import uuid
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def _load_module(name: str, rel_path: str):
    spec = importlib.util.spec_from_file_location(name, ROOT / rel_path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


tc_mod = _load_module("x86_trustcache", "scripts/x86-trustcache.py")


def _make_signed_macho(ident: str, payload: bytes = b"hello-xnu-macho", *, corrupt_page: bool = False) -> bytes:
    """Build a minimal syntactically valid 64-bit Mach-O with __TEXT, __LINKEDIT, and LC_CODE_SIGNATURE (SHA-256)."""
    # Header (32B) + __TEXT (72B) + __LINKEDIT (72B) + LC_CODE_SIGNATURE (16B) = 192B; pad code region to 4096 bytes.
    code_limit = 4096
    buf = bytearray(code_limit)
    struct.pack_into("<8I", buf, 0, tc_mod.MH_MAGIC_64, 0x01000007, 3, 2, 3, 72 + 72 + 16, 0, 0)
    # __TEXT segment (0..4096)
    struct.pack_into("<2I16s4Q4I", buf, 32, tc_mod.LC_SEGMENT_64, 72, b"__TEXT".ljust(16, b"\0"), 0x100000000, 4096, 0, 4096, 5, 5, 0, 0)
    # __LINKEDIT segment (fileoff=4096, patched below)
    struct.pack_into("<2I16s4Q4I", buf, 104, tc_mod.LC_SEGMENT_64, 72, b"__LINKEDIT".ljust(16, b"\0"), 0x100001000, 4096, 4096, 0, 1, 1, 0, 0)
    buf[256 : 256 + len(payload)] = payload

    ident_bytes = ident.encode("utf-8") + b"\x00"
    page_size_log2 = 12
    cd_hdr_size = 40  # 9*I + 4*B
    hash_offset = cd_hdr_size + len(ident_bytes)
    cd_len = hash_offset + 32
    sb_len = 12 + 8 + cd_len

    struct.pack_into("<Q", buf, 104 + 48, sb_len)
    struct.pack_into("<4I", buf, 176, tc_mod.LC_CODE_SIGNATURE, 16, code_limit, sb_len)
    page_digest = hashlib.sha256(bytes(buf[:code_limit])).digest()
    if corrupt_page:
        page_digest = bytes([page_digest[0] ^ 0xFF]) + page_digest[1:]

    cd = bytearray()
    cd += struct.pack(
        ">IIIIIIIIIBBBB",
        tc_mod.CSMAGIC_CODEDIRECTORY,
        cd_len,
        0x20400,
        0x20002,  # CS_ADHOC | CS_LINKER_SIGNED
        hash_offset,
        cd_hdr_size,
        0,
        1,
        code_limit,
        32,
        tc_mod.CS_HASHTYPE_SHA256,
        0,
        page_size_log2,
    )
    cd += ident_bytes
    cd += page_digest
    assert len(cd) == cd_len

    sb = struct.pack(">3I", tc_mod.CSMAGIC_EMBEDDED_SIGNATURE, sb_len, 1)
    sb += struct.pack(">2I", tc_mod.CSSLOT_CODEDIRECTORY, 20)
    sb += cd
    assert len(sb) == sb_len
    return bytes(buf) + sb


def _make_trustcache(entries: dict[bytes, tuple[int, int, int]]) -> bytes:
    tc = tc_mod.TrustCacheV2(version=2, tc_uuid=uuid.uuid4().bytes, entries=entries)
    return tc_mod.serialize_trustcache(tc)


class TrustCacheTests(unittest.TestCase):
    def test_parse_signed_macho_and_verify_pages(self) -> None:
        raw = _make_signed_macho("com.xnulinux.test")
        sigs = tc_mod.parse_macho_code_signatures(raw, verify_pages=True)
        self.assertEqual(len(sigs), 1)
        sig = sigs[0]
        self.assertEqual(sig.identifier, "com.xnulinux.test")
        self.assertEqual(sig.hash_type, tc_mod.CS_HASHTYPE_SHA256)
        self.assertEqual(len(sig.cdhash), 20)
        self.assertTrue(sig.pages_verified)

    def test_corrupt_page_fails_verification(self) -> None:
        raw = _make_signed_macho("com.xnulinux.bad", corrupt_page=True)
        sigs = tc_mod.parse_macho_code_signatures(raw, verify_pages=True)
        self.assertFalse(sigs[0].pages_verified)

    def test_unsigned_macho_raises(self) -> None:
        buf = bytearray(64)
        struct.pack_into("<8I", buf, 0, tc_mod.MH_MAGIC_64, 0x01000007, 3, 2, 0, 0, 0, 0)
        with self.assertRaisesRegex(ValueError, "missing LC_CODE_SIGNATURE"):
            tc_mod.parse_macho_code_signatures(bytes(buf))

    def test_merge_is_sorted_and_idempotent_with_auto_backup(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            base_hash_a = hashlib.sha256(b"apple-a").digest()[:20]
            base_hash_b = hashlib.sha256(b"apple-b").digest()[:20]
            out_tc = d / "macos26-os.tc"
            base_tc = d / "macos26-os.apple.tc"
            out_tc.write_bytes(_make_trustcache({base_hash_b: (2, 0, 3), base_hash_a: (2, 0, 0)}))

            bundle = d / "Test.bundle/Contents/MacOS"
            bundle.mkdir(parents=True)
            bin1 = bundle / "TestBin"
            bin1.write_bytes(_make_signed_macho("TestBin", b"v1"))
            bin2 = d / "helper"
            bin2.write_bytes(_make_signed_macho("helper", b"h1"))

            base_cnt, added, infos = tc_mod.merge_trustcache(base_tc, out_tc, [d / "Test.bundle", bin2])
            self.assertEqual(base_cnt, 2)
            self.assertEqual(added, 2)
            self.assertEqual(len(infos), 2)
            self.assertTrue(base_tc.is_file())

            # Parsed merged cache must be strictly sorted and contain Apple's original cc=3 + both new hashes
            merged = tc_mod.parse_trustcache(out_tc.read_bytes())
            self.assertEqual(len(merged.entries), 4)
            self.assertEqual(merged.entries[base_hash_b], (2, 0, 3))
            for inf in infos:
                self.assertEqual(merged.entries[inf.cdhash], (2, 0, 0))

            # Rebuilding bin1 with new content should replace its old hash (count stays 4, no stale growth!)
            old_cdhash = infos[0].cdhash
            bin1.write_bytes(_make_signed_macho("TestBin", b"v2-rebuilt"))
            base_cnt2, added2, infos2 = tc_mod.merge_trustcache(base_tc, out_tc, [d / "Test.bundle", bin2])
            self.assertEqual(base_cnt2, 2)
            self.assertEqual(added2, 2)
            merged2 = tc_mod.parse_trustcache(out_tc.read_bytes())
            self.assertEqual(len(merged2.entries), 4)
            self.assertNotIn(old_cdhash, merged2.entries)
            for inf in infos2:
                self.assertIn(inf.cdhash, merged2.entries)

    def test_unsorted_trustcache_rejected(self) -> None:
        h1 = b"\x01" * 20
        h2 = b"\x02" * 20
        bad = bytearray(tc_mod.TC_HEADER_SIZE + 2 * tc_mod.TC_ENTRY_SIZE)
        struct.pack_into(tc_mod.TC_HEADER_FMT, bad, 0, 2, uuid.uuid4().bytes, 2)
        struct.pack_into(tc_mod.TC_ENTRY_FMT, bad, tc_mod.TC_HEADER_SIZE, h2, 2, 0, 0)
        struct.pack_into(tc_mod.TC_ENTRY_FMT, bad, tc_mod.TC_HEADER_SIZE + tc_mod.TC_ENTRY_SIZE, h1, 2, 0, 0)
        with self.assertRaisesRegex(ValueError, "not strictly sorted"):
            tc_mod.parse_trustcache(bytes(bad))

    def test_sign_macho_adhoc_adds_cms_slot_and_entitlements(self) -> None:
        raw = _make_signed_macho("com.xnulinux.helper", b"code-bytes")
        orig = tc_mod.parse_macho_code_signatures(raw, verify_pages=True)[0]
        self.assertFalse(orig.has_cms_slot)
        self.assertFalse(orig.has_entitlements)

        # Plain ad-hoc finalization adds empty 8-byte CSSLOT_SIGNATURESLOT and clears CS_LINKER_SIGNED
        signed, info = tc_mod.sign_macho_adhoc(raw, identifier="com.xnulinux.helper")
        self.assertTrue(info.has_cms_slot)
        self.assertFalse(info.has_entitlements)
        self.assertEqual(info.flags, tc_mod.CS_ADHOC)
        self.assertTrue(info.pages_verified)
        self.assertEqual(len(signed) % 16, 0)

        # Entitlements signing embeds XML + CoreEntitlements DER (0x70 root + 0xB0 dict tag) + empty CMS slot
        ent = {"com.apple.private.apfs.set-firmlink": True}
        signed_ent, info_ent = tc_mod.sign_macho_adhoc(raw, identifier="xnu-apfs-helper", entitlements=ent)
        self.assertTrue(info_ent.has_cms_slot)
        self.assertTrue(info_ent.has_entitlements)
        self.assertTrue(info_ent.pages_verified)
        der = tc_mod.encode_der_entitlements(ent)
        self.assertEqual(der[0], 0x70)  # CCDER_ENTITLEMENTS
        self.assertIn(b"\x02\x01\x01\xb0", der)  # version=1 followed by 0xB0 dictionary tag
        self.assertIn(b"com.apple.private.apfs.set-firmlink", der)
        self.assertIn(der, signed_ent)

        # Byte-for-byte golden vector verified against macOS 26.7.3 Apple CoreEntitlements DER blob
        apple_golden = bytes.fromhex(
            "7082014e020101b082014730550c2f636f6d2e6170706c652e707269766174652e6173736574732e"
            "61636365737369626c652d61737365742d747970657330220c20636f6d2e6170706c652e4d6f6269"
            "6c6541737365742e436f6e746578744b697430320c2d636f6d2e6170706c652e707269766174652e"
            "6173736574732e6368616e67652d6461656d6f6e2d636f6e6669670101ff30250c20636f6d2e6170"
            "706c652e70726f6163746976652e6576656e74747261636b65720101ff3081920c2a636f6d2e6170"
            "706c652e73656375726974792e696f6b69742d757365722d636c69656e742d636c61737330640c13"
            "41475844657669636555736572436c69656e740c18483131414e45496e4469726563745061746843"
            "6c69656e740c17494f53757266616365526f6f7455736572436c69656e740c1a494f537572666163"
            "65416363656c657261746f72436c69656e74"
        )
        apple_ent = {
            "com.apple.private.assets.accessible-asset-types": ["com.apple.MobileAsset.ContextKit"],
            "com.apple.private.assets.change-daemon-config": True,
            "com.apple.proactive.eventtracker": True,
            "com.apple.security.iokit-user-client-class": [
                "AGXDeviceUserClient",
                "H11ANEInDirectPathClient",
                "IOSurfaceRootUserClient",
                "IOSurfaceAcceleratorClient",
            ],
        }
        self.assertEqual(tc_mod.encode_der_entitlements(apple_ent), apple_golden)


if __name__ == "__main__":
    unittest.main()
