#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Build a minimal initramfs containing fki.ko, xnu.ko, and an x86_64 Mach-O image,
# then boot a QEMU/KVM x86_64 Linux 6.12 test VM to run M1 (mode=1) and PML4[511] (mode=3).
#
# Usage:
#   scripts/x86-m1-vm.sh [KERNEL_MACHO]
# Env:
#   TEST_MODE=m7 boot the prepared HFS+ desktop and check DisplayPipe across a WindowServer restart
#   BUILD_ONLY=1 build modules, synthetic Mach-O, and initramfs without launching QEMU
#   KERNEL=/boot/vmlinuz-$(uname -r)
#   GDB=1        expose QEMU gdbstub on tcp::1234
#   WAIT_GDB=1   also pass -S to pause at reset until GDB connects
#   SHELL_VM=1   drop into interactive /bin/sh inside the VM after running tests
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
KVER=${KVER:-$(uname -r)}
if [ -n "${KERNEL:-}" ]; then
  KIMG="$KERNEL"
elif [ -r "/boot/vmlinuz-$KVER" ]; then
  KIMG="/boot/vmlinuz-$KVER"
elif [ -r "/usr/lib/modules/$KVER/vmlinuz" ]; then
  KIMG="/usr/lib/modules/$KVER/vmlinuz"
elif [ -r "/lib/modules/$KVER/vmlinuz" ]; then
  KIMG="/lib/modules/$KVER/vmlinuz"
else
  KIMG="/boot/vmlinuz-$KVER"
fi
KDIR=/lib/modules/$KVER/build
WORK=${WORK:-$ROOT/tests/x86-m1/build}
TEST_MODE=${TEST_MODE:-m1}
REMOTE_GPU=0
case "$TEST_MODE" in
  m1|m2|m3|m3b|m4a|m4c|m5a|m5b) ;;
  m6|m7) REMOTE_GPU=1 ;;
  *) echo "x86-m1-vm: unknown TEST_MODE=$TEST_MODE" >&2; exit 1 ;;
esac
MACHO=${1:-}
M4A_DISK=${M4A_DISK:-$ROOT/build/macos26-intel/macos26-root.hfs}
if [ "$TEST_MODE" = "m7" ]; then
  MACHO=${MACHO:-$ROOT/build/macos26-intel/kc-x86_64.bin}
  TRUSTCACHE=${TRUSTCACHE:-$ROOT/build/macos26-intel/macos26-os.tc}
  [ -r "$MACHO" ] && [ -r "$TRUSTCACHE" ] || {
    echo "x86-m1-vm: m7 needs a linked Intel kernel collection and trust cache" >&2
    exit 1
  }
  [ -r "$M4A_DISK" ] || { echo "x86-m1-vm: missing prepared Intel desktop disk $M4A_DISK" >&2; exit 1; }
  . "$ROOT/scripts/x86-hfs.sh"
  if hfs_is_dirty "$M4A_DISK"; then
    echo "x86-m1-vm: $M4A_DISK is a dirty HFS+ volume. Give M4A_DISK a clean image for m7." >&2
    exit 1
  fi
  CARVE_MB=${CARVE_MB:-4096}
  XNU_CPUS=${XNU_CPUS:-4}
  M4A_IDLE_MAX=${M4A_IDLE_MAX:-0}
fi
CARVE_BASE=${CARVE_BASE:-0x120000000}
CARVE_MB=${CARVE_MB:-512}

mkdir -p "$WORK"

LD64=$(command -v ld64.lld || command -v ld64.lld-19 || true)
BUSYBOX=${BUSYBOX:-$(command -v busybox || ([ -x /usr/lib/initcpio/busybox ] && echo /usr/lib/initcpio/busybox) || true)}
[ -n "$BUSYBOX" ] && [ -x "$BUSYBOX" ] || { echo "x86-m1-vm: missing busybox (install busybox or set BUSYBOX=...)" >&2; exit 1; }

copy_elf_deps() {
  local bin="$1" dst="$2" lib
  ldd "$bin" 2>/dev/null | awk '{
    for (i = 1; i <= NF; i++) {
      if ($i ~ /^\//) { print $i; break }
    }
  }' | while IFS= read -r lib; do
    [ -r "$lib" ] || continue
    mkdir -p "$dst$(dirname "$lib")"
    cp -L "$lib" "$dst$lib"
  done
}

copy_ko() {
  local rel="$1" out="$2"
  local base="/lib/modules/$KVER/$rel"
  if [ -r "/lib/modules/$KVER/modules.builtin" ] && grep -qxF "$rel" "/lib/modules/$KVER/modules.builtin"; then
    return 0
  fi
  if [ -r "$base" ]; then
    cp "$base" "$out"
  elif [ -r "$base.zst" ]; then
    zstd -dc "$base.zst" > "$out"
  elif [ -r "$base.xz" ]; then
    xz -dc "$base.xz" > "$out"
  elif [ -r "$base.gz" ]; then
    gzip -dc "$base.gz" > "$out"
  else
    echo "x86-m1-vm: missing kernel module $base(.zst|.xz|.gz)" >&2
    exit 1
  fi
}

