#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build a writable HFS+ macOS 26.x Intel rootfs and merged static trustcache
directly from Apple's InstallAssistant.pkg without sudo or macOS.

Outputs (under --out-dir, default build/macos26-intel):
  - macos26-os.tc       merged sorted v2 static trustcache (OS + SystemOS + App cryptex)
  - macos26-root.hfs    writable HFS+ root filesystem with full OS, OS/App cryptexes,
                        Data template overlay, links.txt hardlinks, and xnulinux.shell

All Apple payloads stay strictly local under build/ and are never committed.
"""

import argparse
import bisect
import concurrent.futures
import contextlib
import io
import lzma
import os
from pathlib import Path
import plistlib
import shutil
import struct
import subprocess
import sys
import tarfile
import time
import xml.etree.ElementTree as ET
import zipfile
import zlib

_SCRIPTS_DIR = os.path.dirname(os.path.abspath(__file__))
if _SCRIPTS_DIR not in sys.path:
    sys.path.insert(0, _SCRIPTS_DIR)

from x86_host_util import can_loop_mount_hfsplus, find_hfs_tool, stage_kernel_modules  # noqa: E402


# ---------------------------------------------------------------------------
# InstallAssistant.pkg (xar -> SharedSupport.dmg UDIF -> HFS+ -> update .zip)
# ---------------------------------------------------------------------------

@contextlib.contextmanager
def _open_pkg_stream(pkg_src):
    if hasattr(pkg_src, "read") and hasattr(pkg_src, "seek"):
        yield pkg_src
    else:
        with open(pkg_src, "rb") as fh:
            yield fh


def find_shared_support_in_xar(pkg_path):
    with _open_pkg_stream(pkg_path) as f:
        f.seek(0)
        hdr = f.read(28)
        magic, hdr_sz, ver, toc_comp_len, toc_uncomp_len, cksum = struct.unpack(">4sHHQQI", hdr)
        if magic != b"xar!":
            raise RuntimeError(f"{pkg_path}: not a xar archive ({magic!r})")
        f.seek(hdr_sz)
        toc_xml = zlib.decompress(f.read(toc_comp_len))
        heap_base = hdr_sz + toc_comp_len
    root = ET.fromstring(toc_xml)
    for elem in root.iter("file"):
        name = elem.findtext("name")
        if name == "SharedSupport.dmg":
            data = elem.find("data")
            enc = data.find("encoding")
            style = enc.attrib.get("style", "") if enc is not None else ""
            if style != "application/octet-stream":
                raise RuntimeError(f"SharedSupport.dmg has unexpected encoding {style!r}")
            off = int(data.findtext("offset"))
            length = int(data.findtext("length"))
            return heap_base + off, length
    raise RuntimeError(f"{pkg_path}: SharedSupport.dmg not found in xar TOC")


def load_udif_hfs_runs(pkg_path, dmg_base, dmg_len):
    with _open_pkg_stream(pkg_path) as f:
        f.seek(dmg_base + dmg_len - 512)
        koly = f.read(512)
        if koly[:4] != b"koly":
            raise RuntimeError(f"SharedSupport.dmg: missing UDIF koly trailer ({koly[:4]!r})")
        xml_off, xml_len = struct.unpack_from(">QQ", koly, 216)
        f.seek(dmg_base + xml_off)
        pl = plistlib.loads(f.read(xml_len))
    runs = []
    for entry in pl["resource-fork"]["blkx"]:
        if "Apple_HFS" in entry.get("Name", "") or entry.get("ID") == "4":
            blob = entry["Data"]
            if blob[:4] != b"mish":
                continue
            n = struct.unpack_from(">I", blob, 200)[0]
            cand = []
            unsupported = False
            for i in range(n):
                ct, _, ss, sc, co, cl = struct.unpack_from(">IIQQQQ", blob, 204 + i * 40)
                if ct in (0xFFFFFFFF, 0x7FFFFFFE):
                    continue
                if ct not in (0, 1, 2):
                    unsupported = True
                    break
                cand.append((ss * 512, sc * 512, ct, co))
            if not unsupported and cand:
                runs = cand
                break
    if not runs:
        raise RuntimeError("SharedSupport.dmg: could not find uncompressed Apple_HFS blkx partition")
    runs.sort(key=lambda r: r[0])
    return runs


class UdifPartitionSlice(io.RawIOBase):
    """Random-access read-only slice over an uncompressed/zero-filled UDIF partition."""

    def __init__(self, pkg_path, dmg_base, runs, base=0, size=None):
        if hasattr(pkg_path, "read") and hasattr(pkg_path, "seek"):
            self.fh = pkg_path
            self._owns_fh = False
        else:
            self.fh = open(pkg_path, "rb")
            self._owns_fh = True
        self.dmg_base = dmg_base
        self.runs = runs
        self.run_ends = [r[0] + r[1] for r in runs]
        self.base = base
        total = self.run_ends[-1]
        self.size = (total - base) if size is None else size
        self.pos = 0

    def close(self):
        if getattr(self, "_owns_fh", True) and self.fh and not self.fh.closed:
            self.fh.close()
        super().close()

    def readable(self):
        return True

    def seekable(self):
        return True

    def seek(self, off, whence=io.SEEK_SET):
        if whence == io.SEEK_SET:
            self.pos = off
        elif whence == io.SEEK_CUR:
            self.pos += off
        elif whence == io.SEEK_END:
            self.pos = self.size + off
        else:
            raise ValueError(f"invalid whence {whence}")
        if self.pos < 0:
            self.pos = 0
        return self.pos

    def tell(self):
        return self.pos

    def readinto(self, buf):
        n = min(len(buf), self.size - self.pos)
        if n <= 0:
            return 0
        out = bytearray()
        cur = self.base + self.pos
        rem = n
        idx = bisect.bisect_right(self.run_ends, cur)
        while rem > 0 and idx < len(self.runs):
            ro, rl, ct, co = self.runs[idx]
            if cur < ro:
                gap = min(rem, ro - cur)
                out.extend(b"\x00" * gap)
                cur += gap
                rem -= gap
                continue
            in_off = cur - ro
            take = min(rem, rl - in_off)
            if ct == 1:
                self.fh.seek(self.dmg_base + co + in_off)
                chunk = self.fh.read(take)
                if len(chunk) != take:
                    raise EOFError("short read in UDIF partition")
                out.extend(chunk)
            else:
                out.extend(b"\x00" * take)
            cur += take
            rem -= take
            idx += 1
        mv = memoryview(buf)
        mv[:len(out)] = out
        self.pos += len(out)
        return len(out)


def find_update_zip_in_hfs(part_slice):
    """Locate the single contiguous >1 GiB update .zip inside SharedSupport.dmg's HFS+ catalog."""
    part_slice.seek(1024)
    vh = part_slice.read(512)
    sig = vh[:2]
    if sig not in (b"H+", b"HX"):
        raise RuntimeError(f"SharedSupport.dmg: expected HFS+ volume header, got {sig!r}")
    block_size = struct.unpack_from(">I", vh, 40)[0]
    # Catalog file fork descriptor starts at offset 272 in HFSPlusVolumeHeader
    cat_log_sz = struct.unpack_from(">Q", vh, 272)[0]
    cat_exts = []
    for i in range(8):
        sb, bc = struct.unpack_from(">II", vh, 272 + 16 + i * 8)
        if bc:
            cat_exts.append((sb * block_size, bc * block_size))

    def read_cat(off, length):
        out = bytearray()
        pos = 0
        rem = length
        for eo, el in cat_exts:
            if off >= pos + el:
                pos += el
                continue
            in_e = max(0, off - pos)
            take = min(rem, el - in_e)
            part_slice.seek(eo + in_e)
            out.extend(part_slice.read(take))
            rem -= take
            pos += el
            if rem == 0:
                break
        return bytes(out)

    hdr_node = read_cat(0, 512)
    # BTNodeDescriptor (14B) + BTHeaderRec: nodeSize is at 14+18 = 32
    node_size = struct.unpack_from(">H", hdr_node, 32)[0]
    first_leaf = struct.unpack_from(">I", hdr_node, 24)[0]

    node_idx = first_leaf
    best = None
    visited = 0
    while node_idx != 0 and visited < 100000:
        visited += 1
        node = read_cat(node_idx * node_size, node_size)
        flink, _, kind, _, nrecs, _ = struct.unpack_from(">IIBBHH", node, 0)
        if kind == 0xFF:  # kBTLeafNode
            for r in range(nrecs):
                rec_off = struct.unpack_from(">H", node, node_size - (r + 1) * 2)[0]
                key_len = struct.unpack_from(">H", node, rec_off)[0]
                name_len = struct.unpack_from(">H", node, rec_off + 6)[0]
                name = node[rec_off + 8 : rec_off + 8 + name_len * 2].decode("utf-16-be", "replace")
                data_off = rec_off + 2 + key_len
                if data_off + 2 <= node_size:
                    rec_type = struct.unpack_from(">H", node, data_off)[0]
                    if rec_type == 2 and name.endswith(".zip"):  # kHFSPlusFileRecord
                        # dataFork at data_off + 88: logicalSize (8B), clumpSize (4B), totalBlocks (4B), extents[8]
                        log_sz = struct.unpack_from(">Q", node, data_off + 88)[0]
                        sb0, bc0 = struct.unpack_from(">II", node, data_off + 88 + 16)
                        if log_sz > (1 << 30) and bc0 * block_size >= log_sz:
                            if best is None or log_sz > best[1]:
                                best = (sb0 * block_size, log_sz, name)
        node_idx = flink
    if best is None:
        raise RuntimeError("SharedSupport.dmg: large contiguous update .zip not found in HFS+ catalog")
    return best


