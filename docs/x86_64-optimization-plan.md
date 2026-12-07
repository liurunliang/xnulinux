<!-- SPDX-License-Identifier: GPL-2.0-only -->
# x86_64 性能深水区与全栈优化路线图（Stage 1–9）

> 本文档承接 [`docs/x86_64-direct-boot-plan.md`](x86_64-direct-boot-plan.md)，沉淀直启主力机功能完备后的 9 项核心优化蓝图，覆盖热路径性能倍增（Wave 1）、主力机最后硬件拼图（Wave 2）与双架构收敛及 CI 门禁（Wave 3）。

---

## 总览矩阵

| 阶段 | 波次 | 优化域 | 核心机制 | 状态 |
|---|---|---|---|---|
| **Stage 1 (`#1`)** | Wave 1 | **x86_64 Ring 3 `syscall`/异常快路径** | `fki_enter()` 期间常驻 `LSTAR`/`KGSBASE`/`TSS.sp0`/`S_CET`、单次 `swapgs`、`xsaveopt64`、原位传参、`sysretq` | ✅ 已落地 |
| **Stage 2 (`#2`)** | Wave 1 | **Metal 零拷贝“统一内存”** | `memfd` + `VK_EXT_external_memory_host` + `SCM_RIGHTS` + `XnuDrm::doMap` 物理页直映，跳过 `xr_hash` 与 `OP_BUFFER_WRITE` | ✅ 已落地 |
| **Stage 3 (`#3`)** | Wave 1 | **磁盘 I/O 零分配与直通落盘** | 4 槽预分配 256 KiB 缓冲池、无锁 GPA scatter-gather（`FKI_BUS_OP_DISK_SG`）、`ITER_BVEC` + `IOCB_DIRECT` / 零拷贝 VFS 读写 | ✅ 已落地 |
| **Stage 4 (`#4`)** | Wave 1 | **网络批处理与 Wi-Fi TAP 聚包** | `FKI_BUS_OP_NET_TX_BATCH` / `NET_RX_BATCH` + `kInputOptionQueuePacket`/`flushInputQueue()` + `xnud_wifi` 零平方 `memmove` 与 16 帧聚包 | ✅ 已落地 |
| **Stage 5 (`#5`)** | Wave 2 | **双向睡眠与合盖挂起（S3 / `s2idle`）** | `XnuPower` 接入 `IOPMrootDomain` → 磁盘同步 → `FKI-Bus` `SUSPEND_REQ` → vCPU 安全屏障 → `/sys/power/state` → TSC/`rtclock` 重校准 | 📋 规划中 |
| **Stage 6 (`#6`)** | Wave 2 | **免 kext 摄像头直通** | Linux `uvcvideo` (`/dev/video*`) → `xnud` `fki_shm` 帧环 → macOS 用户态 CoreMediaIO Camera Extension（Static TrustCache） | 📋 规划中 |
| **Stage 7 (`#7`)** | Wave 2 | **只读 SquashFS / EROFS + UKI 精简底座** | 自研 UEFI UKI 链式存根 + SquashFS/EROFS + OverlayFS 不可变根文件系统 + A/B 原子切换与试跑自动回退（实测 `full` 单槽 185 MiB / `minimal` 27 MiB） | ✅ 已落地 |
| **Stage 8 (`#8`)** | Wave 3 | **arm64 双架构基建收敛** | 将 `FKI-Bus`/`XnuBus`、`xnud`、动态 `alloc_contig_pages()` 免 `nokaslr` 与 Split APFS + 严格 `AMFI=on` 反哺 arm64 | 📋 规划中 |
| **Stage 9 (`#9`)** | Wave 3 | **CI 符号边界与 ASan 护栏** | `.github/workflows/modules.yml` `nm -u xnu.ko` 非 `fki_*` 门禁 + `.github/workflows/tools.yml` `xnud` ASan/UBSan & 纯 ALSA 编译矩阵 | ✅ 已落地 |

---

## Wave 1：热路径性能深水区

### Stage 1：x86_64 Ring 3 `syscall` / 异常快路径（`#1`）

