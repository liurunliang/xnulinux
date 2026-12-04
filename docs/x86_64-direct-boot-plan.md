<!-- SPDX-License-Identifier: GPL-2.0-only -->
# x86_64 直启架构与统一设备入口规划（PC / 笔记本 & Intel Mac）

> 本文档用于沉淀 **xnulinux x86_64** 下一阶段的完整演进蓝图，方便在独立会话中按阶段拆分实施，避免长对话串上下文。

---

## 1. 目标定位与硬边界

### 1.1 核心愿景（路线 A：双内核直启底座）

将 **x86_64 Linux 6.12+** 定位为机器的**底层硬件驱动内核与统一设备底座**，保留 **`xnu.ko`（XNU 12377）** 作为纯内存中的 Darwin/Mach 人格内核，彻底隐藏常规 Linux 桌面与发行版交互，实现：

1. **Linux 独占真实硬件驱动**：NVMe/SATA、PCIe、AMD/Intel/NVIDIA GPU（DRM/KMS + Vulkan）、Wi-Fi/Ethernet、HDA/SOF/T2 音频、USB、HID/触控板、ACPI 电池/背光/热传感/休眠、蓝牙、摄像头均由 Linux 驱动。
2. **统一设备入口**：收敛目前分散的 `/dev/xnu-*` 字符设备、零散 `LINUX64_CALL_*` 魔数以及多个宿主用户态脚本/守护进程，形成“内核统一设备总线 `FKI-Bus` + 单一极简宿主代理 `xnud` + macOS 统一总线 `XnuBus`”。
3. **开机直接进入 macOS userspace**：从 UEFI/GRUB2（及后续 UKI）启动后，由极简 Linux init 直接接管屏幕与输入并拉起 `fki.ko` + `xnu.ko`，直接点亮 macOS 26.7.3 (Tahoe) 的 `launchd` → `WindowServer` → `loginwindow` → Aqua 桌面；在 macOS 内点击关机/重启/睡眠直接联动宿主硬件。

### 1.2 明确范围与不做的事

- **目标硬件仅限 x86_64**：普通 x86_64 PC / 笔记本，以及 Genuine Intel Mac（Pre-T2 与 T2）。暂不纳入 arm64 直启与 16K 页适配。
- **目标系统版本**：Intel macOS 26.7.3 (Tahoe, Build `25G342`) — Intel 平台最终主版本，内核/kext/用户态 ABI 长期稳定。
- **不做路线 B（不移除 XNU）**：不在 Linux 内核中重写 Mach IPC / IOKit / APFS / AMFI / Seatbelt，继续复用原生 Apple kexts 与 `xnu.ko`。
- **严格遵守仓库红线（`AGENTS.md`）**：
  - **GPL / APSL 隔离**：`xnu.ko`（`APSL-2.0`，`MODULE_LICENSE("Proprietary")`）只能引用 `fki-ko/fki.h` 与 `<linux/module.h>`，只调用 `fki_*` 符号，不跨界传递 Linux 内核结构体，不拷贝 GPL 代码。
  - **零 Apple 二进制分发**：任何底座镜像、脚本或文档都不包含 Apple kexts、kernelcache、系统盘、TrustCache 或预编译 `xnu.ko`；Apple 载荷始终由用户在本地制备。
  - **禁止静默兜底与投机性死代码**：失败必须明确报错并停止（或在直启模式切入可诊断的急救终端），不为未实现场景预埋无用字段或参数。

---

## 2. 当前仓库基线盘点

基于当前 `x86_64-bringup` 分支，以下核心能力已经验证可用：

| 能力域 | 现状（已就位） | 关键文件 |
|---|---|---|
| **Stock Linux x86_64 运行** | 4-level Linux 6.12+ 保持 KASLR / KPTI / CET IBT 开启；硬件 PCID + INVPCID + `CR3_NOFLUSH`；`XSAVE64` AVX/AVX-512；`alloc_contig_pages()` 动态大块连续内存 | `fki-ko/fki_x86_64.c`, `fki-ko/fki_x86_64_asm.S`, `xnu-patches-x86_64/0013..0014` |
| **原生系统盘与安全模型** | 原生 Split RO System + RW Data APFS Volume Group（19 Firmlinks + Preboot + VM）；严格 `AMFI=on` + v2 Static TrustCache；紧缩 SIP (`lp-sip0=0x800`)；原生 `loginwindow` 自动登录（真 Mac 及 APFS+fake SMC 普通 PC 均已验证） | `scripts/x86-mk-apfs.py`, `scripts/x86-trustcache.py`, `scripts/apfs-probe.py`, `xnu-patches-x86_64/0011,0015` |
| **硬件加速图形与全屏直出** | `XnuCpuMetal.bundle` → `XnuDrm` → `xm2v-relay` → `xm2v-server`（Vulkan RADV/ANV/NVIDIA/Lavapipe）；`/dev/xnu-fb` 零拷贝 mmap + `xnu-drm-kiosk` DRM/KMS 双缓冲 VSync + Retina HiDPI + `EVIOCGRAB` 键鼠触控板 | `gpu/xnu-m2v-remote/`, `fki-ko/fki_fb.c`, `tools/hosted/xnu-drm-kiosk.c`, `kexts/XnuFramebuffer/` |
| **核心桌面外设** | CoreAudio 双向音频（PipeWire/Pulse + ALSA fallback）；网络 `XnuEthernet` (`xnu0` NAT / L2 bridge)；电池 `XnuPower`；背光 `XnuBacklightHandler`；外置盘热插拔 `XnuExtDisk`；剪贴板 `XnuClipboard`；事件驱动字节通道 FKI v5 `XnuChan` (`/dev/xnuchan1`) | `fki-ko/fki_{audio,power,backlight,extdisk,clip,input,console,chan}.c`, `kexts/Xnu*/`, `xnu-patches-x86_64/0016-linux64-x86_64-host-events.patch` |
| **生命周期钩子** | XNU 关机/重启通过 `LINUX64_CALL_HALT`（`0=halt`, `1=restart`）回传宿主；极简 initramfs 跑 `fki.ko` + `xnu.ko` 已在 QEMU/KVM 验证 | `xnu-ko/xnu_main_x86_64.c`, `scripts/x86-m1-vm.sh` |

### 当前制约“直启 + 统一入口”的痛点

1. **启动形态依赖完整 Linux 桌面**：`scripts/x86-boot.sh` 依赖 `systemd-run`、桌面用户会话（PipeWire / Wayland / X11）、`python3`，且每次启动现场 `make` 编译 `.ko`。
2. **设备边界碎片化**：
   - 内核侧存在 10+ 个独立机制：`/dev/xnu-fb`、`/dev/xnu-audio`、`/dev/xnu-clip`、`/dev/xnu-extdisk`、`/dev/xnu-input`、`/dev/xnu-console`、`/dev/xnu-hostcall`、`/dev/xnu-chan{0,1}`、`xnu0` TAP，且 `fki_fb.c` / `fki_audio.c` / `fki_clip.c` 大量样板代码重复。
   - `fki_power.c` 与 `fki_backlight.c` 直接在 Linux 内核态 `filp_open("/sys/class/...")` 读写 sysfs，耦合度高且不利于事件通知。
   - `kexts/XnuPower`（5s 定时）、`kexts/XnuDisk`（extdisk 探测）、`kexts/XnuInput`（1ms 突发射频轮询）仍存在轮询逻辑，各 kext 硬编码 `linux64_hook` 调用号（`831..845`）。
   - 宿主侧散落 6~8 个独立进程（`xm2v-server`、`xm2v-relay`、`xnu-drm-kiosk`、`xnu-audiod`、`xnu-clipd`、`xnu-extdisk`、`xnu-shared.py`、`dnsmasq`），缺乏统一生命周期与热插拔协调。
3. **直启后的真实主力机缺口**：
   - 无 Linux 桌面后，macOS 内缺少 Wi-Fi 连接/音频路由/蓝牙管理的控制入口；
   - 外置 USB 磁盘目前仅支持单槽手工 `disk-attach`，未接入 `udev` 多盘自动热插拔；
   - Vulkan 渲染帧仍经 readback 回到 guest 内存再拷贝到 DRM dumb buffer，且尚未支持多显示器热插拔；
   - 缺少 XNU ↔ Linux 双向睡眠/合盖挂起（S3 / s2idle）协调；
   - 缺少直启异常（XNU panic / 挂载失败 / 黑屏）时的本地急救界面。

---

## 3. 目标总体架构

