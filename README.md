# xnulinux

Run macOS userspace on Linux by loading the macOS kernel into it.

xnulinux builds XNU, the open-source kernel of macOS, from Apple's published sources and runs it as a loadable kernel
module (`xnu.ko`) inside an unmodified **arm64** or **x86_64** Linux kernel. The hosted XNU drives the CPU and MMU
directly, so macOS processes run natively next to Linux processes on the same CPUs, with no hypervisor between them.
Linux lends XNU its memory, timers, files, network, display, audio, input and GPU through a small interface module
(`fki.ko`).

With a stock Linux kernel, `insmod xnu.ko` boots a macOS system disk made by Apple's own installer directly to the
desktop — **macOS 27** on arm64 Linux and **Intel macOS 26.7.3 (Tahoe) / macOS 15.8.3 (Sequoia)** on x86_64 Linux: loginwindow, WindowServer,
Dock, Finder, Safari and Chrome.

![macOS and Linux userspace side by side](docs/images/macos-and-linux.jpg)

*One system, two userspaces. Left: a Terminal in the hosted macOS 27.2.1 (`sw_vers`, the Darwin kernel, launchd,
WindowServer, Dock and Finder running). Right: from that macOS, an SSH session into the Linux it runs inside (Ubuntu,
Linux 7.0, the `xnu` and `fki` modules loaded, and the `insmod xnu.ko` process the macOS kernel runs in).
Straight from the hosted framebuffer, 1280×800.*

![The hosted macOS desktop](docs/images/desktop.jpg)

*The hosted desktop at the end of a 30-minute stress run, rendered on the CPU (no GPU bridge).*