- **现状瓶颈**：原路径在每次 Ring 3 `syscall` 或页面异常时都要经过 `XNU Ring 0 -> Linux -> Ring 3 -> Linux -> XNU Ring 0` 双重中转，单次往返累计 4 次 `mov %cr3`、4 次 `lidt`、6 次 `wrmsr`（`MSR_IA32_S_CET` / `MSR_LSTAR` / `MSR_KERNEL_GS_BASE`）、2 次 `rdmsr`、无条件全量 `xsave64`/`xrstor64`、2 次 `linux64_x86_user_req` 结构体拷贝及慢速 `iretq`。
- **优化设计**：
  1. **状态常驻缓存（`user_env_armed`）**：进入 `fki_enter()` 时一次性清除 `MSR_IA32_S_CET.ENDBR_EN`（离开 `fki_enter()` 或调用 `fki_linux_runs()` 时再恢复）；在 `fki_x86_user_ctx` 中缓存 `TSS.sp0`、`MSR_LSTAR` 与 `MSR_KERNEL_GS_BASE`，只要未遭遇 `vector >= 32` 外部硬件中断或调用 `fki_linux_runs()`，连续系统调用/缺页直接跳过全部 `wrmsr`/`rdmsr`，且 `fki_x86_user_syscall_entry` 只需单次 `swapgs` 即可读取用户 `GSBASE` 并保持 `KERNEL_GS_BASE == ctx`。
  2. **`xsaveopt64` 硬件脏位追踪**：初始化探测 `X86_FEATURE_XSAVEOPT`，在 `fki_x86_user_syscall_entry` 与 `fki_x86_user_trap_common` 中优先使用 `xsaveopt64` 仅回写被修改的扩展状态组件。
  3. **原位寄存器直传**：在 `xnu-ko/xnu_main_x86_64.c` 通过编译期 `_Static_assert` 锁定 `linux64_x86_user_req` 与 `fki_x86_user_regs`/`fki_x86_user_stop` 字段偏移完全一致，直接原位传指针给 `fki_x86_run_user()`，省去每次 368 字节栈拷贝。
  4. **`sysretq` 快路径**：当 `rip == rcx`、满足规范用户地址守卫（`rip < 0x00007ffffffff000`）、`rflags == r11` 且未置位 `TF`/`RF` 时直接走 `sysretq` 返回用户态。

### Stage 2：Metal 零拷贝“统一内存”（`#2`）

- **现状瓶颈**：`xm2v-remote` 在同机通信时仍把 `MTLBuffer`（`Shared`/`Managed`）当作远端节点，每次 `command_buffer_commit` 都对全部引用缓冲逐 4 KiB 页计算 `xr_hash`，并通过 `/dev/xnu-hostcall` 拷贝脏页，无法支持 `newBufferWithBytesNoCopy`。
- **优化设计**：复用现有的 `fki_hostcall.c`（`XNU_HOSTCALL_PIN`/`XLATE`/`UNPIN`）与 `XnuDrm::doMap`（`XNUDRM_MAP`/`UNMAP`），新增零 `fki_*` 符号改动的用户态通道（`XNUD_SHM_SOCK` `SOCK_SEQPACKET` + `SCM_RIGHTS`）：
  1. `xm2v-server` 为 `>= 16 KiB` 且非 `Private` 的缓冲创建 `memfd_create` 并通过 `xm2v_buffer_new_no_copy_dealloc` 交给 `metal2vulkan`（`VK_EXT_external_memory_host`）；
  2. 将 `memfd` 经 `SCM_RIGHTS` 注册到 `xnud_gpu`，由 `xnud_gpu` `mmap` 后 `PIN` + `XLATE` 出物理页范围；
  3. macOS 侧 `client.c` 调用 `XnuDrm` `selector 1` 将完全相同的宿主物理页映射进目标进程地址空间并跳过 `xr_sync_buffer()` 与 `changed_pages()`，真正实现 GPU/CPU 零拷贝共享内存（与远端渲染、低尺寸小缓冲自动共存与回退）。

### Stage 3：磁盘 I/O 零分配与直通落盘（`#3`）

- **现状瓶颈**：`fki_file_rw_body()` 与 `extdisk_rw_thunk()` 每次磁盘读写均现场 `kvmalloc(256 KiB)` + `kvfree()` 触发 `vmap_area_lock` 与全局 TLB IPI；`XnuDisk` 通过单一 `fLock` 和 1 MiB `fBounce` 串行化并发请求并造成 Linux/macOS 双份 Page Cache。
- **已落地实现**：
  1. 在 `fki_common.c` 内置 4 槽位预分配 256 KiB 无锁 bounce 池（`fki_init()` 预分配、`atomic_cmpxchg` 认领），配合 `fki_x86_64.c`/`fki_arm64.c` 的 `fki_contig_note()` 记录连续物理区范围与 page-backed 属性；
  2. 新增 `FKI_BUS_OP_DISK_SG = 18`（`LINUX64_BUS_OP_DISK_SG = 18`，16 字节 `fki_disk_sg_seg`），`XnuDisk` / `XnuExtDisk` 直接枚举 `IOMemoryDescriptor::getPhysicalSegment(..., kIOMemoryMapperNone)` 并合并相邻 GPA 段提交（彻底移出 `XnuDisk::fLock` 串行锁与 `fBounce` 拷贝，仅在 `-ENOSYS` 或未映射描述符时回退）；
  3. `xnu_main_x86_64.c` 在 `xnu_bus_disk_sg()` 将 GPA 校验转换为主机连续内核区 KVA `img.region.va + gpa`；`fki_common.c` 在 page-backed（CMA/`alloc_contig_pages`）+ 4 KiB 对齐 + `FMODE_CAN_ODIRECT` 时按单页 `bio_vec` 分片提交 `vfs_iocb_iter_read`/`_write` + `IOCB_DIRECT`（Linux ≥ 6.8），在 `memmap=` carve-out 或非对齐描述符场景自动直呼零 bounce `kernel_read`/`kernel_write`。

