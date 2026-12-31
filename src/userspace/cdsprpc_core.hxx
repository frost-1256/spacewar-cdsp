// SPDX-License-Identifier: MIT
// Pure C++17 core state machine for libcdsprpc.dll (zero Win32/WDK/GDI/heap dependencies).
// Handles Qualcomm FastRPC capability queries (from kActiveCdspSocProfile), control commands,
// rpcmem/register/mmap tracking tables, and fail-open EpiNpu telemetry gating.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "../common/cdsp_soc_profile.hxx"
#include "../rpc/frpc_wire.hxx"
#include "cdsprpc.h"

namespace epi::cdsprpc {

constexpr uint32_t kMaxRpcMemEntries = 256u;
constexpr uint32_t kMaxDmaRegEntries = 256u;
constexpr uint32_t kMaxMmapEntries = 256u;
constexpr uint32_t kVtcmPageBytesSm7325 = 4u * 1024u * 1024u;  // 4 MiB VTCM page on SM7325 Hexagon 770
constexpr uint32_t kVtcmCountSm7325 = 1u;
constexpr uint64_t kTinyCallThresholdUs = 500ull;
constexpr uint64_t kTinyCallCooldownUs = 5000ull;

constexpr bool IsCdspDomainOrAny(int32_t domain) noexcept {
    return domain == CDSP_DOMAIN_ID || domain == -1;
}

// Parses Hexagon arch string like "v68" into 0x68 (BCD-style arch version expected by QNN/FastRPC).
constexpr uint32_t ParseHexagonArchVer(const char* arch) noexcept {
    if (!arch) return 0u;
    size_t i = (arch[0] == 'v' || arch[0] == 'V') ? 1u : 0u;
    uint32_t ver = 0u;
    bool any = false;
    while (arch[i] >= '0' && arch[i] <= '9') {
        ver = (ver << 4) | static_cast<uint32_t>(arch[i] - '0');
        any = true;
        ++i;
    }
    return any ? ver : 0u;
}

// Resolves DSPRPC_GET_DSP_INFO capabilities from the active SoC profile.
inline int QueryDspCapability(uint32_t domain, uint32_t attributeId, uint32_t& outCapability,
                              const epi::cdsp::CdspSocProfile& profile = epi::cdsp::kActiveCdspSocProfile) noexcept {
    outCapability = 0u;
    if (attributeId == DOMAIN_SUPPORT) {
        outCapability = (domain == CDSP_DOMAIN_ID) ? 1u : 0u;
        return 0;
    }
    if (domain != CDSP_DOMAIN_ID && domain != 0xFFFFFFFFu) {
        return -1;
    }

    switch (attributeId) {
    case UNSIGNED_PD_SUPPORT:
        outCapability = 1u;
        return 0;
    case HVX_SUPPORT_64B:
        outCapability = (profile.hvxVectorBytes == 64u) ? profile.hvxUnitCount : 0u;
        return 0;
    case HVX_SUPPORT_128B:
        outCapability = (profile.hvxVectorBytes == 128u) ? profile.hvxUnitCount : 0u;
        return 0;
    case VTCM_PAGE:
        outCapability = kVtcmPageBytesSm7325;
        return 0;
    case VTCM_COUNT:
        outCapability = kVtcmCountSm7325;
        return 0;
    case ARCH_VER:
        outCapability = ParseHexagonArchVer(profile.hexagonArch);
        return outCapability ? 0 : -1;
    case HMX_SUPPORT_DEPTH:
        outCapability = 1u;
        return 0;
    case HMX_SUPPORT_SPATIAL:
        outCapability = 1u;
        return 0;
    case ASYNC_FASTRPC_SUPPORT:
        outCapability = 0u;
        return 0;
    case STATUS_NOTIFICATION_SUPPORT:
        outCapability = 0u;
        return 0;
    case DOMAIN_RPC_SUPPORT:
        outCapability = 1u;
        return 0;
    case DMA_HANDLE_REVERSE_RPC_CAPABILITY:
        outCapability = 1u;
        return 0;
    default:
        return -1;
    }
}

struct ControlConfig {
    bool unsignedModule = false;
    uint32_t mode = REMOTE_MODE_PARALLEL;
    uint32_t latencyEnable = RPC_DISABLE_QOS;
    uint32_t latencyValue = 0u;
    uint32_t wakelockEnable = 0u;
    uint32_t pmTimeout = 0u;
    int32_t threadPrio = -1;
    int32_t threadStackSize = -1;
};

inline int ApplyHandleControl(ControlConfig& cfg, uint32_t req, void* data, uint32_t datalen,
                              const epi::cdsp::CdspSocProfile& profile = epi::cdsp::kActiveCdspSocProfile) noexcept {
    if (!data) return -1;

    switch (req) {
    case DSPRPC_CONTROL_LATENCY: {
        // Handle both remote_rpc_control_latency (8 bytes) and FASTRPC_THREAD_PARAMS (12 bytes)
        // since both share numeric ID 1 across Qualcomm handle/session control enums.
        if (datalen >= sizeof(remote_rpc_thread_params)) {
            const auto* tp = static_cast<const remote_rpc_thread_params*>(data);
            if (!IsCdspDomainOrAny(tp->domain)) return -1;
            cfg.threadPrio = tp->prio;
            cfg.threadStackSize = tp->stack_size;
            return 0;
        }
        if (datalen < sizeof(remote_rpc_control_latency)) return -1;
        const auto* lat = static_cast<const remote_rpc_control_latency*>(data);
        if (lat->enable > RPC_POLL_QOS) return -1;
        cfg.latencyEnable = lat->enable;
        cfg.latencyValue = lat->latency;
        return 0;
    }
    case DSPRPC_GET_DSP_INFO: {
        if (datalen < sizeof(remote_dsp_capability)) return -1;
        auto* cap = static_cast<remote_dsp_capability*>(data);
        return QueryDspCapability(cap->domain, cap->attribute_ID, cap->capability, profile);
    }
    case DSPRPC_CONTROL_WAKELOCK: {
        if (datalen < sizeof(remote_rpc_control_wakelock)) return -1;
        const auto* wl = static_cast<const remote_rpc_control_wakelock*>(data);
        cfg.wakelockEnable = wl->enable ? 1u : 0u;
        return 0;
    }
    case DSPRPC_GET_DOMAIN: {
        if (datalen < sizeof(remote_rpc_get_domain)) return -1;
        static_cast<remote_rpc_get_domain*>(data)->domain = CDSP_DOMAIN_ID;
        return 0;
    }
    case DSPRPC_CONTROL_PM: {
        if (datalen < sizeof(remote_rpc_control_pm)) return -1;
        const auto* pm = static_cast<const remote_rpc_control_pm*>(data);
        cfg.pmTimeout = pm->timeout;
        return 0;
    }
    default:
        return -1;
    }
}

inline int ApplySessionControl(ControlConfig& cfg, uint32_t req, void* data, uint32_t datalen,
                               const epi::cdsp::CdspSocProfile& profile = epi::cdsp::kActiveCdspSocProfile) noexcept {
    if (!data) return -1;

    switch (req) {
    case FASTRPC_THREAD_PARAMS: {
        if (datalen < sizeof(remote_rpc_thread_params)) return -1;
        const auto* tp = static_cast<const remote_rpc_thread_params*>(data);
        if (!IsCdspDomainOrAny(tp->domain)) return -1;
        cfg.threadPrio = tp->prio;
        cfg.threadStackSize = tp->stack_size;
        return 0;
    }
    case DSPRPC_CONTROL_UNSIGNED_MODULE_QCOM: {
        // Qualcomm remote.h uses 2 for both DSPRPC_CONTROL_UNSIGNED_MODULE (8 bytes)
        // in session control and DSPRPC_GET_DSP_INFO (12 bytes) in capability queries.
        if (datalen >= sizeof(remote_dsp_capability)) {
            auto* cap = static_cast<remote_dsp_capability*>(data);
            return QueryDspCapability(cap->domain, cap->attribute_ID, cap->capability, profile);
        }
        if (datalen < sizeof(remote_rpc_control_unsigned_module)) return -1;
        const auto* um = static_cast<const remote_rpc_control_unsigned_module*>(data);
        if (!IsCdspDomainOrAny(um->domain)) return -1;
        cfg.unsignedModule = (um->enable != 0);
        return 0;
    }
    case DSPRPC_CONTROL_UNSIGNED_MODULE: {
        if (datalen < sizeof(remote_rpc_control_unsigned_module)) return -1;
        const auto* um = static_cast<const remote_rpc_control_unsigned_module*>(data);
        if (!IsCdspDomainOrAny(um->domain)) return -1;
        cfg.unsignedModule = (um->enable != 0);
        return 0;
    }
    case DSPRPC_GET_DOMAIN: {
        if (datalen < sizeof(remote_rpc_get_domain)) return -1;
        static_cast<remote_rpc_get_domain*>(data)->domain = CDSP_DOMAIN_ID;
        return 0;
    }
    default:
        return -1;
    }
}

inline int ApplySetMode(ControlConfig& cfg, uint32_t mode) noexcept {
    if (mode != REMOTE_MODE_PARALLEL && mode != REMOTE_MODE_SERIAL) return -1;
    cfg.mode = mode;
    return 0;
}

// =================================================================================================================
// Memory / registration / mmap tracking tables (host-testable via injected backend)
// =================================================================================================================

struct RpcMemBackend {
    void* (*allocPages)(size_t bytes, bool noAccess, void* ctx) = nullptr;
    void (*freePages)(void* ptr, size_t bytes, void* ctx) = nullptr;
    bool (*hasSession)(void* ctx) = nullptr;
    bool (*ensureSession)(void* ctx) = nullptr;
    bool (*driverMmap)(bool dspMap, uint32_t attrs, uint64_t length, uint64_t vaddrIn,
                       int32_t& outFd, uint64_t& outDspVaddr, uint64_t& outLength, void* ctx) = nullptr;
    void (*driverMunmap)(int32_t driverFd, uint64_t dspVaddr, uint64_t length, void* ctx) = nullptr;
    void* ctx = nullptr;
};

struct MemEntry {
    void* ptr = nullptr;
    size_t size = 0;
    int32_t fd = -1;
    int32_t attr = 0;
    uint64_t dspVaddr = 0;
    bool ownedAlloc = false;    // allocated by rpcmem_alloc/alloc2
    bool ownedReserve = false;  // reserved (no-access sentinel) by remote_register_fd
    bool registered = false;    // explicitly registered via remote_register_buf* / remote_register_fd
    bool driverMapped = false;  // backed by driver IOCTL_EPICDSP_MMAP
};

struct DmaRegEntry {
    bool used = false;
    int32_t fd = -1;
    uint32_t length = 0;
    uint32_t attr = 0;
};

struct MmapEntry {
    bool used = false;
    int32_t domain = CDSP_DOMAIN_ID;
    int32_t clientFd = -1;
    int32_t driverFd = -1;
    void* userAddr = nullptr;
    uint32_t offset = 0;
    uint64_t dspVaddr = 0;
    uint64_t length = 0;
    uint32_t flags = 0;
};

class MemTracker {
public:
    void* Alloc(const RpcMemBackend& be, uint32_t flags, size_t size) noexcept {
        if (!size || size > (SIZE_MAX - 0xFFFu) || !be.allocPages || !be.freePages) return nullptr;
        const size_t aligned = (size + 0xFFFu) & ~static_cast<size_t>(0xFFFu);
        MemEntry* slot = FindFreeMem();
        if (!slot) return nullptr;

        void* ptr = be.allocPages(aligned, false, be.ctx);
        if (!ptr) return nullptr;

        int32_t fd = -1;
        uint64_t dspVaddr = 0;
        bool driverMapped = false;
        if (be.hasSession && be.driverMmap && be.hasSession(be.ctx)) {
            uint64_t mappedLen = 0;
            if (be.driverMmap(false, flags, aligned, 0u, fd, dspVaddr, mappedLen, be.ctx) && fd > 0) {
                driverMapped = true;
            } else {
                fd = -1;
            }
        }
        if (fd < 0) fd = m_nextFallbackFd++;

        *slot = MemEntry{};
        slot->ptr = ptr;
        slot->size = aligned;
        slot->fd = fd;
        slot->attr = static_cast<int32_t>(flags);
        slot->dspVaddr = dspVaddr;
        slot->ownedAlloc = true;
        slot->driverMapped = driverMapped;
        return ptr;
    }

