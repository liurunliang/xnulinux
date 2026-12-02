#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Unit tests for tools/hosted/xnu-shared.py RFC 4918 WebDAV server."""
import http.client
import importlib.util
import tempfile
import threading
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def load_shared():
    spec = importlib.util.spec_from_file_location("xnu_shared", str(ROOT / "tools/hosted/xnu-shared.py"))
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class TestXnuSharedWebDAV(unittest.TestCase):
    def setUp(self):
        self.mod = load_shared()
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        (self.root / "hello.txt").write_bytes(b"0123456789abcdef")
        self.srv = self.mod.DavServer(("127.0.0.1", 0), self.mod.DavHandler, str(self.root), readonly=False)
        self.port = self.srv.server_address[1]
        self.th = threading.Thread(target=self.srv.serve_forever, daemon=True)
        self.th.start()

    def tearDown(self):
        self.srv.shutdown()
        self.srv.server_close()
        self.th.join(timeout=2)
        self.tmp.cleanup()

    def req(self, method: str, path: str, body: bytes | None = None, headers: dict[str, str] | None = None):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=5)
        try:
            conn.request(method, path, body=body, headers=headers or {})
            resp = conn.getresponse()
            data = resp.read()
            return resp.status, dict(resp.getheaders()), data
        finally:
            conn.close()

    def test_options_and_propfind_quota(self):
        code, hdrs, _ = self.req("OPTIONS", "/")
        self.assertEqual(code, 200)
        self.assertIn("2", hdrs.get("DAV", ""))

        code, _, body = self.req("PROPFIND", "/", headers={"Depth": "1"})
        self.assertEqual(code, 207)
        text = body.decode("utf-8")
        self.assertIn("hello.txt", text)
        self.assertIn("quota-available-bytes", text)

    def test_get_range_put_mkcol_move_copy_lock_delete(self):
        # Range GET
        code, hdrs, data = self.req("GET", "/hello.txt", headers={"Range": "bytes=4-9"})
        self.assertEqual(code, 206)
        self.assertEqual(data, b"456789")
        self.assertEqual(hdrs.get("Content-Range"), "bytes 4-9/16")

        # MKCOL + PUT + GET
        self.assertEqual(self.req("MKCOL", "/sub")[0], 201)
        self.assertEqual(self.req("PUT", "/sub/test.bin", body=b"abc123")[0], 201)
        self.assertEqual(self.req("GET", "/sub/test.bin")[2], b"abc123")

        # LOCK + UNLOCK
        code, hdrs, body = self.req("LOCK", "/sub/test.bin")
        self.assertEqual(code, 200)
        tok = hdrs.get("Lock-Token", "")
        self.assertIn("opaquelocktoken:", tok)
        self.assertEqual(self.req("UNLOCK", "/sub/test.bin", headers={"Lock-Token": tok})[0], 204)

        # COPY + MOVE + DELETE
        self.assertEqual(
            self.req("COPY", "/sub/test.bin", headers={"Destination": f"http://127.0.0.1:{self.port}/sub/copy.bin"})[0],
            201,
        )
        self.assertEqual(
            self.req("MOVE", "/sub/copy.bin", headers={"Destination": f"http://127.0.0.1:{self.port}/moved.bin"})[0],
            201,
        )
        self.assertEqual((self.root / "moved.bin").read_bytes(), b"abc123")
        self.assertEqual(self.req("DELETE", "/sub")[0], 204)
        self.assertFalse((self.root / "sub").exists())

    def test_path_traversal_blocked_and_readonly(self):
        # Path traversal cannot escape shared root
        code, _, _ = self.req("GET", "/../../etc/passwd")
        self.assertIn(code, (403, 404))

        # Read-only mode denies writes
        self.srv.readonly = True
        self.assertEqual(self.req("PUT", "/ro.txt", body=b"nope")[0], 403)
        self.assertEqual(self.req("DELETE", "/hello.txt")[0], 403)
        self.assertEqual(self.req("MKCOL", "/rodir")[0], 403)


if __name__ == "__main__":
    unittest.main()