### Stage 4：网络批处理与 Wi-Fi TAP 聚包（`#4`）

- **现状瓶颈**：`XnuEthernet` 每收发 1 个 1500B 以太网帧均触发一次完整世界切换与 `fki_fpsimd_forget()`；`xnud_wifi` 帧解析器每解析 1 帧就做一次 `memmove`，且 TAP 收包逐帧 `write(chan_fd)` 唤醒客体。
- **已落地实现**：
  1. 新增 `FKI_BUS_OP_NET_TX_BATCH = 19` 与 `FKI_BUS_OP_NET_RX_BATCH = 20`（`FKI_NET_BATCH_MAX = 64`，`fki_net_frame_desc` 描述 8 字节对齐 arena 偏移与长度）；`fki_net_rx_batch()` 空队列无锁零切换直返 `0`，TX 批次一次性 alloc 全部 `skb` 后单次开关中断投递 `netif_rx()`，RX arena 满载时通过 `skb_queue_head()` 保序退回剩余包；
  2. `XnuEthernet` 分配 96 KiB 收发 arena（`64 × 1536` 字节），`outputPacket()` 沿 `mbuf_nextpkt` 链批送（在 `fEventDriven` 模式下省略 TX 后冗余 `fRxLock` 唤醒），`pollReceive()` 使用 `kInputOptionQueuePacket` + 单次 `flushInputQueue()` 批量上送 BSD 协议栈；
  3. `xnud_wifi.c` 将 `xnud_wifi_frame_feed()` 改为单趟游标扫描（循环末尾至多 1 次 `memmove`）、扩大解析/读块缓存为 `32 KiB`/`16 KiB`、收发包计数原子化，并将 `xnu-wifi0` TAP RX 最多 16 帧聚合成单次 `write_all_chan()` 投递。

---

## Wave 2 & Wave 3：主力机体验完善与双架构收敛

### Stage 5：双向睡眠与合盖挂起（S3 / `s2idle`，`#5`）
- **方案**：`XnuPower` 注册 `IOPMrootDomain` 电源状态回调 → 等待 `XnuDisk`/`XnuExtDisk` `doSynchronize()` 落盘 → 经 `FKI-Bus` 发送 `SUSPEND_REQ` → `fki.ko` 在 `fki_idle_until()` 安全屏障冻结全部 vCPU 并保存 FPU/控制寄存器 → `xnud` 挂起 DRM/Audio 句柄并写入 `/sys/power/state` → 硬件唤醒后重新同步 TSC/`rtclock` 基准与 wallclock、重建外设并投递 `WAKE` 事件恢复 macOS 桌面。
- **验证**：合盖后进入真实 S3/`s2idle` 低功耗睡眠，开盖 3 秒内恢复原会话且时钟、Wi-Fi、蓝牙、音频、GPU 正常不掉线。

### Stage 6：免 kext 摄像头直通（`#6`）
- **方案**：`xnud` 监听 `SUBSYSTEM=video4linux` 读取 `/dev/video*` MJPEG/YUYV 帧写入 `fki_shm` 环形槽位；macOS 侧构建纯用户态 **CoreMediaIO Camera Extension**（签名合入 v2 Static TrustCache）消费帧环，无需编写或逆向任何苹果内核 kext 即可直接接入 FaceTime、Safari WebRTC、Zoom 与 Photo Booth。