# 1. Build synthetic x86_64 Mach-O M1 test images (slid + 0xffffff8000200000 high-window) if none supplied.
if [ -z "$MACHO" ]; then
  [ -n "$LD64" ] || { echo "x86-m1-vm: missing ld64.lld" >&2; exit 1; }
  echo "=== Building synthetic x86_64 Mach-O M1 test images ==="
  clang -target x86_64-apple-macos15 -ffreestanding -fno-builtin -fno-stack-protector \
    -fno-asynchronous-unwind-tables -O2 -c "$ROOT/tests/x86-m1/m1_kernel.c" -o "$WORK/m1_kernel.o"
  "$LD64" -arch x86_64 -platform_version macos 15.0 15.0 -pie -fixup_chains \
    -e _xnu_m1_entry "$WORK/m1_kernel.o" -o "$WORK/kernel-low.macho"
  # Produce a kernel-space linked image at 0xffffff8000200000 (XNU's real x86_64 link address)
  # with DYLD_CHAINED_PTR_64_OFFSET (format 6) so both mode=1 (slid) and mode=3 (slide=0) work.
  python3 - "$WORK/kernel-low.macho" "$WORK/kernel.macho" <<'PY'
import struct, sys

src, dst = sys.argv[1], sys.argv[2]
data = bytearray(open(src, 'rb').read())
magic, cputype, cpusub, filetype, ncmds, sizeofcmds, flags, res = struct.unpack_from('<8I', data, 0)
assert magic == 0xfeedfacf and cputype == 0x01000007

NEW_BASE = 0xffffff8000200000
OLD_BASE = 0x100000000
DELTA = (NEW_BASE - OLD_BASE) & 0xffffffffffffffff

off = 32
symtab = None
chained = None
segs = []
for _ in range(ncmds):
    cmd, cmdsize = struct.unpack_from('<2I', data, off)
    if cmd == 0x19:  # LC_SEGMENT_64
        segname = data[off+8:off+24].split(b'\0', 1)[0].decode()
        vmaddr, vmsize, fileoff, filesize = struct.unpack_from('<4Q', data, off+24)
        maxprot, initprot, nsects, sflags = struct.unpack_from('<4I', data, off+56)
        if segname != '__PAGEZERO' and vmsize:
            new_vm = (vmaddr + DELTA) & 0xffffffffffffffff
            struct.pack_into('<Q', data, off+24, new_vm)
            segs.append((segname, vmaddr, fileoff, filesize))
            soff = off + 72
            for _s in range(nsects):
                saddr = struct.unpack_from('<Q', data, soff+32)[0]
                struct.pack_into('<Q', data, soff+32, (saddr + DELTA) & 0xffffffffffffffff)
                soff += 80
    elif cmd == 0x2:  # LC_SYMTAB
        symtab = struct.unpack_from('<4I', data, off+8)
    elif cmd == 0x80000034:  # LC_DYLD_CHAINED_FIXUPS
        chained = struct.unpack_from('<2I', data, off+8)
    off += cmdsize

if symtab:
    symoff, nsyms, stroff, strsize = symtab
    for i in range(nsyms):
        eo = symoff + i * 16
        n_strx, n_type, n_sect, n_desc, n_value = struct.unpack_from('<IBBHQ', data, eo)
        if (n_type & 0x0e) == 0x0e and n_value >= OLD_BASE:
            struct.pack_into('<Q', data, eo+8, (n_value + DELTA) & 0xffffffffffffffff)

if chained:
    cf_off, cf_size = chained
    starts_off = struct.unpack_from('<I', data, cf_off + 4)[0]
    seg_count = struct.unpack_from('<I', data, cf_off + starts_off)[0]
    for s in range(seg_count):
        so = struct.unpack_from('<I', data, cf_off + starts_off + 4 + s * 4)[0]
        if not so:
            continue
        si = cf_off + starts_off + so
        page_size, ptr_fmt = struct.unpack_from('<2H', data, si + 4)
        seg_off = struct.unpack_from('<Q', data, si + 8)[0]
        page_count = struct.unpack_from('<H', data, si + 20)[0]
        if ptr_fmt == 2:  # DYLD_CHAINED_PTR_64 -> convert to DYLD_CHAINED_PTR_64_OFFSET (6)
            struct.pack_into('<H', data, si + 6, 6)
            for p in range(page_count):
                pstart = struct.unpack_from('<H', data, si + 22 + p * 2)[0]
                if pstart == 0xffff:
                    continue
                fo = seg_off + p * page_size + pstart
                while True:
                    raw = struct.unpack_from('<Q', data, fo)[0]
                    bind = (raw >> 63) & 1
                    nxt = (raw >> 51) & 0xfff
                    if not bind:
                        target = raw & 0xfffffffff
                        assert target >= OLD_BASE
                        new_target = target - OLD_BASE
                        raw = (raw & ~0xfffffffff) | new_target
                        struct.pack_into('<Q', data, fo, raw)
                    if not nxt:
                        break
                    fo += nxt * 4

