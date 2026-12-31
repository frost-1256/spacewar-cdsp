// SPDX-License-Identifier: MIT
// Reverse-RPC heap allocator (apps_mem) for Hexagon CDSP user-PDs.
//
// Dynamic CDSP user-PDs invoke apps_mem_request_map64 / apps_mem_request_unmap64 (and 32-bit
// request_map / request_unmap) over the reverse tunnel (cdsp_default_listener / next2) to grow
// and shrink their DSP heap. Allocations are backed by the session's CDSP context bank pool
// (< 4 GiB contiguous bypass or Vcm* IOVA) and tracked per session for leak-free cleanup on
// INIT_RELEASE / EvtFileCleanup.
//
// Pure integer C++17, zero WDK dependencies, 100% host-testable.
#pragma once
#include "frpc_wire.hxx"

namespace epi::frpc {

constexpr uint32_t kIfAppsMem = 2u;  // handle returned by apps_remotectl open("apps_mem")

// apps_mem methods
constexpr uint32_t kAppsMemRequestMap = 0u;
constexpr uint32_t kAppsMemRequestUnmap = 1u;
constexpr uint32_t kAppsMemRequestMap64 = 2u;
constexpr uint32_t kAppsMemRequestUnmap64 = 3u;

constexpr uint32_t kMaxAppsMemAllocs = 64u;
constexpr uint64_t kDefaultMaxSingleAlloc = 64ull << 20;   // 64 MiB per request
constexpr uint64_t kDefaultMaxSessionBytes = 256ull << 20; // 256 MiB total per session

struct MemMapping {
    uint64_t hostCookie = 0;  // opaque allocator handle for Unmap()
    uint64_t vapps = 0;       // host VA/token returned to DSP
    uint64_t vadsp = 0;       // CDSP device address: (physOrIova & 0xFFFFFFFF) | ((sid & 0xF) << 32)
    uint64_t size = 0;        // page-aligned size in bytes
};

class MemAllocator {
public:
    // Allocates & maps `size` (guaranteed page-aligned, non-zero) into the session's CDSP CB.
    // Returns 0 (kAeeSuccess) on success, or non-zero AEE error code.
    virtual int32_t Map(int32_t heapId, uint32_t ionFlags, uint32_t rflags, uint64_t vin, uint64_t size, MemMapping& out) = 0;
    virtual void Unmap(const MemMapping& mapping) = 0;

protected:
    ~MemAllocator() = default;
};

class AppsMemServer {
public:
    void Init(MemAllocator* alloc, uint64_t maxSingle = kDefaultMaxSingleAlloc, uint64_t maxSession = kDefaultMaxSessionBytes) {
        m_alloc = alloc;
        m_maxSingle = maxSingle;
        m_maxSession = maxSession;
        for (Slot& s : m_slots) s = Slot{};
        m_activeCount = 0;
        m_totalBytes = 0;
    }

    // Frees every allocation still held by this session (called on INIT_RELEASE / EvtFileCleanup).
    void ReleaseAll() {
        for (Slot& s : m_slots) {
            if (!s.used) continue;
            if (m_alloc) m_alloc->Unmap(s.map);
            s = Slot{};
        }
        m_activeCount = 0;
        m_totalBytes = 0;
    }

    uint32_t ActiveCount() const { return m_activeCount; }
    uint64_t TotalMappedBytes() const { return m_totalBytes; }

    // Dispatches an apps_mem reverse-RPC method.
    int32_t Invoke(uint32_t method, const TunnelCall& call, const OutArg* out, uint32_t baseOffset = 0) {
        if (!m_alloc) return static_cast<int32_t>(kAeeUnsupported);
        switch (method) {
        case kAppsMemRequestMap: return HandleMap32(call, out, baseOffset);
        case kAppsMemRequestUnmap: return HandleUnmap32(call, baseOffset);
        case kAppsMemRequestMap64: return HandleMap64(call, out, baseOffset);
        case kAppsMemRequestUnmap64: return HandleUnmap64(call, baseOffset);
        default: return static_cast<int32_t>(kAeeUnsupported);
        }
    }

private:
    struct Slot {
        bool used = false;
        MemMapping map = {};
    };

    static uint32_t ReadU32(const void* buf, uint32_t off) {
        uint32_t v = 0;
        memcpy(&v, static_cast<const uint8_t*>(buf) + off, 4);
        return v;
    }
    static uint64_t ReadU64(const void* buf, uint32_t off) {
        uint64_t v = 0;
        memcpy(&v, static_cast<const uint8_t*>(buf) + off, 8);
        return v;
    }
    static void WriteU32(void* buf, uint32_t off, uint32_t v) { memcpy(static_cast<uint8_t*>(buf) + off, &v, 4); }
    static void WriteU64(void* buf, uint32_t off, uint64_t v) { memcpy(static_cast<uint8_t*>(buf) + off, &v, 8); }

    int32_t DoMap(int32_t heapId, uint32_t ionFlags, uint32_t rflags, uint64_t vin, int64_t rawLen, MemMapping& mapped) {
        if (rawLen <= 0) return static_cast<int32_t>(kAeeBadParm);
        const uint64_t ulen = static_cast<uint64_t>(rawLen);
        if (ulen > m_maxSingle || ulen > UINT64_MAX - (kPage - 1u)) return static_cast<int32_t>(kAeeNoMemory);
        const uint64_t aligned = AlignUp64(ulen, kPage);
        if (aligned > m_maxSingle || aligned > m_maxSession - m_totalBytes) return static_cast<int32_t>(kAeeNoMemory);

        Slot* freeSlot = nullptr;
        for (Slot& s : m_slots) {
            if (!s.used) {
                freeSlot = &s;
                break;
            }
        }
        if (!freeSlot) return static_cast<int32_t>(kAeeNoMemory);

        MemMapping m = {};
        const int32_t err = m_alloc->Map(heapId, ionFlags, rflags, vin, aligned, m);
        if (err != 0) return err;
        if (!m.vadsp || !m.size) {
            m_alloc->Unmap(m);
            return static_cast<int32_t>(kAeeNoMemory);
        }

        // Guard against duplicate vadsp returned by a buggy allocator
        for (const Slot& s : m_slots) {
            if (s.used && s.map.vadsp == m.vadsp) {
                m_alloc->Unmap(m);
                return static_cast<int32_t>(kAeeBadParm);
            }
        }

        freeSlot->used = true;
        freeSlot->map = m;
        ++m_activeCount;
        m_totalBytes += m.size;
        mapped = m;
        return 0;
    }