### Stage 7：只读 SquashFS / EROFS + UKI 精简底座（`#7`）
- **已落地实现**：
  1. **自研无 `gnu-efi` 依赖 UEFI UKI 链式存根与打包器（[`tools/uki/xnu-uki-stub.c`](../tools/uki/xnu-uki-stub.c)、[`scripts/x86-mk-uki.py`](../scripts/x86-mk-uki.py)）**：纯 freestanding MS-ABI PE32+ 存根（`clang -target x86_64-unknown-windows` + `lld-link`），读取自身 `.linux`/`.initrd`/`.cmdline` 节，经 `LINUX_EFI_INITRD_MEDIA_GUID` `EFI_LOAD_FILE2_PROTOCOL` 向内核 EFI stub 传递 initrd（在 `SecureBoot != 1` 时追加 `LoadOptions`），并通过 `LoadImage`/`StartImage` 链式加载内核；`x86-mk-uki.py` 纯 Python 扩展 PE 节表并重算 `SizeOfImage` 与 PE CheckSum。
  2. **不可变 SquashFS / EROFS + OverlayFS 底座与早期 init（[`scripts/x86-mk-appliance.py`](../scripts/x86-mk-appliance.py)、[`tools/appliance/initramfs-init`](../tools/appliance/initramfs-init)、[`tools/appliance/appliance-init`](../tools/appliance/appliance-init)）**：按 `modules.dep` 拓扑排序拷贝精简内核驱动与早期加密/文件系统模块（含 `crc32c_generic`/`crc32c_intel`、`squashfs`/`erofs`/`overlay`/`loop`/`ext4`/`virtio_blk`/`nvme`/`ahci`/`vfat` 等），结合 ELF `PT_INTERP`/`DT_NEEDED` 闭包、Vulkan ICD/ALSA/Python/网络工具及 `modinfo` 最小 firmware 子集打包为 zstd SquashFS（或 lz4hc EROFS）与 initramfs；内建静态拦截禁止任何苹果二进制及 `/home/` 宿主机路径进入底座。实测 Debian 13 + Linux 6.12.101 下 `--profile full --firmware host` 为 **169 MiB `rootfs.img` + 15 MiB UKI（单槽总计 185 MiB）**，`--profile minimal` 为 **12 MiB `rootfs.img` + 15 MiB UKI（单槽总计 27 MiB）**。[`tools/direct/xnu-direct-boot.sh`](../tools/direct/xnu-direct-boot.sh) 在检测到只读 `/lib/firmware` 时自动通过 `/sys/module/firmware_class/parameters/path` 注入运行时固件路径，并在客体就绪后调用 `mark-good`。
  3. **A/B 原子升级控制器与 OVMF UEFI 实机验证（[`scripts/x86-ab-ctl.sh`](../scripts/x86-ab-ctl.sh)）**：支持原始 GPT 分区（`PARTLABEL=XNULINUX-{A,B}` / `SLOT_{A,B}_DEV`）与 `XNULINUX-STATE` 文件镜像双槽，提供 `init-layout`/`status`/`upgrade`/`mark-good`/`rollback`、SHA-256 写后回读校验、`BootNext` 试跑（`--tries 3`）、`initramfs-init` 试跑计数器递减与预算耗尽自动回退 `LAST_GOOD_SLOT`。已在 OVMF UEFI (`OVMF.fd`) + KVM QEMU 下完成 Slot A → Slot B `--tries 3` 试跑启动、OverlayFS 挂载、`fki.ko` 加载、`mark-good` 自动提交 `ACTIVE_SLOT=b` 与 ext4 状态持久化全链路实机验证，并配有 [`tests/tools/test_uki_appliance.py`](../tests/tools/test_uki_appliance.py) 与 [`tests/scripts/x86-appliance-ab.test.sh`](../tests/scripts/x86-appliance-ab.test.sh)。

### Stage 8：arm64 双架构基建收敛（`#8`）
- **方案**：将 x86_64 已验证的 `FKI-Bus`/`XnuBus`、`xnud`（`evdev`/Audio/DRM/extdisk）、动态 `alloc_contig_pages()` 免 `nokaslr` 与 Split APFS + 严格 `AMFI=on` + v2 Static TrustCache 迁移回 arm64（Apple Silicon VM / DGX Spark），替换 `input_in=`/`fb_dump=` 文件轮询与 `amfi_get_out_of_my_way=1`。

### Stage 9：CI 符号边界与 `xnud` 自动化门禁（`#9`）
- **已落地**：
  - `.github/workflows/modules.yml` 新增 `FKI symbol boundary` 门禁，在 arm64 与 x86_64 双矩阵上自动校验 `nm -u xnu-ko/xnu.ko` 仅导入 `fki_*` 与模块 ABI 符号，从源头锁死 GPL/APSL 隔离红线。
  - `.github/workflows/tools.yml` 新增 `xnud` 作业，运行 ASan+UBSan 全量单测（`make -C tools/xnud clean test`）及纯 ALSA 编译验证（`HAVE_PULSE=0`）。