open(dst, 'wb').write(data)
print(f'relocated synthetic x86_64 Mach-O to {hex(NEW_BASE)} -> {dst} ({len(data)} bytes)')
PY
  MACHO="$WORK/kernel.macho"
fi

# 2. Build fki.ko and xnu.ko for KVER.
echo "=== Building fki.ko and xnu.ko against $KDIR ==="
make -C "$KDIR" M="$ROOT/fki-ko" modules
make -C "$KDIR" M="$ROOT/xnu-ko" KBUILD_EXTRA_SYMBOLS="$ROOT/fki-ko/Module.symvers" modules

# 3. Assemble minimal initramfs.
INITDIR="$WORK/initramfs"
rm -rf "$INITDIR"
mkdir -p "$INITDIR"/{bin,sbin,dev,proc,sys,tmp,lib/modules,lib/firmware/xnu}
cp "$BUSYBOX" "$INITDIR/bin/busybox"
copy_elf_deps "$BUSYBOX" "$INITDIR"
BB_APPLETS=$("$BUSYBOX" --list 2>/dev/null || true)
for cmd in sh ash mount umount insmod rmmod lsmod dmesg cat ls grep sleep poweroff halt echo head tail printf ip ifconfig ping dd httpd nc stat hexdump wc mkdir cp kill uname; do
  if printf '%s\n' "$BB_APPLETS" | grep -qx "$cmd"; then
    ln -sf busybox "$INITDIR/bin/$cmd"
  elif host_bin=$(command -v "$cmd" 2>/dev/null); then
    cp -L "$host_bin" "$INITDIR/bin/$cmd"
    copy_elf_deps "$host_bin" "$INITDIR"
  fi
done
cp "$ROOT/fki-ko/fki.ko" "$INITDIR/lib/modules/fki.ko"
cp "$ROOT/xnu-ko/xnu.ko" "$INITDIR/lib/modules/xnu.ko"
cp "$MACHO" "$INITDIR/lib/firmware/xnu/kernel.macho"

XNU_EXTRA="${XNU_EXTRA:-}"
HOSTDISK="${HOSTDISK:-}"
TRUSTCACHE="${TRUSTCACHE:-}"
SHARE_DIR="${SHARE_DIR:-}"
M3B_DISK="${M3B_DISK:-x86_64SURamDisk.dmg}"
XNU_CPUS="${XNU_CPUS:-1}"
M3B_BOOT_ARGS="${M3B_BOOT_ARGS:-debug=0x14e serial=3 -v -no_shared_cr3 -pmap_pcid_disable -nomt_core cpus=$XNU_CPUS rd=md0}"
M4A_SNAPSHOT="${M4A_SNAPSHOT:-1}"
M4A_BOOT_ARGS="${M4A_BOOT_ARGS:-debug=0x14e serial=3 -v -no_shared_cr3 -pmap_pcid_disable -nomt_core cpus=$XNU_CPUS rd=md0 amfi_get_out_of_my_way=1 lp-sip0=2050}"
M4C_DISK="${M4C_DISK:-$ROOT/build/macos26-intel/test-data.hfs}"
M4C_SNAPSHOT="${M4C_SNAPSHOT:-1}"
M5_FB_W="${M5_FB_W:-$([ "$TEST_MODE" = "m5b" ] || [ "$REMOTE_GPU" = 1 ] && echo 1280 || echo 640)}"
M5_FB_H="${M5_FB_H:-$([ "$TEST_MODE" = "m5b" ] || [ "$REMOTE_GPU" = 1 ] && echo 800 || echo 480)}"
M5_OUT_DIR="${M5_OUT_DIR:-}"
XM2V_PORT="${XM2V_PORT:-7001}"
if [ "$REMOTE_GPU" = 1 ]; then
  [[ "$M4A_BOOT_ARGS" != *"xm2v-remote="* ]] && M4A_BOOT_ARGS="$M4A_BOOT_ARGS xm2v-remote=1"
  [[ "$M4A_BOOT_ARGS" != *"bt-transport-override="* ]] && M4A_BOOT_ARGS="$M4A_BOOT_ARGS bt-transport-override=10"
fi

