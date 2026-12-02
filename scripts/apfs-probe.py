#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Zero-dependency APFS container & volume UUID prober for xnulinux.

Inspects a raw APFS container image or a GPT-partitioned disk image / block
device (512B or 4096B sectors), locates the latest committed NXSB checkpoint,
walks the container OMAP B-tree, and extracts System/Preboot/Data/Boot volume
UUIDs so scripts/x86-boot.sh can boot native APFS disks without manual .conf
UUID files.

Usage:
    scripts/apfs-probe.py DISK_OR_IMG [--list]
"""
import argparse
import struct
import sys
import uuid

APFS_GPT_TYPE = bytes.fromhex("ef57347c0000aa11aa1100306543ecac")

APFS_VOL_ROLE_NONE = 0x0000
APFS_VOL_ROLE_SYSTEM = 0x0001
APFS_VOL_ROLE_USER = 0x0002
APFS_VOL_ROLE_RECOVERY = 0x0004
APFS_VOL_ROLE_VM = 0x0008
APFS_VOL_ROLE_PREBOOT = 0x0010
APFS_VOL_ROLE_INSTALLER = 0x0020
APFS_VOL_ROLE_DATA = 0x0040
APFS_VOL_ROLE_BASEBAND = 0x0080
APFS_VOL_ROLE_UPDATE = 0x00C0

ROLE_NAMES = {
    APFS_VOL_ROLE_NONE: "None",
    APFS_VOL_ROLE_SYSTEM: "System",
    APFS_VOL_ROLE_USER: "User",
    APFS_VOL_ROLE_RECOVERY: "Recovery",
    APFS_VOL_ROLE_VM: "VM",
    APFS_VOL_ROLE_PREBOOT: "Preboot",
    APFS_VOL_ROLE_INSTALLER: "Installer",
    APFS_VOL_ROLE_DATA: "Data",
    APFS_VOL_ROLE_BASEBAND: "Baseband",
    APFS_VOL_ROLE_UPDATE: "Update",
}

ZERO_UUID = b"\x00" * 16

BTNODE_ROOT = 0x0001
BTNODE_LEAF = 0x0002
BTNODE_FIXED_KV_SIZE = 0x0004


def find_apfs_container_offset(fh):
    """Return byte offset of the APFS container (NXSB) or None if not APFS."""
    fh.seek(0)
    blk0 = fh.read(4096)
    if len(blk0) >= 64 and blk0[32:36] == b"NXSB":
        return 0

    for sec_sz in (512, 4096):
        fh.seek(sec_sz)
        hdr = fh.read(92)
        if len(hdr) < 92 or hdr[:8] != b"EFI PART":
            continue
        part_lba, num_parts, part_sz = struct.unpack_from("<QII", hdr, 72)
        if part_sz < 128 or num_parts == 0 or num_parts > 256:
            continue
        fh.seek(part_lba * sec_sz)
        table = fh.read(num_parts * part_sz)
        for i in range(num_parts):
            ent = table[i * part_sz : (i + 1) * part_sz]
            if len(ent) < 56:
                break
            if ent[:16] == APFS_GPT_TYPE:
                first_lba = struct.unpack_from("<Q", ent, 32)[0]
                off = first_lba * sec_sz
                fh.seek(off + 32)
                if fh.read(4) == b"NXSB":
                    return off
    return None


def read_block(fh, base_off, blk_sz, paddr):
    fh.seek(base_off + paddr * blk_sz)
    b = fh.read(blk_sz)
    if len(b) != blk_sz:
        raise EOFError(f"short read at block {paddr}")
    return b


def find_latest_nxsb(fh, base_off):
    b0 = read_block(fh, base_off, 4096, 0)
    if b0[32:36] != b"NXSB":
        raise RuntimeError("missing NXSB magic")
    blk_sz = struct.unpack_from("<I", b0, 36)[0]
    if blk_sz not in (4096, 8192, 16384, 32768, 65536):
        raise RuntimeError(f"unexpected APFS block size {blk_sz}")
    if blk_sz != 4096:
        b0 = read_block(fh, base_off, blk_sz, 0)

    best_xid = struct.unpack_from("<Q", b0, 16)[0]
    best_blk = b0
    xp_desc_blocks = struct.unpack_from("<I", b0, 104)[0]
    xp_desc_base = struct.unpack_from("<Q", b0, 112)[0]

    # Contiguous checkpoint descriptor area (bit 31 clear)
    if (xp_desc_blocks & 0x80000000) == 0 and 0 < xp_desc_blocks <= 4096:
        for i in range(xp_desc_blocks):
            try:
                cand = read_block(fh, base_off, blk_sz, xp_desc_base + i)
            except EOFError:
                break
            if cand[32:36] == b"NXSB":
                xid = struct.unpack_from("<Q", cand, 16)[0]
                if xid >= best_xid:
                    best_xid = xid
                    best_blk = cand
    return blk_sz, best_xid, best_blk


def omap_lookup(fh, base_off, blk_sz, tree_paddr, target_oid, max_xid):
    """Walk an APFS OMAP B-tree to resolve virtual OID -> physical block."""
    cur_paddr = tree_paddr
    for _depth in range(16):
        node = read_block(fh, base_off, blk_sz, cur_paddr)
        flags, _level, nkeys = struct.unpack_from("<HHI", node, 32)
        toc_off, toc_len = struct.unpack_from("<HH", node, 40)
        is_leaf = (flags & BTNODE_LEAF) != 0
        is_fixed = (flags & BTNODE_FIXED_KV_SIZE) != 0
        is_root = (flags & BTNODE_ROOT) != 0

        keys_base = 56 + toc_off + toc_len
        vals_end = blk_sz - (40 if is_root else 0)
        entries = []
        for i in range(nkeys):
            if is_fixed:
                k_off, v_off = struct.unpack_from("<HH", node, 56 + toc_off + i * 4)
            else:
                k_off, _k_len, v_off, _v_len = struct.unpack_from("<HHHH", node, 56 + toc_off + i * 8)
            k_pos = keys_base + k_off
            v_pos = vals_end - v_off
            if k_pos + 16 > blk_sz or v_pos + 8 > blk_sz:
                continue
            oid, xid = struct.unpack_from("<QQ", node, k_pos)
            entries.append((oid, xid, v_pos))

        if is_leaf:
            best = None
            for oid, xid, v_pos in entries:
                if oid == target_oid and xid <= max_xid:
                    if v_pos + 16 <= blk_sz:
                        _ov_flags, _ov_size, ov_paddr = struct.unpack_from("<IIQ", node, v_pos)
                        if best is None or xid > best[0]:
                            best = (xid, ov_paddr)
            return best[1] if best else None
        else:
            chosen = None
            for oid, xid, v_pos in entries:
                if (oid, xid) <= (target_oid, max_xid):
                    chosen = struct.unpack_from("<Q", node, v_pos)[0]
                else:
                    break
            if chosen is None:
                return None
            cur_paddr = chosen
    return None


def probe_apfs(path):
    with open(path, "rb") as fh:
        base_off = find_apfs_container_offset(fh)
        if base_off is None:
            return None
        blk_sz, nx_xid, nxsb = find_latest_nxsb(fh, base_off)
        nx_uuid = str(uuid.UUID(bytes=nxsb[72:88])).upper()
        nx_omap_oid = struct.unpack_from("<Q", nxsb, 160)[0]
        omap = read_block(fh, base_off, blk_sz, nx_omap_oid)
        om_tree_oid = struct.unpack_from("<Q", omap, 48)[0]

        volumes = []
        for idx in range(100):
            fs_oid = struct.unpack_from("<Q", nxsb, 184 + idx * 8)[0]
            if fs_oid == 0:
                continue
            paddr = omap_lookup(fh, base_off, blk_sz, om_tree_oid, fs_oid, nx_xid)
            if paddr is None:
                continue
            apsb = read_block(fh, base_off, blk_sz, paddr)
            if apsb[32:36] != b"APSB":
                continue
            vol_uuid = str(uuid.UUID(bytes=apsb[240:256])).upper()
            raw_name = apsb[704:960]
            vol_name = raw_name.split(b"\x00", 1)[0].decode("utf-8", "replace")
            role = struct.unpack_from("<H", apsb, 964)[0]
            # apfs_volume_group_id lives at APSB offset 0x3f0 (1008), 16-byte UUID.
            raw_group = apsb[1008:1024] if len(apsb) >= 1024 else ZERO_UUID
            group_uuid = "" if raw_group == ZERO_UUID else str(uuid.UUID(bytes=raw_group)).upper()
            volumes.append({
                "index": idx,
                "oid": fs_oid,
                "uuid": vol_uuid,
                "group_uuid": group_uuid,
                "name": vol_name,
                "role": role,
                "role_name": ROLE_NAMES.get(role, f"0x{role:x}"),
            })
        return {"container_uuid": nx_uuid, "offset": base_off, "block_size": blk_sz, "volumes": volumes}


def main():
    ap = argparse.ArgumentParser(description="Probe APFS container and volume UUIDs.")
    ap.add_argument("image", help="Path to APFS disk image or block device")
    ap.add_argument("--list", action="store_true", help="List all APFS volumes in human-readable format")
    args = ap.parse_args()

    info = probe_apfs(args.image)
    if info is None:
        sys.exit(1)

    if args.list:
        print(f"Container {info['container_uuid']} (offset={info['offset']}, block_size={info['block_size']})")
        for v in info["volumes"]:
            grp = f"  [group={v['group_uuid']}]" if v.get("group_uuid") else ""
            print(f"  {v['role_name']:<10} {v['uuid']}  {v['name']}{grp}")
        return

    sys_vol = None
    preboot_vol = None
    data_vol = None
    for v in info["volumes"]:
        if v["role"] == APFS_VOL_ROLE_SYSTEM and sys_vol is None:
            sys_vol = v
        elif v["role"] == APFS_VOL_ROLE_PREBOOT and preboot_vol is None:
            preboot_vol = v
        elif v["role"] == APFS_VOL_ROLE_DATA and data_vol is None:
            data_vol = v

    # Prefer a Data volume paired in the same Volume Group as the System volume.
    if sys_vol and sys_vol.get("group_uuid"):
        for v in info["volumes"]:
            if v["role"] == APFS_VOL_ROLE_DATA and v.get("group_uuid") == sys_vol["group_uuid"]:
                data_vol = v
                break

    if sys_vol is None and info["volumes"]:
        # Single-volume APFS (e.g. BaseSystem) fallback
        sys_vol = info["volumes"][0]

    root_uuid = sys_vol["uuid"] if sys_vol else ""
    preboot_uuid = preboot_vol["uuid"] if preboot_vol else ""
    data_uuid = data_vol["uuid"] if data_vol else ""
    group_uuid = ""
    if sys_vol and data_vol and sys_vol.get("group_uuid") and sys_vol["group_uuid"] == data_vol.get("group_uuid"):
        group_uuid = sys_vol["group_uuid"]
    boot_uuid = group_uuid or root_uuid
    layout = "split" if group_uuid else "single"

    if root_uuid:
        print(f"ROOT_UUID={root_uuid}")
        print(f"BOOT_UUID={boot_uuid}")
    if preboot_uuid:
        print(f"PREBOOT_UUID={preboot_uuid}")
    if data_uuid:
        print(f"DATA_UUID={data_uuid}")
    if group_uuid:
        print(f"VOLUME_GROUP_UUID={group_uuid}")
    print(f"APFS_LAYOUT={layout}")
    print(f"CONTAINER_UUID={info['container_uuid']}")


if __name__ == "__main__":
    main()