def get_zip_member_raw_range(pkg_path, dmg_base, runs, zip_off, zip_sz, zi):
    """Compute exact (offset_in_partition, compress_size, file_size, compress_type) for a zip entry."""
    if zi.compress_type not in (0, 8):
        raise ValueError(f"{zi.filename}: unsupported zip compress_type={zi.compress_type}")
    with UdifPartitionSlice(pkg_path, dmg_base, runs, zip_off, zip_sz) as zs:
        zs.seek(zi.header_offset)
        lh = zs.read(30)
        if lh[:4] != b"PK\x03\x04":
            raise RuntimeError(f"{zi.filename}: bad zip local header")
        fn_len, ex_len = struct.unpack_from("<HH", lh, 26)
        data_off = zip_off + zi.header_offset + 30 + fn_len + ex_len
    return data_off, zi.compress_size, zi.file_size, zi.compress_type


class RawDeflateStream(io.RawIOBase):
    """Streaming raw-DEFLATE (zip comp=8) wrapper over a raw slice."""

    def __init__(self, raw_fh):
        self.raw_fh = raw_fh
        self.decomp = zlib.decompressobj(-zlib.MAX_WBITS)
        self.buf = bytearray()
        self.off = 0
        self.eof = False

    def readable(self):
        return True

    def read(self, n=-1):
        if n < 0:
            out = bytearray(self.buf[self.off:])
            self.buf.clear(); self.off = 0
            while not self.eof:
                chunk = self.raw_fh.read(1 << 20)
                if not chunk:
                    out.extend(self.decomp.flush())
                    self.eof = True
                else:
                    out.extend(self.decomp.decompress(chunk))
            return bytes(out)
        while len(self.buf) - self.off < n and not self.eof:
            if self.off > (1 << 20):
                del self.buf[:self.off]; self.off = 0
            chunk = self.raw_fh.read(1 << 20)
            if not chunk:
                self.buf.extend(self.decomp.flush())
                self.eof = True
            else:
                self.buf.extend(self.decomp.decompress(chunk))
        avail = min(n, len(self.buf) - self.off)
        out = bytes(self.buf[self.off : self.off + avail])
        self.off += avail
        return out


# ---------------------------------------------------------------------------
# Static TrustCache extraction & merge (v2)
# ---------------------------------------------------------------------------

def unwrap_im4p_trustcache(raw):
    i = raw.find(b"\x16\x04IM4P")
    if i >= 0:
        # IM4P ::= SEQUENCE { IA5String "IM4P", IA5String type(4), IA5String desc, OCTET STRING data }
        p = i + 6
        for _ in range(2):
            if raw[p] != 0x16:
                raise RuntimeError(f"IM4P trustcache: expected IA5String at {p}")
            l = raw[p + 1]
            if l & 0x80:
                k = l & 0x7F
                l = int.from_bytes(raw[p + 2 : p + 2 + k], "big")
                p += 2 + k + l
            else:
                p += 2 + l
        if raw[p] != 0x04:
            raise RuntimeError(f"IM4P trustcache: expected OCTET STRING at {p}, got 0x{raw[p]:02x}")
        n = raw[p + 1]
        if n & 0x80:
            k = n & 0x7F
            length = int.from_bytes(raw[p + 2 : p + 2 + k], "big")
            start = p + 2 + k
        else:
            length = n
            start = p + 2
        payload = raw[start : start + length]
    else:
        payload = raw
    ver, count = struct.unpack_from("<I", payload, 0)[0], struct.unpack_from("<I", payload, 20)[0]
    if ver != 2 or len(payload) < 24 + count * 24:
        raise RuntimeError(f"unexpected trustcache: version={ver} count={count} len={len(payload)}")
    return payload[: 24 + count * 24]


def build_merged_trustcache(zf, out_tc_path):
    # Pick x86 OS + SystemOS cryptex + App cryptex static trustcaches (exclude Recovery/BaseSystem/SURamDisk)
    wanted = [
        "AssetData/boot/Firmware/141-67932-041.dmg.aea.x86.trustcache",
        "AssetData/boot/Firmware/022-22516-042.dmg.aea.x86.trustcache",
        "AssetData/boot/Firmware/141-67924-042.dmg.trustcache",
    ]
    names = set(zf.namelist())
    selected = [w for w in wanted if w in names]
    if not selected:
        # Fallback: include all top-level Firmware/*.trustcache (preferring .x86.trustcache)
        selected = sorted(
            n for n in names
            if n.startswith("AssetData/boot/Firmware/")
            and n.endswith(".trustcache")
            and "/Manifests/" not in n
            and "arm64e" not in n
            and "SURamDisk" not in n
            and "BaseSystem" not in n
        )
    entries = {}
    uuid_bytes = None
    for name in selected:
        payload = unwrap_im4p_trustcache(zf.read(name))
        if uuid_bytes is None:
            uuid_bytes = payload[4:20]
        count = struct.unpack_from("<I", payload, 20)[0]
        for idx in range(count):
            ent = payload[24 + idx * 24 : 24 + (idx + 1) * 24]
            entries[ent[:20]] = ent
        print(f"  trustcache: {os.path.basename(name)} -> {count} v2 entries")
    sorted_keys = sorted(entries.keys())
    out = bytearray(struct.pack("<I", 2) + uuid_bytes + struct.pack("<I", len(sorted_keys)))
    for k in sorted_keys:
        out.extend(entries[k])
    with open(out_tc_path, "wb") as f:
        f.write(out)
    print(f"  merged trustcache -> {out_tc_path} ({len(sorted_keys)} unique v2 entries, {len(out)} bytes)")


# ---------------------------------------------------------------------------
# Tar fragment helpers (GNU format, no trailing EOF blocks)
# ---------------------------------------------------------------------------

def norm_path(p):
    p = p.strip("/")
    while p.startswith("./"):
        p = p[2:]
    return p


def has_symlink_ancestor(path_lower, syms_lower):
    """Return True if any strict ancestor directory prefix of path_lower is in syms_lower."""
    if not syms_lower:
        return False
    idx = path_lower.find("/")
    while idx != -1:
        if path_lower[:idx] in syms_lower:
            return True
        idx = path_lower.find("/", idx + 1)
    return False


def merge_tar_directories(dir_maps, syms_lower, overlay_dirs=None):
    """Merge directory maps while excluding symlinks and paths beneath symlinks."""
    merged_dirs = {}
    merged_dirs_lower = set()
    for dmap in dir_maps:
        for k, v in dmap.items():
            p = k
            while p:
                pl = p.lower()
                if pl not in syms_lower and not has_symlink_ancestor(pl, syms_lower):
                    if pl not in merged_dirs_lower:
                        merged_dirs[p] = v if p == k else (0o755, 0, 0, 0)
                        merged_dirs_lower.add(pl)
                    elif p == k and overlay_dirs is not None and dmap is overlay_dirs and p in merged_dirs:
                        merged_dirs[p] = v
                p = os.path.dirname(p)
    return merged_dirs


def tar_write_entry(fh, name, entry_type, mode, uid, gid, data=None, linkname="", mtime=0):
    ti = tarfile.TarInfo(name)
    ti.type = entry_type
    ti.mode = mode & 0o7777
    ti.uid = uid
    ti.gid = gid
    ti.mtime = int(mtime) & 0xFFFFFFFF
    ti.uname = ""
    ti.gname = ""
    if entry_type in (tarfile.SYMTYPE, tarfile.LNKTYPE):
        ti.linkname = linkname
        ti.size = 0
        fh.write(ti.tobuf(tarfile.GNU_FORMAT))
    elif entry_type == tarfile.DIRTYPE:
        ti.size = 0
        fh.write(ti.tobuf(tarfile.GNU_FORMAT))
    else:
        size = len(data) if isinstance(data, (bytes, bytearray, memoryview)) else data[1]
        ti.size = size
        fh.write(ti.tobuf(tarfile.GNU_FORMAT))
        if isinstance(data, (bytes, bytearray, memoryview)):
            if size:
                fh.write(data)
        else:
            src_fh, length = data
            rem = length
            while rem > 0:
                chunk = src_fh.read(min(rem, 4 * 1024 * 1024))
                if not chunk:
                    raise EOFError("short read streaming file into tar")
                fh.write(chunk)
                rem -= len(chunk)
        rem_pad = (-size) & 511
        if rem_pad:
            fh.write(b"\x00" * rem_pad)


# ---------------------------------------------------------------------------
# pbzx + Apple Archive (YAA1) parallel payloadv2 unpacker
# ---------------------------------------------------------------------------

def pbzx_decompress_stream(raw_fh, raw_len):
    magic = raw_fh.read(4)
    if magic != b"pbzx":
        raise RuntimeError(f"expected pbzx magic, got {magic!r}")
    _flags = struct.unpack(">Q", raw_fh.read(8))[0]
    read_pos = 12
    while read_pos < raw_len:
        hdr = raw_fh.read(16)
        if len(hdr) < 16:
            break
        read_pos += 16
        ulen, clen = struct.unpack(">QQ", hdr)
        chunk = raw_fh.read(clen)
        if len(chunk) != clen:
            raise EOFError(f"short pbzx chunk read ({len(chunk)} < {clen})")
        read_pos += clen
        if clen == ulen:
            yield chunk
        else:
            yield lzma.decompress(chunk)


