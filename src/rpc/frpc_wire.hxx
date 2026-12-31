// SPDX-License-Identifier: MIT
// Generalized FastRPC wire format for SM7325 Hexagon CDSP (CDSP_DOMAIN_ID = 3):
//   - GLINK 40-byte smq_msg + 12/16/24-byte smq_invoke_rsp / smq_invoke_rspv2
//   - Up to 64 arguments (inBufs + outBufs + inHandles + outHandles)
//   - Inline bounce-buffer packing AND external multi-page PhysPage scatter-gather packing
//   - All process-group RMIDs 0..11 (INIT_ATTACH, INIT_RELEASE, INIT_MMAP, INIT_MUNMAP,
//     INIT_CREATE, INIT_CREATE_ATTR, INIT_CREATE_STATIC, INIT_MEM_MAP, INIT_MEM_UNMAP)
//   - FASTRPC_MODE_UNSIGNED_MODULE (0x08) payload builder
//   - Reverse-tunnel (cdsp_default_listener / next2) pack & unpack
//
// Pure integer C++17, header-only, zero allocation, zero floating point, zero WDK dependencies.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace epi::frpc {

constexpr char kGlinkEdgeCdsp[] = "cdsp";
constexpr char kGlinkChannel[] = "fastrpcglink-apps-dsp";

// FastRPC protection domains (encoded in ctx bits [1:0])
constexpr uint32_t kDomainAdsp = 0u;
constexpr uint32_t kDomainMdsp = 1u;
constexpr uint32_t kDomainSdsp = 2u;
constexpr uint32_t kDomainCdsp = 3u;  // CDSP_DOMAIN_ID

// Static handles on the DSP
constexpr uint32_t kHandleRemotectl = 0u;
constexpr uint32_t kHandleProcessGroup = 1u;  // FASTRPC_INIT_HANDLE
constexpr uint32_t kHandleListener = 3u;

// Process-group RMIDs (handle = kHandleProcessGroup)
constexpr uint32_t kRmidInitAttach = 0u;
constexpr uint32_t kRmidInitRelease = 1u;
constexpr uint32_t kRmidInitMmap = 4u;
constexpr uint32_t kRmidInitMunmap = 5u;
constexpr uint32_t kRmidInitCreate = 6u;
constexpr uint32_t kRmidInitCreateAttr = 7u;
constexpr uint32_t kRmidInitCreateStatic = 8u;
constexpr uint32_t kRmidInitMemMap = 10u;
constexpr uint32_t kRmidInitMemUnmap = 11u;

// Listener & remotectl methods
constexpr uint32_t kRemotectlOpen = 0u;
constexpr uint32_t kRemotectlClose = 1u;
constexpr uint32_t kListenerInit2 = 3u;
constexpr uint32_t kListenerNext2 = 4u;
// Note: Qualcomm Hexagon DSPs (ADSP, SDSP, and CDSP alike — verified on CDSP.HT.2.5 / fastrpc_shell_3)
// all register the reverse-tunnel listener module under the shared name "adsp_default_listener".
constexpr char kDefaultListenerCdsp[] = "adsp_default_listener";
constexpr uint32_t kDefaultListenerRegister = 0u;

// User-PD creation flags / attributes
constexpr uint32_t kModeUnsignedModule = 0x08u;  // FASTRPC_MODE_UNSIGNED_MODULE

// AEEStdErr codes returned to/from DSP
constexpr uint32_t kAeeSuccess = 0x00u;
constexpr uint32_t kAeeNoMemory = 0x02u;
constexpr uint32_t kAeeBadParm = 0x0Eu;
constexpr uint32_t kAeeUnsupported = 0x14u;

constexpr uint32_t kPage = 0x1000u;
constexpr uint32_t kArgAlign = 128u;
constexpr uint32_t kMaxCallArgs = 64u;     // inBufs + outBufs + inHandles + outHandles
constexpr uint32_t kMaxCallPages = 512u;   // total PhysPage entries across all args of one call
constexpr uint32_t kMaxTunnelBufs = 16u;   // reverse-tunnel packed buffers

