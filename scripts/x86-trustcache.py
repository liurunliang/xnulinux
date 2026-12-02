#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Inspect Mach-O code signatures and merge local CDHashes into a v2 Static TrustCache.

Apple's AMFI (AppleMobileFileIntegrity.kext) validates code signatures against the
static TrustCache passed by xnu.ko at /chosen/memory-map/TrustCache.  When locally
cross-compiled x86_64 Mach-O binaries (XnuCpuMetal.bundle, libxnu_m2v.dylib,
XnuAudio.driver, xnu-clip-agent, xnu-desktop, libxnu_prelogin_win.dylib) are linked
with `-Wl,-adhoc_codesign` and their 20-byte SHA-256 CDHashes are merged into the
v2 static TrustCache, AMFI recognizes them as trusted static-cache binaries without
requiring `amfi_get_out_of_my_way=1`.

Usage:
  # Inspect a TrustCache or Mach-O / .bundle / .driver:
  python3 scripts/x86-trustcache.py inspect build/macos26-intel/macos26-os.tc
  python3 scripts/x86-trustcache.py inspect build/macos26-intel/XnuCpuMetal.bundle

  # Merge local signed binaries into macos26-os.tc (auto-preserving macos26-os.apple.tc):
  python3 scripts/x86-trustcache.py merge \
    --base build/macos26-intel/macos26-os.apple.tc \
    --out build/macos26-intel/macos26-os.tc \
    build/macos26-intel/XnuCpuMetal.bundle \
    build/macos26-intel/XnuAudio.driver \
    build/macos26-intel/xnu-clip-agent

  # Verify that every Mach-O is validly signed and registered in the TrustCache:
  python3 scripts/x86-trustcache.py verify --tc build/macos26-intel/macos26-os.tc ...