class ChunkReader:
    """Buffered byte reader over a generator of decompressed bytes chunks."""

    def __init__(self, gen):
        self.gen = gen
        self.buf = bytearray()
        self.off = 0
        self.eof = False

    def _fill(self, need):
        while len(self.buf) - self.off < need and not self.eof:
            if self.off > 1048576:
                del self.buf[:self.off]
                self.off = 0
            try:
                self.buf.extend(next(self.gen))
            except StopIteration:
                self.eof = True
                break

    def read_exact(self, n):
        self._fill(n)
        avail = len(self.buf) - self.off
        if avail < n:
            return None
        start = self.off
        self.off += n
        return bytes(self.buf[start : start + n])

    def skip(self, n):
        rem = n
        while rem > 0:
            avail = len(self.buf) - self.off
            if avail > 0:
                take = min(rem, avail)
                self.off += take
                rem -= take
            else:
                self.buf.clear()
                self.off = 0
                if self.eof:
                    raise EOFError("unexpected EOF skipping YAA1 blob")
                try:
                    chunk = next(self.gen)
                except StopIteration:
                    self.eof = True
                    raise EOFError("unexpected EOF skipping YAA1 blob")
                if len(chunk) <= rem:
                    rem -= len(chunk)
                else:
                    self.buf.extend(chunk)

    def copy_bytes(self, n):
        if n == 0:
            return b""
        self._fill(n)
        avail = len(self.buf) - self.off
        if avail < n:
            raise EOFError(f"unexpected EOF reading YAA1 blob ({avail} < {n})")
        out = bytes(self.buf[self.off : self.off + n])
        self.off += n
        return out


TEMPLATE_PREFIX = "System/Library/Templates/Data/"


def process_payload_chunk(args):
    (
        chunk_idx, pkg_path, dmg_base, runs, data_off, comp_sz, uncomp_sz, comp_type,
        out_frag, tpl_frag, sys_kc_out, skip_tar,
    ) = args
    dirs = {}       # path -> (mode, uid, gid, mtime)
    tpl_dirs = {}   # rel_path -> (mode, uid, gid, mtime)
    seen_files = set()
    seen_syms = set()
    tpl_files = set()
    n_files = 0
    n_links = 0
    n_bytes = 0

    with UdifPartitionSlice(pkg_path, dmg_base, runs, data_off, comp_sz) as slice_fh, \
         (contextlib.nullcontext(None) if skip_tar else open(out_frag, "wb")) as tfh, \
         (contextlib.nullcontext(None) if skip_tar else open(tpl_frag, "wb")) as tpl_fh:
        src_fh = slice_fh if comp_type == 0 else RawDeflateStream(slice_fh)
        rdr = ChunkReader(pbzx_decompress_stream(src_fh, uncomp_sz))
        while True:
            hdr6 = rdr.read_exact(6)
            if hdr6 is None or len(hdr6) == 0:
                break
            if bytes(hdr6[:4]) != b"YAA1":
                raise RuntimeError(f"payload.{chunk_idx:03d}: bad YAA1 magic {bytes(hdr6[:4])!r}")
            hlen = struct.unpack_from("<H", hdr6, 4)[0]
            body = bytes(rdr.read_exact(hlen - 6))
            p = 0
            end = len(body)
            typ = 0
            pat = ""
            lnk = ""
            uid = 0
            gid = 0
            mod = 0o755
            mtime = 0
            blobs = []
            while p < end:
                k = body[p : p + 4].decode("ascii")
                p += 4
                t = k[3]
                if t == "1":
                    v = body[p]; p += 1
                elif t == "2":
                    v = struct.unpack_from("<H", body, p)[0]; p += 2
                elif t in ("4", "F"):
                    v = struct.unpack_from("<I", body, p)[0]; p += 4
                elif t in ("8", "S"):
                    v = struct.unpack_from("<Q", body, p)[0]; p += 8
                elif t == "P":
                    l = struct.unpack_from("<H", body, p)[0]; p += 2
                    v = body[p : p + l].decode("utf-8", "surrogateescape"); p += l
                elif t == "A":
                    l = struct.unpack_from("<H", body, p)[0]; p += 2
                    blobs.append((k[:3], l)); v = l
                elif t == "B":
                    l = struct.unpack_from("<I", body, p)[0]; p += 4
                    blobs.append((k[:3], l)); v = l
                elif t == "C":
                    l = struct.unpack_from("<Q", body, p)[0]; p += 8
                    blobs.append((k[:3], l)); v = l
                elif t == "T":
                    v = struct.unpack_from("<Q", body, p)[0]; p += 12
                elif t == "M":
                    p += 16; v = None
                elif t == "G":
                    p += 20; v = None
                elif t == "H":
                    p += 32; v = None
                elif t == "I":
                    p += 48; v = None
                elif t == "J":
                    p += 64; v = None
                else:
                    raise RuntimeError(f"payload.{chunk_idx:03d}: unknown YAA1 field {k!r}")
                tag = k[:3]
                if tag == "TYP":
                    typ = v
                elif tag == "PAT":
                    pat = v
                elif tag == "LNK":
                    lnk = v
                elif tag == "UID":
                    uid = v
                elif tag == "GID":
                    gid = v
                elif tag == "MOD":
                    mod = v
                elif tag == "MTM":
                    mtime = v

            file_data = b""
            for btag, blen in blobs:
                if btag == "DAT" and typ == ord("F"):
                    file_data = rdr.copy_bytes(blen)
                else:
                    rdr.skip(blen)

            path = norm_path(pat)
            if not path:
                continue

            if typ == ord("D"):
                if not skip_tar:
                    dirs[path] = (mod, uid, gid, mtime)
                    if path.startswith(TEMPLATE_PREFIX):
                        rel = norm_path(path[len(TEMPLATE_PREFIX):])
                        if rel:
                            tpl_dirs[rel] = (mod, uid, gid, mtime)
            elif typ == ord("F"):
                if sys_kc_out and path == "System/Library/KernelCollections/SystemKernelExtensions.kc":
                    tmp_kc = sys_kc_out + ".tmp"
                    with open(tmp_kc, "wb") as kfh:
                        kfh.write(file_data)
                    os.replace(tmp_kc, sys_kc_out)
                if not skip_tar:
                    tar_write_entry(tfh, path, tarfile.REGTYPE, mod, uid, gid, data=file_data, mtime=mtime)
                    seen_files.add(path)
                    n_files += 1
                    n_bytes += len(file_data)
                    if path.startswith(TEMPLATE_PREFIX):
                        rel = norm_path(path[len(TEMPLATE_PREFIX):])
                        if rel:
                            tar_write_entry(tpl_fh, rel, tarfile.REGTYPE, mod, uid, gid, data=file_data, mtime=mtime)
                            tpl_files.add(rel)
            elif typ == ord("L"):
                if not skip_tar:
                    tar_write_entry(tfh, path, tarfile.SYMTYPE, mod or 0o777, uid, gid, linkname=lnk, mtime=mtime)
                    seen_files.add(path)
                    seen_syms.add(path.lower())
                    n_links += 1
                    if path.startswith(TEMPLATE_PREFIX):
                        rel = norm_path(path[len(TEMPLATE_PREFIX):])
                        if rel:
                            tar_write_entry(tpl_fh, rel, tarfile.SYMTYPE, mod or 0o777, uid, gid, linkname=lnk, mtime=mtime)
                            tpl_files.add(rel)
                            seen_syms.add(rel.lower())

    return chunk_idx, dirs, tpl_dirs, seen_files, seen_syms, tpl_files, n_files, n_links, n_bytes


# ---------------------------------------------------------------------------
# RIDIFF10 + Sealed APFS extractor (cryptex-system-x86_64 & cryptex-app)
# ---------------------------------------------------------------------------

def lzvn_decompress(src, expected_len):
    out = bytearray()
    i = 0
    n = len(src)
    dist = 0
    while i < n:
        op = src[i]
        if op == 0x06:  # EOS
            break
        elif op == 0x0E or op == 0x16 or op == 0x1E or op == 0x26 or op == 0x2E or op == 0x36 or op == 0x3E:
            i += 1  # NOP
            continue
        elif op == 0xF0:  # large literal
            l = src[i + 1] + 16
            i += 2
            out.extend(src[i : i + l]); i += l
            continue
        elif (op & 0xF0) == 0xE0:  # small literal
            l = op & 0x0F
            i += 1
            out.extend(src[i : i + l]); i += l
            continue
        elif op == 0xF0 + 0:  # handled above
            pass
        elif (op & 0xF0) == 0xF0:  # small match (prev dist)
            m = op & 0x0F
            i += 1
            for _ in range(m):
                out.append(out[-dist])
            continue
        elif op == 0x07 or op == 0x0F or op == 0x17 or op == 0x1F or op == 0x27 or op == 0x2F or op == 0x37 or op == 0x3F:
            # not used; handle general match opcodes below
            pass
        # Standard LZVN opcodes
        if (op & 0xE0) == 0xA0:  # medium distance: 101L LLMM MMM DDDDDDDD (3 bytes)
            b1, b2 = src[i + 1], src[i + 2]
            i += 3
            l = (op >> 3) & 3
            m = (((op & 7) << 2) | (b1 & 3)) + 3
            dist = ((b2 << 6) | (b1 >> 2))
        elif (op & 0x07) == 0x07:  # large distance: LLM MM111 DDDDDDDD DDDDDDDD (3 bytes)
            b1, b2 = src[i + 1], src[i + 2]
            i += 3
            l = (op >> 6) & 3
            m = ((op >> 3) & 7) + 3
            dist = b1 | (b2 << 8)
        elif (op & 0x07) == 0x06:  # prev distance: LLM MM110 (1 byte)
            i += 1
            l = (op >> 6) & 3
            m = ((op >> 3) & 7) + 3
        else:  # small distance: LLM MMDDD DDDDDDDD (2 bytes)
            b1 = src[i + 1]
            i += 2
            l = (op >> 6) & 3
            m = ((op >> 3) & 7) + 3
            dist = ((op & 7) << 8) | b1
        if l:
            out.extend(src[i : i + l]); i += l
        for _ in range(m):
            out.append(out[-dist])
    if len(out) != expected_len:
        raise RuntimeError(f"LZVN size mismatch: got {len(out)}, expected {expected_len}")
    return bytes(out)


