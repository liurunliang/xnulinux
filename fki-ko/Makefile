# SPDX-License-Identifier: GPL-2.0-only
obj-m += fki.o
fki-y := fki_common.o fki_hostcall.o fki_fb.o fki_audio.o fki_power.o fki_clip.o fki_extdisk.o fki_backlight.o fki_input.o fki_console.o
ifeq ($(CONFIG_L4H),y)
fki-y += fki_l4h.o
else
fki-$(CONFIG_ARM64) += fki_arm64.o
fki-$(CONFIG_X86_64) += fki_x86_64.o fki_x86_64_asm.o
endif