    void Free(const RpcMemBackend& be, void* po) noexcept {
        if (!po) return;
        for (MemEntry& e : m_mem) {
            if (e.ptr != po || !e.ownedAlloc) continue;
            if (e.driverMapped && be.driverMunmap) be.driverMunmap(e.fd, e.dspVaddr, e.size, be.ctx);
            if (be.freePages) be.freePages(e.ptr, e.size, be.ctx);
            e = MemEntry{};
            return;
        }
    }

    int ToFd(const void* po) const noexcept {
        if (!po) return -1;
        for (const MemEntry& e : m_mem) {
            if (e.ptr == po) return e.fd;
        }
        return -1;
    }

    void RegisterBufAttr(const RpcMemBackend& be, void* buf, int size, int fd, int attr) noexcept {
        if (!buf) return;
        if (fd == -1) {
            for (MemEntry& e : m_mem) {
                if (e.ptr != buf) continue;
                if (e.ownedReserve && be.freePages) {
                    be.freePages(e.ptr, e.size, be.ctx);
                    e = MemEntry{};
                } else {
                    e.registered = false;
                    e.attr = 0;
                }
                return;
            }
            return;
        }
        if (size <= 0) return;

        for (MemEntry& e : m_mem) {
            if (e.ptr == buf) {
                e.size = static_cast<size_t>(size);
                if (!e.driverMapped) e.fd = fd;
                e.attr = attr;
                e.registered = true;
                return;
            }
        }
        MemEntry* slot = FindFreeMem();
        if (!slot) return;
        *slot = MemEntry{};
        slot->ptr = buf;
        slot->size = static_cast<size_t>(size);
        slot->fd = fd;
        slot->attr = attr;
        slot->registered = true;
    }

