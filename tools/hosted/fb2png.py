#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Convert hosted macOS's framebuffer (/dev/xnu-fb zero-copy or fb_dump raw BGRA) to a PNG.

Usage:
    fb2png.py /dev/xnu-fb OUT.png
    fb2png.py DUMP WIDTH HEIGHT OUT.png
"""
import fcntl
import mmap
import os
import stat
import struct
import sys
import zlib

XNU_FB_INFO_FMT = "<8I2Q"
XNU_FB_INFO_SIZE = struct.calcsize(XNU_FB_INFO_FMT)
XNU_FB_GET_INFO = (2 << 30) | (XNU_FB_INFO_SIZE << 16) | (ord("F") << 8) | 1
XNU_FB_FLAG_ACTIVE = 1 << 0


def read_framebuffer(argv):
    if len(argv) == 3:
        src, out = argv[1], argv[2]
        st = os.stat(src)
        if not stat.S_ISCHR(st.st_mode):
            sys.exit(f"usage: {argv[0]} /dev/xnu-fb OUT.png  OR  {argv[0]} DUMP WIDTH HEIGHT OUT.png")
        fd = os.open(src, os.O_RDONLY | os.O_CLOEXEC)
        try:
            buf = bytearray(XNU_FB_INFO_SIZE)
            fcntl.ioctl(fd, XNU_FB_GET_INFO, buf, True)
            w, h, stride, _hz, _nw, _nh, _scale, flags, size, _seq = struct.unpack(XNU_FB_INFO_FMT, buf)
            if not (flags & XNU_FB_FLAG_ACTIVE) or w == 0 or h == 0 or stride < w * 4 or size < stride * h:
                sys.exit(f"{src}: framebuffer not active (flags=0x{flags:x}, {w}x{h}, stride={stride}, size={size})")
            with mmap.mmap(fd, size, access=mmap.ACCESS_READ) as mm:
                data = mm[: stride * h]
        finally:
            os.close(fd)
        return data, w, h, stride, out

    if len(argv) == 5:
        src, w, h, out = argv[1], int(argv[2]), int(argv[3]), argv[4]
        st = os.stat(src)
        if stat.S_ISCHR(st.st_mode):
            return read_framebuffer([argv[0], src, out])
        stride = w * 4
        with open(src, "rb") as fh:
            data = fh.read()
        if len(data) < stride * h:
            sys.exit(f"{src}: {len(data)} bytes, expected {stride * h}")
        return data, w, h, stride, out

    sys.exit(f"usage: {argv[0]} /dev/xnu-fb OUT.png  OR  {argv[0]} DUMP WIDTH HEIGHT OUT.png")


def chunk(tag, body):
    return struct.pack(">I", len(body)) + tag + body + struct.pack(">I", zlib.crc32(tag + body) & 0xFFFFFFFF)


def main():
    data, w, h, stride, out = read_framebuffer(sys.argv)
    rows = bytearray()
    row_bytes = w * 4
    for y in range(h):
        row = data[y * stride : y * stride + row_bytes]
        rgb = bytearray(w * 3)
        rgb[0::3] = row[2::4]  # R
        rgb[1::3] = row[1::4]  # G
        rgb[2::3] = row[0::4]  # B
        rows += b"\0" + rgb
    png = (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
        + chunk(b"IDAT", zlib.compress(bytes(rows), 6))
        + chunk(b"IEND", b"")
    )
    with open(out, "wb") as fh:
        fh.write(png)


if __name__ == "__main__":
    main()