"""
from __future__ import annotations

import argparse
import dataclasses
import hashlib
import os
import plistlib
import shutil
import struct
import sys
import uuid
from pathlib import Path
from typing import Iterable

# Mach-O magic constants
MH_MAGIC_64 = 0xFEEDFACF
MH_CIGAM_64 = 0xCFFAEDFE
FAT_MAGIC = 0xCAFEBABE
FAT_CIGAM = 0xBEBAFECA
FAT_MAGIC_64 = 0xCAFEBABF
FAT_CIGAM_64 = 0xBFBAFECA

LC_SEGMENT_64 = 0x19
LC_CODE_SIGNATURE = 0x1D

# Code Signing blob constants (osfmk/kern/cs_blobs.h)
CSMAGIC_EMBEDDED_SIGNATURE = 0xFADE0CC0
CSMAGIC_CODEDIRECTORY = 0xFADE0C02
CSMAGIC_BLOBWRAPPER = 0xFADE0B01
CSMAGIC_EMBEDDED_ENTITLEMENTS = 0xFADE7171
CSMAGIC_EMBEDDED_DER_ENTITLEMENTS = 0xFADE7172

CSSLOT_CODEDIRECTORY = 0
CSSLOT_ENTITLEMENTS = 5
CSSLOT_DER_ENTITLEMENTS = 7
CSSLOT_ALTERNATE_CODEDIRECTORIES = 0x1000
CSSLOT_ALTERNATE_CODEDIRECTORY_MAX = 5
CSSLOT_SIGNATURESLOT = 0x10000

CS_ADHOC = 0x00000002
CS_CD_VERSION_EXECSEG = 0x20400
CS_CD_HEADER_FMT = ">IIIIIIIIIBBBBIIIIQQQQ"
CS_CD_HEADER_SIZE = struct.calcsize(CS_CD_HEADER_FMT)  # 88 bytes

CS_HASHTYPE_SHA1 = 1
CS_HASHTYPE_SHA256 = 2
CS_HASHTYPE_SHA256_TRUNCATED = 3
CS_HASHTYPE_SHA384 = 4

# v2 Static TrustCache constants (bsd/kern/kern_trustcache.c, TrustCache/RawTypes.h)
TC_VERSION_2 = 2
TC_HEADER_FMT = "<I16sI"
TC_HEADER_SIZE = struct.calcsize(TC_HEADER_FMT)  # 24 bytes
TC_ENTRY_FMT = "<20sBBH"
TC_ENTRY_SIZE = struct.calcsize(TC_ENTRY_FMT)  # 24 bytes
TC_CDHASH_LEN = 20

TC_HASH_TYPE_SHA1 = 1
TC_HASH_TYPE_SHA256 = 2

MACHO_MAGICS = {
    struct.pack("<I", MH_MAGIC_64),
    struct.pack(">I", MH_MAGIC_64),
    struct.pack(">I", FAT_MAGIC),
    struct.pack(">I", FAT_MAGIC_64),
}


@dataclasses.dataclass(frozen=True)
class CodeSignatureInfo:
    path: Path
    arch_offset: int
    identifier: str
    version: int
    flags: int
    hash_type: int
    page_size: int
    code_limit: int
    cdhash: bytes
    has_entitlements: bool
    has_cms_slot: bool = False
    pages_verified: bool | None = None


@dataclasses.dataclass
class TrustCacheV2:
    version: int
    tc_uuid: bytes
    # Map 20-byte cdhash -> (hash_type, flags, constraint_category)
    entries: dict[bytes, tuple[int, int, int]]


def _is_macho_file(path: Path) -> bool:
    if path.is_symlink() or not path.is_file():
        return False
    try:
        with path.open("rb") as f:
            head = f.read(4)
    except OSError:
        return False
    return head in MACHO_MAGICS


def discover_macho_files(paths: Iterable[Path]) -> list[Path]:
    """Expand files and bundle/driver directories into sorted Mach-O file paths."""
    found: list[Path] = []
    seen: set[Path] = set()
    for p in paths:
        if p.is_file() and not p.is_symlink():
            rp = p.resolve()
            if _is_macho_file(p) and rp not in seen:
                seen.add(rp)
                found.append(p)
        elif p.is_dir() and not p.is_symlink():
            for root, dirs, files in os.walk(p, followlinks=False):
                dirs.sort()
                for name in sorted(files):
                    cand = Path(root) / name
                    if _is_macho_file(cand):
                        rc = cand.resolve()
                        if rc not in seen:
                            seen.add(rc)
                            found.append(cand)
        else:
            raise FileNotFoundError(f"path not found: {p}")
    return found


def _iter_macho_slices(data: bytes) -> list[tuple[int, int]]:
    """Return list of (offset, size) for each Mach-O slice in a thin or fat image."""
    if len(data) < 32:
        raise ValueError("file too small to be a Mach-O binary")
    be_magic = struct.unpack_from(">I", data, 0)[0]
    if be_magic == FAT_MAGIC:
        nfat = struct.unpack_from(">I", data, 4)[0]
        slices = []
        for i in range(nfat):
            off = 8 + i * 20
            if off + 20 > len(data):
                raise ValueError("truncated fat_arch table")
            _cputype, _cpusub, foff, fsize, _align = struct.unpack_from(">IIIII", data, off)
            slices.append((foff, fsize))
        return slices
    if be_magic == FAT_MAGIC_64:
        nfat = struct.unpack_from(">I", data, 4)[0]
        slices = []
        for i in range(nfat):
            off = 8 + i * 32
            if off + 32 > len(data):
                raise ValueError("truncated fat_arch_64 table")
            _cputype, _cpusub, foff, fsize, _align, _res = struct.unpack_from(">IIQQII", data, off)
            slices.append((foff, fsize))
        return slices
    return [(0, len(data))]


def _hash_digest(hash_type: int, payload: bytes) -> bytes:
    if hash_type in (CS_HASHTYPE_SHA256, CS_HASHTYPE_SHA256_TRUNCATED):
        return hashlib.sha256(payload).digest()
    if hash_type == CS_HASHTYPE_SHA1:
        return hashlib.sha1(payload).digest()
    if hash_type == CS_HASHTYPE_SHA384:
        return hashlib.sha384(payload).digest()
    raise ValueError(f"unsupported CodeDirectory hashType={hash_type}")


def _verify_code_pages(
    slice_data: bytes,
    cd_blob: bytes,
    hash_offset: int,
    n_code_slots: int,
    code_limit: int,
    hash_size: int,
    hash_type: int,
    page_size: int,
) -> bool:
    if page_size <= 0 or code_limit > len(slice_data):
        return False
    expected_slots = (code_limit + page_size - 1) // page_size
    if expected_slots != n_code_slots:
        return False
    for slot in range(n_code_slots):
        start = slot * page_size
        end = min(start + page_size, code_limit)
        digest = _hash_digest(hash_type, slice_data[start:end])[:hash_size]
        slot_off = hash_offset + slot * hash_size
        if slot_off + hash_size > len(cd_blob):
            return False
        if cd_blob[slot_off : slot_off + hash_size] != digest:
            return False
    return True


def parse_macho_code_signatures(
    data: bytes, path: Path = Path("<memory>"), *, verify_pages: bool = False
) -> list[CodeSignatureInfo]:
    """Parse LC_CODE_SIGNATURE from each Mach-O slice and compute its 20-byte CDHash."""
    results: list[CodeSignatureInfo] = []
    for slice_off, slice_len in _iter_macho_slices(data):
        if slice_off + slice_len > len(data) or slice_len < 32:
            raise ValueError(f"{path}: invalid Mach-O slice ({slice_off}, {slice_len})")
        sdata = data[slice_off : slice_off + slice_len]
        le_magic = struct.unpack_from("<I", sdata, 0)[0]
        if le_magic == MH_MAGIC_64:
            endian = "<"
        elif le_magic == MH_CIGAM_64:
            endian = ">"
        else:
            raise ValueError(f"{path}: unsupported Mach-O magic 0x{le_magic:08x}")

        _magic, _cputype, _cpusub, _ftype, ncmds, _sizeofcmds, _flags, _res = struct.unpack_from(
            f"{endian}8I", sdata, 0
        )
        off = 32
        sig_off = sig_sz = 0
        for _ in range(ncmds):
            if off + 8 > len(sdata):
                raise ValueError(f"{path}: truncated load commands")
            cmd, cmdsize = struct.unpack_from(f"{endian}2I", sdata, off)
            if cmdsize < 8 or off + cmdsize > len(sdata):
                raise ValueError(f"{path}: invalid load command size {cmdsize}")
            if cmd == LC_CODE_SIGNATURE:
                sig_off, sig_sz = struct.unpack_from(f"{endian}2I", sdata, off + 8)
                break
            off += cmdsize

        if sig_sz == 0:
            raise ValueError(f"{path}: missing LC_CODE_SIGNATURE (link with -Wl,-adhoc_codesign)")
        if sig_off + sig_sz > len(sdata) or sig_sz < 12:
            raise ValueError(f"{path}: truncated LC_CODE_SIGNATURE ({sig_off}+{sig_sz})")

        sb = sdata[sig_off : sig_off + sig_sz]
        smagic, slen, scnt = struct.unpack_from(">3I", sb, 0)
        if smagic != CSMAGIC_EMBEDDED_SIGNATURE:
            raise ValueError(f"{path}: unexpected signature superblob magic 0x{smagic:08x}")
        if slen > len(sb) or 12 + scnt * 8 > len(sb):
            raise ValueError(f"{path}: malformed signature superblob header")

        cd_candidates: list[tuple[int, bytes]] = []
        has_entitlements = False
        has_cms_slot = False
        for i in range(scnt):
            btype, boff = struct.unpack_from(">2I", sb, 12 + i * 8)
            if boff + 8 > len(sb):
                raise ValueError(f"{path}: signature blob index out of range")
            bmagic, blen = struct.unpack_from(">2I", sb, boff)
            if boff + blen > len(sb) or blen < 8:
                raise ValueError(f"{path}: truncated signature blob len={blen}")
            if bmagic == CSMAGIC_CODEDIRECTORY and (
                btype == CSSLOT_CODEDIRECTORY
                or (
                    CSSLOT_ALTERNATE_CODEDIRECTORIES
                    <= btype
                    < CSSLOT_ALTERNATE_CODEDIRECTORIES + CSSLOT_ALTERNATE_CODEDIRECTORY_MAX
                )
            ):
                cd_candidates.append((btype, sb[boff : boff + blen]))
            elif bmagic in (CSMAGIC_EMBEDDED_ENTITLEMENTS, CSMAGIC_EMBEDDED_DER_ENTITLEMENTS):
                has_entitlements = True
            elif btype == CSSLOT_SIGNATURESLOT and bmagic == CSMAGIC_BLOBWRAPPER:
                has_cms_slot = True

        if not cd_candidates:
            raise ValueError(f"{path}: LC_CODE_SIGNATURE has no CodeDirectory blob")

        # Prefer SHA-256 CodeDirectory (hashType == 2), matching Apple AMFI / TrustCache v2.
        chosen: CodeSignatureInfo | None = None
        for _btype, cd_blob in cd_candidates:
            if len(cd_blob) < 40:
                raise ValueError(f"{path}: CodeDirectory too short ({len(cd_blob)} bytes)")
            (
                _cd_magic,
                _cd_len,
                version,
                flags,
                hash_offset,
                ident_offset,
                _n_special,
                n_code_slots,
                code_limit,
                hash_size,
                hash_type,
                _platform,
                page_size_log2,
            ) = struct.unpack_from(">IIIIIIIIIBBBB", cd_blob, 0)
            if ident_offset >= len(cd_blob):
                raise ValueError(f"{path}: invalid CodeDirectory identOffset")
            ident = cd_blob[ident_offset:].split(b"\x00", 1)[0].decode("utf-8", errors="replace")
            page_size = (1 << page_size_log2) if page_size_log2 else 0
            cdhash = _hash_digest(hash_type, cd_blob)[:TC_CDHASH_LEN]
            verified: bool | None = None
            if verify_pages:
                verified = _verify_code_pages(
                    sdata,
                    cd_blob,
                    hash_offset,
                    n_code_slots,
                    code_limit,
                    hash_size,
                    hash_type,
                    page_size,
                )
            info = CodeSignatureInfo(
                path=path,
                arch_offset=slice_off,
                identifier=ident,
                version=version,
                flags=flags,
                hash_type=hash_type,
                page_size=page_size,
                code_limit=code_limit,
                cdhash=cdhash,
                has_entitlements=has_entitlements,
                has_cms_slot=has_cms_slot,
                pages_verified=verified,
            )
            if hash_type == CS_HASHTYPE_SHA256:
                chosen = info
                break
            if chosen is None:
                chosen = info

        assert chosen is not None
        results.append(chosen)
    return results


def parse_trustcache(data: bytes) -> TrustCacheV2:
    """Parse a v2 Static TrustCache binary."""
    if len(data) < TC_HEADER_SIZE:
        raise ValueError(f"trustcache too small ({len(data)} bytes)")
    version, tc_uuid, num_entries = struct.unpack_from(TC_HEADER_FMT, data, 0)
    if version != TC_VERSION_2:
        raise ValueError(f"unsupported trustcache version {version} (expected 2)")
    expected_len = TC_HEADER_SIZE + num_entries * TC_ENTRY_SIZE
    if len(data) != expected_len:
        raise ValueError(
            f"trustcache size mismatch: got {len(data)} bytes, expected {expected_len} for {num_entries} entries"
        )
    entries: dict[bytes, tuple[int, int, int]] = {}
    prev: bytes | None = None
    for i in range(num_entries):
        off = TC_HEADER_SIZE + i * TC_ENTRY_SIZE
        cdhash, hash_type, flags, cc = struct.unpack_from(TC_ENTRY_FMT, data, off)
        if prev is not None and cdhash <= prev:
            raise ValueError(f"trustcache entries not strictly sorted at index {i}")
        prev = cdhash
        entries[cdhash] = (hash_type, flags, cc)
    return TrustCacheV2(version=version, tc_uuid=tc_uuid, entries=entries)


def serialize_trustcache(tc: TrustCacheV2) -> bytes:
    """Serialize a TrustCacheV2 with entries sorted strictly by 20-byte cdhash."""
    sorted_keys = sorted(tc.entries.keys())
    out = bytearray(TC_HEADER_SIZE + len(sorted_keys) * TC_ENTRY_SIZE)
    struct.pack_into(TC_HEADER_FMT, out, 0, TC_VERSION_2, tc.tc_uuid, len(sorted_keys))
    for i, cdhash in enumerate(sorted_keys):
        if len(cdhash) != TC_CDHASH_LEN:
            raise ValueError(f"cdhash length must be {TC_CDHASH_LEN}, got {len(cdhash)}")
        hash_type, flags, cc = tc.entries[cdhash]
        struct.pack_into(TC_ENTRY_FMT, out, TC_HEADER_SIZE + i * TC_ENTRY_SIZE, cdhash, hash_type, flags, cc)
    return bytes(out)


def _cs_hashtype_to_tc_hashtype(cs_hash_type: int) -> int:
    if cs_hash_type in (CS_HASHTYPE_SHA256, CS_HASHTYPE_SHA256_TRUNCATED):
        return TC_HASH_TYPE_SHA256
    if cs_hash_type == CS_HASHTYPE_SHA1:
        return TC_HASH_TYPE_SHA1
    raise ValueError(f"CodeDirectory hash_type={cs_hash_type} is not supported in TrustCache v2")


def merge_trustcache(
    base_path: Path,
    out_path: Path,
    targets: list[Path],
    *,
    auto_backup_base: bool = True,
    verify_pages: bool = True,
    constraint_category: int = 0,
    flags: int = 0,
) -> tuple[int, int, list[CodeSignatureInfo]]:
    """Merge CDHashes from targets into a v2 static TrustCache.

    If `base_path` does not exist yet and `out_path` does (and `auto_backup_base`
    is True), `out_path` is first snapshotted to `base_path` so Apple's pristine
    base TrustCache is preserved across rebuilds.

    Returns (base_count, added_count, merged_infos).
    """
    if not base_path.is_file():
        if auto_backup_base and out_path.is_file():
            base_path.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(out_path, base_path)
            print(f"x86-trustcache: preserved pristine base trustcache -> {base_path}")
        else:
            raise FileNotFoundError(f"base trustcache not found: {base_path}")

    tc = parse_trustcache(base_path.read_bytes())
    base_count = len(tc.entries)

    macho_files = discover_macho_files(targets)
    if not macho_files:
        raise ValueError("no Mach-O binaries found in target paths")

    infos: list[CodeSignatureInfo] = []
    added = 0
    for mf in macho_files:
        sigs = parse_macho_code_signatures(mf.read_bytes(), path=mf, verify_pages=verify_pages)
        for sig in sigs:
            if verify_pages and sig.pages_verified is False:
                raise ValueError(f"{mf}: CodeDirectory page hash verification FAILED")
            infos.append(sig)
            tc_ht = _cs_hashtype_to_tc_hashtype(sig.hash_type)
            if sig.cdhash not in tc.entries:
                tc.entries[sig.cdhash] = (tc_ht, flags, constraint_category)
                added += 1

    blob = serialize_trustcache(tc)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    tmp = out_path.with_suffix(out_path.suffix + ".tmp")
    tmp.write_bytes(blob)
    os.replace(tmp, out_path)
    return base_count, added, infos


def _der_len(n: int) -> bytes:
    if n < 0x80:
        return bytes([n])
    raw = n.to_bytes((n.bit_length() + 7) // 8, "big")
    return bytes([0x80 | len(raw)]) + raw


def _der_tlv(tag: int, body: bytes) -> bytes:
    return bytes([tag]) + _der_len(len(body)) + body


def _der_encode_value(val: object) -> bytes:
    if isinstance(val, bool):
        return _der_tlv(0x01, b"\xff" if val else b"\x00")
    if isinstance(val, int):
        if val == 0:
            raw = b"\x00"
        else:
            blen = (val.bit_length() + 8) // 8
            raw = val.to_bytes(blen, "big", signed=True)
        return _der_tlv(0x02, raw)
    if isinstance(val, str):
        return _der_tlv(0x0C, val.encode("utf-8"))
    if isinstance(val, list):
        return _der_tlv(0x30, b"".join(_der_encode_value(v) for v in val))
    if isinstance(val, dict):
        items = []
        for k in sorted(val.keys()):
            kb = str(k).encode("utf-8")
            items.append(_der_tlv(0x30, _der_tlv(0x0C, kb) + _der_encode_value(val[k])))
        # Apple CoreEntitlements DER v1 uses CONTEXT_SPECIFIC | CONSTRUCTED | SEQUENCE (0xB0) for dicts.
        return _der_tlv(0xB0, b"".join(items))
    raise TypeError(f"unsupported DER entitlement value type: {type(val).__name__}")


def encode_der_entitlements(entitlements: dict[str, object]) -> bytes:
    """Encode an entitlements dict into Apple CoreEntitlements DER v1 format (CCDER_ENTITLEMENTS)."""
    ver = _der_tlv(0x02, b"\x01")
    body = _der_encode_value(entitlements)
    # CCDER_ENTITLEMENTS = CCDER_APPLICATION (0x40) | CCDER_CONSTRUCTED (0x20) | CCDER_SEQUENCE (0x10) = 0x70
    return _der_tlv(0x70, ver + body)


def sign_macho_adhoc(
    data: bytes,
    *,
    identifier: str | None = None,
    entitlements: dict[str, object] | None = None,
    path: Path = Path("<memory>"),
) -> tuple[bytes, CodeSignatureInfo]:
    """Rewrite a 64-bit thin Mach-O's LC_CODE_SIGNATURE into Apple codesign-compatible ad-hoc format.

    Unlike `ld64.lld -adhoc_codesign`, Apple's x86_64 AMFI requires an 8-byte empty
    CSSLOT_SIGNATURESLOT (CSMAGIC_BLOBWRAPPER = 0xfade0b01, length = 8) inside the
    CS_SuperBlob so CoreTrust recognizes the binary as ad-hoc signed rather than
    failing with "has no CMS blob?".  Optionally embeds XML + DER entitlements.
    """
    if len(data) < 32:
        raise ValueError(f"{path}: file too small for 64-bit Mach-O")
    le_magic = struct.unpack_from("<I", data, 0)[0]
    if le_magic != MH_MAGIC_64:
        raise ValueError(f"{path}: sign_macho_adhoc expects thin 64-bit little-endian Mach-O")

    _magic, _cputype, _cpusub, filetype, ncmds, _sizeofcmds, _mflags, _res = struct.unpack_from("<8I", data, 0)
    off = 32
    linkedit_cmd_off = -1
    linkedit_fileoff = 0
    text_fileoff = 0
    text_filesize = 0
    sig_cmd_off = -1
    sig_off = 0
    sig_sz = 0
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<2I", data, off)
        if cmd == LC_SEGMENT_64:
            segname = data[off + 8 : off + 24].split(b"\x00", 1)[0].decode("latin1")
            _vm, _vs, fo, fs = struct.unpack_from("<4Q", data, off + 24)
            if segname == "__LINKEDIT":
                linkedit_cmd_off = off
                linkedit_fileoff = fo
            elif segname == "__TEXT":
                text_fileoff = fo
                text_filesize = fs
        elif cmd == LC_CODE_SIGNATURE:
            sig_cmd_off = off
            sig_off, sig_sz = struct.unpack_from("<2I", data, off + 8)
        off += cmdsize

    if sig_cmd_off < 0 or sig_off == 0 or sig_sz == 0:
        raise ValueError(f"{path}: missing LC_CODE_SIGNATURE (link with -Wl,-adhoc_codesign first)")
    if linkedit_cmd_off < 0:
        raise ValueError(f"{path}: missing __LINKEDIT segment")
    if sig_off + sig_sz != len(data):
        raise ValueError(f"{path}: LC_CODE_SIGNATURE ({sig_off}+{sig_sz}) is not at EOF ({len(data)})")

    # Preserve identifier and execSeg metadata from existing CodeDirectory if present.
    exec_seg_base = text_fileoff
    exec_seg_limit = text_filesize
    exec_seg_flags = 1 if filetype == 2 else 0  # CS_EXECSEG_MAIN_BINARY = 0x1 for MH_EXECUTE
    orig_ident = path.name
    try:
        old_sb = data[sig_off : sig_off + sig_sz]
        if len(old_sb) >= 20 and struct.unpack_from(">I", old_sb, 0)[0] == CSMAGIC_EMBEDDED_SIGNATURE:
            old_cnt = struct.unpack_from(">I", old_sb, 8)[0]
            for i in range(old_cnt):
                btype, boff = struct.unpack_from(">2I", old_sb, 12 + i * 8)
                if btype == CSSLOT_CODEDIRECTORY and boff + CS_CD_HEADER_SIZE <= len(old_sb):
                    cd_hdr = struct.unpack_from(CS_CD_HEADER_FMT, old_sb, boff)
                    if cd_hdr[0] == CSMAGIC_CODEDIRECTORY:
                        ident_off = cd_hdr[5]
                        orig_ident = old_sb[boff + ident_off :].split(b"\x00", 1)[0].decode("utf-8", errors="replace")
                        if cd_hdr[2] >= CS_CD_VERSION_EXECSEG:
                            exec_seg_base, exec_seg_limit, exec_seg_flags = cd_hdr[18], cd_hdr[19], cd_hdr[20]
                        break
    except Exception:
        pass

    final_ident = (identifier if identifier is not None else orig_ident).encode("utf-8") + b"\x00"
    page_size = 4096
    page_size_log2 = 12
    code_limit = sig_off
    n_code_slots = (code_limit + page_size - 1) // page_size

    extra_blobs: list[tuple[int, bytes]] = []
    special_hashes: dict[int, bytes] = {}
    n_special_slots = 0
    if entitlements:
        xml_bytes = plistlib.dumps(entitlements, fmt=plistlib.FMT_XML, sort_keys=True)
        xml_blob = struct.pack(">2I", CSMAGIC_EMBEDDED_ENTITLEMENTS, 8 + len(xml_bytes)) + xml_bytes
        der_bytes = encode_der_entitlements(entitlements)
        der_blob = struct.pack(">2I", CSMAGIC_EMBEDDED_DER_ENTITLEMENTS, 8 + len(der_bytes)) + der_bytes
        extra_blobs.append((CSSLOT_ENTITLEMENTS, xml_blob))
        extra_blobs.append((CSSLOT_DER_ENTITLEMENTS, der_blob))
        special_hashes[CSSLOT_ENTITLEMENTS] = hashlib.sha256(xml_blob).digest()
        special_hashes[CSSLOT_DER_ENTITLEMENTS] = hashlib.sha256(der_blob).digest()
        n_special_slots = CSSLOT_DER_ENTITLEMENTS

    empty_cms_blob = struct.pack(">2I", CSMAGIC_BLOBWRAPPER, 8)
    extra_blobs.append((CSSLOT_SIGNATURESLOT, empty_cms_blob))

    ident_offset = CS_CD_HEADER_SIZE
    special_start = ident_offset + len(final_ident)
    hash_offset = special_start + n_special_slots * 32
    cd_len = hash_offset + n_code_slots * 32

    blob_count = 1 + len(extra_blobs)
    sb_hdr_len = 12 + blob_count * 8
    sb_len = sb_hdr_len + cd_len + sum(len(b) for _t, b in extra_blobs)
    padded_sb_len = (sb_len + 15) & ~15

    # Patch Mach-O header (__LINKEDIT filesize/vmsize and LC_CODE_SIGNATURE datasize) BEFORE hashing page 0!
    buf = bytearray(data[:sig_off])
    new_linkedit_fs = (sig_off + padded_sb_len) - linkedit_fileoff
    new_linkedit_vs = (new_linkedit_fs + 0xFFF) & ~0xFFF
    struct.pack_into("<Q", buf, linkedit_cmd_off + 32, new_linkedit_vs)
    struct.pack_into("<Q", buf, linkedit_cmd_off + 48, new_linkedit_fs)
    struct.pack_into("<I", buf, sig_cmd_off + 12, padded_sb_len)

    # Hash every 4 KiB page of the finalized Mach-O up to code_limit
    code_hashes = bytearray()
    for slot in range(n_code_slots):
        start = slot * page_size
        end = min(start + page_size, code_limit)
        code_hashes += hashlib.sha256(buf[start:end]).digest()

    special_block = bytearray()
    for slot_idx in range(n_special_slots, 0, -1):
        special_block += special_hashes.get(slot_idx, b"\x00" * 32)

    cd_blob = bytearray()
    cd_blob += struct.pack(
        CS_CD_HEADER_FMT,
        CSMAGIC_CODEDIRECTORY,
        cd_len,
        CS_CD_VERSION_EXECSEG,
        CS_ADHOC,
        hash_offset,
        ident_offset,
        n_special_slots,
        n_code_slots,
        code_limit,
        32,
        CS_HASHTYPE_SHA256,
        0,
        page_size_log2,
        0,
        0,
        0,
        0,
        0,
        exec_seg_base,
        exec_seg_limit,
        exec_seg_flags,
    )
    cd_blob += final_ident
    cd_blob += special_block
    cd_blob += code_hashes
    assert len(cd_blob) == cd_len

    all_blobs: list[tuple[int, bytes]] = [(CSSLOT_CODEDIRECTORY, bytes(cd_blob))] + extra_blobs
    sb = bytearray(struct.pack(">3I", CSMAGIC_EMBEDDED_SIGNATURE, sb_len, len(all_blobs)))
    cur_off = sb_hdr_len
    for btype, bbytes in all_blobs:
        sb += struct.pack(">2I", btype, cur_off)
        cur_off += len(bbytes)
    for _btype, bbytes in all_blobs:
        sb += bbytes
    assert len(sb) == sb_len
    if padded_sb_len > sb_len:
        sb += b"\x00" * (padded_sb_len - sb_len)

    signed = bytes(buf) + bytes(sb)
    sigs = parse_macho_code_signatures(signed, path=path, verify_pages=True)
    if not sigs or not sigs[0].pages_verified or not sigs[0].has_cms_slot:
        raise RuntimeError(f"{path}: internal error verifying freshly written ad-hoc signature")
    return signed, sigs[0]


def cmd_sign(args: argparse.Namespace) -> int:
    ent_dict: dict[str, object] | None = None
    if args.entitlements:
        ent_dict = plistlib.loads(Path(args.entitlements).read_bytes())
        if not isinstance(ent_dict, dict):
            raise ValueError("--entitlements plist must have a top-level <dict>")
    files = discover_macho_files([Path(p) for p in args.targets])
    if not files:
        print("x86-trustcache: no Mach-O binaries found to sign", file=sys.stderr)
        return 1
    for mf in files:
        signed, info = sign_macho_adhoc(
            mf.read_bytes(),
            identifier=args.identifier if len(files) == 1 else None,
            entitlements=ent_dict,
            path=mf,
        )
        mode = mf.stat().st_mode & 0o7777
        tmp = mf.with_suffix(mf.suffix + ".sign.tmp")
        tmp.write_bytes(signed)
        os.chmod(tmp, mode)
        os.replace(tmp, mf)
        print(
            f"SIGNED {info.cdhash.hex()} ident={info.identifier!r} "
            f"flags=0x{info.flags:x} cms={int(info.has_cms_slot)} ent={int(info.has_entitlements)} {mf}"
        )
    return 0


def cmd_inspect(args: argparse.Namespace) -> int:
    for raw in args.paths:
        p = Path(raw)
        if not p.exists():
            print(f"ERROR: not found: {p}", file=sys.stderr)
            return 1
        if p.is_file() and not _is_macho_file(p):
            tc = parse_trustcache(p.read_bytes())
            u = uuid.UUID(bytes=tc.tc_uuid)
            ht_counts: dict[int, int] = {}
            cc_counts: dict[int, int] = {}
            for ht, _fl, cc in tc.entries.values():
                ht_counts[ht] = ht_counts.get(ht, 0) + 1
                cc_counts[cc] = cc_counts.get(cc, 0) + 1
            print(f"TrustCache v{tc.version}: {p}")
            print(f"  uuid:    {str(u).upper()}")
            print(f"  entries: {len(tc.entries)} ({len(p.read_bytes())} bytes)")
            print(f"  hashes:  {ht_counts}")
            print(f"  cc:      {dict(sorted(cc_counts.items()))}")
        else:
            files = discover_macho_files([p])
            for mf in files:
                sigs = parse_macho_code_signatures(mf.read_bytes(), path=mf, verify_pages=args.verify)
                for s in sigs:
                    vstr = "" if s.pages_verified is None else f" verified={'OK' if s.pages_verified else 'FAIL'}"
                    print(
                        f"{mf}: ident={s.identifier!r} hash_type={s.hash_type} "
                        f"flags=0x{s.flags:x} cms={int(s.has_cms_slot)} ent={int(s.has_entitlements)} "
                        f"cdhash={s.cdhash.hex()}{vstr}"
                    )
                    if s.pages_verified is False:
                        return 1
    return 0


def cmd_merge(args: argparse.Namespace) -> int:
    base_count, added, infos = merge_trustcache(
        Path(args.base),
        Path(args.out),
        [Path(p) for p in args.targets],
        auto_backup_base=not args.no_auto_backup,
        verify_pages=not args.no_verify,
        constraint_category=args.constraint_category,
        flags=args.flags,
    )
    total = base_count + added
    print(f"x86-trustcache: merged {len(infos)} Mach-O binary(s) (+{added} new) -> {args.out} ({total} entries)")
    for s in infos:
        print(f"  + {s.cdhash.hex()}  {s.identifier}  ({s.path})")
    return 0


def cmd_verify(args: argparse.Namespace) -> int:
    tc_path = Path(args.tc)
    tc = parse_trustcache(tc_path.read_bytes())
    files = discover_macho_files([Path(p) for p in args.targets])
    if not files:
        print("x86-trustcache: no Mach-O binaries found to verify", file=sys.stderr)
        return 1
    missing = 0
    for mf in files:
        sigs = parse_macho_code_signatures(mf.read_bytes(), path=mf, verify_pages=True)
        for s in sigs:
            if not s.pages_verified:
                print(f"FAIL (bad page hashes): {mf}", file=sys.stderr)
                missing += 1
                continue
            if s.cdhash not in tc.entries:
                print(f"MISSING in {tc_path}: {s.cdhash.hex()} ({mf})", file=sys.stderr)
                missing += 1
            else:
                ht, fl, cc = tc.entries[s.cdhash]
                print(f"OK {s.cdhash.hex()} (ht={ht} flags={fl} cc={cc}) {mf}")
    if missing:
        return 1
    print(f"x86-trustcache: verified {len(files)} Mach-O binary(s) against {tc_path} ({len(tc.entries)} entries)")
    return 0


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Mach-O ad-hoc signature & v2 Static TrustCache tool.")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_ins = sub.add_parser("inspect", help="Inspect TrustCache files or Mach-O signatures")
    p_ins.add_argument("--verify", action="store_true", help="Verify every Mach-O code page hash")
    p_ins.add_argument("paths", nargs="+")
    p_ins.set_defaults(func=cmd_inspect)

    p_sgn = sub.add_parser("sign", help="Finalize Mach-O ad-hoc signatures with Apple-compatible CMS slot & optional entitlements")
    p_sgn.add_argument("--identifier", help="Override CodeDirectory identifier (only when signing a single binary)")
    p_sgn.add_argument("--entitlements", help="Path to XML entitlements plist to embed (XML + CoreEntitlements DER)")
    p_sgn.add_argument("targets", nargs="+", help="Mach-O binaries, .bundle, or .driver directories")
    p_sgn.set_defaults(func=cmd_sign)

    p_mrg = sub.add_parser("merge", help="Merge Mach-O CDHashes into a v2 Static TrustCache")
    p_mrg.add_argument("--base", required=True, help="Pristine base TrustCache (auto-backed up from --out if missing)")
    p_mrg.add_argument("--out", required=True, help="Output merged TrustCache path")
    p_mrg.add_argument("--constraint-category", type=int, default=0, help="TrustCache constraint_category (default: 0)")
    p_mrg.add_argument("--flags", type=int, default=0, help="TrustCache entry flags (default: 0)")
    p_mrg.add_argument("--no-auto-backup", action="store_true", help="Fail if --base does not already exist")
    p_mrg.add_argument("--no-verify", action="store_true", help="Skip Mach-O page hash verification")
    p_mrg.add_argument("targets", nargs="+", help="Mach-O binaries, .bundle, or .driver directories")
    p_mrg.set_defaults(func=cmd_merge)

    p_ver = sub.add_parser("verify", help="Verify Mach-O signatures exist in a TrustCache")
    p_ver.add_argument("--tc", required=True, help="TrustCache path to check against")
    p_ver.add_argument("targets", nargs="+", help="Mach-O binaries, .bundle, or .driver directories")
    p_ver.set_defaults(func=cmd_verify)

    args = ap.parse_args(argv)
    return int(args.func(args))


if __name__ == "__main__":
    sys.exit(main())