    void* RegisterFd(const RpcMemBackend& be, int fd, int size) noexcept {
        if (fd < 0 || size <= 0 || !be.allocPages) return nullptr;
        const size_t aligned = (static_cast<size_t>(size) + 0xFFFu) & ~static_cast<size_t>(0xFFFu);
        for (MemEntry& e : m_mem) {
            if (e.ownedReserve && e.fd == fd) return e.ptr;
        }
        MemEntry* slot = FindFreeMem();
        if (!slot) return nullptr;
        void* sentinel = be.allocPages(aligned, true, be.ctx);
        if (!sentinel) return nullptr;
        *slot = MemEntry{};
        slot->ptr = sentinel;
        slot->size = aligned;
        slot->fd = fd;
        slot->ownedReserve = true;
        slot->registered = true;
        return sentinel;
    }

    int RegisterDmaHandleAttr(int fd, uint32_t len, uint32_t attr) noexcept {
        if (fd == -1) {
            return 0;
        }
        if (fd < 0 || len == 0u) return -1;
        for (DmaRegEntry& d : m_dma) {
            if (d.used && d.fd == fd) {
                d.length = len;
                d.attr = attr;
                return 0;
            }
        }
        for (DmaRegEntry& d : m_dma) {
            if (!d.used) {
                d.used = true;
                d.fd = fd;
                d.length = len;
                d.attr = attr;
                return 0;
            }
        }
        return -1;
    }