# 2b. For TEST_MODE=m3, build the freestanding static x86_64 Mach-O /sbin/launchd if HOSTDISK not given.
if [ "$TEST_MODE" = "m3" ] && [ -z "$HOSTDISK" ]; then
  APPLE_LD="$ROOT/build/dvm/toolchains/linux-x86/toolchain/bin/x86_64-apple-darwin-ld"
  [ -x "$APPLE_LD" ] || { echo "x86-m1-vm: missing $APPLE_LD (run scripts/x86-xnu-build-toolchain.py)" >&2; exit 1; }
  echo "=== Building static x86_64 Mach-O /sbin/launchd for M3a ==="
  clang -target x86_64-apple-macos15 -ffreestanding -fno-builtin -fno-stack-protector \
    -fno-asynchronous-unwind-tables -mno-red-zone -O2 \
    -c "$ROOT/tests/x86-m1/m3_launchd.c" -o "$WORK/m3_launchd.o"
  "$APPLE_LD" -arch x86_64 -static -e __start "$WORK/m3_launchd.o" -o "$WORK/launchd"
  HOSTDISK="$WORK/launchd"
elif [ "$TEST_MODE" = "m5b" ] || [ "$REMOTE_GPU" = 1 ]; then
  if [ "$TEST_MODE" = "m5b" ]; then
    SDK="$ROOT/build/dvm/toolchains/sdks/MacOSX26.1.sdk"
    [ -d "$SDK" ] || { echo "x86-m1-vm: missing $SDK" >&2; exit 1; }
    echo "=== Building macOS x86_64 CoreGraphics/IOFramebuffer demo for M5b ==="
    mkdir -p "$INITDIR/tmp/www"
    clang -target x86_64-apple-macos15 -fuse-ld=lld -Wall -Wextra -Werror \
      -isysroot "$SDK" -F "$SDK/System/Library/Frameworks" \
      -framework IOKit -framework CoreGraphics -framework CoreFoundation -framework CoreText \
      "$ROOT/tests/x86-m1/m5_fb_demo.c" -o "$INITDIR/tmp/www/m5_fb_demo"
  fi
  if [ "$REMOTE_GPU" = 1 ] && [ -n "${M6_PROBE_BIN:-}" ] && [ -f "$M6_PROBE_BIN" ]; then
    mkdir -p "$INITDIR/tmp/www"
    cp "$M6_PROBE_BIN" "$INITDIR/tmp/www/m6_probe"
  fi
  if [ "$REMOTE_GPU" = 1 ] && [ -n "${M6_INPUT_FILE:-}" ] && [ -f "$M6_INPUT_FILE" ]; then
    cp "$M6_INPUT_FILE" "$INITDIR/tmp/m6_input.ev"
  fi
  echo "=== Building xm2v-relay for $TEST_MODE XnuDrm hostcall bridge ==="
  bash "$ROOT/gpu/xnu-m2v-remote/build.sh" relay
  cp "$ROOT/gpu/xnu-m2v-remote/xm2v-relay" "$INITDIR/bin/xm2v-relay"
  copy_elf_deps "$ROOT/gpu/xnu-m2v-remote/xm2v-relay" "$INITDIR"
fi

if [ -n "$HOSTDISK" ]; then
  cp "$HOSTDISK" "$INITDIR/lib/firmware/xnu/hostdisk.img"
fi
if [ -n "$TRUSTCACHE" ]; then
  cp "$TRUSTCACHE" "$INITDIR/lib/firmware/xnu/trustcache.tc"
fi
if [ "$TEST_MODE" = "m3b" ]; then
  mkdir -p "$INITDIR/mnt"
  for ko in \
    "kernel/fs/netfs/netfs.ko" \
    "kernel/net/9p/9pnet.ko" \
    "kernel/net/9p/9pnet_virtio.ko" \
    "kernel/fs/9p/9p.ko"; do
    copy_ko "$ko" "$INITDIR/lib/modules/$(basename "$ko")"
  done
  SHARE_DIR="${SHARE_DIR:-$ROOT/build/macos26-intel}"
elif [ "$TEST_MODE" = "m4a" ] || [ "$TEST_MODE" = "m4c" ] || [ "$TEST_MODE" = "m5a" ] || [ "$TEST_MODE" = "m5b" ] || [ "$REMOTE_GPU" = 1 ]; then
  copy_ko "kernel/drivers/block/virtio_blk.ko" "$INITDIR/lib/modules/virtio_blk.ko"
  if [ "$REMOTE_GPU" = 1 ]; then
    copy_ko "kernel/drivers/net/ethernet/intel/e1000/e1000.ko" "$INITDIR/lib/modules/e1000.ko"
  fi
  if { [ "$TEST_MODE" = "m5a" ] || [ "$TEST_MODE" = "m5b" ] || [ "$REMOTE_GPU" = 1 ]; } && [ -n "$M5_OUT_DIR" ]; then
    mkdir -p "$INITDIR/mnt"
    for ko in \
      "kernel/fs/netfs/netfs.ko" \
      "kernel/net/9p/9pnet.ko" \
      "kernel/net/9p/9pnet_virtio.ko" \
      "kernel/fs/9p/9p.ko"; do
      copy_ko "$ko" "$INITDIR/lib/modules/$(basename "$ko")"
    done
    SHARE_DIR="$M5_OUT_DIR"
  fi
