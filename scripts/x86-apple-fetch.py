#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Discover, download (with CNKL chunked SHA-256 verification), verify, and
extract Apple v2 Static TrustCaches from official Intel macOS InstallAssistant.pkg
releases using pure Python 3 stdlib.

Subcommands:
  list               List macOS InstallAssistant.pkg releases from Apple sucatalog
  download           Resumable chunk-verified download of InstallAssistant.pkg
  verify             Verify InstallAssistant.pkg against CNKL and/or inspect build metadata
  extract-trustcache Extract merged v2 Static TrustCache (over HTTP Range or local pkg)
"""

from __future__ import annotations

import argparse
import concurrent.futures
import gzip
import hashlib
import http.client
import importlib.util
import io
import json
import os
from pathlib import Path
import plistlib
import re
import struct
import sys
import threading
import time
import urllib.error
import urllib.request
import zipfile

CATALOG_URLS = {
    "public": (
        "https://swscan.apple.com/content/catalogs/others/"
        "index-26-15-14-13-12-10.16-10.15-10.14-10.13-10.12-10.11-10.10-10.9-"
        "mountainlion-lion-snowleopard-leopard.merged-1.sucatalog.gz"
    ),
    "seed": (
        "https://swscan.apple.com/content/catalogs/others/"
        "index-26seed-26-15-14-13-12-10.16-10.15-10.14-10.13-10.12-10.11-10.10-10.9-"
        "mountainlion-lion-snowleopard-leopard.merged-1.sucatalog.gz"
    ),
    "beta": (
        "https://swscan.apple.com/content/catalogs/others/"
        "index-26beta-26-15-14-13-12-10.16-10.15-10.14-10.13-10.12-10.11-10.10-10.9-"
        "mountainlion-lion-snowleopard-leopard.merged-1.sucatalog.gz"
    ),
}

APPLE_UA = "Software%20Update (unknown version) CFNetwork/1568.200.51 Darwin/24.1.0"
CNKL_MAGIC = b"CNKL"
CNKL_HEADER_FMT = "<4sIBBBBQQQ"
CNKL_HEADER_SIZE = struct.calcsize(CNKL_HEADER_FMT)  # 36 bytes
CNKL_ENTRY_FMT = "<I32s"
CNKL_ENTRY_SIZE = struct.calcsize(CNKL_ENTRY_FMT)    # 36 bytes

SCRIPT_DIR = Path(__file__).resolve().parent


def _load_mk_rootfs():
    for cand in (
        SCRIPT_DIR / "x86-mk-rootfs.py",
        SCRIPT_DIR.parent / "scripts/x86-mk-rootfs.py",
        Path("/usr/libexec/xnulinux/x86-mk-rootfs.py"),
    ):
        if cand.is_file():
            spec = importlib.util.spec_from_file_location("x86_mk_rootfs", cand)
            assert spec and spec.loader
            mod = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(mod)
            return mod
    raise RuntimeError("x86-apple-fetch: missing x86-mk-rootfs.py helper")


def _http_get(url: str, timeout: int = 30) -> bytes:
    last_err: Exception | None = None
    for attempt in range(4):
        try:
            req = urllib.request.Request(
                url,
                headers={"User-Agent": APPLE_UA, "Accept-Encoding": "identity"},
            )
            with urllib.request.urlopen(req, timeout=timeout) as resp:
                data = resp.read()
            if data[:2] == b"\x1f\x8b" and url.endswith(".gz"):
                return gzip.decompress(data)
            return data
        except (OSError, http.client.HTTPException, urllib.error.URLError) as exc:
            last_err = exc
            if attempt < 3:
                time.sleep(2 ** attempt)
    raise RuntimeError(f"failed to fetch {url}: {last_err}")


def _http_head_size(url: str, timeout: int = 30) -> int:
    req = urllib.request.Request(url, method="HEAD", headers={"User-Agent": APPLE_UA})
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            cl = resp.headers.get("Content-Length")
            if cl and cl.isdigit():
                return int(cl)
    except urllib.error.HTTPError:
        pass
    req = urllib.request.Request(
        url,
        headers={"User-Agent": APPLE_UA, "Range": "bytes=0-0", "Accept-Encoding": "identity"},
    )
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        cr = resp.headers.get("Content-Range", "")
        m = re.search(r"/(\d+)$", cr)
        if m:
            return int(m.group(1))
        cl = resp.headers.get("Content-Length")
        if cl and cl.isdigit():
            return int(cl)
    raise RuntimeError(f"cannot determine Content-Length for {url}")


def _http_fetch_range(url: str, start: int, end_inclusive: int, timeout: int = 120) -> bytes:
    want_len = end_inclusive - start + 1
    last_err: Exception | None = None
    for attempt in range(5):
        try:
            req = urllib.request.Request(
                url,
                headers={
                    "User-Agent": APPLE_UA,
                    "Range": f"bytes={start}-{end_inclusive}",
                    "Accept-Encoding": "identity",
                },
            )
            with urllib.request.urlopen(req, timeout=timeout) as resp:
                if resp.status not in (200, 206):
                    raise RuntimeError(f"HTTP {resp.status} for byte range {start}-{end_inclusive}")
                if resp.status == 200 and start != 0:
                    raise RuntimeError(f"{url}: server ignored Range header (returned 200)")
                data = resp.read(want_len) if resp.status == 200 else resp.read()
            if len(data) == want_len:
                return data
            last_err = RuntimeError(f"short range read ({len(data)} != {want_len})")
        except (OSError, http.client.HTTPException, urllib.error.URLError, RuntimeError) as exc:
            last_err = exc
        if attempt < 4:
            time.sleep(min(16, 2 ** attempt))
    raise RuntimeError(f"{url}: failed reading bytes {start}-{end_inclusive}: {last_err}")


class RemoteRangeReader(io.RawIOBase):
    """Seekable read-only file backed by HTTP Range requests + 256 KiB block cache."""

    BLOCK = 1 << 18   # 256 KiB
    PIECE = 4 << 20   # 4 MiB

    def __init__(self, url: str) -> None:
        self.url = url
        self.size = _http_head_size(url)
        self.pos = 0
        self.cache: dict[int, bytes] = {}
        self.bytes_fetched = 0

    def readable(self) -> bool:
        return True

    def seekable(self) -> bool:
        return True

    def tell(self) -> int:
        return self.pos

    def seek(self, offset: int, whence: int = io.SEEK_SET) -> int:
        if whence == io.SEEK_SET:
            self.pos = offset
        elif whence == io.SEEK_CUR:
            self.pos += offset
        elif whence == io.SEEK_END:
            self.pos = self.size + offset
        else:
            raise ValueError(f"invalid whence {whence}")
        self.pos = max(0, min(self.pos, self.size))
        return self.pos

    def read(self, n: int = -1) -> bytes:
        if n < 0:
            n = self.size - self.pos
        n = max(0, min(n, self.size - self.pos))
        if n == 0:
            return b""
        out = bytearray()
        if n > self.BLOCK:
            while len(out) < n:
                k = min(self.PIECE, n - len(out))
                chunk = _http_fetch_range(self.url, self.pos, self.pos + k - 1)
                self.bytes_fetched += len(chunk)
                out.extend(chunk)
                self.pos += k
            return bytes(out)
        while len(out) < n:
            blk_idx = self.pos // self.BLOCK
            if blk_idx not in self.cache:
                s = blk_idx * self.BLOCK
                e = min((blk_idx + 1) * self.BLOCK, self.size) - 1
                data = _http_fetch_range(self.url, s, e)
                self.bytes_fetched += len(data)
                self.cache[blk_idx] = data
                if len(self.cache) > 256:
                    self.cache.pop(next(iter(self.cache)))
            blk = self.cache[blk_idx]
            off = self.pos % self.BLOCK
            take = min(n - len(out), len(blk) - off)
            out.extend(blk[off : off + take])
            self.pos += take
        return bytes(out)

    def readinto(self, buf) -> int:
        mv = memoryview(buf)
        data = self.read(len(mv))
        mv[: len(data)] = data
        return len(data)


def parse_cnkl(data: bytes) -> list[tuple[int, bytes]]:
    """Parse Apple CNKL integrityDataV1 chunk table -> [(chunk_len, sha256_bytes), ...]."""
    if len(data) < CNKL_HEADER_SIZE:
        raise ValueError(f"CNKL payload too small ({len(data)} bytes)")
    magic, hdr_sz, ver, chunk_method, _sig_method, _unused, count, chunk_off, sig_off = (
        struct.unpack_from(CNKL_HEADER_FMT, data, 0)
    )
    if magic != CNKL_MAGIC:
        raise ValueError(f"unexpected integrity magic {magic!r} (expected b'CNKL')")
    if hdr_sz != CNKL_HEADER_SIZE or ver != 1:
        raise ValueError(f"unsupported CNKL header (size={hdr_sz}, version={ver})")
    if chunk_method != 1:
        raise ValueError(f"unsupported CNKL chunk_method={chunk_method} (expected 1 = SHA-256)")
    expected_end = chunk_off + count * CNKL_ENTRY_SIZE
    if chunk_off < CNKL_HEADER_SIZE or expected_end > len(data) or sig_off < expected_end:
        raise ValueError(
            f"corrupt CNKL offsets (chunk_off={chunk_off}, count={count}, sig_off={sig_off}, len={len(data)})"
        )
    chunks: list[tuple[int, bytes]] = []
    for idx in range(count):
        clen, digest = struct.unpack_from(CNKL_ENTRY_FMT, data, chunk_off + idx * CNKL_ENTRY_SIZE)
        if clen == 0:
            raise ValueError(f"invalid zero-length CNKL chunk at index {idx}")
        chunks.append((clen, digest))
    return chunks


def _parse_dist_version_build(dist_xml: str) -> tuple[str, str]:
    m_v = re.search(r"<key>VERSION</key>\s*<string>([^<]+)</string>", dist_xml)
    m_b = re.search(r"<key>BUILD</key>\s*<string>([^<]+)</string>", dist_xml)
    ver = m_v.group(1).strip() if m_v else ""
    bld = m_b.group(1).strip() if m_b else ""
    return ver, bld


def _version_sort_key(ver: str) -> tuple[int, ...]:
    nums = []
    for tok in re.split(r"[^0-9]+", ver):
        if tok:
            nums.append(int(tok))
    return tuple(nums)


def fetch_catalog_products(
    catalog_names: list[str] | None = None,
    catalog_url: str | None = None,
    major_prefix: str = "26",
) -> list[dict]:
    """Query Apple sucatalog(s) for InstallAssistant.pkg macOS installers."""
    urls: list[tuple[str, str]] = []
    if catalog_url:
        urls.append(("custom", catalog_url))
    else:
        names = catalog_names or ["public"]
        for name in names:
            if name not in CATALOG_URLS:
                raise ValueError(f"unknown catalog '{name}' (expected public, seed, beta)")
            urls.append((name, CATALOG_URLS[name]))

    seen_by_key: dict[tuple[str, str], dict] = {}
    for cname, curl in urls:
        raw = _http_get(curl, timeout=45)
        if raw[:2] == b"\x1f\x8b":
            raw = gzip.decompress(raw)
        pl = plistlib.loads(raw)
        prods = pl.get("Products") or {}
        for pid, pdata in prods.items():
            emi = pdata.get("ExtendedMetaInfo") or {}
            if "InstallAssistantPackageIdentifiers" not in emi:
                continue
            pkgs = [p for p in (pdata.get("Packages") or []) if p.get("URL", "").endswith("InstallAssistant.pkg")]
            if not pkgs:
                continue
            pkg = pkgs[0]
            dists = pdata.get("Distributions") or {}
            dist_url = dists.get("English") or dists.get("en") or (next(iter(dists.values())) if dists else "")
            ver = str(pdata.get("ProductVersion") or "")
            bld = str(pdata.get("Build") or "")
            if dist_url and (not ver or not bld):
                try:
                    dtxt = _http_get(dist_url, timeout=20).decode("utf-8", errors="replace")
                    d_ver, d_bld = _parse_dist_version_build(dtxt)
                    ver = ver or d_ver
                    bld = bld or d_bld
                except Exception:
                    continue
            if major_prefix and not ver.startswith(major_prefix):
                continue
            key = (pid, bld)
            if key not in seen_by_key:
                seen_by_key[key] = {
                    "product_id": pid,
                    "version": ver,
                    "build": bld,
                    "size": int(pkg.get("Size") or 0),
                    "url": pkg["URL"],
                    "integrity_url": pkg.get("IntegrityDataURL") or "",
                    "catalog": cname,
                    "post_date": str(pdata.get("PostDate") or ""),
                }

    items = list(seen_by_key.values())
    items.sort(key=lambda x: (_version_sort_key(x["version"]), x["build"], x["product_id"]))
    return items


def _read_kit_defaults(kit_path: Path | None) -> dict:
    if not kit_path:
        return {}
    p = kit_path / "kit.json" if kit_path.is_dir() else kit_path
    if not p.is_file():
        raise RuntimeError(f"kit.json not found: {p}")
    return json.loads(p.read_text())


def _resolve_target(args: argparse.Namespace) -> tuple[str, str, int, str, str]:
    kit_data = _read_kit_defaults(Path(args.kit)) if getattr(args, "kit", None) else {}
    want_build = getattr(args, "build", None) or kit_data.get("macos_build") or ""
    want_ver = getattr(args, "version", None) or ("" if want_build else kit_data.get("macos_version") or "")
    want_major = getattr(args, "major", None) or ""
    explicit_url = getattr(args, "url", None) or ""
    explicit_int = getattr(args, "integrity_url", None) or ""

    if explicit_url:
        return explicit_url, explicit_int, 0, want_ver, want_build

    cat_arg = getattr(args, "catalog", "public")
    cat_names = ["public", "seed", "beta"] if cat_arg == "all" else [cat_arg]
    cat_url = getattr(args, "catalog_url", None)

    major_prefix = ""
    if want_major and want_major != "all":
        major_prefix = want_major
    elif not want_build and not want_ver:
        major_prefix = "26"

    products: list[dict] = []
    try:
        products = fetch_catalog_products(
            catalog_names=cat_names,
            catalog_url=cat_url,
            major_prefix=major_prefix,
        )
    except Exception as exc:
        if not kit_data.get("pkg_url"):
            raise RuntimeError(f"failed to query Apple software update catalog: {exc}") from exc

    matched: list[dict] = []
    for item in products:
        if want_build and item["build"] == want_build:
            matched.append(item)
        elif want_ver and not want_build and item["version"] == want_ver:
            matched.append(item)
    if not matched and not want_build and not want_ver and products:
        matched = [products[-1]]

    if matched:
        chosen = matched[-1]
        return (
            chosen["url"],
            chosen["integrity_url"],
            chosen["size"],
            chosen["version"],
            chosen["build"],
        )

    # Catalog might have rotated past the kit's pinned build while CDN URL remains live.
    if kit_data.get("pkg_url") and (not want_build or want_build == kit_data.get("macos_build")):
        return (
            kit_data["pkg_url"],
            kit_data.get("pkg_integrity_url") or "",
            int(kit_data.get("pkg_size") or 0),
            str(kit_data.get("macos_version") or want_ver),
            str(kit_data.get("macos_build") or want_build),
        )

    avail = ", ".join(f"{p['version']}({p['build']})" for p in products) or "none"
    raise RuntimeError(
        f"no InstallAssistant.pkg matching build={want_build!r} version={want_ver!r} (available: {avail})"
    )


def _verify_file_cnkl(pkg_path: Path, chunks: list[tuple[int, bytes]], quiet: bool = False) -> list[bool]:
    """Verify existing file chunk-by-chunk against CNKL digests."""
    total_size = sum(clen for clen, _ in chunks)
    good = [False] * len(chunks)
    if not pkg_path.is_file():
        return good
    fsize = pkg_path.stat().st_size
    offset = 0
    with pkg_path.open("rb") as fh:
        for idx, (clen, want_sha) in enumerate(chunks):
            if offset + clen > fsize:
                break
            fh.seek(offset)
            h = hashlib.sha256()
            rem = clen
            while rem > 0:
                buf = fh.read(min(rem, 1 << 20))
                if not buf:
                    break
                h.update(buf)
                rem -= len(buf)
            if rem == 0 and h.digest() == want_sha:
                good[idx] = True
            offset += clen
    if not quiet:
        ok_cnt = sum(1 for g in good if g)
        if fsize == total_size and ok_cnt == len(chunks):
            print(f"x86-apple-fetch: verified {pkg_path} ({len(chunks)} chunks, {total_size} bytes)")
        elif ok_cnt > 0:
            print(f"x86-apple-fetch: resuming {pkg_path} ({ok_cnt}/{len(chunks)} chunks already verified)")
    return good


def cmd_list(args: argparse.Namespace) -> int:
    cat_names = ["public", "seed", "beta"] if args.catalog == "all" else [args.catalog]
    major = "" if args.major in ("", "all") else args.major
    items = fetch_catalog_products(
        catalog_names=cat_names,
        catalog_url=args.catalog_url,
        major_prefix=major,
    )
    if args.json:
        print(json.dumps(items, indent=2))
        return 0
    if not items:
        print("No matching InstallAssistant.pkg products found.")
        return 1
    print(f"{'PID':<12} {'VERSION':<10} {'BUILD':<10} {'SIZE (GiB)':>10}  {'CATALOG':<8} URL")
    for p in items:
        gib = p["size"] / (1 << 30)
        print(f"{p['product_id']:<12} {p['version']:<10} {p['build']:<10} {gib:10.2f}  {p['catalog']:<8} {p['url']}")
    return 0


def cmd_download(args: argparse.Namespace) -> int:
    out_path = Path(args.out).resolve()
    out_path.parent.mkdir(parents=True, exist_ok=True)
    url, integrity_url, expected_size, ver, bld = _resolve_target(args)
    label = f"{ver} ({bld})" if (ver or bld) else url
    print(f"=== Resolving Apple InstallAssistant.pkg: {label} ===")
    print(f"  URL: {url}")

    if integrity_url:
        cnkl_raw = _http_get(integrity_url, timeout=30)
        chunks = parse_cnkl(cnkl_raw)
        total_size = sum(clen for clen, _ in chunks)
        if expected_size and total_size != expected_size:
            raise RuntimeError(f"CNKL size {total_size} != catalog size {expected_size}")

        if out_path.is_file() and out_path.stat().st_size == total_size:
            if all(_verify_file_cnkl(out_path, chunks)):
                return 0

        part_path = out_path.with_name(out_path.name + ".part")
        if not part_path.exists() and out_path.is_file():
            os.replace(out_path, part_path)

        good = _verify_file_cnkl(part_path, chunks)
        need_bytes = sum(chunks[i][0] for i, ok in enumerate(good) if not ok)
        print(f"  Total: {total_size / (1 << 30):.2f} GiB across {len(chunks)} CNKL chunks (remaining: {need_bytes / (1 << 30):.2f} GiB)")

        mode = "r+b" if part_path.is_file() else "w+b"
        jobs = max(1, int(getattr(args, "jobs", 8) or 1))
        pending: list[tuple[int, int, int, bytes]] = []
        offset = 0
        for idx, (clen, want_sha) in enumerate(chunks):
            if not good[idx]:
                pending.append((idx, offset, clen, want_sha))
            offset += clen

        with part_path.open(mode) as fh:
            fh.truncate(total_size)
            fd = fh.fileno()
            done_bytes = total_size - need_bytes
            done_chunks = len(chunks) - len(pending)
            last_report = time.monotonic()
            report_lock = threading.Lock()

            def _fetch_one(item: tuple[int, int, int, bytes]) -> int:
                idx, off, clen, want_sha = item
                data = _http_fetch_range(url, off, off + clen - 1)
                got_sha = hashlib.sha256(data).digest()
                if got_sha != want_sha:
                    raise RuntimeError(
                        f"chunk {idx} @ {off} SHA-256 mismatch: got {got_sha.hex()}, expected {want_sha.hex()}"
                    )
                written = 0
                mv = memoryview(data)
                while written < len(data):
                    n = os.pwrite(fd, mv[written:], off + written)
                    if n <= 0:
                        raise RuntimeError(f"short pwrite at {off + written}")
                    written += n
                return clen

            if jobs == 1 or len(pending) <= 1:
                for item in pending:
                    clen = _fetch_one(item)
                    done_bytes += clen
                    done_chunks += 1
                    now = time.monotonic()
                    if now - last_report >= 5.0 or done_chunks == len(chunks):
                        pct = (done_bytes * 100.0) / total_size
                        print(f"  [{done_chunks}/{len(chunks)}] {pct:5.1f}% ({done_bytes / (1 << 30):.2f}/{total_size / (1 << 30):.2f} GiB)", flush=True)
                        last_report = now
            else:
                with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
                    it = iter(pending)
                    in_flight: set[concurrent.futures.Future] = set()
                    for _ in range(min(jobs * 2, len(pending))):
                        in_flight.add(pool.submit(_fetch_one, next(it)))
                    while in_flight:
                        done_set, in_flight = concurrent.futures.wait(
                            in_flight, return_when=concurrent.futures.FIRST_COMPLETED
                        )
                        for fut in done_set:
                            clen = fut.result()
                            with report_lock:
                                done_bytes += clen
                                done_chunks += 1
                                now = time.monotonic()
                                if now - last_report >= 5.0 or done_chunks == len(chunks):
                                    pct = (done_bytes * 100.0) / total_size
                                    print(f"  [{done_chunks}/{len(chunks)}] {pct:5.1f}% ({done_bytes / (1 << 30):.2f}/{total_size / (1 << 30):.2f} GiB)", flush=True)
                                    last_report = now
                            nxt = next(it, None)
                            if nxt is not None:
                                in_flight.add(pool.submit(_fetch_one, nxt))
            fh.flush()
            os.fsync(fd)
        os.replace(part_path, out_path)
        print(f"=== Download verified and saved -> {out_path} ===")
        return 0

    # Fallback when no CNKL integrity file is available
    total_size = expected_size or _http_head_size(url)
    if out_path.is_file() and out_path.stat().st_size == total_size:
        print(f"x86-apple-fetch: {out_path} already exists with expected size {total_size}")
        return 0
    part_path = out_path.with_name(out_path.name + ".part")
    cur_pos = part_path.stat().st_size if part_path.is_file() else 0
    if cur_pos > total_size:
        cur_pos = 0
    piece = 8 << 20
    with part_path.open("r+b" if cur_pos else "w+b") as fh:
        fh.truncate(total_size)
        while cur_pos < total_size:
            end_inc = min(total_size - 1, cur_pos + piece - 1)
            data = _http_fetch_range(url, cur_pos, end_inc)
            fh.seek(cur_pos)
            fh.write(data)
            cur_pos += len(data)
        fh.flush()
        os.fsync(fh.fileno())
    os.replace(part_path, out_path)
    print(f"=== Downloaded {total_size} bytes -> {out_path} ===")
    return 0


def _inspect_pkg_metadata(pkg_path: Path) -> tuple[str, str]:
    mk = _load_mk_rootfs()
    dmg_base, dmg_len = mk.find_shared_support_in_xar(str(pkg_path))
    runs = mk.load_udif_hfs_runs(str(pkg_path), dmg_base, dmg_len)
    with mk.UdifPartitionSlice(str(pkg_path), dmg_base, runs) as part:
        zip_off, zip_sz, _zip_name = mk.find_update_zip_in_hfs(part)
    with mk.UdifPartitionSlice(str(pkg_path), dmg_base, runs, zip_off, zip_sz) as zslice:
        zf = zipfile.ZipFile(zslice)
        for cand in ("AssetData/Info.plist", "Info.plist"):
            if cand in zf.namelist():
                pl = plistlib.loads(zf.read(cand))
                mp = pl.get("MobileAssetProperties") or pl
                ver = str(mp.get("ProductVersion") or mp.get("OSVersion") or "")
                bld = str(mp.get("Build") or "")
                if ver or bld:
                    return ver, bld
    raise RuntimeError(f"{pkg_path}: could not locate Info.plist version/build inside update zip")


def cmd_verify(args: argparse.Namespace) -> int:
    pkg_path = Path(args.pkg).resolve()
    if not pkg_path.is_file():
        raise SystemExit(f"x86-apple-fetch: file not found: {pkg_path}")

    if args.integrity:
        if args.integrity.startswith(("http://", "https://")):
            cnkl_raw = _http_get(args.integrity, timeout=30)
        else:
            cnkl_raw = Path(args.integrity).read_bytes()
        chunks = parse_cnkl(cnkl_raw)
        total_size = sum(clen for clen, _ in chunks)
        if pkg_path.stat().st_size != total_size:
            raise SystemExit(
                f"x86-apple-fetch: size mismatch {pkg_path.stat().st_size} != CNKL {total_size}"
            )
        good = _verify_file_cnkl(pkg_path, chunks, quiet=True)
        bad = [i for i, ok in enumerate(good) if not ok]
        if bad:
            raise SystemExit(f"x86-apple-fetch: CNKL SHA-256 verification failed on chunk(s) {bad[:10]}")
        print(f"  CNKL SHA-256: OK ({len(chunks)} chunks, {total_size} bytes)")

    ver, bld = _inspect_pkg_metadata(pkg_path)
    print(f"  macOS InstallAssistant.pkg: {ver} ({bld})")
    if args.expect_build and bld != args.expect_build:
        raise SystemExit(f"x86-apple-fetch: build mismatch (got {bld}, expected {args.expect_build})")
    return 0


def cmd_extract_trustcache(args: argparse.Namespace) -> int:
    mk = _load_mk_rootfs()
    out_path = Path(args.out).resolve()
    out_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_path = out_path.with_name(out_path.name + ".tmp")

    if args.pkg.startswith(("http://", "https://")):
        src = RemoteRangeReader(args.pkg)
        close_src = True
    else:
        p = Path(args.pkg).resolve()
        if not p.is_file():
            raise SystemExit(f"x86-apple-fetch: file not found: {p}")
        src = p.open("rb")
        close_src = True

    try:
        dmg_base, dmg_len = mk.find_shared_support_in_xar(src)
        runs = mk.load_udif_hfs_runs(src, dmg_base, dmg_len)
        with mk.UdifPartitionSlice(src, dmg_base, runs) as part:
            zip_off, zip_sz, _zip_name = mk.find_update_zip_in_hfs(part)
        with mk.UdifPartitionSlice(src, dmg_base, runs, zip_off, zip_sz) as zslice:
            zf = zipfile.ZipFile(zslice)
            mk.build_merged_trustcache(zf, str(tmp_path))
        os.replace(tmp_path, out_path)
        if isinstance(src, RemoteRangeReader):
            print(f"x86-apple-fetch: extracted trustcache -> {out_path} (HTTP Range transferred {src.bytes_fetched / (1 << 20):.2f} MiB)")
        else:
            print(f"x86-apple-fetch: extracted trustcache -> {out_path}")
    finally:
        if close_src:
            src.close()
    return 0


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Apple sucatalog discovery, verified download, and trustcache extraction.")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_ls = sub.add_parser("list", help="List InstallAssistant.pkg releases from Apple sucatalog")
    p_ls.add_argument("--catalog", choices=("public", "seed", "beta", "all"), default="public")
    p_ls.add_argument("--catalog-url", default=None, help="Override sucatalog URL")
    p_ls.add_argument("--major", default="26", help="Filter OSVersion prefix (default: 26; pass 'all' for all)")
    p_ls.add_argument("--json", action="store_true", help="Emit JSON output")
    p_ls.set_defaults(func=cmd_list)

    p_dl = sub.add_parser("download", help="Download InstallAssistant.pkg with CNKL chunk verification")
    p_dl.add_argument("--build", default=None, help="Target macOS build (e.g. 25G342 or 24H241)")
    p_dl.add_argument("--version", default=None, help="Target macOS version (e.g. 26.7.3 or 15.8.3)")
    p_dl.add_argument("--major", default=None, help="Target macOS major version prefix (e.g. 26 or 15; picks latest)")
    p_dl.add_argument("--kit", default=None, help="Optional kit directory or kit.json for pinned build/URL")
    p_dl.add_argument("--url", default=None, help="Direct InstallAssistant.pkg URL override")
    p_dl.add_argument("--integrity-url", default=None, help="Optional CNKL integrityDataV1 URL")
    p_dl.add_argument("--catalog", choices=("public", "seed", "beta", "all"), default="all")
    p_dl.add_argument("--catalog-url", default=None, help="Override sucatalog URL")
    p_dl.add_argument("--jobs", type=int, default=8, help="Concurrent CNKL chunk downloads (default: 8)")
    p_dl.add_argument("--out", required=True, help="Output InstallAssistant.pkg path")
    p_dl.set_defaults(func=cmd_download)

    p_vf = sub.add_parser("verify", help="Verify local InstallAssistant.pkg (CNKL + xar/SharedSupport metadata)")
    p_vf.add_argument("--pkg", required=True, help="Path to InstallAssistant.pkg")
    p_vf.add_argument("--integrity", default=None, help="Path or URL to CNKL integrityDataV1")
    p_vf.add_argument("--expect-build", default=None, help="Fail unless Build matches")
    p_vf.set_defaults(func=cmd_verify)

    p_tc = sub.add_parser("extract-trustcache", help="Extract base v2 Static TrustCache from local or remote InstallAssistant.pkg")
    p_tc.add_argument("--pkg", required=True, help="Local InstallAssistant.pkg path or http(s) URL")
    p_tc.add_argument("--out", required=True, help="Output trustcache path")
    p_tc.set_defaults(func=cmd_extract_trustcache)

    args = ap.parse_args(argv)
    return int(args.func(args) or 0)


if __name__ == "__main__":
    raise SystemExit(main())
