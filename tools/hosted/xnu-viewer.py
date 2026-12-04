#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Live Linux desktop viewer for hosted macOS (fb_dump + seqlock -> GTK3, mouse/keys -> input_in).

Uses Cairo directly when python3-gi-cairo is installed, and automatically falls
back to GdkPixbuf + Gtk.Image so the viewer works on stock Debian/Ubuntu GTK3
installations without python3-gi-cairo.

Usage:
    tools/hosted/xnu-viewer.py [--fb /dev/shm/xnu-x86-fb.raw] [--input /var/tmp/xnu-x86-input]
                               [--width 1280] [--height 800] [--fps 30]
"""
import argparse
import mmap
import os
import struct
import sys

import gi

gi.require_version("Gdk", "3.0")
gi.require_version("Gtk", "3.0")
gi.require_version("GdkPixbuf", "2.0")
from gi.repository import Gdk, GdkPixbuf, GLib, Gtk  # noqa: E402

try:
    import cairo
    import gi._gi_cairo  # noqa: F401
    HAVE_GI_CAIRO = True
except ImportError:
    cairo = None
    HAVE_GI_CAIRO = False

EV_SYN, EV_KEY, EV_REL, EV_ABS = 0, 1, 2, 3
BTN_MAP = {1: 0x110, 2: 0x112, 3: 0x111}  # left, middle, right


class XnuViewer(Gtk.Window):
    def __init__(self, fb_path, input_path, width, height, fps):
        super().__init__(title=f"xnulinux macOS ({width}x{height})")
        self.fb_path = fb_path
        self.input_path = input_path
        self.fb_w = width
        self.fb_h = height
        self.fb_bytes = width * height * 4
        self.frame_buf = bytearray(self.fb_bytes)
        self.prev_frame = bytearray(self.fb_bytes)
        self.have_frame = False
        self.rgb_buf = None if HAVE_GI_CAIRO else bytearray(width * height * 3)
        self.last_raw = None
        self.surface = (
            cairo.ImageSurface.create_for_data(
                self.frame_buf, cairo.FORMAT_RGB24, width, height, width * 4
            )
            if HAVE_GI_CAIRO
            else None
        )
        self.last_seq = -1
        self.fb_fd = None
        self.fb_mm = None
        self.fb_mm_size = 0
        self.fb_ino = None
        self.in_fh = None
        self.in_warned = False

        self.set_default_size(width, height)
        event_mask = (
            Gdk.EventMask.POINTER_MOTION_MASK
            | Gdk.EventMask.BUTTON_PRESS_MASK
            | Gdk.EventMask.BUTTON_RELEASE_MASK
            | Gdk.EventMask.SCROLL_MASK
            | Gdk.EventMask.SMOOTH_SCROLL_MASK
            | Gdk.EventMask.KEY_PRESS_MASK
            | Gdk.EventMask.KEY_RELEASE_MASK
        )
        if HAVE_GI_CAIRO:
            self.area = Gtk.DrawingArea()
            self.area.connect("draw", self.on_draw)
            self.image = None
            target = self.area
        else:
            self.area = Gtk.EventBox()
            self.image = Gtk.Image()
            self.area.add(self.image)
            target = self.area

        target.set_can_focus(True)
        target.add_events(event_mask)
        target.connect("motion-notify-event", self.on_motion)
        target.connect("button-press-event", self.on_button)
        target.connect("button-release-event", self.on_button)
        target.connect("scroll-event", self.on_scroll)
        self.connect("key-press-event", self.on_key, 1)
        self.connect("key-release-event", self.on_key, 0)
        self.connect("destroy", self.on_destroy)
        self.add(target)

        self.open_input()
        self.poll_frame()
        GLib.timeout_add(max(10, int(1000 / max(1, fps))), self.poll_frame)

    def open_input(self):
        if not self.input_path:
            return
        try:
            self.in_fh = open(self.input_path, "ab", buffering=0)
        except OSError as exc:
            if not self.in_warned:
                self.in_warned = True
                print(f"xnu-viewer: input disabled ({self.input_path}: {exc})", file=sys.stderr)

    def send_ev(self, events):
        if not self.in_fh:
            return
        try:
            pkt = b"".join(struct.pack("<HHi", t, c, v) for t, c, v in events)
            pkt += struct.pack("<HHi", EV_SYN, 0, 0)
            self.in_fh.write(pkt)
        except OSError:
            pass

    def close_fb(self):
        if self.fb_mm is not None:
            self.fb_mm.close()
            self.fb_mm = None
        if self.fb_fd is not None:
            os.close(self.fb_fd)
            self.fb_fd = None
        self.fb_mm_size = 0
        self.fb_ino = None

    def ensure_fb(self):
        try:
            st = os.stat(self.fb_path)
        except OSError:
            return False
        if st.st_size < self.fb_bytes:
            return False
        if self.fb_mm is not None and self.fb_ino == st.st_ino and self.fb_mm_size == st.st_size:
            return True
        self.close_fb()
        try:
            fd = os.open(self.fb_path, os.O_RDONLY)
            mm = mmap.mmap(fd, st.st_size, access=mmap.ACCESS_READ)
        except OSError:
            return False
        self.fb_fd = fd
        self.fb_mm = mm
        self.fb_mm_size = st.st_size
        self.fb_ino = st.st_ino
        self.last_seq = -1
        self.last_raw = None
        return True

    def present_frame(self):
        if self.have_frame and self.frame_buf == self.prev_frame:
            return
        self.prev_frame[:] = self.frame_buf
        self.have_frame = True
        if HAVE_GI_CAIRO:
            self.surface.mark_dirty()
            self.area.queue_draw()
            return
        raw = bytes(self.frame_buf)
        if raw == self.last_raw:
            return
        self.last_raw = raw
        rgb = self.rgb_buf
        rgb[0::3] = raw[2::4]
        rgb[1::3] = raw[1::4]
        rgb[2::3] = raw[0::4]
        pb = GdkPixbuf.Pixbuf.new_from_bytes(
            GLib.Bytes.new(bytes(rgb)),
            GdkPixbuf.Colorspace.RGB,
            False,
            8,
            self.fb_w,
            self.fb_h,
            self.fb_w * 3,
        )
        alloc = self.area.get_allocation()
        if alloc.width > 1 and alloc.height > 1 and (alloc.width != self.fb_w or alloc.height != self.fb_h):
            pb = pb.scale_simple(alloc.width, alloc.height, GdkPixbuf.InterpType.BILINEAR)
        self.image.set_from_pixbuf(pb)

    def poll_frame(self):
        if not self.ensure_fb():
            return True
        has_seq = self.fb_mm_size >= self.fb_bytes + 8
        if has_seq:
            for _ in range(4):
                s1 = struct.unpack_from("<Q", self.fb_mm, self.fb_bytes)[0]
                if s1 & 1:
                    continue
                if s1 == self.last_seq:
                    return True
                self.frame_buf[:] = self.fb_mm[: self.fb_bytes]
                s2 = struct.unpack_from("<Q", self.fb_mm, self.fb_bytes)[0]
                if s1 == s2:
                    self.last_seq = s2
                    self.present_frame()
                    return True
            return True
        self.frame_buf[:] = self.fb_mm[: self.fb_bytes]
        self.present_frame()
        return True

    def scale_coords(self, x, y):
        alloc = self.area.get_allocation()
        aw = max(1, alloc.width)
        ah = max(1, alloc.height)
        sx = max(0.0, min(1.0, x / aw))
        sy = max(0.0, min(1.0, y / ah))
        return int(sx * 32767), int(sy * 32767)

    def on_draw(self, widget, cr):
        alloc = widget.get_allocation()
        cr.save()
        cr.set_operator(cairo.OPERATOR_SOURCE)
        if alloc.width != self.fb_w or alloc.height != self.fb_h:
            cr.scale(alloc.width / float(self.fb_w), alloc.height / float(self.fb_h))
            cr.set_source_surface(self.surface, 0, 0)
            cr.get_source().set_filter(cairo.FILTER_BILINEAR)
        else:
            cr.set_source_surface(self.surface, 0, 0)
            cr.get_source().set_filter(cairo.FILTER_NEAREST)
        cr.paint()
        cr.restore()
        return False

    def on_motion(self, _w, ev):
        ax, ay = self.scale_coords(ev.x, ev.y)
        self.send_ev([(EV_ABS, 0, ax), (EV_ABS, 1, ay)])
        return True

    def on_button(self, _w, ev):
        btn = BTN_MAP.get(ev.button)
        if btn is None:
            return False
        ax, ay = self.scale_coords(ev.x, ev.y)
        down = 1 if ev.type == Gdk.EventType.BUTTON_PRESS else 0
        self.send_ev([(EV_ABS, 0, ax), (EV_ABS, 1, ay), (EV_KEY, btn, down)])
        return True

    def on_scroll(self, _w, ev):
        if ev.direction == Gdk.ScrollDirection.UP:
            self.send_ev([(EV_REL, 8, 3)])
        elif ev.direction == Gdk.ScrollDirection.DOWN:
            self.send_ev([(EV_REL, 8, -3)])
        elif ev.direction == Gdk.ScrollDirection.SMOOTH:
            ok, dx, dy = ev.get_scroll_deltas()
            if ok and abs(dy) > 0.01:
                step = int(round(-dy * 3))
                if step == 0:
                    step = -1 if dy > 0 else 1
                self.send_ev([(EV_REL, 8, step)])
            if ok and abs(dx) > 0.01:
                step = int(round(dx * 3))
                if step == 0:
                    step = 1 if dx > 0 else -1
                self.send_ev([(EV_REL, 6, step)])
        return True

    def on_key(self, _w, ev, down):
        # On X11/Wayland evdev, hardware_keycode = Linux input-event-codes + 8.
        code = int(ev.hardware_keycode) - 8
        if 0 < code < 256:
            self.send_ev([(EV_KEY, code, down)])
        return True

    def on_destroy(self, _w):
        self.close_fb()
        if self.in_fh:
            self.in_fh.close()
            self.in_fh = None
        Gtk.main_quit()


def main():
    ap = argparse.ArgumentParser(description="Live GTK3 viewer for hosted macOS fb_dump + input_in")
    ap.add_argument("--fb", default="/dev/shm/xnu-x86-fb.raw")
    ap.add_argument("--input", default="/var/tmp/xnu-x86-input")
    ap.add_argument("--width", type=int, default=1280)
    ap.add_argument("--height", type=int, default=800)
    ap.add_argument("--fps", type=int, default=30)
    ap.add_argument("--fullscreen", action="store_true", help="start viewer fullscreen (ideal for Sunshine/Moonlight streaming)")
    args = ap.parse_args()

    win = XnuViewer(args.fb, args.input, args.width, args.height, args.fps)
    win.show_all()
    if args.fullscreen:
        win.fullscreen()
    Gtk.main()


if __name__ == "__main__":
    main()
