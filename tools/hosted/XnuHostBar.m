// SPDX-License-Identifier: GPL-2.0-only
/*
 * XnuHostBar.m: Native macOS menu bar Host Control utility for xnulinux
 * (Phase 3.1).
 *
 * Talks to xnud's xnud_hostctl backend over XnuChan channel 1 (/dev/xnuchan1,
 * uid 501, mode 0600) using line-delimited JSON (NDJSON). Performs zero idle
 * background polling: host status and Wi-Fi lists are fetched on demand when
 * the user opens the menu bar popover.
 */
#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#include <errno.h>
#include <fcntl.h>
#include <notify.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/select.h>
#include <unistd.h>

#include "xnu_hostctl_proto.h"

@interface XnuHostCtlClient : NSObject {
	int _fd;
	int64_t _nextId;
	NSMutableData *_rxBuf;
}
- (BOOL)ensureOpen;
- (void)closeChannel;
- (NSDictionary *)callOp:(NSString *)op
		  params:(NSDictionary *)params
	       timeoutMs:(int)timeoutMs
		   error:(NSString **)errOut;
@end

@implementation XnuHostCtlClient

- (instancetype)init {
	if ((self = [super init])) {
		_fd = -1;
		_nextId = 1;
		_rxBuf = [NSMutableData dataWithCapacity:4096];
	}
	return self;
}

- (void)dealloc {
	[self closeChannel];
}

- (void)closeChannel {
	if (_fd >= 0) {
		close(_fd);
		_fd = -1;
	}
	[_rxBuf setLength:0];
}

- (BOOL)ensureOpen {
	if (_fd >= 0)
		return YES;
	int fd = open(XNU_HOSTCTL_GUEST_DEV, O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0)
		return NO;
	(void)fcntl(fd, F_SETNOSIGPIPE, 1);
	_fd = fd;
	[_rxBuf setLength:0];
	return YES;
}

- (BOOL)writeAllBytes:(const uint8_t *)bytes length:(size_t)len timeoutMs:(int)timeoutMs {
	size_t off = 0;
	while (off < len) {
		ssize_t w = write(_fd, bytes + off, len - off);
		if (w > 0) {
			off += (size_t)w;
			continue;
		}
		if (w < 0 && errno == EINTR)
			continue;
		if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			fd_set wfds;
			FD_ZERO(&wfds);
			FD_SET(_fd, &wfds);
			struct timeval tv = {
				.tv_sec = timeoutMs / 1000,
				.tv_usec = (timeoutMs % 1000) * 1000,
			};
			int sr = select(_fd + 1, NULL, &wfds, NULL, &tv);
			if (sr <= 0)
				return NO;
			continue;
		}
		return NO;
	}
	return YES;
}

- (NSData *)readLineWithTimeoutMs:(int)timeoutMs {
	NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:(double)timeoutMs / 1000.0];
	for (;;) {
		const uint8_t *p = (const uint8_t *)_rxBuf.bytes;
		size_t n = _rxBuf.length;
		const uint8_t *nl = n ? memchr(p, '\n', n) : NULL;
		if (nl) {
			size_t lineLen = (size_t)(nl - p);
			NSData *line = [NSData dataWithBytes:p length:lineLen];
			[_rxBuf replaceBytesInRange:NSMakeRange(0, lineLen + 1) withBytes:NULL length:0];
			return line;
		}
		NSTimeInterval rem = [deadline timeIntervalSinceNow];
		if (rem <= 0.0)
			return nil;

		fd_set rfds;
		FD_ZERO(&rfds);
		FD_SET(_fd, &rfds);
		struct timeval tv = {
			.tv_sec = (time_t)rem,
			.tv_usec = (suseconds_t)((rem - (double)(time_t)rem) * 1000000.0),
		};
		if (tv.tv_sec == 0 && tv.tv_usec < 10000)
			tv.tv_usec = 10000;
		int sr = select(_fd + 1, &rfds, NULL, NULL, &tv);
		if (sr < 0) {
			if (errno == EINTR)
				continue;
			[self closeChannel];
			return nil;
		}
		if (sr == 0)
			continue;

		uint8_t tmp[4096];
		ssize_t r = read(_fd, tmp, sizeof(tmp));
		if (r > 0) {
			if (_rxBuf.length + (size_t)r > XNU_HOSTCTL_MAX_LINE) {
				[self closeChannel];
				return nil;
			}
			[_rxBuf appendBytes:tmp length:(NSUInteger)r];
		} else if (r == 0) {
			[self closeChannel];
			return nil;
		} else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
			[self closeChannel];
			return nil;
		}
	}
}

