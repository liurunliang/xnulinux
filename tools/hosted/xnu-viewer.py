#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Live Linux desktop viewer for hosted macOS (/dev/xnu-fb zero-copy or fb_dump -> GTK3).

Auto-prefers /dev/xnu-fb direct mmap() + event-driven poll() wakeup (full 60-120 Hz
when DisplayPipe commits frames, zero CPU when idle, dynamic mode resize) and falls
back seamlessly to /dev/shm/xnu-x86-fb.raw + seqlock polling when /dev/xnu-fb is
unavailable or explicitly overridden.

Usage:
    tools/hosted/xnu-viewer.py [--fb /dev/xnu-fb|/dev/shm/xnu-x86-fb.raw]
                               [--input /dev/xnu-input|/var/tmp/xnu-x86-input]
                               [--width 1280] [--height 800] [--fps 60]
"""
import argparse
import fcntl
import mmap
import os
import stat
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
BTN_MAP = {
    1: 0x110,  # BTN_LEFT
    2: 0x112,  # BTN_MIDDLE
    3: 0x111,  # BTN_RIGHT
    8: 0x113,  # BTN_SIDE (back)
    9: 0x114,  # BTN_EXTRA (forward)
}

XNU_FB_INFO_FMT = "<8I2Q"
XNU_FB_INFO_SIZE = struct.calcsize(XNU_FB_INFO_FMT)
# Linux _IOR('F', 1, struct xnu_fb_info) = (2 << 30) | (48 << 16) | (ord('F') << 8) | 1
XNU_FB_GET_INFO = (2 << 30) | (XNU_FB_INFO_SIZE << 16) | (ord("F") << 8) | 1
XNU_FB_FLAG_ACTIVE = 1 << 0
XNU_FB_FLAG_PIPE = 1 << 1


def read_fb_info(fd):
    buf = bytearray(XNU_FB_INFO_SIZE)
    fcntl.ioctl(fd, XNU_FB_GET_INFO, buf, True)
    return struct.unpack(XNU_FB_INFO_FMT, buf)


class XnuViewer(Gtk.Window):
    def __init__(self, fb_path, input_path, width, height, fps):
        super().__init__(title=f"xnulinux macOS ({width}x{height})")
        self.fb_path = fb_path
        self.input_path = input_path
        self.fb_w = width
        self.fb_h = height
        self.fb_stride = width * 4
        self.fb_hz = fps
        self.fb_bytes = self.fb_stride * self.fb_h
        self.frame_buf = None
        self.rgb_buf = None
        self.last_raw = None
        self.surface = None
        self.alloc_frame_buffers(width, height, width * 4)

        self.last_seq = -1
        self.fb_fd = None
        self.fb_mm = None
        self.fb_mm_size = 0
        self.fb_ino = None
        self.fb_is_dev = False
        self.fb_pipe_active = False
        self.fb_watch_id = None
        self.in_fh = None
        self.in_warned = False
        self.is_fullscreen = False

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
        GLib.timeout_add(max(16, int(1000 / max(1, fps))), self.on_timer)

    def alloc_frame_buffers(self, w, h, stride):
        self.fb_w = w
        self.fb_h = h
        self.fb_stride = stride
        self.fb_bytes = stride * h
        self.frame_buf = bytearray(self.fb_bytes)
        self.rgb_buf = None if HAVE_GI_CAIRO else bytearray(w * h * 3)
        self.last_raw = None
        self.surface = (
            cairo.ImageSurface.create_for_data(
                self.frame_buf, cairo.FORMAT_RGB24, w, h, stride
            )
            if HAVE_GI_CAIRO
            else None
        )

    def update_title(self):
        mode = "zero-copy" if self.fb_is_dev else "shm"
        self.set_title(
            f"xnulinux macOS ({self.fb_w}x{self.fb_h}@{self.fb_hz}Hz, {mode}) [Ctrl+Alt+F fullscreen]"
        )

    def open_input(self):
        if not self.input_path:
            return
        try:
            st = os.stat(self.input_path)
            if stat.S_ISCHR(st.st_mode):
                self.in_fh = open(self.input_path, "wb", buffering=0)
            else:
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
        if self.fb_watch_id is not None:
            GLib.source_remove(self.fb_watch_id)
            self.fb_watch_id = None
        if self.fb_mm is not None:
            self.fb_mm.close()
            self.fb_mm = None
        if self.fb_fd is not None:
            os.close(self.fb_fd)
            self.fb_fd = None
        self.fb_mm_size = 0
        self.fb_ino = None
        self.fb_is_dev = False
        self.fb_pipe_active = False

    def ensure_fb(self):
        try:
            st = os.stat(self.fb_path)
        except OSError:
            return False

        if stat.S_ISCHR(st.st_mode):
            if self.fb_mm is not None and self.fb_is_dev and self.fb_ino == st.st_ino:
                return True
            self.close_fb()
            fd = None
            try:
                fd = os.open(self.fb_path, os.O_RDONLY | os.O_CLOEXEC)
                w, h, stride, hz, _nw, _nh, _scale, flags, size, seq = read_fb_info(fd)
                if not (flags & XNU_FB_FLAG_ACTIVE) or size == 0 or w == 0 or h == 0 or stride < w * 4:
                    os.close(fd)
                    return False
                mm = mmap.mmap(fd, size, access=mmap.ACCESS_READ)
            except OSError:
                if fd is not None:
                    try:
                        os.close(fd)
                    except OSError:
                        pass
                return False
            self.fb_fd = fd
            self.fb_mm = mm
            self.fb_mm_size = size
            self.fb_ino = st.st_ino
            self.fb_is_dev = True
            self.fb_pipe_active = bool(flags & XNU_FB_FLAG_PIPE)
            self.fb_hz = hz or 60
            self.last_seq = -1
            if w != self.fb_w or h != self.fb_h or stride != self.fb_stride:
                self.alloc_frame_buffers(w, h, stride)
            self.update_title()
            self.fb_watch_id = GLib.io_add_watch(
                fd,
                GLib.IO_IN | GLib.IO_HUP | GLib.IO_ERR,
                self.on_fb_dev_event,
            )
            return True

        if st.st_size < self.fb_bytes:
            return False
        if self.fb_mm is not None and not self.fb_is_dev and self.fb_ino == st.st_ino and self.fb_mm_size == st.st_size:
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
        self.fb_is_dev = False
        self.fb_pipe_active = False
        self.last_seq = -1
        self.last_raw = None
        self.update_title()
        return True

    def present_frame(self):
        if HAVE_GI_CAIRO:
            self.surface.mark_dirty()
            self.area.queue_draw()
            return
        raw = bytes(self.frame_buf)
        if raw == self.last_raw:
            return
        self.last_raw = raw
        rgb = self.rgb_buf
        if self.fb_stride == self.fb_w * 4:
            rgb[0::3] = raw[2::4]
            rgb[1::3] = raw[1::4]
            rgb[2::3] = raw[0::4]
        else:
            row_w = self.fb_w * 4
            dst_w = self.fb_w * 3
            for y in range(self.fb_h):
                r = raw[y * self.fb_stride : y * self.fb_stride + row_w]
                d = y * dst_w
                rgb[d : d + dst_w : 3] = r[2::4]
                rgb[d + 1 : d + dst_w : 3] = r[1::4]
                rgb[d + 2 : d + dst_w : 3] = r[0::4]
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

    def pull_dev_frame(self, force=False):
        if not self.fb_is_dev or self.fb_fd is None or self.fb_mm is None:
            return False
        try:
            w, h, stride, hz, _nw, _nh, _scale, flags, size, seq = read_fb_info(self.fb_fd)
        except OSError:
            self.close_fb()
            return False
        if not (flags & XNU_FB_FLAG_ACTIVE) or size == 0:
            self.close_fb()
            return False
        if size != self.fb_mm_size:
            self.close_fb()
            return self.ensure_fb()
        self.fb_pipe_active = bool(flags & XNU_FB_FLAG_PIPE)
        geom_changed = (w != self.fb_w or h != self.fb_h or stride != self.fb_stride or (hz and hz != self.fb_hz))
        if geom_changed and w > 0 and h > 0 and stride >= w * 4 and stride * h <= self.fb_mm_size:
            self.fb_hz = hz or self.fb_hz
            self.alloc_frame_buffers(w, h, stride)
            self.update_title()
        if not force and not geom_changed and self.fb_pipe_active and seq == self.last_seq:
            return True
        if self.fb_bytes <= self.fb_mm_size:
            self.frame_buf[:] = self.fb_mm[: self.fb_bytes]
            self.last_seq = seq
            self.present_frame()
        return True

    def on_fb_dev_event(self, _fd, cond):
        if cond & (GLib.IO_HUP | GLib.IO_ERR):
            self.close_fb()
            return False
        self.pull_dev_frame(force=False)
        return True

    def on_timer(self):
        # When /dev/xnu-fb is open and DisplayPipe is driving POLLIN notifications,
        # skip periodic copies completely (zero CPU/memory copy while idle).
        if self.fb_is_dev and self.fb_mm is not None and self.fb_pipe_active:
            return True
        return self.poll_frame()

    def poll_frame(self):
        if not self.ensure_fb():
            return True
        if self.fb_is_dev:
            self.pull_dev_frame(force=not self.fb_pipe_active)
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

    def viewport_rect(self):
        alloc = self.area.get_allocation()
        aw = max(1, alloc.width)
        ah = max(1, alloc.height)
        scale = min(aw / float(self.fb_w), ah / float(self.fb_h))
        vw = self.fb_w * scale
        vh = self.fb_h * scale
        vx = (aw - vw) * 0.5
        vy = (ah - vh) * 0.5
        return vx, vy, vw, vh, scale

    def scale_coords(self, x, y):
        if HAVE_GI_CAIRO:
            vx, vy, vw, vh, _ = self.viewport_rect()
            sx = max(0.0, min(1.0, (x - vx) / max(1.0, vw)))
            sy = max(0.0, min(1.0, (y - vy) / max(1.0, vh)))
        else:
            alloc = self.area.get_allocation()
            sx = max(0.0, min(1.0, x / max(1, alloc.width)))
            sy = max(0.0, min(1.0, y / max(1, alloc.height)))
        return int(sx * 32767), int(sy * 32767)

    def on_draw(self, widget, cr):
        alloc = widget.get_allocation()
        vx, vy, _vw, _vh, scale = self.viewport_rect()
        cr.set_source_rgb(0.0, 0.0, 0.0)
        cr.rectangle(0, 0, alloc.width, alloc.height)
        cr.fill()
        cr.save()
        cr.translate(vx, vy)
        cr.scale(scale, scale)
        cr.set_source_surface(self.surface, 0, 0)
        cr.get_source().set_filter(cairo.FILTER_BILINEAR)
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
        # Ctrl+Alt+F toggles windowed/fullscreen without intercepting macOS F11.
        if (
            down
            and (ev.state & Gdk.ModifierType.CONTROL_MASK)
            and (ev.state & Gdk.ModifierType.MOD1_MASK)
            and ev.keyval in (Gdk.KEY_f, Gdk.KEY_F)
        ):
            self.is_fullscreen = not self.is_fullscreen
            if self.is_fullscreen:
                self.fullscreen()
            else:
                self.unfullscreen()
            return True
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


def default_fb_path():
    if os.path.exists("/dev/xnu-fb") and os.access("/dev/xnu-fb", os.R_OK):
        return "/dev/xnu-fb"
    return "/dev/shm/xnu-x86-fb.raw"


def default_input_path():
    if os.path.exists("/dev/xnu-input") and os.access("/dev/xnu-input", os.W_OK):
        return "/dev/xnu-input"
    return "/var/tmp/xnu-x86-input"


def main():
    ap = argparse.ArgumentParser(description="Live GTK3 viewer for hosted macOS (/dev/xnu-fb zero-copy + /dev/xnu-input)")
    ap.add_argument("--fb", default=None, help="Framebuffer source (default: /dev/xnu-fb, fallback /dev/shm/xnu-x86-fb.raw)")
    ap.add_argument("--input", default=None, help="HID input sink (default: /dev/xnu-input, fallback /var/tmp/xnu-x86-input)")
    ap.add_argument("--width", type=int, default=1280)
    ap.add_argument("--height", type=int, default=800)
    ap.add_argument("--fps", type=int, default=60)
    args = ap.parse_args()

    win = XnuViewer(args.fb or default_fb_path(), args.input or default_input_path(), args.width, args.height, args.fps)
    win.show_all()
    Gtk.main()


if __name__ == "__main__":
    main()
