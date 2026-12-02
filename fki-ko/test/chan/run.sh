#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# fki's byte channels (../../fki_chan.c, as it is) in user space, with AddressSanitizer and UndefinedBehaviorSanitizer:
# test.c is the device's opener and the foreign kernel at once, host.h what fki_chan.c uses of Linux. Any host, gcc or
# clang (CC).
set -euo pipefail
D=$(cd "$(dirname "$0")" && pwd)
W=${W:-$D/build}; mkdir -p "$W/linux"
# every Linux header fki_chan.c includes is host.h
for h in $(sed -n 's|^#include <linux/\(.*\)>.*|\1|p' "$D/../../fki_chan.c"); do echo '#include "host.h"' > "$W/linux/$h"; done
${CC:-cc} -O1 -g -pthread -fsanitize=address,undefined -fno-sanitize-recover=undefined -Wall -Wextra -Wno-unused-parameter \
	-Wno-pointer-arith -I"$W" -I"$D" -I"$D/../.." "$D/test.c" -o "$W/chantest" > "$W/build.log" 2>&1 || { head -60 "$W/build.log"; exit 1; }
[ ! -s "$W/build.log" ] || { head -60 "$W/build.log"; exit 1; }	# a warning is an error
"$W/chantest"