- (NSDictionary *)callOp:(NSString *)op
		  params:(NSDictionary *)params
	       timeoutMs:(int)timeoutMs
		   error:(NSString **)errOut {
	for (int attempt = 0; attempt < 2; attempt++) {
		if (![self ensureOpen]) {
			if (errOut)
				*errOut = @"Host control channel (/dev/xnuchan1) unavailable";
			return nil;
		}
		int64_t reqId = _nextId++;
		NSMutableDictionary *req = [NSMutableDictionary dictionary];
		if (params)
			[req addEntriesFromDictionary:params];
		req[@"id"] = @(reqId);
		req[@"op"] = op;

		NSError *jerr = nil;
		NSData *json = [NSJSONSerialization dataWithJSONObject:req options:0 error:&jerr];
		if (!json) {
			if (errOut)
				*errOut = jerr.localizedDescription ?: @"JSON encode error";
			return nil;
		}
		NSMutableData *wire = [NSMutableData dataWithData:json];
		const uint8_t nl = '\n';
		[wire appendBytes:&nl length:1];

		if (![self writeAllBytes:wire.bytes length:wire.length timeoutMs:2000]) {
			[self closeChannel];
			if (attempt == 0)
				continue;
			if (errOut)
				*errOut = @"Host control channel disconnected";
			return nil;
		}

		NSData *line = [self readLineWithTimeoutMs:timeoutMs];
		if (!line) {
			if (attempt == 0 && _fd < 0)
				continue;
			if (errOut)
				*errOut = @"Timed out waiting for host response";
			return nil;
		}

		id obj = [NSJSONSerialization JSONObjectWithData:line options:0 error:&jerr];
		if (![obj isKindOfClass:[NSDictionary class]]) {
			if (errOut)
				*errOut = @"Invalid JSON reply from host";
			return nil;
		}
		NSDictionary *rep = (NSDictionary *)obj;
		if (![rep[@"ok"] boolValue]) {
			if (errOut)
				*errOut = [rep[@"err"] isKindOfClass:[NSString class]]
					  ? rep[@"err"] : @"Host request failed";
			return nil;
		}
		return rep;
	}
	return nil;
}

@end

@interface XnuHostBarDelegate : NSObject <NSApplicationDelegate, NSMenuDelegate> {
	NSStatusItem *_statusItem;
	NSMenu *_menu;
	XnuHostCtlClient *_client;
	dispatch_queue_t _rpcQueue;
	NSTimer *_openRefreshTimer;
	int _netNotifyToken;
	BOOL _menuOpen;
	BOOL _busy;
	NSString *_busyMessage;
	NSString *_lastError;
	NSDictionary *_status;
	NSArray<NSDictionary *> *_networks;
}
@end

@implementation XnuHostBarDelegate

- (void)applicationDidFinishLaunching:(NSNotification *)note {
	(void)note;
	signal(SIGPIPE, SIG_IGN);
	_netNotifyToken = NOTIFY_TOKEN_INVALID;
	_client = [[XnuHostCtlClient alloc] init];
	_rpcQueue = dispatch_queue_create("org.xnulinux.hostbar.rpc", DISPATCH_QUEUE_SERIAL);

	_statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
	_menu = [[NSMenu alloc] initWithTitle:@"xnulinux Host"];
	_menu.delegate = self;
	_menu.autoenablesItems = NO;
	_statusItem.menu = _menu;

	[self updateStatusIcon];
	[self rebuildMenu];
	/* Single initial status fetch + event-driven Darwin network change notification
	 * (zero idle polling when menu is closed). */
	__weak XnuHostBarDelegate *weakSelf = self;
	if (notify_register_dispatch("com.apple.system.config.network_change",
				     &_netNotifyToken,
				     dispatch_get_main_queue(),
				     ^(int token) {
		(void)token;
		XnuHostBarDelegate *strongSelf = weakSelf;
		if (strongSelf && !strongSelf->_busy)
			[strongSelf refreshStatusAndWifiRescan:NO];
	}) != NOTIFY_STATUS_OK) {
		_netNotifyToken = NOTIFY_TOKEN_INVALID;
	}
	[self refreshStatusAndWifiRescan:NO];
}

