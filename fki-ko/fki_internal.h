/* SPDX-License-Identifier: GPL-2.0-only */
/* Shared between fki's own files (not part of the interface in fki.h). */
#ifndef FKI_INTERNAL_H
#define FKI_INTERNAL_H

/* Run fn(arg) where Linux may run it (a Linux-compliant stack), keeping the caller's exception mask. */
void fki_linux_runs_ext(void (*fn)(void *), void *arg);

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
int fki_fb_init(void);
void fki_fb_exit(void);
int fki_audio_init(void);
void fki_audio_exit(void);
int fki_clip_init(void);
void fki_clip_exit(void);
int fki_extdisk_init(void);
void fki_extdisk_exit(void);
int fki_input_init(void);
void fki_input_exit(void);
int fki_console_init(void);
void fki_console_exit(void);
#endif