// GLINK 40-byte FastRPC invocation message (smq_msg)
struct Message {
    uint32_t pid;
    uint32_t tid;
    uint64_t context;
    uint32_t handle;
    uint32_t scalars;
    uint64_t address;
    uint64_t size;
};
static_assert(sizeof(Message) == 40, "smq_msg size");

struct RemoteArg {
    uint64_t pv;
    uint64_t length;
};
struct InvokeBuf {
    uint32_t count;
    uint32_t pageIndex;
};
struct PhysPage {
    uint64_t address;
    uint64_t size;
};
static_assert(sizeof(RemoteArg) == 16 && sizeof(InvokeBuf) == 8 && sizeof(PhysPage) == 16, "FastRPC ABI sizes");

// Trailer after PhysPage array: 16 FDs (u64), 64 CRCs (u32), 12 perf counters (u64), 1 hint (u32).
constexpr uint32_t kTrailer = 16u * 8u + 64u * 4u + 12u * 8u + 4u;

constexpr uint32_t Scalars(uint32_t method, uint32_t in, uint32_t out, uint32_t inHandles = 0, uint32_t outHandles = 0, uint32_t attr = 0) {
    return ((attr & 0x07u) << 29) | ((method & 0x1Fu) << 24) | ((in & 0xFFu) << 16) | ((out & 0xFFu) << 8) | ((inHandles & 0x0Fu) << 4) |
           (outHandles & 0x0Fu);
}
constexpr uint32_t ScalarsAttr(uint32_t sc) { return (sc >> 29) & 0x07u; }
constexpr uint32_t ScalarsMethod(uint32_t sc) { return (sc >> 24) & 0x1Fu; }
constexpr uint32_t ScalarsIn(uint32_t sc) { return (sc >> 16) & 0xFFu; }
constexpr uint32_t ScalarsOut(uint32_t sc) { return (sc >> 8) & 0xFFu; }
constexpr uint32_t ScalarsInHandles(uint32_t sc) { return (sc >> 4) & 0x0Fu; }
constexpr uint32_t ScalarsOutHandles(uint32_t sc) { return sc & 0x0Fu; }
constexpr uint32_t ScalarsHandles(uint32_t sc) { return ScalarsInHandles(sc) + ScalarsOutHandles(sc); }
constexpr uint32_t ScalarsTotal(uint32_t sc) { return ScalarsIn(sc) + ScalarsOut(sc) + ScalarsHandles(sc); }

constexpr uint32_t AlignUp(uint32_t v, uint32_t a) { return (v + a - 1u) & ~(a - 1u); }
constexpr uint64_t AlignUp64(uint64_t v, uint64_t a) { return (v + a - 1ull) & ~(a - 1ull); }

// Context ID encoding: bits [63:16] = seq (non-zero), bits [13:6] = slot (0..63), bits [1:0] = domainId (0..3)
constexpr uint64_t MakeContext(uint64_t seq, uint32_t slot, uint32_t domainId = kDomainCdsp) {
    return (seq << 16) | (static_cast<uint64_t>(slot & 0x3Fu) << 6) | (domainId & 0x3u);
}
constexpr uint32_t ContextDomain(uint64_t ctx) { return static_cast<uint32_t>(ctx & 0x3u); }
constexpr uint32_t ContextSlot(uint64_t ctx) { return static_cast<uint32_t>((ctx >> 6) & 0x3Fu); }
constexpr uint64_t ContextSeq(uint64_t ctx) { return ctx >> 16; }

struct InArg {
    const void* data;
    uint32_t size;
};
struct OutArg {
    void* data;
    uint32_t size;
};