- (void)applicationWillTerminate:(NSNotification *)note {
	(void)note;
	if (_netNotifyToken != NOTIFY_TOKEN_INVALID) {
		notify_cancel(_netNotifyToken);
		_netNotifyToken = NOTIFY_TOKEN_INVALID;
	}
}

- (void)updateStatusIcon {
	NSStatusBarButton *btn = _statusItem.button;
	if (!btn)
		return;
	NSString *symName = @"network";
	NSString *tooltip = @"xnulinux Host Control";
	if (_status) {
		NSDictionary *net = _status[@"net"];
		BOOL wifiConn = [net[@"wifi_connected"] boolValue];
		BOOL ethConn = [net[@"eth_connected"] boolValue];
		BOOL wifiOn = [net[@"wifi_enabled"] boolValue];
		if (wifiConn) {
			symName = @"wifi";
			tooltip = [NSString stringWithFormat:@"Host Wi-Fi: %@ (%@%%)",
				   net[@"wifi_ssid"] ?: @"", net[@"wifi_signal"] ?: @0];
		} else if (ethConn) {
			symName = @"network";
			tooltip = [NSString stringWithFormat:@"Host Ethernet: %@ (%@)",
				   net[@"eth_dev"] ?: @"", net[@"eth_ip"] ?: @""];
		} else if (!wifiOn && [net[@"wifi_dev"] length] > 0) {
			symName = @"wifi.slash";
			tooltip = @"Host Wi-Fi Off";
		} else {
			symName = @"wifi.exclamationmark";
			tooltip = @"Host Network Disconnected";
		}
	}
	NSImage *img = [NSImage imageWithSystemSymbolName:symName accessibilityDescription:@"xnulinux Host"];
	if (img) {
		[img setTemplate:YES];
		btn.image = img;
		btn.title = @"";
	} else {
		btn.image = nil;
		btn.title = @"Host";
	}
	btn.toolTip = tooltip;
}

static NSString *signalBars(NSInteger sig) {
	if (sig >= 75) return @"●●●●";
	if (sig >= 50) return @"●●●○";
	if (sig >= 25) return @"●●○○";
	return @"●○○○";
}

- (NSMenuItem *)headerItem:(NSString *)title {
	NSMenuItem *it = [[NSMenuItem alloc] initWithTitle:title action:nil keyEquivalent:@""];
	it.enabled = NO;
	NSFont *f = [NSFont boldSystemFontOfSize:11.0];
	it.attributedTitle = [[NSAttributedString alloc] initWithString:title
							     attributes:@{
								     NSFontAttributeName: f,
								     NSForegroundColorAttributeName: [NSColor secondaryLabelColor],
							     }];
	return it;
}

- (NSMenuItem *)infoItem:(NSString *)title {
	NSMenuItem *it = [[NSMenuItem alloc] initWithTitle:title action:nil keyEquivalent:@""];
	it.enabled = NO;
	return it;
}

