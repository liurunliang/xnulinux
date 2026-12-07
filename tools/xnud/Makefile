# SPDX-License-Identifier: GPL-2.0-only
# Build xnud (unified x86_64 host device proxy daemon) and its unit tests.

CC      ?= cc
OUT     ?= xnud
CFLAGS  ?= -O2 -Wall -Wextra -Werror
CPPFLAGS += -I. -I../hosted -I../../gpu/xnu-drm -I../../gpu/xnu-m2v-remote

DRM_CFLAGS   := $(shell pkg-config --cflags libdrm 2>/dev/null || echo -I/usr/include/libdrm)
DRM_LIBS     := $(shell pkg-config --libs libdrm 2>/dev/null || echo -ldrm)
ALSA_CFLAGS  := $(shell pkg-config --cflags alsa 2>/dev/null)
ALSA_LIBS    := $(shell pkg-config --libs alsa 2>/dev/null || echo -lasound)
HAVE_PULSE   := $(shell pkg-config --exists libpulse-simple 2>/dev/null && echo 1 || echo 0)

ifeq ($(HAVE_PULSE),1)
PULSE_CFLAGS := -DHAVE_PULSE $(shell pkg-config --cflags libpulse-simple)
PULSE_LIBS   := $(shell pkg-config --libs libpulse-simple)
else
PULSE_CFLAGS :=
PULSE_LIBS   :=
endif

ALL_CFLAGS  := $(CFLAGS) $(CPPFLAGS) $(DRM_CFLAGS) $(ALSA_CFLAGS) $(PULSE_CFLAGS) -pthread
ALL_LDFLAGS := $(DRM_LIBS) $(ALSA_LIBS) $(PULSE_LIBS) -pthread

SRCS := xnud_main.c xnud_udev.c xnud_drm.c xnud_input.c xnud_audio.c xnud_storage.c xnud_gpu.c xnud_power.c xnud_hostctl.c xnud_bt.c xnud_wifi.c
TEST_SRCS := test_xnud.c xnud_udev.c xnud_drm.c xnud_input.c xnud_audio.c xnud_storage.c xnud_gpu.c xnud_power.c xnud_hostctl.c xnud_bt.c xnud_wifi.c

.PHONY: all test clean

all: $(OUT)

$(OUT): $(SRCS) xnud.h ../../fki-ko/fki_bus_uapi.h ../hosted/xnu_audio_shm.h ../hosted/xnu_cursor_shm.h ../hosted/xnu_hostctl_proto.h ../../gpu/xnu-drm/xnudrm_proto.h ../../gpu/xnu-m2v-remote/dmabuf_proto.h ../../gpu/xnu-m2v-remote/shm_proto.h
	@mkdir -p "$(dir $(OUT))"
	$(CC) $(ALL_CFLAGS) $(SRCS) -o $@ $(ALL_LDFLAGS)

test_xnud: $(TEST_SRCS) xnud.h ../../fki-ko/fki_bus_uapi.h ../hosted/xnu_audio_shm.h ../hosted/xnu_cursor_shm.h ../hosted/xnu_hostctl_proto.h ../../gpu/xnu-drm/xnudrm_proto.h ../../gpu/xnu-m2v-remote/dmabuf_proto.h ../../gpu/xnu-m2v-remote/shm_proto.h
	$(CC) $(CFLAGS) -fsanitize=address,undefined -fno-omit-frame-pointer $(CPPFLAGS) $(DRM_CFLAGS) $(ALSA_CFLAGS) $(PULSE_CFLAGS) -pthread $(TEST_SRCS) -o $@ $(DRM_LIBS) $(ALSA_LIBS) $(PULSE_LIBS) -pthread

test: test_xnud
	./test_xnud

clean:
	rm -f $(OUT) test_xnud