```text
UEFI / GRUB2 (Phase 1)  ──►  UKI / 精简只读底座镜像 (Phase 4)
  cmdline: quiet loglevel=2 no5lvl systemd.unit=xnulinux-direct.target [可选 memmap=]
  │
  ▼
Linux 6.12+ Kernel（唯一物理硬件驱动内核）
  ├── 物理驱动: nvme/ahci, amdgpu/i915/xe/nvidia, snd_hda/sof, iwlwifi/brcmfmac/r8169,
  │             xhci_hcd, hid/i2c-hid/bcm5974/applespi, acpi/battery/backlight, btusb, uvcvideo
  ├── fki.ko (GPL-2.0-only) ── 内存/CPU/中断调度 + 块/网快路径 + FKI-Bus 统一设备总线
  └── xnu.ko (APSL-2.0)     ── 仅经 fki_* 引导 XNU 12377 + Apple Boot/Sys KC + XnuBus
  │
  ▼  CPU 隔离：CPU 0..(N-H-1) 给 XNU；预留最后 H=1..2 个逻辑核给 Linux IRQ + xnud
xnud（单一极简宿主代理进程，运行于预留宿主核）
  ├── display    : DRM/KMS 接管、多屏热插拔、HiDPI、(Phase 3) Vulkan DMA-BUF 零拷贝直出
  ├── gpu-worker : 监管独立子进程 xm2v-server（隔离 GPU UMD 崩溃，异常自动拉起）
  ├── input      : evdev/libinput 统一键鼠 + 多指触控板 + 应急退出/恢复组合键
  ├── audio      : ALSA / 轻量 PipeWire 自动输出切换（耳机/扬声器/HDMI/蓝牙）
  ├── storage    : udev 监听 USB/雷电块设备，自动多槽热插拔到 XnuExtDisk
  ├── hostctl    : iwd (Wi-Fi) + BlueZ + 电源/背光/温控事件推送 + macOS 宿主控制协议
  └── lifecycle  : 监听 XNU halt/reboot/suspend/panic，触发物理 poweroff/reboot/sleep 或急救终端
  │
  ▼  统一边界：FKI-Bus (Device Table + Multi-Channel Ring + SHM Slots + IRQ Events)
macOS 26.7.3 x86_64（XNU + XnuBus + 精简薄壳 kexts + 原生 Aqua Userspace）
```

### 3.1 CPU 与内存资源分配策略

- **内存分配**：
  - 直启模式下，PID 1 早期物理内存未碎片化，优先使用动态 `alloc_contig_pages()` 自动按物理总内存计算 `RAM_MB`：
    - 留给 Linux 内核 + Mesa/Vulkan 着色器缓存 + page cache：`clamp(总内存 * 15%, 1536 MiB, 3072 MiB)`（例如 8 GiB 机给 macOS 6 GiB，16 GiB 机给 13~14 GiB，32 GiB 机给 28~29 GiB）。
    - 保留静态 `memmap=` 作为配置项兜底（应对极端 UEFI 内存空洞）。
- **CPU 拓扑**：
  - 4 核及以上机器：默认预留最后 `1` 个（8 核及以上预留 `2` 个）逻辑核作为 `HOSTCPUS`，承载 Linux 硬件中断、`xnud` 和 `xm2v-server`，避免被 XNU 长时间关中断执行饿死。
  - XNU 占用剩余全部逻辑核（`cpus = NCPU - H`），并通过 `irq affinity` 将物理设备 IRQ 迁至 `HOSTCPUS`。

### 3.2 Linux 侧“内核直连 vs 用户态代理”边界原则

并非所有硬件桥都应该塞进 Linux 内核：

| 类别 | 归属 | 理由 |
|---|---|---|
| 系统盘 APFS 块读写 / Sync / TRIM | **Linux 内核直连（`fki.ko`）** | 极低延迟，直接走 Linux 块层/VFS，无用户态拷贝 |
| 网络数据面帧收发（`xnu0`） | **Linux 内核直连（`fki.ko`）** | 零用户态跳转，维持 ~0.1–0.2 ms RTT |
| GPU / Metal → Vulkan | **Linux 极简用户态隔离进程（`xm2v-server`）** | RADV / ANV / NVIDIA / Mesa 全部是用户态驱动（UMD），且需隔离防止驱动崩溃拖垮内核 |
| DRM/KMS 显示合成与热插拔、evdev/libinput、ALSA/PipeWire 路由、`udev` 磁盘/外设监听、`iwd` Wi-Fi、电源/背光/温控事件 | **单一宿主代理 `xnud`** | 复用 Linux 成熟用户态生态（`libdrm`、`libinput`、`libudev`、`libasound`、`iwd` D-Bus），避免在内核态硬写 sysfs 路径或复杂手势/热插拔策略 |

---

## 4. 统一设备入口规范（`FKI-Bus` + `XnuBus`）

### 4.1 设计原则

- **收敛 FKI 符号面**：新增外设不再修改 `fki.h`、`xnu-ko/` 或新增 `LINUX64_CALL_*`。
- **零轮询事件驱动**：基于已在 x86_64 落地的 `linux64_host_events` + `linux64_ipi_take()`（`0016-linux64-x86_64-host-events.patch`），所有宿主到客体的状态变化（输入、热插拔、电量、背光、控制消息、音频唤醒）统一走事件位图唤醒。
- **纯整数/不透明句柄 ABI**：跨 `fki.h` 边界绝不出现任何 Linux 内核结构体，保持 GPL/APSL 强隔离。

### 4.2 `FKI-Bus` 三大核心原语（FKI v6 目标形态）

1. **统一设备目录（Device Table，只读共享页）**
   - 宿主 `xnud` 通过 `/dev/fki-bus` 的 `ioctl` 注册/更新逻辑设备槽位（固定大小定长条目数组，带单调递增 `generation` 与设备位图）：
     ```c
     enum fki_dev_type {
         FKI_DEV_DISPLAY   = 1,  /* 多头支持：unit 0, 1, ... */
         FKI_DEV_GPU       = 2,  /* Vulkan/Metal RPC 通道 + 能力描述 */
         FKI_DEV_INPUT     = 3,  /* HID 事件环 */
         FKI_DEV_AUDIO     = 4,  /* PCM SHM + 路由控制 */
         FKI_DEV_EXTDISK   = 5,  /* 多槽热插拔外置块设备：unit 0..7 */
         FKI_DEV_POWER     = 6,  /* AC/电池/背光/合盖/睡眠事件 */
         FKI_DEV_HOSTCTL   = 7,  /* 宿主控制面：Wi-Fi/BT/音频切换/遥测 */
         FKI_DEV_CONSOLE   = 8,  /* 串口/急救控制台 */
         FKI_DEV_CLIPBOARD = 9,  /* 可选（直启模式下默认关闭，窗口模式启用） */
         FKI_DEV_CAMERA    = 10, /* Phase 4: V4L2 共享帧 */
         FKI_DEV_BT_HCI    = 11, /* Phase 4: 蓝牙 HCI 透传 */
     };
     ```
   - 设备上下线时更新槽位状态并触发 `FKI_EVENT_BUS`，macOS 侧 `XnuBus` 收到中断事件后自动发布或撤回对应 IOKit nub（天然支持多显示器、多 U 盘热插拔）。

2. **统一共享内存槽位（`fki_shm`，取代 `fki_fb.c` / `fki_audio.c` / `fki_clip.c`）**
   - `fki.h` 仅保留通用的 SHM 槽位注册/注销/通知接口：
     ```c
     int  fki_shm_register(unsigned int slot, fki_u64 pa, unsigned long size, unsigned int flags);
     void fki_shm_unregister(unsigned int slot);
     void fki_shm_notify(unsigned int slot, fki_u64 arg0, fki_u64 arg1);
     ```
   - 宿主侧通过 `/dev/fki-bus`（或按 slot offset `mmap`）直接映射物理页并 `poll`/`epoll` 等待通知，彻底消除三份重复的 miscdevice 样板代码。

3. **多通道事件驱动环（扩展 `fki_chan.c` + `fki_events()`）**
   - 将 `FKI_CHANNELS` 从 `2` 扩展至 `16`（或 `32`，匹配 `u32` `linux64_host_events` 位图），保持 `fki_chan.c` 现有的无锁 SPSC 环、严格 `HUP`/`EPIPE` 流语义和零拷贝唤醒机制。
   - 通道分配示例：
     - `chan 0`：Console（保持兼容）
     - `chan 1`：`XnuChan` / `HOSTCTL`（macOS 用户态控制代理 ↔ `xnud`，用于 Wi-Fi/音频/蓝牙/状态控制）
     - `chan 2`：`XnuBus` 控制面（设备枚举、Power/Backlight/Sleep/Display 模式协商）
     - `chan 3`：`XnuInput` HID 批量事件流（取代 `/dev/xnu-input` 与 1ms 轮询）
     - `chan 4..N`：按需留给 GPU 控制/多通道扩展（如 BT HCI、Camera 元数据）。

### 4.3 现有接口 → `FKI-Bus` 迁移对照表

