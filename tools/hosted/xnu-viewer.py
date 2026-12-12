#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Live Linux desktop viewer for hosted macOS (/dev/xnu-fb zero-copy -> Gtk.GLArea/Cairo).

Auto-prefers /dev/xnu-fb direct mmap() + event-driven poll() wakeup (full 60-120 Hz
when DisplayPipe commits frames, zero CPU when idle, dynamic mode resize) with:
  - Gtk.GLArea GPU textured quad (BGRA->RGBA swizzle in GLSL, zero-copy mmap upload),
    falling back to Cairo / GdkPixbuf when OpenGL >= 3.0 / GLES >= 3.0 is unavailable.
  - VSync / Gdk.FrameClock redraw and pointer-motion coalescing.
  - Hardware cursor pass-through from /dev/xnu-cursor -> Gdk.Cursor.
"""
import argparse
import ctypes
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

XNU_SIMPLE_SHM_INFO_FMT = "<2Q2I"
XNU_SIMPLE_SHM_INFO_SIZE = struct.calcsize(XNU_SIMPLE_SHM_INFO_FMT)
# Linux _IOR('R', 1, struct xnu_simple_shm_info)
XNU_CURSOR_GET_INFO = (2 << 30) | (XNU_SIMPLE_SHM_INFO_SIZE << 16) | (ord("R") << 8) | 1
XNU_CURSOR_SHM_MAGIC = 0x58435552  # 'XCUR'
XNU_CURSOR_SHM_VERSION = 1
XNU_CURSOR_MAX_DIM = 256
XNU_CURSOR_HEADER_SIZE = 4096
XNU_CURSOR_PLANE_BYTES = XNU_CURSOR_MAX_DIM * XNU_CURSOR_MAX_DIM * 4
XNU_CURSOR_UNIT_HDR_FMT = "<4I2i7I3I"
XNU_CURSOR_UNIT_HDR_SIZE = struct.calcsize(XNU_CURSOR_UNIT_HDR_FMT)


class _PyBuffer(ctypes.Structure):
    _fields_ = [
        ("buf", ctypes.c_void_p),
        ("obj", ctypes.py_object),
        ("len", ctypes.c_ssize_t),
        ("itemsize", ctypes.c_ssize_t),
        ("readonly", ctypes.c_int),
        ("ndim", ctypes.c_int),
        ("format", ctypes.c_char_p),
        ("shape", ctypes.POINTER(ctypes.c_ssize_t)),
        ("strides", ctypes.POINTER(ctypes.c_ssize_t)),
        ("suboffsets", ctypes.POINTER(ctypes.c_ssize_t)),
        ("internal", ctypes.c_void_p),
    ]


_PY_GET_BUFFER = ctypes.pythonapi.PyObject_GetBuffer
_PY_GET_BUFFER.argtypes = [ctypes.py_object, ctypes.POINTER(_PyBuffer), ctypes.c_int]
_PY_GET_BUFFER.restype = ctypes.c_int
_PY_RELEASE_BUFFER = ctypes.pythonapi.PyBuffer_Release
_PY_RELEASE_BUFFER.argtypes = [ctypes.POINTER(_PyBuffer)]
_PY_RELEASE_BUFFER.restype = None


def call_with_buffer_ptr(buf_view, min_bytes, fn):
    pbuf = _PyBuffer()
    if _PY_GET_BUFFER(buf_view, ctypes.byref(pbuf), 0) != 0:
        raise BufferError("PyObject_GetBuffer failed")
    try:
        if pbuf.len < min_bytes or not pbuf.buf:
            raise ValueError(f"buffer too small ({pbuf.len} < {min_bytes})")
        return fn(ctypes.c_void_p(pbuf.buf))
    finally:
        _PY_RELEASE_BUFFER(ctypes.byref(pbuf))


def read_fb_info(fd):
    buf = bytearray(XNU_FB_INFO_SIZE)
    fcntl.ioctl(fd, XNU_FB_GET_INFO, buf, True)
    return struct.unpack(XNU_FB_INFO_FMT, buf)


def read_cursor_info(fd):
    buf = bytearray(XNU_SIMPLE_SHM_INFO_SIZE)
    fcntl.ioctl(fd, XNU_CURSOR_GET_INFO, buf, True)
    return struct.unpack(XNU_SIMPLE_SHM_INFO_FMT, buf)


def unpremultiply_cursor_bgra_to_rgba(plane_mv, width, height):
    """Convert premultiplied 0xAARRGGBB ([B,G,R,A] LE) rows into unpremultiplied RGBA bytes."""
    row_pitch = XNU_CURSOR_MAX_DIM * 4
    out = bytearray(width * height * 4)
    dst_idx = 0
    for y in range(height):
        row = plane_mv[y * row_pitch : y * row_pitch + width * 4]
        for x in range(0, width * 4, 4):
            b = row[x]
            g = row[x + 1]
            r = row[x + 2]
            a = row[x + 3]
            if a == 255:
                out[dst_idx] = r
                out[dst_idx + 1] = g
                out[dst_idx + 2] = b
                out[dst_idx + 3] = 255
            elif a > 0:
                half = a // 2
                rv = (r * 255 + half) // a
                gv = (g * 255 + half) // a
                bv = (b * 255 + half) // a
                out[dst_idx] = 255 if rv > 255 else rv
                out[dst_idx + 1] = 255 if gv > 255 else gv
                out[dst_idx + 2] = 255 if bv > 255 else bv
                out[dst_idx + 3] = a
            dst_idx += 4
    return bytes(out)


class _GLRenderer:
    GL_COLOR_BUFFER_BIT = 0x4000
    GL_TRIANGLE_STRIP = 0x0005
    GL_TEXTURE_2D = 0x0DE1
    GL_TEXTURE0 = 0x84C0
    GL_TEXTURE_MIN_FILTER = 0x2801
    GL_TEXTURE_MAG_FILTER = 0x2800
    GL_TEXTURE_WRAP_S = 0x2802
    GL_TEXTURE_WRAP_T = 0x2803
    GL_LINEAR = 0x2601
    GL_CLAMP_TO_EDGE = 0x812F
    GL_UNPACK_ROW_LENGTH = 0x0CF2
    GL_UNPACK_ALIGNMENT = 0x0CF5
    GL_RGBA8 = 0x8058
    GL_RGBA = 0x1908
    GL_UNSIGNED_BYTE = 0x1401
    GL_VERTEX_SHADER = 0x8B31
    GL_FRAGMENT_SHADER = 0x8B30
    GL_COMPILE_STATUS = 0x8B81
    GL_LINK_STATUS = 0x8B82
    GL_VERSION = 0x1F02

    def __init__(self):
        self._libgl = ctypes.CDLL("libGL.so.1")
        self._libegl = None
        try:
            self._libegl = ctypes.CDLL("libEGL.so.1")
        except OSError:
            pass

        self._glx_get_proc = getattr(self._libgl, "glXGetProcAddressARB", None)
        if self._glx_get_proc:
            self._glx_get_proc.argtypes = [ctypes.c_char_p]
            self._glx_get_proc.restype = ctypes.c_void_p

        self._egl_get_proc = getattr(self._libegl, "eglGetProcAddress", None) if self._libegl else None
        if self._egl_get_proc:
            self._egl_get_proc.argtypes = [ctypes.c_char_p]
            self._egl_get_proc.restype = ctypes.c_void_p

        self.program = 0
        self.vao = 0
        self.tex = 0
        self.tex_w = 0
        self.tex_h = 0
        self._fn = {}

    def _proc(self, name, restype, argtypes):
        sym = getattr(self._libgl, name, None)
        if sym is not None:
            fn = sym
            fn.restype = restype
            fn.argtypes = argtypes
            self._fn[name] = fn
            return fn
        addr = None
        bname = name.encode("ascii")
        for getter in (self._egl_get_proc, self._glx_get_proc):
            if getter:
                val = getter(bname)
                if val:
                    addr = val
                    break
        if not addr:
            raise RuntimeError(f"missing GL function {name}")
        proto = ctypes.CFUNCTYPE(restype, *argtypes)
        fn = proto(addr)
        self._fn[name] = fn
        return fn

    def _bind_functions(self):
        uint_t = ctypes.c_uint
        int_t = ctypes.c_int
        sizei_t = ctypes.c_int
        void_p = ctypes.c_void_p
        char_p = ctypes.c_char_p
        float_t = ctypes.c_float
        int_p = ctypes.POINTER(int_t)
        uint_p = ctypes.POINTER(uint_t)
        char_pp = ctypes.POINTER(char_p)

        self._proc("glGetString", char_p, [uint_t])
        self._proc("glViewport", None, [int_t, int_t, sizei_t, sizei_t])
        self._proc("glClearColor", None, [float_t, float_t, float_t, float_t])
        self._proc("glClear", None, [uint_t])
        self._proc("glPixelStorei", None, [uint_t, int_t])
        self._proc("glGenTextures", None, [sizei_t, uint_p])
        self._proc("glDeleteTextures", None, [sizei_t, uint_p])
        self._proc("glActiveTexture", None, [uint_t])
        self._proc("glBindTexture", None, [uint_t, uint_t])
        self._proc("glTexParameteri", None, [uint_t, uint_t, int_t])
        self._proc("glTexImage2D", None, [uint_t, int_t, int_t, sizei_t, sizei_t, int_t, uint_t, uint_t, void_p])
        self._proc("glTexSubImage2D", None, [uint_t, int_t, int_t, int_t, sizei_t, sizei_t, uint_t, uint_t, void_p])
        self._proc("glDrawArrays", None, [uint_t, int_t, sizei_t])

        self._proc("glGenVertexArrays", None, [sizei_t, uint_p])
        self._proc("glBindVertexArray", None, [uint_t])
        self._proc("glDeleteVertexArrays", None, [sizei_t, uint_p])
        self._proc("glCreateShader", uint_t, [uint_t])
        self._proc("glShaderSource", None, [uint_t, sizei_t, char_pp, int_p])
        self._proc("glCompileShader", None, [uint_t])
        self._proc("glGetShaderiv", None, [uint_t, uint_t, int_p])
        self._proc("glGetShaderInfoLog", None, [uint_t, sizei_t, int_p, ctypes.c_char_p])
        self._proc("glDeleteShader", None, [uint_t])
        self._proc("glCreateProgram", uint_t, [])
        self._proc("glAttachShader", None, [uint_t, uint_t])
        self._proc("glLinkProgram", None, [uint_t])
        self._proc("glGetProgramiv", None, [uint_t, uint_t, int_p])
        self._proc("glGetProgramInfoLog", None, [uint_t, sizei_t, int_p, ctypes.c_char_p])
        self._proc("glUseProgram", None, [uint_t])
        self._proc("glDeleteProgram", None, [uint_t])
        self._proc("glGetUniformLocation", int_t, [uint_t, char_p])
        self._proc("glUniform1i", None, [int_t, int_t])

    def _compile(self, stype, src):
        f = self._fn
        sh = f["glCreateShader"](stype)
        if not sh:
            raise RuntimeError("glCreateShader failed")
        src_p = ctypes.c_char_p(src.encode("utf-8"))
        f["glShaderSource"](sh, 1, ctypes.byref(src_p), None)
        f["glCompileShader"](sh)
        ok = ctypes.c_int(0)
        f["glGetShaderiv"](sh, self.GL_COMPILE_STATUS, ctypes.byref(ok))
        if not ok.value:
            log = ctypes.create_string_buffer(512)
            ln = ctypes.c_int(0)
            f["glGetShaderInfoLog"](sh, 512, ctypes.byref(ln), log)
            f["glDeleteShader"](sh)
            raise RuntimeError(f"GL shader compile error: {log.value.decode(errors='replace')}")
        return sh

    def realize(self):
        self._bind_functions()
        f = self._fn
        ver_b = f["glGetString"](self.GL_VERSION)
        ver = ver_b.decode(errors="replace") if ver_b else ""
        is_gles = "OpenGL ES" in ver
        if is_gles:
            major = 2
            for tok in ver.replace("OpenGL ES", "").strip().split():
                if tok and tok[0].isdigit():
                    try:
                        major = int(tok.split(".")[0])
                    except ValueError:
                        pass
                    break
            if major < 3:
                raise RuntimeError(f"OpenGL ES < 3.0 not supported ({ver})")
            header = "#version 300 es\nprecision mediump float;\n"
        else:
            header = "#version 150\n"

        vs_src = header + """
