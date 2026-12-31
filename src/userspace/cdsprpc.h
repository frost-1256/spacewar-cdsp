// SPDX-License-Identifier: MIT
// Open-source ABI-compatible Qualcomm FastRPC user-mode C header (libcdsprpc.dll).
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef uint32_t remote_handle;
typedef uint64_t remote_handle64;

typedef struct {
    void* pv;
    size_t nLen;
} remote_buf;

typedef struct {
    int32_t fd;
    uint32_t offset;
} remote_dma_handle;

typedef union {
    remote_buf buf;
    remote_handle h;
    remote_handle64 h64;
    remote_dma_handle dma;
} remote_arg;

// Domain IDs
#define ADSP_DOMAIN_ID 0
#define MDSP_DOMAIN_ID 1
#define SDSP_DOMAIN_ID 2
#define CDSP_DOMAIN_ID 3

// remote_session_control requests
#define DSPRPC_CONTROL_LATENCY          1u
#define DSPRPC_GET_DSP_INFO             2u
#define DSPRPC_CONTROL_WAKELOCK         3u
#define DSPRPC_GET_DOMAIN               4u
#define DSPRPC_CONTROL_UNSIGNED_MODULE  11u

struct remote_rpc_control_unsigned_module {
    int32_t domain;
    int32_t enable;
};

#define REMOTE_SCALARS_MAKEX(attr, method, in, out, oin, oout)                                                                       \
    ((((uint32_t)(attr) & 0x7u) << 29) | (((uint32_t)(method) & 0x1Fu) << 24) | (((uint32_t)(in) & 0xFFu) << 16) |                   \
     (((uint32_t)(out) & 0xFFu) << 8) | (((uint32_t)(oin) & 0x0Fu) << 4) | ((uint32_t)(oout) & 0x0Fu))

#define REMOTE_SCALARS_MAKE(method, in, out) REMOTE_SCALARS_MAKEX(0, method, in, out, 0, 0)

#define RPCMEM_HEAP_ID_SYSTEM 25
#define RPCMEM_DEFAULT_FLAGS  1u

int remote_handle64_open(const char* name, remote_handle64* ph);
int remote_handle64_invoke(remote_handle64 h, uint32_t dwScalars, remote_arg* pra);
int remote_handle64_close(remote_handle64 h);

int remote_handle_open(const char* name, remote_handle* ph);
int remote_handle_invoke(remote_handle h, uint32_t dwScalars, remote_arg* pra);
int remote_handle_close(remote_handle h);

int remote_session_control(uint32_t req, void* data, uint32_t datalen);

void rpcmem_init(void);
void rpcmem_deinit(void);
void* rpcmem_alloc(int heapid, uint32_t flags, int size);
void rpcmem_free(void* po);
int rpcmem_to_fd(void* po);

#ifdef __cplusplus
}
#endif