| 现有组件 | 当前机制 | 迁移目标 |
|---|---|---|
| `fki_fb.c` (`/dev/xnu-fb`) | 独立 miscdev + `LINUX64_CALL_FB_FLUSH` | `fki_shm` slot (`FKI_DEV_DISPLAY`) + `FKI-Bus` 模式协商 |
| `fki_audio.c` (`/dev/xnu-audio`) | 独立 miscdev + `LINUX64_CALL_AUDIO_WAKE` | `fki_shm` slot (`FKI_DEV_AUDIO`) + `xnud` ALSA/PW |
| `fki_clip.c` (`/dev/xnu-clip`) | 独立 miscdev + `LINUX64_CALL_CLIP_WAKE` | `fki_shm` slot（仅窗口模式激活） |
| `fki_input.c` (`/dev/xnu-input`) | 独立 ring + 客体 1ms 轮询 | `FKI-Bus` 事件驱动通道（无输入零唤醒） |
| `fki_power.c`, `fki_backlight.c` | 内核态 `filp_open("/sys/...")` + 5s 轮询 | 移除内核 sysfs 读写；`xnud` 监听 `udev`/sysfs 变化经控制通道推送 |
| `fki_extdisk.c` (`/dev/xnu-extdisk`) | 单槽位 + 手工 `xnu-extdisk` + 客体轮询 | 多槽位（`0..7`）+ `udev` 自动热插拔 + `FKI_EVENT_BUS` 推送 |
| `fki_hostcall.c` (`/dev/xnu-hostcall`) | 同步请求-回复（用于 `xm2v-relay`） | 保留高吞吐 RPC 通道并纳入 `xnud` 统一托管（Phase 3 结合 DMA-BUF 减负） |
| `fki_chan.c` (`/dev/xnu-chan{0,1}`) | FKI v5 2 条字节通道 | 直接演进为 `FKI-Bus` 多通道事件环底座 |
| `fki_file_*`, `xnu0` TAP | 内核态直通 | **保持内核态直通**（性能关键路径） |

---

## 5. PC / 笔记本 vs Intel Mac 自适应策略

同一套直启底座在启动前由 `xnud` 自动完成硬件探测，免除手工编辑参数：

| 探测项 | 普通 x86_64 PC / 笔记本 | Genuine Intel Mac（Pre-T2 / T2） | 探测与决策逻辑 |
|---|---|---|---|
| **5 级页表 (`LA57`)** | 新 Intel/AMD CPU 默认开启 | 4 级页表 | 直启内核命令行默认注入 `no5lvl`；启动前仍校验 `/proc/cpuinfo` |
| **AppleSMC** | 无 `APP0001` | Pre-T2: PMIO `0x300..0x31f`；T2: `_CRS` MMIO（固件拒答时自动回退） | 有 `APP0001` 时先卸载 `applesmc`/`t2smc` 并探测 T2 MMIO / `0x304`；无 `APP0001` 时配 Split APFS 自动启用 `xnu_hw_smc=3`（`fake`） |
| **SMBIOS / 机型身份** | 检测 `/sys/class/power_supply/BAT*`：有电池默认 `MacBookPro16,1`（原生开启电池/触控板/合盖设置），无电池默认 `iMac20,1` | 直接读取 `/sys/class/dmi/id/{product_name,product_serial,product_uuid}` | 允许 `/etc/xnulinux-direct.conf` 显式覆盖 |
| **GPU & 显示器** | 支持 AMD (RADV)、Intel (ANV)、NVIDIA；双显卡笔记本 Vulkan 渲染与 DRM 扫屏解耦，默认优先选择独显（AMD/NVIDIA/Intel Arc）供 Metal 使用，并自动上报真实显存（支持配置显式指定 `DRM_CARD` / `VK_ICD`） | 老 Intel Mac 显卡由 Linux Mesa Vulkan 驱动 | 探测主连屏分辨率、物理尺寸（mm）、刷新率与 HiDPI 比例，自动下发 `XnuFramebuffer` 与 `GPU_MODEL`/`GPU_VRAM_MB` |
| **触控板 / 背光 / 电池** | I2C/USB HID 触控板、`/sys/class/backlight/*`、ACPI `BAT0`/`ACAD` | `bcm5974`/`applespi`、`gmux_backlight`/`apple_backlight`、`macsmc` | Linux 驱动统一标准化后经 `xnud` 暴露 |
| **无线与网络** | Intel/Realtek/Mediatek Wi-Fi + 以太网 | Broadcom Wi-Fi + 以太网 | Linux `iwd` / `systemd-networkd` 管理物理联网，NAT 或 L2 桥接透给 `xnu0` |

---

## 6. 分阶段详细实施计划

每个阶段都保持**可独立编译、可独立真机验证、可随时回退到常规 Linux**。

---

### Phase 0：当前工作区收尾与基线固化（✅ 已完成）

- **目标**：把当前 `x86_64-bringup` 分支未提交改动（含刚合入的 FKI v5 `fki_chan.c`、`XnuChan`、`0016-linux64-x86_64-host-events.patch` 等）整理验证并提交，确保后续直启与重构有干净的回退基线。
- **动作清单**：
  1. 运行模块编译检查（`fki.ko`、`xnu.ko`）与 `nm -u xnu-ko/xnu.ko` 确认仅依赖 `fki_*` 符号。
  2. 运行 `fki-ko/test/chan/run.sh`、`xnu-ko/test/run.sh`、`bash tests/scripts/run.sh` 与 SPDX 检查。
  3. 提交基线后，切出独立开发分支（`x86_64-direct-boot`）开展 Phase 1。
- **验收标准**：上述全部检查全绿；现有 `scripts/x86-boot.sh`（窗口与 `DISPLAY_MODE=drm`）行为无回归。

---

### Phase 1：最小直启闭环（Appliance Boot MVP，✅ 已完成并真机验证）