class SplicedApfsReader:
    """Virtual view of a RIDIFF10 APFS image backed directly by the s3 file on disk."""

    def __init__(self, s3_fh, raw_prefix, out_sz, exts):
        self.fh = s3_fh
        self.out_sz = out_sz
        # Build sorted non-hole segments: (img_off, seg_len, s3_off)
        self.segs = []
        self.seg_ends = []
        cur = 0
        s3p = raw_prefix
        for eo, el in sorted(exts):
            if eo > cur:
                ln = eo - cur
                self.segs.append((cur, ln, s3p))
                self.seg_ends.append(eo)
                s3p += ln
            cur = eo + el
        if cur < out_sz:
            ln = out_sz - cur
            self.segs.append((cur, ln, s3p))
            self.seg_ends.append(out_sz)

    def read(self, off, length):
        out = bytearray()
        cur = off
        rem = length
        idx = bisect.bisect_right(self.seg_ends, cur)
        while rem > 0 and idx < len(self.segs):
            so, sl, s3o = self.segs[idx]
            if cur < so:
                hole = min(rem, so - cur)
                out.extend(b"\x00" * hole)
                cur += hole
                rem -= hole
                continue
            in_seg = cur - so
            take = min(rem, sl - in_seg)
            self.fh.seek(s3o + in_seg)
            out.extend(self.fh.read(take))
            cur += take
            rem -= take
            idx += 1
        if rem > 0:
            out.extend(b"\x00" * rem)
        return bytes(out)