- (void)rebuildMenu {
	[_menu removeAllItems];

	[_menu addItem:[self headerItem:@"xnulinux Host Control"]];
	if (_busy && _busyMessage.length > 0) {
		[_menu addItem:[self infoItem:_busyMessage]];
	} else if (_lastError.length > 0 && !_status) {
		[_menu addItem:[self infoItem:[NSString stringWithFormat:@"Offline: %@", _lastError]]];
	}

	if (_status) {
		NSDictionary *net = _status[@"net"];
		NSDictionary *host = _status[@"host"];
		NSDictionary *power = _status[@"power"];
		NSArray *disks = [_status[@"disks"] isKindOfClass:[NSArray class]] ? _status[@"disks"] : @[];

		/* --- Network & Wi-Fi --- */
		[_menu addItem:[NSMenuItem separatorItem]];
		[_menu addItem:[self headerItem:@"Host Network & Wi-Fi"]];

		if ([net[@"eth_connected"] boolValue]) {
			NSString *eth = [NSString stringWithFormat:@"Ethernet (%@): %@",
					 net[@"eth_dev"] ?: @"eth", net[@"eth_ip"] ?: @"connected"];
			[_menu addItem:[self infoItem:eth]];
		}

		NSString *wifiBe = [net[@"backend"] isKindOfClass:[NSString class]] ? net[@"backend"] : @"none";
		NSString *wifiDev = [net[@"wifi_dev"] isKindOfClass:[NSString class]] ? net[@"wifi_dev"] : @"";
		BOOL wifiAvail = (![wifiBe isEqualToString:@"none"] && wifiDev.length > 0);
		if (wifiAvail) {
			BOOL wifiOn = [net[@"wifi_enabled"] boolValue];
			NSString *toggleTitle = wifiOn ? @"Turn Wi-Fi Off" : @"Turn Wi-Fi On";
			NSMenuItem *tog = [[NSMenuItem alloc] initWithTitle:toggleTitle
								     action:@selector(onToggleWifi:)
							      keyEquivalent:@""];
			tog.target = self;
			tog.representedObject = @(!wifiOn);
			tog.enabled = !_busy;
			[_menu addItem:tog];

			if (wifiOn) {
				if ([net[@"wifi_connected"] boolValue]) {
					NSString *ssid = net[@"wifi_ssid"] ?: @"";
					NSString *ip = net[@"wifi_ip"] ?: @"";
					NSString *cur = [NSString stringWithFormat:@"Connected: %@%@",
							 ssid, ip.length ? [NSString stringWithFormat:@" (%@)", ip] : @""];
					[_menu addItem:[self infoItem:cur]];

					NSMenuItem *disc = [[NSMenuItem alloc] initWithTitle:@"Disconnect Wi-Fi"
										      action:@selector(onWifiDisconnect:)
									       keyEquivalent:@""];
					disc.target = self;
					disc.enabled = !_busy;
					[_menu addItem:disc];

					if (ssid.length > 0) {
						NSMenuItem *fgt = [[NSMenuItem alloc] initWithTitle:[NSString stringWithFormat:@"Forget \"%@\"", ssid]
											     action:@selector(onWifiForget:)
										      keyEquivalent:@""];
						fgt.target = self;
						fgt.representedObject = ssid;
						fgt.enabled = !_busy;
						[_menu addItem:fgt];
					}
				}

				if (_networks.count > 0) {
					NSUInteger shown = 0;
					for (NSDictionary *n in _networks) {
						if (shown >= 12)
							break;
						NSString *ssid = n[@"ssid"];
						if (![ssid isKindOfClass:[NSString class]] || ssid.length == 0)
							continue;
						NSInteger sig = [n[@"signal"] integerValue];
						NSString *sec = [n[@"security"] isKindOfClass:[NSString class]] ? n[@"security"] : @"Open";
						BOOL isOpen = [sec caseInsensitiveCompare:@"Open"] == NSOrderedSame;
						BOOL isConn = [n[@"connected"] boolValue];
						BOOL isSaved = [n[@"saved"] boolValue];
						NSString *savedTag = (isSaved && !isConn) ? @" (saved)" : @"";
						NSString *title = [NSString stringWithFormat:@"%@   %@%@",
								   ssid, signalBars(sig), savedTag];
						NSMenuItem *ni = [[NSMenuItem alloc] initWithTitle:title
											    action:@selector(onSelectWifi:)
										     keyEquivalent:@""];
						NSImage *wimg = [NSImage imageWithSystemSymbolName:(isOpen ? @"wifi" : @"lock.fill")
											   accessibilityDescription:sec];
						if (wimg) {
							[wimg setTemplate:YES];
							ni.image = wimg;
						}
						ni.target = self;
						ni.representedObject = n;
						ni.state = isConn ? NSControlStateValueOn : NSControlStateValueOff;
						ni.enabled = !_busy && !isConn;
						[_menu addItem:ni];
						shown++;
					}
				} else {
					[_menu addItem:[self infoItem:@"No Wi-Fi networks scanned yet"]];
				}

				NSMenuItem *rescan = [[NSMenuItem alloc] initWithTitle:@"Rescan Wi-Fi Networks"
										action:@selector(onWifiRescan:)
									 keyEquivalent:@""];
				rescan.target = self;
				rescan.enabled = !_busy;
				[_menu addItem:rescan];
			}
		} else {
			[_menu addItem:[self infoItem:@"Wi-Fi: unavailable on host"]];
		}

		/* --- Attached External USB Disks (only shown when present; also native in Finder) --- */
		if (disks.count > 0) {
			[_menu addItem:[NSMenuItem separatorItem]];
			[_menu addItem:[self headerItem:@"External Disks"]];
			for (NSDictionary *dk in disks) {
				NSNumber *slot = dk[@"slot"];
				NSString *path = [dk[@"path"] isKindOfClass:[NSString class]] ? dk[@"path"] : @"disk";
				NSString *vendor = [dk[@"vendor"] isKindOfClass:[NSString class]] ? dk[@"vendor"] : @"";
				NSString *model = [dk[@"model"] isKindOfClass:[NSString class]] ? dk[@"model"] : @"";
				NSString *label = path;
				if (vendor.length > 0 && model.length > 0)
					label = [NSString stringWithFormat:@"%@ %@", vendor, model];
				else if (model.length > 0)
					label = model;
				double gb = [dk[@"size_mb"] doubleValue] / 1024.0;
				BOOL ro = [dk[@"ro"] boolValue];
				NSString *t = [NSString stringWithFormat:@"Eject %@ (%.1f GB, %s)",
					       label, gb, ro ? "RO" : "RW"];
				NSMenuItem *di = [[NSMenuItem alloc] initWithTitle:t
									    action:@selector(onEjectDisk:)
								     keyEquivalent:@""];
				di.target = self;
				di.representedObject = slot;
				di.enabled = !_busy;
				[_menu addItem:di];
			}
		}

		/* --- Native macOS System Settings shortcuts (Audio & Network are natively integrated) --- */
		[_menu addItem:[NSMenuItem separatorItem]];
		NSMenuItem *sndPref = [[NSMenuItem alloc] initWithTitle:@"Sound Settings…"
								 action:@selector(onOpenSoundSettings:)
							  keyEquivalent:@""];
		sndPref.target = self;
		[_menu addItem:sndPref];

		NSMenuItem *netPref = [[NSMenuItem alloc] initWithTitle:@"Network Settings…"
								 action:@selector(onOpenNetworkSettings:)
							  keyEquivalent:@""];
		netPref.target = self;
		[_menu addItem:netPref];

		/* --- Compact Host Telemetry (temperatures & fan also exposed natively via AppleSMC) --- */
		[_menu addItem:[NSMenuItem separatorItem]];
		[_menu addItem:[self headerItem:@"Host Status"]];
		NSInteger cpuPct = [host[@"cpu_pct"] integerValue];
		double load1 = [host[@"load1"] doubleValue];
		double memUsed = [host[@"mem_used_mb"] doubleValue] / 1024.0;
		double memTot = [host[@"mem_total_mb"] doubleValue] / 1024.0;
		NSMutableString *hwLine = [NSMutableString string];
		if (cpuPct >= 0)
			[hwLine appendFormat:@"CPU %ld%%", (long)cpuPct];
		else
			[hwLine appendFormat:@"Load %.2f", load1];
		if (memTot > 0.0)
			[hwLine appendFormat:@"   RAM %.1f/%.1f GB", memUsed, memTot];
		[_menu addItem:[self infoItem:hwLine]];

		double cpuT = [host[@"cpu_temp_c"] doubleValue];
		double gpuT = [host[@"gpu_temp_c"] doubleValue];
		NSInteger fan = [host[@"fan_rpm"] integerValue];
		if (cpuT >= 0.0 || gpuT >= 0.0 || fan >= 0) {
			NSMutableString *ts = [NSMutableString string];
			if (cpuT >= 0.0) [ts appendFormat:@"CPU %.1f°C", cpuT];
			if (gpuT >= 0.0) [ts appendFormat:@"%@GPU %.1f°C", ts.length ? @"   " : @"", gpuT];
			if (fan >= 0) [ts appendFormat:@"%@Fan %ld RPM", ts.length ? @"   " : @"", (long)fan];
			[_menu addItem:[self infoItem:ts]];
		}
		if ([power[@"battery"] boolValue]) {
			[_menu addItem:[self infoItem:[NSString stringWithFormat:@"Battery %@%% (%s)",
						       power[@"pct"],
						       [power[@"charging"] boolValue] ? "Charging" : "Discharging"]]];
		}

		/* --- Host Actions --- */
		BOOL canRescue = [_status[@"can_rescue"] boolValue];
		BOOL canRebootLinux = [_status[@"can_reboot_linux"] boolValue];
		if (canRescue || canRebootLinux) {
			[_menu addItem:[NSMenuItem separatorItem]];
			[_menu addItem:[self headerItem:@"Host System"]];
			if (canRescue) {
				NSMenuItem *ri = [[NSMenuItem alloc] initWithTitle:@"Switch to Linux Rescue Console (TTY1)…"
									    action:@selector(onRescueConsole:)
								     keyEquivalent:@""];
				ri.target = self;
				ri.enabled = !_busy;
				[_menu addItem:ri];
			}
			if (canRebootLinux) {
				NSMenuItem *li = [[NSMenuItem alloc] initWithTitle:@"Reboot to Linux…"
									    action:@selector(onRebootLinux:)
								     keyEquivalent:@""];
				li.target = self;
				li.enabled = !_busy;
				[_menu addItem:li];
			}
		}
	}

	[_menu addItem:[NSMenuItem separatorItem]];
	NSMenuItem *ref = [[NSMenuItem alloc] initWithTitle:@"Refresh Now"
						     action:@selector(onRefreshNow:)
					      keyEquivalent:@""];
	ref.target = self;
	ref.enabled = !_busy;
	[_menu addItem:ref];
}