- **目标**：**不改动现有 FKI 内核 ABI**，先在现有 Debian 13 x86_64 环境上打通“开机直接进入全屏 macOS 桌面 + 关机/重启/急救闭环”，真机验证直启全流程。
- **已落地交付**：
  1. **预编译与可选 DKMS 安装（零开机编译）**：`scripts/x86-direct-install.sh`（支持 `install` / `boot-once` / `status` / `remove`），将 `fki.ko` 与 `xnu.ko` 安装到 `/lib/modules/$(uname -r)/extra/xnulinux/`（Secure Boot 自动 MOK 签名），将 `xnu-drm-kiosk`、`xnu-audiod`、`xnu-extdisk`、`xm2v-server`（含同目录 `libxnu_m2v.so`）、`xm2v-relay`、`vm-net-up.sh` 与 `xnu-direct-boot.sh` 部署到 `/usr/local/libexec/xnulinux/`，并将 `kc-x86_64.bin` / `macos26-os.tc` 预置到 `/lib/firmware/xnu/`。
  2. **无桌面 `systemd` 目标与服务**：
     - `tools/direct/xnulinux-direct.target`：基于 `basic.target`，拉起 `systemd-user-sessions.service`（清除 `/run/nologin` 保障 SSH 运维）、`getty@tty2.service`（备用控制台）、`plymouth-quit.service`（退出开机动画释放 DRM/TTY1）及宿主机已启用的网络/SSH 服务，显式冲突 `graphical.target`、`display-manager.service`、`getty@tty1.service`。
     - `tools/direct/xnulinux-direct.service`：使用 `StandardInput=null` + `StandardOutput=journal`（避免 `systemd` 257 的 `TTYReset=yes` 在 `KD_GRAPHICS` VT 上阻塞 `n_tty_read`/`flock`），由监管器按需通过 `KDSETMODE(KD_TEXT)` + `chvt 1` 接管 `/dev/tty1`。
     - 安装 `/etc/NetworkManager/conf.d/99-xnulinux-unmanaged.conf` 禁止 NetworkManager 抢占 `xnu0`。
  3. **独立 GRUB2 启动项与自动静态连续内存切分**：
     - `/etc/grub.d/43_xnulinux_direct` 保留原 Linux 默认启动项，注入 `systemd.unit=xnulinux-direct.target no5lvl quiet loglevel=2 vt.global_cursor_default=0`；默认 `CARVE_MB=auto` 区分独显（给无桌面 Linux 留 `1.5–2.5 GiB`）与核显（留 `3–4.5 GiB` 给 i915/AMDGPU GEM 与 Vulkan 编译堆，使 Intel ANV 的 50% `MemTotal` 堆满足显存需求且不触发 swap 抖动），且在已带 `memmap=` 的直启环境中重装时自动回收当前切分段重新计算（也可 `--carve-mb 0` 切回动态分配）。
     - 支持 `boot-once` 一键试启，下次重启自动回退原默认 Linux。
  4. **直启监管器、GPU 桥加固与全链路闭环（`tools/direct/xnu-direct-boot.sh`、`tools/hosted/xnu-drm-kiosk.c`、`gpu/xnu-m2v-remote/relay.c`、`patches/metal2vulkan/0009`）**：
     - 自动分配 CPU（3–7 核留 1 核、≥8 核留 2 核给 Linux 硬件驱动与 IRQ）、RAM、SMBIOS（电池判别 `MacBookPro16,1` / `iMac20,1` 或真 Intel Mac DMI）、AppleSMC、APFS UUID、DRM 分辨率/刷新率/HiDPI、ALSA 音频与延迟联网兜底 NAT（`! -o xnu0` MASQUERADE）。
     - 双显卡自动优先选择独显 Vulkan ICD（AMD/NVIDIA/Intel Arc，不受接屏核显限制）并自动上报 AMD/NVIDIA/Intel 显存（Intel 核显按 Linux 剩余内存的 50% 对齐上限，匹配 ANV 真实堆大小）。
     - 启用 Metal GPU 时 `SIP=auto` 自动使用 `lp-sip0=2050`（`0x802`，使 Apple `Metal.framework` 信任 `/Library/GPUBundles/XnuCpuMetal.bundle`，同时保持严格 AMFI + Static TrustCache + Split APFS 只读系统卷）。
     - `gpu/xnu-m2v-remote/relay.c` 改为全非阻塞 socket + 异步发送泵线程 + 20 ms 温和背压限速，彻底杜绝渲染器编译着色器或链路拥塞时阻塞 `/dev/xnu-hostcall` 引发的 XNU `pmap_flush_tlbs` IPI 超时 panic。
     - `gpu/xnu-cpu-metal/patches/metal2vulkan/0009-anv-gen9-withhold-float16.patch` 在 Intel Gen9/Gen9.5 及 Mesa < 26 ANV 上自动禁用 `ShaderFloat16`/`ShaderFmaFloat16`（改走 `f32`），根治 macOS 26 Tahoe Liquid Glass 小组件/Dock/图标中的 FP16 NaN 噪点。
     - `xnu-drm-kiosk` 支持 `--early-black`、`--tty`、启动 3s DRM 连接器重训重试、无 `SA_RESTART` 信号处理及退出码 `42`（`Ctrl+Alt+F12` / `Ctrl+Alt+Backspace` 逃生热键）；`xnu-direct-boot.sh` 使用 `exec` 直拉子进程、完整回收 `xm2v-server` 派生子进程并支持 `SIGTERM` 秒退急救菜单：macOS 关机 → 物理 `poweroff`、macOS 重启 → 物理 `reboot`、热键/超时/Panic → `/dev/tty1` 急救菜单。
  5. **自动化单测与真机验证**：
     - `tests/scripts/x86-direct-boot.test.sh`（49 项确定性 stand-in 测试）全绿；
     - 在 4 核 8 GiB Intel UHD 620 x86_64 实机上实测验证：无桌面 `xnulinux-direct.target` 启动、4608 MiB 静态连续内存（Linux 留 ~3.1 GiB、ANV 堆 ~1.58 GiB）、3+1 核隔离、1920×1080@60Hz DRM/KMS 零拷贝事件驱动直出、Intel ANV Vulkan Metal 加速（`XnuMetalCaps` + `DisplayPipe` + 零噪点 Lake Tahoe 壁纸/小组件/18 图标原生 Dock）、原生 `gui/501` Aqua 登录桌面（`WindowServer` / `loginwindow` / `Dock` / `Finder` / `ControlCenter` / `SystemUIServer`）、`xnulinux Audio`（2ch 输入/输出）、`en0` DHCP + 外部 NAT 转发、macOS `shutdown -r now` 触发物理重启，以及 1.4 秒干净 `systemctl restart` 无残留进程。
- **涉及新增/修改文件**：
  - `scripts/x86-direct-install.sh`（安装/卸载/状态/`boot-once`，预编译/DKMS、NetworkManager 排除 `xnu0` 与独立 GRUB 项）
  - `tools/direct/xnu-direct-boot.sh`（直启监管器、硬件自动分配、电源与 `tty1` 急救菜单；Phase 2A 并入 `xnud`）
  - `tools/direct/xnulinux-direct.target`, `tools/direct/xnulinux-direct.service`
  - `tools/hosted/xnu-drm-kiosk.c`（`--early-black`、`--tty`、3s DRM 重试、无 `SA_RESTART` 信号处理、热键退出码 `42`）
  - `gpu/xnu-m2v-remote/relay.c`, `gpu/xnu-m2v-remote/build.sh`（全非阻塞 hostcall 中继 + 异步 TX 队列与 20 ms 背压限速）
  - `gpu/xnu-cpu-metal/patches/metal2vulkan/0009-anv-gen9-withhold-float16.patch`（Intel Gen9/pre-Mesa-26 ANV 自动禁用 `ShaderFloat16`）
  - `scripts/x86-boot.sh`（同步修复 Split APFS 下 Metal GPU 的 `SIP=auto` 默认值 `lp-sip0=2050`）
  - `tests/scripts/x86-direct-boot.test.sh`（49 项单测）

---

### Phase 2：统一设备入口（单一代理 `xnud` + 内核 `FKI-Bus` / `XnuBus`）

分为 **2A（先统一用户态，风险低、收益立竿见影）** 与 **2B（再收敛内核 FKI v6 与 XNU 总线）** 两步推进：

#### Phase 2A：单一宿主设备代理 `xnud`（✅ 已完成并真机验证）

- **目标**：在不改动现有 FKI v5 内核 ABI 的前提下，用单一 C 守护进程 `tools/xnud/` 整合零散宿主进程，并补齐直启最急需的自动热插拔、进程监管与实时控制能力。
- **已落地交付（`tools/xnud/`，零 `libudev-dev` 依赖，`-O2 -Wall -Wextra -Werror` 全净编译）**：
  - `xnud_main.c`：单 `epoll` 事件主循环（`signalfd` + `timerfd` + `netlink` + DRM + `/dev/xnu-fb` + evdev + Unix 控制套接字 `xnud ctl status|attach|detach|disk-attach|disk-detach|disk-status`）；支持 `--ready-file` 原子就绪通知与 `--hotkey-pid` 双向 `SIGUSR1` 显示挂起/恢复（进入 `tty1` 急救菜单再按 `[A]` 返回时不断开 GPU/音频/外置盘）；`DisplayPipe` 激活且无挂起定时任务时自动解除 `timerfd` 实现空闲零唤醒。
  - `xnud_udev.c`：基于 Linux 原生 `AF_NETLINK` `NETLINK_KOBJECT_UEVENT`（内核 group 1，同时兼容解析 `libudev` group 2 头）的零外部依赖热插拔监听与解析器，向各子系统分发 `drm`/`input`/`sound`/`block`/`power_supply`/`backlight`/`acpi` 事件。
  - `xnud_drm.c`：吸收 `xnu-drm-kiosk.c`（`--probe`、`--early-black`、3s DP 重训重试、零拷贝 `/dev/xnu-fb` `DisplayPipe` VSync 翻页），新增 `SUBSYSTEM=drm` `change` 热插拔自动重探测/切屏/重应用模式与无损 `suspend`/`resume`。
  - `xnud_input.c`：吸收 evdev 采集与多指触控板手势，将所有 `/dev/input/event*` 直接纳入主 `epoll` 循环，收到 `SUBSYSTEM=input` `add`/`remove` 实时热插拔新接入的 USB/蓝牙键鼠并清零防粘连修饰键，彻底消灭 2s 轮询扫描。
  - `xnud_audio.c`：吸收 `xnu-audiod.c`（支持纯 ALSA 与编译期自动检测的可选 `libpulse-simple`），收到 `SUBSYSTEM=sound`/`drm` 热插拔事件时优先自动切换至新接入的 USB 耳机/DAC，拔出后无缝回退板载音频。
  - `xnud_storage.c`：通过 `NETLINK_KOBJECT_UEVENT` 自动发现未挂载的 USB 闪存与外置 USB SSD 并绑定到 `/dev/xnu-extdisk`（多层宿主盘保护：强制校验 USB 总线路径、非空介质，并严格排除内置 SATA/NVMe、虚拟设备、`/proc/mounts`、`/proc/swaps` 以及 `/`/`/boot`/`ROOTFS` 所在磁盘），支持多盘排队顺位晋升、Finder 推出检测（防重复重挂）及 `xnud ctl disk-*` 手动操作。
  - `xnud_gpu.c`：完整吸收非阻塞 `xm2v-relay`（异步 `tx_pump` 队列 + 20 ms 温和背压，杜绝 XNU `pmap_flush_tlbs` IPI 超时）与隔离 `xm2v-server` 独立进程组（`setpgid` + `PR_SET_PDEATHSIG`）监管，通过 `SIGCHLD` 捕获异常退出后按指数退避（200 ms 起）自动拉起渲染器，停机时 `SIGUSR2` 秒断 `read(/dev/xnu-hostcall)` 并完整回收进程组。
  - `xnud_power.c`：跟踪 `/sys/class/power_supply`、`/sys/class/backlight` 与 ACPI 合盖状态，状态变化实时入日志并经 `xnud ctl status` 暴露，为 Phase 2B `FKI-Bus` 推送与 Phase 3 休眠就位。
  - `tools/direct/xnu-direct-boot.sh`、`scripts/x86-direct-install.sh`：直启切换为单一 `xnud` 守护进程（自动清理升级残留的 `xnu-drm-kiosk`/`xnu-audiod`/`xm2v-relay`），保留 `scripts/x86-boot.sh` 非直启链路零回归。
