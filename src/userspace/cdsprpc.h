// SPDX-License-Identifier: MIT
// Open-source ABI-compatible Qualcomm FastRPC user-mode C header (libcdsprpc.dll).
// Supports QNN HTP v68 (QnnHtpV68Stub.dll / onnxruntime-qnn) and legacy spacewar-cdsp callers.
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

// Handle control request IDs (remote_handle_control / remote_handle64_control)
#define DSPRPC_CONTROL_LATENCY          1u
#define DSPRPC_GET_DSP_INFO             2u
#define DSPRPC_CONTROL_WAKELOCK         3u
#define DSPRPC_GET_DOMAIN               4u
#define DSPRPC_CONTROL_PM               5u

// Session control request IDs (remote_session_control)
// Note: Qualcomm remote.h defines both DSPRPC_GET_DSP_INFO (handle_control) and
// DSPRPC_CONTROL_UNSIGNED_MODULE (session_control) as 2, distinguished by API/datalen.
// Legacy spacewar-cdsp callers also pass 11 for DSPRPC_CONTROL_UNSIGNED_MODULE;
// remote_session_control accepts both 2 (8-byte unsigned_module struct) and 11.
#define FASTRPC_THREAD_PARAMS               1u
#define DSPRPC_CONTROL_UNSIGNED_MODULE_QCOM 2u
#define DSPRPC_CONTROL_UNSIGNED_MODULE      11u
#define DSPRPC_CAPABILITY_QUERY             DSPRPC_GET_DSP_INFO

// remote_dsp_attributes (attribute_ID for DSPRPC_GET_DSP_INFO / remote_dsp_capability)
enum remote_dsp_attributes {
    DOMAIN_SUPPORT                    = 0,
    UNSIGNED_PD_SUPPORT               = 1,
    HVX_SUPPORT_64B                   = 2,
    HVX_SUPPORT_128B                  = 3,
    VTCM_PAGE                         = 4,
    VTCM_COUNT                        = 5,
    ARCH_VER                          = 6,
    HMX_SUPPORT_DEPTH                 = 7,
    HMX_SUPPORT_SPATIAL               = 8,
    ASYNC_FASTRPC_SUPPORT             = 9,
    STATUS_NOTIFICATION_SUPPORT       = 10,
    DOMAIN_RPC_SUPPORT                = 11,
    DMA_HANDLE_REVERSE_RPC_CAPABILITY = 12,
};

// Convenience aliases
#define HVX_SUPPORT HVX_SUPPORT_128B
#define HMX_SUPPORT HMX_SUPPORT_DEPTH

// Latency QoS modes (remote_rpc_control_latency.enable)
#define RPC_DISABLE_QOS  0u
#define RPC_PM_QOS       1u
#define RPC_ADAPTIVE_QOS 2u
#define RPC_POLL_QOS     3u

// remote_set_mode flags
#define REMOTE_MODE_PARALLEL 0u
#define REMOTE_MODE_SERIAL   1u

// FastRPC memory mapping & registration flags/attributes
#define FASTRPC_MAP_STATIC     0u
#define FASTRPC_MAP_RESERVED   1u
#define FASTRPC_MAP_FD         2u
#define FASTRPC_MAP_FD_DELAYED 3u
#define FASTRPC_MAP_FD_NOMAP   16u

#define FASTRPC_ATTR_COHERENT     1u
#define FASTRPC_ATTR_NON_COHERENT 2u
#define FASTRPC_ATTR_NOVA         4u
#define FASTRPC_ATTR_KEEP_MAP     8u
#define FASTRPC_ATTR_NOMAP        16u

struct remote_dsp_capability {
    uint32_t domain;
    uint32_t attribute_ID;
    uint32_t capability;
};

struct remote_rpc_control_unsigned_module {
    int32_t domain;
    int32_t enable;
};

struct remote_rpc_control_latency {
    uint32_t enable;
    uint32_t latency;
};

struct remote_rpc_control_wakelock {
    uint32_t enable;
};

struct remote_rpc_control_pm {
    uint32_t timeout;
};

struct remote_rpc_get_domain {
    int32_t domain;
};

struct remote_rpc_thread_params {
    int32_t domain;
    int32_t prio;
    int32_t stack_size;
};

#define REMOTE_SCALARS_MAKEX(attr, method, in, out, oin, oout)                                                                       \
    ((((uint32_t)(attr) & 0x7u) << 29) | (((uint32_t)(method) & 0x1Fu) << 24) | (((uint32_t)(in) & 0xFFu) << 16) |                   \
     (((uint32_t)(out) & 0xFFu) << 8) | (((uint32_t)(oin) & 0x0Fu) << 4) | ((uint32_t)(oout) & 0x0Fu))

#define REMOTE_SCALARS_MAKE(method, in, out) REMOTE_SCALARS_MAKEX(0, method, in, out, 0, 0)

#define RPCMEM_HEAP_ID_SYSTEM 25
#define RPCMEM_FLAG_UNCACHED  0u
#define RPCMEM_FLAG_CACHED    1u
#define RPCMEM_DEFAULT_FLAGS  1u

int remote_handle_open(const char* name, remote_handle* ph);
int remote_handle_invoke(remote_handle h, uint32_t dwScalars, remote_arg* pra);
int remote_handle_close(remote_handle h);

int remote_handle64_open(const char* name, remote_handle64* ph);
int remote_handle64_invoke(remote_handle64 h, uint32_t dwScalars, remote_arg* pra);
int remote_handle64_close(remote_handle64 h);

int remote_handle_control(uint32_t req, void* data, uint32_t datalen);
int remote_handle64_control(remote_handle64 h, uint32_t req, void* data, uint32_t datalen);
int remote_session_control(uint32_t req, void* data, uint32_t datalen);
int remote_set_mode(uint32_t mode);

int remote_mmap(int fd, uint32_t flags, uint32_t vaddrin, int size, uint32_t* vaddrout);
int remote_munmap(uint32_t vaddrout, int size);
int remote_mmap64(int fd, uint32_t flags, uint64_t vaddrin, int64_t size, uint64_t* vaddrout);
int remote_munmap64(uint64_t vaddrout, int64_t size);
int fastrpc_mmap(int domain, int fd, void* addr, int offset, size_t length, uint32_t flags);
int fastrpc_munmap(int domain, int fd, void* addr, size_t length);

void remote_register_buf(void* buf, int size, int fd);
void remote_register_buf_attr(void* buf, int size, int fd, int attr);
int remote_register_dma_handle(int fd, uint32_t len);
int remote_register_dma_handle_attr(int fd, uint32_t len, uint32_t attr);
void* remote_register_fd(int fd, int size);

void rpcmem_init(void);
void rpcmem_deinit(void);
void* rpcmem_alloc(int heapid, uint32_t flags, int size);
void* rpcmem_alloc2(int heapid, uint32_t flags, size_t size);
void rpcmem_free(void* po);
int rpcmem_to_fd(void* po);

#ifdef __cplusplus
}
#endif