    bool LookupDmaHandle(int fd, uint32_t& outLen, uint32_t& outAttr) const noexcept {
        for (const DmaRegEntry& d : m_dma) {
            if (d.used && d.fd == fd) {
                outLen = d.length;
                outAttr = d.attr;
                return true;
            }
        }
        return false;
    }

    int Mmap64(const RpcMemBackend& be, int fd, uint32_t flags, uint64_t vaddrIn, int64_t size, uint64_t* vaddrOut) noexcept {
        if (!vaddrOut || fd < 0 || size <= 0) return -1;
        if (!be.driverMmap || !be.ensureSession || !be.ensureSession(be.ctx)) return -1;

        MmapEntry* slot = FindFreeMmap();
        if (!slot) return -1;

        int32_t driverFd = -1;
        uint64_t dspVaddr = 0;
        uint64_t mappedLen = 0;
        if (!be.driverMmap(true, flags, static_cast<uint64_t>(size), vaddrIn, driverFd, dspVaddr, mappedLen, be.ctx)) {
            return -1;
        }

        *slot = MmapEntry{};
        slot->used = true;
        slot->domain = CDSP_DOMAIN_ID;
        slot->clientFd = fd;
        slot->driverFd = driverFd;
        slot->dspVaddr = dspVaddr;
        slot->length = mappedLen ? mappedLen : static_cast<uint64_t>(size);
        slot->flags = flags;
        *vaddrOut = dspVaddr;
        return 0;
    }