- **自动化测试与真机验证**：
  - `tools/xnud/test_xnud.c`（ASan + UBSan 35/35 通过，纯 ALSA `HAVE_PULSE=0` 编译通过）；`tests/scripts/x86-direct-boot.test.sh`（50/50 通过）；
  - 在 4 核 8 GiB Intel UHD 620 实机上实测验证：`xnulinux-direct.service` 宿主进程树收敛为单一 `xnud` + `xm2v-server`；零噪点 macOS 26.7.3 Aqua 桌面（`DisplayPipe active`、`xnud ctl status` 全子系统健康）；`xnud ctl detach`/`attach` 实时挂起恢复显示且 `xm2v-server` 保持同 PID 零中断；真实内核 DRM/输入 uevent 实时送达；`xnud ctl disk-attach`/`disk-detach` 170 ms 联动客体 `XnuExtDisk` 挂卸；`SIGKILL` 杀掉 `xm2v-server` 后 200 ms 自动拉起恢复（`restarts=1`）；`systemctl restart` 1.84s 完成零残留。

#### Phase 2B：内核 `FKI-Bus`（FKI v6）与 macOS `XnuBus`（✅ 已完成并真机验证）

- **目标**：收敛 `fki-ko/`、`xnu-ko/`、`linux64_abi.h` 与 `kexts/` 的碎片化接口，全面切入事件驱动零轮询。
- **已落地交付**：
  1. **FKI v6 内核统一层（`fki-ko/`）**：
     - `fki-ko/fki.h` 升级至 `FKI_VERSION = 6`、`FKI_CHANNELS = 16`，新增 `FKI_EVENT_{BUS,INPUT,POWER,EXTDISK,NET,BUS_MASK}` 事件位图、统一 SHM 接口 `fki_shm_{register,unregister,notify}` 及单一总线调用 `fki_bus_op()`；新增 GPL 用户态 UAPI 契约 `fki-ko/fki_bus_uapi.h`。
     - `fki-ko/fki_shm.c`：合并原 `fki_fb.c`、`fki_audio.c`、`fki_clip.c` 为 8 槽位统一 SHM 驱动（支持 `/dev/fki-bus` `FKI_BUS_BIND_SHM` 及向后兼容薄别名 `/dev/xnu-{fb,audio,clip}`）。
     - `fki-ko/fki_bus.c`：暴露 `/dev/fki-bus` 统一管理单调递增 `generation` 的 Device Table、事件驱动 HID 输入环（`FKI_EVENT_INPUT` + `/dev/xnu-input` 薄别名）、宿主推送电源/背光/合盖遥测（`FKI_EVENT_POWER | FKI_EVENT_BUS` + 客体背光请求 `poll()` 秒唤醒，彻底删除内核态 `filp_open("/sys/...")`）以及多槽位（`0..7`）热插拔外置盘（`FKI_EVENT_BUS | FKI_EVENT_EXTDISK` + 客体 Finder 推出即时唤醒）。
     - 完整删除 7 个旧文件：`fki_fb.c`、`fki_audio.c`、`fki_clip.c`、`fki_power.c`、`fki_backlight.c`、`fki_extdisk.c`、`fki_input.c`；`fki_common.c` 在 `fki_net_xmit()` 触发 `FKI_EVENT_NET`。
  2. **XNU 机器层（ABI v9）与 `xnu.ko` 精简**：
     - `xnu-patches/include/linux64_abi.h` 升级至 `LINUX64_ABI_VERSION = 9`、`LINUX64_CHANNELS = 16`，新增 `LINUX64_CALL_BUS = 825` 与 `LINUX64_EVENT_*`，退役 12 个分散的旧 `831..839, 843..845` 调用号；`bsd/kern/linux64_host.c` 导出 `linux64_event_register/unregister`（高 16 位总线事件经 `THREAD_CALL_OPTIONS_ONCE` 回调）、`linux64_bus_*`、`linux64_shm_notify` 与 `linux64_disk_discard`。
     - `xnu-ko/xnu_main_x86_64.c` 切至 `fki_shm_*` 与 `fki_bus_op` 并转发 `FKI_EVENT_BUS_MASK`；`nm -u xnu-ko/xnu.ko` 符号数由 **81 精简至 65（-20%，严格仅含 `fki_*`）**，新增运行期 `perf=1` 2s 周期 `bus[in,pwr,ext,shm]` 统计输出。
  3. **macOS 统一总线 `kexts/XnuBus/` 与零轮询薄壳 kexts**：
     - 新增 `kexts/XnuBus/`（IOKit 总线驱动，监听 `LINUX64_EVENT_BIT_BUS`，按 Device Table 动态发布/撤回 `XnuBusDevice` 子 nub，含 `IOBSD` 门控的多槽位 `XnuExtDiskNub0..7`），加入 `scripts/x86-build-kexts.py`（12 个原生 kext）。
     - 全部原生 kext（`XnuInput`、`XnuPower`、`XnuExtDisk`、`XnuEthernet`、`XnuFramebuffer`、`XnuAudio`、`XnuClipboard`）切换至事件驱动或 `linux64_bus_*`/`linux64_shm_notify` 命名接口，**全仓 `kexts/Xnu*/` 彻底清零裸 `linux64_hook` 魔数**；`XnuInput`/`XnuPower`/`XnuExtDisk`/`XnuEthernet` 全部移除空闲轮询。
  4. **宿主侧 `tools/xnud/` 与 `tools/hosted/xnu-extdisk.c` 迁至 `/dev/fki-bus`**：
     - `xnud_main.c` 将 `/dev/fki-bus` 纳入主 `epoll` 循环即时响应客体背光调节与 Finder 推出事件（删除原 1s 存储轮询定时器）；`xnud_drm.c`/`xnud_audio.c` 使用 `FKI_BUS_BIND_SHM`，`xnud_input.c` 使用 `FKI_BUS_INPUT_WRITE`，`xnud_storage.c` 升级为 8 槽位并行外置盘热插拔，`xnud_power.c` 采集完整 sysfs 电池/背光/合盖遥测并经 `FKI_BUS_{POWER,BACKLIGHT}_SET` 推送。
  5. **自动化测试与实机验证**：
     - 新增 `fki-ko/test/bus/`（ASan + UBSan 5/5 覆盖真实 `fki_shm.c` + `fki_bus.c`，接入 `.github/workflows/modules.yml`）；`fki-ko/test/chan/run.sh`（16 通道 12/12）、`xnu-ko/test/run.sh`（70/70）、`tools/xnud/test_xnud`（37/37，含纯 ALSA 编译）、`tests/scripts/run.sh`（50/50）与 `tests/tools`（28/28）全绿。
     - 在 Intel UHD 620 实机（Debian 13 Linux `6.12.111` + macOS 26.7.3）真机验证：10.5s 启动进入纯原生 Aqua 桌面（`XnuBus` 发布 8 个 `XnuBusDevice` nub）；桌面空闲 `xnu.ko perf=1` 显示 `bus[in=0,pwr=0,ext=0,shm=0]` 且无 `c818`/`c825` 轮询调用（`c810=2948~2980pm` 近满核休眠）；`FKI_BUS_INPUT_WRITE` 单次注入精确唤醒 1 次并立即回零；双外置盘（`slot=0` RW + `slot=1` RO）并行挂卸延迟 **0.57–1.23 ms**（原轮询 170–1000 ms）；事件驱动 `XnuEthernet` `en0` ping 平均 RTT **0.080 ms**（最小 `0.057 ms`）；`FKI_BUS_POWER_SET` 推送模拟电池/AC 切换实时同步至 `pmset -g batt`。

---

### Phase 3：主力机日常体验补齐（直启后的三大关键体验）

#### 3.1 macOS 宿主控制桥（Wi-Fi / 音频 / 外置盘 / 硬件遥测，✅ 已完成并真机验证）

