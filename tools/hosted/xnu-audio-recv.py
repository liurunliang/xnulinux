#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Receive 48 kHz stereo s16le UDP PCM from macOS XnuAudio.driver and play into PipeWire/PulseAudio.

Automatically routes into the active default PipeWire sink (including Sunshine's
sink-sunshine-stereo when streaming to Moonlight). Closes the playback stream
when macOS stops sending audio so it uses ~0% CPU when idle.
"""
import argparse
import os
import select
import signal
import socket
import subprocess
import sys
import time


def open_player():
    if os.path.exists("/usr/bin/pw-cat"):
        cmd = [
            "pw-cat",
            "--playback",
            "--raw",
            "--rate", "48000",
            "--channels", "2",
            "--format", "s16",
            "--latency", "40ms",
            "-P", "node.name=xnulinux-macos media.name=macOS",
            "-",
        ]
    else:
        cmd = [
            "pacat",
            "--playback",
            "--raw",
            "--rate=48000",
            "--channels=2",
            "--format=s16le",
            "--latency-msec=40",
            "--stream-name=macOS (XNULinux)",
        ]
    return subprocess.Popen(cmd, stdin=subprocess.PIPE, stderr=subprocess.DEVNULL)


def main():
    ap = argparse.ArgumentParser(description="UDP PCM receiver for macOS XnuAudio.driver -> PipeWire")
    ap.add_argument("--bind", default="0.0.0.0")
    ap.add_argument("--port", type=int, default=4713)
    ap.add_argument("--idle-close", type=float, default=3.0, help="seconds of silence before closing pw-cat")
    args = ap.parse_args()

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 524288)
    sock.bind((args.bind, args.port))
    sock.setblocking(False)

    proc = None
    last_rx = 0.0
    running = True

    def stop(_sig, _frm):
        nonlocal running
        running = False

    signal.signal(signal.SIGINT, stop)
    signal.signal(signal.SIGTERM, stop)

    print(f"xnu-audio-recv: listening on {args.bind}:{args.port} (48kHz s16le stereo -> PipeWire)", flush=True)

    try:
        while running:
            r, _, _ = select.select([sock], [], [], 0.5)
            now = time.monotonic()
            if r:
                while True:
                    try:
                        data = sock.recv(65536)
                    except BlockingIOError:
                        break
                    if not data:
                        break
                    # Trim to exact 4-byte stereo s16le frame boundary
                    n = len(data) & ~3
                    if n == 0:
                        continue
                    last_rx = now
                    if proc is None or proc.poll() is not None:
                        proc = open_player()
                    try:
                        proc.stdin.write(data[:n])
                    except (BrokenPipeError, OSError):
                        try:
                            proc.kill()
                        except OSError:
                            pass
                        proc = None
            elif proc is not None and (now - last_rx) > args.idle_close:
                try:
                    proc.stdin.close()
                    proc.wait(timeout=1.0)
                except Exception:
                    proc.kill()
                proc = None
    finally:
        if proc is not None:
            try:
                proc.stdin.close()
                proc.wait(timeout=1.0)
            except Exception:
                proc.kill()
        sock.close()


if __name__ == "__main__":
    main()
