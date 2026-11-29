#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Link an x86_64 MH_FILESET KernelCollection combining our locally built XNU
with kept Apple Intel kexts extracted from BootKernelExtensions.kc.

Usage:
    x86-kclink.py BASE_KC OUR_KERNEL OUTPUT [--keep BUNDLE_ID...]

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
import hashlib
import plistlib
import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

MH_MAGIC_64 = 0xfeedfacf
CPU_TYPE_X86_64 = 0x01000007
CPU_SUBTYPE_X86_64_ALL = 3
MH_FILESET = 12
MH_DYLIB_IN_CACHE = 0x80000000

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
LINKEDIT_VA = 0xffffff8003404000      # above all kept kexts

DEFAULT_KEEP = [
    "com.apple.kec.corecrypto",
    "com.apple.kec.pthread",
    "com.apple.security.AppleImage4",
    "com.apple.driver.AppleMobileFileIntegrity",
    "com.apple.security.sandbox",
    "com.apple.iokit.IOStorageFamily",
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


def patch_x86_code_refs(seg_buf, seg_vm, seg_sects, in_old_k, old_k_addrs, our_k_names):
    """Rewrite all RIP-relative x86_64 code refs targeting old_kernel to our_kernel."""
    patched = 0
    for sec in seg_sects:
        if not (sec["flags"] & 0x80000000) or sec["size"] == 0:
            continue
        sec_off = sec["addr"] - seg_vm
        sec_bytes = bytes(seg_buf[sec_off:sec_off + sec["size"]])
        with tempfile.NamedTemporaryFile() as tf:
            tf.write(sec_bytes)
            tf.flush()
            out = subprocess.check_output(
                ["objdump", "-D", "-b", "binary", "-m", "i386:x86-64",
                 f"--adjust-vma=0x{sec['addr']:x}", tf.name],
                text=True,
            )
        lines = out.splitlines()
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
            new_disp = new_tgt - next_ip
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
                             unified_le_fo, new_symoff, new_stroff, new_strsize=None, k_le_delta=None, set_in_cache=False):
    """Patch a kernel or kext Mach-O header inside its __TEXT segment buffer."""
    if set_in_cache:
        flags = struct.unpack_from("<I", seg_buf, 24)[0]
        struct.pack_into("<I", seg_buf, 24, flags | MH_DYLIB_IN_CACHE)
    ncmds = struct.unpack_from("<I", seg_buf, 16)[0]
    off = 32
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", seg_buf, off)
        if cmd == LC_SEGMENT_64:
            sn = bytes(seg_buf[off + 8:off + 24]).rstrip(b"\x00").decode()
            if sn == "__LINKEDIT":
                struct.pack_into("<QQQQ", seg_buf, off + 24,
                                 unified_le_vm, unified_le_sz, unified_le_fo, unified_le_sz)
            elif sn in new_fileoffs_by_name:
                old_fo = struct.unpack_from("<Q", seg_buf, off + 40)[0]
                new_fo = new_fileoffs_by_name[sn]
                delta = new_fo - old_fo
                struct.pack_into("<Q", seg_buf, off + 40, new_fo)
                nsects = struct.unpack_from("<I", seg_buf, off + 64)[0]
                for s in range(nsects):
                    so = off + 72 + s * 80
                    sfo = struct.unpack_from("<I", seg_buf, so + 48)[0]
                    if sfo != 0:
                        struct.pack_into("<I", seg_buf, so + 48, (sfo + delta) & 0xffffffff)
        elif cmd == LC_SYMTAB:
            struct.pack_into("<I", seg_buf, off + 8, new_symoff)
            struct.pack_into("<I", seg_buf, off + 16, new_stroff)
            if new_strsize is not None:
                struct.pack_into("<I", seg_buf, off + 20, new_strsize)
        elif cmd == LC_DYSYMTAB and k_le_delta is not None:
            # Shift non-zero offset fields in LC_DYSYMTAB (tocoff, modtaboff, extrefsymoff, indirectsymoff, extreloff, locreloff)
            for field_off in (32, 40, 48, 56, 64, 72):
                v = struct.unpack_from("<I", seg_buf, off + field_off)[0]
                if v != 0:
                    struct.pack_into("<I", seg_buf, off + field_off, v + k_le_delta)
        elif cmd in (LC_SEGMENT_SPLIT_INFO, LC_FUNCTION_STARTS, LC_DATA_IN_CODE) and k_le_delta is not None:
            v = struct.unpack_from("<I", seg_buf, off + 8)[0]
            if v != 0:
                struct.pack_into("<I", seg_buf, off + 8, v + k_le_delta)
        off += cmdsize