- **痛点**：直启后用户没有 Linux UI，无法扫 Wi-Fi、输密码、切音频输出、推出外置盘、查看宿主温控负载或切回 Linux 恢复环境。
- **已落地交付**：
  1. **共享 NDJSON 协议（`tools/hosted/xnu_hostctl_proto.h`，MIT）**：复用 `XnuChan` 通道 1（Linux `/dev/xnu-chan1` ↔ macOS `/dev/xnuchan1`，`uid 501`、`mode 0600`、单连接互斥、零内核新接口），采用单行 UTF-8 NDJSON 帧格式，覆盖 `ping` / `status` / `wifi_scan` / `wifi_connect` / `wifi_disconnect` / `wifi_forget` / `wifi_radio` / `audio_set` / `disk_eject` / `rescue_console` / `reboot_linux`。
  2. **宿主侧无阻塞控制后端（`tools/xnud/xnud_hostctl.c`、`xnud_audio.c`、`xnud_storage.c`、`xnud_power.c`、`xnud_gpu.c`、`xnud_main.c`）**：
     - 独立零轮询 `poll()` 工作线程监听 `/dev/xnu-chan1`（空闲零唤醒，耗时 Wi-Fi 扫描/关联不阻塞 DRM/输入主循环；并修正 `xnud_gpu_on_sigchld` 仅回收 `server_pid` 避免抢收子进程状态）。
     - 自动探测并同时兼容 **NetworkManager (`nmcli`)** 与 **`iwd` (`iwctl`)**，全程通过 `fork()` + `execvp()` 传参（零 shell 拼接，杜绝注入），支持 SSID 去重（保留最强信号与连接态）、已保存配置识别、密码连接/断开/忘记与射频开关。
     - 实时枚举 `/proc/asound/pcm` + `/sys/class/sound` 全部播放输出（Analog / HDMI / DP / USB 耳机/DAC）与 `Automatic (USB Priority)` 并线程安全秒切 `xnud_audio` 输出流；汇总 `XnuExtDisk` 外置盘列表与推出、宿主机 CPU 占比 / 负载 / 内存 / `hwmon` CPU·GPU 温度 / 风扇转速 / 电源遥测，以及一键切回 TTY1 急救菜单或通过 `grub-reboot` 预约下次重启进入 Linux。
  3. **原生 macOS 菜单栏应用（`tools/hosted/XnuHostBar.m`、`XnuHostBar-Info.plist`）**：
     - 纯 Objective-C AppKit `LSUIElement` 菜单栏 App（SF Symbols 图标，无 Dock 图标），本地交叉编译、Apple CoreTrust ad-hoc 签名并自动合入 v2 Static TrustCache（`scripts/x86-build-metal-bundle.sh`、`scripts/x86-prep-apfs.sh`、`scripts/x86-setup-desktop.py`、`scripts/x86-boot.sh`），通过 `/Library/LaunchAgents/xnulinux.hostbar.plist` 随 Aqua 登录自启。
     - **空闲零轮询**：仅在用户点开菜单时按需请求 `status` 与 `wifi_scan`（展开期间 3s 刷新，关闭立即停表）；点击未保存加密 Wi-Fi 弹出原生 `NSSecureTextField` 密码框，点击声卡/外置盘/重启项实时执行。
- **自动化测试与实机验证**：
  - `tools/xnud/test_xnud.c` 新增 Phase 3.1 专项套件（ASan + UBSan **56/56 通过**，覆盖 `nmcli` 转义与去重、`iwctl` ANSI 清理、`asound/pcm` 多播放端枚举、`hwmon`/proc 遥测与 NDJSON RPC 校验）；纯 ALSA `HAVE_PULSE=0` 与全量仓库测试全绿。
  - 在 Intel UHD 620 + Intel CNVi Wi-Fi（`wlp0s20f3`）实机验证：冷启自动拉起 `XnuHostBar.app`（通过严格 AMFI Static TrustCache 校验）并建立 `/dev/xnuchan1` ↔ `/dev/xnu-chan1` 会话（`hostctl: open=1 connected=1 wifi=nmcli(wlp0s20f3)`）；顶部菜单栏正常展示原生 SF Symbol 图标与 Liquid Glass 下拉菜单（实时列出附近 Wi-Fi 列表与信号强度/锁图标、Ethernet IP、`PCH — ALC233 Analog / HDMI 0..2` 声卡与实时 CPU/内存/64°C 温度遥测）；直接点击菜单项成功将宿主音频输出实时切换至 `plughw:0,3`（HDMI 0）、`plughw:0,0`（Analog）并切回 `auto`。
- **Phase 3.1B 系统侧深度原生化（✅ 已完成并真机验证）**：
  1. **原生 CoreAudio 多设备音频（控制中心 & 系统设置 → 声音）**：在 `tools/hosted/xnu_audio_shm.h` 首页剩余空间增加动态宿主音视频设备目录（最多 16 输出 + 8 输入，向后兼容旧版 `xnu-audiod`）；`fki-ko/` 新增 `FKI_EVENT_AUDIO`（bit 22）与 `FKI_BUS_AUDIO_NOTIFY`（`nm -u xnu.ko` 严格维持 **65 个 `fki_*` 符号**）；`kexts/XnuAudio/` 通过 `IOAudioEngineUserClient` 异步 Mach 通知将热插拔事件零轮询推送至 `tools/hosted/xnu-audio-plugin.c`；每个宿主 Analog / HDMI / DP / USB 耳机输出与麦克风直接以独立原生 `AudioDevice`（含对应 `BuiltIn` / `HDMI` / `DisplayPort` / `USB` 传输类型与独立音量/静音）接入 **macOS 控制中心与系统设置 → 声音**，点击即可实时切换宿主 ALSA 播放/采集流并支持 USB 耳机热插拔动态增删。
  2. **原生 AppleSMC 实时温度与风扇传感器**：`fki-ko/` 新增 `FKI_BUS_TELEM_SET` / `FKI_BUS_OP_TELEM_READ` 与 2s 节流按需唤醒 `FKI_BUS_HOST_EV_TELEM`（空闲零轮询）；`tools/xnud/xnud_power.c` 采集 `hwmon` CPU/GPU/主板温度及风扇 RPM 推送至 `FKI-Bus`；`kexts/XnuSmcNub/XnuSmcNub.cpp` 修正 `kSmcCmdGetKeyInfo`（`0x13`）6 字节序 `[size, type[0..3], attr]` 并动态返回真实 `TC0P`/`TC0D`/`TC0E`/`TC0F`/`TCXC`/`TG0P`/`TG0D`/`TG0F`/`TB0T`/`Ts0P`（`sp78`）与 `FNum`/`F0Ac`/`F0Mn`/`F0Mx`/`F0ID`（`fpe2`）键值，直接对接苹果原生 `AppleSMC` / `powermetrics` 及系统监控工具。
  3. **外置 USB 盘真实厂商/型号透传 & 极简顶栏**：`fki_bus_extdisk`（兼容 24B/72B 调用方）与 `xnud_storage.c` 探测 `/sys/block/<dev>/device/{vendor,model}` 透传至 `kexts/XnuDisk/`，Finder 与磁盘工具原生展示真实 U 盘/移动硬盘名称；`XnuHostBar.app` 精简移除冗余声卡切换列表，改为直达原生「声音设置…」与「网络设置…」入口并保留 Wi-Fi、外置盘与宿主机急救/重启Linux。
  4. **自动化测试与实机验证**：`fki-ko/test/bus/run.sh`（ASan + UBSan **7/7**）与 `tools/xnud/test_xnud`（ASan + UBSan **65/65**，纯 ALSA `HAVE_PULSE=0` 通过）全绿；在 Intel UHD 620 实机冷启验证：macOS 原生「系统设置 → 声音」与 `system_profiler SPAudioDataType` 自动发现全部 4 路播放端（`ALC233 Analog` Built-in + `HDMI 0..2` HDMI）及 1 路麦克风并实测点击切换与 `afplay` 实时切流（`plughw:0,0` ↔ `plughw:0,3`）；`AppleSMCClient` 原生读取全部温控与风扇键（`TC0P`/`TC0D`/`TC0F`/`TCXC`/`TG0P`/`TG0D` `69.0°C`、`TB0T` `60.0°C`、`FNum`/`F0Ac`/`F0Mn`/`F0Mx` 全返回 `kr=0`，与宿主 `hwmon` 实时一致）；`XnuExtDisk` 实测上报 `SanDisk` / `Extreme Pro SSD`；桌面空闲 `xnu.ko perf=1` 维持 `bus[in=0,pwr=0,ext=0,shm=0]` 零轮询。

#### 3.2 Vulkan DMA-BUF → DRM/KMS 零拷贝直出 + 多显示器（✅ 已完成并真机验证）