// Generalized call argument supporting inline bounce copies, external multi-page DMA buffers, or DMA handles.
struct CallArg {
    const void* inData = nullptr;      // inline input payload (copied into metadata block when !external && !isHandle)
    void* outData = nullptr;           // inline output destination (copied back on reply when !external && !isHandle)
    uint32_t size = 0;                 // logical byte length
    bool isOutput = false;             // true for outBufs
    bool isHandle = false;             // true for inHandles / outHandles
    bool external = false;             // true: backed by external PhysPage[] (no inline copy)
    const PhysPage* pages = nullptr;   // external page descriptors (when external == true)
    uint32_t pageCount = 0;            // number of external PhysPage entries
    uint32_t pageOffset = 0;           // byte offset within pages[0] (0..4095)
    int32_t handleFd = -1;             // DMA handle FD (when isHandle == true)
};

struct CallLayout {
    uint32_t totalArgs = 0;
    uint32_t totalPages = 0;
    uint32_t metaBytes = 0;
    uint32_t used = 0;  // total bytes used in the metadata/bounce block
    uint32_t offset[kMaxCallArgs] = {};
    uint32_t pageStart[kMaxCallArgs] = {};
    uint32_t pageCount[kMaxCallArgs] = {};
};

constexpr uint32_t MetaSize(uint32_t args, uint32_t pages) {
    return args * (sizeof(RemoteArg) + sizeof(InvokeBuf)) + pages * sizeof(PhysPage) + kTrailer;
}
constexpr uint32_t MetaSize(uint32_t args) { return MetaSize(args, args); }

// Computes metadata + inline payload layout for generalized CallArg[].
inline bool LayoutCallEx(const CallArg* args, uint32_t totalArgs, uint32_t capacity, CallLayout& layout) {
    layout = CallLayout{};
    if (totalArgs > kMaxCallArgs) return false;
    layout.totalArgs = totalArgs;

    uint32_t totalPages = 0;
    for (uint32_t i = 0; i < totalArgs; ++i) {
        uint32_t cnt = 0;
        if (args[i].isHandle) {
            cnt = args[i].external ? args[i].pageCount : 0u;
        } else if (args[i].external) {
            if (args[i].size && (!args[i].pages || !args[i].pageCount)) return false;
            if (args[i].pageOffset >= kPage) return false;
            cnt = args[i].size ? args[i].pageCount : 0u;
        } else {
            cnt = args[i].size ? 1u : 0u;
        }
        if (cnt > kMaxCallPages - totalPages) return false;
        layout.pageStart[i] = totalPages;
        layout.pageCount[i] = cnt;
        totalPages += cnt;
    }
    layout.totalPages = totalPages;
    layout.metaBytes = MetaSize(totalArgs, totalPages);

    uint64_t at = layout.metaBytes;
    if (at > capacity) return false;

    for (uint32_t i = 0; i < totalArgs; ++i) {
        if (args[i].external || args[i].isHandle || !args[i].size) continue;
        at = (at + kArgAlign - 1u) & ~static_cast<uint64_t>(kArgAlign - 1u);
        if (at > capacity || args[i].size > capacity - at) return false;
        layout.offset[i] = static_cast<uint32_t>(at);
        at += args[i].size;
    }
    layout.used = static_cast<uint32_t>(at);
    return true;
}