- (void)refreshStatusAndWifiRescan:(BOOL)rescan {
	dispatch_async(_rpcQueue, ^{
		NSString *err = nil;
		NSDictionary *st = [self->_client callOp:@"status" params:nil timeoutMs:5000 error:&err];
		NSArray *nets = nil;
		if (st) {
			NSDictionary *net = st[@"net"];
			NSString *be = [net[@"backend"] isKindOfClass:[NSString class]] ? net[@"backend"] : @"none";
			if (![be isEqualToString:@"none"] && [net[@"wifi_enabled"] boolValue]) {
				NSString *werr = nil;
				NSDictionary *wrep = [self->_client callOp:@"wifi_scan"
								    params:@{ @"rescan": @(rescan) }
								 timeoutMs:rescan ? 12000 : 5000
								     error:&werr];
				if (wrep && [wrep[@"networks"] isKindOfClass:[NSArray class]])
					nets = wrep[@"networks"];
			}
		}
		dispatch_async(dispatch_get_main_queue(), ^{
			if (st) {
				self->_status = st;
				self->_lastError = nil;
				if (nets)
					self->_networks = nets;
				else if (![st[@"net"][@"wifi_enabled"] boolValue])
					self->_networks = @[];
			} else if (err) {
				self->_lastError = err;
			}
			self->_busy = NO;
			self->_busyMessage = nil;
			[self updateStatusIcon];
			[self rebuildMenu];
		});
	});
}