def main():
    ap = argparse.ArgumentParser(description="Build x86_64 MH_FILESET KernelCollection for xnulinux.")
    ap.add_argument("base_kc", help="Apple BootKernelExtensions.kc (x86_64 MH_FILESET)")
    ap.add_argument("our_kernel", help="Locally built xnu-12377 x86_64 kernel")
    ap.add_argument("output", help="Output MH_FILESET kernel collection path")
    ap.add_argument("--keep", nargs="*", default=DEFAULT_KEEP, help="Apple kext bundle IDs to keep")
    args = ap.parse_args()

    kc = Path(args.base_kc).read_bytes()
    our_k = Path(args.our_kernel).read_bytes()

    assert struct.unpack_from("<II", kc, 0) == (MH_MAGIC_64, CPU_TYPE_X86_64)
    assert struct.unpack_from("<I", kc, 12)[0] == MH_FILESET
    assert struct.unpack_from("<II", our_k, 0) == (MH_MAGIC_64, CPU_TYPE_X86_64)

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

    # Transitive dependency closure of kept kexts
    keep = set()
    stack = list(args.keep)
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
    print(f"x86-kclink: keeping {len(keep_sorted)} Apple x86_64 kexts (transitive closure)")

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
    kept_va_ranges = []
    for bid in keep_sorted:
        if bid not in entries:
            continue
        vm, fo = entries[bid]
        ksegs = [s for s in parse_segments(kc, fo) if s["name"] not in ("__LINKEDIT", "__LINKINFO") and s["vmsize"] > 0]
        _, _, ksym = parse_symtab(kc, fo)
        kept_kexts.append({"id": bid, "vm": vm, "fo": fo, "segs": ksegs, "symtab": ksym})
        for s in ksegs:
            kept_va_ranges.append((s["vmaddr"], s["vmaddr"] + s["vmsize"]))

    lowest_kext_va = min(a for a, _ in kept_va_ranges)
    highest_kext_va = max(b for _, b in kept_va_ranges)
    assert highest_kext_va <= LINKEDIT_VA, f"kext top 0x{highest_kext_va:x} exceeds LINKEDIT_VA"

    def in_kept_kext(va):
        return any(a <= va < b for a, b in kept_va_ranges)

    # Build filtered __PRELINK_INFO plist (keep all KPI/kernel resources + kept kexts)
    new_dicts = []
    for d in prelink_info["_PrelinkInfoDictionary"]:
        bid = d.get("CFBundleIdentifier", "")
        if d.get("OSKernelResource") or bid.startswith("com.apple.kpi.") or bid in keep:
            new_dicts.append(d)
    new_prelink = dict(prelink_info)
    new_prelink["_PrelinkInfoDictionary"] = new_dicts
    prelink_bytes = prelink_xml(new_prelink)
    prelink_vmsz = align(len(prelink_bytes), PAGE_SIZE)
    assert PRELINK_INFO_VA + prelink_vmsz <= lowest_kext_va, (
        f"__PRELINK_INFO (0x{prelink_vmsz:x}) overlaps lowest kext 0x{lowest_kext_va:x}"
    )
    prelink_padded = prelink_bytes.ljust(prelink_vmsz, b"\x00")
    print(f"x86-kclink: __PRELINK_INFO has {len(new_dicts)} dicts ({len(prelink_bytes)} bytes -> 0x{prelink_vmsz:x})")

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
                buf, s["vmaddr"], s["sects"], in_old_k, old_k_addrs, our_k_names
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
        symoff, nsyms, stroff, _ = k["symtab"]
        k_sym_fo = le_fo + len(le_buf)
        k_str = bytearray(b"\x00")
        k_str_map = {"": 0}
        nlists = bytearray()
        for i in range(nsyms):
            strx, ntype, nsect, ndesc, nval = struct.unpack_from("<IBBHQ", kc, symoff + i * 16)
            end = kc.index(b"\x00", stroff + strx)
            name = kc[stroff + strx:end].decode("utf-8", "replace")
            if name not in k_str_map:
                k_str_map[name] = len(k_str)
                k_str.extend(name.encode("utf-8") + b"\x00")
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
        )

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

    # LC_UUID (deterministic digest from kernel + kept kexts)
    h = hashlib.sha256(our_k[:4096] + "".join(keep_sorted).encode()).digest()[:16]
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
        f"{len(outer_segs)} segments, {len(kept_kexts) + 1} fileset entries, "
        f"VM 0x{KC_BASE_VA:x}..0x{LINKEDIT_VA + le_vmsz:x})"
    )


if __name__ == "__main__":
    main()