// Fills the shared metadata/bounce block for generalized CallArg[].
inline void FillCallEx(uint8_t* block, uint64_t deviceBase, const CallArg* args, uint32_t totalArgs, const CallLayout& layout) {
    memset(block, 0, layout.used);
    const uint32_t invokeBufBase = totalArgs * static_cast<uint32_t>(sizeof(RemoteArg));
    const uint32_t physPageBase = invokeBufBase + totalArgs * static_cast<uint32_t>(sizeof(InvokeBuf));

    for (uint32_t i = 0; i < totalArgs; ++i) {
        const CallArg& a = args[i];
        RemoteArg ra = {0, a.size};
        InvokeBuf ib = {layout.pageCount[i], layout.pageStart[i]};

        if (a.isHandle) {
            ra.pv = static_cast<uint64_t>(static_cast<uint32_t>(a.handleFd));
            if (a.external && layout.pageCount[i]) {
                memcpy(block + physPageBase + layout.pageStart[i] * sizeof(PhysPage), a.pages, layout.pageCount[i] * sizeof(PhysPage));
            }
        } else if (a.external) {
            if (a.size && layout.pageCount[i]) {
                ra.pv = static_cast<uint32_t>(a.pages[0].address) + a.pageOffset;
                memcpy(block + physPageBase + layout.pageStart[i] * sizeof(PhysPage), a.pages, layout.pageCount[i] * sizeof(PhysPage));
            }
        } else if (a.size) {
            const uint32_t off = layout.offset[i];
            const uint32_t firstPage = off & ~(kPage - 1u);
            ra.pv = static_cast<uint32_t>(deviceBase) + off;
            const PhysPage page = {deviceBase + firstPage, AlignUp(off + a.size, kPage) - firstPage};
            memcpy(block + physPageBase + layout.pageStart[i] * sizeof(PhysPage), &page, sizeof(page));
            if (!a.isOutput && a.inData) memcpy(block + off, a.inData, a.size);
        }

        memcpy(block + i * sizeof(RemoteArg), &ra, sizeof(ra));
        memcpy(block + invokeBufBase + i * sizeof(InvokeBuf), &ib, sizeof(ib));
    }
}

// Convenience wrapper matching EpiSensorRpc for simple inline calls (now supporting up to 64 args).
inline bool LayoutCall(const InArg* in, uint32_t inCount, const OutArg* out, uint32_t outCount, uint32_t capacity, CallLayout& layout) {
    if (inCount > kMaxCallArgs || outCount > kMaxCallArgs || inCount + outCount > kMaxCallArgs) return false;
    CallArg args[kMaxCallArgs];
    for (uint32_t i = 0; i < inCount; ++i) {
        args[i].inData = in[i].data;
        args[i].size = in[i].size;
    }
    for (uint32_t i = 0; i < outCount; ++i) {
        args[inCount + i].outData = out[i].data;
        args[inCount + i].size = out[i].size;
        args[inCount + i].isOutput = true;
    }
    return LayoutCallEx(args, inCount + outCount, capacity, layout);
}

inline void FillCall(uint8_t* block, uint64_t deviceBase, const InArg* in, uint32_t inCount, const OutArg* out, uint32_t outCount,
                     const CallLayout& layout) {
    CallArg args[kMaxCallArgs];
    for (uint32_t i = 0; i < inCount; ++i) {
        args[i].inData = in[i].data;
        args[i].size = in[i].size;
    }
    for (uint32_t i = 0; i < outCount; ++i) {
        args[inCount + i].outData = out[i].data;
        args[inCount + i].size = out[i].size;
        args[inCount + i].isOutput = true;
    }
    FillCallEx(block, deviceBase, args, inCount + outCount, layout);
}

// ---- Process-group RMID payload builders ------------------------------------------------------------------------

struct InitCreateInBuf {
    int32_t clientId;
    uint32_t nameLen;   // includes NUL terminator
    uint32_t fileLen;   // shell ELF length in bytes
    uint32_t pagesLen;  // number of PhysPage descriptors for imem (1)
    uint32_t attrs;     // 0 (signed PD) or kModeUnsignedModule (0x08, unsigned PD)
    uint32_t sigLen;    // 0 for unsigned / default signed
};
static_assert(sizeof(InitCreateInBuf) == 24, "InitCreateInBuf");

struct InitCreateCall {
    InitCreateInBuf inbuf = {};
    PhysPage shellPage = {};
    PhysPage imemPage = {};
    CallArg args[6] = {};
    uint32_t argCount = 0;
    uint32_t scalars = 0;
};

