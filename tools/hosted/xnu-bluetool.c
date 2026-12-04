// SPDX-License-Identifier: GPL-2.0-only
//
// xnu-bluetool — minimal com.apple.BlueTool Mach XPC responder for hosted macOS.
//
// On Apple hardware, bluetoothd calls com.apple.BlueTool ("boot" / "init" /
// "deepsleep") to flash Broadcom firmware over UART/PCIe before opening
// /dev/cu.BLTH. On xnulinux, the host Linux kernel has already loaded the
// controller firmware and xnud bridges the ready HCI controller to /dev/cu.BLTH
// over HCI_CHANNEL_USER. This demand-launched daemon answers bluetoothd's
// firmware-boot XPC requests with result=0 so bluetoothd proceeds straight to
// H4 initialization on /dev/cu.BLTH.

#include <dispatch/dispatch.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <xpc/xpc.h>

extern char **environ;
static int g_served_any = 0;

static void handle_peer_event(xpc_connection_t peer, xpc_object_t event)
{
    xpc_type_t type = xpc_get_type(event);
    if (type == XPC_TYPE_ERROR)
        return;
    if (type != XPC_TYPE_DICTIONARY)
        return;

    g_served_any = 1;

    xpc_object_t reply = xpc_dictionary_create_reply(event);
    if (!reply)
        return;

    xpc_dictionary_set_int64(reply, "result", 0);
    xpc_dictionary_set_string(reply, "firmware", "xnulinux-hci");
    xpc_dictionary_set_int64(reply, "manufacturer", 0);
    xpc_dictionary_set_string(reply, "output", "");

    xpc_connection_send_message(peer, reply);
    xpc_release(reply);
}

int main(void)
{
    dispatch_queue_t q = dispatch_queue_create("xnulinux.bluetool", DISPATCH_QUEUE_SERIAL);
    xpc_connection_t listener = xpc_connection_create_mach_service(
        "com.apple.BlueTool", q, XPC_CONNECTION_MACH_SERVICE_LISTENER);
    if (!listener) {
        fprintf(stderr, "xnu-bluetool: failed to bind com.apple.BlueTool\n");
        return 1;
    }

    xpc_connection_set_event_handler(listener, ^(xpc_object_t obj) {
        if (xpc_get_type(obj) != XPC_TYPE_CONNECTION)
            return;
        xpc_connection_t peer = (xpc_connection_t)obj;
        xpc_connection_set_target_queue(peer, q);
        xpc_connection_set_event_handler(peer, ^(xpc_object_t event) {
            handle_peer_event(peer, event);
        });
        xpc_connection_resume(peer);
    });

    xpc_connection_resume(listener);

    /*
     * On cold boot, /System/Library/LaunchDaemons/com.apple.bluetoothd.plist
     * starts before /Library/LaunchDaemons/xnulinux.bluetool.plist is loaded,
     * so bluetoothd's first BlueTool lookup can time out and leave the stack
     * idle. If no client connected within 2 s of RunAtLoad, trigger a single
     * launchd respawn of bluetoothd now that com.apple.BlueTool is active.
     */
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), q, ^{
        if (g_served_any)
            return;
        char *argv[] = {
            "/bin/launchctl", "kill", "SIGKILL", "system/com.apple.bluetoothd", NULL
        };
        pid_t pid = 0;
        if (posix_spawn(&pid, argv[0], NULL, NULL, argv, environ) == 0 && pid > 0) {
            int st = 0;
            (void)waitpid(pid, &st, 0);
        }
    });

    dispatch_main();
    return 0;
}
