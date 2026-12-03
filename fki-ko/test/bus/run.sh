#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Run FKI v6 fki_shm.c and fki_bus.c directly in user space under ASan + UBSan.
set -euo pipefail
D=$(cd "$(dirname "$0")" && pwd)
W=${W:-$D/build}
rm -rf "$W/linux"
mkdir -p "$W/linux"
for src in "$D/../../fki_shm.c" "$D/../../fki_bus.c"; do
	for h in $(sed -n 's|^#include <linux/\(.*\)>.*|\1|p' "$src"); do
		case "$h" in
			ioctl.h|types.h|falloc.h) continue ;;
		esac
		echo '#include "host.h"' > "$W/linux/$h"
	done
done

${CC:-cc} -O1 -g -pthread -fsanitize=address,undefined -fno-sanitize-recover=undefined \
	-Wall -Wextra -Werror -Wno-unused-parameter -Wno-pointer-arith \
	-I"$W" -I"$D" -I"$D/../.." "$D/test.c" -o "$W/bustest"
"$W/bustest"