// Builds arguments + scalars for FASTRPC_RMID_INIT_CREATE (6) or FASTRPC_RMID_INIT_CREATE_ATTR (7).
// `useSixAttrArgs`: false (default, Linux mainline fastrpc.c: scalars in=4 with 24-byte inbuf) or true (in=6 with explicit attrs/siglen args).
inline bool BuildInitCreate(int32_t clientId, const char* procName, uint32_t procNameLenWithNul, uint64_t shellDevAddr, uint32_t shellFileLen,
                            uint64_t imemDevAddr, uint64_t imemSize, uint32_t attrs, uint32_t sigLen, bool useSixAttrArgs, InitCreateCall& out) {
    out = InitCreateCall{};
    if (!procName || !procNameLenWithNul || !imemSize || (imemSize & (kPage - 1u)) != 0) return false;
    if (shellFileLen && (shellDevAddr & (kPage - 1u)) != 0) return false;

    out.inbuf.clientId = clientId;
    out.inbuf.nameLen = procNameLenWithNul;
    out.inbuf.fileLen = shellFileLen;
    out.inbuf.pagesLen = 1u;
    out.inbuf.attrs = attrs;
    out.inbuf.sigLen = sigLen;

    out.shellPage = {shellDevAddr, shellFileLen ? AlignUp64(shellFileLen, kPage) : 0ull};
    out.imemPage = {imemDevAddr, imemSize};

    // arg 0: inbuf (16 bytes for legacy INIT_CREATE, 24 bytes for INIT_CREATE_ATTR)
    out.args[0].inData = &out.inbuf;
    out.args[0].size = attrs ? static_cast<uint32_t>(sizeof(InitCreateInBuf)) : 16u;

    // arg 1: process name string (NUL-terminated)
    out.args[1].inData = procName;
    out.args[1].size = procNameLenWithNul;

    // arg 2: shell ELF binary mapped into the session's CDSP CB
    out.args[2].external = true;
    out.args[2].size = shellFileLen;
    out.args[2].pages = shellFileLen ? &out.shellPage : nullptr;
    out.args[2].pageCount = shellFileLen ? 1u : 0u;

    // arg 3: PhysPage descriptor of initial PD memory (imem)
    out.args[3].inData = &out.imemPage;
    out.args[3].size = static_cast<uint32_t>(sizeof(PhysPage));

    if (attrs && useSixAttrArgs) {
        out.args[4].inData = &out.inbuf.attrs;
        out.args[4].size = sizeof(uint32_t);
        out.args[5].inData = &out.inbuf.sigLen;
        out.args[5].size = sizeof(uint32_t);
        out.argCount = 6u;
        out.scalars = Scalars(kRmidInitCreateAttr, 6u, 0u);
    } else {
        out.argCount = 4u;
        out.scalars = Scalars(attrs ? kRmidInitCreateAttr : kRmidInitCreate, 4u, 0u);
    }
    return true;
}

// FASTRPC_RMID_INIT_MEM_MAP (10) / FASTRPC_RMID_INIT_MEM_UNMAP (11)
// Layout matches Linux mainline drivers/misc/fastrpc.c (fastrpc_mem_map_req_msg / fastrpc_mem_unmap_req_msg).
struct InitMemMapIn {
    int32_t clientId;
    int32_t fd;
    int32_t offset;
    uint32_t flags;
    uint64_t vaddrin;
    int32_t num;      // sizeof(PhysPage) * pageCount
    int32_t dataLen;
};
struct InitMemMapOut {
    uint64_t vaddrout;
};
struct InitMemUnmapIn {
    int32_t clientId;
    int32_t fd;
    uint64_t vaddr;
    uint64_t length;
};
static_assert(sizeof(InitMemMapIn) == 32 && sizeof(InitMemMapOut) == 8 && sizeof(InitMemUnmapIn) == 24, "INIT_MEM_MAP ABI");

