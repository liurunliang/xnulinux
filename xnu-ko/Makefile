# SPDX-License-Identifier: APSL-2.0
# xnu.ko: the APSL side. Out-of-tree, non-GPL module that only uses fki.h.
obj-m += xnu.o
xnu-y := macho.o
xnu-$(CONFIG_ARM64) += xnu_main.o adt.o world.o
xnu-$(CONFIG_X86_64) += xnu_main_x86_64.o world_x86_64.o
OBJECT_FILES_NON_STANDARD_world_x86_64.o := y
ccflags-y += -Wno-declaration-after-statement
