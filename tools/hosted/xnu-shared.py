#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Zero-dependency RFC 4918 WebDAV server for Linux <-> macOS Finder shared folders.

Serves a Linux host directory to hosted macOS's built-in WebDAV filesystem client
(com.apple.filesystems.webdav + /sbin/mount_webdav) over the local xnu0 interface
(default 10.77.0.1:8765), with full read/write, streaming Range GET, atomic PUT,
MKCOL, DELETE, MOVE, COPY, LOCK/UNLOCK (DAV Class 2 required by macOS for RW),
and statvfs quota reporting for Finder drag-and-drop.

Usage:
    python3 tools/hosted/xnu-shared.py --root /path/to/share [--bind 10.77.0.1] [--port 8765] [--ro]
"""
import argparse
import email.utils
import http.server
import os
import posixpath
import shutil
import socketserver
import stat
import sys
import tempfile
import threading
import time
import urllib.parse
import uuid
import xml.etree.ElementTree as ET
from datetime import datetime, timezone

CHUNK_SIZE = 256 * 1024


def fmt_http_date(ts: float) -> str:
    return email.utils.formatdate(ts, usegmt=True)


def fmt_iso_date(ts: float) -> str:
    return datetime.fromtimestamp(ts, tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def make_etag(st: os.stat_result) -> str:
    return f'"{st.st_ino:x}-{int(st.st_mtime_ns):x}-{st.st_size:x}"'


def xml_escape(s: str) -> str:
    return (
        s.replace("&", "&amp;")
        .replace("<", "&lt;")
        .replace(">", "&gt;")
        .replace('"', "&quot;")
    )


class LockTable:
    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._tokens: dict[str, tuple[str, float]] = {}

    def acquire(self, path: str, timeout: float = 3600.0) -> str:
        token = f"opaquelocktoken:{uuid.uuid4()}"
        with self._lock:
            now = time.monotonic()
            self._tokens = {k: v for k, v in self._tokens.items() if v[1] > now}
            self._tokens[token] = (path, now + timeout)
        return token

    def release(self, token: str) -> None:
        tok = token.strip().strip("<>")
        with self._lock:
            self._tokens.pop(tok, None)


class DavServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, addr, handler, root_dir: str, readonly: bool = False):
        self.root_dir = os.path.realpath(root_dir)
        self.readonly = readonly
        self.locks = LockTable()
        super().__init__(addr, handler)


class DavHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server: DavServer  # type: ignore[assignment]

    def log_message(self, fmt: str, *args) -> None:
        # Quiet by default unless XNU_SHARE_DEBUG=1
        if os.environ.get("XNU_SHARE_DEBUG") == "1":
            super().log_message(fmt, *args)

    def _resolve(self, raw_path: str) -> tuple[str | None, str]:
        parsed = urllib.parse.urlsplit(raw_path)
        unquoted = urllib.parse.unquote(parsed.path)
        norm = posixpath.normpath("/" + unquoted)
        rel = norm.lstrip("/")
        if rel == ".":
            rel = ""
        full = os.path.realpath(os.path.join(self.server.root_dir, rel))
        root = self.server.root_dir
        if full != root and not full.startswith(root + os.sep):
            return None, "/"
        return full, ("/" + rel) if rel else "/"

    def _send_empty(self, code: int, extra_headers: dict[str, str] | None = None) -> None:
        self.send_response(code)
        self.send_header("Content-Length", "0")
        if extra_headers:
            for k, v in extra_headers.items():
                self.send_header(k, v)
        self.end_headers()

    def _send_bytes(self, code: int, body: bytes, content_type: str, extra_headers: dict[str, str] | None = None) -> None:
        self.send_response(code)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        if extra_headers:
            for k, v in extra_headers.items():
                self.send_header(k, v)
        self.end_headers()
        self.wfile.write(body)

    def _drain_body(self) -> bytes:
        cl = self.headers.get("Content-Length")
        if cl:
            n = int(cl)
            return self.rfile.read(n) if n > 0 else b""
        if self.headers.get("Transfer-Encoding", "").lower() == "chunked":
            buf = bytearray()
            while True:
                line = self.rfile.readline().strip()
                if not line:
                    break
                sz = int(line.split(b";", 1)[0], 16)
                if sz == 0:
                    self.rfile.readline()
                    break
                buf.extend(self.rfile.read(sz))
                self.rfile.readline()
            return bytes(buf)
        return b""

    def _dav_headers(self) -> dict[str, str]:
        allow = "OPTIONS, GET, HEAD, PROPFIND"
        if not self.server.readonly:
            allow += ", PUT, DELETE, MKCOL, MOVE, COPY, PROPPATCH, LOCK, UNLOCK"
        return {
            "DAV": "1, 2",
            "MS-Author-Via": "DAV",
            "Allow": allow,
            "Accept-Ranges": "bytes",
        }

    def do_OPTIONS(self) -> None:
        self._drain_body()
        self._send_empty(200, self._dav_headers())

    def _prop_xml_entry(self, full: str, href_path: str, st: os.stat_result, is_root: bool) -> str:
        is_dir = stat.S_ISDIR(st.st_mode)
        enc_href = urllib.parse.quote(href_path, safe="/:@!$&'()*+,;=-._~")
        if is_dir and not enc_href.endswith("/"):
            enc_href += "/"
        name = os.path.basename(href_path.rstrip("/")) or "Linux"
        res_type = "<D:collection/>" if is_dir else ""
        size_xml = "" if is_dir else f"<D:getcontentlength>{st.st_size}</D:getcontentlength>"
        ctype_xml = "" if is_dir else "<D:getcontenttype>application/octet-stream</D:getcontenttype>"
        quota_xml = ""
        if is_root or is_dir:
            try:
                vfs = os.statvfs(full)
                avail = vfs.f_bavail * vfs.f_frsize
                used = max(0, (vfs.f_blocks - vfs.f_bfree) * vfs.f_frsize)
                quota_xml = (
                    f"<D:quota-available-bytes>{avail}</D:quota-available-bytes>"
                    f"<D:quota-used-bytes>{used}</D:quota-used-bytes>"
                )
            except OSError:
                pass
        lock_xml = (
            "<D:supportedlock><D:lockentry>"
            "<D:lockscope><D:exclusive/></D:lockscope>"
            "<D:locktype><D:write/></D:locktype>"
            "</D:lockentry></D:supportedlock>"
        )
        return (
            f"<D:response>"
            f"<D:href>{xml_escape(enc_href)}</D:href>"
            f"<D:propstat><D:prop>"
            f"<D:displayname>{xml_escape(name)}</D:displayname>"
            f"<D:resourcetype>{res_type}</D:resourcetype>"
            f"{size_xml}{ctype_xml}"
            f"<D:getlastmodified>{fmt_http_date(st.st_mtime)}</D:getlastmodified>"
            f"<D:creationdate>{fmt_iso_date(st.st_ctime)}</D:creationdate>"
            f"<D:getetag>{xml_escape(make_etag(st))}</D:getetag>"
            f"{quota_xml}{lock_xml}"
            f"</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat>"
            f"</D:response>"
        )

    def do_PROPFIND(self) -> None:
        self._drain_body()
        full, rel_href = self._resolve(self.path)
        if full is None:
            self._send_empty(403)
            return
        try:
            st = os.stat(full)
        except OSError:
            self._send_empty(404)
            return

        depth = self.headers.get("Depth", "1").strip().lower()
        entries = [self._prop_xml_entry(full, rel_href, st, is_root=(rel_href == "/"))]

        if stat.S_ISDIR(st.st_mode) and depth != "0":
            try:
                with os.scandir(full) as it:
                    for de in it:
                        try:
                            cst = de.stat(follow_symlinks=True)
                        except OSError:
                            continue
                        if not (stat.S_ISREG(cst.st_mode) or stat.S_ISDIR(cst.st_mode)):
                            continue
                        child_href = posixpath.join(rel_href, de.name)
                        entries.append(self._prop_xml_entry(de.path, child_href, cst, is_root=False))
            except OSError:
                pass

        body = (
            '<?xml version="1.0" encoding="utf-8"?>'
            '<D:multistatus xmlns:D="DAV:">'
            + "".join(entries)
            + "</D:multistatus>"
        ).encode("utf-8")
        self._send_bytes(207, body, 'application/xml; charset="utf-8"')

    def do_PROPPATCH(self) -> None:
        self._drain_body()
        if self.server.readonly:
            self._send_empty(403)
            return
        full, rel_href = self._resolve(self.path)
        if full is None:
            self._send_empty(403)
            return
        if not os.path.exists(full):
            self._send_empty(404)
            return
        enc_href = urllib.parse.quote(rel_href, safe="/:@!$&'()*+,;=-._~")
        body = (
            '<?xml version="1.0" encoding="utf-8"?>'
            f'<D:multistatus xmlns:D="DAV:"><D:response>'
            f"<D:href>{xml_escape(enc_href)}</D:href>"
            f"<D:propstat><D:prop/><D:status>HTTP/1.1 200 OK</D:status></D:propstat>"
            f"</D:response></D:multistatus>"
        ).encode("utf-8")
        self._send_bytes(207, body, 'application/xml; charset="utf-8"')

    def _serve_get_or_head(self, send_body: bool) -> None:
        full, _ = self._resolve(self.path)
        if full is None:
            self._send_empty(403)
            return
        try:
            st = os.stat(full)
        except OSError:
            self._send_empty(404)
            return
        if stat.S_ISDIR(st.st_mode):
            self._send_empty(200, {"Content-Type": "text/plain", "ETag": make_etag(st)})
            return
        if not stat.S_ISREG(st.st_mode):
            self._send_empty(403)
            return

        size = st.st_size
        start = 0
        end = size - 1
        code = 200
        rng = self.headers.get("Range")
        if rng and rng.startswith("bytes="):
            spec = rng[6:].split(",", 1)[0].strip()
            a, _, b = spec.partition("-")
            try:
                if a == "":
                    suffix = int(b)
                    start = max(0, size - suffix)
                    end = size - 1
                else:
                    start = int(a)
                    end = int(b) if b else (size - 1)
                if start >= size or start > end:
                    self._send_empty(416, {"Content-Range": f"bytes */{size}"})
                    return
                end = min(end, size - 1)
                code = 206
            except ValueError:
                pass

        length = max(0, end - start + 1) if size > 0 else 0
        self.send_response(code)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Content-Length", str(length))
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Last-Modified", fmt_http_date(st.st_mtime))
        self.send_header("ETag", make_etag(st))
        if code == 206:
            self.send_header("Content-Range", f"bytes {start}-{end}/{size}")
        self.end_headers()

        if send_body and length > 0:
            with open(full, "rb") as fh:
                fh.seek(start)
                rem = length
                while rem > 0:
                    chunk = fh.read(min(rem, CHUNK_SIZE))
                    if not chunk:
                        break
                    self.wfile.write(chunk)
                    rem -= len(chunk)

    def do_GET(self) -> None:
        self._serve_get_or_head(True)

    def do_HEAD(self) -> None:
        self._serve_get_or_head(False)

    def do_PUT(self) -> None:
        if self.server.readonly:
            self._drain_body()
            self._send_empty(403)
            return
        full, _ = self._resolve(self.path)
        if full is None:
            self._drain_body()
            self._send_empty(403)
            return
        parent = os.path.dirname(full)
        if not os.path.isdir(parent):
            self._drain_body()
            self._send_empty(409)
            return
        if os.path.isdir(full):
            self._drain_body()
            self._send_empty(405)
            return

        if self.headers.get("Expect", "").lower() == "100-continue":
            self.send_response_only(100)
            self.end_headers()

        existed = os.path.exists(full)
        cl = self.headers.get("Content-Length")
        chunked = self.headers.get("Transfer-Encoding", "").lower() == "chunked"

        tmp_fd, tmp_path = tempfile.mkstemp(prefix=".xnu-dav-", dir=parent)
        try:
            with os.fdopen(tmp_fd, "wb") as out:
                if chunked:
                    while True:
                        line = self.rfile.readline().strip()
                        if not line:
                            break
                        sz = int(line.split(b";", 1)[0], 16)
                        if sz == 0:
                            self.rfile.readline()
                            break
                        rem = sz
                        while rem > 0:
                            d = self.rfile.read(min(rem, CHUNK_SIZE))
                            if not d:
                                break
                            out.write(d)
                            rem -= len(d)
                        self.rfile.readline()
                elif cl is not None:
                    rem = int(cl)
                    while rem > 0:
                        d = self.rfile.read(min(rem, CHUNK_SIZE))
                        if not d:
                            break
                        out.write(d)
                        rem -= len(d)
            os.chmod(tmp_path, 0o644)
            os.replace(tmp_path, full)
        except OSError:
            try:
                os.unlink(tmp_path)
            except OSError:
                pass
            self._send_empty(500)
            return

        st = os.stat(full)
        self._send_empty(204 if existed else 201, {"ETag": make_etag(st)})

    def do_MKCOL(self) -> None:
        body = self._drain_body()
        if self.server.readonly:
            self._send_empty(403)
            return
        if body:
            self._send_empty(415)
            return
        full, _ = self._resolve(self.path)
        if full is None:
            self._send_empty(403)
            return
        if os.path.exists(full):
            self._send_empty(405)
            return
        if not os.path.isdir(os.path.dirname(full)):
            self._send_empty(409)
            return
        try:
            os.mkdir(full, 0o755)
        except OSError:
            self._send_empty(500)
            return
        self._send_empty(201)

    def do_DELETE(self) -> None:
        self._drain_body()
        if self.server.readonly:
            self._send_empty(403)
            return
        full, _ = self._resolve(self.path)
        if full is None or full == self.server.root_dir:
            self._send_empty(403)
            return
        if not os.path.exists(full) and not os.path.islink(full):
            self._send_empty(404)
            return
        try:
            if os.path.isdir(full) and not os.path.islink(full):
                shutil.rmtree(full)
            else:
                os.unlink(full)
        except OSError:
            self._send_empty(500)
            return
        self._send_empty(204)

    def _move_or_copy(self, is_move: bool) -> None:
        self._drain_body()
        if self.server.readonly:
            self._send_empty(403)
            return
        src, _ = self._resolve(self.path)
        dest_hdr = self.headers.get("Destination")
        if src is None or not dest_hdr:
            self._send_empty(400)
            return
        dst, _ = self._resolve(dest_hdr)
        if dst is None or src == self.server.root_dir or dst == self.server.root_dir:
            self._send_empty(403)
            return
        if not os.path.exists(src):
            self._send_empty(404)
            return
        if not os.path.isdir(os.path.dirname(dst)):
            self._send_empty(409)
            return
        overwrite = self.headers.get("Overwrite", "T").upper() != "F"
        existed = os.path.exists(dst)
        if existed and not overwrite:
            self._send_empty(412)
            return
        try:
            if existed:
                if os.path.isdir(dst) and not os.path.islink(dst):
                    shutil.rmtree(dst)
                else:
                    os.unlink(dst)
            if is_move:
                shutil.move(src, dst)
            else:
                if os.path.isdir(src):
                    shutil.copytree(src, dst)
                else:
                    shutil.copy2(src, dst)
        except OSError:
            self._send_empty(500)
            return
        self._send_empty(204 if existed else 201)

    def do_MOVE(self) -> None:
        self._move_or_copy(True)

    def do_COPY(self) -> None:
        self._move_or_copy(False)

    def do_LOCK(self) -> None:
        body = self._drain_body()
        if self.server.readonly:
            self._send_empty(403)
            return
        full, rel_href = self._resolve(self.path)
        if full is None:
            self._send_empty(403)
            return
        owner = "xnulinux"
        if body:
            try:
                root = ET.fromstring(body)
                for el in root.iter():
                    if el.tag.endswith("owner") and el.text:
                        owner = el.text.strip()
                        break
            except ET.ParseError:
                pass
        # RFC 4918: LOCK on non-existent resource creates an empty file
        if not os.path.exists(full) and os.path.isdir(os.path.dirname(full)):
            try:
                with open(full, "wb"):
                    pass
            except OSError:
                pass
        token = self.server.locks.acquire(rel_href)
        xml_body = (
            '<?xml version="1.0" encoding="utf-8"?>'
            '<D:prop xmlns:D="DAV:"><D:lockdiscovery><D:activelock>'
            "<D:locktype><D:write/></D:locktype>"
            "<D:lockscope><D:exclusive/></D:lockscope>"
            "<D:depth>0</D:depth>"
            f"<D:owner>{xml_escape(owner)}</D:owner>"
            "<D:timeout>Second-3600</D:timeout>"
            f"<D:locktoken><D:href>{xml_escape(token)}</D:href></D:locktoken>"
            "</D:activelock></D:lockdiscovery></D:prop>"
        ).encode("utf-8")
        self._send_bytes(200, xml_body, 'application/xml; charset="utf-8"', {"Lock-Token": f"<{token}>"})

    def do_UNLOCK(self) -> None:
        self._drain_body()
        tok = self.headers.get("Lock-Token", "")
        if tok:
            self.server.locks.release(tok)
        self._send_empty(204)


def main() -> None:
    ap = argparse.ArgumentParser(description="Zero-dependency WebDAV shared folder server for xnulinux.")
    ap.add_argument("--root", required=True, help="Linux directory to expose to macOS Finder")
    ap.add_argument("--bind", default="10.77.0.1", help="Host IP to bind (default: 10.77.0.1 on xnu0)")
    ap.add_argument("--port", type=int, default=8765, help="TCP port (default: 8765)")
    ap.add_argument("--ro", action="store_true", help="Serve directory read-only")
    args = ap.parse_args()

    if not os.path.isdir(args.root):
        sys.exit(f"xnu-shared: directory not found: {args.root}")

    srv = DavServer((args.bind, args.port), DavHandler, args.root, readonly=args.ro)
    print(f"xnu-shared: serving {os.path.realpath(args.root)} on http://{args.bind}:{args.port}/ (ro={int(args.ro)})", flush=True)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        srv.server_close()


if __name__ == "__main__":
    main()