    int Munmap64(const RpcMemBackend& be, uint64_t vaddrOut, int64_t size) noexcept {
        if (!vaddrOut || size <= 0) return -1;
        for (MmapEntry& m : m_mmaps) {
            if (!m.used || m.dspVaddr != vaddrOut) continue;
            if (be.driverMunmap) be.driverMunmap(m.driverFd, m.dspVaddr, m.length, be.ctx);
            m = MmapEntry{};
            return 0;
        }
        return -1;
    }

    int FastrpcMmap(const RpcMemBackend& be, int domain, int fd, void* addr, int offset, size_t length, uint32_t flags) noexcept {
        if (!IsCdspDomainOrAny(domain) || fd < 0 || offset < 0 || !length) return -1;
        if (static_cast<uint64_t>(length) > UINT64_MAX - static_cast<uint64_t>(offset)) return -1;
        if (!be.driverMmap || !be.ensureSession || !be.ensureSession(be.ctx)) return -1;

        MmapEntry* slot = FindFreeMmap();
        if (!slot) return -1;

        int32_t driverFd = -1;
        uint64_t dspVaddr = 0;
        uint64_t mappedLen = 0;
        const uint64_t totalLen = static_cast<uint64_t>(length) + static_cast<uint64_t>(offset);
        if (!be.driverMmap(true, flags, totalLen, reinterpret_cast<uint64_t>(addr), driverFd, dspVaddr, mappedLen, be.ctx)) {
            return -1;
        }

        *slot = MmapEntry{};
        slot->used = true;
        slot->domain = (domain == -1) ? CDSP_DOMAIN_ID : domain;
        slot->clientFd = fd;
        slot->driverFd = driverFd;
        slot->userAddr = addr;
        slot->offset = static_cast<uint32_t>(offset);
        slot->dspVaddr = dspVaddr;
        slot->length = mappedLen ? mappedLen : totalLen;
        slot->flags = flags;
        return 0;
    }

    int FastrpcMunmap(const RpcMemBackend& be, int domain, int fd, void* addr, size_t length) noexcept {
        if (!IsCdspDomainOrAny(domain) || fd < 0 || !length) return -1;
        for (MmapEntry& m : m_mmaps) {
            if (!m.used) continue;
            if (m.clientFd == fd && m.userAddr == addr) {
                if (be.driverMunmap) be.driverMunmap(m.driverFd, m.dspVaddr, m.length, be.ctx);
                m = MmapEntry{};
                return 0;
            }
        }
        return -1;
    }

    void Deinit(const RpcMemBackend& be) noexcept {
        for (MmapEntry& m : m_mmaps) {
            if (!m.used) continue;
            if (be.driverMunmap) be.driverMunmap(m.driverFd, m.dspVaddr, m.length, be.ctx);
            m = MmapEntry{};
        }
        for (MemEntry& e : m_mem) {
            if (!e.ptr) continue;
            if (e.driverMapped && be.driverMunmap) be.driverMunmap(e.fd, e.dspVaddr, e.size, be.ctx);
            if ((e.ownedAlloc || e.ownedReserve) && be.freePages) be.freePages(e.ptr, e.size, be.ctx);
            e = MemEntry{};
        }
        for (DmaRegEntry& d : m_dma) d = DmaRegEntry{};
        m_nextFallbackFd = 0x1000;
    }

