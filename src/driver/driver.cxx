// SPDX-License-Identifier: MIT
//
// EpiCdsp.sys — Open-source KMDF 1.31 Hexagon CDSP FastRPC driver for SM7325 (Nothing Phone (1) "spacewar").
//
// Architecture:
//   - Binds to ROOT\EPICDSP (zero DSDT edits) with AutoGuard crash-loop protection.
//   - Opens GLINK edge "cdsp", channel "fastrpcglink-apps-dsp" via qcglink7325.sys (EpiGlinkClient).
//   - Allocates a dedicated CDSP SMMU context bank (CB25..CB37) per FILE_OBJECT session,
//     enforcing a read-only smmu_guard inspection before ANY DMA is ever issued.
//   - Runs a 64-slot concurrent context multiplexer (Mux) on domainId = 3 (CDSP_DOMAIN_ID),
//     reserving slots 0..12 for per-session cdsp_default_listener reverse tunnels (apps_std + apps_mem)
//     and slots 13..63 for concurrent user IOCTL_EPICDSP_INVOKE calls.
//   - Supports both signed PD (fastrpc_shell_3) and unsigned PD (fastrpc_shell_unsigned_3 +
//     FASTRPC_MODE_UNSIGNED_MODULE = 0x08) loaded at runtime from
//     \SystemRoot\System32\drivers\Firmware\EpiCdsp (legacy fallback: C:\ProgramData\spacewar-cdsp\).
//   - Cleanly sends INIT_RELEASE, unmaps all apps_mem & MMAP allocations, and releases the CB in EvtFileCleanup.
//   - Pure integer kernel code (0 floating-point instructions).
#include <ntifs.h>
#include <wdf.h>

#include "../common/autoguard.hxx"
#include "../common/cdsp_soc_profile.hxx"
#include "../common/epicdsp_ioctl.h"
#include "../glink/epi_glink.hxx"
#include "../rpc/apps_mem.hxx"
#include "../rpc/apps_std.hxx"
#include "../rpc/cdsp_smmu_guard.hxx"
#include "../rpc/frpc_mux.hxx"
#include "../rpc/text.hxx"
#include "cdsp_smmu_vcm.hxx"
#include "kernel_files.hxx"

inline void* operator new(size_t, void* where) noexcept { return where; }

namespace {

using namespace epi;
namespace csmmu = epi::cdsp::smmu;
namespace cvcm = epi::cdsp::vcm;

constexpr ULONG kTag = 'dCpE';
#ifdef EPICDSP_FOLDER
constexpr PCWSTR kPrimaryFwFolder = EPICDSP_FOLDER;
#else
constexpr PCWSTR kPrimaryFwFolder = epi::cdsp::kActiveCdspSocProfile.primaryFwFolder;
#endif
#ifdef EPICDSP_LEGACY_FOLDER
constexpr PCWSTR kLegacyFwFolder = EPICDSP_LEGACY_FOLDER;
#else
constexpr PCWSTR kLegacyFwFolder = epi::cdsp::kActiveCdspSocProfile.legacyFwFolder;
#endif

constexpr uint32_t kListenerCallBlock = 0x420000u;  // 4.125 MiB metadata + bounce for next2 (supports large .so reads)
constexpr uint32_t kRequestBufSize = 0x10000u;      // 64 KiB reverse-tunnel request
constexpr uint32_t kReplyBufSize = 0x400000u;       // 4 MiB reverse-tunnel reply (e.g. 2+ MiB .so PT_LOAD fread)
constexpr uint32_t kDefaultImemSize = 0x400000u;    // 4 MiB default user-PD initial memory
constexpr uint32_t kMaxImemSize = 0x2000000u;       // 32 MiB cap
constexpr uint32_t kMaxShellSize = 0x400000u;       // 4 MiB cap for fastrpc_shell*.so
constexpr uint32_t kMaxMmapBufs = 64u;
constexpr uint64_t kMaxSingleMmap = 64ull << 20;
constexpr uint32_t kJournalLines = 1024u;
constexpr uint32_t kDefaultTimeoutMs = 10000u;
constexpr uint32_t kReleaseTimeoutMs = 3000u;
constexpr uint32_t kHealthyMs = 60000u;
constexpr uint32_t kGuardTries = 50u;
constexpr uint32_t kGuardRetryMs = 100u;

// PASSIVE_LEVEL binary-event lock that keeps ALL kernel APCs enabled (unlike KGUARDED_MUTEX,
// which disables special kernel APCs and breaks synchronous ZwFile / PnP IRPs held across the lock).
struct PassiveLock {
    KEVENT ev;
    void Init() { KeInitializeEvent(&ev, SynchronizationEvent, TRUE); }
    void Acquire() { (void)KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, nullptr); }
    void Release() { KeSetEvent(&ev, IO_NO_INCREMENT, FALSE); }
};
#define KGUARDED_MUTEX PassiveLock
#define KeInitializeGuardedMutex(m) (m)->Init()
#define KeAcquireGuardedMutex(m) (m)->Acquire()
#define KeReleaseGuardedMutex(m) (m)->Release()

LARGE_INTEGER AfterMs(ULONG ms) {
    LARGE_INTEGER t;
    t.QuadPart = -static_cast<LONGLONG>(ms) * 10000ll;
    return t;
}

class SmmuIo {
public:
    bool Open(uint32_t physical) {
        PHYSICAL_ADDRESS addr = {};
        addr.QuadPart = physical;
        m_page = static_cast<UCHAR*>(MmMapIoSpaceEx(addr, PAGE_SIZE, PAGE_READONLY | PAGE_NOCACHE));
        return m_page != nullptr;
    }
    uint32_t Read(uint32_t offset) const {
        return READ_REGISTER_ULONG(reinterpret_cast<volatile ULONG*>(m_page + offset));
    }
    void Close() {
        if (m_page) MmUnmapIoSpace(m_page, PAGE_SIZE);
        m_page = nullptr;
    }

private:
    UCHAR* m_page = nullptr;
};

// ---- Registry helpers (Services\EpiCdsp\Parameters) -------------------------------------------------------------

ULONG ReadParameter(PCWSTR name, ULONG fallback) {
    WDFKEY key = nullptr;
    if (!NT_SUCCESS(WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        return fallback;
    }
    UNICODE_STRING value;
    RtlInitUnicodeString(&value, name);
    ULONG result = fallback;
    (void)WdfRegistryQueryULong(key, &value, &result);
    WdfRegistryClose(key);
    return result;
}

NTSTATUS WriteParameter(PCWSTR name, ULONG data) {
    WDFKEY key = nullptr;
    NTSTATUS st = WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ | KEY_WRITE, WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(st)) return st;
    UNICODE_STRING value;
    RtlInitUnicodeString(&value, name);
    st = WdfRegistryAssignULong(key, &value, data);
    if (NT_SUCCESS(st)) st = ZwFlushKey(WdfRegistryWdmGetHandle(key));
    WdfRegistryClose(key);
    return st;
}

// ---- Contiguous < 4 GiB / VCM DMA buffer helper -----------------------------------------------------------------

struct DmaBuf {
    UCHAR* va = nullptr;
    PMDL mdl = nullptr;
    uint64_t phys = 0;
    uint64_t devAddr = 0;
    uint64_t size = 0;
    cvcm::Reservation vcmRes = {};
    bool useVcm = false;
};