const vec2 POS[4] = vec2[4](
    vec2(-1.0, -1.0),
    vec2( 1.0, -1.0),
    vec2(-1.0,  1.0),
    vec2( 1.0,  1.0)
);
const vec2 UV[4] = vec2[4](
    vec2(0.0, 1.0),
    vec2(1.0, 1.0),
    vec2(0.0, 0.0),
    vec2(1.0, 0.0)
);
out vec2 v_uv;
void main() {
    gl_Position = vec4(POS[gl_VertexID], 0.0, 1.0);
    v_uv = UV[gl_VertexID];
}
"""
        fs_src = header + """
in vec2 v_uv;
uniform sampler2D u_tex;
out vec4 frag_color;
void main() {
    vec4 t = texture(u_tex, v_uv);
    frag_color = vec4(t.bgr, 1.0);
}
"""
        vs = self._compile(self.GL_VERTEX_SHADER, vs_src)
        try:
            fs = self._compile(self.GL_FRAGMENT_SHADER, fs_src)
        except Exception:
            f["glDeleteShader"](vs)
            raise
        prog = f["glCreateProgram"]()
        f["glAttachShader"](prog, vs)
        f["glAttachShader"](prog, fs)
        f["glLinkProgram"](prog)
        f["glDeleteShader"](vs)
        f["glDeleteShader"](fs)

        ok = ctypes.c_int(0)
        f["glGetProgramiv"](prog, self.GL_LINK_STATUS, ctypes.byref(ok))
        if not ok.value:
            log = ctypes.create_string_buffer(512)
            ln = ctypes.c_int(0)
            f["glGetProgramInfoLog"](prog, 512, ctypes.byref(ln), log)
            f["glDeleteProgram"](prog)
            raise RuntimeError(f"GL program link error: {log.value.decode(errors='replace')}")
        self.program = prog

        vao = ctypes.c_uint(0)
        f["glGenVertexArrays"](1, ctypes.byref(vao))
        self.vao = vao.value

        tex = ctypes.c_uint(0)
        f["glGenTextures"](1, ctypes.byref(tex))
        self.tex = tex.value
        f["glBindTexture"](self.GL_TEXTURE_2D, self.tex)
        f["glTexParameteri"](self.GL_TEXTURE_2D, self.GL_TEXTURE_MIN_FILTER, self.GL_LINEAR)
        f["glTexParameteri"](self.GL_TEXTURE_2D, self.GL_TEXTURE_MAG_FILTER, self.GL_LINEAR)
        f["glTexParameteri"](self.GL_TEXTURE_2D, self.GL_TEXTURE_WRAP_S, self.GL_CLAMP_TO_EDGE)
        f["glTexParameteri"](self.GL_TEXTURE_2D, self.GL_TEXTURE_WRAP_T, self.GL_CLAMP_TO_EDGE)
        f["glBindTexture"](self.GL_TEXTURE_2D, 0)

        f["glUseProgram"](self.program)
        loc = f["glGetUniformLocation"](self.program, b"u_tex")
        if loc >= 0:
            f["glUniform1i"](loc, 0)
        f["glUseProgram"](0)

    def unrealize(self):
        f = self._fn
        if not f:
            return
        if self.tex:
            t = ctypes.c_uint(self.tex)
            f["glDeleteTextures"](1, ctypes.byref(t))
            self.tex = 0
        if self.vao:
            v = ctypes.c_uint(self.vao)
            f["glDeleteVertexArrays"](1, ctypes.byref(v))
            self.vao = 0
        if self.program:
            f["glDeleteProgram"](self.program)
            self.program = 0
        self.tex_w = 0
        self.tex_h = 0

    def render(self, pixel_mv, w, h, stride, nbytes, dirty, alloc_w, alloc_h, vx, vy, vw, vh):
        f = self._fn
        f["glViewport"](0, 0, alloc_w, alloc_h)
        f["glClearColor"](0.0, 0.0, 0.0, 1.0)
        f["glClear"](self.GL_COLOR_BUFFER_BIT)
        if w <= 0 or h <= 0 or not self.tex:
            return

        f["glActiveTexture"](self.GL_TEXTURE0)
        f["glBindTexture"](self.GL_TEXTURE_2D, self.tex)

        need_alloc = (self.tex_w != w or self.tex_h != h)
        if need_alloc or (dirty and pixel_mv is not None):
            f["glPixelStorei"](self.GL_UNPACK_ALIGNMENT, 4)
            f["glPixelStorei"](self.GL_UNPACK_ROW_LENGTH, stride // 4)
            if pixel_mv is not None:
                def _upload(ptr):
                    if need_alloc:
                        f["glTexImage2D"](
                            self.GL_TEXTURE_2D, 0, self.GL_RGBA8, w, h, 0,
                            self.GL_RGBA, self.GL_UNSIGNED_BYTE, ptr,
                        )
                        self.tex_w = w
                        self.tex_h = h
                    else:
                        f["glTexSubImage2D"](
                            self.GL_TEXTURE_2D, 0, 0, 0, w, h,
                            self.GL_RGBA, self.GL_UNSIGNED_BYTE, ptr,
                        )
                call_with_buffer_ptr(pixel_mv, nbytes, _upload)
            elif need_alloc:
                f["glTexImage2D"](
                    self.GL_TEXTURE_2D, 0, self.GL_RGBA8, w, h, 0,
                    self.GL_RGBA, self.GL_UNSIGNED_BYTE, None,
                )
                self.tex_w = w
                self.tex_h = h
            f["glPixelStorei"](self.GL_UNPACK_ROW_LENGTH, 0)

        ivx = max(0, int(round(vx)))
        ivw = max(1, int(round(vw)))
        ivh = max(1, int(round(vh)))
        gl_y = max(0, alloc_h - (int(round(vy)) + ivh))
        f["glViewport"](ivx, gl_y, ivw, ivh)
        f["glUseProgram"](self.program)
        f["glBindVertexArray"](self.vao)
        f["glDrawArrays"](self.GL_TRIANGLE_STRIP, 0, 4)
        f["glBindVertexArray"](0)
        f["glUseProgram"](0)
        f["glBindTexture"](self.GL_TEXTURE_2D, 0)


class XnuViewer(Gtk.Window):
    def __init__(self, fb_path, cursor_path, input_path, width, height, fps, use_gl=True):
        super().__init__(title=f"xnulinux macOS ({width}x{height})")
        self.fb_path = fb_path
        self.cursor_path = cursor_path
        self.input_path = input_path
        self.fb_w = width
        self.fb_h = height
        self.fb_stride = width * 4
        self.fb_hz = fps
        self.fb_bytes = self.fb_stride * self.fb_h

        self.frame_buf = None
        self.frame_mv = None
        self.rgb_buf = None
        self.last_raw = None
        self.surface = None

        self.last_seq = -1
        self.pending_seq = -1
        self.frame_dirty = False
        self.fb_fd = None
        self.fb_mm = None
        self.fb_mv = None
        self.fb_mm_size = 0
        self.fb_ino = None
        self.fb_is_dev = False
        self.fb_pipe_active = False
        self.fb_watch_id = None

        self.cursor_fd = None
        self.cursor_mm = None
        self.cursor_mv = None
        self.cursor_mm_size = 0
        self.cursor_ino = None
        self.cursor_watch_id = None
        self.last_cursor_key = None
        self.blank_cursor = None
        self.cached_cursor = None
        self.cached_cursor_scale = None
        self.has_hw_cursor = False

        self.in_fh = None
        self.in_warned = False
        self.is_fullscreen = False
        self.pending_motion = None
        self.motion_tick_id = 0

        self.gl = None
        self.use_gl = False
        self.area = None
        self.image = None
        self._event_mask = (
            Gdk.EventMask.POINTER_MOTION_MASK
            | Gdk.EventMask.BUTTON_PRESS_MASK
            | Gdk.EventMask.BUTTON_RELEASE_MASK
            | Gdk.EventMask.SCROLL_MASK
            | Gdk.EventMask.SMOOTH_SCROLL_MASK
            | Gdk.EventMask.KEY_PRESS_MASK
            | Gdk.EventMask.KEY_RELEASE_MASK
        )

        self.set_default_size(width, height)
        self.connect("key-press-event", self.on_key, 1)
        self.connect("key-release-event", self.on_key, 0)
        self.connect("destroy", self.on_destroy)

        if use_gl and hasattr(Gtk, "GLArea"):
            try:
                self.gl = _GLRenderer()
                self.use_gl = True
            except OSError:
                self.gl = None
                self.use_gl = False

        self.alloc_frame_buffers(width, height, width * 4)
        self._setup_display_widget()

        self.open_input()
        self.ensure_cursor()
        self.poll_frame()
        GLib.timeout_add(max(16, int(1000 / max(1, fps))), self.on_timer)

    def _wire_area_signals(self, target):
        target.set_can_focus(True)
        target.add_events(self._event_mask)
        target.connect("motion-notify-event", self.on_motion)
        target.connect("button-press-event", self.on_button)
        target.connect("button-release-event", self.on_button)
        target.connect("scroll-event", self.on_scroll)
        target.connect("size-allocate", self.on_size_allocate)
        target.connect("map", self.on_area_map)

    def _setup_display_widget(self):
        if self.area is not None:
            if self.motion_tick_id:
                self.area.remove_tick_callback(self.motion_tick_id)
                self.motion_tick_id = 0
            self.remove(self.area)
            self.area.destroy()
            self.area = None
            self.image = None

        if self.use_gl:
            gl_area = Gtk.GLArea()
            gl_area.set_auto_render(True)
            gl_area.set_has_alpha(False)
            gl_area.connect("realize", self.on_gl_realize)
            gl_area.connect("unrealize", self.on_gl_unrealize)
            gl_area.connect("render", self.on_gl_render)
            self.area = gl_area
            target = gl_area
        elif HAVE_GI_CAIRO:
            self.area = Gtk.DrawingArea()
            self.area.connect("draw", self.on_draw)
            target = self.area
        else:
            self.area = Gtk.EventBox()
            self.image = Gtk.Image()
            self.area.add(self.image)
            target = self.area

        self._wire_area_signals(target)
        self.add(target)
        if self.get_visible():
            target.show_all()

    def fallback_to_cairo(self, reason=""):
        if not self.use_gl:
            return
        if reason:
            print(f"xnu-viewer: GL unavailable ({reason}), falling back to Cairo", file=sys.stderr)
        self.use_gl = False
        self.alloc_frame_buffers(self.fb_w, self.fb_h, self.fb_stride)
        self.frame_dirty = True
        GLib.idle_add(self._install_cairo_fallback)

    def _install_cairo_fallback(self):
        if not self.use_gl:
            self._setup_display_widget()
            self.gl = None
            self.update_title()
            self.pull_dev_frame(force=True)
        return GLib.SOURCE_REMOVE

    def alloc_frame_buffers(self, w, h, stride):
        self.fb_w = w
        self.fb_h = h
        self.fb_stride = stride
        self.fb_bytes = stride * h
        need_cpu_buf = (not self.use_gl) or (not self.fb_is_dev)
        if need_cpu_buf:
            self.frame_buf = bytearray(self.fb_bytes)
            self.frame_mv = memoryview(self.frame_buf)
            self.rgb_buf = None if (self.use_gl or HAVE_GI_CAIRO) else bytearray(w * h * 3)
            self.last_raw = None
            self.surface = (
                cairo.ImageSurface.create_for_data(
                    self.frame_buf, cairo.FORMAT_RGB24, w, h, stride
                )
                if (not self.use_gl and HAVE_GI_CAIRO)
                else None
            )
        else:
            self.surface = None
            self.frame_mv = None
            self.frame_buf = None
            self.rgb_buf = None
            self.last_raw = None

    def update_title(self):
        if self.fb_is_dev and self.use_gl:
            mode = "zero-copy GL"
        elif self.fb_is_dev:
            mode = "zero-copy"
        elif self.use_gl:
            mode = "shm GL"
        else:
            mode = "shm"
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
        if self.fb_mv is not None:
            self.fb_mv.release()
            self.fb_mv = None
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

    def close_cursor(self):
        if self.cursor_watch_id is not None:
            GLib.source_remove(self.cursor_watch_id)
            self.cursor_watch_id = None
        if self.cursor_mv is not None:
            self.cursor_mv.release()
            self.cursor_mv = None
        if self.cursor_mm is not None:
            self.cursor_mm.close()
            self.cursor_mm = None
        if self.cursor_fd is not None:
            os.close(self.cursor_fd)
            self.cursor_fd = None
        self.cursor_mm_size = 0
        self.cursor_ino = None
        self.last_cursor_key = None
        self.cached_cursor = None
        self.has_hw_cursor = False

    def ensure_cursor(self):
        if not self.cursor_path:
            return False
        try:
            st = os.stat(self.cursor_path)
        except OSError:
            return False
        if not stat.S_ISCHR(st.st_mode):
            return False
        if self.cursor_mm is not None and self.cursor_ino == st.st_ino:
            return True
        self.close_cursor()
        fd = None
        try:
            fd = os.open(self.cursor_path, os.O_RDONLY | os.O_CLOEXEC)
            size, _seq, _flags, _res = read_cursor_info(fd)
            need = XNU_CURSOR_HEADER_SIZE + XNU_CURSOR_PLANE_BYTES
            if size < need:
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
        self.cursor_fd = fd
        self.cursor_mm = mm
        self.cursor_mv = memoryview(mm)
        self.cursor_mm_size = size
        self.cursor_ino = st.st_ino
        self.cursor_watch_id = GLib.io_add_watch(
            fd,
            GLib.IO_IN | GLib.IO_HUP | GLib.IO_ERR,
            self.on_cursor_dev_event,
        )
        self.sync_cursor(force=True)
        return True

    def _apply_window_cursor(self, cursor):
        if self.area is None:
            return
        win = self.area.get_window()
        if win is not None:
            win.set_cursor(cursor)

    def sync_cursor(self, force=False):
        if self.cursor_mv is None or self.cursor_mm_size < XNU_CURSOR_HEADER_SIZE + XNU_CURSOR_PLANE_BYTES:
            return
        hdr_bytes = self.cursor_mv[:XNU_CURSOR_UNIT_HDR_SIZE]
        magic, ver, _pos_seq, img_seq, _x, _y, visible, cw, ch, hx, hy, fbw, fbh, _, _, _ = \
            struct.unpack_from(XNU_CURSOR_UNIT_HDR_FMT, hdr_bytes, 0)
        if magic != XNU_CURSOR_SHM_MAGIC or ver != XNU_CURSOR_SHM_VERSION:
            return
        if img_seq == 0 or (img_seq & 1):
            return

        _, _, _, _, scale = self.viewport_rect()
        # Quantize scale step to avoid churning cursor pixbufs on 1-pixel resize jitter
        scale_q = round(scale, 3) if abs(scale - 1.0) >= 0.02 else 1.0
        key = (img_seq, bool(visible), cw, ch, hx, hy, scale_q)
        if not force and key == self.last_cursor_key and self.cached_cursor is not None:
            return

        display = self.get_display()
        if not visible:
            if self.blank_cursor is None and display is not None:
                self.blank_cursor = Gdk.Cursor.new_for_display(display, Gdk.CursorType.BLANK_CURSOR)
            if self.blank_cursor is not None:
                self.cached_cursor = self.blank_cursor
                self.last_cursor_key = key
                self.has_hw_cursor = True
                self._apply_window_cursor(self.blank_cursor)
            return

        if cw == 0 or ch == 0 or cw > XNU_CURSOR_MAX_DIM or ch > XNU_CURSOR_MAX_DIM:
            return

        plane_mv = self.cursor_mv[XNU_CURSOR_HEADER_SIZE : XNU_CURSOR_HEADER_SIZE + XNU_CURSOR_PLANE_BYTES]
        rgba = unpremultiply_cursor_bgra_to_rgba(plane_mv, cw, ch)
        seq_after = struct.unpack_from("<I", self.cursor_mv, 12)[0]
        if seq_after != img_seq or (seq_after & 1):
            return

        pb = GdkPixbuf.Pixbuf.new_from_bytes(
            GLib.Bytes.new(rgba),
            GdkPixbuf.Colorspace.RGB,
            True,
            8,
            cw,
            ch,
            cw * 4,
        )
        nhx = min(hx, cw - 1)
        nhy = min(hy, ch - 1)
        if scale_q != 1.0:
            sw = max(1, int(round(cw * scale_q)))
            sh = max(1, int(round(ch * scale_q)))
            pb = pb.scale_simple(sw, sh, GdkPixbuf.InterpType.BILINEAR)
            nhx = min(sw - 1, max(0, int(round(hx * scale_q))))
            nhy = min(sh - 1, max(0, int(round(hy * scale_q))))

        if display is None:
            return
        cur = Gdk.Cursor.new_from_pixbuf(display, pb, nhx, nhy)
        self.cached_cursor = cur
        self.cached_cursor_scale = scale_q
        self.last_cursor_key = key
        self.has_hw_cursor = True
        self._apply_window_cursor(cur)

    def on_cursor_dev_event(self, _fd, cond):
        if cond & (GLib.IO_HUP | GLib.IO_ERR):
            self.close_cursor()
            self._apply_window_cursor(None)
            return False
        self.sync_cursor(force=False)
        return True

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
                w, h, stride, hz, _nw, _nh, _scale, flags, size, _seq = read_fb_info(fd)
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
            self.fb_mv = memoryview(mm)
            self.fb_mm_size = size
            self.fb_ino = st.st_ino
            self.fb_is_dev = True
            self.fb_pipe_active = bool(flags & XNU_FB_FLAG_PIPE)
            self.fb_hz = hz or 60
            self.last_seq = -1
            self.pending_seq = -1
            self.alloc_frame_buffers(w, h, stride)
            self.update_title()
            self.fb_watch_id = GLib.io_add_watch(
                fd,
                GLib.IO_IN | GLib.IO_HUP | GLib.IO_ERR,
                self.on_fb_dev_event,
            )
            self.ensure_cursor()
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
        self.fb_mv = memoryview(mm)
        self.fb_mm_size = st.st_size
        self.fb_ino = st.st_ino
        self.fb_is_dev = False
        self.fb_pipe_active = False
        self.last_seq = -1
        self.pending_seq = -1
        self.alloc_frame_buffers(self.fb_w, self.fb_h, self.fb_stride)
        self.last_raw = None
        self.update_title()
        self.ensure_cursor()
        return True

    def queue_present(self):
        if self.area is None:
            return
        if self.use_gl:
            self.area.queue_render()
        else:
            self.area.queue_draw()

    def present_cpu_frame(self):
        if HAVE_GI_CAIRO:
            self.surface.mark_dirty()
            self.area.queue_draw()
            return
        if self.frame_mv is None or self.fb_bytes <= 0:
            return
        raw = bytes(self.frame_mv[: self.fb_bytes])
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
        if not self.fb_is_dev or self.fb_fd is None or self.fb_mv is None:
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
            self.pending_seq = seq
            self.frame_dirty = True
            if self.use_gl or HAVE_GI_CAIRO:
                self.queue_present()
            else:
                self.frame_mv[: self.fb_bytes] = self.fb_mv[: self.fb_bytes]
                self.last_seq = seq
                self.frame_dirty = False
                self.present_cpu_frame()
        return True

    def on_fb_dev_event(self, _fd, cond):
        if cond & (GLib.IO_HUP | GLib.IO_ERR):
            self.close_fb()
            return False
        if self.cursor_fd is None:
            self.ensure_cursor()
        self.pull_dev_frame(force=False)
        return True

    def on_timer(self):
        if self.cursor_fd is None:
            self.ensure_cursor()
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
        if self.fb_mv is None or self.frame_mv is None:
            return True
        has_seq = self.fb_mm_size >= self.fb_bytes + 8
        if has_seq:
            for _ in range(4):
                s1 = struct.unpack_from("<Q", self.fb_mv, self.fb_bytes)[0]
                if s1 & 1:
                    continue
                if s1 == self.last_seq:
                    return True
                self.frame_mv[: self.fb_bytes] = self.fb_mv[: self.fb_bytes]
                s2 = struct.unpack_from("<Q", self.fb_mv, self.fb_bytes)[0]
                if s1 == s2:
                    self.last_seq = s2
                    self.frame_dirty = True
                    if self.use_gl:
                        self.queue_present()
                    else:
                        self.frame_dirty = False
                        self.present_cpu_frame()
                    return True
            return True
        self.frame_mv[: self.fb_bytes] = self.fb_mv[: self.fb_bytes]
        self.frame_dirty = True
        if self.use_gl:
            self.queue_present()
        else:
            self.frame_dirty = False
            self.present_cpu_frame()
        return True

    def on_gl_realize(self, widget):
        widget.make_current()
        err = widget.get_error()
        if err is not None:
            self.fallback_to_cairo(str(err))
            return
        try:
            self.gl.realize()
        except Exception as exc:
            self.fallback_to_cairo(str(exc))

    def on_gl_unrealize(self, widget):
        if self.gl is not None:
            widget.make_current()
            self.gl.unrealize()

    def on_gl_render(self, widget, _ctx):
        if not self.use_gl or self.gl is None:
            return False
        alloc = widget.get_allocation()
        sf = max(1, widget.get_scale_factor())
        aw = max(1, alloc.width * sf)
        ah = max(1, alloc.height * sf)
        vx, vy, vw, vh, _ = self.viewport_rect()
        mv = self.fb_mv if self.fb_is_dev else self.frame_mv
        need_bytes = self.fb_bytes if (mv is not None) else 0
        if mv is not None and len(mv) < need_bytes:
            mv = None
        try:
            self.gl.render(
                mv, self.fb_w, self.fb_h, self.fb_stride, need_bytes,
                self.frame_dirty, aw, ah,
                vx * sf, vy * sf, vw * sf, vh * sf,
            )
            if self.frame_dirty:
                if self.fb_is_dev and self.pending_seq >= 0:
                    self.last_seq = self.pending_seq
                self.frame_dirty = False
        except Exception as exc:
            self.fallback_to_cairo(str(exc))
            return False
        return True

    def viewport_rect(self):
        if self.area is None:
            return 0.0, 0.0, float(self.fb_w), float(self.fb_h), 1.0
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
        if self.use_gl or HAVE_GI_CAIRO:
            vx, vy, vw, vh, _ = self.viewport_rect()
            sx = max(0.0, min(1.0, (x - vx) / max(1.0, vw)))
            sy = max(0.0, min(1.0, (y - vy) / max(1.0, vh)))
        else:
            alloc = self.area.get_allocation()
            sx = max(0.0, min(1.0, x / max(1, alloc.width)))
            sy = max(0.0, min(1.0, y / max(1, alloc.height)))
        return int(sx * 32767), int(sy * 32767)

    def on_draw(self, widget, cr):
        if self.frame_dirty and self.fb_is_dev and self.fb_mv is not None and self.frame_mv is not None:
            if len(self.fb_mv) >= self.fb_bytes and len(self.frame_mv) >= self.fb_bytes:
                self.frame_mv[: self.fb_bytes] = self.fb_mv[: self.fb_bytes]
                self.surface.mark_dirty()
                if self.pending_seq >= 0:
                    self.last_seq = self.pending_seq
            self.frame_dirty = False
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

    def on_size_allocate(self, _w, _alloc):
        if self.has_hw_cursor:
            self.sync_cursor(force=False)

    def on_area_map(self, _w):
        if self.has_hw_cursor and self.cached_cursor is not None:
            self._apply_window_cursor(self.cached_cursor)

    def flush_pending_motion(self):
        if self.pending_motion is not None:
            ax, ay = self.pending_motion
            self.pending_motion = None
            self.send_ev([(EV_ABS, 0, ax), (EV_ABS, 1, ay)])

    def on_motion_tick(self, _w, _clock):
        self.motion_tick_id = 0
        self.flush_pending_motion()
        return GLib.SOURCE_REMOVE

    def on_motion(self, _w, ev):
        self.pending_motion = self.scale_coords(ev.x, ev.y)
        if self.area is not None and self.area.get_realized():
            if self.motion_tick_id == 0:
                self.motion_tick_id = self.area.add_tick_callback(self.on_motion_tick)
        else:
            self.flush_pending_motion()
        return True

    def on_button(self, _w, ev):
        btn = BTN_MAP.get(ev.button)
        if btn is None:
            return False
        self.pending_motion = None
        ax, ay = self.scale_coords(ev.x, ev.y)
        down = 1 if ev.type == Gdk.EventType.BUTTON_PRESS else 0
        self.send_ev([(EV_ABS, 0, ax), (EV_ABS, 1, ay), (EV_KEY, btn, down)])
        return True

    def on_scroll(self, _w, ev):
        self.flush_pending_motion()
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
        if self.motion_tick_id and self.area is not None:
            self.area.remove_tick_callback(self.motion_tick_id)
            self.motion_tick_id = 0
        self.close_cursor()
        self.close_fb()
        self.frame_mv = None
        if self.in_fh:
            self.in_fh.close()
            self.in_fh = None
        Gtk.main_quit()


def default_fb_path():
    if os.path.exists("/dev/xnu-fb") and os.access("/dev/xnu-fb", os.R_OK):
        return "/dev/xnu-fb"
    return "/dev/shm/xnu-x86-fb.raw"


def default_cursor_path():
    return "/dev/xnu-cursor"


def default_input_path():
    if os.path.exists("/dev/xnu-input") and os.access("/dev/xnu-input", os.W_OK):
        return "/dev/xnu-input"
    return "/var/tmp/xnu-x86-input"


def main():
    ap = argparse.ArgumentParser(description="Live GTK3 viewer for hosted macOS (/dev/xnu-fb zero-copy + /dev/xnu-input)")
    ap.add_argument("--fb", default=None, help="Framebuffer source (default: /dev/xnu-fb, fallback /dev/shm/xnu-x86-fb.raw)")
    ap.add_argument("--cursor", default=None, help="Cursor SHM source (default: /dev/xnu-cursor if readable)")
    ap.add_argument("--input", default=None, help="HID input sink (default: /dev/xnu-input, fallback /var/tmp/xnu-x86-input)")
    ap.add_argument("--width", type=int, default=1280)
    ap.add_argument("--height", type=int, default=800)
    ap.add_argument("--fps", type=int, default=60)
    ap.add_argument("--no-gl", action="store_true", help="Disable Gtk.GLArea hardware presentation and use Cairo")
    args = ap.parse_args()

    use_gl = (not args.no_gl) and (os.environ.get("XNU_VIEWER_NO_GL") != "1")
    win = XnuViewer(
        args.fb or default_fb_path(),
        args.cursor if args.cursor is not None else default_cursor_path(),
        args.input or default_input_path(),
        args.width,
        args.height,
        args.fps,
        use_gl=use_gl,
    )
    win.show_all()
    Gtk.main()


if __name__ == "__main__":
    main()