    uint32_t ActiveMemCount() const noexcept {
        uint32_t n = 0;
        for (const MemEntry& e : m_mem) {
            if (e.ptr) ++n;
        }
        return n;
    }

    uint32_t ActiveMmapCount() const noexcept {
        uint32_t n = 0;
        for (const MmapEntry& m : m_mmaps) {
            if (m.used) ++n;
        }
        return n;
    }

    uint32_t ActiveDmaRegCount() const noexcept {
        uint32_t n = 0;
        for (const DmaRegEntry& d : m_dma) {
            if (d.used) ++n;
        }
        return n;
    }

private:
    MemEntry* FindFreeMem() noexcept {
        for (MemEntry& e : m_mem) {
            if (!e.ptr) return &e;
        }
        return nullptr;
    }

    MmapEntry* FindFreeMmap() noexcept {
        for (MmapEntry& m : m_mmaps) {
            if (!m.used) return &m;
        }
        return nullptr;
    }

    int32_t m_nextFallbackFd = 0x1000;
    MemEntry m_mem[kMaxRpcMemEntries] = {};
    DmaRegEntry m_dma[kMaxDmaRegEntries] = {};
    MmapEntry m_mmaps[kMaxMmapEntries] = {};
};

// =================================================================================================================
// Fail-open EpiNpu telemetry gating policy (host-testable)
// =================================================================================================================

inline bool IsTelemetryDisabledEnvValue(const char* val) noexcept {
    return val && val[0] == '1' && val[1] == '\0';
}

inline bool IsRealDspWorkHandle(uint32_t handle) noexcept {
    // Handles 0 (remotectl), 1 (process group), 3 (listener) are control traffic, not compute kernels.
    return handle > epi::frpc::kHandleListener;
}

class NpuTelemetryGate {
public:
    void Configure(bool disabled) noexcept {
        m_disabled = disabled;
        m_inFlightToken = 0u;
        m_lastEndUs = 0u;
        m_lastDurationUs = kTinyCallThresholdUs;
    }

    bool Disabled() const noexcept { return m_disabled; }

    // Returns a non-zero pulse token if this invoke should submit a Node-0 active job pulse.
    uint64_t TryBeginPulse(uint32_t handle, uint64_t nowUs) noexcept {
        if (m_disabled || !IsRealDspWorkHandle(handle)) return 0u;
        if (m_inFlightToken != 0u) return 0u;
        if (m_lastEndUs != 0u && m_lastDurationUs < kTinyCallThresholdUs && (nowUs - m_lastEndUs) < kTinyCallCooldownUs) {
            return 0u;
        }
        m_inFlightToken = m_nextToken++;
        if (m_nextToken == 0u) m_nextToken = 1u;
        m_startUs = nowUs;
        return m_inFlightToken;
    }

    // Completes an active pulse; returns elapsed microseconds (clamped >= 1).
    uint32_t EndPulse(uint64_t token, uint64_t nowUs) noexcept {
        if (!token || token != m_inFlightToken) return 0u;
        const uint64_t elapsed = (nowUs >= m_startUs) ? (nowUs - m_startUs) : 0u;
        m_inFlightToken = 0u;
        m_lastEndUs = nowUs;
        m_lastDurationUs = elapsed;
        if (elapsed == 0u) return 1u;
        return elapsed > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(elapsed);
    }

private:
    bool m_disabled = false;
    uint64_t m_nextToken = 1u;
    uint64_t m_inFlightToken = 0u;
    uint64_t m_startUs = 0u;
    uint64_t m_lastEndUs = 0u;
    uint64_t m_lastDurationUs = kTinyCallThresholdUs;
};

}  // namespace epi::cdsprpc
