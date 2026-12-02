#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# console-send-file.sh LOCAL REMOTE: types LOCAL into the hosted macOS console shell as short base64 lines (one every
# 0.3 s, so the tty input queue never overflows: one long typed line gets mangled by the line editor), decoded to REMOTE.
# The console's channel is opened once for the whole file; when it cannot be opened (somebody has it: EBUSY) or stops
# taking the lines (the run is over: EPIPE), the script ends there with that error and a status that is not 0.
P=$(cd "$(dirname "$0")/.." && pwd)	# no cd there: LOCAL is a path of the caller's
f=$1; r=$2
[ -f "$f" ] || { echo "$f: no such file" >&2; exit 1; }	# before anything is typed: the lines below remove REMOTE
# ... and encoded whole before the channel is opened: a file that cannot be read to its end types nothing either
b=$(base64 < "$f" | tr -d '\n'; exit "${PIPESTATUS[0]}") || { echo "$f: could not be read and encoded" >&2; exit 1; }
{ echo "rm -f $r.b64"
  printf %s "$b" | fold -w 100 | while read -r l || [ -n "$l" ]; do echo "echo $l >> $r.b64"; done
  echo "base64 -D -i $r.b64 -o $r"
} | bash "$P/scripts/vm.sh" 'sudo bash -c "exec 3> /dev/xnu-chan0 || exit 1; while IFS= read -r l; do printf \"%s\\n\" \"\$l\" >&3 || exit 1; sleep 0.3; done"'