- **痛点**：原链路每帧渲染完成后需从 Vulkan GPU readback 回 guest 内存，再经 `XnuFramebuffer` 拷贝到 VRAM SHM 并由 DRM 端 CPU 拷贝至 dumb buffer（高分辨率/高刷新率下 CPU 与内存带宽瓶颈明显），且仅支持单路显示输出。
- **已落地交付**：
  1. **Vulkan 独立 DMA-BUF 显存导出与 GPU-only Blit（`gpu/xnu-cpu-metal/src/xnu-m2v-bridge/`）**：
     - 在 Rust 桥接层 `libxnu_m2v.so` 中通过 `ash` 0.38 与 `dev.raw()` + `VkMemoryDedicatedAllocateInfo` + `VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT` + `dev.new_buffer_with_vk_buffer()` 为每个 DisplayPipe swapchain 表面分配独立 GEM BO（`offset=0`，256B 行对齐，线性 modifier，避免 Intel i915 对共享内存池非零 offset 的 `-EINVAL` 及 `dma_resv` 隐式同步争抢），零上游 `metal2vulkan` 补丁；通过 `xm2v_host_dmabuf_blit_texture` 在 GPU 侧完成纯设备端 `copy_from_texture_to_buffer`。
  2. **本地 DMA-BUF 协议与 RPC v7（`gpu/xnu-m2v-remote/`）**：
     - 新增 `dmabuf_proto.h`（`AF_UNIX` `SOCK_SEQPACKET` + `SCM_RIGHTS` 注册/注销握手协议）；`proto.h` 升至 `XR_VERSION = 7`（166 个导出函数，新增 `xm2v_dmabuf_present` 与 `xm2v_dmabuf_release_surface`）；`server.c` 维护每连接 16 槽位 DMA-BUF 缓存并按需直连 `$XNUD_DMABUF_SOCK` 完成同步注册握手与 GPU-only blit，退出时自动回收。
  3. **FKI-Bus 多显与 DMA-BUF 内核态通道（`fki-ko/`、`xnu-ko/`、`xnu-patches*`）**：
     - `fki.h` / `linux64_abi.h` / `fki_bus_uapi.h` 新增独立事件位 `FKI_EVENT_DISPLAY`（bit 21）、多显共享内存槽 `FKI_SHM_FB0..3`（槽位 0/3/4/5）、`FKI_MAX_DISPLAYS = 4`、`fki_bus_display` 拓扑表及总线操作 `DISPLAY_GET` / `DISPLAY_PRESENT` / `SHM_REGISTER` / `SHM_UNREGISTER`（与 `FKI_BUS_DISPLAY_SET` / `FKI_BUS_DMABUF_STATE` / `FKI_BUS_DISPLAY_TAKE_PRESENT` ioctl）；`nm -u xnu-ko/xnu.ko` 严格维持 **65 个 `fki_*` 符号**零新增。
  4. **macOS 多显示器与零拷贝 Metal 呈现（`kexts/XnuFramebuffer/`、`gpu/xnu-cpu-metal/src/xnu-cpu-metal-bundle/XnuCpuMetalPlugin.mm`）**：
     - `XnuAGDC` 下挂 4 个独立 `XnuDisplayPipeNub`（`display0..display3`），支持最多 4 个 `XnuIntelFramebuffer` 并行工作；监听 `LINUX64_EVENT_BIT_DISPLAY` 实现热插拔动态分配/释放副屏 VRAM（单屏时 3 个空闲副屏仅占 12 KiB 占位，且 `hasDDCConnect=false` 零幽灵屏）并触发 `kIOFBConnectInterruptType`；`IOAccelDisplayPipeUserClient2` 支持多管道 `0..3` 并将 DisplayPipe 呈现 surface ID 发布于 `XnuDisplayNub::XnuDisplaySurfaces`。
     - `XnuCpuMetalPlugin.mm` 对已注册 DisplayPipe swapchain 表面优先调用 `xm2v_dmabuf_present`，成功后跳过 `xm2v_texture_get_bytes` CPU 回读；`XnuFramebuffer::presentIOSurface` 经 `linux64_bus_display_present` 直接触发宿主翻页，跳过 `blitIOSurface`；首帧、远程渲染、窗口 viewer 或不支持的缩放格式自动无缝回落至 SHM。
  5. **Atomic KMS + DMA-BUF 直出 + 多显热插拔守护进程（`tools/xnud/`、`tools/direct/xnu-direct-boot.sh`）**：
     - `xnud_drm.c` 升级为 `DRM_CLIENT_CAP_UNIVERSAL_PLANES` + `DRM_CLIENT_CAP_ATOMIC`（硬件平面缩放 + `DRM_MODE_ATOMIC_TEST_ONLY` 校验，旧显卡自动回落 Legacy KMS）、`SOCK_SEQPACKET` + `SCM_RIGHTS` DMA-BUF 服务端（`drmPrimeFDToHandle` + `drmModeAddFB2WithModifiers` + 32 槽缓存与在屏延迟释放防黑屏）、最多 4 路 CRTC 并行扫描与 `SUBSYSTEM=drm` 热插拔推送（内置屏 `eDP`/`LVDS`/`DSI` 优先占 `unit=0`，多屏时 `xnud_input` 自动切至相对鼠标跨屏移动），并新增 `xnud ctl screenshot PATH [UNIT]` 直接经 `DMA_BUF_IOCTL_SYNC` 截取实时零拷贝画面。
- **自动化测试与实机验证**：
  - `fki-ko/test/bus/run.sh`（ASan + UBSan 6/6，含多显与 DMA-BUF 全流程测试）、`tools/xnud/test_xnud`（ASan + UBSan 43/43，含 `SOCK_SEQPACKET` + `SCM_RIGHTS` 与多显优先级/延迟回收测试）、`fki-ko/test/chan/run.sh`（12/12）、`xnu-ko/test/run.sh`（70/70）与 `tests/scripts/run.sh` 全绿。
  - 在 Intel UHD 620（CFL GT2，Debian 13 Linux `6.12.111` + macOS 26.7.3）实机验证：`atomic=1 prime=1 dmabuf=1` 首启即激活，双缓冲 swapchain（`surf=0x1 -> fb=122`、`surf=0x2 -> fb=128`）全程走 Atomic KMS DMA-BUF 零拷贝直出（`XnuIntelFramebuffer[0]` `XnuDirectFrames=448/452`，稳态期间 `dmabuf_flips` 持续递增而 `shm_blits` 纹丝不动，`xnud ctl screenshot` 直采 GEM BO 画面清晰无伪影）；单屏下仅出现 1 个 `AppleDisplay` 零幽灵屏；运行期注入 `FKI_BUS_DISPLAY_SET(unit=1, 1280x720@60Hz)` 实时热插拔出第 2 个 `AppleDisplay` 并成功渲染呈现 DisplayPipe 帧，断连后瞬间干净卸载恢复单屏。

#### 3.3 双向睡眠与合盖挂起（S3 / s2idle）

- **方案**：
  1. 笔记本合盖或 macOS 点击“睡眠” → `XnuPower` 捕获 `IOPMrootDomain` 休眠通知，等待磁盘 `doSynchronize()` 落盘后经 `FKI-Bus` 发出 `SUSPEND_REQ`。
  2. `xnud` 通知 `fki.ko` 冻结全部 XNU vCPU 线程于安全边界（`fki_idle_until` 屏障，保存 FPU/XSAVE 与控制寄存器状态）→ 释放 DRM/Audio 句柄 → 写入 `/sys/power/state`（`mem`）进入真实硬件睡眠。
  3. 开盖/按电源键硬件唤醒 → Linux 恢复硬件驱动 → `xnud` 重建 DRM/Audio/Input → `fki.ko` 重同步 `TSC`/`rtclock` 与 wallclock 并解除 vCPU 冻结 → 投递 `WAKE` 事件唤醒 macOS `IOPMrootDomain` 与屏幕。
- **验收标准**：合盖后整机进入真实低功耗睡眠（风扇停转/电源灯呼吸），开盖 3 秒内恢复原桌面会话且时间准确、Wi-Fi/音频/GPU 不掉线。

---

### Phase 4：进阶外设生态 & 独立精简底座镜像