// FASTRPC_RMID_INIT_MMAP (4) / FASTRPC_RMID_INIT_MUNMAP (5)
// Layout matches Linux mainline drivers/misc/fastrpc.c (fastrpc_mmap_req_msg / fastrpc_munmap_req_msg).
struct InitMmapIn {
    int32_t clientId;
    uint32_t flags;
    uint64_t vaddr;
    int32_t num;      // sizeof(PhysPage) * pageCount
    uint32_t reserved;
};
struct InitMmapOut {
    uint64_t vaddr;
};
struct InitMunmapIn {
    int32_t clientId;
    uint32_t reserved;
    uint64_t vaddr;
    uint64_t size;
};
static_assert(sizeof(InitMmapIn) == 24 && sizeof(InitMmapOut) == 8 && sizeof(InitMunmapIn) == 24, "INIT_MMAP ABI");

// ---- Replies ----------------------------------------------------------------------------------------------------

struct Reply {
    uint64_t context;
    int32_t result;
    bool final;  // false: early response, call still running
};

// smq_invoke_rsp (12 or 16 bytes) or smq_invoke_rspv2 (24 bytes with flags)
inline bool ParseReply(const void* data, size_t size, Reply& r) {
    if (!data || size < 12) return false;
    const uint8_t* p = static_cast<const uint8_t*>(data);
    memcpy(&r.context, p, 8);
    memcpy(&r.result, p + 8, 4);
    r.final = true;
    if (size >= 24) {
        uint32_t flags = 0;
        memcpy(&flags, p + 12, 4);
        r.final = flags == 0u || flags == 3u;
    }
    return true;
}

// ---- Reverse tunnel (cdsp_default_listener / next2) -------------------------------------------------------------

struct TunnelCall {
    uint32_t inCount = 0;
    uint32_t outCount = 0;
    InArg in[kMaxTunnelBufs] = {};
    uint32_t outSize[kMaxTunnelBufs] = {};
};

inline bool UnpackTunnelCall(const uint8_t* data, uint32_t size, uint32_t scalars, TunnelCall& call) {
    call = TunnelCall{};
    call.inCount = ScalarsIn(scalars);
    call.outCount = ScalarsOut(scalars);
    if (ScalarsHandles(scalars) || call.inCount > kMaxTunnelBufs || call.outCount > kMaxTunnelBufs) return false;
    uint64_t at = 0;
    for (uint32_t i = 0; i < call.inCount; ++i) {
        uint32_t length = 0;
        if (at + 4 > size) return false;
        memcpy(&length, data + at, 4);
        at += 4;
        if (length) {
            at = (at + 7ull) & ~7ull;
            if (at > size || length > size - at) return false;
            call.in[i].data = data + at;
            at += length;
        }
        call.in[i].size = length;
    }
    for (uint32_t i = 0; i < call.outCount; ++i) {
        if (at + 4 > size) return false;
        memcpy(&call.outSize[i], data + at, 4);
        at += 4;
    }
    return true;
}

inline bool PrepareTunnelReply(const TunnelCall& call, uint8_t* buffer, uint32_t capacity, OutArg* out, uint32_t& used) {
    uint64_t at = 0;
    for (uint32_t i = 0; i < call.outCount; ++i) {
        const uint32_t length = call.outSize[i];
        if (at + 4 > capacity) return false;
        memcpy(buffer + at, &length, 4);
        at += 4;
        out[i] = {nullptr, length};
        if (!length) continue;
        const uint64_t aligned = (at + 7ull) & ~7ull;
        if (aligned > capacity || length > capacity - aligned) return false;
        memset(buffer + at, 0, static_cast<size_t>(aligned - at) + length);
        out[i].data = buffer + aligned;
        at = aligned + length;
    }
    used = static_cast<uint32_t>(at);
    return true;
}

}  // namespace epi::frpc