fi

if [ "$TEST_MODE" = "m7" ]; then
  {
    printf "/bin/sh <<'XNU_M7_SCRIPT'\n"
    cat "$ROOT/tests/x86-m1/m7_desktop.sh"
    printf 'XNU_M7_SCRIPT\n'
  } > "$INITDIR/tmp/xnu_cmd.txt"
elif { [ "$TEST_MODE" = "m4a" ] || [ "$TEST_MODE" = "m4c" ] || [ "$TEST_MODE" = "m5a" ] || [ "$TEST_MODE" = "m5b" ] || [ "$REMOTE_GPU" = 1 ]; } && [ -n "${M4A_CONSOLE_CMD:-}" ]; then
  printf '%b' "$M4A_CONSOLE_CMD" > "$INITDIR/tmp/xnu_cmd.txt"
elif [ "$TEST_MODE" = "m3b" ] && [ -n "${M3B_CONSOLE_CMD:-}" ]; then
  printf '%b' "$M3B_CONSOLE_CMD" > "$INITDIR/tmp/xnu_cmd.txt"
fi

cat > "$INITDIR/init" <<EOF
#!/bin/sh
export PATH=/bin:/sbin
mount -t proc none /proc
mount -t sysfs none /sys
mount -t devtmpfs none /dev 2>/dev/null || true

echo "=== xnulinux x86_64 QEMU test VM (TEST_MODE=$TEST_MODE) ==="
uname -a
cat /proc/cmdline

echo "=== [1] insmod fki.ko carve_base=$CARVE_BASE carve_mb=$CARVE_MB ==="
insmod /lib/modules/fki.ko carve_base=$CARVE_BASE carve_mb=$CARVE_MB
RC=\$?
echo "fki.ko rc=\$RC"
if [ "\$RC" -ne 0 ]; then
  dmesg | tail -n 30
  poweroff -f
fi