1. **摄像头（高性价比）**：Linux `uvcvideo` (`/dev/video*`) → `xnud` 写入 `FKI_DEV_CAMERA` 共享帧环 → macOS 用户态 **CoreMediaIO Camera Extension**（无需写内核 kext，直接支持 FaceTime/Zoom/浏览器视频）。
2. **原生蓝牙（✅ 已完成并真机验证）**：
   - 架构：宿主侧 `tools/xnud/xnud_bt.c` 独立零轮询 `poll()` 线程通过 Linux 原生 `AF_BLUETOOTH`/`BTPROTO_HCI`/`HCI_CHANNEL_USER` 接管物理 `hciN`（无 `libbluetooth-dev` 依赖，退出自动恢复 `HCIDEVUP`），经 FKI 字节通道 2（`/dev/xnu-chan2` ↔ `kexts/XnuChan` `/dev/cu.BLTH` POSIX TTY 接口，零新增 `fki_*` 符号）向 macOS 原生 `/usr/sbin/bluetoothd`（`bt-transport-override=1`）+ 未修改的 `IOBluetoothFamily`/`IOBluetoothHIDDriver` 透传完整 H4 HCI（CMD/ACL/SCO/EVT/ISO）。
   - 非 Broadcom 硬件（Intel/Realtek/MediaTek 等）兼容层：`tools/hosted/xnu-bluetool.c`（Static TrustCache 签名，`RunAtLoad` 监听 `com.apple.BlueTool` Mach XPC）接管 Broadcom 固件下载请求并在早期启动竞态时自动拉起 `bluetoothd`；`xnud_bt.c` 将全部标准 SIG HCI 命令直通真实硬件，仅拦截非 Broadcom 控制器不支持的 Broadcom 私有 VSC（合成 `0xfc79` 基线芯片信息、`0xfcfe` 正常模式及 UART 命令）并在首次随机地址 LE 扫描/广播前按 Bluetooth Core Spec 注入 `HCI_LE_Set_Random_Address`（`0x2005`），解决 Intel 等严格 BT 5.x 控制器返回 `0x12`（Invalid Parameters）的问题。
   - 实机与自动化测试：`tools/xnud/test_xnud`（ASan + UBSan **81/81** 通过，含 H4 拆粘包、sysfs 发现、VSC 过滤与 LE 随机地址检测）、纯 ALSA `HAVE_PULSE=0` 与 `tests/scripts/run.sh` 全绿；在 Intel 9460/9560 CNVi 蓝牙（`hci0`）实机冷启零手动干预自动上线，`system_profiler SPBluetoothDataType` 显示真实硬件地址、`State: On` 与完整服务集（`HFP AVRCP A2DP HID Braille LEA AACP GATT SerialPort`），macOS 原生「系统设置 → 蓝牙」开启并实时扫描发现周围真实蓝牙设备。
3. **原生 Wi-Fi（✅ 已完成并真机验证）**：
   - 架构：在 `BootKernelExtensions.kc` 保留苹果未修改的 `IO80211Family`、`IOSkywalkFamily`、`corecapture` 与关联驱动，并在 `scripts/x86-kclink.py` 新增多虚表继承与纯虚槽链接期校验；新增原生 C++ IOKit 驱动 `kexts/XnuWifi/`（APSL-2.0，由 `XnuWifiNub` 共享 `IO80211WorkQueue`、`XnuWifiController : IO80211Controller`（465 槽）与 `XnuWifiInterface : IO80211InfraProtocol`（670 槽）组成，严格零新增 `fki_*` 符号），经 FKI 字节通道 3（`linux64_chan_*`，事件驱动零空闲轮询）桥接宿主 `tools/xnud/xnud_wifi.c`（独立 `poll()` 线程 + `xnu-wifi0` TAP `192.168.78.1/24` + NAT + 受管前台 `dnsmasq` + 安全 `fork/execvp` `nmcli` 控制），同时在根文件系统启用原生 `/usr/libexec/airportd`。
   - 关键 ABI 与状态机闭环：创建 `CCPipe`（type 0 `CCLogPipe` + type 1 `CCDataPipe`）与 `IO80211FaultReporter::allocWithParams`，经 `fWorkQueue->runAction()` 在门内向 `IO80211PostOffice` 投递 `APPLE80211_M_DRIVER_AVAILABLE`（`0x37` / 248B）与 `APPLE80211_M_RESET_INTERFACE`（`0x31` / `1`）激活 `WCLSystemStateManager` 与 `WCLConfigManager` 信道表；精确对齐 `BeaconMetaData` 字段并合成 802.11 Beacon/HT/RSN IE；在 Skywalk RX 路径通过 `IOSkywalkPacket::prepareWithQueue(nullptr, 2, 0)` 绑定 buflet 缓冲区，实现完整 WCL 扫描、关联（支持 32B PMK 64-hex / 明文密码 / 已保存连接与失败配置自动清理）、开关射频与数据面收发。
   - 实机与自动化测试：`tools/xnud/test_xnud`（ASan + UBSan **90/90** 通过，含长度前缀拆粘包、`nmcli` 转义字段解析、信号转 RSSI 与 PMK 编码）、纯 ALSA `HAVE_PULSE=0`、`tests/scripts/run.sh`、`fki-ko/test/{bus,chan}/run.sh` 与 `xnu-ko/test/run.sh` 全绿；在 Intel CNVi Wi-Fi（`wlp0s20f3`）实机与原生蓝牙并发冷启上线，`networksetup` 与 `system_profiler SPAirPortDataType` 识别 `en1` 及全部 2.4/5 GHz 真实周围热点、信道与 WPA2 安全属性，顶部菜单栏与 macOS 原生「系统设置 → Wi-Fi」实时展示周围网络并支持开关射频与发起 WPA2 关联。
4. **独立精简底座镜像 / UKI**：
   - 将 Phase 1 的“完整 Debian + `xnulinux-direct.target`”进一步收窄为只读 SquashFS / EROFS + UKI（仅含 Linux 6.12+ 内核、常见 x86_64 硬件固件 `linux-firmware` 子集、最小 glibc、Mesa/Vulkan ICD、libdrm、ALSA、iwd、udev、`xnud`、`fki.ko`、`xnu.ko`），整套底座镜像体积控制在 **300~500 MiB**；支持 A/B 分区原子升级。

---

## 7. 风险与回退矩阵

| 风险点 | 影响 | 缓解与回退策略 |
|---|---|---|
| 启动失败黑屏、无法操作 | 用户进不了 macOS 也看不到 Linux | Phase 1 起强制保留原 Linux 默认 GRUB 项 + `boot-once` 验证；`xnud` 30s 启动超时与 `Ctrl+Alt+F12` 强制释放 DRM 并切入 `tty1` 急救菜单 |
| 双显卡笔记本（Optimus / AMD Hybrid）选错 GPU 或黑屏 | 无显示或回退到软件渲染 | `xnud_drm` 优先按物理 connected connector 匹配主显示卡，提供 `/etc/xnulinux-direct.conf` 手动锁定 `DRM_CARD` / `VK_ICD` |
| GPU 驱动（Mesa/NVIDIA）在长跑中崩溃 | 画面卡死 | `xm2v-server` 与 `xnud` 进程隔离；崩溃后自动重启渲染器并通知 `WindowServer` 重建上下文，不连累宿主机 |
| 睡眠唤醒后 TSC 偏移或 GPU 上下文丢失 | 唤醒卡死或时间错乱 | 睡眠前强制同步磁盘，唤醒后由 `fki_x86_64` 校准时钟偏移并向客体触发显式 reset/re-init 流程 |
| 升级 Linux 内核后 `.ko` 版本不匹配 | 无法加载 `fki.ko`/`xnu.ko` | Phase 1 集成 DKMS 钩子，内核升级自动重编并 MOK 签名；同时保留上一版本内核 GRUB 项 |

---

## 8. 新会话接续指引（Context Handoff）

在新的独立会话中启动任一阶段时，可按以下最小清单快速重建上下文：

1. **必读文档**：
   - 本规划文档：`docs/x86_64-direct-boot-plan.md`
   - 仓库规范与许可边界：`AGENTS.md`
   - x86_64 现有架构手册：`docs/x86_64.md`
2. **按阶段定向阅读代码**：
   - **做 Phase 1**：读 `scripts/x86-boot.sh`、`scripts/install-service.sh`、`tools/hosted/xnu-drm-kiosk.c`、`tools/hosted/xnu-audiod.c`、`xnu-ko/xnu_main_x86_64.c`（`LINUX64_CALL_HALT` 与模块参数部分）。
   - **做 Phase 2**：读 `fki-ko/fki.h`、`fki-ko/fki_bus_uapi.h`、`fki-ko/fki_chan.c`、`fki-ko/fki_shm.c`、`fki-ko/fki_bus.c`、`xnu-patches/include/linux64_abi.h`、`xnu-patches-x86_64/0016-linux64-x86_64-host-events.patch`、`kexts/XnuBus/XnuBus.cpp`、`tools/xnud/`。
   - **做 Phase 3**：读 `gpu/xnu-m2v-remote/`、`kexts/XnuFramebuffer/`、`kexts/XnuPower/XnuPower.cpp`、`fki-ko/fki_x86_64.c`、`fki-ko/fki_bus.c`、`tools/xnud/`。
3. **每次改动后的必跑检查**：
   - 模块编译与边界：`make -C /lib/modules/$(uname -r)/build M=$PWD/fki-ko modules`、`make -C /lib/modules/$(uname -r)/build M=$PWD/xnu-ko KBUILD_EXTRA_SYMBOLS=$PWD/fki-ko/Module.symvers modules`、`nm -u xnu-ko/xnu.ko`
   - 单元测试：`fki-ko/test/chan/run.sh`、`fki-ko/test/bus/run.sh`、`xnu-ko/test/run.sh`、`make -C tools/xnud clean test`、`bash tests/scripts/run.sh`
   - SPDX 检查：确保所有新增源码文件前 3 行包含正确的 `SPDX-License-Identifier`。