    int32_t DoUnmap(uint64_t vadsp, int64_t rawLen) {
        if (!vadsp || rawLen < 0) return static_cast<int32_t>(kAeeBadParm);
        for (Slot& s : m_slots) {
            if (!s.used || s.map.vadsp != vadsp) continue;
            if (rawLen > 0) {
                const uint64_t aligned = AlignUp64(static_cast<uint64_t>(rawLen), kPage);
                if (aligned != s.map.size) return static_cast<int32_t>(kAeeBadParm);
            }
            const MemMapping m = s.map;
            s = Slot{};
            --m_activeCount;
            m_totalBytes -= m.size;
            m_alloc->Unmap(m);
            return 0;
        }
        return static_cast<int32_t>(kAeeBadParm);
    }

    // apps_mem_request_map(in i32 heapid, u32 ion_flags, u32 rflags, u32 vin, i32 len, out u32 vapps, u32 vadsp)
    int32_t HandleMap32(const TunnelCall& call, const OutArg* out, uint32_t base) {
        if (call.inCount != 1 || call.outCount != 1 || call.in[0].size < base + 20u || out[0].size < 8u) {
            return static_cast<int32_t>(kAeeBadParm);
        }
        const auto* in = call.in[0].data;
        const int32_t heapId = static_cast<int32_t>(ReadU32(in, base + 0u));
        const uint32_t ionFlags = ReadU32(in, base + 4u);
        const uint32_t rflags = ReadU32(in, base + 8u);
        const uint32_t vin = ReadU32(in, base + 12u);
        const int32_t len = static_cast<int32_t>(ReadU32(in, base + 16u));

        MemMapping m = {};
        const int32_t err = DoMap(heapId, ionFlags, rflags, vin, len, m);
        if (err != 0) return err;
        WriteU32(out[0].data, 0u, static_cast<uint32_t>(m.vapps));
        WriteU32(out[0].data, 4u, static_cast<uint32_t>(m.vadsp));
        return 0;
    }

    // apps_mem_request_unmap(in u32 vadsp, i32 len)
    int32_t HandleUnmap32(const TunnelCall& call, uint32_t base) {
        if (call.inCount != 1 || call.outCount != 0 || call.in[0].size < base + 8u) return static_cast<int32_t>(kAeeBadParm);
        const auto* in = call.in[0].data;
        const uint32_t vadsp = ReadU32(in, base + 0u);
        const int32_t len = static_cast<int32_t>(ReadU32(in, base + 4u));
        return DoUnmap(vadsp, len);
    }

    // apps_mem_request_map64(in i32 heapid, u32 ion_flags, u32 rflags, u64 vin, i64 len, out u64 vapps, u64 vadsp)
    // QAIC packs scalars in declaration order with natural alignment (verified on SM7325 CDSP fastrpc_shell_3):
    //   [0]=heapid(i32), [4]=ion_flags(u32), [8]=rflags(u32), [12]=pad(u32), [16]=vin(u64), [24]=len(i64) (32 bytes).
    int32_t HandleMap64(const TunnelCall& call, const OutArg* out, uint32_t base) {
        if (call.inCount != 1 || call.outCount != 1 || call.in[0].size < base + 32u || out[0].size < 16u) {
            return static_cast<int32_t>(kAeeBadParm);
        }
        const auto* in = call.in[0].data;
        const int32_t heapId = static_cast<int32_t>(ReadU32(in, base + 0u));
        const uint32_t ionFlags = ReadU32(in, base + 4u);
        const uint32_t rflags = ReadU32(in, base + 8u);
        const uint64_t vin = ReadU64(in, base + 16u);
        const int64_t len = static_cast<int64_t>(ReadU64(in, base + 24u));

        MemMapping m = {};
        const int32_t err = DoMap(heapId, ionFlags, rflags, vin, len, m);
        if (err != 0) return err;
        WriteU64(out[0].data, 0u, m.vapps);
        WriteU64(out[0].data, 8u, m.vadsp);
        return 0;
    }

    // apps_mem_request_unmap64(in u64 vadsp, i64 len)
    int32_t HandleUnmap64(const TunnelCall& call, uint32_t base) {
        if (call.inCount != 1 || call.outCount != 0 || call.in[0].size < base + 16u) return static_cast<int32_t>(kAeeBadParm);
        const auto* in = call.in[0].data;
        const uint64_t vadsp = ReadU64(in, base + 0u);
        const int64_t len = static_cast<int64_t>(ReadU64(in, base + 8u));
        return DoUnmap(vadsp, len);
    }

    MemAllocator* m_alloc = nullptr;
    uint64_t m_maxSingle = kDefaultMaxSingleAlloc;
    uint64_t m_maxSession = kDefaultMaxSessionBytes;
    Slot m_slots[kMaxAppsMemAllocs] = {};
    uint32_t m_activeCount = 0;
    uint64_t m_totalBytes = 0;
};

}  // namespace epi::frpc
