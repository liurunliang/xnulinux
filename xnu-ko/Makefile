# SPDX-License-Identifier: APSL-2.0
# xnu.ko: the APSL side. Out-of-tree, non-GPL module that only uses fki.h.
obj-m += xnu.o
xnu-y := macho.o adt.o
xnu-$(CONFIG_ARM64) += xnu_main.o world.o
xnu-$(CONFIG_X86_64) += xnu_main_x86_64.o world_x86_64.o
OBJECT_FILES_NON_STANDARD_world_x86_64.o := y
ccflags-y += -Wno-declaration-after-statement
# the compiler's atomics (the host's events, or'ed into XNU's memory) as instructions here: the calls GCC makes of them
# by default (__aarch64_ldset4_rel and its like) are libgcc's, which a module is not linked with
ccflags-y += $(call cc-option,-mno-outline-atomics)
