#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Link an x86_64 MH_FILESET KernelCollection combining our locally built XNU
with kept Apple Intel kexts extracted from BootKernelExtensions.kc.

Usage:
    x86-kclink.py BASE_KC OUR_KERNEL OUTPUT [--keep BUNDLE_ID...] [--native SPEC.json ...] [--native-dir DIR]

Because our x86_64 XNU non-LINKEDIT segments fit below Apple's lowest kept kext
(0xffffff8001323000 < 0xffffff800195d000) and [0xffffff80001f0000, 0xffffff8000200000)
is free between __HIB and __TEXT, every kept kext remains at its exact original
virtual address (shift = 0):
  - kext-to-self and kext-to-kept-kext code & data references are invariant;
  - kext-to-kernel chained fixups (DYLD_CHAINED_PTR_X86_64_KERNEL_CACHE) are
    resolved via old_kernel LC_SYMTAB -> our_kernel LC_SYMTAB;
  - kext-to-kernel x86_64 RIP-relative instructions (call/jmp/jcc/mov/lea/...)
    are decoded via objdump and patched to target our_kernel symbols.
"""
import argparse
import base64
import bisect
import hashlib
import json
import plistlib
import re
import struct
import subprocess
import sys
import tempfile
import uuid
from pathlib import Path

MH_MAGIC_64 = 0xfeedfacf
CPU_TYPE_X86_64 = 0x01000007
CPU_SUBTYPE_X86_64_ALL = 3
MH_OBJECT = 1
MH_KEXT_BUNDLE = 11
MH_FILESET = 12
MH_DYLIB_IN_CACHE = 0x80000000
MH_KEXT_FLAGS = 0x80000085  # MH_NOUNDEFS | MH_DYLDLINK | MH_TWOLEVEL | MH_DYLIB_IN_CACHE

LC_SEGMENT_64 = 0x19
LC_SYMTAB = 0x2
LC_UNIXTHREAD = 0x5
LC_DYSYMTAB = 0xb
LC_UUID = 0x1b
LC_SEGMENT_SPLIT_INFO = 0x1e
LC_FUNCTION_STARTS = 0x26
LC_DATA_IN_CODE = 0x29
LC_DYLD_CHAINED_FIXUPS = 0x80000034
LC_FILESET_ENTRY = 0x80000035

DYLD_CHAINED_PTR_X86_64_KERNEL_CACHE = 11
DYLD_CHAINED_PTR_START_NONE = 0xffff
PAGE_SIZE = 4096

KC_BASE_VA = 0xffffff8000100000       # lowest_vmaddr (__HIB), matches PE_set_kc_header()
KC_HDR_VA = 0xffffff8001330000        # outer MH_FILESET header (__TEXT, 64 KiB, safely above kernel eHIB..stext free range)
KC_HDR_SIZE = 0x10000
PRELINK_INFO_VA = 0xffffff8001340000  # inside free gap [0xffffff8001323000, 0xffffff800195d000)
NATIVE_KEXT_VA = 0xffffff8001400000   # native x86_64 kexts placed in free gap below lowest Apple kext
LINKEDIT_VA = 0xffffff8003404000      # above all kept kexts

DEFAULT_KEEP = [
    "com.apple.kec.corecrypto",
    "com.apple.kec.pthread",
    "com.apple.security.AppleImage4",
    "com.apple.driver.AppleMobileFileIntegrity",
    "com.apple.security.sandbox",
    "com.apple.security.quarantine",
    "com.apple.AppleSystemPolicy",
    "com.apple.iokit.IOStorageFamily",
    "com.apple.iokit.IONetworkingFamily",
    "com.apple.iokit.IOHIDFamily",
    "com.apple.iokit.IOBluetoothFamily",
    "com.apple.driver.IOBluetoothHIDDriver",
    "com.apple.iokit.IOSurface",
    "com.apple.iokit.IOTimeSyncFamily",
    "com.apple.driver.watchdog",
    "com.apple.iokit.IOACPIFamily",
    "com.apple.driver.AppleSMC",
    "com.apple.Dont_Steal_Mac_OS_X",
    "com.apple.filesystems.hfs.encodings.kext",
    "com.apple.filesystems.hfs.kext",
    "com.apple.filesystems.apfs",
    "com.apple.filesystems.lifs",
    "com.apple.AppleFSCompression.AppleFSCompressionTypeZlib",
    "com.apple.AppleFSCompression.AppleFSCompressionTypeDataless",
]

RE_BRANCH = re.compile(
    r"^\s*([0-9a-f]+):\s+((?:[0-9a-f]{2} )+)\s+(?:call|jmp|j[a-z]+)\s+0x([0-9a-f]+)"
)
RE_RIP = re.compile(
    r"^\s*([0-9a-f]+):\s+((?:[0-9a-f]{2} )+)\s+.*?\(%rip\).*?#\s*0x([0-9a-f]+)"
)
RE_CONT = re.compile(r"^\s*[0-9a-f]+:\s+((?:[0-9a-f]{2} )+)\s*$")


def align(v, a):
    return (v + a - 1) & ~(a - 1)


def prelink_xml(info):
    """Serialize plist compactly (OSSerialize style) and verify round-trip."""
    def esc(text):
        text = text.replace("\r\n", "\n").replace("\r", "\n")
        return text.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")

    def xml(v):
        if isinstance(v, bool):
            return "<true/>" if v else "<false/>"
        if isinstance(v, int):
            return f"<integer>{v}</integer>"
        if isinstance(v, str):
            return f"<string>{esc(v)}</string>"
        if isinstance(v, (bytes, bytearray)):
            return f"<data>{base64.b64encode(v).decode()}</data>"
        if isinstance(v, dict):
            items = "".join(f"<key>{esc(k)}</key>{xml(v[k])}" for k in sorted(v))
            return f"<dict>{items}</dict>" if v else "<dict/>"
        if isinstance(v, (list, tuple)):
            return f'<array>{"".join(xml(x) for x in v)}</array>' if v else "<array/>"
        raise ValueError(f"unsupported plist type: {type(v).__name__}")

    indented = plistlib.dumps(info)
    head = indented[:indented.index(b"<plist")]
    out = head + f'<plist version="1.0">{xml(info)}</plist>\n'.encode()
    assert plistlib.loads(out) == plistlib.loads(indented), "prelink XML round-trip mismatch"
    return out + b"\x00"


def parse_symtab(buf, mh_foff=0):
    ncmds = struct.unpack_from("<I", buf, mh_foff + 16)[0]
    off = mh_foff + 32
    by_name, by_addr = {}, {}
    symtab_info = None
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", buf, off)
        if cmd == LC_SYMTAB:
            symoff, nsyms, stroff, strsize = struct.unpack_from("<IIII", buf, off + 8)
            symtab_info = (symoff, nsyms, stroff, strsize)
            for i in range(nsyms):
                strx, ntype, nsect, ndesc, nval = struct.unpack_from("<IBBHQ", buf, symoff + i * 16)
                if (ntype & 0xe0) != 0 or (ntype & 0x0e) != 0x0e:
                    continue
                end = buf.index(b"\x00", stroff + strx)
                name = buf[stroff + strx:end].decode("utf-8", "replace")
                by_name[name] = nval
                if nval not in by_addr or (ntype & 1):
                    by_addr[nval] = name
        off += cmdsize
    return by_name, by_addr, symtab_info


def parse_segments(buf, mh_foff=0):
    ncmds = struct.unpack_from("<I", buf, mh_foff + 16)[0]
    off = mh_foff + 32
    segs = []
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", buf, off)
        if cmd == LC_SEGMENT_64:
            sn, vm, vs, fo, fs, mp, ip, ns, sf = struct.unpack_from("<16sQQQQIIII", buf, off + 8)
            sects = []
            for s in range(ns):
                so = off + 72 + s * 80
                secn, segn, addr, sz, sfo, al, rel, nrel, fl, r1, r2, r3 = struct.unpack_from(
                    "<16s16sQQIIIIIIII", buf, so
                )
                sects.append({
                    "sectname": secn.rstrip(b"\x00").decode(),
                    "segname": segn.rstrip(b"\x00").decode(),
                    "addr": addr, "size": sz, "offset": sfo, "align": al,
                    "reloff": rel, "nreloc": nrel, "flags": fl, "r1": r1, "r2": r2, "r3": r3,
                })
            segs.append({
                "cmd_off": off,
                "name": sn.rstrip(b"\x00").decode(),
                "vmaddr": vm, "vmsize": vs, "fileoff": fo, "filesize": fs,
                "maxprot": mp, "initprot": ip, "nsects": ns, "flags": sf,
                "sects": sects,
            })
        off += cmdsize
    return segs


def decode_base_fixups(kc, kc_segs, fixup_off):
    """Return dict mapping fileoff -> (raw_u64, target_va, next_delta) for all fixups in base KC."""
    starts_off = struct.unpack_from("<I", kc, fixup_off + 4)[0]
    sc_off = fixup_off + starts_off
    seg_cnt = struct.unpack_from("<I", kc, sc_off)[0]
    seg_offs = struct.unpack_from(f"<{seg_cnt}I", kc, sc_off + 4)
    out = {}
    for si, so in enumerate(seg_offs):
        if so == 0:
            continue
        _, page_sz, ptr_fmt, _, _, page_cnt = struct.unpack_from("<IHHQIH", kc, sc_off + so)
        assert page_sz == PAGE_SIZE and ptr_fmt == DYLD_CHAINED_PTR_X86_64_KERNEL_CACHE
        starts = struct.unpack_from(f"<{page_cnt}H", kc, sc_off + so + 22)
        seg_fo = kc_segs[si]["fileoff"]
        for pi, st in enumerate(starts):
            if st == DYLD_CHAINED_PTR_START_NONE:
                continue
            assert (st & 0x8000) == 0, f"multi-start page unsupported (0x{st:x})"
            cur = seg_fo + pi * PAGE_SIZE + st
            while True:
                val = struct.unpack_from("<Q", kc, cur)[0]
                assert (val >> 63) == 0, f"unexpected auth fixup at 0x{cur:x}"
                tgt = KC_BASE_VA + (val & 0x3fffffff)
                nxt = (val >> 51) & 0xfff
                out[cur] = (val, tgt, nxt)
                if nxt == 0:
                    break
                cur += nxt
    return out


def decode_sys_fixups(buf, fixup_off, base_fo=0):
    """Decode DYLD_CHAINED_PTR_X86_64_KERNEL_CACHE fixups with cacheLevel from a SystemKC or kext."""
    starts_off = struct.unpack_from("<I", buf, fixup_off + 4)[0]
    sc_off = fixup_off + starts_off
    seg_cnt = struct.unpack_from("<I", buf, sc_off)[0]
    seg_offs = struct.unpack_from(f"<{seg_cnt}I", buf, sc_off + 4)
    out = {}
    for so in seg_offs:
        if so == 0:
            continue
        _, page_sz, ptr_fmt, seg_off, _, page_cnt = struct.unpack_from("<IHHQIH", buf, sc_off + so)
        assert page_sz == PAGE_SIZE and ptr_fmt == DYLD_CHAINED_PTR_X86_64_KERNEL_CACHE
        starts = struct.unpack_from(f"<{page_cnt}H", buf, sc_off + so + 22)
        for pi, st in enumerate(starts):
            if st == DYLD_CHAINED_PTR_START_NONE:
                continue
            assert (st & 0x8000) == 0, f"multi-start page unsupported (0x{st:x})"
            cur = base_fo + seg_off + pi * PAGE_SIZE + st
            while True:
                val = struct.unpack_from("<Q", buf, cur)[0]
                assert (val >> 63) == 0, f"unexpected auth fixup at 0x{cur:x}"
                lvl = (val >> 30) & 3
                tgt = val & 0x3fffffff
                nxt = (val >> 51) & 0xfff
                out[cur] = (val, lvl, tgt, nxt)
                if nxt == 0:
                    break
                cur += nxt
    return out


def patch_x86_code_refs(seg_buf, seg_vm, seg_sects, in_old_k, old_k_addrs, our_k_names,
                        fn_addrs=(), stub_resolve=None, va_delta=0):
    """Rewrite RIP-relative x86_64 code refs (to old_kernel or SysKC branch stubs)."""
    def disasm(blob, base_va):
        with tempfile.NamedTemporaryFile() as tf:
            tf.write(blob)
            tf.flush()
            return subprocess.check_output(
                ["objdump", "-D", "-b", "binary", "-m", "i386:x86-64",
                 f"--adjust-vma=0x{base_va:x}", tf.name],
                text=True,
            ).splitlines()

    patched = 0
    for sec in seg_sects:
        if not (sec["flags"] & 0x80000000) or sec["size"] == 0:
            continue
        sec_addr = sec["addr"]
        sec_end = sec_addr + sec["size"]
        sec_off = sec_addr - seg_vm
        sec_bytes = bytes(seg_buf[sec_off:sec_off + sec["size"]])
        fn_starts = sorted({va for va in fn_addrs if sec_addr <= va < sec_end})
        if not fn_starts or fn_starts[0] != sec_addr:
            fn_starts.insert(0, sec_addr)

        # Pass 1: detect LLVM PIC switch jump tables embedded at function tails
        # (referenced by `lea tgt(%rip)` with signed int32 entries pointing back
        # into [fn_start, tgt)). Walk exact 4-byte entries so static functions
        # placed after a jump table (absent from LC_SYMTAB) are never masked.
        lines = disasm(sec_bytes, sec_addr)
        jt_ranges = []
        for line in lines:
            if "lea" not in line:
                continue
            m = RE_RIP.match(line)
            if not m:
                continue
            pc = int(m.group(1), 16)
            tgt = int(m.group(3), 16)
            if not (sec_addr <= pc < tgt < sec_end) or (tgt & 3) != 0:
                continue
            fidx = bisect.bisect_right(fn_starts, pc) - 1
            fn_start = fn_starts[fidx]
            fn_end = fn_starts[fidx + 1] if fidx + 1 < len(fn_starts) else sec_end
            if tgt >= fn_end or tgt + 4 > fn_end:
                continue
            jt_e = tgt
            while jt_e + 4 <= fn_end:
                d = struct.unpack_from("<i", sec_bytes, jt_e - sec_addr)[0]
                if fn_start <= tgt + d < tgt:
                    jt_e += 4
                else:
                    break
            if jt_e > tgt:
                jt_ranges.append((tgt, jt_e))

        if jt_ranges:
            masked = bytearray(sec_bytes)
            for jt_s, jt_e in jt_ranges:
                masked[jt_s - sec_addr:jt_e - sec_addr] = b"\x90" * (jt_e - jt_s)
            lines = disasm(bytes(masked), sec_addr)

        i = 0
        while i < len(lines):
            line = lines[i]
            m = RE_BRANCH.match(line) or RE_RIP.match(line)
            if not m:
                i += 1
                continue
            pc = int(m.group(1), 16)
            hex_bytes = m.group(2).strip().split()
            tgt = int(m.group(3), 16)
            # Collect any continuation byte lines (objdump wraps >7-byte instructions onto the next line)
            j = i + 1
            while j < len(lines):
                mc = RE_CONT.match(lines[j])
                if not mc:
                    break
                hex_bytes.extend(mc.group(1).strip().split())
                j += 1
            i = j
            if stub_resolve is not None:
                new_tgt = stub_resolve(tgt, pc)
                if new_tgt is None:
                    continue
                sym = f"stub(0x{tgt:x})"
            else:
                if not in_old_k(tgt):
                    continue
                if tgt not in old_k_addrs:
                    sys.exit(f"x86-kclink: no exact symbol in base kernel for code ref 0x{tgt:x} at 0x{pc:x}")
                sym = old_k_addrs[tgt]
                if sym not in our_k_names:
                    sys.exit(f"x86-kclink: symbol {sym} (from code ref at 0x{pc:x}) missing in our kernel")
                new_tgt = our_k_names[sym]
            ilen = len(hex_bytes)
            ibytes = bytes(int(b, 16) for b in hex_bytes)
            next_ip = pc + ilen
            old_disp = (tgt - next_ip) & 0xffffffff
            old_disp_le = struct.pack("<I", old_disp)
            # Find disp32 inside instruction bytes:
            # For call/jmp/jcc it is always the last 4 bytes; for RIP-relative memory
            # operands with an immediate it sits 1, 2, or 4 bytes before the end.
            is_branch = RE_BRANCH.match(line) is not None
            if is_branch:
                assert ibytes[-4:] == old_disp_le, f"branch disp mismatch at 0x{pc:x}: {ibytes.hex()}"
                dpos = ilen - 4
            else:
                # Search from rightmost valid position (offset ilen-4, then ilen-5, ilen-6, ilen-8)
                cands = [p for p in (ilen - 4, ilen - 5, ilen - 6, ilen - 8)
                         if p >= 2 and ibytes[p:p + 4] == old_disp_le]
                assert len(cands) == 1, (
                    f"ambiguous/missing RIP disp32 at 0x{pc:x}: {line} bytes={ibytes.hex()} "
                    f"want={old_disp_le.hex()} cands={cands}"
                )
                dpos = cands[0]
            new_disp = new_tgt - (next_ip + va_delta)
            assert -(1 << 31) <= new_disp < (1 << 31), f"disp32 overflow for {sym}: {new_disp}"
            patch_off = (pc - seg_vm) + dpos
            assert bytes(seg_buf[patch_off:patch_off + 4]) == old_disp_le
            seg_buf[patch_off:patch_off + 4] = struct.pack("<i", new_disp)
            patched += 1
    return patched


def encode_chained_fixups(outer_segs, seg_fixup_offsets):
    """Build LC_DYLD_CHAINED_FIXUPS blob (DYLD_CHAINED_PTR_X86_64_KERNEL_CACHE)."""
    seg_cnt = len(outer_segs)
    starts_hdr_size = align(4 + 4 * seg_cnt, 4)
    seg_info_blobs = []
    seg_info_offsets = [0] * seg_cnt
    cur_off = starts_hdr_size
    for idx, seg in enumerate(outer_segs):
        foffs = seg_fixup_offsets.get(idx)
        if not foffs:
            continue
        page_cnt = align(seg["vmsize"], PAGE_SIZE) // PAGE_SIZE
        # Group offsets (relative to segment start) by page
        by_page = {}
        for rel in sorted(foffs):
            by_page.setdefault(rel // PAGE_SIZE, []).append(rel % PAGE_SIZE)
        starts = [DYLD_CHAINED_PTR_START_NONE] * page_cnt
        for p, plist in by_page.items():
            starts[p] = plist[0]
            # Verify chain deltas fit 12-bit next (max 4095 bytes; page is 4096)
            for a, b in zip(plist, plist[1:]):
                assert 0 < (b - a) < 4096, f"invalid chain delta {b - a} in seg {seg['name']}"
        seg_vmoff = (seg["vmaddr"] - KC_HDR_VA) & 0xffffffffffffffff
        blob = bytearray(struct.pack(
            "<IHHQIH",
            22 + 2 * page_cnt,
            PAGE_SIZE,
            DYLD_CHAINED_PTR_X86_64_KERNEL_CACHE,
            seg_vmoff,
            0,
            page_cnt,
        ))
        for st in starts:
            blob.extend(struct.pack("<H", st))
        while len(blob) % 4:
            blob.append(0)
        struct.pack_into("<I", blob, 0, len(blob))
        seg_info_offsets[idx] = cur_off
        seg_info_blobs.append(bytes(blob))
        cur_off += len(blob)

    starts_in_image = bytearray(struct.pack("<I", seg_cnt))
    for o in seg_info_offsets:
        starts_in_image.extend(struct.pack("<I", o))
    for b in seg_info_blobs:
        starts_in_image.extend(b)

    starts_offset = 28
    imports_offset = starts_offset + len(starts_in_image)
    syms_offset = imports_offset
    hdr = struct.pack("<7I", 0, starts_offset, imports_offset, syms_offset, 0, 1, 0)
    return hdr + bytes(starts_in_image) + b"\x00"


def rewrite_sub_macho_header(seg_buf, seg_vm, new_fileoffs_by_name, unified_le_vm, unified_le_sz,
                             unified_le_fo, new_symoff, new_stroff, new_strsize=None, k_le_delta=None,
                             set_in_cache=False, va_delta=0, strip_chained_fixups=False,
                             clear_dysymtab_indirect=False):
    """Patch a kernel or kext Mach-O header inside its __TEXT segment buffer."""
    if set_in_cache:
        flags = struct.unpack_from("<I", seg_buf, 24)[0]
        struct.pack_into("<I", seg_buf, 24, flags | MH_DYLIB_IN_CACHE)
    ncmds, sizeofcmds = struct.unpack_from("<II", seg_buf, 16)
    cmds_end = 32 + sizeofcmds
    off = 32
    drop_ranges = []
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", seg_buf, off)
        if cmd == LC_SEGMENT_64:
            sn = bytes(seg_buf[off + 8:off + 24]).rstrip(b"\x00").decode()
            if sn == "__LINKEDIT":
                struct.pack_into("<QQQQ", seg_buf, off + 24,
                                 unified_le_vm, unified_le_sz, unified_le_fo, unified_le_sz)
            elif sn in new_fileoffs_by_name:
                old_vm = struct.unpack_from("<Q", seg_buf, off + 24)[0]
                old_fo = struct.unpack_from("<Q", seg_buf, off + 40)[0]
                new_fo = new_fileoffs_by_name[sn]
                delta = new_fo - old_fo
                if va_delta:
                    struct.pack_into("<Q", seg_buf, off + 24, (old_vm + va_delta) & 0xffffffffffffffff)
                struct.pack_into("<Q", seg_buf, off + 40, new_fo)
                nsects = struct.unpack_from("<I", seg_buf, off + 64)[0]
                for s in range(nsects):
                    so = off + 72 + s * 80
                    if va_delta:
                        saddr = struct.unpack_from("<Q", seg_buf, so + 32)[0]
                        struct.pack_into("<Q", seg_buf, so + 32, (saddr + va_delta) & 0xffffffffffffffff)
                    sfo = struct.unpack_from("<I", seg_buf, so + 48)[0]
                    if sfo != 0:
                        struct.pack_into("<I", seg_buf, so + 48, (sfo + delta) & 0xffffffff)
        elif cmd == LC_SYMTAB:
            struct.pack_into("<I", seg_buf, off + 8, new_symoff)
            struct.pack_into("<I", seg_buf, off + 16, new_stroff)
            if new_strsize is not None:
                struct.pack_into("<I", seg_buf, off + 20, new_strsize)
        elif cmd == LC_DYSYMTAB:
            if k_le_delta is not None:
                # Shift non-zero offset fields in LC_DYSYMTAB (tocoff, modtaboff, extrefsymoff, indirectsymoff, extreloff, locreloff)
                for field_off in (32, 40, 48, 56, 64, 72):
                    v = struct.unpack_from("<I", seg_buf, off + field_off)[0]
                    if v != 0:
                        struct.pack_into("<I", seg_buf, off + field_off, v + k_le_delta)
            elif clear_dysymtab_indirect:
                struct.pack_into("<II", seg_buf, off + 56, 0, 0)
        elif cmd in (LC_SEGMENT_SPLIT_INFO, LC_FUNCTION_STARTS, LC_DATA_IN_CODE) and k_le_delta is not None:
            v = struct.unpack_from("<I", seg_buf, off + 8)[0]
            if v != 0:
                struct.pack_into("<I", seg_buf, off + 8, v + k_le_delta)
        elif cmd == LC_DYLD_CHAINED_FIXUPS and strip_chained_fixups:
            drop_ranges.append((off, off + cmdsize))
        off += cmdsize
    if drop_ranges:
        new_cmds = bytearray()
        cur = 32
        for ds, de in drop_ranges:
            new_cmds.extend(seg_buf[cur:ds])
            cur = de
        new_cmds.extend(seg_buf[cur:cmds_end])
        seg_buf[32:32 + len(new_cmds)] = new_cmds
        seg_buf[32 + len(new_cmds):cmds_end] = b"\x00" * (cmds_end - (32 + len(new_cmds)))
        struct.pack_into("<II", seg_buf, 16, ncmds - len(drop_ranges), len(new_cmds))


NATIVE_PLACEMENT = {
    ("__TEXT", "__text"): ("__TEXT", "__text"),
    ("__TEXT", "__cstring"): ("__TEXT", "__cstring"),
    ("__TEXT", "__const"): ("__TEXT", "__const"),
    ("__TEXT", "__literal4"): ("__TEXT", "__literal4"),
    ("__TEXT", "__literal8"): ("__TEXT", "__literal8"),
    ("__TEXT", "__literal16"): ("__TEXT", "__literal16"),
    ("__TEXT", "__os_log"): ("__TEXT", "__os_log"),
    ("__TEXT", "__ustring"): ("__TEXT", "__ustring"),
    ("__DATA", "__data"): ("__DATA", "__data"),
    ("__DATA", "__const"): ("__DATA", "__const"),
    ("__DATA_CONST", "__const"): ("__DATA", "__const"),
    ("__DATA", "__mod_init_func"): ("__DATA", "__mod_init_func"),
    ("__DATA", "__mod_term_func"): ("__DATA", "__mod_term_func"),
    ("__DATA", "__common"): ("__DATA", "__common"),
    ("__DATA", "__bss"): ("__DATA", "__bss"),
    ("__DATA", "__kalloc_type"): ("__DATA_CONST", "__kalloc_type"),
    ("__DATA_CONST", "__kalloc_type"): ("__DATA_CONST", "__kalloc_type"),
    ("__DATA", "__kalloc_var"): ("__DATA_CONST", "__kalloc_var"),
    ("__DATA_CONST", "__kalloc_var"): ("__DATA_CONST", "__kalloc_var"),
    ("__DATA_CONST", "__assert"): ("__DATA_CONST", "__assert"),
}
NATIVE_DROPPED = {
    ("__LD", "__compact_unwind"),
    ("__TEXT", "__eh_frame"),
    ("__LLVM", "__bitcode"),
    ("__LLVM", "__cmdline"),
}
NATIVE_SEGS = ["__TEXT", "__DATA", "__DATA_CONST"]
NATIVE_PROT = {"__TEXT": 5, "__DATA": 3, "__DATA_CONST": 3}
NATIVE_SECT_FLAGS = {
    "__text": 0x80000400,
    "__cstring": 0x2,
    "__literal4": 0x3,
    "__literal8": 0x4,
    "__literal16": 0xe,
    "__mod_init_func": 0x9,
    "__mod_term_func": 0xa,
    "__got": 0x0,
    "__bss": 0x1,
    "__common": 0x1,
    "__kalloc_type": 0x08000000,
    "__kalloc_var": 0x08000000,
}
NATIVE_ZEROFILL = {"__bss", "__common"}
NATIVE_HDR_RESERVE = 0x1000
KMOD_INFO_SIZE = 196
KMOD_START_OFF = 180
KMOD_STOP_OFF = 188

# x86_64 Mach-O relocation types (<mach-o/x86_64/reloc.h>)
X86_64_RELOC_UNSIGNED = 0
X86_64_RELOC_SIGNED = 1
X86_64_RELOC_BRANCH = 2
X86_64_RELOC_GOT_LOAD = 3
X86_64_RELOC_GOT = 4
X86_64_RELOC_SUBTRACTOR = 5
X86_64_RELOC_SIGNED_1 = 6
X86_64_RELOC_SIGNED_2 = 7
X86_64_RELOC_SIGNED_4 = 8


def signed64(v):
    return v - (1 << 64) if v >= (1 << 63) else v


class _OutSec:
    def __init__(self, seg, name):
        self.seg = seg
        self.name = name
        self.size = 0
        self.align = 0
        self.segoff = 0
        self.addr = 0
        self.data = None


class _ObjX86:
    def __init__(self, path):
        self.path = str(path)
        self.buf = Path(path).read_bytes()
        magic, ct, _, ft, ncmds, _, _, _ = struct.unpack_from("<8I", self.buf, 0)
        if magic != MH_MAGIC_64 or ct != CPU_TYPE_X86_64 or ft != MH_OBJECT:
            sys.exit(f"x86-kclink: {path}: not an x86_64 MH_OBJECT")
        self.sects = []
        self.syms = []
        self.where = {}
        off = 32
        for _ in range(ncmds):
            cmd, cs = struct.unpack_from("<II", self.buf, off)
            if cmd == LC_SEGMENT_64:
                ns = struct.unpack_from("<I", self.buf, off + 64)[0]
                for s in range(ns):
                    so = off + 72 + s * 80
                    secn, segn, addr, ssz, sfo, al, rel, nrel, fl, _, _, _ = struct.unpack_from(
                        "<16s16sQQIIIIIIII", self.buf, so
                    )
                    self.sects.append({
                        "sectname": secn.rstrip(b"\x00").decode(),
                        "segname": segn.rstrip(b"\x00").decode(),
                        "addr": addr, "size": ssz, "offset": sfo, "align": al,
                        "reloff": rel, "nreloc": nrel, "flags": fl,
                    })
            elif cmd == LC_SYMTAB:
                symoff, nsyms, stroff, _ = struct.unpack_from("<4I", self.buf, off + 8)
                for i in range(nsyms):
                    strx, nt, ns, nd, nv = struct.unpack_from("<IBBHQ", self.buf, symoff + i * 16)
                    end = self.buf.index(b"\x00", stroff + strx)
                    name = self.buf[stroff + strx:end].decode("utf-8", "replace")
                    self.syms.append((name, nt, ns, nd, nv))
            off += cs


class NativeKextX86:
    """Minimal x86_64 MH_OBJECT -> MH_FILESET kext linker for xnulinux native drivers."""

    def __init__(self, spec, obj_paths):
        self.spec = spec
        self.id = spec["bundle"]
        self.objs = [_ObjX86(p) for p in obj_paths]
        self.out = {}       # (seg, sect) -> _OutSec
        self.globals = {}   # name -> (_OutSec, off)
        self.got = {}       # name -> got_idx
        self.segs = {}      # seg -> dict
        self.symbols = {}   # name -> (va, nsect_1based)

    def section(self, seg, name):
        key = (seg, name)
        if key not in self.out:
            self.out[key] = _OutSec(seg, name)
        return self.out[key]

    def place_of(self, o, sect_1based, value):
        s = o.sects[sect_1based - 1]
        if sect_1based - 1 not in o.where:
            sys.exit(f"x86-kclink: {o.path}: symbol in dropped section {s['segname']},{s['sectname']}")
        out, off = o.where[sect_1based - 1]
        return out, off + value - s["addr"]

    def layout_and_place(self, va_cursor):
        # kmod_info sits first at offset 0 of __DATA,__data (pointed to by _PrelinkKmodInfo)
        kmod = self.section("__DATA", "__data")
        kmod.size, kmod.align = KMOD_INFO_SIZE, 3

        for o in self.objs:
            for si, s in enumerate(o.sects):
                key = (s["segname"], s["sectname"])
                if key in NATIVE_DROPPED or s["sectname"].startswith("__debug") or s["segname"] == "__DWARF":
                    continue
                if key not in NATIVE_PLACEMENT:
                    sys.exit(f"x86-kclink: {o.path}: unsupported section {key[0]},{key[1]}")
                out = self.section(*NATIVE_PLACEMENT[key])
                off = align(out.size, 1 << s["align"])
                out.size = off + s["size"]
                out.align = max(out.align, s["align"])
                o.where[si] = (out, off)

        # Tentative common symbols (N_UNDF | N_EXT with n_value != 0)
        defined = {
            n for o in self.objs for n, nt, ns, nd, nv in o.syms
            if (nt & 0xe0) == 0 and (nt & 0x11) and (nt & 0x0e) == 0x0e
        }
        common = {}
        for o in self.objs:
            for n, nt, ns, nd, nv in o.syms:
                if (nt & 0xe0) == 0 and (nt & 0x0e) == 0 and (nt & 0x01) and nv and n not in defined:
                    sz, al = common.get(n, (0, 0))
                    common[n] = (max(sz, nv), max(al, (nd >> 8) & 0xf))
        if common:
            out = self.section("__DATA", "__common")
            for n, (sz, al) in common.items():
                off = align(out.size, 1 << al)
                out.size = off + sz
                out.align = max(out.align, al)
                self.globals[n] = (out, off)

        # Defined external/private-extern symbols
        weak = set()
        for o in self.objs:
            for n, nt, ns, nd, nv in o.syms:
                if (nt & 0xe0) != 0 or not (nt & 0x11) or (nt & 0x0e) != 0x0e:
                    continue
                where = self.place_of(o, ns, nv)
                if n in self.globals and self.globals[n] != where:
                    if nd & 0x80:
                        continue
                    if n not in weak:
                        sys.exit(f"x86-kclink: {self.id}: duplicate symbol {n}")
                    weak.discard(n)
                elif not (nd & 0x80):
                    weak.discard(n)
                elif n not in self.globals:
                    weak.add(n)
                self.globals[n] = where

        # Collect GOT entries for X86_64_RELOC_GOT_LOAD / X86_64_RELOC_GOT
        for o in self.objs:
            for s in o.sects:
                for i in range(s["nreloc"]):
                    _, info = struct.unpack_from("<iI", o.buf, s["reloff"] + i * 8)
                    r_type = (info >> 28) & 0xf
                    r_ext = (info >> 27) & 1
                    r_sym = info & 0xffffff
                    if r_type in (X86_64_RELOC_GOT_LOAD, X86_64_RELOC_GOT):
                        assert r_ext == 1, f"{o.path}: non-external GOT reloc"
                        name = o.syms[r_sym][0]
                        self.got.setdefault(name, len(self.got))
        if self.got:
            g = self.section("__DATA", "__got")
            g.size, g.align = 8 * len(self.got), 3

        # Lay out segments & assign 4 KiB-aligned VAs
        va_cursor = align(va_cursor, PAGE_SIZE)
        for seg in NATIVE_SEGS:
            sects = [s for s in self.out.values() if s.seg == seg]
            if not sects and seg != "__TEXT":
                continue
            # Keep __data (kmod_info) first in __DATA, and zerofill sections last
            if seg == "__DATA":
                sects.sort(key=lambda s: (1 if s.name in NATIVE_ZEROFILL else 0, 0 if s.name == "__data" else 1))
            size = NATIVE_HDR_RESERVE if seg == "__TEXT" else 0
            for s in sects:
                s.segoff = align(size, 1 << s.align)
                size = s.segoff + s.size
            vmsize = align(size, PAGE_SIZE)
            vmaddr = va_cursor
            va_cursor += vmsize
            for s in sects:
                s.addr = vmaddr + s.segoff
            self.segs[seg] = {
                "name": seg,
                "vmaddr": vmaddr,
                "vmsize": vmsize,
                "maxprot": NATIVE_PROT[seg],
                "initprot": NATIVE_PROT[seg],
                "sects": sects,
            }
        return va_cursor

    def got_addr(self, name):
        return self.out[("__DATA", "__got")].addr + 8 * self.got[name]

    def link(self, resolve, inherit_vtable=None, inherit_vtables=None, pure_virtual_va=None):
        unresolved = set()
        pending_vt = []  # (seg_name, rel_off, place, sym_name, addend)
        # seg_name -> {rel_off_in_seg: target_va}
        seg_fixups = {seg: {} for seg in self.segs}

        def sym_addr(o, idx):
            n, nt, ns, nd, nv = o.syms[idx]
            typ = nt & 0x0e
            if typ == 0x0e and not ((nt & 0x11) and n in self.globals):
                out, off = self.place_of(o, ns, nv)
                return out.addr + off
            if typ == 0x02:  # N_ABS
                return nv
            if n in self.globals:
                out, off = self.globals[n]
                return out.addr + off
            return resolve(n)

        def ext_addr(name):
            if name in self.globals:
                out, off = self.globals[name]
                return out.addr + off
            a = resolve(name)
            if a is None:
                unresolved.add(name)
                return 0
            return a

        for s in self.out.values():
            s.data = bytearray(0 if s.name in NATIVE_ZEROFILL else s.size)

        for o in self.objs:
            for si, s in enumerate(o.sects):
                if si not in o.where:
                    continue
                out, off = o.where[si]
                if (s["flags"] & 0xff) != 0x1 and s["size"] > 0:
                    out.data[off:off + s["size"]] = o.buf[s["offset"]:s["offset"] + s["size"]]
                seg_vm = self.segs[out.seg]["vmaddr"]

                ri = 0
                while ri < s["nreloc"]:
                    raddr, info = struct.unpack_from("<iI", o.buf, s["reloff"] + ri * 8)
                    r_sym = info & 0xffffff
                    r_pcrel = (info >> 24) & 1
                    r_len = (info >> 25) & 3
                    r_ext = (info >> 27) & 1
                    r_type = (info >> 28) & 0xf
                    pos = off + raddr
                    place = out.addr + pos
                    rel_in_seg = place - seg_vm

                    if r_type == X86_64_RELOC_SUBTRACTOR:
                        # Paired with the immediately following X86_64_RELOC_UNSIGNED
                        ri += 1
                        raddr2, info2 = struct.unpack_from("<iI", o.buf, s["reloff"] + ri * 8)
                        r_sym2 = info2 & 0xffffff
                        r_ext2 = (info2 >> 27) & 1
                        assert raddr2 == raddr and ((info2 >> 28) & 0xf) == X86_64_RELOC_UNSIGNED
                        if r_ext:
                            sub_va = sym_addr(o, r_sym)
                        else:
                            ts = o.sects[r_sym - 1]
                            tout, toff = o.where[r_sym - 1]
                            sub_va = (tout.addr + toff) - ts["addr"]
                        if r_ext2:
                            add_va = sym_addr(o, r_sym2)
                        else:
                            ts2 = o.sects[r_sym2 - 1]
                            tout2, toff2 = o.where[r_sym2 - 1]
                            add_va = (tout2.addr + toff2) - ts2["addr"]
                        if sub_va is None:
                            unresolved.add(o.syms[r_sym][0])
                        elif add_va is None:
                            unresolved.add(o.syms[r_sym2][0])
                        else:
                            if r_len == 3:
                                cur = struct.unpack_from("<q", out.data, pos)[0]
                                struct.pack_into("<q", out.data, pos, add_va - sub_va + cur)
                            else:
                                cur = struct.unpack_from("<i", out.data, pos)[0]
                                struct.pack_into("<i", out.data, pos, add_va - sub_va + cur)
                        ri += 1
                        continue

                    if r_type == X86_64_RELOC_UNSIGNED:
                        assert r_len == 3, f"{o.path}: non-64-bit UNSIGNED reloc len={r_len}"
                        assert (place & 3) == 0, f"{o.path}: unaligned pointer at 0x{place:x}"
                        raw = struct.unpack_from("<q", out.data, pos)[0]
                        if r_ext:
                            name = o.syms[r_sym][0]
                            tgt = sym_addr(o, r_sym)
                            if tgt is None:
                                pending_vt.append((out.seg, rel_in_seg, place, name, raw))
                                struct.pack_into("<Q", out.data, pos, 0)
                                ri += 1
                                continue
                            final = (tgt + raw) & 0xffffffffffffffff
                        else:
                            ts = o.sects[r_sym - 1]
                            tout, toff = o.where[r_sym - 1]
                            u_raw = struct.unpack_from("<Q", out.data, pos)[0]
                            final = (tout.addr + toff + (u_raw - ts["addr"])) & 0xffffffffffffffff
                        struct.pack_into("<Q", out.data, pos, 0)
                        seg_fixups[out.seg][rel_in_seg] = final

                    elif r_type in (X86_64_RELOC_SIGNED, X86_64_RELOC_BRANCH,
                                    X86_64_RELOC_SIGNED_1, X86_64_RELOC_SIGNED_2, X86_64_RELOC_SIGNED_4):
                        assert r_pcrel == 1 and r_len == 2
                        extra = {X86_64_RELOC_SIGNED_1: 1, X86_64_RELOC_SIGNED_2: 2, X86_64_RELOC_SIGNED_4: 4}.get(r_type, 0)
                        raw = struct.unpack_from("<i", out.data, pos)[0]
                        if r_ext:
                            name = o.syms[r_sym][0]
                            tgt = sym_addr(o, r_sym)
                            if tgt is None:
                                unresolved.add(name)
                                ri += 1
                                continue
                            # For SIGNED_{1,2,4}, clang stores raw = addend - extra so disp = tgt + raw - (place + 4)
                            final_tgt = tgt + raw
                        else:
                            ts = o.sects[r_sym - 1]
                            tout, toff = o.where[r_sym - 1]
                            obj_tgt = s["addr"] + raddr + 4 + extra + raw
                            final_tgt = tout.addr + toff + (obj_tgt - ts["addr"]) - extra
                        disp = final_tgt - (place + 4)
                        assert -(1 << 31) <= disp < (1 << 31), f"{o.path}: disp32 overflow ({disp})"
                        struct.pack_into("<i", out.data, pos, disp)

                    elif r_type in (X86_64_RELOC_GOT_LOAD, X86_64_RELOC_GOT):
                        assert r_pcrel == 1 and r_len == 2 and r_ext == 1
                        name = o.syms[r_sym][0]
                        raw = struct.unpack_from("<i", out.data, pos)[0]
                        gva = self.got_addr(name)
                        disp = (gva + raw) - (place + 4)
                        assert -(1 << 31) <= disp < (1 << 31), f"{o.path}: GOT disp32 overflow"
                        struct.pack_into("<i", out.data, pos, disp)

                    else:
                        sys.exit(f"x86-kclink: {o.path}: unsupported x86_64 reloc type {r_type}")
                    ri += 1

        # Inherit unresolved vtable slots (and optionally non-overridden base slots)
        # from Apple superclass vtable(s) (e.g. private SPI slots, multi-class kexts).
        vt_entries = []
        if inherit_vtables:
            for vt_spec, slot_reader, base_len in inherit_vtables:
                vt_name = f"__ZTV{len(vt_spec['class'])}{vt_spec['class']}"
                if vt_name not in self.globals:
                    sys.exit(f"x86-kclink: {self.id}: vtable symbol {vt_name} not found")
                vo, voff = self.globals[vt_name]
                vt_va = vo.addr + voff
                vt_rel = vt_va - self.segs[vo.seg]["vmaddr"]
                vt_entries.append((vt_spec, slot_reader, base_len, vo.seg, vt_va, vt_rel))
        elif self.spec.get("vtable") and inherit_vtable is not None:
            vt_spec = self.spec["vtable"]
            vt_name = f"__ZTV{len(vt_spec['class'])}{vt_spec['class']}"
            if vt_name in self.globals:
                vo, voff = self.globals[vt_name]
                vt_va = vo.addr + voff
                vt_rel = vt_va - self.segs[vo.seg]["vmaddr"]
                vt_entries.append((vt_spec, inherit_vtable, None, vo.seg, vt_va, vt_rel))

        if pending_vt:
            for seg_name, rel_in_seg, place, name, addend in pending_vt:
                t = None
                for vt_spec, slot_reader, base_len, vseg, vt_va, _ in vt_entries:
                    if seg_name != vseg or place < vt_va or (place - vt_va) % 8 != 0:
                        continue
                    slot_idx = (place - vt_va) // 8
                    if base_len is not None and slot_idx >= base_len:
                        continue
                    t = slot_reader(slot_idx)
                    if t is not None:
                        break
                if t is None:
                    unresolved.add(name)
                else:
                    seg_fixups[seg_name][rel_in_seg] = (t + addend) & 0xffffffffffffffff

        text_lo = self.segs["__TEXT"]["vmaddr"]
        text_hi = text_lo + self.segs["__TEXT"]["vmsize"]
        for vt_spec, slot_reader, base_len, vseg, vt_va, vt_rel in vt_entries:
            if not vt_spec.get("inherit_base"):
                continue
            assert base_len is not None and base_len > 2, (
                f"x86-kclink: {self.id}: cannot determine base vtable length for {vt_spec['base']}"
            )
            if "exact_slots" in vt_spec:
                exp_slots = vt_spec["exact_slots"]
                allowed = exp_slots if isinstance(exp_slots, (list, tuple)) else [exp_slots]
                if base_len not in allowed:
                    sys.exit(
                        f"x86-kclink: {self.id}: {vt_spec['class']} expected {exp_slots} "
                        f"base vtable slots for {vt_spec['base']}, found {base_len}"
                    )
            fmap = seg_fixups[vseg]
            inherited_cnt = 0
            for slot_idx in range(2, base_len):
                s_rel = vt_rel + slot_idx * 8
                if s_rel not in fmap:
                    sys.exit(
                        f"x86-kclink: {self.id}: {vt_spec['class']} missing compiled vtable slot {slot_idx} "
                        f"(expected {base_len} total slots matching {vt_spec['base']})"
                    )
                cur = fmap[s_rel]
                if not (text_lo <= cur < text_hi):
                    bt = slot_reader(slot_idx)
                    if bt is None:
                        sys.exit(
                            f"x86-kclink: {self.id}: {vt_spec['class']} cannot read base slot {slot_idx} "
                            f"from {vt_spec['base_kext']}::{vt_spec['base']}"
                        )
                    fmap[s_rel] = bt
                    inherited_cnt += 1
                if pure_virtual_va is not None and fmap[s_rel] == pure_virtual_va:
                    sys.exit(
                        f"x86-kclink: {self.id}: {vt_spec['class']} left pure virtual slot {slot_idx} "
                        f"unimplemented (base {vt_spec['base']})"
                    )
            print(
                f"x86-kclink: {self.id}: {vt_spec['class']} vtable verified ({base_len} slots, "
                f"inherited {inherited_cnt}, overrides {base_len - 2 - inherited_cnt})"
            )

        # Populate GOT fixups
        if self.got:
            g = self.out[("__DATA", "__got")]
            g_rel = g.addr - self.segs["__DATA"]["vmaddr"]
            for name, idx in self.got.items():
                seg_fixups["__DATA"][g_rel + 8 * idx] = ext_addr(name)

        # Populate kmod_info at offset 0 of __DATA,__data
        text_seg = self.segs["__TEXT"]
        data_sec = self.out[("__DATA", "__data")]
        data_seg = self.segs["__DATA"]
        assert data_sec.addr == data_seg["vmaddr"], "kmod_info must sit at __DATA offset 0"
        struct.pack_into(
            "<QIi64s64siQQQQQQ", data_sec.data, 0,
            0, 1, -1,
            self.spec["bundle"].encode(), self.spec["version"].encode(),
            -1, 0,
            text_seg["vmaddr"], text_seg["vmsize"], 0, 0, 0,
        )
        seg_fixups["__DATA"][KMOD_START_OFF] = ext_addr(self.spec["start"])
        seg_fixups["__DATA"][KMOD_STOP_OFF] = ext_addr(self.spec["stop"])

        if unresolved:
            sys.exit(f"x86-kclink: {self.id}: unresolved symbols: {' '.join(sorted(unresolved))}")

        # Build segment buffers and encode DYLD_CHAINED_PTR_X86_64_KERNEL_CACHE chains directly
        out_segs = []
        sect_num_map = {}
        sect_idx_1 = 0
        for seg_name in NATIVE_SEGS:
            if seg_name not in self.segs:
                continue
            sv = self.segs[seg_name]
            for s in sv["sects"]:
                sect_idx_1 += 1
                sect_num_map[(seg_name, s.name)] = sect_idx_1
            buf = bytearray(sv["vmsize"])
            for s in sv["sects"]:
                if s.name not in NATIVE_ZEROFILL and s.size > 0:
                    buf[s.segoff:s.segoff + s.size] = s.data
            # Encode chained fixups per 4 KiB page
            fmap = seg_fixups[seg_name]
            by_page = {}
            for rel in sorted(fmap):
                by_page.setdefault(rel // PAGE_SIZE, []).append(rel % PAGE_SIZE)
            for p, plist in by_page.items():
                for idx_p, off_p in enumerate(plist):
                    rel = p * PAGE_SIZE + off_p
                    tgt = fmap[rel]
                    nxt = (plist[idx_p + 1] - off_p) if (idx_p + 1) < len(plist) else 0
                    assert 0 <= nxt < 4096, f"{self.id}: invalid chain delta {nxt}"
                    tgt_off = tgt - KC_BASE_VA
                    assert 0 <= tgt_off < (1 << 30), f"{self.id}: fixup target 0x{tgt:x} out of 30-bit range"
                    struct.pack_into("<Q", buf, rel, tgt_off | (nxt << 51))
            out_segs.append({
                "native_kext": self,
                "seg_name": seg_name,
                "vmaddr": sv["vmaddr"],
                "vmsize": sv["vmsize"],
                "maxprot": sv["maxprot"],
                "initprot": sv["initprot"],
                "data": buf,
                "fixups": sorted(fmap.keys()),
            })

        # Collect symbols for unified __LINKEDIT
        for o in self.objs:
            for n, nt, ns, nd, nv in o.syms:
                if n and (nt & 0xe0) == 0 and (nt & 0x0e) == 0x0e and (ns - 1) in o.where:
                    out, off = self.place_of(o, ns, nv)
                    self.symbols.setdefault(n, (out.addr + off, sect_num_map[(out.seg, out.name)], nt))
        for n, (out, off) in self.globals.items():
            self.symbols[n] = (out.addr + off, sect_num_map[(out.seg, out.name)], 0x0f)

        return out_segs

    def uuid_bytes(self):
        return uuid.uuid5(uuid.NAMESPACE_URL, self.id).bytes

    def build_macho_header(self, seg_fileoffs, le_vm, le_sz, le_fo, symoff, nsyms, stroff, strsize):
        cmds = bytearray()
        ncmds = 0
        for seg_name in NATIVE_SEGS:
            if seg_name not in self.segs:
                continue
            sv = self.segs[seg_name]
            sfo = seg_fileoffs[seg_name]
            sc = len(sv["sects"])
            cmdsize = 72 + sc * 80
            cmds.extend(struct.pack(
                "<II16sQQQQIIII",
                LC_SEGMENT_64, cmdsize,
                seg_name.encode().ljust(16, b"\x00"),
                sv["vmaddr"], sv["vmsize"], sfo, sv["vmsize"],
                sv["maxprot"], sv["initprot"], sc, 0,
            ))
            for s in sv["sects"]:
                sec_fo = 0 if s.name in NATIVE_ZEROFILL else sfo + s.segoff
                cmds.extend(struct.pack(
                    "<16s16sQQIIIIIIII",
                    s.name.encode().ljust(16, b"\x00"),
                    seg_name.encode().ljust(16, b"\x00"),
                    s.addr, s.size, sec_fo, s.align, 0, 0,
                    NATIVE_SECT_FLAGS.get(s.name, 0), 0, 0, 0,
                ))
            ncmds += 1
        # Unified __LINKEDIT
        cmds.extend(struct.pack(
            "<II16sQQQQIIII",
            LC_SEGMENT_64, 72,
            b"__LINKEDIT".ljust(16, b"\x00"),
            le_vm, le_sz, le_fo, le_sz, 1, 1, 0, 0,
        ))
        ncmds += 1
        cmds.extend(struct.pack("<IIIIII", LC_SYMTAB, 24, symoff, nsyms, stroff, strsize))
        ncmds += 1
        cmds.extend(struct.pack("<II16s", LC_UUID, 24, self.uuid_bytes()))
        ncmds += 1
        hdr = struct.pack(
            "<IIIIIIII",
            MH_MAGIC_64, CPU_TYPE_X86_64, CPU_SUBTYPE_X86_64_ALL,
            MH_KEXT_BUNDLE, ncmds, len(cmds), MH_KEXT_FLAGS, 0,
        )
        assert len(hdr) + len(cmds) <= NATIVE_HDR_RESERVE, f"{self.id}: Mach-O header overflow"
        return hdr + bytes(cmds)

    def prelink_dict(self):
        sp = self.spec
        text = self.segs["__TEXT"]
        data = self.segs["__DATA"]
        d = {
            "CFBundleExecutable": sp["name"],
            "CFBundleIdentifier": sp["bundle"],
            "CFBundleInfoDictionaryVersion": "6.0",
            "CFBundleName": sp["name"],
            "CFBundlePackageType": "KEXT",
            "CFBundleShortVersionString": sp["version"],
            "CFBundleVersion": sp["version"],
            "OSBundleCompatibleVersion": sp.get("compatible_version", "1.0.0"),
            "OSBundleLibraries": sp.get("libraries", {}),
            "IOKitPersonalities": sp.get("personalities", {}),
            "OSBundleRequired": "Root",
            "OSBundleUUID": self.uuid_bytes(),
            "_PrelinkBundlePath": f"/System/Library/Extensions/{sp['name']}.kext",
            "_PrelinkExecutableRelativePath": f"Contents/MacOS/{sp['name']}",
            "_PrelinkExecutableLoadAddr": signed64(text["vmaddr"]),
            "_PrelinkExecutableSourceAddr": signed64(text["vmaddr"]),
            "_PrelinkExecutableSize": text["vmsize"],
            "_PrelinkKmodInfo": signed64(data["vmaddr"]),
        }
        d.update(sp.get("plist", {}))
        return d


def main():
    ap = argparse.ArgumentParser(description="Build x86_64 MH_FILESET KernelCollection for xnulinux.")
    ap.add_argument("base_kc", help="Apple BootKernelExtensions.kc (x86_64 MH_FILESET)")
    ap.add_argument("our_kernel", help="Locally built xnu-12377 x86_64 kernel")
    ap.add_argument("output", help="Output MH_FILESET kernel collection path")
    ap.add_argument("--keep", nargs="*", default=DEFAULT_KEEP, help="Apple kext bundle IDs to keep from BASE_KC")
    ap.add_argument("--sys-kc", default=None, help="Optional Apple SystemKernelExtensions.kc (x86_64 MH_FILESET)")
    ap.add_argument("--keep-sys", nargs="*", default=[], help="Apple kext bundle IDs to relocate from --sys-kc")
    ap.add_argument("--native", nargs="*", default=[], help="Native kext JSON specs (e.g. kexts/XnuDisk/XnuDisk.json)")
    ap.add_argument("--native-dir", default="build/macos26-intel/native-kexts",
                    help="Directory containing <Name>/objects.json for native x86_64 kexts")
    args = ap.parse_args()

    kc = Path(args.base_kc).read_bytes()
    our_k = Path(args.our_kernel).read_bytes()

    assert struct.unpack_from("<II", kc, 0) == (MH_MAGIC_64, CPU_TYPE_X86_64)
    assert struct.unpack_from("<I", kc, 12)[0] == MH_FILESET
    assert struct.unpack_from("<II", our_k, 0) == (MH_MAGIC_64, CPU_TYPE_X86_64)

    # Parse optional SystemKernelExtensions.kc if provided
    sys_kc = None
    sys_entries = {}
    sys_by_id = {}
    sys_stub_map = {}
    if args.sys_kc:
        sys_kc = Path(args.sys_kc).read_bytes()
        assert struct.unpack_from("<II", sys_kc, 0) == (MH_MAGIC_64, CPU_TYPE_X86_64)
        assert struct.unpack_from("<I", sys_kc, 12)[0] == MH_FILESET
        sys_segs = parse_segments(sys_kc, 0)
        s_ncmds = struct.unpack_from("<I", sys_kc, 16)[0]
        s_off = 32
        sys_cf_off = 0
        for _ in range(s_ncmds):
            scmd, scsz = struct.unpack_from("<II", sys_kc, s_off)
            if scmd == LC_FILESET_ENTRY:
                svm, sfo, seoff, _ = struct.unpack_from("<QQII", sys_kc, s_off + 8)
                seid = sys_kc[s_off + seoff:sys_kc.index(b"\x00", s_off + seoff)].decode()
                sys_entries[seid] = (svm, sfo)
            elif scmd == LC_DYLD_CHAINED_FIXUPS:
                sys_cf_off = struct.unpack_from("<I", sys_kc, s_off + 8)[0]
            s_off += scsz
        sys_prelink_seg = next(s for s in sys_segs if s["name"] == "__PRELINK_INFO")
        sys_prelink_info = plistlib.loads(
            sys_kc[sys_prelink_seg["fileoff"]:sys_prelink_seg["fileoff"] + sys_prelink_seg["filesize"]].rstrip(b"\x00")
        )
        sys_by_id = {d["CFBundleIdentifier"]: d for d in sys_prelink_info["_PrelinkInfoDictionary"]}
        sys_got_fixups = decode_sys_fixups(sys_kc, sys_cf_off, 0)
        stubs_seg = next(s for s in sys_segs if s["name"] == "__BRANCH_STUBS")
        spc = stubs_seg["vmaddr"]
        s_end = spc + stubs_seg["vmsize"]
        while spc + 6 <= s_end:
            sfo_b = stubs_seg["fileoff"] + (spc - stubs_seg["vmaddr"])
            if sys_kc[sfo_b:sfo_b + 2] == b"\xff\x25":
                disp = struct.unpack_from("<i", sys_kc, sfo_b + 2)[0]
                got_va = spc + 6 + disp
                if got_va in sys_got_fixups:
                    _, glvl, gtgt, _ = sys_got_fixups[got_va]
                    sys_stub_map[spc] = (glvl, gtgt)
                spc += 6
            else:
                spc += 1

    # Parse base KC load commands
    kc_segs = parse_segments(kc, 0)
    ncmds = struct.unpack_from("<I", kc, 16)[0]
    off = 32
    entries = {}
    fixup_off = 0
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", kc, off)
        if cmd == LC_FILESET_ENTRY:
            vm, fo, eoff, _ = struct.unpack_from("<QQII", kc, off + 8)
            eid = kc[off + eoff:kc.index(b"\x00", off + eoff)].decode()
            entries[eid] = (vm, fo)
        elif cmd == LC_DYLD_CHAINED_FIXUPS:
            fixup_off = struct.unpack_from("<I", kc, off + 8)[0]
        off += cmdsize

    prelink_seg = next(s for s in kc_segs if s["name"] == "__PRELINK_INFO")
    prelink_info = plistlib.loads(kc[prelink_seg["fileoff"]:prelink_seg["fileoff"] + prelink_seg["filesize"]].rstrip(b"\x00"))
    by_id = {d["CFBundleIdentifier"]: d for d in prelink_info["_PrelinkInfoDictionary"]}

    # Load native kext specs upfront so their non-KPI Apple kext dependencies enter `keep` / `keep_sys`
    native_specs = []
    for sp_path in args.native:
        sp_p = Path(sp_path)
        sp = json.loads(sp_p.read_text())
        objs_json = Path(args.native_dir) / sp["name"] / "objects.json"
        if not objs_json.exists() and sp.get("objects"):
            rel_obj = Path(sp["objects"])
            for base in (sp_p.parent, sp_p.parent.parent, sp_p.parent.parent.parent):
                cand = base / rel_obj
                if cand.exists():
                    objs_json = cand
                    break
        if not objs_json.exists():
            sys.exit(f"x86-kclink: missing {objs_json} (run scripts/x86-build-kexts.py {sp['name']} first)")
        raw_objs = json.loads(objs_json.read_text())
        obj_paths = [
            str(objs_json.parent / p)
            if not Path(p).is_absolute() and (objs_json.parent / p).exists()
            else p
            for p in raw_objs
        ]
        native_specs.append((sp, obj_paths))

    # Transitive dependency closure of kept SystemKC kexts (and their BootKC deps)
    keep_sys = set()
    sys_stack = list(args.keep_sys)
    if sys_kc is not None:
        # Include filesystem kexts for Linux<->macOS shared folders (WebDAV/NFSv4)
        # and external FAT32/exFAT USB flash drives (XnuExtDisk).
        for fs_bid in (
            "com.apple.filesystems.webdav",
            "com.apple.filesystems.nfs",
            "com.apple.filesystems.exfat",
            "com.apple.filesystems.msdosfs",
        ):
            if fs_bid in sys_by_id and fs_bid not in by_id and fs_bid not in sys_stack:
                sys_stack.append(fs_bid)
    for sp, _ in native_specs:
        for dep in sp.get("libraries", {}):
            if not dep.startswith("com.apple.kpi.") and dep not in by_id and dep in sys_by_id:
                sys_stack.append(dep)
                # WindowServer's CGXMappedDisplayStart requires AppleGPUWrangler alongside IOGraphicsFamily.
                if dep == "com.apple.iokit.IOGraphicsFamily" and "com.apple.AppleGPUWrangler" in sys_by_id:
                    sys_stack.append("com.apple.AppleGPUWrangler")
    if sys_stack and sys_kc is None:
        sys.exit("x86-kclink: --keep-sys requires --sys-kc")
    boot_extra_from_sys = []
    while sys_stack:
        bid = sys_stack.pop()
        if bid in keep_sys or bid.startswith("com.apple.kpi."):
            continue
        if bid in by_id:
            boot_extra_from_sys.append(bid)
            continue
        if bid not in sys_by_id:
            sys.exit(f"x86-kclink: requested SystemKC kext {bid} not found in --sys-kc __PRELINK_INFO")
        keep_sys.add(bid)
        for dep in sys_by_id[bid].get("OSBundleLibraries", {}):
            if not dep.startswith("com.apple.kpi."):
                sys_stack.append(dep)
    keep_sys_sorted = sorted(keep_sys)

    # Transitive dependency closure of kept BootKC kexts
    keep = set()
    stack = list(args.keep) + boot_extra_from_sys
    for sp, _ in native_specs:
        for dep in sp.get("libraries", {}):
            if not dep.startswith("com.apple.kpi.") and dep in by_id:
                stack.append(dep)
    while stack:
        bid = stack.pop()
        if bid in keep or bid.startswith("com.apple.kpi."):
            continue
        if bid not in by_id:
            sys.exit(f"x86-kclink: requested kext {bid} not found in __PRELINK_INFO")
        keep.add(bid)
        for dep in by_id[bid].get("OSBundleLibraries", {}):
            if not dep.startswith("com.apple.kpi."):
                stack.append(dep)
    keep_sorted = sorted(keep)
    print(f"x86-kclink: keeping {len(keep_sorted)} BootKC + {len(keep_sys_sorted)} SystemKC Apple x86_64 kexts")

    # Parse symbols of old_kernel and our_kernel
    old_k_names, old_k_addrs, _ = parse_symtab(kc, entries["com.apple.kernel"][1])
    our_k_names, _, our_k_symtab = parse_symtab(our_k, 0)

    old_k_segs = parse_segments(kc, entries["com.apple.kernel"][1])
    ok_ranges = [(s["vmaddr"], s["vmaddr"] + s["vmsize"])
                 for s in old_k_segs if s["vmsize"] > 0 and s["name"] not in ("__LINKEDIT", "__LINKINFO")]

    def in_old_k(va):
        return any(a <= va < b for a, b in ok_ranges)

    # Decode all chained fixups in base KC
    base_fixups = decode_base_fixups(kc, kc_segs, fixup_off)

    # Collect our_kernel segments and verify VA bounds
    our_segs = parse_segments(our_k, 0)
    our_le_seg = next(s for s in our_segs if s["name"] == "__LINKEDIT")
    our_hib = next(s for s in our_segs if s["name"] == "__HIB")
    our_text = next(s for s in our_segs if s["name"] == "__TEXT")
    assert our_hib["vmaddr"] == KC_BASE_VA, f"unexpected __HIB vmaddr 0x{our_hib['vmaddr']:x}"
    our_nle_max = max(s["vmaddr"] + s["vmsize"] for s in our_segs if s["name"] != "__LINKEDIT")
    assert our_nle_max <= KC_HDR_VA, f"our kernel top 0x{our_nle_max:x} exceeds KC_HDR_VA"
    assert KC_HDR_VA + KC_HDR_SIZE <= PRELINK_INFO_VA, "KC_HDR overlaps PRELINK_INFO_VA"

    # Collect kept kexts' segments & verify zero overlap with our kernel
    kept_kexts = []
    kept_kext_by_id = {}
    kept_kext_syms = {}
    kept_va_ranges = []
    for bid in keep_sorted:
        if bid not in entries:
            continue
        vm, fo = entries[bid]
        ksegs = [s for s in parse_segments(kc, fo) if s["name"] not in ("__LINKEDIT", "__LINKINFO") and s["vmsize"] > 0]
        knames, _, ksym = parse_symtab(kc, fo)
        krec = {
            "id": bid, "vm": vm, "fo": fo, "segs": ksegs, "symtab": ksym, "names": knames,
            "src_buf": kc, "va_delta": 0, "from_sys_kc": False,
        }
        kept_kexts.append(krec)
        kept_kext_by_id[bid] = krec
        kept_kext_syms.update(knames)
        for s in ksegs:
            kept_va_ranges.append((s["vmaddr"], s["vmaddr"] + s["vmsize"]))

    lowest_kext_va = min(a for a, _ in kept_va_ranges)
    highest_kext_va = max(b for _, b in kept_va_ranges)
    assert highest_kext_va <= LINKEDIT_VA, f"kext top 0x{highest_kext_va:x} exceeds LINKEDIT_VA"

    def in_kept_kext(va):
        return any(a <= va < b for a, b in kept_va_ranges)

    # Process each kept kext: copy segment data, rebind chained fixups & RIP-relative code refs
    total_fixups_rebound = 0
    total_code_rebound = 0
    kext_seg_records = []  # list of dicts ready to place in output

    for k in kept_kexts:
        k["out_segs"] = []
        for s in k["segs"]:
            buf = bytearray(kc[s["fileoff"]:s["fileoff"] + s["filesize"]])
            if len(buf) < s["vmsize"]:
                buf.extend(b"\x00" * (s["vmsize"] - len(buf)))
            # Rebind chained fixups inside this segment
            rel_fixups = []
            s_fo = s["fileoff"]
            for pfo in range(s_fo, s_fo + s["filesize"]):
                if pfo not in base_fixups:
                    continue
                raw, old_t, nxt = base_fixups[pfo]
                rel = pfo - s_fo
                rel_fixups.append(rel)
                if in_old_k(old_t):
                    if old_t not in old_k_addrs:
                        sys.exit(f"x86-kclink: no exact base kernel symbol for fixup 0x{old_t:x} in {k['id']}")
                    sym = old_k_addrs[old_t]
                    if sym not in our_k_names:
                        sys.exit(f"x86-kclink: fixup symbol {sym} (in {k['id']}) missing in our kernel")
                    new_t = our_k_names[sym]
                    total_fixups_rebound += 1
                else:
                    assert in_kept_kext(old_t), (
                        f"x86-kclink: fixup in {k['id']} targets unkept VA 0x{old_t:x}"
                    )
                    new_t = old_t
                new_off = new_t - KC_BASE_VA
                assert 0 <= new_off < (1 << 30), f"fixup target out of 30-bit range: 0x{new_t:x}"
                new_raw = (raw & ~0x3fffffff) | new_off
                struct.pack_into("<Q", buf, rel, new_raw)

            # Rebind x86_64 RIP-relative code refs targeting old_kernel
            total_code_rebound += patch_x86_code_refs(
                buf, s["vmaddr"], s["sects"], in_old_k, old_k_addrs, our_k_names,
                fn_addrs=k["names"].values(),
            )

            rec = {
                "kext": k,
                "orig_seg": s,
                "vmaddr": s["vmaddr"],
                "vmsize": s["vmsize"],
                "maxprot": s["maxprot"],
                "initprot": s["initprot"],
                "data": buf,
                "fixups": rel_fixups,
            }
            k["out_segs"].append(rec)
            kext_seg_records.append(rec)

    print(f"x86-kclink: rebound {total_fixups_rebound} chained fixups + {total_code_rebound} x86_64 code refs (100% exact)")

    # Relocate and link kept SystemKC kexts into free gap [NATIVE_KEXT_VA, lowest_kext_va)
    gap_va_cursor = NATIVE_KEXT_VA
    sys_kept_kexts = []
    if keep_sys_sorted:
        sys_va_map = []  # (orig_lo, orig_hi, va_delta, bid)
        for bid in keep_sys_sorted:
            if bid not in sys_entries:
                sys.exit(f"x86-kclink: SystemKC kext {bid} missing LC_FILESET_ENTRY")
            svm, sfo = sys_entries[bid]
            ssegs = [s for s in parse_segments(sys_kc, sfo)
                     if s["name"] not in ("__LINKEDIT", "__LINKINFO") and s["vmsize"] > 0]
            orig_lo = min(s["vmaddr"] for s in ssegs)
            orig_hi = max(s["vmaddr"] + s["vmsize"] for s in ssegs)
            gap_va_cursor = align(gap_va_cursor, PAGE_SIZE)
            va_delta = gap_va_cursor - orig_lo
            gap_va_cursor += align(orig_hi - orig_lo, PAGE_SIZE)
            assert gap_va_cursor <= lowest_kext_va, (
                f"x86-kclink: SystemKC kext {bid} overflowed lowest Apple BootKC kext 0x{lowest_kext_va:x}"
            )
            orig_names, _, ksym = parse_symtab(sys_kc, sfo)
            shifted_names = {n: v + va_delta for n, v in orig_names.items()}
            # Find kext's own LC_DYLD_CHAINED_FIXUPS offset
            k_ncmds = struct.unpack_from("<I", sys_kc, sfo + 16)[0]
            k_off = sfo + 32
            k_cf_off = 0
            for _ in range(k_ncmds):
                kc_cmd, kc_sz = struct.unpack_from("<II", sys_kc, k_off)
                if kc_cmd == LC_DYLD_CHAINED_FIXUPS:
                    k_cf_off = struct.unpack_from("<I", sys_kc, k_off + 8)[0]
                k_off += kc_sz
            krec = {
                "id": bid, "vm": svm + va_delta, "orig_vm": svm, "fo": sfo,
                "orig_lo": orig_lo, "orig_hi": orig_hi, "va_delta": va_delta,
                "segs": ssegs, "symtab": ksym, "orig_names": orig_names, "names": shifted_names,
                "cf_off": k_cf_off, "src_buf": sys_kc, "from_sys_kc": True, "out_segs": [],
            }
            sys_kept_kexts.append(krec)
            sys_va_map.append((orig_lo, orig_hi, va_delta, bid))
            kept_kext_by_id[bid] = krec
            kept_kext_syms.update(shifted_names)

        def remap_sys_va(va, who):
            for lo, hi, vd, _ in sys_va_map:
                if lo <= va < hi:
                    return va + vd
            sys.exit(f"x86-kclink: SystemKC lvl1 target 0x{va:x} in {who} outside kept SystemKC kexts")

        def remap_boot_va(old_t, who):
            if in_old_k(old_t):
                if old_t not in old_k_addrs:
                    sys.exit(f"x86-kclink: no exact base kernel symbol for 0x{old_t:x} in {who}")
                sym = old_k_addrs[old_t]
                if sym not in our_k_names:
                    sys.exit(f"x86-kclink: symbol {sym} (in {who}) missing in our kernel")
                return our_k_names[sym]
            assert in_kept_kext(old_t), f"x86-kclink: {who} targets unkept BootKC VA 0x{old_t:x}"
            return old_t

        sys_fix_cnt = 0
        sys_code_cnt = 0
        for k in sys_kept_kexts:
            k_fixups = decode_sys_fixups(sys_kc, k["cf_off"], k["fo"]) if k["cf_off"] else {}
            vd = k["va_delta"]
            olo, ohi = k["orig_lo"], k["orig_hi"]

            def make_stub_resolver(bid=k["id"], lo=olo, hi=ohi):
                def _resolve(tgt, pc):
                    if lo <= tgt < hi:
                        return None
                    if tgt in sys_stub_map:
                        glvl, gtgt = sys_stub_map[tgt]
                        if glvl == 0:
                            return remap_boot_va(KC_BASE_VA + gtgt, f"{bid}@0x{pc:x}")
                        return remap_sys_va(gtgt, f"{bid}@0x{pc:x}")
                    for slo, shi, svd, _ in sys_va_map:
                        if slo <= tgt < shi:
                            return tgt + svd
                    sys.exit(f"x86-kclink: unexpected external code ref 0x{tgt:x} at 0x{pc:x} in {bid}")
                return _resolve

            stub_res = make_stub_resolver()
            for s in k["segs"]:
                buf = bytearray(sys_kc[s["fileoff"]:s["fileoff"] + s["filesize"]])
                if len(buf) < s["vmsize"]:
                    buf.extend(b"\x00" * (s["vmsize"] - len(buf)))
                rel_fixups = []
                s_fo = s["fileoff"]
                for pfo in range(s_fo, s_fo + s["filesize"]):
                    if pfo not in k_fixups:
                        continue
                    raw, lvl, tgt, nxt = k_fixups[pfo]
                    rel = pfo - s_fo
                    rel_fixups.append(rel)
                    if lvl == 0:
                        new_t = remap_boot_va(KC_BASE_VA + tgt, k["id"])
                    elif lvl == 1:
                        new_t = remap_sys_va(tgt, k["id"])
                    else:
                        sys.exit(f"x86-kclink: unsupported cacheLevel {lvl} in {k['id']}")
                    new_off = new_t - KC_BASE_VA
                    assert 0 <= new_off < (1 << 30), f"fixup target out of 30-bit range: 0x{new_t:x}"
                    # Clear both target (0..29) and cacheLevel (30..31 -> 0)
                    new_raw = (raw & ~0xffffffff) | new_off
                    struct.pack_into("<Q", buf, rel, new_raw)
                    sys_fix_cnt += 1

                sys_code_cnt += patch_x86_code_refs(
                    buf, s["vmaddr"], s["sects"], in_old_k, old_k_addrs, our_k_names,
                    fn_addrs=k["orig_names"].values(), stub_resolve=stub_res, va_delta=vd,
                )
                rec = {
                    "kext": k,
                    "orig_seg": s,
                    "vmaddr": s["vmaddr"] + vd,
                    "vmsize": s["vmsize"],
                    "maxprot": s["maxprot"],
                    "initprot": s["initprot"],
                    "data": buf,
                    "fixups": rel_fixups,
                }
                k["out_segs"].append(rec)
                kext_seg_records.append(rec)
            # Update un-fixup'd kmod_info->address (+156) when relocating from SystemKC
            km_orig = sys_by_id[k["id"]].get("_PrelinkKmodInfo")
            if km_orig is not None:
                km_va = ((km_orig & 0xffffffffffffffff) + vd) & 0xffffffffffffffff
                for rec in k["out_segs"]:
                    if rec["vmaddr"] <= km_va < rec["vmaddr"] + rec["vmsize"]:
                        km_off = km_va - rec["vmaddr"]
                        old_addr = struct.unpack_from("<Q", rec["data"], km_off + 156)[0]
                        if old_addr == k["orig_vm"]:
                            struct.pack_into("<Q", rec["data"], km_off + 156, k["vm"])
                        break
            kept_kexts.append(k)
            print(
                f"x86-kclink: relocated SystemKC kext {k['id']} "
                f"0x{olo:x}..0x{ohi:x} -> 0x{olo + vd:x}..0x{ohi + vd:x}"
            )
        print(f"x86-kclink: SystemKC rebound {sys_fix_cnt} fixups + {sys_code_cnt} stub code refs (100% exact)")

    # Link native x86_64 kexts into free gap [gap_va_cursor, lowest_kext_va)
    native_kexts = []
    native_syms = {}
    native_va_cursor = gap_va_cursor

    def read_rebound_vtable_slot(base_bid, base_class, slot_idx):
        bk = kept_kext_by_id.get(base_bid)
        if not bk:
            return None
        vt_sym = f"__ZTV{len(base_class)}{base_class}"
        if vt_sym not in bk["names"]:
            return None
        slot_va = bk["names"][vt_sym] + slot_idx * 8
        for rec in bk["out_segs"]:
            if rec["vmaddr"] <= slot_va < rec["vmaddr"] + rec["vmsize"]:
                raw = struct.unpack_from("<Q", rec["data"], slot_va - rec["vmaddr"])[0]
                if raw == 0:
                    return None
                return KC_BASE_VA + (raw & 0x3fffffff)
        return None

    def read_rebound_vtable_len(base_bid, base_class):
        bk = kept_kext_by_id.get(base_bid)
        if not bk:
            return None
        vt_sym = f"__ZTV{len(base_class)}{base_class}"
        if vt_sym not in bk["names"]:
            return None
        vt_va = bk["names"][vt_sym]
        for rec in bk["out_segs"]:
            if rec["vmaddr"] <= vt_va < rec["vmaddr"] + rec["vmsize"]:
                off = vt_va - rec["vmaddr"]
                slot = 2
                while off + (slot + 1) * 8 <= rec["vmsize"]:
                    raw = struct.unpack_from("<Q", rec["data"], off + slot * 8)[0]
                    if raw == 0:
                        return slot
                    slot += 1
                return slot
        return None

    pure_virt_va = our_k_names.get("___cxa_pure_virtual")

    for sp, obj_paths in native_specs:
        nk = NativeKextX86(sp, obj_paths)
        native_va_cursor = nk.layout_and_place(native_va_cursor)
        assert native_va_cursor <= lowest_kext_va, (
            f"x86-kclink: native kext {nk.id} overflowed lowest Apple kext 0x{lowest_kext_va:x}"
        )

        def resolve_sym(name):
            if name in our_k_names:
                return our_k_names[name]
            if name in kept_kext_syms:
                return kept_kext_syms[name]
            if name in native_syms:
                return native_syms[name]
            return None

        vt_list = sp.get("vtables") or ([sp["vtable"]] if sp.get("vtable") else [])
        inherit_entries = []
        for vt_spec in vt_list:
            b = vt_spec["base_kext"]
            c = vt_spec["base"]
            blen = read_rebound_vtable_len(b, c)
            inherit_entries.append((
                vt_spec,
                lambda slot_idx, b=b, c=c: read_rebound_vtable_slot(b, c, slot_idx),
                blen,
            ))

        nk_segs = nk.link(
            resolve_sym,
            inherit_vtables=inherit_entries if inherit_entries else None,
            pure_virtual_va=pure_virt_va,
        )
        nk.out_segs = nk_segs
        for rec in nk_segs:
            kext_seg_records.append(rec)
        for sname, (sva, _, _) in nk.symbols.items():
            native_syms[sname] = sva
        native_kexts.append(nk)
        print(
            f"x86-kclink: linked native kext {nk.id} at 0x{nk.segs['__TEXT']['vmaddr']:x}..0x{native_va_cursor:x} "
            f"({sum(len(r['fixups']) for r in nk_segs)} fixups)"
        )

    # Build filtered __PRELINK_INFO plist (keep all KPI/kernel resources + kept kexts + native kexts)
    new_dicts = []
    dict_by_id = {}
    for d in prelink_info["_PrelinkInfoDictionary"]:
        bid = d.get("CFBundleIdentifier", "")
        if d.get("OSKernelResource") or bid.startswith("com.apple.kpi.") or bid in keep:
            d_copy = dict(d)
            new_dicts.append(d_copy)
            dict_by_id[bid] = d_copy
    for sk in sys_kept_kexts:
        sd = dict(sys_by_id[sk["id"]])
        vd = sk["va_delta"]
        for key in ("_PrelinkExecutableLoadAddr", "_PrelinkExecutableSourceAddr", "_PrelinkKmodInfo"):
            if key in sd:
                orig_u64 = sd[key] & 0xffffffffffffffff
                sd[key] = signed64((orig_u64 + vd) & 0xffffffffffffffff)
        if sk["id"] in (
            "com.apple.filesystems.webdav",
            "com.apple.filesystems.exfat",
            "com.apple.filesystems.msdosfs",
        ):
            # Auto-start relocated BSD VFS kexts at IOBSD (kernelmanagerd is disabled
            # on hosted boots so on-demand kmutil loading is not used).
            sd["OSBundleRequired"] = "Local-Root"
            pers = dict(sd.get("IOKitPersonalities") or {})
            if not pers:
                pers[sk["id"]] = {
                    "CFBundleIdentifier": sk["id"],
                    "IOClass": "IOService",
                    "IOMatchCategory": sk["id"],
                    "IOPersonalityPublisher": sk["id"],
                    "IOProviderClass": "IOResources",
                    "IOResourceMatch": "IOBSD",
                }
                sd["IOKitPersonalities"] = pers
        new_dicts.append(sd)
        dict_by_id[sk["id"]] = sd
    for nk in native_kexts:
        nd = nk.prelink_dict()
        new_dicts.append(nd)
        dict_by_id[nk.id] = nd
        for target_bid, patches in nk.spec.get("patch_personalities", {}).items():
            td = dict_by_id.get(target_bid)
            if not td or "IOKitPersonalities" not in td:
                continue
            pers = dict(td["IOKitPersonalities"])
            for pname, pvals in patches.items():
                if pname in pers:
                    pdict = dict(pers[pname])
                    pdict.update(pvals)
                    pers[pname] = pdict
            td["IOKitPersonalities"] = pers

    new_prelink = dict(prelink_info)
    new_prelink["_PrelinkInfoDictionary"] = new_dicts
    prelink_bytes = prelink_xml(new_prelink)
    prelink_vmsz = align(len(prelink_bytes), PAGE_SIZE)
    prelink_limit = NATIVE_KEXT_VA if (native_kexts or sys_kept_kexts) else lowest_kext_va
    assert PRELINK_INFO_VA + prelink_vmsz <= prelink_limit, (
        f"__PRELINK_INFO (0x{prelink_vmsz:x}) overlaps 0x{prelink_limit:x}"
    )
    prelink_padded = prelink_bytes.ljust(prelink_vmsz, b"\x00")
    print(f"x86-kclink: __PRELINK_INFO has {len(new_dicts)} dicts ({len(prelink_bytes)} bytes -> 0x{prelink_vmsz:x})")

    # Lay out file offsets sequentially after outer __TEXT (0..KC_HDR_SIZE)
    outer_segs = []
    file_cursor = KC_HDR_SIZE

    # Segment 0: outer __TEXT (MH_FILESET header)
    outer_segs.append({
        "name": "__TEXT", "vmaddr": KC_HDR_VA, "vmsize": KC_HDR_SIZE,
        "fileoff": 0, "filesize": KC_HDR_SIZE, "maxprot": 5, "initprot": 5,
        "sects": [], "data": None,
    })

    # Our kernel non-LINKEDIT segments
    our_seg_fileoffs = {}
    our_seg_bufs = {}
    for s in our_segs:
        if s["name"] == "__LINKEDIT" or s["vmsize"] == 0:
            continue
        buf = bytearray(our_k[s["fileoff"]:s["fileoff"] + s["filesize"]])
        if len(buf) < s["vmsize"]:
            buf.extend(b"\x00" * (s["vmsize"] - len(buf)))
        fo = align(file_cursor, PAGE_SIZE)
        file_cursor = fo + len(buf)
        our_seg_fileoffs[s["name"]] = fo
        our_seg_bufs[s["name"]] = buf
        outer_name = "__TEXT_EXEC" if s["name"] == "__TEXT" else s["name"]
        sects = []
        if outer_name == "__HIB":
            sects.append(("__text", "__HIB", s["vmaddr"], s["vmsize"], fo, 12, 0x80000400))
        outer_segs.append({
            "name": outer_name, "vmaddr": s["vmaddr"], "vmsize": s["vmsize"],
            "fileoff": fo, "filesize": len(buf), "maxprot": s["maxprot"], "initprot": s["initprot"],
            "sects": sects, "data": buf,
        })

    # Outer __PRELINK_INFO
    prelink_fo = align(file_cursor, PAGE_SIZE)
    file_cursor = prelink_fo + prelink_vmsz
    outer_segs.append({
        "name": "__PRELINK_INFO", "vmaddr": PRELINK_INFO_VA, "vmsize": prelink_vmsz,
        "fileoff": prelink_fo, "filesize": prelink_vmsz, "maxprot": 3, "initprot": 3,
        "sects": [("__info", "__PRELINK_INFO", PRELINK_INFO_VA, prelink_vmsz, prelink_fo, 0, 0)],
        "data": prelink_padded,
    })

    # Kept kext segments (__REGION0, __REGION1, ...) sorted by vmaddr
    kext_seg_records.sort(key=lambda r: r["vmaddr"])
    seg_fixup_offsets = {}
    for ridx, rec in enumerate(kext_seg_records):
        fo = align(file_cursor, PAGE_SIZE)
        file_cursor = fo + len(rec["data"])
        rec["out_fileoff"] = fo
        seg_idx = len(outer_segs)
        if rec["fixups"]:
            seg_fixup_offsets[seg_idx] = rec["fixups"]
        outer_segs.append({
            "name": f"__REGION{ridx}", "vmaddr": rec["vmaddr"], "vmsize": rec["vmsize"],
            "fileoff": fo, "filesize": len(rec["data"]),
            "maxprot": rec["maxprot"], "initprot": rec["initprot"],
            "sects": [], "data": rec["data"],
        })

    # Unified __LINKEDIT: our_kernel's __LINKEDIT + each kept kext's symtab+strtab + chained fixups
    le_fo = align(file_cursor, PAGE_SIZE)
    le_buf = bytearray()

    # 1. our_kernel __LINKEDIT verbatim at offset 0 of unified __LINKEDIT
    our_le_bytes = our_k[our_le_seg["fileoff"]:our_le_seg["fileoff"] + our_le_seg["filesize"]]
    k_le_delta = le_fo - our_le_seg["fileoff"]
    le_buf.extend(our_le_bytes)
    while len(le_buf) % 8:
        le_buf.append(0)

    # 2. Each kept kext's nlist_64 table + compact string table
    for k in kept_kexts:
        src = k["src_buf"]
        vd = k.get("va_delta", 0)
        symoff, nsyms, stroff, _ = k["symtab"]
        k_sym_fo = le_fo + len(le_buf)
        k_str = bytearray(b"\x00")
        k_str_map = {"": 0}
        nlists = bytearray()
        for i in range(nsyms):
            strx, ntype, nsect, ndesc, nval = struct.unpack_from("<IBBHQ", src, symoff + i * 16)
            end = src.index(b"\x00", stroff + strx)
            name = src[stroff + strx:end].decode("utf-8", "replace")
            if name not in k_str_map:
                k_str_map[name] = len(k_str)
                k_str.extend(name.encode("utf-8") + b"\x00")
            if vd and (ntype & 0x0e) == 0x0e and (ntype & 0xe0) == 0:
                nval = (nval + vd) & 0xffffffffffffffff
            nlists.extend(struct.pack("<IBBHQ", k_str_map[name], ntype, nsect, ndesc, nval))
        le_buf.extend(nlists)
        while len(le_buf) % 8:
            le_buf.append(0)
        k_str_fo = le_fo + len(le_buf)
        le_buf.extend(k_str)
        while len(le_buf) % 8:
            le_buf.append(0)
        k["new_symoff"] = k_sym_fo
        k["new_stroff"] = k_str_fo
        k["new_strsize"] = len(k_str)

    # 2b. Each native kext's nlist_64 table + compact string table
    for nk in native_kexts:
        nk_sym_fo = le_fo + len(le_buf)
        nk_str = bytearray(b"\x00")
        nlists = bytearray()
        for sname in sorted(nk.symbols):
            sva, snsect, sntype = nk.symbols[sname]
            strx = len(nk_str)
            nk_str.extend(sname.encode("utf-8") + b"\x00")
            nlists.extend(struct.pack("<IBBHQ", strx, sntype, snsect, 0, sva))
        le_buf.extend(nlists)
        while len(le_buf) % 8:
            le_buf.append(0)
        nk_str_fo = le_fo + len(le_buf)
        le_buf.extend(nk_str)
        while len(le_buf) % 8:
            le_buf.append(0)
        nk.new_symoff = nk_sym_fo
        nk.new_nsyms = len(nk.symbols)
        nk.new_stroff = nk_str_fo
        nk.new_strsize = len(nk_str)

    # Reserve outer __LINKEDIT placeholder so outer_segs has exact seg_cnt before encoding chained fixups
    outer_segs.append({
        "name": "__LINKEDIT", "vmaddr": LINKEDIT_VA, "vmsize": 0,
        "fileoff": le_fo, "filesize": 0, "maxprot": 1, "initprot": 1,
        "sects": [], "data": None,
    })

    # 3. Chained fixups blob at end of __LINKEDIT
    while len(le_buf) % 8:
        le_buf.append(0)
    cf_fo = le_fo + len(le_buf)
    cf_bytes = encode_chained_fixups(outer_segs, seg_fixup_offsets)
    le_buf.extend(cf_bytes)
    le_vmsz = align(len(le_buf), PAGE_SIZE)
    le_buf.extend(b"\x00" * (le_vmsz - len(le_buf)))
    outer_segs[-1]["vmsize"] = le_vmsz
    outer_segs[-1]["filesize"] = le_vmsz
    outer_segs[-1]["data"] = le_buf

    # Patch our_kernel Mach-O header inside its __TEXT segment buffer
    rewrite_sub_macho_header(
        our_seg_bufs["__TEXT"],
        our_text["vmaddr"],
        our_seg_fileoffs,
        LINKEDIT_VA, le_vmsz, le_fo,
        our_k_symtab[0] + k_le_delta,
        our_k_symtab[2] + k_le_delta,
        k_le_delta=k_le_delta,
        set_in_cache=True,
    )

    # Patch each kept kext's Mach-O header inside its __TEXT segment buffer
    for k in kept_kexts:
        fo_map = {rec["orig_seg"]["name"]: rec["out_fileoff"] for rec in k["out_segs"]}
        text_rec = next(rec for rec in k["out_segs"] if rec["orig_seg"]["name"] == "__TEXT")
        k["out_text_fo"] = text_rec["out_fileoff"]
        rewrite_sub_macho_header(
            text_rec["data"],
            text_rec["vmaddr"],
            fo_map,
            LINKEDIT_VA, le_vmsz, le_fo,
            k["new_symoff"],
            k["new_stroff"],
            new_strsize=k["new_strsize"],
            va_delta=k.get("va_delta", 0),
            strip_chained_fixups=k.get("from_sys_kc", False),
            clear_dysymtab_indirect=k.get("from_sys_kc", False),
        )

    # Write each native kext's Mach-O header into its __TEXT segment buffer
    for nk in native_kexts:
        fo_map = {rec["seg_name"]: rec["out_fileoff"] for rec in nk.out_segs}
        text_rec = next(rec for rec in nk.out_segs if rec["seg_name"] == "__TEXT")
        nk.out_text_fo = text_rec["out_fileoff"]
        hdr_bytes = nk.build_macho_header(
            fo_map,
            LINKEDIT_VA, le_vmsz, le_fo,
            nk.new_symoff, nk.new_nsyms, nk.new_stroff, nk.new_strsize,
        )
        text_rec["data"][0:len(hdr_bytes)] = hdr_bytes

    # Extract LC_UNIXTHREAD from our_kernel to copy into outer MH_FILESET
    unixthread_lc = None
    off = 32
    for _ in range(struct.unpack_from("<I", our_k, 16)[0]):
        c, cs = struct.unpack_from("<II", our_k, off)
        if c == LC_UNIXTHREAD:
            unixthread_lc = our_k[off:off + cs]
        off += cs

    # Assemble outer MH_FILESET load commands
    cmds = bytearray()
    ncmds_out = 0

    def add_cmd(blob):
        nonlocal ncmds_out
        cmds.extend(blob)
        ncmds_out += 1

    # LC_UUID (deterministic digest from kernel + kept kexts + native kexts)
    h = hashlib.sha256(
        our_k[:4096]
        + "".join(keep_sorted).encode()
        + "".join(keep_sys_sorted).encode()
        + "".join(nk.id for nk in native_kexts).encode()
    ).digest()[:16]
    add_cmd(struct.pack("<II16s", LC_UUID, 24, h))
    if unixthread_lc:
        add_cmd(unixthread_lc)
    add_cmd(struct.pack("<IIII", LC_DYLD_CHAINED_FIXUPS, 16, cf_fo, len(cf_bytes)))

    for seg in outer_segs:
        sc = len(seg["sects"])
        cmdsize = 72 + sc * 80
        b = bytearray(struct.pack(
            "<II16sQQQQIIII",
            LC_SEGMENT_64, cmdsize,
            seg["name"].encode().ljust(16, b"\x00"),
            seg["vmaddr"], seg["vmsize"], seg["fileoff"], seg["filesize"],
            seg["maxprot"], seg["initprot"], sc, 0,
        ))
        for secn, segn, addr, sz, sfo, al, fl in seg["sects"]:
            b.extend(struct.pack(
                "<16s16sQQIIIIIIII",
                secn.encode().ljust(16, b"\x00"),
                segn.encode().ljust(16, b"\x00"),
                addr, sz, sfo, al, 0, 0, fl, 0, 0, 0,
            ))
        add_cmd(b)

    def add_fileset_entry(eid, vmaddr, fileoff):
        name_b = eid.encode() + b"\x00"
        cmdsize = align(32 + len(name_b), 8)
        b = struct.pack("<IIQQII", LC_FILESET_ENTRY, cmdsize, vmaddr, fileoff, 32, 0)
        b += name_b.ljust(cmdsize - 32, b"\x00")
        add_cmd(b)

    add_fileset_entry("com.apple.kernel", our_text["vmaddr"], our_seg_fileoffs["__TEXT"])
    for nk in native_kexts:
        add_fileset_entry(nk.id, nk.segs["__TEXT"]["vmaddr"], nk.out_text_fo)
    for k in kept_kexts:
        add_fileset_entry(k["id"], k["vm"], k["out_text_fo"])

    hdr = struct.pack(
        "<IIIIIIII",
        MH_MAGIC_64, CPU_TYPE_X86_64, CPU_SUBTYPE_X86_64_ALL,
        MH_FILESET, ncmds_out, len(cmds), 0, 0,
    )
    assert len(hdr) + len(cmds) <= KC_HDR_SIZE, f"MH_FILESET header overflow: {len(hdr) + len(cmds)}"
    outer_segs[0]["data"] = (hdr + cmds).ljust(KC_HDR_SIZE, b"\x00")

    # Write output file
    total_file_size = le_fo + le_vmsz
    out_buf = bytearray(total_file_size)
    for seg in outer_segs:
        fo = seg["fileoff"]
        d = seg["data"]
        out_buf[fo:fo + len(d)] = d

    out_path = Path(args.output)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(out_buf)
    print(
        f"x86-kclink: wrote {out_path} ({total_file_size // (1024 * 1024)} MiB, "
        f"{len(outer_segs)} segments, {len(kept_kexts) + len(native_kexts) + 1} fileset entries, "
        f"VM 0x{KC_BASE_VA:x}..0x{LINKEDIT_VA + le_vmsz:x})"
    )


if __name__ == "__main__":
    main()