if [ "$TEST_MODE" = "m4a" ] || [ "$TEST_MODE" = "m4c" ] || [ "$TEST_MODE" = "m5a" ] || [ "$TEST_MODE" = "m5b" ] || [ "$REMOTE_GPU" = 1 ]; then
  echo "=== [2] $TEST_MODE full multi-user macOS 26.7.3 HFS+ boot test ==="
  [ -f /lib/modules/virtio_blk.ko ] && insmod /lib/modules/virtio_blk.ko
  ls -la /dev/vd*
  DISK_ARG=""
  M5_ARGS=""
  if [ "$TEST_MODE" = "m4c" ] || [ "$TEST_MODE" = "m5a" ] || [ "$TEST_MODE" = "m5b" ] || [ "$REMOTE_GPU" = 1 ]; then
    ip addr add 10.77.0.1/24 dev xnu0
    ip link set xnu0 up
    ip addr show xnu0
    [ -b /dev/vdb ] && DISK_ARG="disk=/dev/vdb"
  fi
  RELAY_PID=""
  if [ "$TEST_MODE" = "m5a" ] || [ "$TEST_MODE" = "m5b" ] || [ "$REMOTE_GPU" = 1 ]; then
    mkdir -p /tmp/www
    echo "XNULINUX_X86_HTTP_OK" > /tmp/www/index.html
    httpd -p 10.77.0.1:8080 -h /tmp/www
    if [ -x /tmp/www/m5_fb_demo ]; then
      nc -ll -p 8081 -e /bin/cat /tmp/www/m5_fb_demo &
    fi
    if [ "$REMOTE_GPU" = 1 ] && [ -x /bin/xm2v-relay ]; then
      [ -f /lib/modules/e1000.ko ] && insmod /lib/modules/e1000.ko
      ip link set lo up
      ip addr add 10.0.2.15/24 dev eth0
      ip link set eth0 up
      ip route add default via 10.0.2.2
      CARRIER_WAIT=0
      while [ \$CARRIER_WAIT -lt 15 ]; do
        [ "\$(cat /sys/class/net/eth0/carrier 2>/dev/null || echo 0)" = "1" ] && break
        sleep 1
        CARRIER_WAIT=\$((CARRIER_WAIT + 1))
      done
      echo "e1000 carrier=\$(cat /sys/class/net/eth0/carrier 2>/dev/null || echo ?) after \${CARRIER_WAIT}s"
      sleep 1
      RELAY_TRY=0
      while [ \$RELAY_TRY -lt 5 ]; do
        /bin/xm2v-relay 10.0.2.2 $XM2V_PORT -v &
        RELAY_PID=\$!
        sleep 1
        if kill -0 "\$RELAY_PID" 2>/dev/null; then
          echo "xm2v-relay running (pid=\$RELAY_PID)"
          break
        fi
        RELAY_TRY=\$((RELAY_TRY + 1))
        sleep 1
      done
    elif [ -x /bin/xm2v-relay ]; then
      ip link set lo up
      nc -ll -p 7001 -e /bin/cat &
      sleep 1
      /bin/xm2v-relay 127.0.0.1 7001 -v &
      RELAY_PID=\$!
      sleep 1
    fi
    : > /tmp/xnu_input
    : > /tmp/xnu_fb.raw
    dd if=/dev/zero of=/tmp/xnu_keystore.bin bs=1024 count=1024 2>/dev/null
    M5_ARGS="input_in=/tmp/xnu_input keystore=/tmp/xnu_keystore.bin fb_width=$M5_FB_W fb_height=$M5_FB_H fb_dump=/tmp/xnu_fb.raw fb_dump_ms=500"
    if [ "$REMOTE_GPU" = 0 ]; then
      (sleep 10; printf '\x03\x00\x00\x00\x00\x40\x00\x00\x03\x00\x01\x00\x00\x40\x00\x00\x01\x00\x10\x01\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x01\x00\x10\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x01\x00\x1e\x00\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x01\x00\x1e\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00' >> /tmp/xnu_input) &
    elif [ -f /tmp/m6_input.ev ]; then
      (sleep ${M6_INPUT_DELAY:-75}; cat /tmp/m6_input.ev >> /tmp/xnu_input) &
    fi
  fi
  TC_ARG=""
  [ -f /lib/firmware/xnu/trustcache.tc ] && TC_ARG="trustcache=xnu/trustcache.tc"
  CI_ARG=""
  if [ -f /tmp/xnu_cmd.txt ]; then
    : > /tmp/xnu_cons_in
    CI_ARG="console_in=/tmp/xnu_cons_in"
    if [ "$TEST_MODE" = "m7" ]; then
      # Pace the lines as console-send-file.sh does so the input queue keeps the whole script.
      (sleep ${M4A_CONSOLE_DELAY:-20}; while IFS= read -r line; do
        printf '%s\n' "\$line" >> /tmp/xnu_cons_in
        sleep 0.3
      done < /tmp/xnu_cmd.txt) &
    else
      (sleep ${M4A_CONSOLE_DELAY:-20}; cat /tmp/xnu_cmd.txt >> /tmp/xnu_cons_in) &
    fi
  fi
  insmod /lib/modules/xnu.ko image=xnu/kernel.macho mode=4 ram_mb=$CARVE_MB cpus=$XNU_CPUS idle_max=${M4A_IDLE_MAX:-2000} \
    hostdisk=/dev/vda hostdisk_rw=1 \$DISK_ARG \$M5_ARGS \$TC_ARG \$CI_ARG \
    'boot_args="$M4A_BOOT_ARGS"' \
    $XNU_EXTRA
  RC4=\$?
  echo "xnu.ko mode=4 ($TEST_MODE) rc=\$RC4"
  if { [ "$TEST_MODE" = "m4c" ] || [ "$TEST_MODE" = "m5a" ] || [ "$TEST_MODE" = "m5b" ] || [ "$REMOTE_GPU" = 1 ]; } && [ -d /sys/class/net/xnu0/statistics ]; then
    echo "xnu0 host stats: rx_packets=\$(cat /sys/class/net/xnu0/statistics/rx_packets) tx_packets=\$(cat /sys/class/net/xnu0/statistics/tx_packets)"
  fi
  if { [ "$TEST_MODE" = "m5a" ] || [ "$TEST_MODE" = "m5b" ] || [ "$REMOTE_GPU" = 1 ]; } && [ -f /tmp/xnu_fb.raw ]; then
    FB_BYTES=\$(( $M5_FB_W * $M5_FB_H * 4 ))
    echo "fb_dump stats: size=\$(stat -c %s /tmp/xnu_fb.raw) first16=\$(hexdump -n 16 -e '4/4 "%08x "' /tmp/xnu_fb.raw) seqlock=\$(hexdump -s \$FB_BYTES -n 8 -e '2/4 "%08x "' /tmp/xnu_fb.raw)"
    if [ -n "$M5_OUT_DIR" ]; then
      insmod /lib/modules/netfs.ko
      insmod /lib/modules/9pnet.ko
      insmod /lib/modules/9pnet_virtio.ko
      insmod /lib/modules/9p.ko
      mount -t 9p -o trans=virtio,version=9p2000.L,rw mac26 /mnt && cp /tmp/xnu_fb.raw /mnt/xnu_fb.raw && umount /mnt
    fi
  fi
  [ -n "\$RELAY_PID" ] && kill "\$RELAY_PID" 2>/dev/null || true
  rmmod xnu 2>/dev/null || true
  rmmod fki 2>/dev/null || true
  echo "=== dmesg (fki / xnu / xnu-cons) ==="
  dmesg | grep -E "fki:|xnu:|xnu\]|xnu-cons\]|BUG|Oops|RIP:|Call Trace|general protection|page fault" | tail -n 500
  if [ "$TEST_MODE" = "m7" ]; then
    dmesg | grep "xnu-cons\] m7:" || true
  fi
  echo "=== DONE (mode4=\$RC4) ==="