- (void)menuWillOpen:(NSMenu *)menu {
	(void)menu;
	_menuOpen = YES;
	[self refreshStatusAndWifiRescan:NO];
	[_openRefreshTimer invalidate];
	_openRefreshTimer = [NSTimer timerWithTimeInterval:3.0
						   repeats:YES
						     block:^(NSTimer *t) {
		(void)t;
		if (self->_menuOpen && !self->_busy)
			[self refreshStatusAndWifiRescan:NO];
	}];
	[[NSRunLoop mainRunLoop] addTimer:_openRefreshTimer forMode:NSRunLoopCommonModes];
}

- (void)menuDidClose:(NSMenu *)menu {
	(void)menu;
	_menuOpen = NO;
	[_openRefreshTimer invalidate];
	_openRefreshTimer = nil;
}

- (void)showAlertTitle:(NSString *)title message:(NSString *)msg {
	[NSApp activateIgnoringOtherApps:YES];
	NSAlert *alert = [[NSAlert alloc] init];
	alert.messageText = title;
	alert.informativeText = msg ?: @"";
	alert.alertStyle = NSAlertStyleWarning;
	[alert addButtonWithTitle:@"OK"];
	[alert runModal];
}

- (void)onRefreshNow:(id)sender {
	(void)sender;
	_busy = YES;
	_busyMessage = @"Refreshing…";
	[self rebuildMenu];
	[self refreshStatusAndWifiRescan:NO];
}

- (void)onWifiRescan:(id)sender {
	(void)sender;
	_busy = YES;
	_busyMessage = @"Scanning Wi-Fi networks…";
	[self rebuildMenu];
	[self refreshStatusAndWifiRescan:YES];
}

