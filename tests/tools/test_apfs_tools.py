#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Unit tests for scripts/x86-mk-apfs.py, scripts/apfs-probe.py, and scripts/x86-prep-apfs.sh."""
import importlib.util
import os
import plistlib
import struct
import subprocess
import tempfile
import unittest
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def load_script(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, str(path))
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class TestApfsTools(unittest.TestCase):
    def test_gpt_apfs_image_and_probe_offset(self):
        mk_apfs = load_script("x86_mk_apfs", ROOT / "scripts/x86-mk-apfs.py")
        probe = load_script("apfs_probe", ROOT / "scripts/apfs-probe.py")

        with tempfile.TemporaryDirectory() as td:
            img = Path(td) / "disk.apfs"
            size = 16 * 1024 * 1024
            mk_apfs.create_gpt_apfs_image(img, size)
            self.assertEqual(img.stat().st_size, size)

            with open(img, "r+b") as fh:
                # Verify Protective MBR signature & type 0xEE
                mbr = fh.read(512)
                self.assertEqual(mbr[510:512], b"\x55\xaa")
                self.assertEqual(mbr[450], 0xEE)

                # Verify Primary GPT header + CRC32
                hdr = bytearray(fh.read(512))
                self.assertEqual(hdr[:8], b"EFI PART")
                saved_crc = struct.unpack_from("<I", hdr, 16)[0]
                struct.pack_into("<I", hdr, 16, 0)
                self.assertEqual(zlib.crc32(hdr[:92]) & 0xFFFFFFFF, saved_crc)

                # Verify Backup GPT header at last LBA
                fh.seek(size - 512)
                bhdr = bytearray(fh.read(512))
                self.assertEqual(bhdr[:8], b"EFI PART")
                bsaved = struct.unpack_from("<I", bhdr, 16)[0]
                struct.pack_into("<I", bhdr, 16, 0)
                self.assertEqual(zlib.crc32(bhdr[:92]) & 0xFFFFFFFF, bsaved)

                # Stamp NXSB magic at partition start (LBA 4096 = 2 MiB) and confirm apfs-probe finds it
                fh.seek(4096 * 512 + 32)
                fh.write(b"NXSB")
                fh.flush()
                self.assertEqual(probe.find_apfs_container_offset(fh), 4096 * 512)

    def test_prep_apfs_staging(self):
        with tempfile.TemporaryDirectory() as td:
            target = Path(td) / "target"
            artifacts = Path(td) / "artifacts"
            target.mkdir()
            # Seed legacy pre-login dummy desktop files and verify x86-prep-apfs.sh removes them
            (target / "Library/LaunchDaemons").mkdir(parents=True)
            (target / "Library/Application Support/xnulinux").mkdir(parents=True)
            for stale in (
                "Library/LaunchDaemons/xnulinux.desktop.plist",
                "Library/LaunchDaemons/xnulinux.pboard.plist",
                "Library/LaunchDaemons/xnulinux.thumbnails.plist",
                "Library/LaunchDaemons/xnulinux.quicklook.plist",
                "Library/LaunchDaemons/xnulinux.windowmanager.plist",
                "Library/Application Support/xnulinux/xnu-desktop",
                "Library/Application Support/xnulinux/libxnu_prelogin_win.dylib",
            ):
                (target / stale).write_bytes(b"stale")
            (artifacts / "XnuCpuMetal.bundle/Contents/MacOS").mkdir(parents=True)
            (artifacts / "XnuCpuMetal.bundle/Contents/MacOS/XnuCpuMetal").write_bytes(b"metal")
            (artifacts / "XnuAudio.driver/Contents/MacOS").mkdir(parents=True)
            (artifacts / "XnuAudio.driver/Contents/MacOS/XnuAudio").write_bytes(b"audio")
            (artifacts / "xnu-clip-agent").write_bytes(b"clip")

            subprocess.run(
                [
                    "bash",
                    str(ROOT / "scripts/x86-prep-apfs.sh"),
                    "--target",
                    str(target),
                    "--artifacts",
                    str(artifacts),
                ],
                check=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )

            self.assertTrue((target / "Library/GPUBundles/XnuCpuMetal.bundle/Contents/MacOS/XnuCpuMetal").is_file())
            self.assertTrue((target / "Library/Audio/Plug-Ins/HAL/XnuAudio.driver/Contents/MacOS/XnuAudio").is_file())
            self.assertTrue((target / "Library/Application Support/xnulinux/xnu-clip-agent").is_file())
            self.assertTrue((target / "Library/LaunchAgents/xnulinux.clipboard.plist").is_file())
            self.assertTrue((target / "Library/LaunchDaemons/xnulinux.shell.plist").is_file())
            self.assertTrue((target / "Library/LaunchDaemons/xnulinux.preboot.plist").is_file())
            self.assertTrue((target / "Library/Displays/Contents/Resources/Overrides/DisplayVendorID-61d5/DisplayProductID-2600").is_file())
            for stale in (
                "Library/LaunchDaemons/xnulinux.desktop.plist",
                "Library/LaunchDaemons/xnulinux.pboard.plist",
                "Library/LaunchDaemons/xnulinux.thumbnails.plist",
                "Library/LaunchDaemons/xnulinux.quicklook.plist",
                "Library/LaunchDaemons/xnulinux.windowmanager.plist",
                "Library/Application Support/xnulinux/xnu-desktop",
                "Library/Application Support/xnulinux/libxnu_prelogin_win.dylib",
            ):
                self.assertFalse((target / stale).exists(), f"{stale} should have been removed")

            ws = plistlib.loads((target / "Library/Preferences/com.apple.windowserver.plist").read_bytes())
            self.assertTrue(ws["DisplayResolutionEnabled"])

            disabled = plistlib.loads((target / "private/var/db/com.apple.xpc.launchd/disabled.plist").read_bytes())
            self.assertNotIn("com.apple.audio.coreaudiod", disabled)
            self.assertNotIn("com.apple.audiomxd", disabled)
            self.assertTrue(disabled["com.apple.kernelmanagerd"])

    def test_probe_split_volume_group_and_single_layouts(self):
        """Synthesize a minimal valid APFS container (NXSB + OMAP + APSB) and verify split Volume Group probing."""
        import uuid

        probe = load_script("apfs_probe", ROOT / "scripts/apfs-probe.py")
        blk_sz = 4096
        nx_uuid = uuid.uuid4()
        sys_uuid = uuid.uuid4()
        data_uuid = uuid.uuid4()
        pre_uuid = uuid.uuid4()
        grp_uuid = data_uuid  # Apple uses Data volume UUID as Volume Group ID

        def make_container(path: Path, pair_group: bool) -> None:
            # Blocks: 0=NXSB, 1=OMAP, 2=OMAP leaf B-tree, 3=System APSB, 4=Data APSB, 5=Preboot APSB
            img = bytearray(6 * blk_sz)
            xid = 42

            # Block 0: NXSB
            nxsb = bytearray(blk_sz)
            struct.pack_into("<Q", nxsb, 16, xid)
            nxsb[32:36] = b"NXSB"
            struct.pack_into("<I", nxsb, 36, blk_sz)
            nxsb[72:88] = nx_uuid.bytes
            struct.pack_into("<I", nxsb, 104, 0)  # no extra checkpoint area
            struct.pack_into("<Q", nxsb, 160, 1)  # nx_omap_oid = block 1
            struct.pack_into("<Q", nxsb, 184, 1001)  # fs_oid[0] = System
            if pair_group:
                struct.pack_into("<Q", nxsb, 192, 1002)  # fs_oid[1] = Data
                struct.pack_into("<Q", nxsb, 200, 1003)  # fs_oid[2] = Preboot
            else:
                struct.pack_into("<Q", nxsb, 192, 1003)  # fs_oid[1] = Preboot
            img[0:blk_sz] = nxsb

            # Block 1: OMAP phys
            omap = bytearray(blk_sz)
            struct.pack_into("<Q", omap, 48, 2)  # om_tree_oid = block 2
            img[blk_sz : 2 * blk_sz] = omap

            # Block 2: OMAP leaf B-tree (BTNODE_ROOT | BTNODE_LEAF | BTNODE_FIXED_KV_SIZE = 7)
            node = bytearray(blk_sz)
            vol_map = [(1001, 3), (1002, 4), (1003, 5)] if pair_group else [(1001, 3), (1003, 5)]
            nkeys = len(vol_map)
            toc_off = 0
            toc_len = nkeys * 4
            struct.pack_into("<HHI", node, 32, 7, 0, nkeys)
            struct.pack_into("<HH", node, 40, toc_off, toc_len)
            keys_base = 56 + toc_off + toc_len
            vals_end = blk_sz - 40  # BTNODE_ROOT footer
            for i, (oid, paddr) in enumerate(vol_map):
                k_off = i * 16
                v_off = (i + 1) * 16
                struct.pack_into("<HH", node, 56 + i * 4, k_off, v_off)
                struct.pack_into("<QQ", node, keys_base + k_off, oid, xid)
                struct.pack_into("<IIQ", node, vals_end - v_off, 0, blk_sz, paddr)
            img[2 * blk_sz : 3 * blk_sz] = node

            def make_apsb(vol_u: uuid.UUID, name: str, role: int, grp_u: uuid.UUID | None) -> bytes:
                b = bytearray(blk_sz)
                b[32:36] = b"APSB"
                b[240:256] = vol_u.bytes
                nb = name.encode("utf-8")
                b[704 : 704 + len(nb)] = nb
                struct.pack_into("<H", b, 964, role)
                if grp_u is not None:
                    b[1008:1024] = grp_u.bytes
                return bytes(b)

            img[3 * blk_sz : 4 * blk_sz] = make_apsb(sys_uuid, "Macintosh HD", probe.APFS_VOL_ROLE_SYSTEM, grp_uuid if pair_group else None)
            if pair_group:
                img[4 * blk_sz : 5 * blk_sz] = make_apsb(data_uuid, "Macintosh HD - Data", probe.APFS_VOL_ROLE_DATA, grp_uuid)
            img[5 * blk_sz : 6 * blk_sz] = make_apsb(pre_uuid, "Preboot", probe.APFS_VOL_ROLE_PREBOOT, None)
            path.write_bytes(img)

        with tempfile.TemporaryDirectory() as td:
            split_img = Path(td) / "split.apfs"
            make_container(split_img, pair_group=True)
            out = subprocess.check_output(["python3", str(ROOT / "scripts/apfs-probe.py"), str(split_img)], text=True)
            kv = dict(line.split("=", 1) for line in out.strip().splitlines())
            self.assertEqual(kv["APFS_LAYOUT"], "split")
            self.assertEqual(kv["ROOT_UUID"], str(sys_uuid).upper())
            self.assertEqual(kv["DATA_UUID"], str(data_uuid).upper())
            self.assertEqual(kv["VOLUME_GROUP_UUID"], str(grp_uuid).upper())
            self.assertEqual(kv["BOOT_UUID"], str(grp_uuid).upper())
            self.assertEqual(kv["PREBOOT_UUID"], str(pre_uuid).upper())

            single_img = Path(td) / "single.apfs"
            make_container(single_img, pair_group=False)
            out2 = subprocess.check_output(["python3", str(ROOT / "scripts/apfs-probe.py"), str(single_img)], text=True)
            kv2 = dict(line.split("=", 1) for line in out2.strip().splitlines())
            self.assertEqual(kv2["APFS_LAYOUT"], "single")
            self.assertEqual(kv2["ROOT_UUID"], str(sys_uuid).upper())
            self.assertEqual(kv2["BOOT_UUID"], str(sys_uuid).upper())
            self.assertNotIn("VOLUME_GROUP_UUID", kv2)


if __name__ == "__main__":
    unittest.main()