elif [ "$TEST_MODE" = "m3b" ]; then
  echo "=== [2] M3b Apple macOS 26 KC + APFS boot test ==="
  insmod /lib/modules/netfs.ko
  insmod /lib/modules/9pnet.ko
  insmod /lib/modules/9pnet_virtio.ko
  insmod /lib/modules/9p.ko
  mount -t 9p -o trans=virtio,version=9p2000.L,ro mac26 /mnt
  ls -lh /mnt
  TC_ARG=""
  [ -f /lib/firmware/xnu/trustcache.tc ] && TC_ARG="trustcache=xnu/trustcache.tc"
  CI_ARG=""
  if [ -f /tmp/xnu_cmd.txt ]; then
    : > /tmp/xnu_cons_in
    CI_ARG="console_in=/tmp/xnu_cons_in"
    (sleep ${M3B_CONSOLE_DELAY:-8}; cat /tmp/xnu_cmd.txt >> /tmp/xnu_cons_in) &
  fi
  insmod /lib/modules/xnu.ko image=xnu/kernel.macho mode=4 ram_mb=$CARVE_MB cpus=$XNU_CPUS idle_max=500 \
    hostdisk=/mnt/$M3B_DISK \$TC_ARG \$CI_ARG \
    'boot_args="$M3B_BOOT_ARGS"' \
    $XNU_EXTRA
  RC4=\$?
  echo "xnu.ko mode=4 (m3b) rc=\$RC4"
  rmmod xnu 2>/dev/null || true
  rmmod fki 2>/dev/null || true
  echo "=== dmesg (fki / xnu / xnu-cons) ==="
  dmesg | grep -E "fki:|xnu:|xnu\]|xnu-cons\]|BUG|Oops|RIP:|Call Trace|general protection|page fault" | tail -n 350
  echo "=== DONE (mode4=\$RC4) ==="
elif [ "$TEST_MODE" = "m3" ]; then
  echo "=== [2] M3a Ring 3 userspace boot test (mode=4 ram_mb=$CARVE_MB hostdisk=/lib/firmware/xnu/hostdisk.img $XNU_EXTRA) ==="
  insmod /lib/modules/xnu.ko image=xnu/kernel.macho mode=4 ram_mb=$CARVE_MB cpus=$XNU_CPUS idle_max=500 \
    hostdisk=/lib/firmware/xnu/hostdisk.img \
    'boot_args="debug=0x14e serial=3 -v -no_shared_cr3 -pmap_pcid_disable -nomt_core cpus=$XNU_CPUS rd=md0"' \
    $XNU_EXTRA
  RC4=\$?
  echo "xnu.ko mode=4 (m3) rc=\$RC4"
  rmmod xnu 2>/dev/null || true
  rmmod fki 2>/dev/null || true
  echo "=== dmesg (fki / xnu / xnu-cons) ==="
  dmesg | grep -E "fki:|xnu:|xnu\]|xnu-cons\]|BUG|Oops|RIP:|Call Trace|general protection|page fault" | tail -n 300
  echo "=== DONE (mode4=\$RC4) ==="
elif [ "$TEST_MODE" = "m2" ]; then
  echo "=== [2] M2 boot test (mode=4 ram_mb=$CARVE_MB $XNU_EXTRA) ==="
  insmod /lib/modules/xnu.ko image=xnu/kernel.macho mode=4 ram_mb=$CARVE_MB cpus=$XNU_CPUS $XNU_EXTRA
  RC4=\$?
  echo "xnu.ko mode=4 rc=\$RC4"
  rmmod xnu 2>/dev/null || true
  rmmod fki 2>/dev/null || true
  echo "=== dmesg (fki / xnu) ==="
  dmesg | grep -E "fki:|xnu:|xnu\]|BUG|Oops|RIP:|Call Trace|general protection|page fault" | tail -n 300
  echo "=== DONE (mode4=\$RC4) ==="