| | |
|---|---|
| ![Safari on Wikipedia's XNU article](docs/images/safari-xnu.jpg) | ![Safari on kernel.org](docs/images/safari-kernel-org.jpg) |
| ![Safari on GitHub](docs/images/safari-github.jpg) | |

*Safari in the hosted macOS: Wikipedia's article on XNU, kernel.org and the Linux repository on GitHub, over the
hosted system's network link through Linux, with the GPU bridge on (`GPU=auto`).*

![Hosted macOS running on bare-metal NVIDIA DGX Spark](docs/images/dgx-spark.jpg)

*Bare-metal NVIDIA DGX Spark (Ubuntu 24.04.5 LTS aarch64, Linux `7.0.0-1025-nvidia`): hosted macOS 27 running with
4 CPUs and 8 GiB of RAM (CPU rendering), shown over macOS Screen Sharing alongside an SSH session from the DGX Spark
host into the hosted Darwin userspace.*

![About This Mac and sysctl on bare-metal NVIDIA DGX Spark](docs/images/dgx-spark-about.jpg)

*Inside the hosted macOS on DGX Spark: About This Mac (`Chip: Unknown`, `7.80 GB` memory, `macOS Golden Gate 27.2`)
alongside `sysctl machdep.cpu` (`ARM processor`, `hw.cpufamily: 0`, `hw.ncpu: 4`) and `hw.optional.arm`.*

## How it works

```
 macOS processes (launchd, WindowServer, Safari...)    Linux processes (systemd, sshd, xnudrmd...)
 ──────────────────────────────────────────────────    ────────────────────────────────────────────
 XNU (source-built, LINUX64 machine layer, kexts)  │
   ↕ linux64 host calls (xnu-patches/include/linux64_abi.h)
 xnu.ko   (APSL side: loads and runs the kernel collection)
   ↕ FKI, the foreign kernel interface (fki_*)
 fki.ko   (GPL side: CPUs, memory, faults, IPIs, files, network, host calls)
 Linux kernel (stock distro kernel, 4K pages, PAC)
```

- **CPUs**: each hosted CPU is a Linux kernel thread pinned to a Linux CPU. XNU runs on it until it calls the host
  (idle, I/O, a timer); Linux keeps its own exception vectors, and `fki.ko` forwards the faults and user exceptions of
  XNU code to XNU's handlers.
- **Memory**: on arm64, XNU gets one physically contiguous block from Linux (CMA) and manages it with its own pmap; on
  x86_64, `fki_pmem` backs guest DRAM with discontiguous 4 KiB Linux pages (`g2h`/`h2g` translation in Ring 0,
  thin-provisioned startup, and bidirectional dynamic ballooning + a Linux shrinker, with optional static `memmap=`
  carve-out). XNU and Linux share the user half of the address space layout (4K pages).
- **Devices**: kexts in `kexts/` give macOS a disk and hotplug external USB disks (`XnuDisk`/`XnuExtDisk`), up to 4
  hotplug displays (`XnuDisplay` / `XnuFramebuffer`, with Vulkan DMA-BUF → Atomic DRM/KMS zero-copy direct fullscreen
  scanout and Retina HiDPI), a keyboard and pointer (`XnuInput`), an Ethernet link (`XnuEthernet`, NAT or L2 bridge),
  native Wi-Fi (`XnuWifi`, bridging Apple's `IO80211Family`/`IOSkywalkFamily`/`airportd` to the Linux host's wireless
  radio over channel 3), native Bluetooth (`XnuChan` `/dev/cu.BLTH` bridging Apple's `IOBluetoothFamily`/`bluetoothd`
  to Linux `hciN` over channel 2), bidirectional CoreAudio (`XnuAudio`), host power/battery telemetry (`XnuPower`),
  bidirectional clipboard (`XnuClipboard`), a native macOS Host Control menu bar bridge over `XnuChan` (`XnuHostBar.app`
  for host Wi-Fi, audio output switching, external disks, and thermal/CPU telemetry), a keystore, a GPU bridge
  (`XnuDrm` / `XnuCpuMetal`), and physical Apple SMC passthrough on Intel Macs (`XnuSmcNub`).
- **GPU**: Metal in the hosted macOS runs on `gpu/xnu-cpu-metal` (metal2vulkan over Vulkan). Vulkan reaches the Linux
  host's GPU through the DRM bridge (`kexts/XnuDrm` → host call → `gpu/xnu-drm/xnudrmd` → the Linux render node), using
  Mesa's Venus driver; without a supported DRM bridge backend it falls back to Mesa lavapipe on the CPU.

## Status

Working across both **arm64** and **x86_64** Linux setups:

- **Apple Silicon Mac in an arm64 Linux VM (`krunkit`, 1 to 6 hosted CPUs)**:
  - macOS 27.2.1 boots to the desktop with auto-login in 31–48 s (an Apple Virtualization macOS VM on the same Mac:
    49 s).
  - Apps open and quit, Spotlight and the file system work; a 30-minute stress run (40 rounds of Safari, Notes,
    Calculator, TextEdit, System Settings, Spotlight and a disk walk) finishes with no panic and no crash report.
  - Runs as a systemd service: started at boot, stopped cleanly with the VM, restarted after a hosted-kernel panic, each
    run's log kept in `/var/log/xnulinux/`.
  - The GPU bridge gives hosted apps the host GPU (`Virtio-GPU Venus (Apple M5 Max)`) and is enabled by default
    (`GPU=auto`) when a virtio-gpu render node is present, falling back to CPU rendering (`GPU=off`) otherwise.
- **Bare-metal NVIDIA DGX Spark (Ubuntu 24.04.5 LTS aarch64, Linux `7.0.0-1025-nvidia`)**:
  - Boots to the full macOS desktop (Screen Sharing and SSH working) directly on bare-metal arm64 Linux with `CPUS=4`
    and 8 GiB of RAM reserved for XNU.
  - Renders on the GB10 (`Virtio-GPU Venus (NVIDIA GB10)`, `GPU=auto`) through `xnudrmd`'s virglrenderer backend for a
    render node that is not virtio-gpu (`gpu/xnu-drm/xnudrmd_virgl.c`, virglrenderer 1.2.0: `tools/dgx-spark/README.md`),
    or on the CPU (Mesa lavapipe, `GPU=off`).
- **Bare-metal x86_64 Linux & Genuine Intel Macs (Debian 13 x86_64, Linux `6.12`, Intel macOS 26.7.3 Tahoe)**:
  - Full zero-hypervisor Ring 0 / Ring 3 SMP execution (`1..32` CPUs, hardware **PCID + INVPCID + `CR3_NOFLUSH`**,
    AVX/AVX2/AVX-512 `XSAVE64`), built 100% locally on x86_64 Linux with no macOS build machine required.
  - **Runs on stock 4-level x86_64 Linux kernels** — **KASLR, KPTI, and Intel CET Kernel IBT** stay enabled, and
    guest DRAM is allocated as discontiguous 4 KiB Linux pages (`fki_pmem`, thin-provisioned boot with bidirectional
    dynamic ballooning and Linux `shrinker` / `reclaim_mb`, no `nokaslr`, `ibt=off`, `pti=off`, or `memmap=` GRUB
    parameters required; `install-grub` remains optional for static large carve-outs or `LA57` CPUs).
  - Unified FKI v6 kernel device bus & event-driven zero-polling kexts (`/dev/fki-bus`, 8-slot `fki_shm`, 16-channel
    `/dev/xnu-chan{0..15}` ↔ `/dev/xnuchan1`, bidirectional `/dev/xnu-console`, `/dev/xnu-hostcall`, `XnuBus`, `0/s`
    idle hostcalls for input/power/extdisk) and event-driven sub-millisecond `XnuEthernet` (~0.08 ms avg host RTT).
  - Hardware **`CompositorMetal`** GPU acceleration via `XnuCpuMetal.bundle` → `XnuDrm` → `xm2v-relay`/`xm2v-server`
    (protocol v6, 164 functions) over a local `0600` `AF_UNIX` socket (`/run/xnu-m2v.sock`) with persistent Vulkan shader
    caching (plus in-memory shader cache fallback for sandboxed browser processes), IORegistry `XnuMetalCaps` + async
    background device open for fast app launches, full ANGLE/Dawn/Skia Graphite rendering support (MSAA resolve, swizzles,
    depth bias, indirect draws, visibility results), zero idle hostcall polling, 150 µs active `ppoll` single-hop IPC, real
    host GPU identity/VRAM in IORegistry, and a 4-slot DisplayPipe `SurfaceMap` cache on AMD (RADV), Intel (ANV), NVIDIA,
    or Mesa Lavapipe — paired with zero-copy `/dev/xnu-fb` event-driven display output in both **DRM/KMS direct fullscreen
    scanout** (`DISPLAY_MODE=drm`, VSync page-flips, native Retina HiDPI, zero idle blits) and the **windowed GTK3 viewer**
    (`xnu-viewer.py`, 60–120 Hz `poll()`, dynamic resize, `Ctrl+Alt+F` fullscreen).
  - Native desktop hardware subsystems: **native Wi-Fi** (`XnuWifi` + Apple `IO80211Family`/`IOSkywalkFamily`/`airportd` ↔
    `xnud_wifi` over FKI channel 3, System Settings → Wi-Fi & Menu Bar), **native Bluetooth** (`XnuChan` `/dev/cu.BLTH` +
    Apple `IOBluetoothFamily`/`bluetoothd` + `xnu-bluetool` ↔ `xnud_bt` over FKI channel 2, System Settings → Bluetooth),
    **bidirectional CoreAudio** (`XnuAudio` + `XnuAudio.driver` + `xnud`/`xnu-audiod` via PipeWire/PulseAudio/ALSA),
    **event-driven host power/battery/lid** (`XnuPower`), **event-driven laptop backlight brightness** (`XnuBacklightHandler`
    ↔ `xnud` via `/dev/fki-bus`), **durable APFS/HFS+ disk sync + SSD TRIM hole-punching** + **multi-slot (0..7) runtime
    hotplug external USB/disk passthrough** (`XnuBus` + `XnuExtDisk` with APFS/HFS+/exFAT/FAT32), **Linux ↔ macOS Finder
    shared folder** (`SHARE_DIR` / `xnu-shared.py` WebDAV + relocated native `nfs` / `triggers` NFSv4 client), **bidirectional
    clipboard** (`XnuClipboard`), **FKI v6 byte channels** (`XnuChan` `/dev/xnuchan1` & `/dev/cu.BLTH`), **event-driven
    HID media keys, relative mouse & multi-touch trackpad gestures**, **persistent NVRAM**, **APFS UUID auto-probing**, and
    **optional L2 LAN bridge** (`NET_BRIDGE=br0`).
  - **Strict AMFI, SIP & Native Split APFS Volume Group**: locally built guest Mach-O binaries are ad-hoc signed and merged into the v2 Static TrustCache (`scripts/x86-trustcache.py` + `0015-linux64-x86_64-static-trustcache-platform.patch`), running real `AppleMobileFileIntegrity.kext` + Library Validation with **no `amfi_get_out_of_my_way=1`** (`AMFI=on` default). `scripts/x86-mk-apfs.py` builds a native Apple **Read-Only System + Read-Write Data APFS Volume Group** with all 19 native APFS firmlinks (`/usr/share/firmlinks`), `Preboot`, and `VM`, booting with `lp-sip0=2050` (`0x802`, required for Apple's `Metal.framework` to load `/Library/GPUBundles/XnuCpuMetal.bundle`) when GPU acceleration is active or `lp-sip0=2048` (`0x800`) on headless `GPU=off` runs.
  - **Desktopless Direct Boot (`scripts/x86-direct-install.sh`)**: boots straight from a standalone GRUB2 entry into `xnulinux-direct.target` (no X11/Wayland/display manager) with zero boot-time compilation, automatic CPU/RAM/dGPU-first/VRAM/SMBIOS/SMC/DRM/ALSA provisioning, macOS shutdown/restart linked to host poweroff/reboot, and a `Ctrl+Alt+F12` `tty1` rescue console (see [docs/x86_64.md](docs/x86_64.md) and [docs/x86_64-direct-boot-plan.md](docs/x86_64-direct-boot-plan.md)).
  - On genuine Intel Macs (verified end-to-end on `Macmini7,1`, with T2 MMIO SMC support in `XnuSmcNub`), unmodified
    `AppleSMC.kext` and `Dont_Steal_Mac_OS_X.kext` attach directly to physical SMC hardware, booting a native APFS
    rootfs with real DMI/SMBIOS identity straight into Apple's unmodified `loginwindow`, `WindowServer`, `Dock`, and
    `Finder`.
  - See the full **[x86_64 Architecture, Build & Deployment Guide (`docs/x86_64.md`)](docs/x86_64.md)**.

Shipping it as a hosted service (what is distributed, what a user installs to run Apple's macOS) is in
[`docs/hosted-service.md`](docs/hosted-service.md).

What is still a stopgap is listed in [`docs/production.md`](docs/production.md). Notably: on arm64, the OS cryptex is merged into
the system volume, AMFI is patched and SIP relaxed, and memory access is slower than a native VM (4K pages vs 16K); on x86_64,
strict AMFI (`AMFI=on`), tight SIP (`lp-sip0=0x800`), and native split RO System + RW Data APFS Volume Groups are now implemented.

## Requirements

- **arm64 Linux**: an arm64 Linux host with PAC (`FEAT_PAuth`), 4K pages, and at least 16 GB of RAM (8 GB reserved for
  the hosted kernel), plus a Mac with Xcode to build the system disk and GPU parts and a macOS 27 installation of your
  own. Tested on:
  - **NVIDIA DGX Spark** (bare-metal Ubuntu 24.04.5 LTS aarch64, Linux `7.0.0-1025-nvidia`).
  - **Apple Silicon Mac (M1 or later)** running an arm64 Linux VM (`krunkit` for GPU access via virtio-gpu Venus, or
    `tart`).
- **x86_64 Linux**: a stock 4-level x86_64 Linux 6.12 host (bare-metal PC or genuine Intel Mac; no special
  `nokaslr`/`ibt=off`/`pti=off`/`memmap=` GRUB flags needed, no large contiguous reservation required thanks to paged
  4 KiB `fki_pmem` allocation and dynamic ballooning, with optional `scripts/x86-boot.sh install-grub` for a static
  carve-out or `LA57` CPUs) and an Intel macOS 26.7.3 `InstallAssistant.pkg` or native APFS install of your own
  — **no separate macOS machine is required to build**. See [`docs/x86_64.md`](docs/x86_64.md).
- **No Apple binaries are in this repository or distributed by it**: the kexts Apple ships, the macOS system disk and
  its trust cache always come from your own installation.

## Building and running

### arm64 Linux (macOS 27)

1. `scripts/vm-xnu-build.sh` (on the arm64 Linux host, once): sets up the macOS-DroidVM Linux toolchain and builds XNU
   (`xnu-12377.121.6`) natively on arm64.
2. `scripts/vm-xnu-rebuild.sh`: applies `xnu-patches/`, builds the kernel and `kexts/`, and links the kernel collection
   (`/lib/firmware/xnu/kc.bin`) with Apple's kexts from macOS 27.2's kernelcache (`scripts/kclink`), when that is at
   `~/w/dvm/out/kc/kc27.bin`; without it no collection is linked. It comes from Apple's IPSW:
   `python3 scripts/apple-kc/im4p.py URL ~/w/dvm/out/kc/kc27.bin`, the URL in `~/w/dvm/configs/macos-27.2-26B123.json`.
   To link that collection without building anything, `scripts/apple-kc/link.sh`, on the machine that runs `xnu.ko`,
   takes a kit of the built kernel and kexts and macOS 27.2's kernelcache, read from Apple's IPSW
   ([docs/free-kc.md](docs/free-kc.md)).
3. `scripts/mk-macvm-disk.sh` (on the Mac): turns a macOS VM disk made by Apple's installer into the hosted system's disk
   and copies it into the Linux VM.
4. `scripts/vm-install-fki-service.sh` (on the arm64 Linux host, once, then reboot): Linux's `mem=`, and `fki.ko` loaded
   at boot with the carve-out that is the hosted kernel's DRAM (without it the boot stops: `fki: carve-out ... overlaps
   IORESOURCE_SYSTEM_RAM`). Then
   `scripts/xnulinux-boot.sh` (on the arm64 Linux host): builds `fki.ko` and `xnu.ko` against the running kernel, brings
   up the network (and the GPU bridge when there is a render node) and boots the hosted system. Its console is
   `scripts/xnu-console.sh`, its screen `tools/hosted/fb2png.py`, input `tools/hosted/xnu-input.py`. On a bare-metal
   host (such as a DGX Spark), set the carve-out (`mem=`, `carve_base=`, `carve_mb=`) to fit the machine's physical
   memory layout; its GPU needs virglrenderer installed before `xnudrmd` is built (`tools/dgx-spark/README.md`), or
   `GPU=off`.
5. `scripts/install-service.sh` (on the arm64 Linux host): runs it as `xnulinux.service`, configured in
   `/etc/xnulinux.conf` (CPUs, memory, disk, GPU). On the Mac, `scripts/install-krun-agent.sh` keeps the VM itself
   running.
6. GPU (optional, on the Mac): `gpu/venus/build-darwin.sh` builds the hosted Vulkan driver, `gpu/xnu-cpu-metal/` the
   Metal plugin (see its README).

### x86_64 Linux (Intel macOS 26.7.3 Tahoe)

**Option A — Prepackaged host installer (`.deb` with DKMS or portable `.tar.zst`)**:

End-user archives are built cleanly by GitHub Actions on tagged releases (`vX.Y.Z`, via `.github/workflows/release.yml`) or locally with `python3 scripts/x86-package-dist.py`. They contain only open-source host runtime tools, DKMS module sources (`fki-ko/` + `xnu-ko/`), the open-source kernel kit (`kernel.macho` + 13 native kexts), and guest plugins (`XnuCpuMetal.bundle`, `XnuAudio.driver`, `XnuHostBar.app`, `xnu-clip-agent`, `xnu-bluetool`, transient `xnu-apfs-helper`) — zero Apple binaries and zero prebuilt `.ko` files. On the target host:

```bash
# Install Debian/Ubuntu .deb (or unpack the portable .tar.zst and run: sudo ./install.sh install)
sudo apt install ./xnulinux_0.6.0_amd64.deb

# Download & CNKL-verify Intel macOS 26.7.3 InstallAssistant.pkg, extract KCs/rootfs,
# link /lib/firmware/xnu/kc-x86_64.bin locally, merge TrustCache, and build Split APFS:
sudo xnulinux setup --fetch-apple    # or --pkg InstallAssistant.pkg, or --apfs DISK_OR_IMG

# Verify host readiness and boot macOS:
xnulinux status
xnulinux start --open-viewer          # or: xnulinux start --drm / sudo xnulinux direct enable
```

Build those clean-room archives locally from source with `python3 scripts/x86-package-dist.py`.

**Option B — From-source developer pipeline** (no macOS build host needed; see [`docs/x86_64.md`](docs/x86_64.md) for all options):

1. Build toolchain, XNU, rootfs, 13 native kexts, linked `kc-x86_64.bin`, macOS userland components (`XnuCpuMetal.bundle`, `XnuAudio.driver`, `XnuHostBar.app`, `xnu-clip-agent`, `xnu-bluetool`), and a native multi-volume APFS image:
   `scripts/x86-xnu-fetch.py` → `scripts/x86-xnu-build-toolchain.py` → `scripts/x86-xnu-build.py` → `scripts/x86-mk-rootfs.py` → `scripts/x86-build-kexts.py` → `scripts/x86-kclink.py` → `scripts/x86-build-metal-bundle.sh` → `scripts/x86-setup-desktop.py` → `scripts/x86-mk-apfs.py` (or `scripts/x86-prep-apfs.sh` for an existing Intel Mac APFS install).
2. Optional `scripts/x86-boot.sh install-grub` for a static RAM carve-out or `LA57` (`no5lvl`) CPUs (stock 4-level kernels work without GRUB edits), verify with `scripts/x86-boot.sh check`, then launch:
   - Windowed viewer: `sudo scripts/x86-boot.sh` + `python3 tools/hosted/xnu-viewer.py`
   - Direct fullscreen DRM/KMS + Retina HiDPI: `DISPLAY_MODE=drm sudo -E scripts/x86-boot.sh`
   - Runtime USB/disk hotplug: `sudo scripts/x86-boot.sh disk-attach /dev/sdX`

## Documentation

| Document | Topic |
|---|---|
| [`docs/x86_64.md`](docs/x86_64.md) | Intel macOS 26.7.3 (Tahoe) on x86_64 Linux: architecture, 13 native kexts, FKI channels, DRM/KMS HiDPI, CoreAudio, Power, Clipboard, Hotplug Disks, NFSv4, Intel Mac SMC/T2, APFS, packaging & CLI |
| [`docs/hosted-service.md`](docs/hosted-service.md) | Shipping xnulinux as a hosted service and user-side Apple payload installation |
| [`docs/production.md`](docs/production.md) | PoC-to-production roadmap, Venus GPU bridge status, and performance measurements |
| [`docs/free-kc.md`](docs/free-kc.md) | Linking a kernel collection without a full XNU build |
| [`docs/corecrypto.md`](docs/corecrypto.md) | Apple `corecrypto.kext` integration notes |
| [`docs/smp.md`](docs/smp.md) | Multi-core SMP bring-up notes |
| [`docs/m2.md`](docs/m2.md) | Apple M2 bare-metal/VM bring-up notes |

## Repository layout and licenses

The Linux side and the XNU side are kept apart by license and meet only at FKI. Every source file carries an
`SPDX-License-Identifier`; the license texts are in [`LICENSES/`](LICENSES).

| Path | License | What |
|---|---|---|
| `fki-ko/`, `linux/` | GPL-2.0-only | FKI: the out-of-tree module for stock kernels (CPUs, memory, faults, hostcall, FKI v6 device bus `/dev/fki-bus`, 8-slot SHM, 16 byte channels `/dev/xnu-chan{0..15}`, `/dev/xnu-{fb,audio,clip,extdisk,input,console,hostcall}`, power telemetry); `linux/` is a minimal in-tree driver of the FKI v0 subset only |
| `xnu-ko/` | APSL-2.0 | `xnu.ko`: loads XNU's kernel collection and runs it; calls Linux only through `fki_*` |
| `xnu-patches/`, `xnu-patches-x86_64/` | APSL-2.0 | The `LINUX64` machine layer and arm64/x86_64 XNU patches, plus shared `linux64_abi.h` headers |
| `kexts/` | APSL-2.0 | Native hosted kexts (`XnuBus`, `XnuCPU`, `XnuDisk`/`XnuExtDisk`, `XnuFramebuffer`, `XnuDrm`, `XnuCpuMetal`, `XnuSmcNub`, `XnuAudio`, `XnuPower`, `XnuClipboard`, `XnuChan`, `XnuWifi`, `XnuEAN`, `XnuSysCfg`) |
| `kexts/XnuDisplay/`, `kexts/XnuEthernet/`, `kexts/XnuInput/` | BSD-2-Clause-Patent | Derived from [macOS-DroidVM](https://github.com/Droid-VM/macOS-DroidVM)'s kexts |
| `gpu/xnu-cpu-metal/` | GPL-2.0-or-later | The Metal plugin over metal2vulkan (GPL-2.0-or-later); `XnuCpuMetalShim.h` is BSD-2-Clause-Patent (from [AdrenoMetal](https://github.com/UniXNU/AdrenoMetal)) |
| `gpu/xnu-m2v-remote/` | GPL-2.0-or-later | The Metal plugin's renderer on another machine or local Vulkan host (`xm2v-server` / `xm2v-relay`) |
| `gpu/xnu-drm/` | GPL-2.0-only, MIT | `xnudrmd` (the Linux end of the DRM bridge) is GPL; the protocol header and `darwin/` (built into Mesa) are MIT |
| `gpu/venus/` | GPL-2.0-only; patches MIT | Build scripts and tests; the patches to Mesa and virglrenderer are under their upstream license (MIT) |
| `gpu/xnu-cpu-metal/patches/` | upstream's | Patches to Mesa (MIT) and metal2vulkan (GPL-2.0-or-later) |
| `scripts/`, `tools/`, `tests/`, `docs/` | GPL-2.0-only (headers MIT) | `xnulinux` CLI, build/kit/packaging/Apple-fetch scripts, `xnud`, DRM kiosk, audio/clipboard/extdisk daemons, tests, docs (`tools/hosted/xnu_{audio_shm,clip_shm,hostctl_proto}.h` are MIT) |

`xnu.ko` is on the XNU side of the line: it runs XNU's code in its own address space, so it is APSL-2.0 like XNU, and
Linux reports it as a non-GPL module (`MODULE_LICENSE("Proprietary")`, which taints the kernel as ZFS does). It must not
include Linux headers beyond the module ABI, call Linux functions other than `fki_*`, or carry Linux code. Upstream code
(XNU, macOS-DroidVM's toolchain, Mesa, metal2vulkan, the Vulkan loader, LLVM) is fetched at pinned revisions and patched at
build time; it is never committed.

## Acknowledgements

- [macOS-DroidVM](https://github.com/Droid-VM/macOS-DroidVM) and [UniXNU](https://github.com/UniXNU): the 4K-page XNU
  base, the Linux-hosted XNU toolchain, and the display, Ethernet and input kexts these are derived from.
- [metal2vulkan](https://github.com/steelbrain/metal2vulkan), [Mesa](https://mesa3d.org) (Venus, lavapipe),
  [virglrenderer](https://gitlab.freedesktop.org/virgl/virglrenderer) and [krunkit](https://github.com/containers/krunkit).
- Apple's open-source XNU.

macOS, Metal and XNU are trademarks of Apple Inc. This project is not affiliated with or endorsed by Apple.

Copyright © 2026 Heyang Zhou and contributors.