- (void)onToggleWifi:(NSMenuItem *)sender {
	BOOL target = [sender.representedObject boolValue];
	_busy = YES;
	_busyMessage = target ? @"Enabling Wi-Fi…" : @"Disabling Wi-Fi…";
	[self rebuildMenu];
	dispatch_async(_rpcQueue, ^{
		NSString *err = nil;
		NSDictionary *rep = [self->_client callOp:@"wifi_radio"
						   params:@{ @"enabled": @(target) }
						timeoutMs:6000
						    error:&err];
		dispatch_async(dispatch_get_main_queue(), ^{
			if (!rep && err)
				[self showAlertTitle:@"Wi-Fi Toggle Failed" message:err];
			[self refreshStatusAndWifiRescan:target];
		});
	});
}

- (void)onSelectWifi:(NSMenuItem *)sender {
	NSDictionary *net = sender.representedObject;
	if (![net isKindOfClass:[NSDictionary class]])
		return;
	NSString *ssid = net[@"ssid"];
	NSString *sec = [net[@"security"] isKindOfClass:[NSString class]] ? net[@"security"] : @"Open";
	BOOL isOpen = [sec caseInsensitiveCompare:@"Open"] == NSOrderedSame;
	BOOL isSaved = [net[@"saved"] boolValue];
	NSString *password = @"";

	if (!isOpen && !isSaved) {
		[NSApp activateIgnoringOtherApps:YES];
		NSAlert *alert = [[NSAlert alloc] init];
		alert.messageText = [NSString stringWithFormat:@"Join Wi-Fi Network \"%@\"", ssid];
		alert.informativeText = [NSString stringWithFormat:@"Enter the %@ password:", sec];
		[alert addButtonWithTitle:@"Join"];
		[alert addButtonWithTitle:@"Cancel"];
		NSSecureTextField *input = [[NSSecureTextField alloc] initWithFrame:NSMakeRect(0, 0, 260, 24)];
		input.placeholderString = @"Password";
		alert.accessoryView = input;
		[alert.window setInitialFirstResponder:input];
		if ([alert runModal] != NSAlertFirstButtonReturn)
			return;
		password = input.stringValue ?: @"";
		if (password.length == 0)
			return;
	}

	_busy = YES;
	_busyMessage = [NSString stringWithFormat:@"Connecting to \"%@\"…", ssid];
	[self rebuildMenu];
	dispatch_async(_rpcQueue, ^{
		NSString *err = nil;
		NSDictionary *rep = [self->_client callOp:@"wifi_connect"
						   params:@{ @"ssid": ssid, @"password": password }
						timeoutMs:16000
						    error:&err];
		dispatch_async(dispatch_get_main_queue(), ^{
			if (!rep && err)
				[self showAlertTitle:[NSString stringWithFormat:@"Failed to Join \"%@\"", ssid]
					     message:err];
			[self refreshStatusAndWifiRescan:NO];
		});
	});
}

- (void)onWifiDisconnect:(id)sender {
	(void)sender;
	_busy = YES;
	_busyMessage = @"Disconnecting Wi-Fi…";
	[self rebuildMenu];
	dispatch_async(_rpcQueue, ^{
		NSString *err = nil;
		NSDictionary *rep = [self->_client callOp:@"wifi_disconnect" params:nil timeoutMs:6000 error:&err];
		dispatch_async(dispatch_get_main_queue(), ^{
			if (!rep && err)
				[self showAlertTitle:@"Disconnect Failed" message:err];
			[self refreshStatusAndWifiRescan:NO];
		});
	});
}

- (void)onWifiForget:(NSMenuItem *)sender {
	NSString *ssid = sender.representedObject;
	if (![ssid isKindOfClass:[NSString class]] || ssid.length == 0)
		return;
	_busy = YES;
	_busyMessage = [NSString stringWithFormat:@"Forgetting \"%@\"…", ssid];
	[self rebuildMenu];
	dispatch_async(_rpcQueue, ^{
		NSString *err = nil;
		NSDictionary *rep = [self->_client callOp:@"wifi_forget"
						   params:@{ @"ssid": ssid }
						timeoutMs:6000
						    error:&err];
		dispatch_async(dispatch_get_main_queue(), ^{
			if (!rep && err)
				[self showAlertTitle:@"Forget Network Failed" message:err];
			[self refreshStatusAndWifiRescan:NO];
		});
	});
}

