// SPDX-License-Identifier: MIT
/*
 * xnu_hostctl_proto.h: Shared constants for the xnulinux Host Control Bridge
 * (Phase 3.1) over XnuChan channel 1 (/dev/xnu-chan1 <-> /dev/xnuchan1).
 *
 * Framing: UTF-8 NDJSON (one single-line JSON object terminated by '\n').
 *   Request:  {"id":1,"op":"status"}\n
 *   Response: {"id":1,"ok":true,...}\n
 *
 * Operations:
 *   ping            -> {"id":N,"ok":true,"version":1}
 *   status          -> host telemetry, net/wifi state, audio outputs, extdisks, power
 *   wifi_scan       -> {"rescan":true|false} -> deduplicated SSID list sorted by signal
 *   wifi_connect    -> {"ssid":"...","password":"..."} -> connect & save profile
 *   wifi_disconnect -> disconnect active Wi-Fi station
 *   wifi_forget     -> {"ssid":"..."} -> delete saved Wi-Fi profile
 *   wifi_radio      -> {"enabled":true|false} -> toggle Wi-Fi radio
 *   audio_set       -> {"device":"auto"|"plughw:C,D"} -> switch live audio output
 *   disk_eject      -> {"slot":0..7} -> detach external disk slot
 *   rescue_console  -> suspend DRM/evdev & switch to TTY1 rescue console
 *   reboot_linux    -> arm GRUB next-boot default Linux entry (macOS then restarts cleanly)
 */
#ifndef XNU_HOSTCTL_PROTO_H
#define XNU_HOSTCTL_PROTO_H

#define XNU_HOSTCTL_VERSION      1U
#define XNU_HOSTCTL_HOST_DEV     "/dev/xnu-chan1"
#define XNU_HOSTCTL_GUEST_DEV    "/dev/xnuchan1"
#define XNU_HOSTCTL_MAX_LINE     65536U

#endif /* XNU_HOSTCTL_PROTO_H */