else
  echo "=== [2/3] M1 test (mode=1: vmalloc + relocs + xnu_world_call + upcall) ==="
  insmod /lib/modules/xnu.ko image=xnu/kernel.macho mode=1
  RC1=\$?
  echo "xnu.ko mode=1 rc=\$RC1"
  rmmod xnu 2>/dev/null || true

  echo "=== [3/3] M1-window test (mode=3: PML4[511] PDPT[0] at link address, slide=0) ==="
  insmod /lib/modules/xnu.ko image=xnu/kernel.macho mode=3 ram_mb=64
  RC3=\$?
  echo "xnu.ko mode=3 rc=\$RC3"
  rmmod xnu 2>/dev/null || true

  rmmod fki 2>/dev/null || true

  echo "=== dmesg (fki / xnu) ==="
  dmesg | grep -E "fki:|xnu:|BUG|Oops|RIP:|Call Trace" | tail -n 80
  echo "=== DONE (mode1=\$RC1 mode3=\$RC3) ==="
fi

if [ "${SHELL_VM:-0}" = "1" ]; then
  exec /bin/sh
fi
poweroff -f
EOF
chmod +x "$INITDIR/init"

INITRD="$WORK/initramfs.cpio.gz"
(cd "$INITDIR" && find . | cpio -o -H newc --quiet | gzip -1 > "$INITRD")
echo "=== Initramfs built: $INITRD ($(stat -c %s "$INITRD") bytes) ==="

if [ "${BUILD_ONLY:-0}" = "1" ]; then
  exit 0
fi

if [ ! -f "$KIMG" ]; then
  echo "x86-m1-vm: host kernel image not found at $KIMG (set KERNEL=...)" >&2
  exit 1
fi

QEMU_MEM=${QEMU_MEM:-6144}
if [ "$CARVE_MB" -ge 3072 ] && [ "$QEMU_MEM" -lt 10240 ]; then
  QEMU_MEM=10240
elif [ "$CARVE_MB" -ge 1536 ] && [ "$QEMU_MEM" -lt 8192 ]; then
  QEMU_MEM=8192
fi
QEMU_SMP=${QEMU_SMP:-$([ "$REMOTE_GPU" = 1 ] && echo $((XNU_CPUS + 2)) || echo 4)}

QEMU_ARGS=(
  -accel kvm
  -cpu host
  -smp "$QEMU_SMP"
  -m "$QEMU_MEM"
  -kernel "$KIMG"
  -initrd "$INITRD"
  -append "console=ttyS0 nokaslr no5lvl ibt=off pti=off nmi_watchdog=0 log_buf_len=8M memmap=${CARVE_MB}M\$${CARVE_BASE} panic=-1"
  -nographic
  -no-reboot
)
[ "$REMOTE_GPU" = 1 ] && QEMU_ARGS+=(-nic "user,model=e1000")
[ -n "$SHARE_DIR" ] && QEMU_ARGS+=(-virtfs "local,path=$SHARE_DIR,mount_tag=mac26,security_model=none")
if [ "$TEST_MODE" = "m4a" ] || [ "$TEST_MODE" = "m4c" ] || [ "$TEST_MODE" = "m5a" ] || [ "$TEST_MODE" = "m5b" ] || [ "$REMOTE_GPU" = 1 ]; then
  SNAP_OPT=""
  [ "$M4A_SNAPSHOT" = "1" ] && SNAP_OPT=",snapshot=on"
  QEMU_ARGS+=(-drive "file=$M4A_DISK,if=virtio,format=raw,cache=writeback$SNAP_OPT")
  if [ "$TEST_MODE" = "m4c" ] || [ "$TEST_MODE" = "m5a" ] || [ "$TEST_MODE" = "m5b" ]; then
    SNAP_OPT2=""
    [ "$M4C_SNAPSHOT" = "1" ] && SNAP_OPT2=",snapshot=on"
    QEMU_ARGS+=(-drive "file=$M4C_DISK,if=virtio,format=raw,cache=writeback$SNAP_OPT2")
  fi
fi
[ "${GDB:-0}" = "1" ] && QEMU_ARGS+=(-s)
[ "${WAIT_GDB:-0}" = "1" ] && QEMU_ARGS+=(-S)

echo "=== Launching QEMU x86_64 Linux test VM ==="
if [ "$TEST_MODE" != "m7" ]; then
  exec qemu-system-x86_64 "${QEMU_ARGS[@]}"
fi

# Linux poweroff can return success even when the macOS assertions failed.
M7_LOG="$WORK/m7-console.log"
if ! timeout --foreground "${M7_VM_TIMEOUT:-300}" qemu-system-x86_64 "${QEMU_ARGS[@]}" 2>&1 | tee "$M7_LOG"; then
  echo "x86-m1-vm: m7 VM failed or timed out ($M7_LOG)" >&2
  exit 1
fi
if ! grep -aEq 'xnu-cons] m7: desktop passed[[:space:]]*$' "$M7_LOG"; then
  echo "x86-m1-vm: m7 desktop checks failed ($M7_LOG)" >&2
  exit 1
fi