- (void)onOpenSoundSettings:(id)sender {
	(void)sender;
	NSURL *url = [NSURL URLWithString:@"x-apple.systempreferences:com.apple.Sound-Settings.extension"];
	if (url)
		[[NSWorkspace sharedWorkspace] openURL:url];
}

- (void)onOpenNetworkSettings:(id)sender {
	(void)sender;
	NSURL *url = [NSURL URLWithString:@"x-apple.systempreferences:com.apple.Network-Settings.extension"];
	if (url)
		[[NSWorkspace sharedWorkspace] openURL:url];
}

- (void)onEjectDisk:(NSMenuItem *)sender {
	NSNumber *slot = sender.representedObject;
	if (![slot isKindOfClass:[NSNumber class]])
		return;
	_busy = YES;
	_busyMessage = @"Ejecting external disk…";
	[self rebuildMenu];
	dispatch_async(_rpcQueue, ^{
		NSString *err = nil;
		NSDictionary *rep = [self->_client callOp:@"disk_eject"
						   params:@{ @"slot": slot }
						timeoutMs:5000
						    error:&err];
		dispatch_async(dispatch_get_main_queue(), ^{
			if (!rep && err)
				[self showAlertTitle:@"Disk Eject Failed" message:err];
			[self refreshStatusAndWifiRescan:NO];
		});
	});
}

- (void)onRescueConsole:(id)sender {
	(void)sender;
	[NSApp activateIgnoringOtherApps:YES];
	NSAlert *alert = [[NSAlert alloc] init];
	alert.messageText = @"Switch to Linux Rescue Console (TTY1)?";
	alert.informativeText = @"macOS will keep running in the background. Select [A] in the rescue menu to return to your desktop.";
	[alert addButtonWithTitle:@"Switch to TTY1"];
	[alert addButtonWithTitle:@"Cancel"];
	if ([alert runModal] != NSAlertFirstButtonReturn)
		return;
	dispatch_async(_rpcQueue, ^{
		NSString *err = nil;
		NSDictionary *rep = [self->_client callOp:@"rescue_console" params:nil timeoutMs:5000 error:&err];
		dispatch_async(dispatch_get_main_queue(), ^{
			if (!rep && err)
				[self showAlertTitle:@"Rescue Switch Failed" message:err];
		});
	});
}

- (void)onRebootLinux:(id)sender {
	(void)sender;
	[NSApp activateIgnoringOtherApps:YES];
	NSAlert *alert = [[NSAlert alloc] init];
	alert.messageText = @"Reboot into Linux?";
	alert.informativeText = @"GRUB will be armed to boot the default Linux entry on the next startup, and macOS will restart cleanly.";
	[alert addButtonWithTitle:@"Reboot to Linux"];
	[alert addButtonWithTitle:@"Cancel"];
	if ([alert runModal] != NSAlertFirstButtonReturn)
		return;
	dispatch_async(_rpcQueue, ^{
		NSString *err = nil;
		NSDictionary *rep = [self->_client callOp:@"reboot_linux" params:nil timeoutMs:6000 error:&err];
		dispatch_async(dispatch_get_main_queue(), ^{
			if (!rep) {
				[self showAlertTitle:@"Reboot to Linux Failed" message:err];
				return;
			}
			/* Trigger a clean macOS restart so APFS unmounts cleanly before host reboot. */
			NSTask *task = [[NSTask alloc] init];
			task.launchPath = @"/usr/bin/osascript";
			task.arguments = @[ @"-e", @"tell application \"loginwindow\" to «event aevtrrst»" ];
			NSError *terr = nil;
			if (![task launchAndReturnError:&terr]) {
				[self showAlertTitle:@"Linux Boot Armed"
					     message:@"Next reboot will enter Linux. Please choose Apple Menu → Restart."];
			}
		});
	});
}

@end

int main(void)
{
	@autoreleasepool {
		NSApplication *app = [NSApplication sharedApplication];
		[app setActivationPolicy:NSApplicationActivationPolicyAccessory];
		XnuHostBarDelegate *del = [[XnuHostBarDelegate alloc] init];
		[app setDelegate:del];
		[app run];
	}
	return 0;
}