def extract_ridiff_cryptex(
    label,
    zip_member_name,
    zf,
    pkg_path,
    dmg_base,
    runs,
    zip_off,
    zip_sz,
    work_dir,
    out_prefix,
    out_frag,
    mirror_root_frag=None,
    existing_lower=None,
    existing_syms_lower=None,
):
    """Extract a RIDIFF10 sealed APFS cryptex into tar fragment(s)."""
    t0 = time.time()
    if existing_lower is None:
        existing_lower = set()
    if existing_syms_lower is None:
        existing_syms_lower = set()
    zi = zf.getinfo(zip_member_name)
    s3_path = os.path.join(work_dir, f"{label}_s3.bin")

    # Read header + s1, and stream s3 to disk (supports both STORED and DEFLATED zip entries)
    if zi.compress_type == 0:
        data_off, comp_sz, data_sz, _ = get_zip_member_raw_range(pkg_path, dmg_base, runs, zip_off, zip_sz, zi)
        with UdifPartitionSlice(pkg_path, dmg_base, runs, data_off, data_sz) as fh:
            hdr = fh.read(62)
            if hdr[:8] != b"RIDIFF10":
                raise RuntimeError(f"{label}: expected RIDIFF10, got {hdr[:8]!r}")
            s1_off, s2_off, s3_off, end_off = struct.unpack_from("<4Q", hdr, 30)
            fh.seek(s1_off)
            s1 = b"".join(pbzx_decompress_stream(fh, s2_off - s1_off))
            fh.seek(s3_off)
            s3_len = 0
            with open(s3_path, "wb") as out_s3:
                for chunk in pbzx_decompress_stream(fh, end_off - s3_off):
                    out_s3.write(chunk)
                    s3_len += len(chunk)
    else:
        raw = zf.read(zip_member_name)
        if raw[:8] != b"RIDIFF10":
            raise RuntimeError(f"{label}: expected RIDIFF10, got {raw[:8]!r}")
        s1_off, s2_off, s3_off, end_off = struct.unpack_from("<4Q", raw, 30)
        s1 = b"".join(pbzx_decompress_stream(io.BytesIO(raw[s1_off:s2_off]), s2_off - s1_off))
        s3_len = 0
        with open(s3_path, "wb") as out_s3:
            for chunk in pbzx_decompress_stream(io.BytesIO(raw[s3_off:end_off]), end_off - s3_off):
                out_s3.write(chunk)
                s3_len += len(chunk)
        del raw

    out_sz = struct.unpack_from("<Q", s1, 32)[0]
    cnt1, cnt2 = struct.unpack_from("<QQ", s1, 48)
    exts = [struct.unpack_from("<QQ", s1, 64 + i * 16) for i in range(cnt1)]
    ext_total = sum(l for _, l in exts)
    raw_prefix = s3_len - (out_sz - ext_total)

    pos = 64 + cnt1 * 16
    raw_map = {}  # phys_off -> (s3_raw_off, raw_len)
    s3_raw_cur = 0
    for _ in range(cnt2):
        raw_len, comp_len, ctype, ext_idx, ext_cnt = struct.unpack_from("<5Q", s1, pos)
        pos += 41  # 5*8 + 1B dtype
        nb = (raw_len + 65535) // 65536 if raw_len > 0 else 0
        pos += nb * 12
        if ext_cnt > 0:
            raw_map[exts[ext_idx][0]] = (s3_raw_cur, raw_len)
        s3_raw_cur += raw_len
    if pos != len(s1) or s3_raw_cur != raw_prefix:
        raise RuntimeError(f"{label}: RIDIFF10 table mismatch pos={pos}/{len(s1)} raw={s3_raw_cur}/{raw_prefix}")

    dirs = {}
    mirror_dirs = {}
    n_files = 0
    n_syms = 0
    n_bytes = 0

    with open(s3_path, "rb") as s3_fh, \
         open(out_frag, "wb") as tfh:
        mfh = open(mirror_root_frag, "wb") if mirror_root_frag else None
        try:
            apfs = SplicedApfsReader(s3_fh, raw_prefix, out_sz, exts)
            blk0 = apfs.read(0, 4096)
            bs = struct.unpack_from("<I", blk0, 36)[0]
            xp_desc_blocks, _, xp_desc_base = struct.unpack_from("<IIQ", blk0, 0x68)
            best_xid, nxb = -1, None
            for i in range(xp_desc_blocks):
                b = apfs.read((xp_desc_base + i) * bs, bs)
                if b[32:36] == b"NXSB":
                    xid = struct.unpack_from("<Q", b, 16)[0]
                    if xid > best_xid:
                        best_xid, nxb = xid, b
            if nxb is None:
                raise RuntimeError(f"{label}: NXSB superblock not found")

            def parse_btree(root_paddr, omap=None, rel_base=None):
                out = []
                def walk(paddr):
                    b = apfs.read(paddr * bs, bs)
                    flags, level, nkeys = struct.unpack_from("<HHI", b, 32)
                    toc_off, toc_len, _, _ = struct.unpack_from("<HHHH", b, 40)
                    fixed = bool(flags & 4)
                    kbase = 56 + toc_off + toc_len
                    vbase = bs - (40 if (flags & 1) else 0)
                    for i in range(nkeys):
                        if fixed:
                            ko, vo = struct.unpack_from("<HH", b, 56 + toc_off + i * 4)
                            kl = vl = None
                        else:
                            ko, kl, vo, vl = struct.unpack_from("<HHHH", b, 56 + toc_off + i * 8)
                        koff = kbase + ko
                        voff = vbase - vo
                        if level > 0:
                            child_oid = struct.unpack_from("<Q", b, voff)[0]
                            if omap is not None:
                                if (flags & 0x10) and rel_base is not None:
                                    # BTNODE_HASHED (sealed APFS): child OIDs are always relative to root_tree_oid
                                    cp = omap[rel_base + child_oid]
                                else:
                                    cp = omap[child_oid]
                            else:
                                cp = child_oid
                            walk(cp)
                        else:
                            out.append((b, koff, kl, voff, vl))
                walk(root_paddr)
                return out

            def load_omap(omap_paddr):
                ob = apfs.read(omap_paddr * bs, bs)
                tree_paddr = struct.unpack_from("<Q", ob, 48)[0]
                m = {}
                for b, koff, _, voff, _ in parse_btree(tree_paddr):
                    oid, xid = struct.unpack_from("<QQ", b, koff)
                    _, _, pa = struct.unpack_from("<IIQ", b, voff)
                    if oid not in m or xid > m[oid][0]:
                        m[oid] = (xid, pa)
                return {k: v[1] for k, v in m.items()}

            nx_omap = load_omap(struct.unpack_from("<Q", nxb, 0xA0)[0])
            vol_oid = struct.unpack_from("<Q", nxb, 0xB8)[0]
            vb = apfs.read(nx_omap[vol_oid] * bs, bs)
            vol_omap = load_omap(struct.unpack_from("<Q", vb, 0x80)[0])
            root_oid = struct.unpack_from("<Q", vb, 0x88)[0]
            fext_paddr = struct.unpack_from("<Q", vb, 0x408)[0]

            # Build fext map: priv_id -> [(logical_addr, phys_block, length)]
            fext_map = {}
            if fext_paddr:
                for b, koff, _, voff, _ in parse_btree(fext_paddr):
                    pid, laddr = struct.unpack_from("<QQ", b, koff)
                    len_flags, pblk = struct.unpack_from("<QQ", b, voff)
                    elen = len_flags & 0x00FFFFFFFFFFFFFF
                    fext_map.setdefault(pid, []).append((laddr, pblk, elen))

            inodes = {}     # ino -> (priv_id, mode, uid, gid, mtime, uncomp_sz)
            children = {}   # parent_ino -> [(name, child_ino, dt)]
            xattrs = {}     # (ino, xname) -> (flags, bytes)
            file_exts = {}  # ino -> [(laddr, pblk, elen)] (unsealed fallback)

            for b, koff, kl, voff, vl in parse_btree(vol_omap[root_oid], vol_omap, root_oid):
                hdr = struct.unpack_from("<Q", b, koff)[0]
                rtype = hdr >> 60
                ino = hdr & ((1 << 60) - 1)
                if rtype == 3:  # inode
                    parent_id, priv_id = struct.unpack_from("<QQ", b, voff)
                    mtime_ns = struct.unpack_from("<Q", b, voff + 24)[0]
                    uid, gid, mode = struct.unpack_from("<IIH", b, voff + 72)
                    # Parse xfields for INO_EXT_TYPE_DSTREAM (8) -> size
                    uncomp_sz = 0
                    if vl and vl > 92:
                        xf_cnt = struct.unpack_from("<H", b, voff + 92)[0]
                        xf_meta_off = voff + 96
                        xf_data_off = xf_meta_off + xf_cnt * 4
                        for xi in range(xf_cnt):
                            xtype, xfl, xsz = struct.unpack_from("<BBH", b, xf_meta_off + xi * 4)
                            if xtype == 8:  # DSTREAM
                                uncomp_sz = struct.unpack_from("<Q", b, xf_data_off)[0]
                            xf_data_off += (xsz + 7) & ~7
                    inodes[ino] = (priv_id, mode, uid, gid, mtime_ns // 1000000000, uncomp_sz)
                elif rtype == 9:  # drec_hashed
                    nl = struct.unpack_from("<I", b, koff + 8)[0] & 0x3FF
                    nm = b[koff + 12 : koff + 12 + nl].rstrip(b"\x00").decode("utf-8", "surrogateescape")
                    cino = struct.unpack_from("<Q", b, voff)[0]
                    dt = struct.unpack_from("<H", b, voff + 16)[0] & 0xF
                    children.setdefault(ino, []).append((nm, cino, dt))
                elif rtype == 4:  # xattr
                    nl = struct.unpack_from("<H", b, koff + 8)[0]
                    xn = b[koff + 10 : koff + 10 + nl].rstrip(b"\x00").decode("utf-8", "replace")
                    fl, dl = struct.unpack_from("<HH", b, voff)
                    xattrs[(ino, xn)] = (fl, bytes(b[voff + 4 : voff + 4 + dl]))
                elif rtype == 8:  # file_extent (if unsealed)
                    laddr = struct.unpack_from("<Q", b, koff + 8)[0]
                    len_flags, pblk = struct.unpack_from("<QQ", b, voff)
                    elen = len_flags & 0x00FFFFFFFFFFFFFF
                    file_exts.setdefault(ino, []).append((laddr, pblk, elen))

            def emit_tree(parent_ino, rel_prefix):
                nonlocal n_files, n_syms, n_bytes
                for nm, cino, dt in sorted(children.get(parent_ino, []), key=lambda x: x[0]):
                    rel = f"{rel_prefix}/{nm}" if rel_prefix else nm
                    rel_l = rel.lower()
                    full = f"{out_prefix}/{rel}" if out_prefix else rel
                    mirror_blocked = (
                        rel_l in existing_syms_lower
                        or has_symlink_ancestor(rel_l, existing_syms_lower)
                    )
                    priv_id, mode, uid, gid, mtime, fsz = inodes.get(cino, (cino, 0o755, 0, 0, 0, 0))
                    if dt == 4:  # directory
                        dirs[full] = (mode or 0o755, uid, gid, mtime)
                        if mfh is not None and not mirror_blocked:
                            mirror_dirs[rel] = (mode or 0o755, uid, gid, mtime)
                        emit_tree(cino, rel)
                    elif dt == 10:  # symlink
                        sxa = xattrs.get((cino, "com.apple.fs.symlink"))
                        if sxa is None:
                            raise RuntimeError(f"{label}: symlink {rel} missing com.apple.fs.symlink")
                        target = sxa[1].rstrip(b"\x00").decode("utf-8", "surrogateescape")
                        tar_write_entry(tfh, full, tarfile.SYMTYPE, mode or 0o777, uid, gid, linkname=target, mtime=mtime)
                        existing_syms_lower.add(full.lower())
                        if mfh is not None and not mirror_blocked and rel_l not in existing_lower:
                            tar_write_entry(mfh, rel, tarfile.SYMTYPE, mode or 0o777, uid, gid, linkname=target, mtime=mtime)
                            existing_lower.add(rel_l)
                            existing_syms_lower.add(rel_l)
                        n_syms += 1
                    elif dt == 8:  # regular file
                        dcmp = xattrs.get((cino, "com.apple.decmpfs"))
                        rsrc = xattrs.get((cino, "com.apple.ResourceFork"))
                        if dcmp is not None and rsrc is not None and (rsrc[0] & 1):
                            # ResourceFork dstream -> fext_tree -> RIDIFF10 raw_map
                            r_oid = struct.unpack_from("<Q", rsrc[1], 0)[0]
                            rexts = sorted(fext_map.get(r_oid, []))
                            if not rexts:
                                raise RuntimeError(f"{label}: {rel} missing fext for ResourceFork oid={r_oid}")
                            phys_off = rexts[0][1] * bs
                            if phys_off not in raw_map:
                                raise RuntimeError(f"{label}: {rel} phys_off={phys_off} not in raw_map")
                            s3_off, raw_len = raw_map[phys_off]
                            s3_fh.seek(s3_off)
                            tar_write_entry(tfh, full, tarfile.REGTYPE, mode or 0o644, uid, gid, data=(s3_fh, raw_len), mtime=mtime)
                            n_bytes += raw_len
                        elif dcmp is not None and (dcmp[0] & 2):
                            magic, ct, usz = struct.unpack_from("<IIQ", dcmp[1], 0)
                            payload = dcmp[1][16:]
                            if ct == 9 and payload and payload[0] == 0xCC and len(payload) == usz + 1:
                                raw_data = payload[1:]
                            elif ct == 3:
                                raw_data = payload[1:] if (payload and payload[0] == 0xFF) else zlib.decompress(payload)
                            elif ct == 7:
                                raw_data = payload[1:] if (payload and payload[0] == 0x06) else lzvn_decompress(payload, usz)
                            else:
                                raise RuntimeError(f"{label}: {rel} unsupported inline decmpfs ct={ct} usz={usz} plen={len(payload)} b0={payload[:1].hex()}")
                            if len(raw_data) != usz:
                                raise RuntimeError(f"{label}: {rel} decmpfs size mismatch {len(raw_data)} != {usz}")
                            tar_write_entry(tfh, full, tarfile.REGTYPE, mode or 0o644, uid, gid, data=raw_data, mtime=mtime)
                            n_bytes += len(raw_data)
                        else:
                            # Uncompressed file stored directly in spliced APFS image
                            exts_list = sorted(fext_map.get(priv_id) or file_exts.get(cino) or [])
                            if fsz == 0 or not exts_list:
                                tar_write_entry(tfh, full, tarfile.REGTYPE, mode or 0o644, uid, gid, data=b"", mtime=mtime)
                            else:
                                buf = bytearray()
                                rem = fsz
                                for laddr, pblk, elen in exts_list:
                                    take = min(rem, elen)
                                    if pblk == 0:
                                        buf.extend(b"\x00" * take)
                                    else:
                                        buf.extend(apfs.read(pblk * bs, take))
                                    rem -= take
                                    if rem <= 0:
                                        break
                                if len(buf) < fsz:
                                    buf.extend(b"\x00" * (fsz - len(buf)))
                                tar_write_entry(tfh, full, tarfile.REGTYPE, mode or 0o644, uid, gid, data=buf, mtime=mtime)
                                n_bytes += len(buf)
                        if mfh is not None and not mirror_blocked and rel_l not in existing_lower:
                            # Hardlink from Cryptexes/OS/<rel> into /<rel> (zero duplicate disk space!)
                            tar_write_entry(mfh, rel, tarfile.LNKTYPE, mode or 0o644, uid, gid, linkname=full, mtime=mtime)
                            existing_lower.add(rel_l)
                        n_files += 1

            emit_tree(2, "")  # APFS root directory inode is always 2
        finally:
            if mfh is not None:
                mfh.close()
    os.unlink(s3_path)
    if n_files == 0:
        raise RuntimeError(f"{label}: extracted 0 files from APFS catalog")
    print(f"  cryptex {label}: {n_files} files, {n_syms} symlinks, {n_bytes / (1<<20):.1f} MiB in {time.time()-t0:.1f}s")
    return dirs, mirror_dirs


# ---------------------------------------------------------------------------
# Hosted macOS 26.7.3 overlay (xnulinux.shell, disabled.plist, sysctl.conf)
# ---------------------------------------------------------------------------

DISABLED_DAEMONS = [
    # Hardware not present in hosted x86_64 environment
    "com.apple.watchdogd",
    "com.apple.iomfb_bics_daemon",
    "com.apple.audiomxd",
    "com.apple.audio.coreaudiod",
    "com.apple.PerfPowerServices",
    "com.apple.PerfPowerServicesExtended",
    "com.apple.oahd",
    "com.apple.oahd-root-helper",
    "com.apple.bluetoothd",
    "com.apple.biometrickitd",
    "com.apple.touchbard",
    "com.apple.airportd",
    "com.apple.wifid",
    # Headless (no framebuffer / WindowServer yet on x86_64)
    "com.apple.WindowServer",
    "com.apple.loginwindow",
    "com.apple.CoreDisplay",
    "com.apple.screensharingd",
    "com.apple.backupd",
    "com.apple.metadata.mds",
    "com.apple.Spotlight",
    "com.apple.SoftwareUpdateNotificationManager",
]


def write_hosted_overlay(overlay_frag):
    dirs = {
        "dev": (0o755, 0, 0, 0),
        "Volumes": (0o755, 0, 0, 0),
        "cores": (0o1775, 0, 80, 0),
        "opt": (0o755, 0, 0, 0),
        "private": (0o755, 0, 0, 0),
        "private/etc": (0o755, 0, 0, 0),
        "private/tmp": (0o1777, 0, 0, 0),
        "private/var": (0o755, 0, 0, 0),
        "private/var/root": (0o750, 0, 0, 0),
        "private/var/tmp": (0o1777, 0, 0, 0),
        "private/var/run": (0o755, 0, 0, 0),
        "private/var/log": (0o755, 0, 0, 0),
        "private/var/db": (0o755, 0, 0, 0),
        "private/var/db/com.apple.xpc.launchd": (0o755, 0, 0, 0),
        "Library": (0o755, 0, 0, 0),
        "Library/LaunchDaemons": (0o755, 0, 0, 0),
        "System/Volumes": (0o755, 0, 0, 0),
        "System/Volumes/Preboot": (0o755, 0, 0, 0),
        "System/Volumes/Preboot/Cryptexes": (0o755, 0, 0, 0),
        "System/Volumes/Preboot/Cryptexes/OS": (0o755, 0, 0, 0),
        "System/Volumes/Preboot/Cryptexes/App": (0o755, 0, 0, 0),
    }
    shell_plist = plistlib.dumps({
        "Label": "xnulinux.shell",
        "ProgramArguments": ["/bin/bash", "-i"],
        "RunAtLoad": True,
        "StandardInPath": "/dev/console",
        "StandardOutPath": "/dev/console",
        "StandardErrorPath": "/dev/console",
        "EnvironmentVariables": {
            "HOME": "/var/root",
            "LOGNAME": "root",
            "USER": "root",
            "SHELL": "/bin/bash",
            "TERM": "dumb",
            "PATH": "/bin:/usr/bin:/sbin:/usr/sbin",
            "PS1": "xnulinux# ",
        },
    })
    disabled_plist = plistlib.dumps({label: True for label in DISABLED_DAEMONS})
    sysctl_conf = b"kern.memorystatus_highwater_enabled=0\n"

    with open(overlay_frag, "wb") as fh:
        tar_write_entry(fh, "Library/LaunchDaemons/xnulinux.shell.plist", tarfile.REGTYPE, 0o644, 0, 0, data=shell_plist)
        tar_write_entry(fh, "System/Library/LaunchDaemons/xnulinux.shell.plist", tarfile.REGTYPE, 0o644, 0, 0, data=shell_plist)
        tar_write_entry(fh, "private/var/db/com.apple.xpc.launchd/disabled.plist", tarfile.REGTYPE, 0o644, 0, 0, data=disabled_plist)
        tar_write_entry(fh, "private/etc/sysctl.conf", tarfile.REGTYPE, 0o644, 0, 0, data=sysctl_conf)
    return dirs


# ---------------------------------------------------------------------------
# Zero-sudo HFS+ formatting + 1-shot QEMU KVM extraction + fsck verification
# ---------------------------------------------------------------------------

def extract_boot_kc_from_zip(zf, out_path):
    member = "AssetData/boot/System/Library/KernelCollections/BootKernelExtensions.kc"
    if member not in zf.namelist():
        return False
    tmp = out_path + ".tmp"
    with zf.open(member) as src, open(tmp, "wb") as dst:
        shutil.copyfileobj(src, dst, 4 * 1024 * 1024)
    os.replace(tmp, out_path)
    print(f"  extracted BootKernelExtensions.kc -> {out_path} ({os.path.getsize(out_path) // (1024 * 1024)} MiB)")
    return True


def _mirror_cryptex_os_dir(mnt_dir):
    src_root = os.path.join(mnt_dir, "System/Volumes/Preboot/Cryptexes/OS")
    if not os.path.isdir(src_root):
        raise RuntimeError(f"missing {src_root} for Cryptexes/OS hardlink mirror")
    for cur, dirs, files in os.walk(src_root, followlinks=False):
        rel_dir = os.path.relpath(cur, src_root)
        dst_dir = mnt_dir if rel_dir == "." else os.path.join(mnt_dir, rel_dir)
        next_dirs = []
        for d in dirs:
            sp = os.path.join(cur, d)
            dp = os.path.join(dst_dir, d)
            if os.path.islink(dp):
                continue
            next_dirs.append(d)
            if os.path.lexists(dp):
                continue
            if os.path.islink(sp):
                os.symlink(os.readlink(sp), dp)
            else:
                os.makedirs(dp, exist_ok=True)
        dirs[:] = next_dirs
        for f in files:
            sp = os.path.join(cur, f)
            dp = os.path.join(dst_dir, f)
            if os.path.lexists(dp):
                continue
            if os.path.islink(sp):
                os.symlink(os.readlink(sp), dp)
            else:
                os.link(sp, dp)


def populate_hfs(root_dir, work_dir, stage_tar, hfs_img, disk_gb, reformat=True, extra_keep_tar=None, backend="auto"):
    mkfs = find_hfs_tool("mkfs.hfsplus", Path(root_dir))
    fsck = find_hfs_tool("fsck.hfsplus", Path(root_dir))
    if not mkfs:
        raise RuntimeError(
            "mkfs.hfsplus not found (install hfsprogs or unpack it into /usr/libexec/xnulinux or build/tools/root)"
        )

    eff_backend = backend
    if eff_backend == "auto":
        eff_backend = "mount" if can_loop_mount_hfsplus() else "qemu"

    if reformat:
        print(f"=== Creating {disk_gb} GiB HFS+ image: {hfs_img} ===")
        if os.path.exists(hfs_img):
            os.unlink(hfs_img)
        with open(hfs_img, "wb") as f:
            f.truncate(disk_gb * (1 << 30))
        # Non-journaled HFS+ so Linux hfsplus.ko can mount it read-write cleanly
        subprocess.run([mkfs, "-v", "macOS", "-b", "4096", "-U", "0", "-G", "0", "-M", "0755", hfs_img], check=True)
    elif not os.path.isfile(hfs_img):
        raise RuntimeError(f"existing HFS+ image not found: {hfs_img}")

    if eff_backend == "mount":
        print("=== Populating HFS+ root disk via direct host loop mount ===")
        t0 = time.time()
        mnt_dir = os.path.join(work_dir, "hfs-mnt")
        os.makedirs(mnt_dir, exist_ok=True)
        subprocess.run(["mount", "-t", "hfsplus", "-o", "loop,rw,force", hfs_img, mnt_dir], check=True)
        try:
            subprocess.run(
                ["tar", "-x", "--numeric-owner", "--overwrite", "-f", stage_tar, "-C", mnt_dir],
                check=True,
            )
            if extra_keep_tar:
                _mirror_cryptex_os_dir(mnt_dir)
            for p, mode in (("private/tmp", 0o1777), ("private/var/tmp", 0o1777), ("private/var/root", 0o750)):
                tp = os.path.join(mnt_dir, p)
                if os.path.isdir(tp):
                    os.chmod(tp, mode)
            subprocess.run(["sync"], check=True)
        finally:
            subprocess.run(["umount", mnt_dir], check=True)
        print(f"=== HFS+ populated in {time.time()-t0:.1f}s ===")
        if fsck:
            print(f"=== Verifying HFS+ image with {os.path.basename(fsck)} -n ===")
            r = subprocess.run([fsck, "-n", hfs_img], capture_output=True, text=True)
            print(r.stdout.strip())
            if r.returncode != 0:
                print(r.stderr.strip())
                raise RuntimeError(f"fsck.hfsplus failed with rc={r.returncode}")
        return

    kver = os.uname().release
    kimg = f"/boot/vmlinuz-{kver}"
    if not os.path.isfile(kimg):
        raise RuntimeError(f"host kernel {kimg} not readable (run as root for --backend mount, or provide readable kernel)")
    busybox = shutil.which("busybox")
    if not busybox:
        raise RuntimeError("busybox not found (install busybox or busybox-static)")

    initdir = os.path.join(work_dir, "hfs-initramfs")
    if os.path.exists(initdir):
        shutil.rmtree(initdir)
    for d in ("bin", "sbin", "dev", "proc", "sys", "mnt", "lib/modules"):
        os.makedirs(os.path.join(initdir, d), exist_ok=True)
    shutil.copy2(busybox, os.path.join(initdir, "bin/busybox"))
    for cmd in ("sh", "mount", "umount", "insmod", "tar", "find", "mkdir", "cp", "ln", "ls", "df", "sync", "poweroff", "cat", "dmesg", "echo", "chmod"):
        os.symlink("busybox", os.path.join(initdir, "bin", cmd))

    staged_mods = stage_kernel_modules(["virtio_blk", "nls_utf8", "cdrom", "hfsplus"], Path(initdir) / "lib/modules", kver=kver)
    insmod_lines = "\n".join(f"insmod /lib/modules/{m}" for m in staged_mods)

    extra_cmd = ""
    if extra_keep_tar:
        # Mirror Cryptexes/OS into / using hardlinks (files) and cp -a (symlinks) without overwriting OS files.
        extra_cmd = """echo "=== Mirroring Cryptexes/OS into /mnt (hardlinks, no overwrite) ==="
(
  cd /mnt/System/Volumes/Preboot/Cryptexes/OS || exit 1
  find . -mindepth 1 | while IFS= read -r p; do
    rel="${p#./}"
    dst="/mnt/$rel"
    if [ -L "$p" ]; then
      [ -e "$dst" ] || [ -L "$dst" ] || cp -P "$p" "$dst"
    elif [ -d "$p" ]; then
      [ -e "$dst" ] || [ -L "$dst" ] || mkdir -p "$dst"
    elif [ -f "$p" ]; then
      [ -e "$dst" ] || [ -L "$dst" ] || ln "$p" "$dst"
    fi
  done
)
"""

    init_sh = os.path.join(initdir, "init")
    with open(init_sh, "w") as f:
        f.write(f"""#!/bin/sh
export PATH=/bin:/sbin
mount -t proc none /proc
mount -t sysfs none /sys
mount -t devtmpfs none /dev 2>/dev/null || true
{insmod_lines}
echo "=== Mounting /dev/vdb (HFS+) on /mnt ==="
mount -t hfsplus -o rw,force /dev/vdb /mnt || {{ dmesg | tail -n 30; poweroff -f; }}
echo "=== Extracting /dev/vda into /mnt ==="
umask 0
tar -x --numeric-owner --overwrite -f /dev/vda -C /mnt
RC=$?
echo "=== tar rc=$RC ==="
{extra_cmd}chmod 1777 /mnt/private/tmp /mnt/private/var/tmp 2>/dev/null || true
chmod 0750 /mnt/private/var/root 2>/dev/null || true
ls -la /mnt
ls -la /mnt/System/Library/dyld /mnt/Library/LaunchDaemons /mnt/sbin/launchd
df -h /mnt
sync
umount /mnt
echo "=== HFS_POPULATE_DONE rc=$RC ==="
poweroff -f
""")
    os.chmod(init_sh, 0o755)

    initrd = os.path.abspath(os.path.join(work_dir, "hfs-initramfs.cpio.gz"))
    subprocess.run(
        f"(cd '{initdir}' && find . | cpio -o -H newc --quiet | gzip -1 > '{initrd}')",
        shell=True,
        check=True,
    )

    print("=== Running 1-shot QEMU KVM HFS+ populator ===")
    t0 = time.time()
    cmd = [
        "qemu-system-x86_64",
        "-accel", "kvm",
        "-cpu", "host",
        "-smp", "4",
        "-m", "4096",
        "-kernel", kimg,
        "-initrd", initrd,
        "-append", "console=ttyS0 quiet panic=-1",
        "-drive", f"file={stage_tar},if=virtio,format=raw,readonly=on",
        "-drive", f"file={hfs_img},if=virtio,format=raw,cache=unsafe",
    ]
    if extra_keep_tar:
        cmd += ["-drive", f"file={extra_keep_tar},if=virtio,format=raw,readonly=on"]
    cmd += ["-nographic", "-no-reboot"]
    res = subprocess.run(cmd, capture_output=True, text=True)
    for line in res.stdout.splitlines():
        if any(k in line for k in ("===", "tar:", "launchd", "dyld", "xnulinux", "/mnt", "drwx", "lrwx", "-r", "error", "Error", "panic")):
            print("  [vm]", line)
    if "HFS_POPULATE_DONE rc=0" not in res.stdout:
        print(res.stdout[-4000:])
        print(res.stderr[-2000:])
        raise RuntimeError("QEMU HFS+ populator failed")
    print(f"=== HFS+ populated in {time.time()-t0:.1f}s ===")

    if fsck:
        print(f"=== Verifying HFS+ image with {os.path.basename(fsck)} -n ===")
        r = subprocess.run([fsck, "-n", hfs_img], capture_output=True, text=True)
        print(r.stdout.strip())
        if r.returncode != 0:
            print(r.stderr.strip())
            raise RuntimeError(f"fsck.hfsplus failed with rc={r.returncode}")


def populate_hfs_via_qemu(root_dir, work_dir, stage_tar, hfs_img, disk_gb, reformat=True, extra_keep_tar=None):
    return populate_hfs(
        root_dir, work_dir, stage_tar, hfs_img, disk_gb,
        reformat=reformat, extra_keep_tar=extra_keep_tar, backend="qemu",
    )


# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------

def main():
    root_dir = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
    ap = argparse.ArgumentParser(description="Build macOS Intel HFS+ rootfs from InstallAssistant.pkg")
    ap.add_argument("--macos", choices=("26", "15"), default=os.environ.get("MACOS_VERSION", "26"),
                    help="Target macOS major version (default: 26)")
    ap.add_argument("--pkg", default=None)
    ap.add_argument("--out-dir", default=None)
    ap.add_argument("--hfs", default=None, help="Output HFS+ path (default: <out-dir>/macos<ver>-root.hfs)")
    ap.add_argument("--disk-gb", type=int, default=32)
    ap.add_argument("--jobs", type=int, default=min(os.cpu_count() or 4, 16))
    ap.add_argument("--keep-work", action="store_true")
    ap.add_argument("--skip-populate", action="store_true")
    ap.add_argument("--backend", choices=("auto", "mount", "qemu"), default="auto",
                    help="HFS+ population backend (default: auto = loop-mount as root, else QEMU)")
    ap.add_argument("--no-extract-kcs", action="store_true",
                    help="Skip extracting BootKernelExtensions.kc and SystemKernelExtensions.kc")
    ap.add_argument("--extract-kcs-only", action="store_true",
                    help="Extract BootKernelExtensions.kc, SystemKernelExtensions.kc, and base trustcache only")
    ap.add_argument("--overlay-cryptex-os", action="store_true",
                    help="Extract only cryptex-system-x86_64 and overlay onto an existing rootfs HFS image")
    args = ap.parse_args()

    os_prefix = f"macos{args.macos}"
    if args.out_dir is None:
        args.out_dir = os.path.join(root_dir, f"build/{os_prefix}-intel")
    args.out_dir = os.path.abspath(args.out_dir)
    if args.pkg is None:
        cand = os.path.join(args.out_dir, "InstallAssistant.pkg")
        args.pkg = cand if os.path.isfile(cand) else os.path.join(root_dir, "InstallAssistant.pkg")
    args.pkg = os.path.abspath(args.pkg)

    t_all = time.time()
    os.makedirs(args.out_dir, exist_ok=True)
    hfs_img = os.path.abspath(args.hfs) if args.hfs else os.path.join(args.out_dir, f"{os_prefix}-root.hfs")
    work_dir = os.path.join(args.out_dir, ".cryptex-os-work" if args.overlay_cryptex_os else ".rootfs-work")
    if os.path.exists(work_dir):
        shutil.rmtree(work_dir)
    os.makedirs(work_dir, exist_ok=True)

    print(f"=== [1/6] Locating SharedSupport.dmg and update zip inside {args.pkg} ===")
    dmg_base, dmg_len = find_shared_support_in_xar(args.pkg)
    runs = load_udif_hfs_runs(args.pkg, dmg_base, dmg_len)
    with UdifPartitionSlice(args.pkg, dmg_base, runs) as part:
        zip_off, zip_sz, zip_name = find_update_zip_in_hfs(part)
    print(f"  SharedSupport.dmg @ {dmg_base} ({dmg_len} B), {len(runs)} UDIF runs")
    print(f"  update zip: {zip_name} @ {zip_off} ({zip_sz / (1<<30):.2f} GiB)")

    if args.overlay_cryptex_os:
        cx_os_frag = os.path.join(work_dir, "cx_os.tarfrag")
        cx_os_mirror_frag = os.path.join(work_dir, "cx_os_mirror.tarfrag")
        with UdifPartitionSlice(args.pkg, dmg_base, runs, zip_off, zip_sz) as zslice:
            zf = zipfile.ZipFile(zslice)
            cx_os_dirs, cx_os_mirror_dirs = extract_ridiff_cryptex(
                "cryptex-system-x86_64",
                "AssetData/payloadv2/image_patches/cryptex-system-x86_64",
                zf, args.pkg, dmg_base, runs, zip_off, zip_sz, work_dir,
                "System/Volumes/Preboot/Cryptexes/OS",
                cx_os_frag,
                mirror_root_frag=cx_os_mirror_frag,
                existing_lower=set(),
            )
        def finish_tar(out_path, dmap, data_frag):
            dfrag = out_path + ".dirs"
            with open(dfrag, "wb") as dfh:
                all_d = {}
                for k, v in dmap.items():
                    p = k
                    while p:
                        if p not in all_d:
                            all_d[p] = v if p == k else (0o755, 0, 0, 0)
                        p = os.path.dirname(p)
                for dp in sorted(all_d.keys(), key=lambda s: (s.count("/"), s)):
                    tar_write_entry(dfh, dp, tarfile.DIRTYPE, *all_d[dp])
            with open(out_path, "wb") as out_f:
                for fp in (dfrag, data_frag):
                    if os.path.getsize(fp) > 0:
                        with open(fp, "rb") as in_f:
                            shutil.copyfileobj(in_f, out_f, 16 * 1024 * 1024)
                    os.unlink(fp)
                out_f.write(b"\x00" * 1024)
                pad = (-out_f.tell()) & 4095
                if pad:
                    out_f.write(b"\x00" * pad)
        os_tar = os.path.join(work_dir, "cx_os.tar")
        mir_tar = os.path.join(work_dir, "cx_os_mirror.tar")
        finish_tar(os_tar, cx_os_dirs, cx_os_frag)
        finish_tar(mir_tar, cx_os_mirror_dirs, cx_os_mirror_frag)
        if not args.skip_populate:
            populate_hfs(root_dir, work_dir, os_tar, hfs_img, args.disk_gb, reformat=False, extra_keep_tar=mir_tar, backend=args.backend)
        if not args.keep_work and os.path.exists(work_dir):
            shutil.rmtree(work_dir)
        print(f"=== OVERLAY DONE in {time.time()-t_all:.1f}s: {hfs_img} ===")
        return

    extract_kcs = not args.no_extract_kcs
    sys_kc_out = os.path.join(args.out_dir, "SystemKernelExtensions.kc") if extract_kcs else None
    boot_kc_out = os.path.join(args.out_dir, "BootKernelExtensions.kc")

    with UdifPartitionSlice(args.pkg, dmg_base, runs, zip_off, zip_sz) as zslice:
        zf = zipfile.ZipFile(zslice)

        print("=== [2/6] Building merged Intel v2 static trustcache ===")
        apple_tc_path = os.path.join(args.out_dir, f"{os_prefix}-os.apple.tc")
        tc_path = os.path.join(args.out_dir, f"{os_prefix}-os.tc")
        build_merged_trustcache(zf, apple_tc_path)
        shutil.copy2(apple_tc_path, tc_path)
        if extract_kcs:
            extract_boot_kc_from_zip(zf, boot_kc_out)

        print(f"=== [3/6] Parallel-unpacking payloadv2 chunks (jobs={args.jobs}) ===")
        t0 = time.time()
        payload_names = sorted(
            n for n in zf.namelist()
            if n.startswith("AssetData/payloadv2/payload.") and n.rsplit(".", 1)[1].isdigit()
        )
        tasks = []
        for idx, pname in enumerate(payload_names):
            zi = zf.getinfo(pname)
            data_off, comp_sz, uncomp_sz, comp_type = get_zip_member_raw_range(args.pkg, dmg_base, runs, zip_off, zip_sz, zi)
            out_frag = None if args.extract_kcs_only else os.path.join(work_dir, f"payload_{idx:03d}.tarfrag")
            tpl_frag = None if args.extract_kcs_only else os.path.join(work_dir, f"tpl_{idx:03d}.tarfrag")
            tasks.append((
                idx, args.pkg, dmg_base, runs, data_off, comp_sz, uncomp_sz, comp_type,
                out_frag, tpl_frag, sys_kc_out, args.extract_kcs_only,
            ))

        all_dirs = {}
        all_tpl_dirs = {}
        seen_files = set()
        seen_syms = set()
        tpl_files = set()
        tot_files = tot_links = tot_bytes = 0

        with concurrent.futures.ProcessPoolExecutor(max_workers=args.jobs) as ex:
            futs = [ex.submit(process_payload_chunk, t) for t in tasks]
            done_cnt = 0
            for fut in concurrent.futures.as_completed(futs):
                cidx, dirs, tpl_dirs, sfiles, ssyms, tfiles, nf, nl, nb = fut.result()
                all_dirs.update(dirs)
                all_tpl_dirs.update(tpl_dirs)
                seen_files.update(sfiles)
                seen_syms.update(ssyms)
                tpl_files.update(tfiles)
                tot_files += nf
                tot_links += nl
                tot_bytes += nb
                done_cnt += 1
                if done_cnt % 10 == 0 or done_cnt == len(tasks):
                    print(f"  payloadv2: {done_cnt}/{len(tasks)} chunks ({tot_files} files, {tot_links} symlinks, {tot_bytes/(1<<30):.2f} GiB) [{time.time()-t0:.1f}s]")

        if args.extract_kcs_only:
            if not os.path.isfile(boot_kc_out) or not os.path.isfile(sys_kc_out):
                raise RuntimeError("failed to extract BootKernelExtensions.kc / SystemKernelExtensions.kc from pkg")
            if not args.keep_work and os.path.exists(work_dir):
                shutil.rmtree(work_dir)
            print(f"=== KCs + trustcache extracted in {time.time()-t_all:.1f}s -> {args.out_dir} ===")
            return

        seen_lower = set()
        for p in seen_files:
            seen_lower.add(p.lower())
        for p in tpl_files:
            seen_lower.add(p.lower())

        print("=== [4/6] Extracting cryptex-system-x86_64 and cryptex-app ===")
        cx_os_frag = os.path.join(work_dir, "cx_os.tarfrag")
        cx_os_mirror_frag = os.path.join(work_dir, "cx_os_mirror.tarfrag")
        cx_app_frag = os.path.join(work_dir, "cx_app.tarfrag")

        cx_os_dirs, cx_os_mirror_dirs = extract_ridiff_cryptex(
            "cryptex-system-x86_64",
            "AssetData/payloadv2/image_patches/cryptex-system-x86_64",
            zf, args.pkg, dmg_base, runs, zip_off, zip_sz, work_dir,
            "System/Volumes/Preboot/Cryptexes/OS",
            cx_os_frag,
            mirror_root_frag=cx_os_mirror_frag,
            existing_lower=seen_lower,
            existing_syms_lower=seen_syms,
        )
        cx_app_dirs, _ = extract_ridiff_cryptex(
            "cryptex-app",
            "AssetData/payloadv2/image_patches/cryptex-app",
            zf, args.pkg, dmg_base, runs, zip_off, zip_sz, work_dir,
            "System/Volumes/Preboot/Cryptexes/App",
            cx_app_frag,
            existing_syms_lower=seen_syms,
        )

        # Parse links.txt (hardlinks for deduplicated payloadv2 files)
        links_raw = zf.read("AssetData/payloadv2/links.txt").decode("utf-8", "surrogateescape").splitlines()

    print("=== [5/6] Assembling combined GNU tar (dirs -> payloads -> templates -> cryptexes -> links -> overlay) ===")
    t0 = time.time()
    overlay_frag = os.path.join(work_dir, "overlay.tarfrag")
    overlay_dirs = write_hosted_overlay(overlay_frag)

    links_frag = os.path.join(work_dir, "links.tarfrag")
    link_dirs = {}
    n_hardlinks = 0
    n_hardlinks_skipped = 0
    cur_src = None
    with open(links_frag, "wb") as lfh:
        for line in links_raw:
            if not line:
                continue
            if line.startswith("="):
                cur_src = norm_path(line[1:])
            elif line.startswith("+") and cur_src:
                dst = norm_path(line[1:])
                dst_l = dst.lower() if dst else ""
                if (
                    not dst
                    or cur_src not in seen_files
                    or dst_l in seen_lower
                    or dst_l in seen_syms
                    or has_symlink_ancestor(dst_l, seen_syms)
                ):
                    n_hardlinks_skipped += 1
                    continue
                # Ensure parent dirs of dst exist
                parent = os.path.dirname(dst)
                while parent and parent not in all_dirs and parent not in link_dirs:
                    link_dirs[parent] = (0o755, 0, 0, 0)
                    parent = os.path.dirname(parent)
                tar_write_entry(lfh, dst, tarfile.LNKTYPE, 0o644, 0, 0, linkname=cur_src)
                seen_lower.add(dst_l)
                seen_files.add(dst)
                n_hardlinks += 1
    print(f"  links.txt: {n_hardlinks} hardlinks emitted ({n_hardlinks_skipped} skipped)")

    # Merge all directories (parent-before-child sorted) so modes/uids/gids are exact before files extract.
    # Skip any path that belongs to or lies beneath a symlink so dirs never shadow symlinks.
    merged_dirs = merge_tar_directories(
        (all_dirs, all_tpl_dirs, cx_os_dirs, cx_os_mirror_dirs, cx_app_dirs, link_dirs, overlay_dirs),
        seen_syms,
        overlay_dirs=overlay_dirs,
    )

    dirs_frag = os.path.join(work_dir, "dirs.tarfrag")
    with open(dirs_frag, "wb") as dfh:
        for dpath in sorted(merged_dirs.keys(), key=lambda s: (s.count("/"), s)):
            mod, uid, gid, mtime = merged_dirs[dpath]
            tar_write_entry(dfh, dpath, tarfile.DIRTYPE, mod, uid, gid, mtime=mtime)
    print(f"  directories: {len(merged_dirs)} entries")

    # Concatenate all fragments into stage.tar + 1024-byte tar EOF trailer
    stage_tar = os.path.join(work_dir, "stage.tar")
    frags = [dirs_frag]
    frags.extend(os.path.join(work_dir, f"payload_{i:03d}.tarfrag") for i in range(len(tasks)))
    frags.extend(os.path.join(work_dir, f"tpl_{i:03d}.tarfrag") for i in range(len(tasks)))
    frags.extend([cx_os_frag, cx_os_mirror_frag, cx_app_frag, links_frag, overlay_frag])

    with open(stage_tar, "wb") as out_f:
        for fp in frags:
            if os.path.getsize(fp) > 0:
                with open(fp, "rb") as in_f:
                    shutil.copyfileobj(in_f, out_f, 16 * 1024 * 1024)
            if not args.keep_work:
                os.unlink(fp)
        out_f.write(b"\x00" * 1024)
        # Pad to 4K boundary for clean virtio-blk attachment
        sz = out_f.tell()
        pad = (-sz) & 4095
        if pad:
            out_f.write(b"\x00" * pad)
    print(f"  stage.tar ready: {os.path.getsize(stage_tar) / (1<<30):.2f} GiB ({time.time()-t0:.1f}s)")

    if not args.skip_populate:
        print("=== [6/6] Populating HFS+ root disk ===")
        populate_hfs(root_dir, work_dir, stage_tar, hfs_img, args.disk_gb, backend=args.backend)

    if not args.keep_work and os.path.exists(work_dir):
        shutil.rmtree(work_dir)
    print(f"=== DONE in {time.time()-t_all:.1f}s: {hfs_img} & {tc_path} ===")


if __name__ == "__main__":
    main()