NTSTATUS AllocDmaBuf(uint64_t rawSize, uint32_t sid, cvcm::SessionVcm* vcm, DmaBuf& out) {
    out = DmaBuf{};
    const uint64_t size = frpc::AlignUp64(rawSize, frpc::kPage);
    if (!size || size > kMaxSingleMmap) return STATUS_INVALID_PARAMETER;

    if (vcm && vcm->Active) {
        out.va = static_cast<UCHAR*>(ExAllocatePool2(POOL_FLAG_NON_PAGED, static_cast<SIZE_T>(size), kTag));
        if (!out.va) return STATUS_INSUFFICIENT_RESOURCES;
        RtlZeroMemory(out.va, static_cast<SIZE_T>(size));
        out.mdl = IoAllocateMdl(out.va, static_cast<ULONG>(size), FALSE, FALSE, nullptr);
        if (!out.mdl) {
            ExFreePoolWithTag(out.va, kTag);
            out = DmaBuf{};
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        MmBuildMdlForNonPagedPool(out.mdl);
        const NTSTATUS st = cvcm::MapMdl(*vcm, out.mdl, size, out.vcmRes);
        if (!NT_SUCCESS(st)) {
            IoFreeMdl(out.mdl);
            ExFreePoolWithTag(out.va, kTag);
            out = DmaBuf{};
            return st;
        }
        out.devAddr = csmmu::DeviceAddress(out.vcmRes.Iova, sid);
        out.size = size;
        out.useVcm = true;
        return STATUS_SUCCESS;
    }

    // Stage 0-1 bypass mode (SCTLR.M == 0 verified by smmu_guard): contiguous < 4 GiB write-combined memory.
    PHYSICAL_ADDRESS low = {}, high = {}, boundary = {};
    high.QuadPart = 0xFFFFFFFFll;
    out.va = static_cast<UCHAR*>(MmAllocateContiguousMemorySpecifyCache(static_cast<SIZE_T>(size), low, high, boundary, MmWriteCombined));
    if (!out.va) return STATUS_INSUFFICIENT_RESOURCES;
    out.phys = static_cast<uint64_t>(MmGetPhysicalAddress(out.va).QuadPart);
    if (!csmmu::UsableMemory(out.phys, size)) {
        MmFreeContiguousMemorySpecifyCache(out.va, static_cast<SIZE_T>(size), MmWriteCombined);
        out = DmaBuf{};
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(out.va, static_cast<SIZE_T>(size));
    out.devAddr = csmmu::DeviceAddress(out.phys, sid);
    out.size = size;
    out.useVcm = false;
    return STATUS_SUCCESS;
}

void FreeDmaBuf(cvcm::SessionVcm* vcm, DmaBuf& buf) {
    if (!buf.va) return;
    if (buf.useVcm) {
        if (vcm) cvcm::UnmapMdl(*vcm, buf.vcmRes);
        if (buf.mdl) IoFreeMdl(buf.mdl);
        ExFreePoolWithTag(buf.va, kTag);
    } else {
        MmFreeContiguousMemorySpecifyCache(buf.va, static_cast<SIZE_T>(buf.size), MmWriteCombined);
    }
    buf = DmaBuf{};
}

// ---- Forward declaration of Engine & Session --------------------------------------------------------------------

class Engine;

struct MmapSlot {
    bool used = false;
    int32_t fd = 0;
    bool dspMapped = false;
    bool legacyMmap = false;
    uint64_t dspVaddr = 0;
    DmaBuf buf = {};
};

struct LockedInvokeCtx {
    PMDL mdls[frpc::kMaxCallArgs] = {};
    bool locked[frpc::kMaxCallArgs] = {};
    uint32_t count = 0;
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(LockedInvokeCtx, GetInvokeCtx)

void UnlockInvokeCtx(LockedInvokeCtx* ctx) {
    if (!ctx) return;
    for (uint32_t i = 0; i < ctx->count && i < frpc::kMaxCallArgs; ++i) {
        if (ctx->mdls[i]) {
            if (ctx->locked[i]) MmUnlockPages(ctx->mdls[i]);
            IoFreeMdl(ctx->mdls[i]);
            ctx->mdls[i] = nullptr;
            ctx->locked[i] = false;
        }
    }
    ctx->count = 0;
}

class Session final : public frpc::MemAllocator {
public:
    Engine* owner = nullptr;
    uint32_t cbIndex = 0;
    uint32_t bank = 0;
    uint32_t sid = 0;
    uint32_t clientId = 0;
    bool attached = false;
    bool isUserPd = false;
    bool usingVcm = false;
    csmmu::Stream smmuRef = {};

    cvcm::SessionVcm vcm = {};
    DmaBuf imem = {};
    DmaBuf shell = {};
    DmaBuf listenerBlock = {};
    UCHAR* tunnelReq = nullptr;
    UCHAR* tunnelRep = nullptr;

    epi::cdsp::driver::KernelFiles files;
    frpc::AppsMemServer appsMem;
    frpc::AppsServer appsServer;

    KEVENT stopEvent = {};
    KEVENT listenerReady = {};
    void* listenerThread = nullptr;
    volatile LONG listenerRunning = 0;
    volatile LONG listenerRegistered = 0;

    KGUARDED_MUTEX mmapLock = {};
    MmapSlot mmaps[kMaxMmapBufs] = {};
    int32_t nextFd = 1;

    // frpc::MemAllocator (called on reverse-tunnel worker thread at PASSIVE_LEVEL)
    int32_t Map(int32_t, uint32_t, uint32_t, uint64_t, uint64_t size, frpc::MemMapping& out) override;
    void Unmap(const frpc::MemMapping& mapping) override;

    static void ListenerThreadEntry(void* ctx);
    void ListenerMain();
    MmapSlot* FindMmapLocked(int32_t fd);
};

// ---- Engine (Device-wide GLINK + 64-slot Mux + CB25..CB37 allocator + AutoGuard) --------------------------------

class Engine final : public frpc::MuxOs, public frpc::Journal {
public:
    void Init() {
        KeInitializeSpinLock(&m_lock);
        KeInitializeSpinLock(&m_muxLock);
        KeInitializeGuardedMutex(&m_glinkLock);
        for (KEVENT& e : m_slotEvents) KeInitializeEvent(&e, SynchronizationEvent, FALSE);
        KeInitializeEvent(&m_glinkLost, NotificationEvent, FALSE);
        KeInitializeEvent(&m_stopEvent, NotificationEvent, FALSE);
        m_loaded = KeQueryInterruptTime();
        m_mux.Init(this, frpc::kDomainCdsp, frpc::kMuxSlots, csmmu::kStreams /* slots 0..12 reserved for listeners */);
        m_status.Version = EPICDSP_VERSION;
        m_status.DriverState = EpiCdspIdle;
    }

    void AutoStart() {
        const bool autoConnect = ReadParameter(L"AutoConnect", 0) == 1;
        const bool enableAutoGuard = autoConnect && (ReadParameter(L"EnableAutoGuard", 0) == 1);
        const epi::cdsp::AutoStartAction action = epi::cdsp::DecideAutoStart(
            autoConnect, enableAutoGuard, []() { return static_cast<uint32_t>(ReadParameter(L"AutoGuard", 0)); });
        switch (action) {
        case epi::cdsp::AutoStartAction::Skip:
            return;
        case epi::cdsp::AutoStartAction::BlockedByGuard: {
            KLOCK_QUEUE_HANDLE lock;
            KeAcquireInStackQueuedSpinLock(&m_lock, &lock);
            m_status.DriverState = EpiCdspAutoBlocked;
            m_status.AutoGuardTripped = 1;
            KeReleaseInStackQueuedSpinLock(&lock);
            Note("guard", "AutoGuard tripped; automatic CDSP connect skipped");
            return;
        }
        case epi::cdsp::AutoStartAction::StartGuarded:
            m_guardPending = true;
            break;
        case epi::cdsp::AutoStartAction::StartUnguarded:
            break;
        }
        (void)EnsureGlinkStarted(true);
    }

    bool Guarded() const { return m_guardPending || m_guardSet; }

    void HealthyTick() {
        const ULONGLONG since = m_connectedSince;
        if (m_guardSet && since && KeQueryInterruptTime() - since >= static_cast<ULONGLONG>(kHealthyMs) * 10000ull) {
            if (NT_SUCCESS(WriteParameter(L"AutoGuard", 0))) {
                m_guardSet = false;
                Note("guard", "cleared after healthy uptime");
            }
        }
    }

    void Shutdown() {
        KeSetEvent(&m_stopEvent, IO_NO_INCREMENT, FALSE);
        (void)m_mux.AbortAll(frpc::CallStatus::Stopped);
        KeAcquireGuardedMutex(&m_glinkLock);
        if (m_glinkStarted) {
            while (!NT_SUCCESS(m_client.Stop())) {
                LARGE_INTEGER t = AfterMs(500);
                KeDelayExecutionThread(KernelMode, FALSE, &t);
            }
            m_glinkStarted = false;
        }
        KeReleaseGuardedMutex(&m_glinkLock);
        if (m_guardSet) {
            (void)WriteParameter(L"AutoGuard", 0);
            m_guardSet = false;
        }
    }

    void ProbeSmmu(csmmu::Report* out) {
        SmmuIo io;
        csmmu::Inspect(io, *out);
        KLOCK_QUEUE_HANDLE lock;
        KeAcquireInStackQueuedSpinLock(&m_lock, &lock);
        m_status.Smmu = *out;
        KeReleaseInStackQueuedSpinLock(&lock);
    }

    void CopyStatus(EPICDSP_STATUS* out) {
        KLOCK_QUEUE_HANDLE lock;
        KeAcquireInStackQueuedSpinLock(&m_lock, &lock);
        *out = m_status;
        out->LogNext = m_logNext;
        KeReleaseInStackQueuedSpinLock(&lock);
        out->InFlightCalls = m_mux.InFlightCount();
        out->AbandonedCalls = m_mux.AbandonedCount();
    }

    void CopyLog(uint32_t first, EPICDSP_LOG* out) {
        KLOCK_QUEUE_HANDLE lock;
        KeAcquireInStackQueuedSpinLock(&m_lock, &lock);
        const uint32_t oldest = m_logNext > kJournalLines ? m_logNext - kJournalLines : 0u;
        if (first > m_logNext) first = m_logNext;
        if (first < oldest) {
            out->Lost = oldest - first;
            first = oldest;
        }
        for (; first < m_logNext && out->Count < EPICDSP_LOG_LINES; ++first) {
            out->Lines[out->Count++] = m_log[first % kJournalLines];
        }
        KeReleaseInStackQueuedSpinLock(&lock);
    }

    NTSTATUS EnsureGlinkStarted(bool automatic) {
        KeAcquireGuardedMutex(&m_glinkLock);
        if (m_glinkStarted) {
            KeReleaseGuardedMutex(&m_glinkLock);
            return STATUS_SUCCESS;
        }
        if (epi::cdsp::ShouldWriteAutoGuard(automatic, m_guardPending)) {
            NTSTATUS gst = STATUS_UNSUCCESSFUL;
            for (uint32_t i = 0; i < kGuardTries; ++i) {
                gst = WriteParameter(L"AutoGuard", 1);
                if (NT_SUCCESS(gst)) break;
                LARGE_INTEGER delay = AfterMs(kGuardRetryMs);
                KeDelayExecutionThread(KernelMode, FALSE, &delay);
            }
            if (!NT_SUCCESS(gst)) {
                (void)WriteParameter(L"AutoGuard", 0);
                m_guardPending = false;
                KeReleaseGuardedMutex(&m_glinkLock);
                Note("guard", "failed to flush AutoGuard; skipping auto connect");
                return gst;
            }
            m_guardSet = true;
            m_guardPending = false;
            Note("guard", "AutoGuard set on disk");
        }

        csmmu::Report rep = {};
        ProbeSmmu(&rep);
        if (!csmmu::ChooseStream(rep)) {
            KLOCK_QUEUE_HANDLE lock;
            KeAcquireInStackQueuedSpinLock(&m_lock, &lock);
            m_status.DriverState = EpiCdspSmmuRefused;
            KeReleaseInStackQueuedSpinLock(&lock);
            KeReleaseGuardedMutex(&m_glinkLock);
            Note("smmu", "all CDSP context banks refused");
            return STATUS_DEVICE_NOT_READY;
        }

        EPI_GLINK_CLIENT_CONFIG cfg = {};
        cfg.Edge = epi::cdsp::kActiveCdspSocProfile.glinkEdge;
        cfg.Channel = epi::cdsp::kActiveCdspSocProfile.glinkChannel;
        cfg.IntentCount = 32;
        cfg.IntentSize = 64;
        cfg.Ctx = this;
        cfg.OnReceive = OnGlinkReceive;
        cfg.OnState = OnGlinkState;
        cfg.OnLost = OnGlinkLost;

        const NTSTATUS st = m_client.Start(&cfg);
        KLOCK_QUEUE_HANDLE lock;
        KeAcquireInStackQueuedSpinLock(&m_lock, &lock);
        m_status.LastNtStatus = static_cast<int32_t>(st);
        if (NT_SUCCESS(st)) {
            m_glinkStarted = true;
            m_status.DriverState = EpiCdspWaitingChannel;
        }
        KeReleaseInStackQueuedSpinLock(&lock);
        KeReleaseGuardedMutex(&m_glinkLock);
        return st;
    }

    NTSTATUS WaitGlinkConnected(uint32_t timeoutMs) {
        const NTSTATUS st = EnsureGlinkStarted(false);
        if (!NT_SUCCESS(st)) return st;
        return m_client.WaitConnected(timeoutMs ? timeoutMs : kDefaultTimeoutMs);
    }

    NTSTATUS AcquireCb(uint32_t& outIndex, csmmu::Stream& outStream, uint32_t& outClientId) {
        csmmu::Report rep = {};
        ProbeSmmu(&rep);

        KLOCK_QUEUE_HANDLE lock;
        KeAcquireInStackQueuedSpinLock(&m_lock, &lock);
        uint32_t idx = 0;
        const csmmu::Stream* chosen = csmmu::ChooseStream(rep, m_status.UsedCbMask, &idx);
        if (!chosen) {
            KeReleaseInStackQueuedSpinLock(&lock);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        m_status.UsedCbMask |= (1u << idx);
        ++m_status.ActiveSessions;
        outIndex = idx;
        outStream = *chosen;
        outClientId = 0x43440000u | (++m_nextClientSeq & 0xFFFFu);
        KeReleaseInStackQueuedSpinLock(&lock);
        return STATUS_SUCCESS;
    }

    void ReleaseCb(uint32_t cbIndex) {
        KLOCK_QUEUE_HANDLE lock;
        KeAcquireInStackQueuedSpinLock(&m_lock, &lock);
        if (cbIndex < csmmu::kStreams) m_status.UsedCbMask &= ~(1u << cbIndex);
        if (m_status.ActiveSessions) --m_status.ActiveSessions;
        KeReleaseInStackQueuedSpinLock(&lock);
    }

    void AddInvokeStat() {
        KLOCK_QUEUE_HANDLE lock;
        KeAcquireInStackQueuedSpinLock(&m_lock, &lock);
        ++m_status.TotalInvokes;
        KeReleaseInStackQueuedSpinLock(&lock);
    }

    void AddReverseRequestStat() {
        KLOCK_QUEUE_HANDLE lock;
        KeAcquireInStackQueuedSpinLock(&m_lock, &lock);
        ++m_status.ReverseRequests;
        KeReleaseInStackQueuedSpinLock(&lock);
    }

    void AdjustAppsMemStat(int64_t deltaBytes, int32_t deltaAllocs) {
        KLOCK_QUEUE_HANDLE lock;
        KeAcquireInStackQueuedSpinLock(&m_lock, &lock);
        m_status.AppsMemBytes = static_cast<uint64_t>(static_cast<int64_t>(m_status.AppsMemBytes) + deltaBytes);
        m_status.AppsMemAllocs = static_cast<uint32_t>(static_cast<int32_t>(m_status.AppsMemAllocs) + deltaAllocs);
        KeReleaseInStackQueuedSpinLock(&lock);
    }

    frpc::Mux& Mux() { return m_mux; }

    // frpc::MuxOs
    bool Send(const void* data, uint32_t size) override {
        const NTSTATUS st = m_client.Send(data, size);
        return NT_SUCCESS(st);
    }
    frpc::Wait WaitSlot(uint32_t slot, uint32_t timeoutMs, bool interruptible) override {
        void* objs[3] = {&m_slotEvents[slot], &m_glinkLost, &m_stopEvent};
        KWAIT_BLOCK blocks[3];
        LARGE_INTEGER due = AfterMs(timeoutMs);
        const NTSTATUS st = KeWaitForMultipleObjects(interruptible ? 3 : 2, objs, WaitAny, Executive, KernelMode, FALSE,
                                                     timeoutMs == frpc::kForever ? nullptr : &due, blocks);
        switch (st) {
        case STATUS_WAIT_0: return frpc::Wait::Signalled;
        case STATUS_WAIT_1: return frpc::Wait::Lost;
        case STATUS_WAIT_2: return frpc::Wait::Stopped;
        default: return frpc::Wait::Timeout;
        }
    }
    void SignalSlot(uint32_t slot) override {
        if (slot < frpc::kMuxSlots) KeSetEvent(&m_slotEvents[slot], IO_NO_INCREMENT, FALSE);
    }
    void ResetSlot(uint32_t slot) override {
        if (slot < frpc::kMuxSlots) KeClearEvent(&m_slotEvents[slot]);
    }
    void Lock() override { KeAcquireSpinLock(&m_muxLock, &m_muxIrql); }
    void Unlock() override { KeReleaseSpinLock(&m_muxLock, m_muxIrql); }
    void Barrier() override { __dsb(_ARM64_BARRIER_SY); }

    // frpc::Journal
    void Record(const frpc::Operation& op) override {
        KLOCK_QUEUE_HANDLE lock;
        KeAcquireInStackQueuedSpinLock(&m_lock, &lock);
        EPICDSP_LOG_LINE& line = m_log[m_logNext % kJournalLines];
        line = {};
        line.Number = m_logNext++;
        line.TimeMs = static_cast<uint32_t>((KeQueryInterruptTime() - m_loaded) / 10000ull);
        line.Result = op.result;
        line.Value = op.value;
        for (ULONG i = 0; i < sizeof(line.Name) - 1 && op.name && op.name[i]; ++i) line.Name[i] = op.name[i];
        for (ULONG i = 0; i < sizeof(line.Path) - 1 && op.path && i < op.pathLength; ++i) {
            line.Path[i] = (op.path[i] >= 0x20 && op.path[i] < 0x7F) ? op.path[i] : '?';
        }
        KeReleaseInStackQueuedSpinLock(&lock);
    }

    void Note(const char* name, const char* text, int32_t result = 0, uint32_t val = 0) {
        Record({name, text, text ? static_cast<uint32_t>(strlen(text)) : 0u, result, val});
    }

private:
    static void OnGlinkReceive(void* ctx, const void* data, size_t size) {
        auto* self = static_cast<Engine*>(ctx);
        frpc::Reply r = {};
        if (frpc::ParseReply(data, size, r)) (void)self->m_mux.OnReply(r);
    }

    static void OnGlinkState(void* ctx, BOOLEAN connected) {
        auto* self = static_cast<Engine*>(ctx);
        if (connected) {
            KeClearEvent(&self->m_glinkLost);
            self->m_connectedSince = KeQueryInterruptTime();
        } else {
            self->m_connectedSince = 0;
            KeSetEvent(&self->m_glinkLost, IO_NO_INCREMENT, FALSE);
            (void)self->m_mux.AbortAll(frpc::CallStatus::Lost);
        }
        KLOCK_QUEUE_HANDLE lock;
        KeAcquireInStackQueuedSpinLock(&self->m_lock, &lock);
        self->m_status.GlinkConnected = connected ? 1u : 0u;
        self->m_status.DriverState = connected ? EpiCdspConnected : EpiCdspWaitingChannel;
        KeReleaseInStackQueuedSpinLock(&lock);
        self->Note("glink", connected ? "cdsp connected" : "cdsp disconnected");
    }

    static void OnGlinkLost(void* ctx) {
        auto* self = static_cast<Engine*>(ctx);
        KeSetEvent(&self->m_glinkLost, IO_NO_INCREMENT, FALSE);
        (void)self->m_mux.AbortAll(frpc::CallStatus::Lost);
        self->Note("glink", "cdsp link lost / SSR");
    }

    KSPIN_LOCK m_lock = {};
    KSPIN_LOCK m_muxLock = {};
    KIRQL m_muxIrql = PASSIVE_LEVEL;
    KGUARDED_MUTEX m_glinkLock = {};
    bool m_glinkStarted = false;
    volatile bool m_guardPending = false;
    volatile bool m_guardSet = false;
    volatile ULONGLONG m_connectedSince = 0;
    ULONGLONG m_loaded = 0;
    uint32_t m_nextClientSeq = 0;

    EPICDSP_STATUS m_status = {};
    EPICDSP_LOG_LINE m_log[kJournalLines] = {};
    uint32_t m_logNext = 0;

    KEVENT m_slotEvents[frpc::kMuxSlots] = {};
    KEVENT m_glinkLost = {};
    KEVENT m_stopEvent = {};

    EpiGlinkClient m_client = {};
    frpc::Mux m_mux;
};

// ---- Session methods --------------------------------------------------------------------------------------------

int32_t Session::Map(int32_t, uint32_t, uint32_t rflags, uint64_t vin, uint64_t size, frpc::MemMapping& out) {
    if (!owner) return static_cast<int32_t>(frpc::kAeeBadParm);
    auto* holder = static_cast<DmaBuf*>(ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(DmaBuf), kTag));
    if (!holder) return static_cast<int32_t>(frpc::kAeeNoMemory);
    *holder = DmaBuf{};
    const NTSTATUS st = AllocDmaBuf(size, sid, usingVcm ? &vcm : nullptr, *holder);
    if (!NT_SUCCESS(st)) {
        ExFreePoolWithTag(holder, kTag);
        return static_cast<int32_t>(frpc::kAeeNoMemory);
    }

    // Map the host DMA buffer into this user-PD's Hexagon virtual address space via FASTRPC_RMID_INIT_MMAP (4).
    DmaBuf callBuf = {};
    if (!NT_SUCCESS(AllocDmaBuf(frpc::kPage * 2u, sid, usingVcm ? &vcm : nullptr, callBuf))) {
        FreeDmaBuf(usingVcm ? &vcm : nullptr, *holder);
        ExFreePoolWithTag(holder, kTag);
        return static_cast<int32_t>(frpc::kAeeNoMemory);
    }
    const frpc::Block b = {callBuf.va, static_cast<uint32_t>(callBuf.size)};
    const frpc::PhysPage page = {holder->devAddr, holder->size};
    const frpc::InitMmapIn mi = {static_cast<int32_t>(clientId), rflags, vin, static_cast<int32_t>(sizeof(page)), 0u};
    frpc::InitMmapOut mo = {};
    const frpc::InArg argsIn[] = {{&mi, sizeof(mi)}, {&page, sizeof(page)}};
    const frpc::OutArg argsOut[] = {{&mo, sizeof(mo)}};
    int32_t dspRes = 0;
    const frpc::CallStatus cst = owner->Mux().Call(0u, 1u, frpc::kHandleProcessGroup, frpc::kRmidInitMmap, argsIn, 2u, argsOut, 1u,
                                                   callBuf.devAddr, kDefaultTimeoutMs, true, dspRes, frpc::kAnySlot, &b);
    FreeDmaBuf(usingVcm ? &vcm : nullptr, callBuf);

    if (cst != frpc::CallStatus::Ok || dspRes != 0 || !mo.vaddr) {
        owner->Note("apps_mem", "INIT_MMAP failed", dspRes ? dspRes : static_cast<int32_t>(cst), rflags);
        FreeDmaBuf(usingVcm ? &vcm : nullptr, *holder);
        ExFreePoolWithTag(holder, kTag);
        return dspRes ? dspRes : static_cast<int32_t>(frpc::kAeeNoMemory);
    }

    out.hostCookie = reinterpret_cast<uint64_t>(holder);
    out.vapps = holder->devAddr;
    out.vadsp = mo.vaddr;
    out.size = holder->size;
    owner->AdjustAppsMemStat(static_cast<int64_t>(holder->size), 1);
    owner->Note("apps_mem", "INIT_MMAP ok", 0, static_cast<uint32_t>(mo.vaddr));
    return 0;
}

void Session::Unmap(const frpc::MemMapping& mapping) {
    auto* holder = reinterpret_cast<DmaBuf*>(mapping.hostCookie);
    if (!holder) return;
    const uint64_t sz = holder->size;
    if (attached && owner && mapping.vadsp) {
        DmaBuf callBuf = {};
        if (NT_SUCCESS(AllocDmaBuf(frpc::kPage * 2u, sid, usingVcm ? &vcm : nullptr, callBuf))) {
            const frpc::Block b = {callBuf.va, static_cast<uint32_t>(callBuf.size)};
            const frpc::InitMunmapIn ui = {static_cast<int32_t>(clientId), 0u, mapping.vadsp, sz};
            const frpc::InArg argsIn[] = {{&ui, sizeof(ui)}};
            int32_t ignored = 0;
            (void)owner->Mux().Call(0u, 1u, frpc::kHandleProcessGroup, frpc::kRmidInitMunmap, argsIn, 1u, nullptr, 0u, callBuf.devAddr,
                                    kReleaseTimeoutMs, true, ignored, frpc::kAnySlot, &b);
            FreeDmaBuf(usingVcm ? &vcm : nullptr, callBuf);
        }
    }
    FreeDmaBuf(usingVcm ? &vcm : nullptr, *holder);
    ExFreePoolWithTag(holder, kTag);
    if (owner) owner->AdjustAppsMemStat(-static_cast<int64_t>(sz), -1);
}

MmapSlot* Session::FindMmapLocked(int32_t fd) {
    if (fd <= 0) return nullptr;
    for (MmapSlot& s : mmaps) {
        if (s.used && s.fd == fd) return &s;
    }
    return nullptr;
}

void Session::ListenerThreadEntry(void* ctx) {
    auto* self = static_cast<Session*>(ctx);
    self->ListenerMain();
    InterlockedExchange(&self->listenerRunning, 0);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

void Session::ListenerMain() {
    const frpc::Block block = {listenerBlock.va, static_cast<uint32_t>(listenerBlock.size)};

    // 1. remotectl_open("adsp_default_listener") — shared listener module name across ADSP/SDSP/CDSP
    char errText[64] = {};
    const struct {
        uint32_t nameSize;
        uint32_t errSize;
    } openSizes = {static_cast<uint32_t>(strlen(epi::cdsp::kActiveCdspSocProfile.defaultListenerName) + 1u), sizeof(errText)};
    struct {
        uint32_t handle;
        int32_t err;
    } opened = {};
    const frpc::InArg openIn[] = {{&openSizes, sizeof(openSizes)},
                                  {epi::cdsp::kActiveCdspSocProfile.defaultListenerName, openSizes.nameSize}};
    const frpc::OutArg openOut[] = {{&opened, sizeof(opened)}, {errText, sizeof(errText)}};
    int32_t dspRes = 0;

    frpc::CallStatus cst = owner->Mux().Call(clientId, 1u, frpc::kHandleRemotectl, frpc::kRemotectlOpen, openIn, 2u, openOut, 2u,
                                             listenerBlock.devAddr, 5000u, true, dspRes, cbIndex, &block);
    if (cst != frpc::CallStatus::Ok || dspRes != 0 || opened.err != 0) {
        owner->Note("listener", "open adsp_default_listener failed", dspRes ? dspRes : opened.err);
        KeSetEvent(&listenerReady, IO_NO_INCREMENT, FALSE);
        return;
    }

    // 2. listener init2 (handle 3, method 3)
    cst = owner->Mux().Call(clientId, 1u, frpc::kHandleListener, frpc::kListenerInit2, nullptr, 0u, nullptr, 0u, listenerBlock.devAddr,
                            5000u, true, dspRes, cbIndex, &block);
    if (cst != frpc::CallStatus::Ok || dspRes != 0) {
        owner->Note("listener", "init2 failed", dspRes);
        KeSetEvent(&listenerReady, IO_NO_INCREMENT, FALSE);
        return;
    }

    // 3. adsp_default_listener register (handle = opened.handle, method 0)
    cst = owner->Mux().Call(clientId, 1u, opened.handle, frpc::kDefaultListenerRegister, nullptr, 0u, nullptr, 0u, listenerBlock.devAddr,
                            5000u, true, dspRes, cbIndex, &block);
    if (cst != frpc::CallStatus::Ok || dspRes != 0) {
        owner->Note("listener", "register failed", dspRes);
        KeSetEvent(&listenerReady, IO_NO_INCREMENT, FALSE);
        return;
    }

    InterlockedExchange(&listenerRegistered, 1);
    KeSetEvent(&listenerReady, IO_NO_INCREMENT, FALSE);
    owner->Note("listener", "adsp_default_listener active", 0, sid);

    // 4. Reverse-tunnel next2 loop
    struct {
        uint32_t context;
        int32_t result;
        uint32_t replySize;
        uint32_t requestSize;
    } to = {0u, -1, 0u, kRequestBufSize};
    struct {
        uint32_t context;
        uint32_t handle;
        uint32_t scalars;
        uint32_t needed;
    } from = {};
    uint32_t replySize = 0;

    while (!KeReadStateEvent(&stopEvent)) {
        to.replySize = to.result ? 0u : replySize;
        const frpc::InArg in[] = {{&to, sizeof(to)}, {tunnelRep, to.replySize}};
        const frpc::OutArg out[] = {{&from, sizeof(from)}, {tunnelReq, kRequestBufSize}};
        cst = owner->Mux().Call(clientId, 1u, frpc::kHandleListener, frpc::kListenerNext2, in, 2u, out, 2u, listenerBlock.devAddr,
                                frpc::kForever, true, dspRes, cbIndex, &block);
        if (cst != frpc::CallStatus::Ok || dspRes != 0 || KeReadStateEvent(&stopEvent)) break;

        replySize = 0;
        to.context = from.context;
        if (from.needed > kRequestBufSize) {
            to.result = static_cast<int32_t>(frpc::kAeeNoMemory);
        } else {
            frpc::TunnelCall call;
            frpc::OutArg outArgs[frpc::kMaxTunnelBufs];
            if (!frpc::UnpackTunnelCall(tunnelReq, from.needed, from.scalars, call)) {
                to.result = static_cast<int32_t>(frpc::kAeeBadParm);
            } else if (!frpc::PrepareTunnelReply(call, tunnelRep, kReplyBufSize, outArgs, replySize)) {
                to.result = static_cast<int32_t>(frpc::kAeeNoMemory);
            } else {
                to.result = appsServer.Invoke(from.handle, from.scalars, call, outArgs);
            }
        }
        owner->AddReverseRequestStat();
    }
}

NTSTATUS OpenFirmwareFolder(epi::cdsp::driver::KernelFiles& files, const char** openedNote) {
    NTSTATUS st = files.OpenRoot(kPrimaryFwFolder);
    if (NT_SUCCESS(st)) {
        if (openedNote) *openedNote = "opened \\SystemRoot\\System32\\drivers\\Firmware\\EpiCdsp";
        return st;
    }
    if (st == STATUS_OBJECT_NAME_NOT_FOUND || st == STATUS_OBJECT_PATH_NOT_FOUND) {
        const NTSTATUS legacy = files.OpenRoot(kLegacyFwFolder);
        if (NT_SUCCESS(legacy)) {
            if (openedNote) *openedNote = "opened legacy C:\\ProgramData\\spacewar-cdsp";
            return legacy;
        }
        if (legacy != STATUS_OBJECT_NAME_NOT_FOUND && legacy != STATUS_OBJECT_PATH_NOT_FOUND) {
            return legacy;
        }
    }
    return st;
}

NTSTATUS StartSessionListener(Session* s) {
    const char* folderNote = nullptr;
    if (NT_SUCCESS(OpenFirmwareFolder(s->files, &folderNote))) {
        s->owner->Note("files", folderNote);
    }
    s->appsMem.Init(s);
    s->appsServer.Init(&s->files, &s->appsMem, s->owner);

    NTSTATUS st = AllocDmaBuf(kListenerCallBlock, s->sid, s->usingVcm ? &s->vcm : nullptr, s->listenerBlock);
    if (!NT_SUCCESS(st)) return st;

    s->tunnelReq = static_cast<UCHAR*>(ExAllocatePool2(POOL_FLAG_NON_PAGED, kRequestBufSize + kReplyBufSize, kTag));
    if (!s->tunnelReq) {
        FreeDmaBuf(s->usingVcm ? &s->vcm : nullptr, s->listenerBlock);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    s->tunnelRep = s->tunnelReq + kRequestBufSize;
    KeInitializeEvent(&s->stopEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&s->listenerReady, NotificationEvent, FALSE);
    InterlockedExchange(&s->listenerRegistered, 0);

    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, nullptr, OBJ_KERNEL_HANDLE, nullptr, nullptr);
    HANDLE hThread = nullptr;
    InterlockedExchange(&s->listenerRunning, 1);
    st = PsCreateSystemThread(&hThread, THREAD_ALL_ACCESS, &oa, nullptr, nullptr, Session::ListenerThreadEntry, s);
    if (!NT_SUCCESS(st)) {
        InterlockedExchange(&s->listenerRunning, 0);
        ExFreePoolWithTag(s->tunnelReq, kTag);
        s->tunnelReq = s->tunnelRep = nullptr;
        FreeDmaBuf(s->usingVcm ? &s->vcm : nullptr, s->listenerBlock);
        return st;
    }
    (void)ObReferenceObjectByHandle(hThread, SYNCHRONIZE, *PsThreadType, KernelMode, &s->listenerThread, nullptr);
    ZwClose(hThread);

    // Wait briefly for adsp_default_listener open + init2 + register before returning to user mode
    // so an immediate remotectl_open("file:///...") cannot race ahead of listener registration.
    LARGE_INTEGER readyWait = AfterMs(5000);
    (void)KeWaitForSingleObject(&s->listenerReady, Executive, KernelMode, FALSE, &readyWait);
    return InterlockedCompareExchange(&s->listenerRegistered, 0, 0) ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}

void CleanupSession(Session* s) {
    if (!s) return;
    Engine* eng = s->owner;
    if (s->listenerThread) KeSetEvent(&s->stopEvent, IO_NO_INCREMENT, FALSE);

    // Send FASTRPC_RMID_INIT_RELEASE (1) to DSP if attached/created.
    if (s->attached && eng) {
        DmaBuf relBuf = {};
        if (NT_SUCCESS(AllocDmaBuf(frpc::kPage * 2u, s->sid, s->usingVcm ? &s->vcm : nullptr, relBuf))) {
            const frpc::Block b = {relBuf.va, static_cast<uint32_t>(relBuf.size)};
            const frpc::InArg idArg = {&s->clientId, sizeof(s->clientId)};
            int32_t ignored = 0;
            (void)eng->Mux().Call(0u, 1u, frpc::kHandleProcessGroup, frpc::kRmidInitRelease, &idArg, 1u, nullptr, 0u, relBuf.devAddr,
                                  kReleaseTimeoutMs, false, ignored, frpc::kAnySlot, &b);
            FreeDmaBuf(s->usingVcm ? &s->vcm : nullptr, relBuf);
        }
        s->attached = false;
    }

    if (s->listenerThread) {
        (void)eng->Mux().DrainSlot(s->cbIndex, kReleaseTimeoutMs);
        LARGE_INTEGER wait = AfterMs(kReleaseTimeoutMs);
        if (KeWaitForSingleObject(s->listenerThread, Executive, KernelMode, FALSE, &wait) == STATUS_SUCCESS) {
            ObDereferenceObject(s->listenerThread);
            s->listenerThread = nullptr;
        } else {
            // Force-wake listener slot if DSP never answered release
            (void)eng->Mux().AbortAll(frpc::CallStatus::Stopped);
            (void)KeWaitForSingleObject(s->listenerThread, Executive, KernelMode, FALSE, nullptr);
            ObDereferenceObject(s->listenerThread);
            s->listenerThread = nullptr;
        }
    }

    s->appsServer.Reset();
    s->appsMem.ReleaseAll();
    s->files.CloseRoot();

    KeAcquireGuardedMutex(&s->mmapLock);
    for (MmapSlot& slot : s->mmaps) {
        if (!slot.used) continue;
        FreeDmaBuf(s->usingVcm ? &s->vcm : nullptr, slot.buf);
        slot = MmapSlot{};
    }
    KeReleaseGuardedMutex(&s->mmapLock);

    if (s->tunnelReq) {
        ExFreePoolWithTag(s->tunnelReq, kTag);
        s->tunnelReq = s->tunnelRep = nullptr;
    }
    FreeDmaBuf(s->usingVcm ? &s->vcm : nullptr, s->listenerBlock);
    FreeDmaBuf(s->usingVcm ? &s->vcm : nullptr, s->shell);
    FreeDmaBuf(s->usingVcm ? &s->vcm : nullptr, s->imem);

    if (s->usingVcm) {
        cvcm::Close(s->vcm);
        s->usingVcm = false;
    }
    if (eng) eng->ReleaseCb(s->cbIndex);
}

// ---- WDF contexts -----------------------------------------------------------------------------------------------

struct DeviceContext {
    Engine* Owner;
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DeviceContext, GetDeviceCtx)

struct FileContext {
    Session* Sess;
    KGUARDED_MUTEX Lock;
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(FileContext, GetFileCtx)

// ---- Session IOCTL handlers -------------------------------------------------------------------------------------

NTSTATUS HandleInitAttach(Engine* eng, FileContext* fctx, WDFREQUEST request, size_t& done) {
    EPICDSP_INIT_ATTACH_IN in = {};
    void* inBuf = nullptr;
    size_t inLen = 0;
    if (NT_SUCCESS(WdfRequestRetrieveInputBuffer(request, sizeof(in), &inBuf, &inLen)) && inLen >= sizeof(in)) {
        in = *static_cast<const EPICDSP_INIT_ATTACH_IN*>(inBuf);
    }
    void* outBuf = nullptr;
    NTSTATUS st = WdfRequestRetrieveOutputBuffer(request, sizeof(EPICDSP_INIT_ATTACH_OUT), &outBuf, nullptr);
    if (!NT_SUCCESS(st)) return st;
    auto* out = static_cast<EPICDSP_INIT_ATTACH_OUT*>(outBuf);
    RtlZeroMemory(out, sizeof(*out));

    KeAcquireGuardedMutex(&fctx->Lock);
    if (fctx->Sess) {
        KeReleaseGuardedMutex(&fctx->Lock);
        return STATUS_DEVICE_ALREADY_ATTACHED;
    }

    st = eng->WaitGlinkConnected(in.TimeoutMs ? in.TimeoutMs : kDefaultTimeoutMs);
    if (!NT_SUCCESS(st)) {
        KeReleaseGuardedMutex(&fctx->Lock);
        return st;
    }

    uint32_t cbIdx = 0, clientId = 0;
    csmmu::Stream stream = {};
    st = eng->AcquireCb(cbIdx, stream, clientId);
    if (!NT_SUCCESS(st)) {
        KeReleaseGuardedMutex(&fctx->Lock);
        return st;
    }

    void* mem = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(Session), kTag);
    if (!mem) {
        eng->ReleaseCb(cbIdx);
        KeReleaseGuardedMutex(&fctx->Lock);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Session* s = new (mem) Session;
    KeInitializeGuardedMutex(&s->mmapLock);
    s->owner = eng;
    s->cbIndex = cbIdx;
    s->bank = stream.bank;
    s->sid = stream.sid;
    s->clientId = clientId;
    s->smmuRef = stream;

    DmaBuf callBuf = {};
    st = AllocDmaBuf(frpc::kPage * 2u, s->sid, nullptr, callBuf);
    if (!NT_SUCCESS(st)) {
        CleanupSession(s);
        s->~Session();
        ExFreePoolWithTag(s, kTag);
        KeReleaseGuardedMutex(&fctx->Lock);
        return st;
    }

    const frpc::Block b = {callBuf.va, static_cast<uint32_t>(callBuf.size)};
    const frpc::InArg idArg = {&s->clientId, sizeof(s->clientId)};
    int32_t dspRes = 0;
    const frpc::CallStatus cst = eng->Mux().Call(0u, 1u, frpc::kHandleProcessGroup, frpc::kRmidInitAttach, &idArg, 1u, nullptr, 0u,
                                                 callBuf.devAddr, in.TimeoutMs ? in.TimeoutMs : kDefaultTimeoutMs, true, dspRes,
                                                 frpc::kAnySlot, &b);
    FreeDmaBuf(nullptr, callBuf);

    // Post-attach SMMU fault check
    csmmu::Report after = {};
    eng->ProbeSmmu(&after);
    const csmmu::Stream* afterStream = csmmu::FindStream(after, s->sid);
    if (cst != frpc::CallStatus::Ok || dspRes != 0 || !afterStream || csmmu::FaultChanged(s->smmuRef, *afterStream)) {
        out->DspResult = dspRes;
        CleanupSession(s);
        s->~Session();
        ExFreePoolWithTag(s, kTag);
        KeReleaseGuardedMutex(&fctx->Lock);
        done = sizeof(*out);
        return (cst == frpc::CallStatus::Ok && dspRes != 0) ? STATUS_UNSUCCESSFUL : STATUS_IO_DEVICE_ERROR;
    }

    s->attached = true;
    uint32_t listenerStarted = 0;
    if (!(in.Flags & EPICDSP_CREATE_NO_LISTENER)) {
        if (NT_SUCCESS(StartSessionListener(s))) listenerStarted = 1;
    }

    fctx->Sess = s;
    KeReleaseGuardedMutex(&fctx->Lock);

    out->ClientId = s->clientId;
    out->Sid = s->sid;
    out->Bank = s->bank;
    out->ListenerStarted = listenerStarted;
    out->DspResult = 0;
    done = sizeof(*out);
    eng->Note("attach", "CDSP root-PD attached", 0, s->sid);
    return STATUS_SUCCESS;
}

NTSTATUS LoadShellFromFolder(epi::cdsp::driver::KernelFiles& files, const char* shellName, uint32_t sid, cvcm::SessionVcm* vcm,
                             DmaBuf& outBuf, uint32_t& outFileLen) {
    outFileLen = 0;
    epi::cdsp::sandbox::Target t;
    if (epi::cdsp::sandbox::ResolveLibrary(shellName, static_cast<uint32_t>(strlen(shellName)), t) != 0 || !t.relative[0]) {
        return STATUS_OBJECT_NAME_INVALID;
    }
    void* fh = nullptr;
    if (files.Open(t.relative, frpc::OpenMode::Read, &fh) != 0) return STATUS_OBJECT_NAME_NOT_FOUND;
    uint64_t fsz = 0;
    if (files.Size(fh, &fsz) != 0 || !fsz || fsz > kMaxShellSize) {
        files.Close(fh);
        return STATUS_FILE_TOO_LARGE;
    }
    const NTSTATUS st = AllocDmaBuf(fsz, sid, vcm, outBuf);
    if (!NT_SUCCESS(st)) {
        files.Close(fh);
        return st;
    }
    uint64_t off = 0;
    while (off < fsz) {
        uint32_t got = 0;
        const uint32_t chunk = (fsz - off > 0x10000u) ? 0x10000u : static_cast<uint32_t>(fsz - off);
        if (files.Read(fh, off, outBuf.va + off, chunk, &got) != 0 || !got) {
            files.Close(fh);
            FreeDmaBuf(vcm, outBuf);
            return STATUS_IO_DEVICE_ERROR;
        }
        off += got;
    }
    files.Close(fh);
    outFileLen = static_cast<uint32_t>(fsz);
    return STATUS_SUCCESS;
}

NTSTATUS HandleInitCreate(Engine* eng, FileContext* fctx, WDFREQUEST request, size_t& done) {
    void* inBuf = nullptr;
    NTSTATUS st = WdfRequestRetrieveInputBuffer(request, sizeof(EPICDSP_INIT_CREATE_IN), &inBuf, nullptr);
    if (!NT_SUCCESS(st)) return st;
    const EPICDSP_INIT_CREATE_IN in = *static_cast<const EPICDSP_INIT_CREATE_IN*>(inBuf);

    void* outBuf = nullptr;
    st = WdfRequestRetrieveOutputBuffer(request, sizeof(EPICDSP_INIT_CREATE_OUT), &outBuf, nullptr);
    if (!NT_SUCCESS(st)) return st;
    auto* out = static_cast<EPICDSP_INIT_CREATE_OUT*>(outBuf);
    RtlZeroMemory(out, sizeof(*out));

    KeAcquireGuardedMutex(&fctx->Lock);
    if (fctx->Sess) {
        KeReleaseGuardedMutex(&fctx->Lock);
        return STATUS_DEVICE_ALREADY_ATTACHED;
    }

    st = eng->WaitGlinkConnected(in.TimeoutMs ? in.TimeoutMs : kDefaultTimeoutMs);
    if (!NT_SUCCESS(st)) {
        KeReleaseGuardedMutex(&fctx->Lock);
        return st;
    }

    uint32_t cbIdx = 0, clientId = 0;
    csmmu::Stream stream = {};
    st = eng->AcquireCb(cbIdx, stream, clientId);
    if (!NT_SUCCESS(st)) {
        KeReleaseGuardedMutex(&fctx->Lock);
        return st;
    }

    void* mem = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(Session), kTag);
    if (!mem) {
        eng->ReleaseCb(cbIdx);
        KeReleaseGuardedMutex(&fctx->Lock);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Session* s = new (mem) Session;
    KeInitializeGuardedMutex(&s->mmapLock);
    s->owner = eng;
    s->cbIndex = cbIdx;
    s->bank = stream.bank;
    s->sid = stream.sid;
    s->clientId = clientId;
    s->smmuRef = stream;

    if (in.Flags & EPICDSP_CREATE_USE_VCM) {
        // Guard: qcsmmu7325 VcmActivate on CDSP CB25..CB37 triggered a live BugCheck on SM7325;
        // Stage-0/1 bypass DMA (< 4 GiB contiguous + smmu_guard) is verified and safe.
        CleanupSession(s);
        s->~Session();
        ExFreePoolWithTag(s, kTag);
        KeReleaseGuardedMutex(&fctx->Lock);
        return STATUS_NOT_SUPPORTED;
    }

    const char* folderNote = nullptr;
    st = OpenFirmwareFolder(s->files, &folderNote);
    if (!NT_SUCCESS(st)) {
        CleanupSession(s);
        s->~Session();
        ExFreePoolWithTag(s, kTag);
        KeReleaseGuardedMutex(&fctx->Lock);
        eng->Note("create", "missing EpiCdsp and legacy C:\\ProgramData\\spacewar-cdsp", static_cast<int32_t>(st));
        return st;
    }
    eng->Note("files", folderNote);

    const bool isUnsigned = (in.Flags & EPICDSP_CREATE_UNSIGNED) != 0;
    char shellName[64] = {};
    if (in.ShellName[0]) {
        for (uint32_t i = 0; i < sizeof(shellName) - 1 && in.ShellName[i]; ++i) shellName[i] = in.ShellName[i];
    } else {
        const char* defShell = isUnsigned ? epi::cdsp::kActiveCdspSocProfile.defaultUnsignedShell
                                          : epi::cdsp::kActiveCdspSocProfile.defaultSignedShell;
        RtlCopyMemory(shellName, defShell, strlen(defShell) + 1);
    }

    uint32_t shellLen = 0;
    st = LoadShellFromFolder(s->files, shellName, s->sid, s->usingVcm ? &s->vcm : nullptr, s->shell, shellLen);
    if (!NT_SUCCESS(st)) {
        CleanupSession(s);
        s->~Session();
        ExFreePoolWithTag(s, kTag);
        KeReleaseGuardedMutex(&fctx->Lock);
        eng->Note("create", shellName, static_cast<int32_t>(st));
        return st;
    }

    uint32_t imemReq = in.ImemSize ? in.ImemSize : kDefaultImemSize;
    const uint32_t minImem = frpc::AlignUp(shellLen * 4u, 0x100000u);
    if (imemReq < minImem) imemReq = minImem;
    if (imemReq > kMaxImemSize) imemReq = kMaxImemSize;
    imemReq = frpc::AlignUp(imemReq, frpc::kPage);

    st = AllocDmaBuf(imemReq, s->sid, s->usingVcm ? &s->vcm : nullptr, s->imem);
    if (!NT_SUCCESS(st)) {
        CleanupSession(s);
        s->~Session();
        ExFreePoolWithTag(s, kTag);
        KeReleaseGuardedMutex(&fctx->Lock);
        return st;
    }

    char procName[64] = {};
    if (in.ProcName[0]) {
        for (uint32_t i = 0; i < sizeof(procName) - 1 && in.ProcName[i]; ++i) procName[i] = in.ProcName[i];
    } else {
        RtlCopyMemory(procName, "epicdsp", 8);
    }
    const uint32_t procLenWithNul = static_cast<uint32_t>(strlen(procName) + 1);

    frpc::InitCreateCall ic;
    const uint32_t attrs = isUnsigned ? frpc::kModeUnsignedModule : 0u;
    if (!frpc::BuildInitCreate(static_cast<int32_t>(s->clientId), procName, procLenWithNul, s->shell.devAddr, shellLen, s->imem.devAddr,
                               s->imem.size, attrs, in.SigLen, (in.Flags & EPICDSP_CREATE_SIX_ATTR_ARGS) != 0, ic)) {
        CleanupSession(s);
        s->~Session();
        ExFreePoolWithTag(s, kTag);
        KeReleaseGuardedMutex(&fctx->Lock);
        return STATUS_INVALID_PARAMETER;
    }

    DmaBuf callBuf = {};
    st = AllocDmaBuf(frpc::kPage * 2u, s->sid, s->usingVcm ? &s->vcm : nullptr, callBuf);
    if (!NT_SUCCESS(st)) {
        CleanupSession(s);
        s->~Session();
        ExFreePoolWithTag(s, kTag);
        KeReleaseGuardedMutex(&fctx->Lock);
        return st;
    }

    const frpc::Block b = {callBuf.va, static_cast<uint32_t>(callBuf.size)};
    int32_t dspRes = 0;
    const frpc::CallStatus cst = eng->Mux().InvokeEx(0u, 1u, frpc::kHandleProcessGroup, ic.scalars, ic.args, ic.argCount, callBuf.devAddr,
                                                     in.TimeoutMs ? in.TimeoutMs : kDefaultTimeoutMs, true, dspRes, frpc::kAnySlot, &b);
    FreeDmaBuf(s->usingVcm ? &s->vcm : nullptr, callBuf);

    // Check CB FSR for faults after INIT_CREATE
    csmmu::Stream afterBank = {};
    SmmuIo io;
    const bool bankOk = csmmu::ReadBank(io, s->bank, afterBank) && (afterBank.fsr & csmmu::kFaultBits) == 0;
    if (cst != frpc::CallStatus::Ok || dspRes != 0 || !bankOk) {
        out->DspResult = dspRes;
        CleanupSession(s);
        s->~Session();
        ExFreePoolWithTag(s, kTag);
        KeReleaseGuardedMutex(&fctx->Lock);
        done = sizeof(*out);
        eng->Note("create", isUnsigned ? "INIT_CREATE_ATTR failed" : "INIT_CREATE failed", dspRes);
        return STATUS_UNSUCCESSFUL;
    }

    s->attached = true;
    s->isUserPd = true;
    uint32_t listenerStarted = 0;
    if (!(in.Flags & EPICDSP_CREATE_NO_LISTENER)) {
        if (NT_SUCCESS(StartSessionListener(s))) listenerStarted = 1;
    }

    fctx->Sess = s;
    KeReleaseGuardedMutex(&fctx->Lock);

    out->ClientId = s->clientId;
    out->Sid = s->sid;
    out->Bank = s->bank;
    out->UsingVcm = s->usingVcm ? 1u : 0u;
    out->ImemDevAddr = s->imem.devAddr;
    out->ImemSize = s->imem.size;
    out->ShellSize = shellLen;
    out->ListenerStarted = listenerStarted;
    out->DspResult = 0;
    done = sizeof(*out);
    eng->Note("create", isUnsigned ? "unsigned user-PD created" : "signed user-PD created", 0, s->sid);
    return STATUS_SUCCESS;
}

NTSTATUS HandleInvoke(Engine* eng, FileContext* fctx, WDFREQUEST request, size_t& done) {
    void* buf = nullptr;
    NTSTATUS st = WdfRequestRetrieveInputBuffer(request, sizeof(EPICDSP_INVOKE_REQ), &buf, nullptr);
    if (!NT_SUCCESS(st)) return st;
    void* outBuf = nullptr;
    st = WdfRequestRetrieveOutputBuffer(request, sizeof(EPICDSP_INVOKE_REQ), &outBuf, nullptr);
    if (!NT_SUCCESS(st)) return st;

    auto* req = static_cast<EPICDSP_INVOKE_REQ*>(outBuf);
    Session* s = fctx->Sess;
    if (!s || !s->attached) return STATUS_INVALID_DEVICE_STATE;

    const uint32_t total = frpc::ScalarsTotal(req->Scalars);
    const uint32_t nIn = frpc::ScalarsIn(req->Scalars);
    const uint32_t nOut = frpc::ScalarsOut(req->Scalars);
    if (req->ArgCount != total || total > frpc::kMaxCallArgs) return STATUS_INVALID_PARAMETER;

    LockedInvokeCtx* lctx = GetInvokeCtx(request);
    frpc::CallArg callArgs[frpc::kMaxCallArgs] = {};
    frpc::PhysPage extPages[frpc::kMaxCallArgs] = {};
    DmaBuf bounceBufs[frpc::kMaxCallArgs] = {};

    st = STATUS_SUCCESS;
    for (uint32_t i = 0; i < total; ++i) {
        const EPICDSP_INVOKE_ARG& ia = req->Args[i];
        const bool isOut = (i >= nIn && i < nIn + nOut);
        const bool isHandle = (i >= nIn + nOut);
        callArgs[i].size = ia.Length;
        callArgs[i].isOutput = isOut;
        callArgs[i].isHandle = isHandle;

        if (isHandle) {
            callArgs[i].handleFd = ia.Fd;
            if (ia.Fd > 0) {
                KeAcquireGuardedMutex(&s->mmapLock);
                MmapSlot* ms = s->FindMmapLocked(ia.Fd);
                if (ms && ia.Offset <= ms->buf.size && ia.Length <= ms->buf.size - ia.Offset) {
                    extPages[i] = {ms->buf.devAddr + (ia.Offset & ~(frpc::kPage - 1u)),
                                   frpc::AlignUp64((ia.Offset & (frpc::kPage - 1u)) + ia.Length, frpc::kPage)};
                    callArgs[i].external = true;
                    callArgs[i].pages = &extPages[i];
                    callArgs[i].pageCount = 1u;
                    callArgs[i].pageOffset = ia.Offset & (frpc::kPage - 1u);
                }
                KeReleaseGuardedMutex(&s->mmapLock);
            }
            continue;
        }

        if (!ia.Length) continue;

        if (ia.Fd > 0) {
            KeAcquireGuardedMutex(&s->mmapLock);
            MmapSlot* ms = s->FindMmapLocked(ia.Fd);
            if (!ms || ia.Offset > ms->buf.size || ia.Length > ms->buf.size - ia.Offset) {
                KeReleaseGuardedMutex(&s->mmapLock);
                st = STATUS_INVALID_PARAMETER;
                break;
            }
            const uint32_t pageOff = ia.Offset & (frpc::kPage - 1u);
            extPages[i] = {ms->buf.devAddr + (ia.Offset - pageOff), frpc::AlignUp64(pageOff + ia.Length, frpc::kPage)};
            KeReleaseGuardedMutex(&s->mmapLock);
            callArgs[i].external = true;
            callArgs[i].pages = &extPages[i];
            callArgs[i].pageCount = 1u;
            callArgs[i].pageOffset = pageOff;
            continue;
        }

        // User VA buffer: already locked into MDL by EvtIoInCallerContext.
        if (i >= lctx->count || !lctx->mdls[i]) {
            st = STATUS_INVALID_USER_BUFFER;
            break;
        }
        void* sysVa = MmGetSystemAddressForMdlSafe(lctx->mdls[i], NormalPagePriority | MdlMappingNoExecute);
        if (!sysVa) {
            st = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }

        // Small buffers (<= 4 KiB) go inline into the metadata block; larger buffers get a CB-mapped bounce buffer.
        if (ia.Length <= frpc::kPage) {
            if (isOut) {
                callArgs[i].outData = sysVa;
            } else {
                callArgs[i].inData = sysVa;
            }
        } else {
            st = AllocDmaBuf(ia.Length, s->sid, s->usingVcm ? &s->vcm : nullptr, bounceBufs[i]);
            if (!NT_SUCCESS(st)) break;
            if (!isOut) RtlCopyMemory(bounceBufs[i].va, sysVa, ia.Length);
            extPages[i] = {bounceBufs[i].devAddr, bounceBufs[i].size};
            callArgs[i].external = true;
            callArgs[i].pages = &extPages[i];
            callArgs[i].pageCount = 1u;
            callArgs[i].pageOffset = 0u;
        }
    }

    if (NT_SUCCESS(st)) {
        // Metadata block sized for 64 args + up to 64 inline 4 KiB buffers
        const uint32_t metaBlockSize = frpc::AlignUp(frpc::MetaSize(total, total) + total * (frpc::kPage + frpc::kArgAlign), frpc::kPage);
        DmaBuf metaBuf = {};
        st = AllocDmaBuf(metaBlockSize, s->sid, s->usingVcm ? &s->vcm : nullptr, metaBuf);
        if (NT_SUCCESS(st)) {
            const frpc::Block b = {metaBuf.va, static_cast<uint32_t>(metaBuf.size)};
            int32_t dspRes = 0;
            const uint32_t tid = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(PsGetCurrentThreadId()));
            const frpc::CallStatus cst = eng->Mux().InvokeEx(s->clientId, tid, req->Handle, req->Scalars, callArgs, total, metaBuf.devAddr,
                                                             req->TimeoutMs ? req->TimeoutMs : kDefaultTimeoutMs, true, dspRes,
                                                             frpc::kAnySlot, &b);
            req->CallStatus = static_cast<uint32_t>(cst);
            req->DspResult = dspRes;
            if (cst == frpc::CallStatus::Ok) {
                // Copy back large external output bounce buffers to locked user MDLs
                for (uint32_t i = nIn; i < nIn + nOut; ++i) {
                    if (bounceBufs[i].va && lctx->mdls[i]) {
                        void* sysVa = MmGetSystemAddressForMdlSafe(lctx->mdls[i], NormalPagePriority | MdlMappingNoExecute);
                        if (sysVa) RtlCopyMemory(sysVa, bounceBufs[i].va, req->Args[i].Length);
                    }
                }
                eng->AddInvokeStat();
            } else {
                st = (cst == frpc::CallStatus::Timeout) ? STATUS_IO_TIMEOUT : STATUS_UNSUCCESSFUL;
            }
            FreeDmaBuf(s->usingVcm ? &s->vcm : nullptr, metaBuf);
        }
    }

    for (uint32_t i = 0; i < total; ++i) {
        if (bounceBufs[i].va) FreeDmaBuf(s->usingVcm ? &s->vcm : nullptr, bounceBufs[i]);
    }
    UnlockInvokeCtx(lctx);
    done = sizeof(*req);
    return st;
}

NTSTATUS HandleMmap(Engine* eng, FileContext* fctx, WDFREQUEST request, size_t& done) {
    void* inBuf = nullptr;
    NTSTATUS st = WdfRequestRetrieveInputBuffer(request, sizeof(EPICDSP_MMAP_IN), &inBuf, nullptr);
    if (!NT_SUCCESS(st)) return st;
    const EPICDSP_MMAP_IN in = *static_cast<const EPICDSP_MMAP_IN*>(inBuf);

    void* outBuf = nullptr;
    st = WdfRequestRetrieveOutputBuffer(request, sizeof(EPICDSP_MMAP_OUT), &outBuf, nullptr);
    if (!NT_SUCCESS(st)) return st;
    auto* out = static_cast<EPICDSP_MMAP_OUT*>(outBuf);
    RtlZeroMemory(out, sizeof(*out));

    Session* s = fctx->Sess;
    if (!s || !s->attached) return STATUS_INVALID_DEVICE_STATE;
    if (!in.Length || in.Length > kMaxSingleMmap) return STATUS_INVALID_PARAMETER;

    DmaBuf buf = {};
    st = AllocDmaBuf(in.Length, s->sid, s->usingVcm ? &s->vcm : nullptr, buf);
    if (!NT_SUCCESS(st)) return st;

    int32_t assignedFd = 0;
    KeAcquireGuardedMutex(&s->mmapLock);
    MmapSlot* target = nullptr;
    for (MmapSlot& slot : s->mmaps) {
        if (!slot.used) {
            target = &slot;
            break;
        }
    }
    if (!target) {
        KeReleaseGuardedMutex(&s->mmapLock);
        FreeDmaBuf(s->usingVcm ? &s->vcm : nullptr, buf);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    assignedFd = s->nextFd++;
    if (s->nextFd <= 0) s->nextFd = 1;
    target->used = true;
    target->fd = assignedFd;
    target->buf = buf;
    KeReleaseGuardedMutex(&s->mmapLock);

    uint64_t dspVaddr = 0;
    int32_t dspRes = 0;
    if (in.Flags & EPICDSP_MMAP_DSP_MAP) {
        DmaBuf callBuf = {};
        st = AllocDmaBuf(frpc::kPage * 2u, s->sid, s->usingVcm ? &s->vcm : nullptr, callBuf);
        if (NT_SUCCESS(st)) {
            const frpc::Block b = {callBuf.va, static_cast<uint32_t>(callBuf.size)};
            const frpc::PhysPage page = {buf.devAddr, buf.size};
            frpc::CallStatus cst = frpc::CallStatus::InvalidArg;
            if (in.Flags & EPICDSP_MMAP_LEGACY_MMAP) {
                frpc::InitMmapIn mi = {static_cast<int32_t>(s->clientId), in.Flags, in.DspVaddrIn, static_cast<int32_t>(sizeof(page)), 0u};
                frpc::InitMmapOut mo = {};
                const frpc::InArg argsIn[] = {{&mi, sizeof(mi)}, {&page, sizeof(page)}};
                const frpc::OutArg argsOut[] = {{&mo, sizeof(mo)}};
                cst = eng->Mux().Call(0u, 1u, frpc::kHandleProcessGroup, frpc::kRmidInitMmap, argsIn, 2u, argsOut, 1u, callBuf.devAddr,
                                      kDefaultTimeoutMs, true, dspRes, frpc::kAnySlot, &b);
                if (cst == frpc::CallStatus::Ok && dspRes == 0) dspVaddr = mo.vaddr;
            } else {
                frpc::InitMemMapIn mi = {static_cast<int32_t>(s->clientId), assignedFd, 0, in.Flags, in.DspVaddrIn,
                                         static_cast<int32_t>(sizeof(page)), 0};
                frpc::InitMemMapOut mo = {};
                const frpc::InArg argsIn[] = {{&mi, sizeof(mi)}, {&page, sizeof(page)}, {nullptr, 0u}};
                const frpc::OutArg argsOut[] = {{&mo, sizeof(mo)}};
                cst = eng->Mux().Call(0u, 1u, frpc::kHandleProcessGroup, frpc::kRmidInitMemMap, argsIn, 3u, argsOut, 1u, callBuf.devAddr,
                                      kDefaultTimeoutMs, true, dspRes, frpc::kAnySlot, &b);
                if (cst == frpc::CallStatus::Ok && dspRes == 0) dspVaddr = mo.vaddrout;
            }
            FreeDmaBuf(s->usingVcm ? &s->vcm : nullptr, callBuf);
            if (cst != frpc::CallStatus::Ok || dspRes != 0) {
                KeAcquireGuardedMutex(&s->mmapLock);
                if (MmapSlot* ms = s->FindMmapLocked(assignedFd)) {
                    FreeDmaBuf(s->usingVcm ? &s->vcm : nullptr, ms->buf);
                    *ms = MmapSlot{};
                }
                KeReleaseGuardedMutex(&s->mmapLock);
                out->DspResult = dspRes;
                done = sizeof(*out);
                return STATUS_UNSUCCESSFUL;
            }
            KeAcquireGuardedMutex(&s->mmapLock);
            if (MmapSlot* ms = s->FindMmapLocked(assignedFd)) {
                ms->dspMapped = true;
                ms->legacyMmap = (in.Flags & EPICDSP_MMAP_LEGACY_MMAP) != 0;
                ms->dspVaddr = dspVaddr;
            }
            KeReleaseGuardedMutex(&s->mmapLock);
        }
    }

    out->Fd = assignedFd;
    out->DspResult = dspRes;
    out->DevAddr = buf.devAddr;
    out->DspVaddr = dspVaddr;
    out->Length = buf.size;
    done = sizeof(*out);
    return STATUS_SUCCESS;
}

NTSTATUS HandleMunmap(Engine* eng, FileContext* fctx, WDFREQUEST request, size_t& done) {
    void* inBuf = nullptr;
    NTSTATUS st = WdfRequestRetrieveInputBuffer(request, sizeof(EPICDSP_MUNMAP_IN), &inBuf, nullptr);
    if (!NT_SUCCESS(st)) return st;
    const EPICDSP_MUNMAP_IN in = *static_cast<const EPICDSP_MUNMAP_IN*>(inBuf);

    void* outBuf = nullptr;
    st = WdfRequestRetrieveOutputBuffer(request, sizeof(EPICDSP_MUNMAP_OUT), &outBuf, nullptr);
    if (!NT_SUCCESS(st)) return st;
    auto* out = static_cast<EPICDSP_MUNMAP_OUT*>(outBuf);
    RtlZeroMemory(out, sizeof(*out));

    Session* s = fctx->Sess;
    if (!s || !s->attached) return STATUS_INVALID_DEVICE_STATE;

    MmapSlot removed = {};
    KeAcquireGuardedMutex(&s->mmapLock);
    MmapSlot* ms = s->FindMmapLocked(in.Fd);
    if (!ms) {
        KeReleaseGuardedMutex(&s->mmapLock);
        return STATUS_NOT_FOUND;
    }
    removed = *ms;
    *ms = MmapSlot{};
    KeReleaseGuardedMutex(&s->mmapLock);

    int32_t dspRes = 0;
    if (removed.dspMapped) {
        DmaBuf callBuf = {};
        if (NT_SUCCESS(AllocDmaBuf(frpc::kPage * 2u, s->sid, s->usingVcm ? &s->vcm : nullptr, callBuf))) {
            const frpc::Block b = {callBuf.va, static_cast<uint32_t>(callBuf.size)};
            if (removed.legacyMmap) {
                frpc::InitMunmapIn ui = {static_cast<int32_t>(s->clientId), 0u, removed.dspVaddr, removed.buf.size};
                const frpc::InArg argsIn[] = {{&ui, sizeof(ui)}};
                (void)eng->Mux().Call(0u, 1u, frpc::kHandleProcessGroup, frpc::kRmidInitMunmap, argsIn, 1u, nullptr, 0u, callBuf.devAddr,
                                      kDefaultTimeoutMs, true, dspRes, frpc::kAnySlot, &b);
            } else {
                frpc::InitMemUnmapIn ui = {static_cast<int32_t>(s->clientId), removed.fd, removed.dspVaddr, removed.buf.size};
                const frpc::InArg argsIn[] = {{&ui, sizeof(ui)}};
                (void)eng->Mux().Call(0u, 1u, frpc::kHandleProcessGroup, frpc::kRmidInitMemUnmap, argsIn, 1u, nullptr, 0u, callBuf.devAddr,
                                      kDefaultTimeoutMs, true, dspRes, frpc::kAnySlot, &b);
            }
            FreeDmaBuf(s->usingVcm ? &s->vcm : nullptr, callBuf);
        }
    }

    FreeDmaBuf(s->usingVcm ? &s->vcm : nullptr, removed.buf);
    out->DspResult = dspRes;
    done = sizeof(*out);
    return STATUS_SUCCESS;
}

// ---- WDF callbacks ----------------------------------------------------------------------------------------------

void EvtIoInCallerContext(WDFDEVICE device, WDFREQUEST request) {
    WDF_REQUEST_PARAMETERS params;
    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(request, &params);

    if (params.Type == WdfRequestTypeDeviceControl && params.Parameters.DeviceIoControl.IoControlCode == IOCTL_EPICDSP_INVOKE) {
        void* inBuf = nullptr;
        size_t inLen = 0;
        NTSTATUS st = WdfRequestRetrieveInputBuffer(request, sizeof(EPICDSP_INVOKE_REQ), &inBuf, &inLen);
        if (!NT_SUCCESS(st)) {
            WdfRequestComplete(request, st);
            return;
        }
        const auto* req = static_cast<const EPICDSP_INVOKE_REQ*>(inBuf);
        const uint32_t total = frpc::ScalarsTotal(req->Scalars);
        const uint32_t nIn = frpc::ScalarsIn(req->Scalars);
        const uint32_t nOut = frpc::ScalarsOut(req->Scalars);
        if (req->ArgCount != total || total > frpc::kMaxCallArgs) {
            WdfRequestComplete(request, STATUS_INVALID_PARAMETER);
            return;
        }

        WDF_OBJECT_ATTRIBUTES attrs;
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, LockedInvokeCtx);
        LockedInvokeCtx* lctx = nullptr;
        st = WdfObjectAllocateContext(request, &attrs, reinterpret_cast<void**>(&lctx));
        if (!NT_SUCCESS(st)) {
            WdfRequestComplete(request, st);
            return;
        }
        RtlZeroMemory(lctx, sizeof(*lctx));
        lctx->count = total;

        const KPROCESSOR_MODE mode = WdfRequestGetRequestorMode(request);
        for (uint32_t i = 0; i < total; ++i) {
            const EPICDSP_INVOKE_ARG& ia = req->Args[i];
            const bool isHandle = (i >= nIn + nOut);
            if (isHandle || ia.Fd > 0 || !ia.Length) continue;
            if (!ia.UserPtr || ia.Length > kMaxSingleMmap) {
                st = STATUS_INVALID_USER_BUFFER;
                break;
            }
            PMDL mdl = IoAllocateMdl(reinterpret_cast<void*>(static_cast<uintptr_t>(ia.UserPtr)), ia.Length, FALSE, FALSE, nullptr);
            if (!mdl) {
                st = STATUS_INSUFFICIENT_RESOURCES;
                break;
            }
            lctx->mdls[i] = mdl;
            const bool isOut = (i >= nIn);
            __try {
                MmProbeAndLockPages(mdl, mode, isOut ? IoWriteAccess : IoReadAccess);
                lctx->locked[i] = true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                st = GetExceptionCode();
                break;
            }
        }
        if (!NT_SUCCESS(st)) {
            UnlockInvokeCtx(lctx);
            WdfRequestComplete(request, st);
            return;
        }
    }

    const NTSTATUS st = WdfDeviceEnqueueRequest(device, request);
    if (!NT_SUCCESS(st)) {
        if (params.Type == WdfRequestTypeDeviceControl && params.Parameters.DeviceIoControl.IoControlCode == IOCTL_EPICDSP_INVOKE) {
            UnlockInvokeCtx(GetInvokeCtx(request));
        }
        WdfRequestComplete(request, st);
    }
}

void EvtIoDeviceControl(WDFQUEUE queue, WDFREQUEST request, size_t, size_t, ULONG code) {
    WDFDEVICE device = WdfIoQueueGetDevice(queue);
    Engine* eng = GetDeviceCtx(device)->Owner;
    WDFFILEOBJECT file = WdfRequestGetFileObject(request);
    FileContext* fctx = file ? GetFileCtx(file) : nullptr;
    NTSTATUS st = STATUS_SUCCESS;
    size_t done = 0;

    switch (code) {
    case IOCTL_EPICDSP_PROBE_SMMU: {
        void* out = nullptr;
        st = WdfRequestRetrieveOutputBuffer(request, sizeof(csmmu::Report), &out, nullptr);
        if (NT_SUCCESS(st)) {
            eng->ProbeSmmu(static_cast<csmmu::Report*>(out));
            done = sizeof(csmmu::Report);
        }
        break;
    }
    case IOCTL_EPICDSP_STATUS: {
        void* out = nullptr;
        st = WdfRequestRetrieveOutputBuffer(request, sizeof(EPICDSP_STATUS), &out, nullptr);
        if (NT_SUCCESS(st)) {
            RtlZeroMemory(out, sizeof(EPICDSP_STATUS));
            eng->CopyStatus(static_cast<EPICDSP_STATUS*>(out));
            done = sizeof(EPICDSP_STATUS);
        }
        break;
    }
    case IOCTL_EPICDSP_LOG: {
        void* in = nullptr;
        st = WdfRequestRetrieveInputBuffer(request, sizeof(uint32_t), &in, nullptr);
        if (!NT_SUCCESS(st)) break;
        const uint32_t first = *static_cast<const uint32_t*>(in);
        void* out = nullptr;
        st = WdfRequestRetrieveOutputBuffer(request, sizeof(EPICDSP_LOG), &out, nullptr);
        if (NT_SUCCESS(st)) {
            RtlZeroMemory(out, sizeof(EPICDSP_LOG));
            eng->CopyLog(first, static_cast<EPICDSP_LOG*>(out));
            done = sizeof(EPICDSP_LOG);
        }
        break;
    }
    case IOCTL_EPICDSP_INIT_ATTACH:
        st = fctx ? HandleInitAttach(eng, fctx, request, done) : STATUS_INVALID_HANDLE;
        break;
    case IOCTL_EPICDSP_INIT_CREATE:
        st = fctx ? HandleInitCreate(eng, fctx, request, done) : STATUS_INVALID_HANDLE;
        break;
    case IOCTL_EPICDSP_INVOKE:
        st = fctx ? HandleInvoke(eng, fctx, request, done) : STATUS_INVALID_HANDLE;
        break;
    case IOCTL_EPICDSP_MMAP:
        st = fctx ? HandleMmap(eng, fctx, request, done) : STATUS_INVALID_HANDLE;
        break;
    case IOCTL_EPICDSP_MUNMAP:
        st = fctx ? HandleMunmap(eng, fctx, request, done) : STATUS_INVALID_HANDLE;
        break;
    default:
        st = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfRequestCompleteWithInformation(request, st, done);
}

void EvtDeviceFileCreate(WDFDEVICE, WDFREQUEST request, WDFFILEOBJECT file) {
    FileContext* fctx = GetFileCtx(file);
    fctx->Sess = nullptr;
    KeInitializeGuardedMutex(&fctx->Lock);
    WdfRequestComplete(request, STATUS_SUCCESS);
}

void EvtFileCleanup(WDFFILEOBJECT file) {
    FileContext* fctx = GetFileCtx(file);
    KeAcquireGuardedMutex(&fctx->Lock);
    Session* s = fctx->Sess;
    fctx->Sess = nullptr;
    KeReleaseGuardedMutex(&fctx->Lock);
    if (s) {
        CleanupSession(s);
        s->~Session();
        ExFreePoolWithTag(s, kTag);
    }
}

void EvtHealthyTimer(WDFTIMER timer) {
    Engine* eng = GetDeviceCtx(WdfTimerGetParentObject(timer))->Owner;
    eng->HealthyTick();
    if (eng->Guarded()) WdfTimerStart(timer, WDF_REL_TIMEOUT_IN_MS(30000));
}

void EvtDeviceCleanup(WDFOBJECT device) {
    DeviceContext* ctx = GetDeviceCtx(device);
    if (!ctx->Owner) return;
    ctx->Owner->Shutdown();
    ctx->Owner->~Engine();
    ExFreePoolWithTag(ctx->Owner, kTag);
    ctx->Owner = nullptr;
}

NTSTATUS EvtDeviceAdd(WDFDRIVER, PWDFDEVICE_INIT init) {
    DECLARE_CONST_UNICODE_STRING(name, L"\\Device\\EpiCdsp");
    DECLARE_CONST_UNICODE_STRING(link, L"\\DosDevices\\EpiCdsp");
    DECLARE_CONST_UNICODE_STRING(security, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)");

    NTSTATUS st = WdfDeviceInitAssignName(init, &name);
    if (NT_SUCCESS(st)) st = WdfDeviceInitAssignSDDLString(init, &security);
    if (!NT_SUCCESS(st)) return st;
    WdfDeviceInitSetCharacteristics(init, FILE_DEVICE_SECURE_OPEN, TRUE);
    WdfDeviceInitSetIoInCallerContextCallback(init, EvtIoInCallerContext);

    WDF_FILEOBJECT_CONFIG fileCfg;
    WDF_FILEOBJECT_CONFIG_INIT(&fileCfg, EvtDeviceFileCreate, WDF_NO_EVENT_CALLBACK, EvtFileCleanup);
    WDF_OBJECT_ATTRIBUTES fileAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&fileAttrs, FileContext);
    fileAttrs.ExecutionLevel = WdfExecutionLevelPassive;
    WdfDeviceInitSetFileObjectConfig(init, &fileCfg, &fileAttrs);

    WDF_OBJECT_ATTRIBUTES devAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&devAttrs, DeviceContext);
    devAttrs.EvtCleanupCallback = EvtDeviceCleanup;
    devAttrs.ExecutionLevel = WdfExecutionLevelPassive;
    WDFDEVICE device = nullptr;
    st = WdfDeviceCreate(&init, &devAttrs, &device);
    if (!NT_SUCCESS(st)) return st;

    void* mem = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(Engine), kTag);
    if (!mem) return STATUS_INSUFFICIENT_RESOURCES;
    Engine* eng = new (mem) Engine;
    eng->Init();
    GetDeviceCtx(device)->Owner = eng;

    st = WdfDeviceCreateSymbolicLink(device, &link);
    if (!NT_SUCCESS(st)) return st;

    WDF_IO_QUEUE_CONFIG queueCfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueCfg, WdfIoQueueDispatchParallel);
    queueCfg.EvtIoDeviceControl = EvtIoDeviceControl;
    queueCfg.PowerManaged = WdfFalse;
    st = WdfIoQueueCreate(device, &queueCfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(st)) return st;

    WDF_TIMER_CONFIG timerCfg;
    WDF_TIMER_CONFIG_INIT(&timerCfg, EvtHealthyTimer);
    timerCfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES timerAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&timerAttrs);
    timerAttrs.ParentObject = device;
    timerAttrs.ExecutionLevel = WdfExecutionLevelPassive;
    WDFTIMER timer = nullptr;
    st = WdfTimerCreate(&timerCfg, &timerAttrs, &timer);
    if (!NT_SUCCESS(st)) return st;

    eng->AutoStart();
    if (eng->Guarded()) WdfTimerStart(timer, WDF_REL_TIMEOUT_IN_MS(30000));
    return STATUS_SUCCESS;
}

}  // namespace

extern "C" DRIVER_INITIALIZE DriverEntry;
extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING path) {
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, EvtDeviceAdd);
    config.DriverPoolTag = kTag;
    return WdfDriverCreate(driver, path, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
