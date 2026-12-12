/* SPDX-License-Identifier: GPL-2.0-only */
/* Shared between fki's own files (not part of the interface in fki.h). */
#ifndef FKI_INTERNAL_H
#define FKI_INTERNAL_H

#include "fki.h"

struct file;
struct vm_area_struct;
struct poll_table_struct;
struct fki_bus_uapi_shm_info;

/* Run fn(arg) where Linux may run it (a Linux-compliant stack), keeping the caller's exception mask. */
void fki_linux_runs_ext(void (*fn)(void *), void *arg);
/* Fast host wakeup from XNU: switches to Linux stack/CR3/IBT without disarming user env or forgetting FPSIMD. */
void fki_wake_host(void (*fn)(void *), void *arg);

/* Architecture backend hooks (fki_arm64.c / fki_x86_64.c). */
int fki_arch_init(void);
void fki_arch_exit(void);
void fki_arch_linux_runs(void (*fn)(void *), void *arg);
void fki_fpsimd_forget(void);

int fki_cpu_map(int cpu);
int fki_lcpu_to_xnu_cpu(int lcpu);
void fki_kick_idle_cpu0(void);
int fki_hostcall_init(void);
void fki_hostcall_exit(void);
int fki_chan_init(void);
void fki_chan_exit(void);
/* Raise host events (fki.h: FKI_EVENT_*), from any Linux context. */
void fki_event_raise(unsigned int events);

/* Unified SHM slot driver (fki_shm.c). */
int fki_shm_init(void);
void fki_shm_exit(void);
int fki_shm_get_info(unsigned int slot, struct fki_bus_uapi_shm_info *out);
int fki_shm_mmap_slot(unsigned int slot, struct vm_area_struct *vma);
unsigned int fki_shm_poll_slot(unsigned int slot, struct file *f,
			       struct poll_table_struct *wait, fki_u64 *last_seq);
fki_u64 fki_shm_current_seq(unsigned int slot);

/* Unified FKI-Bus driver (fki_bus.c). */
int fki_bus_init(void);
void fki_bus_exit(void);
void fki_bus_note_shm(unsigned int slot, int active, fki_u64 size, fki_u64 meta0, fki_u64 meta1);

/* Internal core helpers shared between fki_common.c, fki_bus.c, and arch backends. */
void fki_contig_note(void *va, unsigned long size, int page_backed);
void fki_pmem_note(int active);
long fki_file_rw_unlocked(void *file, int write, void *buf, unsigned long len, fki_u64 off);
long fki_file_rw_sg_unlocked(void *file, int write, const struct fki_disk_sg_seg *segs,
			     unsigned int nr_segs, fki_u64 off);
long fki_net_tx_batch(const struct fki_net_frame_desc *descs, unsigned int count,
		      const void *arena, unsigned long arena_len);
long fki_net_rx_batch(struct fki_net_frame_desc *descs, unsigned int max_frames,
		      void *arena, unsigned long arena_len);

int fki_console_init(void);
void fki_console_exit(void);
#endif
