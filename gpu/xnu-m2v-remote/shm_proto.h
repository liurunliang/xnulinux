/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * shm_proto.h: Local Unix SOCK_SEQPACKET + SCM_RIGHTS protocol between
 * xm2v-server (Vulkan renderer) and xnud (hostcall bridge) for zero-copy
 * shared Metal buffers via memfd + VK_EXT_external_memory_host + XnuDrm::doMap.
 */
#ifndef XM2V_SHM_PROTO_H
#define XM2V_SHM_PROTO_H

#include <stdint.h>

#define XM2V_SHM_MAGIC        0x5853484dU /* "XSHM" */
#define XM2V_SHM_VERSION      1U
#define XM2V_SHM_DEFAULT_SOCK "/run/xnu-m2v-shm.sock"
#define XM2V_SHM_UNSUPPORTED  (~0ULL)

enum xm2v_shm_op {
	XM2V_SHM_OP_REGISTER   = 1, /* client passes 1 SCM_RIGHTS memfd */
	XM2V_SHM_OP_UNREGISTER = 2, /* client drops server hold on handle */
};

struct xm2v_shm_req {
	uint32_t magic;
	uint32_t version;
	uint32_t op;
	uint32_t reserved;
	uint64_t handle;
	uint64_t size;
};

struct xm2v_shm_resp {
	int32_t  status;   /* 0 = OK, negative errno on failure */
	uint32_t nranges;
	uint64_t handle;
};

#endif /* XM2V_SHM_PROTO_H */
