// SPDX-License-Identifier: MIT
//
// EpiNpu.sys — Open-source MCDM (Microsoft Compute Driver Model, WDDM 2.6 ComputeOnly) miniport
// for the Qualcomm Hexagon 770 NPU on Nothing Phone (1) "spacewar" (SM7325).
//
// Architecture:
//   - Registers with dxgkrnl.sys via DxgkInitialize (DXGKDDI_INTERFACE_VERSION_WDDM2_6)
//     under Class=ComputeAccelerator (ROOT\EPINPU, zero DSDT edits, zero conflict with GPU or EpiCdsp).
//   - Reports MiscCaps.ComputeOnly = 1, DXGKDDI_WDDMv2_6, 2 execution nodes:
//       Node 0: DXGK_ENGINE_TYPE_OTHER ("Compute" — Hexagon HVX/HMX)
//       Node 1: DXGK_ENGINE_TYPE_COPY  ("Copy" / Paging — avoids dxgmms2 1-node livelock)
//   - Reports 2-level CPU_VIRTUAL GpuMmu + 512 MiB shared Aperture segment (zero wasted contiguous RAM).
//   - Executes Node-0 DMA command buffers on a dedicated kernel worker thread; supports real-time
//     Hexagon FastRPC job synchronization (EPINPU_CMD_WAIT_TOKEN + EPINPU_ESCAPE_COMPLETE_JOB, with
//     a hard 1000 ms safety timeout) so Windows 11 Task Manager's "NPU" utilization graph & per-process
//     NPU % reflect genuine Hexagon 770 CDSP execution.
//   - Pure integer C++17 kernel code (0 floating-point instructions).
#include <ntddk.h>
#include <ntstrsafe.h>
extern "C" {
#pragma warning(push)
#pragma warning(disable : 4201)
#include <dispmprt.h>
#pragma warning(pop)
}

#include "epinpu_core.hxx"

namespace {

constexpr ULONG kTag = 'pNpE';
constexpr ULONGLONG kApertureBase = epi::cdsp::kActiveNpuSocProfile.apertureBase;
constexpr SIZE_T kApertureSize = static_cast<SIZE_T>(epi::cdsp::kActiveNpuSocProfile.apertureSize);  // 512 MiB shared NPU memory
constexpr UINT kDmaBufSize = 64u * 1024u;
constexpr UINT kPagingBufSize = 64u * 1024u;
constexpr UINT kAllocListSize = 64u;
constexpr UINT kPatchListSize = 64u;

// 2-level 32-bit GpuMmu page tables (10 + 10 + 12 = 32 bits, 4 KiB per table)
constexpr UINT kPtLevels = epi::cdsp::kActiveNpuSocProfile.ptLevels;
constexpr UINT kPtIndexBits = epi::cdsp::kActiveNpuSocProfile.ptIndexBits;
constexpr UINT kPtEntries = epi::cdsp::kActiveNpuSocProfile.ptEntries;
constexpr SIZE_T kPtBytes = epi::cdsp::kActiveNpuSocProfile.ptBytes;

constexpr ULONG kDmaInfoMagic = 0x444E5045u;   // 'EPND'
constexpr ULONG kDevMagic = 0x564E5045u;       // 'EPNV'
constexpr ULONG kCtxMagic = 0x584E5045u;       // 'EPNX'
constexpr ULONG kProcMagic = 0x524E5045u;      // 'EPNR'
constexpr ULONG kAllocMagic = 0x414E5045u;     // 'EPNA'
constexpr ULONG kResMagic = 0x534E5045u;       // 'EPNS'

struct DmaBufPriv {
    ULONG Magic;
    ULONG Op;
    UINT64 Token;
    ULONG TimeoutMs;
    ULONG Reserved;
};

struct UmdAdapterInfo {
    ULONG Magic;        // EPINPU_ESCAPE_MAGIC
    ULONG Version;      // EPINPU_ABI_VERSION
    ULONG WddmVersion;  // DXGKDDI_WDDMv2_6
    ULONG NodeCount;    // 2
};

struct Adapter;

struct DeviceObj {
    ULONG Magic;
    Adapter* Adp;
    HANDLE hRtDevice;
};

struct ContextObj {
    ULONG Magic;
    DeviceObj* Dev;
    UINT Node;
    HANDLE hRtContext;
};

struct ProcessObj {
    ULONG Magic;
    HANDLE hDxgkProcess;
};

struct AllocObj {
    ULONG Magic;
    SIZE_T Size;
};

struct ResourceObj {
    ULONG Magic;
};

struct Adapter {
    PDEVICE_OBJECT Pdo = nullptr;
    DXGKRNL_INTERFACE Dxgk = {};
    BOOLEAN Started = FALSE;

    KSPIN_LOCK QueueLock = {};
    KSPIN_LOCK NotifyLock = {};
    epi::npu::JobTracker Tracker;

    KEVENT WorkEvent = {};
    KEVENT TokenEvent = {};
    PKTHREAD WorkerThread = nullptr;
    volatile LONG StopWorker = 0;

    volatile LONG ActiveJobs = 0;
    volatile LONG64 TotalJobsCompleted = 0;
    volatile LONG64 TotalBusyUs = 0;
    volatile LONG QaiMaskLow = 0;
    volatile LONG QaiMaskHigh = 0;
    volatile LONG LastNotifyStatus = 0;

    UCHAR* TsensSrot = nullptr;
    UCHAR* TsensTm = nullptr;
};

constexpr SIZE_T kTsensMapBytes = 0x1000u;

struct KernelTsensIo {
    const UCHAR* srot;
    const UCHAR* tm;

    uint32_t ReadSrot(uint32_t offset) const noexcept {
        return static_cast<uint32_t>(
            READ_REGISTER_ULONG(reinterpret_cast<volatile ULONG*>(const_cast<UCHAR*>(srot + offset))));
    }

    uint32_t ReadTm(uint32_t offset) const noexcept {
        return static_cast<uint32_t>(
            READ_REGISTER_ULONG(reinterpret_cast<volatile ULONG*>(const_cast<UCHAR*>(tm + offset))));
    }
};

void UnmapTsens(Adapter* a) {
    if (!a) return;
    if (a->TsensTm) {
        MmUnmapIoSpace(a->TsensTm, kTsensMapBytes);
        a->TsensTm = nullptr;
    }
    if (a->TsensSrot) {
        MmUnmapIoSpace(a->TsensSrot, kTsensMapBytes);
        a->TsensSrot = nullptr;
    }
}

void MapTsens(Adapter* a) {
    if (!a) return;
    UnmapTsens(a);
    const auto& prof = epi::cdsp::kActiveNpuSocProfile;
    if (prof.tsensSrotBase == 0ULL || prof.tsensTmBase == 0ULL || prof.tsensSensorMask == 0u || prof.tsensSensorCount == 0u) {
        return;
    }
    PHYSICAL_ADDRESS paSrot = {};
    paSrot.QuadPart = static_cast<LONGLONG>(prof.tsensSrotBase);
    PHYSICAL_ADDRESS paTm = {};
    paTm.QuadPart = static_cast<LONGLONG>(prof.tsensTmBase);

    a->TsensSrot = static_cast<UCHAR*>(MmMapIoSpaceEx(paSrot, kTsensMapBytes, PAGE_READONLY | PAGE_NOCACHE));
    a->TsensTm = static_cast<UCHAR*>(MmMapIoSpaceEx(paTm, kTsensMapBytes, PAGE_READONLY | PAGE_NOCACHE));
    if (!a->TsensSrot || !a->TsensTm) {
        UnmapTsens(a);
    }
}

ULONG ReadNpuTemperatureDeciC(const Adapter* a) {
    if (!a || !a->Started || !a->TsensSrot || !a->TsensTm) return 0u;
    const auto& prof = epi::cdsp::kActiveNpuSocProfile;
    KernelTsensIo io{a->TsensSrot, a->TsensTm};
    return static_cast<ULONG>(epi::npu::ReadTsensMaxDeciC(
        io, prof.tsensSensorCount, prof.tsensSensorMask, prof.tsensMinDeciC, prof.tsensMaxDeciC));
}

inline Adapter* AsAdapter(HANDLE h) { return static_cast<Adapter*>(h); }

// Safe interrupt notification at DISPATCH_LEVEL (ROOT\EPINPU has no hardware IRQ line).
void NotifyDxgk(Adapter* a, const DXGKARGCB_NOTIFY_INTERRUPT_DATA& data) {
    if (!a || !a->Started || !a->Dxgk.DxgkCbNotifyInterrupt || !a->Dxgk.DxgkCbQueueDpc) return;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA copy = data;
    KIRQL irql = PASSIVE_LEVEL;
    KeAcquireSpinLock(&a->NotifyLock, &irql);
    a->Dxgk.DxgkCbNotifyInterrupt(a->Dxgk.DeviceHandle, &copy);
    (void)a->Dxgk.DxgkCbQueueDpc(a->Dxgk.DeviceHandle);
    KeReleaseSpinLock(&a->NotifyLock, irql);
    InterlockedExchange(&a->LastNotifyStatus, STATUS_SUCCESS);
}

void ReportFenceDone(Adapter* a, UINT node, UINT fence) {
    DXGKARGCB_NOTIFY_INTERRUPT_DATA n = {};
    n.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
    n.DmaCompleted.SubmissionFenceId = fence;
    n.DmaCompleted.NodeOrdinal = node;
    n.DmaCompleted.EngineOrdinal = 0;
    NotifyDxgk(a, n);
}

void ReportPreemptDone(Adapter* a, UINT node, UINT fence) {
    DXGKARGCB_NOTIFY_INTERRUPT_DATA n = {};
    n.InterruptType = DXGK_INTERRUPT_DMA_PREEMPTED;
    n.DmaPreempted.PreemptionFenceId = fence;
    n.DmaPreempted.NodeOrdinal = node;
    n.DmaPreempted.EngineOrdinal = 0;
    n.DmaPreempted.LastCompletedFenceId = a->Tracker.LastDoneFence(node);
    NotifyDxgk(a, n);
}

void DrainPreemptions(Adapter* a) {
    for (UINT node = 0; node < epi::npu::kNodes; ++node) {
        UINT pfence = 0;
        bool has = false;
        KIRQL irql = PASSIVE_LEVEL;
        KeAcquireSpinLock(&a->QueueLock, &irql);
        has = a->Tracker.TakePreempt(node, pfence);
        KeReleaseSpinLock(&a->QueueLock, irql);
        if (has) ReportPreemptDone(a, node, pfence);
    }
}

void WorkerMain(void* ctx) {
    Adapter* a = static_cast<Adapter*>(ctx);
    while (!InterlockedCompareExchange(&a->StopWorker, 0, 0)) {
        DrainPreemptions(a);

        epi::npu::JobDesc job = {};
        bool got = false;
        KIRQL irql = PASSIVE_LEVEL;
        KeAcquireSpinLock(&a->QueueLock, &irql);
        got = a->Tracker.Dequeue(job);
        KeReleaseSpinLock(&a->QueueLock, irql);

        if (!got) {
            (void)KeWaitForSingleObject(&a->WorkEvent, Executive, KernelMode, FALSE, nullptr);
            continue;
        }

        const ULONGLONG t0 = KeQueryInterruptTime();
        if (!job.paging && job.node == epi::npu::kNodeCompute) {
            InterlockedIncrement(&a->ActiveJobs);
        }

        if (job.op == EPINPU_CMD_WAIT_TOKEN && job.token != 0ull) {
            bool alreadyDone = false;
            KeAcquireSpinLock(&a->QueueLock, &irql);
            alreadyDone = a->Tracker.BeginActiveToken(job.token, job.node);
            if (!alreadyDone) KeClearEvent(&a->TokenEvent);
            KeReleaseSpinLock(&a->QueueLock, irql);

            if (!alreadyDone && !InterlockedCompareExchange(&a->StopWorker, 0, 0)) {
                LARGE_INTEGER due;
                due.QuadPart = -10000LL * static_cast<LONGLONG>(job.timeoutMs);
                (void)KeWaitForSingleObject(&a->TokenEvent, Executive, KernelMode, FALSE, &due);
            }

            KeAcquireSpinLock(&a->QueueLock, &irql);
            a->Tracker.EndActiveToken();
            KeReleaseSpinLock(&a->QueueLock, irql);
        }

        const ULONGLONG dt100ns = KeQueryInterruptTime() - t0;
        const LONG64 dtUs = static_cast<LONG64>(dt100ns / 10ULL);

        KeAcquireSpinLock(&a->QueueLock, &irql);
        a->Tracker.SetLastDoneFence(job.node, job.fence);
        KeReleaseSpinLock(&a->QueueLock, irql);

        ReportFenceDone(a, job.node, job.fence);

        if (!job.paging && job.node == epi::npu::kNodeCompute) {
            InterlockedDecrement(&a->ActiveJobs);
            InterlockedIncrement64(&a->TotalJobsCompleted);
            InterlockedAdd64(&a->TotalBusyUs, dtUs > 0 ? dtUs : 1);
        }

        DrainPreemptions(a);
    }

    // Complete any remaining queued fences cleanly on stop.
    for (;;) {
        epi::npu::JobDesc job = {};
        KIRQL irql = PASSIVE_LEVEL;
        KeAcquireSpinLock(&a->QueueLock, &irql);
        const bool got = a->Tracker.Dequeue(job);
        if (got) a->Tracker.SetLastDoneFence(job.node, job.fence);
        KeReleaseSpinLock(&a->QueueLock, irql);
        if (!got) break;
        ReportFenceDone(a, job.node, job.fence);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

// ---- PnP & Lifecycle DDIs ---------------------------------------------------------------------------------------

NTSTATUS APIENTRY NpuAddDevice(_In_ PDEVICE_OBJECT Pdo, _Outptr_ PVOID* MiniportDeviceContext) {
    if (!Pdo || !MiniportDeviceContext) return STATUS_INVALID_PARAMETER;
    *MiniportDeviceContext = nullptr;
    auto* a = static_cast<Adapter*>(ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(Adapter), kTag));
    if (!a) return STATUS_NO_MEMORY;
    RtlZeroMemory(a, sizeof(*a));
    a->Pdo = Pdo;
    KeInitializeSpinLock(&a->QueueLock);
    KeInitializeSpinLock(&a->NotifyLock);
    KeInitializeEvent(&a->WorkEvent, SynchronizationEvent, FALSE);
    KeInitializeEvent(&a->TokenEvent, NotificationEvent, FALSE);
    a->Tracker.Reset();
    *MiniportDeviceContext = a;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuRemoveDevice(_In_ PVOID MiniportDeviceContext) {
    Adapter* a = static_cast<Adapter*>(MiniportDeviceContext);
    if (a) {
        UnmapTsens(a);
        ExFreePoolWithTag(a, kTag);
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuStartDevice(_In_ PVOID MiniportDeviceContext, _In_ PDXGK_START_INFO,
                                 _In_ PDXGKRNL_INTERFACE DxgkInterface, _Out_ PULONG NumberOfVideoPresentSources,
                                 _Out_ PULONG NumberOfChildren) {
    Adapter* a = static_cast<Adapter*>(MiniportDeviceContext);
    if (!a || !DxgkInterface || !NumberOfVideoPresentSources || !NumberOfChildren) return STATUS_INVALID_PARAMETER;

    a->Dxgk = *DxgkInterface;
    a->Tracker.Reset();
    InterlockedExchange(&a->StopWorker, 0);
    KeClearEvent(&a->WorkEvent);
    KeClearEvent(&a->TokenEvent);

    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, nullptr, OBJ_KERNEL_HANDLE, nullptr, nullptr);
    HANDLE hThread = nullptr;
    NTSTATUS st = PsCreateSystemThread(&hThread, THREAD_ALL_ACCESS, &oa, nullptr, nullptr, WorkerMain, a);
    if (!NT_SUCCESS(st)) return st;

    st = ObReferenceObjectByHandle(hThread, THREAD_ALL_ACCESS, *PsThreadType, KernelMode,
                                   reinterpret_cast<PVOID*>(&a->WorkerThread), nullptr);
    ZwClose(hThread);
    if (!NT_SUCCESS(st)) {
        InterlockedExchange(&a->StopWorker, 1);
        KeSetEvent(&a->WorkEvent, IO_NO_INCREMENT, FALSE);
        return st;
    }

    MapTsens(a);
    a->Started = TRUE;
    *NumberOfVideoPresentSources = 0;  // ComputeOnly MCDM: zero display views
    *NumberOfChildren = 0;             // ComputeOnly MCDM: zero child monitors
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuStopDevice(_In_ PVOID MiniportDeviceContext) {
    Adapter* a = static_cast<Adapter*>(MiniportDeviceContext);
    if (!a) return STATUS_SUCCESS;
    InterlockedExchange(&a->StopWorker, 1);
    KeSetEvent(&a->TokenEvent, IO_NO_INCREMENT, FALSE);
    KeSetEvent(&a->WorkEvent, IO_NO_INCREMENT, FALSE);
    if (a->WorkerThread) {
        (void)KeWaitForSingleObject(a->WorkerThread, Executive, KernelMode, FALSE, nullptr);
        ObDereferenceObject(a->WorkerThread);
        a->WorkerThread = nullptr;
    }
    a->Started = FALSE;
    UnmapTsens(a);
    return STATUS_SUCCESS;
}

VOID APIENTRY NpuResetDevice(_In_ PVOID) {}

VOID APIENTRY NpuUnload() {}

NTSTATUS APIENTRY NpuSetPowerState(_In_ PVOID, _In_ ULONG, _In_ DEVICE_POWER_STATE, _In_ POWER_ACTION) {
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuDispatchIoRequest(_In_ PVOID, _In_ ULONG, _In_ PVIDEO_REQUEST_PACKET) {
    return STATUS_NOT_SUPPORTED;
}

BOOLEAN APIENTRY NpuInterruptRoutine(_In_ PVOID, _In_ ULONG) { return FALSE; }

VOID APIENTRY NpuDpcRoutine(_In_ PVOID MiniportDeviceContext) {
    Adapter* a = static_cast<Adapter*>(MiniportDeviceContext);
    if (a && a->Started && a->Dxgk.DxgkCbNotifyDpc) {
        a->Dxgk.DxgkCbNotifyDpc(a->Dxgk.DeviceHandle);
    }
}

NTSTATUS APIENTRY NpuQueryChildRelations(_In_ PVOID, _Out_writes_bytes_(ChildRelationsSize) PDXGK_CHILD_DESCRIPTOR ChildRelations,
                                         _In_ ULONG ChildRelationsSize) {
    if (ChildRelations && ChildRelationsSize) RtlZeroMemory(ChildRelations, ChildRelationsSize);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuQueryChildStatus(_In_ PVOID, _Inout_ PDXGK_CHILD_STATUS, _In_ BOOLEAN) {
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS APIENTRY NpuQueryDeviceDescriptor(_In_ PVOID, _In_ ULONG, _Inout_ PDXGK_DEVICE_DESCRIPTOR) {
    return STATUS_NOT_SUPPORTED;
}

// ---- Adapter Info & Metadata DDIs -------------------------------------------------------------------------------

NTSTATUS APIENTRY NpuQueryAdapterInfo(_In_ CONST HANDLE hAdapter, _In_ CONST DXGKARG_QUERYADAPTERINFO* p) {
    Adapter* a = AsAdapter(hAdapter);
    if (!p) return STATUS_INVALID_PARAMETER;

    if (a) {
        if (static_cast<ULONG>(p->Type) < 32u) {
            InterlockedOr(&a->QaiMaskLow, static_cast<LONG>(1u << static_cast<ULONG>(p->Type)));
        } else if (static_cast<ULONG>(p->Type) < 64u) {
            InterlockedOr(&a->QaiMaskHigh, static_cast<LONG>(1u << (static_cast<ULONG>(p->Type) - 32u)));
        }
    }

    switch (p->Type) {
    case DXGKQAITYPE_WDDMDEVICECAPS: {
        if (!p->pOutputData || p->OutputDataSize < sizeof(DXGK_WDDMDEVICECAPS)) return STATUS_BUFFER_TOO_SMALL;
        auto* out = static_cast<DXGK_WDDMDEVICECAPS*>(p->pOutputData);
        RtlZeroMemory(out, sizeof(*out));
        out->WDDMVersion = DXGKDDI_WDDMv2_6;
        return STATUS_SUCCESS;
    }

    case DXGKQAITYPE_DRIVERCAPS: {
        if (!p->pOutputData || p->OutputDataSize < FIELD_OFFSET(DXGK_DRIVERCAPS, WDDMVersion) + sizeof(DXGK_WDDMVERSION)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        DXGK_DRIVERCAPS c = {};
        c.HighestAcceptableAddress.QuadPart = -1;
        c.MaxAllocationListSlotId = 0;         // MCDM requirement: must be 0
        c.ApertureSegmentCommitLimit = 0;      // MCDM requirement: must be 0
        c.SchedulingCaps.MultiEngineAware = 1;
        c.SchedulingCaps.PreemptionAware = 1;
        c.MemoryManagementCaps.VirtualAddressingSupported = 1;
        c.MemoryManagementCaps.GpuMmuSupported = 1;
        c.GpuEngineTopology.NbAsymetricProcessingNodes = epi::npu::kNodes;
        c.WDDMVersion = DXGKDDI_WDDMv2_6;
        c.PreemptionCaps.GraphicsPreemptionGranularity = D3DKMDT_GRAPHICS_PREEMPTION_NONE;
        c.PreemptionCaps.ComputePreemptionGranularity = D3DKMDT_COMPUTE_PREEMPTION_DMA_BUFFER_BOUNDARY;
        c.SupportNonVGA = FALSE;               // MCDM requirement: must be FALSE
        c.SupportSmoothRotation = FALSE;
        c.SupportPerEngineTDR = TRUE;
        c.SupportDirectFlip = FALSE;
        c.SupportMultiPlaneOverlay = FALSE;
        c.SupportRuntimePowerManagement = FALSE;
        c.SupportSurpriseRemoval = TRUE;
        c.MiscCaps.ComputeOnly = 1;            // MCDM core flag!
        RtlCopyMemory(p->pOutputData, &c, min(static_cast<SIZE_T>(p->OutputDataSize), sizeof(c)));
        return STATUS_SUCCESS;
    }

    case DXGKQAITYPE_QUERYSEGMENT4: {
        if (!p->pOutputData || p->OutputDataSize < sizeof(DXGK_QUERYSEGMENTOUT4)) return STATUS_BUFFER_TOO_SMALL;
        auto* q = static_cast<DXGK_QUERYSEGMENTOUT4*>(p->pOutputData);
        if (!q->pSegmentDescriptor) {
            q->NbSegment = 1;
            return STATUS_SUCCESS;
        }
        const SIZE_T stride = q->SegmentDescriptorStride ? q->SegmentDescriptorStride : sizeof(DXGK_SEGMENTDESCRIPTOR4);
        if (stride < sizeof(DXGK_SEGMENTDESCRIPTOR4) || q->NbSegment < 1) return STATUS_BUFFER_TOO_SMALL;
        q->PagingBufferSegmentId = 0;  // System memory (MCDM/COS standard)
        q->PagingBufferSize = kPagingBufSize;
        q->PagingBufferPrivateDataSize = sizeof(DmaBufPriv);
        auto* seg = reinterpret_cast<DXGK_SEGMENTDESCRIPTOR4*>(q->pSegmentDescriptor);
        RtlZeroMemory(seg, sizeof(*seg));
        seg->Flags.Aperture = TRUE;
        seg->Flags.CacheCoherent = TRUE;
        seg->Flags.CpuVisible = TRUE;
        seg->BaseAddress.QuadPart = static_cast<LONGLONG>(kApertureBase);
        seg->CpuTranslatedAddress.QuadPart = 0;
        seg->Size = kApertureSize;
        seg->CommitLimit = kApertureSize;
        return STATUS_SUCCESS;
    }

    case DXGKQAITYPE_GPUMMUCAPS: {
        if (!p->pOutputData || p->OutputDataSize < FIELD_OFFSET(DXGK_GPUMMUCAPS, PageTableLevelCount) + sizeof(UINT)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        DXGK_GPUMMUCAPS m = {};
        m.ReadOnlyMemorySupported = 1;
        m.ZeroInPteSupported = 1;
        m.CacheCoherentMemorySupported = 1;
        m.PageTableUpdateMode = DXGK_PAGETABLEUPDATE_CPU_VIRTUAL;
        m.VirtualAddressBitCount = 32;
        m.PageTableLevelCount = kPtLevels;
        RtlCopyMemory(p->pOutputData, &m, min(static_cast<SIZE_T>(p->OutputDataSize), sizeof(m)));
        return STATUS_SUCCESS;
    }

    case DXGKQAITYPE_PAGETABLELEVELDESC: {
        if (!p->pInputData || p->InputDataSize < sizeof(DXGK_QUERYPAGETABLELEVELDESCIN) || !p->pOutputData ||
            p->OutputDataSize < sizeof(DXGK_PAGE_TABLE_LEVEL_DESC)) {
            return STATUS_INVALID_PARAMETER;
        }
        const UINT lvl = static_cast<const DXGK_QUERYPAGETABLELEVELDESCIN*>(p->pInputData)->LevelIndex;
        if (lvl >= kPtLevels) return STATUS_INVALID_PARAMETER;
        auto* d = static_cast<DXGK_PAGE_TABLE_LEVEL_DESC*>(p->pOutputData);
        RtlZeroMemory(d, sizeof(*d));
        d->PageTableIndexBitCount = kPtIndexBits;
        d->PageTableSegmentId = 0;
        d->PagingProcessPageTableSegmentId = 0;
        d->PageTableSizeInBytes = kPtBytes;
        d->PageTableAlignmentInBytes = kPtBytes;
        return STATUS_SUCCESS;
    }

    case DXGKQAITYPE_PHYSICALADAPTERCAPS: {
        if (!a || !p->pOutputData || p->OutputDataSize < FIELD_OFFSET(DXGK_PHYSICALADAPTERCAPS, Flags) + sizeof(UINT)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        DXGK_PHYSICALADAPTERCAPS c = {};
        c.NumExecutionNodes = epi::npu::kNodes;
        c.PagingNodeIndex = epi::npu::kNodeCopy;
        c.DxgkPhysicalAdapterHandle = a->Dxgk.DeviceHandle;
        c.Flags.GpuMmuSupported = 1;
        RtlZeroMemory(p->pOutputData, p->OutputDataSize);
        RtlCopyMemory(p->pOutputData, &c, min(static_cast<SIZE_T>(p->OutputDataSize), sizeof(c)));
        return STATUS_SUCCESS;
    }

    case DXGKQAITYPE_NUMPOWERCOMPONENTS: {
        if (!p->pOutputData || p->OutputDataSize < sizeof(UINT)) return STATUS_BUFFER_TOO_SMALL;
        *static_cast<UINT*>(p->pOutputData) = 0;
        return STATUS_SUCCESS;
    }

    case DXGKQAITYPE_HISTORYBUFFERPRECISION: {
        if (!p->pOutputData) return STATUS_BUFFER_TOO_SMALL;
        const UINT n = p->OutputDataSize / sizeof(DXGKARG_HISTORYBUFFERPRECISION);
        auto* arr = static_cast<DXGKARG_HISTORYBUFFERPRECISION*>(p->pOutputData);
        for (UINT i = 0; i < n; ++i) arr[i].PrecisionBits = 64;
        return STATUS_SUCCESS;
    }

    case DXGKQAITYPE_DEVICE_TYPE_CAPS: {
        if (!p->pOutputData || p->OutputDataSize < sizeof(DXGK_DEVICE_TYPE_CAPS)) return STATUS_BUFFER_TOO_SMALL;
        auto* dt = static_cast<DXGK_DEVICE_TYPE_CAPS*>(p->pOutputData);
        dt->Value = 0;  // Integrated SoC NPU (Discrete=0, Detachable=0)
        return STATUS_SUCCESS;
    }

    case DXGKQAITYPE_ADAPTERPERFDATA_CAPS: {
        if (!p->pOutputData || p->OutputDataSize < sizeof(DXGK_ADAPTER_PERFDATACAPS)) return STATUS_BUFFER_TOO_SMALL;
        auto* pc = static_cast<DXGK_ADAPTER_PERFDATACAPS*>(p->pOutputData);
        RtlZeroMemory(pc, sizeof(*pc));
        pc->MaxMemoryBandwidth = epi::cdsp::kActiveNpuSocProfile.maxMemoryBandwidth;
        pc->TemperatureMax = epi::cdsp::kActiveNpuSocProfile.temperatureMax;
        pc->TemperatureWarning = epi::cdsp::kActiveNpuSocProfile.temperatureWarning;
        return STATUS_SUCCESS;
    }

    case DXGKQAITYPE_ADAPTERPERFDATA: {
        if (!p->pOutputData || p->OutputDataSize < sizeof(DXGK_ADAPTER_PERFDATA)) return STATUS_BUFFER_TOO_SMALL;
        auto* pd = static_cast<DXGK_ADAPTER_PERFDATA*>(p->pOutputData);
        RtlZeroMemory(pd, sizeof(*pd));
        const bool busy = a && (InterlockedCompareExchange(&a->ActiveJobs, 0, 0) > 0);
        pd->MemoryFrequency = epi::cdsp::kActiveNpuSocProfile.memoryFrequency;
        pd->MaxMemoryFrequency = epi::cdsp::kActiveNpuSocProfile.memoryFrequency;
        pd->MemoryBandwidth = busy ? epi::cdsp::kActiveNpuSocProfile.busyMemoryBandwidth : 0ULL;
        pd->Temperature = ReadNpuTemperatureDeciC(a);
        return STATUS_SUCCESS;
    }

    case DXGKQAITYPE_GPUVERSION: {
        if (!p->pOutputData || p->OutputDataSize < sizeof(DXGK_GPUVERSION)) return STATUS_BUFFER_TOO_SMALL;
        auto* g = static_cast<DXGK_GPUVERSION*>(p->pOutputData);
        RtlZeroMemory(g, sizeof(*g));
        (void)RtlStringCbCopyW(g->BiosVersion, sizeof(g->BiosVersion), epi::cdsp::kActiveNpuSocProfile.biosVersion);
        (void)RtlStringCbCopyW(g->GpuArchitecture, sizeof(g->GpuArchitecture), epi::cdsp::kActiveNpuSocProfile.adapterDesc);
        return STATUS_SUCCESS;
    }

    case DXGKQAITYPE_64BITONLYCAPS: {
        if (!p->pOutputData || p->OutputDataSize < sizeof(DXGK_64_BIT_ONLY_CAPS)) return STATUS_BUFFER_TOO_SMALL;
        auto* c = static_cast<DXGK_64_BIT_ONLY_CAPS*>(p->pOutputData);
        RtlZeroMemory(c, sizeof(*c));
        c->SupportsOnly64Bit = 1;
        return STATUS_SUCCESS;
    }

    case DXGKQAITYPE_UMDRIVERPRIVATE: {
        if (!p->pOutputData || p->OutputDataSize < sizeof(UmdAdapterInfo)) return STATUS_BUFFER_TOO_SMALL;
        auto* u = static_cast<UmdAdapterInfo*>(p->pOutputData);
        u->Magic = EPINPU_ESCAPE_MAGIC;
        u->Version = EPINPU_ABI_VERSION;
        u->WddmVersion = static_cast<ULONG>(DXGKDDI_WDDMv2_6);
        u->NodeCount = epi::npu::kNodes;
        return STATUS_SUCCESS;
    }

    default:
        return STATUS_NOT_SUPPORTED;
    }
}

NTSTATUS APIENTRY NpuGetNodeMetadata(_In_ CONST HANDLE, _In_ UINT NodeOrdinal, _Out_ DXGKARG_GETNODEMETADATA* p) {
    if (!p || NodeOrdinal >= epi::npu::kNodes) return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(p, sizeof(*p));
    if (NodeOrdinal == epi::npu::kNodeCompute) {
        p->EngineType = DXGK_ENGINE_TYPE_OTHER;
        (void)RtlStringCbCopyW(p->FriendlyName, sizeof(p->FriendlyName), epi::cdsp::kActiveNpuSocProfile.computeNodeName);
    } else {
        p->EngineType = DXGK_ENGINE_TYPE_COPY;
        (void)RtlStringCbCopyW(p->FriendlyName, sizeof(p->FriendlyName), epi::cdsp::kActiveNpuSocProfile.copyNodeName);
    }
    p->GpuMmuSupported = TRUE;
    return STATUS_SUCCESS;
}

// ---- Process / Device / Context / Allocation DDIs ---------------------------------------------------------------

NTSTATUS APIENTRY NpuCreateProcess(_In_ CONST HANDLE, _Inout_ DXGKARG_CREATEPROCESS* p) {
    if (!p) return STATUS_INVALID_PARAMETER;
    auto* pr = static_cast<ProcessObj*>(ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(ProcessObj), kTag));
    if (!pr) return STATUS_NO_MEMORY;
    pr->Magic = kProcMagic;
    pr->hDxgkProcess = p->hDxgkProcess;
    p->hKmdProcess = pr;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuDestroyProcess(_In_ CONST HANDLE, _In_ CONST HANDLE hKmdProcess) {
    auto* pr = static_cast<ProcessObj*>(hKmdProcess);
    if (!pr || pr->Magic != kProcMagic) return STATUS_INVALID_PARAMETER;
    pr->Magic = 0;
    ExFreePoolWithTag(pr, kTag);
    return STATUS_SUCCESS;
}

SIZE_T APIENTRY NpuGetRootPageTableSize(_In_ CONST HANDLE, _Inout_ DXGKARG_GETROOTPAGETABLESIZE* p) {
    if (p) p->NumberOfPte = kPtEntries;
    return kPtBytes;
}

VOID APIENTRY NpuSetRootPageTable(_In_ CONST HANDLE, _In_ CONST DXGKARG_SETROOTPAGETABLE*) {}

NTSTATUS APIENTRY NpuCreateDevice(_In_ CONST HANDLE hAdapter, _Inout_ DXGKARG_CREATEDEVICE* p) {
    Adapter* a = AsAdapter(hAdapter);
    if (!a || !p) return STATUS_INVALID_PARAMETER;
    auto* d = static_cast<DeviceObj*>(ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(DeviceObj), kTag));
    if (!d) return STATUS_NO_MEMORY;
    d->Magic = kDevMagic;
    d->Adp = a;
    d->hRtDevice = p->hDevice;
    p->hDevice = d;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuDestroyDevice(_In_ CONST HANDLE hDevice) {
    auto* d = static_cast<DeviceObj*>(hDevice);
    if (!d || d->Magic != kDevMagic) return STATUS_INVALID_PARAMETER;
    d->Magic = 0;
    ExFreePoolWithTag(d, kTag);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuCreateContext(_In_ CONST HANDLE hDevice, _Inout_ DXGKARG_CREATECONTEXT* p) {
    auto* d = static_cast<DeviceObj*>(hDevice);
    if (!d || d->Magic != kDevMagic || !p || p->NodeOrdinal >= epi::npu::kNodes) return STATUS_INVALID_PARAMETER;
    auto* c = static_cast<ContextObj*>(ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(ContextObj), kTag));
    if (!c) return STATUS_NO_MEMORY;
    c->Magic = kCtxMagic;
    c->Dev = d;
    c->Node = p->NodeOrdinal;
    c->hRtContext = p->hContext;

    DXGK_CONTEXTINFO* ci = &p->ContextInfo;
    RtlZeroMemory(ci, sizeof(*ci));
    ci->DmaBufferSegmentSet = 1u;  // Segment 1 (Aperture)
    ci->DmaBufferSize = kDmaBufSize;
    ci->DmaBufferPrivateDataSize = sizeof(DmaBufPriv);
    ci->AllocationListSize = kAllocListSize;
    ci->PatchLocationListSize = kPatchListSize;
    p->hContext = c;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuDestroyContext(_In_ CONST HANDLE hContext) {
    auto* c = static_cast<ContextObj*>(hContext);
    if (!c || c->Magic != kCtxMagic) return STATUS_INVALID_PARAMETER;
    c->Magic = 0;
    ExFreePoolWithTag(c, kTag);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuCreateAllocation(_In_ CONST HANDLE, _Inout_ DXGKARG_CREATEALLOCATION* p) {
    if (!p) return STATUS_INVALID_PARAMETER;
    ResourceObj* res = nullptr;
    if (p->Flags.Resource && !p->hResource) {
        res = static_cast<ResourceObj*>(ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(ResourceObj), kTag));
        if (!res) return STATUS_NO_MEMORY;
        res->Magic = kResMagic;
    }

    for (UINT i = 0; i < p->NumAllocations; ++i) {
        DXGK_ALLOCATIONINFO* info = &p->pAllocationInfo[i];
        SIZE_T sz = PAGE_SIZE;
        if (info->pPrivateDriverData && info->PrivateDriverDataSize >= sizeof(uint64_t)) {
            uint64_t reqSz = 0;
            RtlCopyMemory(&reqSz, info->pPrivateDriverData, sizeof(reqSz));
            if (reqSz >= PAGE_SIZE && reqSz <= kApertureSize) sz = static_cast<SIZE_T>(reqSz);
        }
        auto* ao = static_cast<AllocObj*>(ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(AllocObj), kTag));
        if (!ao) {
            for (UINT j = 0; j < i; ++j) {
                auto* prev = static_cast<AllocObj*>(p->pAllocationInfo[j].hAllocation);
                if (prev) ExFreePoolWithTag(prev, kTag);
                p->pAllocationInfo[j].hAllocation = nullptr;
            }
            if (res) ExFreePoolWithTag(res, kTag);
            return STATUS_NO_MEMORY;
        }
        ao->Magic = kAllocMagic;
        ao->Size = sz;
        info->hAllocation = ao;
        info->Alignment = PAGE_SIZE;
        info->AllocationPriority = D3DDDI_ALLOCATIONPRIORITY_NORMAL;
        info->Size = sz;
        info->Flags.Value = 0;
        info->Flags.CpuVisible = 1;
        info->Flags.Cached = 1;
        info->PreferredSegment.Value = 0;
        info->PreferredSegment.SegmentId0 = 1;
        info->SupportedReadSegmentSet = 1u;
        info->SupportedWriteSegmentSet = 1u;
        info->EvictionSegmentSet = 0;
    }
    if (res) p->hResource = res;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuDestroyAllocation(_In_ CONST HANDLE, _In_ CONST DXGKARG_DESTROYALLOCATION* p) {
    if (!p) return STATUS_INVALID_PARAMETER;
    for (UINT i = 0; i < p->NumAllocations; ++i) {
        auto* ao = static_cast<AllocObj*>(p->pAllocationList[i]);
        if (ao && ao->Magic == kAllocMagic) {
            ao->Magic = 0;
            ExFreePoolWithTag(ao, kTag);
        }
    }
    if (p->Flags.DestroyResource && p->hResource) {
        auto* res = static_cast<ResourceObj*>(p->hResource);
        if (res->Magic == kResMagic) {
            res->Magic = 0;
            ExFreePoolWithTag(res, kTag);
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuDescribeAllocation(_In_ CONST HANDLE, _Inout_ DXGKARG_DESCRIBEALLOCATION* p) {
    if (!p) return STATUS_INVALID_PARAMETER;
    auto* ao = static_cast<AllocObj*>(p->hAllocation);
    if (!ao || ao->Magic != kAllocMagic) return STATUS_INVALID_PARAMETER;
    p->Width = static_cast<UINT>(ao->Size);
    p->Height = 1;
    p->Format = D3DDDIFMT_UNKNOWN;
    p->MultisampleMethod.NumSamples = 1;
    p->MultisampleMethod.NumQualityLevels = 0;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuGetStandardAllocationDriverData(_In_ CONST HANDLE, _Inout_ DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA* p) {
    if (!p) return STATUS_INVALID_PARAMETER;
    p->AllocationPrivateDriverDataSize = sizeof(uint64_t);
    p->ResourcePrivateDriverDataSize = 0;
    if (p->pAllocationPrivateDriverData) {
        const uint64_t sz = PAGE_SIZE;
        RtlCopyMemory(p->pAllocationPrivateDriverData, &sz, sizeof(sz));
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuOpenAllocation(_In_ CONST HANDLE, _In_ CONST DXGKARG_OPENALLOCATION* p) {
    if (!p) return STATUS_INVALID_PARAMETER;
    for (UINT i = 0; i < p->NumAllocations; ++i) {
        p->pOpenAllocation[i].hDeviceSpecificAllocation = reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(p->pOpenAllocation[i].hAllocation));
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuCloseAllocation(_In_ CONST HANDLE, _In_ CONST DXGKARG_CLOSEALLOCATION*) { return STATUS_SUCCESS; }

// ---- Command Submission & Paging DDIs ---------------------------------------------------------------------------

NTSTATUS APIENTRY NpuBuildPagingBuffer(_In_ CONST HANDLE, _Inout_ DXGKARG_BUILDPAGINGBUFFER* p) {
    if (!p) return STATUS_INVALID_PARAMETER;
    // All paging operations (Map/UnmapAperture, UpdatePageTable CPU_VIRTUAL, Fill, Transfer, FlushTlb)
    // succeed cleanly; write an 8-byte NOP marker if a DMA buffer is attached.
    if (p->pDmaBuffer && p->DmaSize >= 8u) {
        *static_cast<ULONGLONG*>(p->pDmaBuffer) = 0;
        p->pDmaBuffer = static_cast<PUCHAR>(p->pDmaBuffer) + 8;
        if (p->pDmaBufferPrivateData && p->DmaBufferPrivateDataSize >= sizeof(DmaBufPriv)) {
            auto* priv = static_cast<DmaBufPriv*>(p->pDmaBufferPrivateData);
            RtlZeroMemory(priv, sizeof(*priv));
            priv->Magic = kDmaInfoMagic;
            priv->Op = EPINPU_CMD_NOP;
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuRender(_In_ CONST HANDLE hContext, _Inout_ DXGKARG_RENDER* p) {
    auto* c = static_cast<ContextObj*>(hContext);
    if (!c || c->Magic != kCtxMagic || !p) return STATUS_INVALID_PARAMETER;
    if (p->pDmaBuffer && p->DmaSize >= 8u) {
        *static_cast<ULONGLONG*>(p->pDmaBuffer) = 0;
        p->pDmaBuffer = static_cast<PUCHAR>(p->pDmaBuffer) + 8;
    }
    if (p->pDmaBufferPrivateData && p->DmaBufferPrivateDataSize >= sizeof(DmaBufPriv)) {
        auto* priv = static_cast<DmaBufPriv*>(p->pDmaBufferPrivateData);
        RtlZeroMemory(priv, sizeof(*priv));
        priv->Magic = kDmaInfoMagic;
        epi::npu::JobDesc parsed = {};
        if (p->pCommand && p->CommandLength >= sizeof(EPINPU_CMD_PACKET)) {
            EPINPU_CMD_PACKET pkt = {};
            __try {
                RtlCopyMemory(&pkt, p->pCommand, sizeof(pkt));
                epi::npu::ParseCommandPacket(&pkt, sizeof(pkt), parsed);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                parsed.op = EPINPU_CMD_NOP;
            }
        }
        priv->Op = parsed.op;
        priv->Token = parsed.token;
        priv->TimeoutMs = parsed.timeoutMs;
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuPatch(_In_ CONST HANDLE, _In_ CONST DXGKARG_PATCH*) { return STATUS_SUCCESS; }

NTSTATUS EnqueueSubmission(Adapter* a, UINT node, UINT fence, BOOLEAN paging, const VOID* privData, UINT privSize) {
    if (!a || !a->Started || node >= epi::npu::kNodes) return STATUS_INVALID_PARAMETER;
    epi::npu::JobDesc job = {};
    job.valid = true;
    job.paging = paging != FALSE;
    job.node = node;
    job.fence = fence;
    job.op = EPINPU_CMD_NOP;
    if (!paging && privData && privSize >= sizeof(DmaBufPriv)) {
        const auto* priv = static_cast<const DmaBufPriv*>(privData);
        if (priv->Magic == kDmaInfoMagic && priv->Op == EPINPU_CMD_WAIT_TOKEN && priv->Token != 0ull) {
            job.op = EPINPU_CMD_WAIT_TOKEN;
            job.token = priv->Token;
            job.timeoutMs = epi::npu::ClampTimeoutMs(priv->TimeoutMs);
        }
    }

    KIRQL irql = PASSIVE_LEVEL;
    KeAcquireSpinLock(&a->QueueLock, &irql);
    const bool ok = a->Tracker.Enqueue(job);
    KeReleaseSpinLock(&a->QueueLock, irql);
    if (!ok) return STATUS_INSUFFICIENT_RESOURCES;
    KeSetEvent(&a->WorkEvent, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuSubmitCommand(_In_ CONST HANDLE hAdapter, _In_ CONST DXGKARG_SUBMITCOMMAND* p) {
    if (!p) return STATUS_INVALID_PARAMETER;
    return EnqueueSubmission(AsAdapter(hAdapter), p->NodeOrdinal, p->SubmissionFenceId, p->Flags.Paging ? TRUE : FALSE,
                             p->pDmaBufferPrivateData, p->DmaBufferPrivateDataSize);
}

NTSTATUS APIENTRY NpuSubmitCommandVirtual(_In_ CONST HANDLE hAdapter, _In_ CONST DXGKARG_SUBMITCOMMANDVIRTUAL* p) {
    if (!p) return STATUS_INVALID_PARAMETER;
    return EnqueueSubmission(AsAdapter(hAdapter), p->NodeOrdinal, p->SubmissionFenceId, p->Flags.Paging ? TRUE : FALSE,
                             p->pDmaBufferPrivateData, p->DmaBufferPrivateDataSize);
}

NTSTATUS APIENTRY NpuPreemptCommand(_In_ CONST HANDLE hAdapter, _In_ CONST DXGKARG_PREEMPTCOMMAND* p) {
    Adapter* a = AsAdapter(hAdapter);
    if (!a || !p || p->NodeOrdinal >= epi::npu::kNodes) return STATUS_INVALID_PARAMETER;
    KIRQL irql = PASSIVE_LEVEL;
    KeAcquireSpinLock(&a->QueueLock, &irql);
    (void)a->Tracker.PreemptNode(p->NodeOrdinal, p->PreemptionFenceId);
    KeReleaseSpinLock(&a->QueueLock, irql);
    KeSetEvent(&a->TokenEvent, IO_NO_INCREMENT, FALSE);
    KeSetEvent(&a->WorkEvent, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuQueryCurrentFence(_In_ CONST HANDLE hAdapter, _Inout_ DXGKARG_QUERYCURRENTFENCE* p) {
    Adapter* a = AsAdapter(hAdapter);
    if (!a || !p || p->NodeOrdinal >= epi::npu::kNodes) return STATUS_INVALID_PARAMETER;
    KIRQL irql = PASSIVE_LEVEL;
    KeAcquireSpinLock(&a->QueueLock, &irql);
    p->CurrentFence = a->Tracker.LastDoneFence(p->NodeOrdinal);
    KeReleaseSpinLock(&a->QueueLock, irql);
    return STATUS_SUCCESS;
}

// ---- Escape, Diagnostics, Reset & Clock DDIs --------------------------------------------------------------------

NTSTATUS APIENTRY NpuEscape(_In_ CONST HANDLE hAdapter, _In_ CONST DXGKARG_ESCAPE* p) {
    Adapter* a = AsAdapter(hAdapter);
    if (!a || !p || !p->pPrivateDriverData || p->PrivateDriverDataSize < sizeof(EPINPU_ESCAPE_HEADER)) {
        return STATUS_NOT_SUPPORTED;
    }
    const auto* hdr = static_cast<const EPINPU_ESCAPE_HEADER*>(p->pPrivateDriverData);
    if (hdr->Magic != EPINPU_ESCAPE_MAGIC) return STATUS_NOT_SUPPORTED;

    if (hdr->Op == EPINPU_ESCAPE_QUERY_INFO) {
        if (p->PrivateDriverDataSize < sizeof(EPINPU_ESCAPE_INFO)) return STATUS_BUFFER_TOO_SMALL;
        auto* info = static_cast<EPINPU_ESCAPE_INFO*>(p->pPrivateDriverData);
        RtlZeroMemory(info, sizeof(*info));
        info->Magic = EPINPU_ESCAPE_MAGIC;
        info->Op = EPINPU_ESCAPE_QUERY_INFO;
        info->Version = EPINPU_ABI_VERSION;
        info->WddmVersion = static_cast<uint32_t>(DXGKDDI_WDDMv2_6);
        info->NodeCount = epi::npu::kNodes;
        info->ActiveJobs = static_cast<uint32_t>(InterlockedCompareExchange(&a->ActiveJobs, 0, 0));
        info->TotalJobsCompleted = static_cast<uint64_t>(InterlockedCompareExchange64(&a->TotalJobsCompleted, 0, 0));
        info->TotalBusyUs = static_cast<uint64_t>(InterlockedCompareExchange64(&a->TotalBusyUs, 0, 0));
        info->SharedMemBytes = kApertureSize;
        info->QaiMaskLow = static_cast<uint32_t>(InterlockedCompareExchange(&a->QaiMaskLow, 0, 0));
        info->QaiMaskHigh = static_cast<uint32_t>(InterlockedCompareExchange(&a->QaiMaskHigh, 0, 0));
        info->LastNotifyStatus = static_cast<uint32_t>(InterlockedCompareExchange(&a->LastNotifyStatus, 0, 0));
        return STATUS_SUCCESS;
    }

    if (hdr->Op == EPINPU_ESCAPE_COMPLETE_JOB) {
        if (p->PrivateDriverDataSize < sizeof(EPINPU_ESCAPE_COMPLETE)) return STATUS_BUFFER_TOO_SMALL;
        auto* comp = static_cast<EPINPU_ESCAPE_COMPLETE*>(p->pPrivateDriverData);
        KIRQL irql = PASSIVE_LEVEL;
        KeAcquireSpinLock(&a->QueueLock, &irql);
        const bool matched = a->Tracker.SignalToken(comp->JobToken);
        const bool wakeActive = a->Tracker.IsActiveCompleted();
        KeReleaseSpinLock(&a->QueueLock, irql);
        if (wakeActive) KeSetEvent(&a->TokenEvent, IO_NO_INCREMENT, FALSE);
        comp->Matched = matched ? 1u : 0u;
        return STATUS_SUCCESS;
    }

    return STATUS_NOT_SUPPORTED;
}

NTSTATUS APIENTRY NpuCollectDbgInfo(_In_ CONST HANDLE, _In_ CONST DXGKARG_COLLECTDBGINFO*) { return STATUS_SUCCESS; }

NTSTATUS APIENTRY NpuQueryDependentEngineGroup(_In_ CONST HANDLE, _Inout_ DXGKARG_QUERYDEPENDENTENGINEGROUP* p) {
    if (!p || p->NodeOrdinal >= epi::npu::kNodes) return STATUS_INVALID_PARAMETER;
    p->DependentNodeOrdinalMask = 0;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuQueryEngineStatus(_In_ CONST HANDLE, _Inout_ DXGKARG_QUERYENGINESTATUS* p) {
    if (!p || p->NodeOrdinal >= epi::npu::kNodes) return STATUS_INVALID_PARAMETER;
    p->EngineStatus.Responsive = 1;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuResetEngine(_In_ CONST HANDLE hAdapter, _Inout_ DXGKARG_RESETENGINE* p) {
    Adapter* a = AsAdapter(hAdapter);
    if (!a || !p || p->NodeOrdinal >= epi::npu::kNodes) return STATUS_INVALID_PARAMETER;
    KIRQL irql = PASSIVE_LEVEL;
    KeAcquireSpinLock(&a->QueueLock, &irql);
    p->LastAbortedFenceId = a->Tracker.LastDoneFence(p->NodeOrdinal);
    KeReleaseSpinLock(&a->QueueLock, irql);
    KeSetEvent(&a->TokenEvent, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuResetFromTimeout(_In_ CONST HANDLE hAdapter) {
    Adapter* a = AsAdapter(hAdapter);
    if (a) KeSetEvent(&a->TokenEvent, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuRestartFromTimeout(_In_ CONST HANDLE) { return STATUS_SUCCESS; }

NTSTATUS APIENTRY NpuCancelCommand(_In_ CONST HANDLE hAdapter, _In_ CONST DXGKARG_CANCELCOMMAND* p) {
    Adapter* a = AsAdapter(hAdapter);
    if (!a || !p) return STATUS_INVALID_PARAMETER;

    UINT node = epi::npu::kNodeCompute;
    if (p->hContext) {
        const auto* ctx = static_cast<const ContextObj*>(p->hContext);
        if (ctx->Magic == kCtxMagic && ctx->Node < epi::npu::kNodes) {
            node = ctx->Node;
        }
    }

    UINT64 token = 0ull;
    if (p->pDmaBufferPrivateData && p->DmaBufferPrivateDataSize >= sizeof(DmaBufPriv)) {
        const UINT start = p->DmaBufferPrivateDataSubmissionStartOffset;
        const UINT end = p->DmaBufferPrivateDataSubmissionEndOffset > start
                             ? p->DmaBufferPrivateDataSubmissionEndOffset
                             : p->DmaBufferPrivateDataSize;
        if (start <= p->DmaBufferPrivateDataSize && end <= p->DmaBufferPrivateDataSize &&
            (end - start) >= sizeof(DmaBufPriv)) {
            const auto* priv = reinterpret_cast<const DmaBufPriv*>(
                static_cast<const UCHAR*>(p->pDmaBufferPrivateData) + start);
            if (priv->Magic == kDmaInfoMagic && priv->Op == EPINPU_CMD_WAIT_TOKEN && priv->Token != 0ull) {
                token = priv->Token;
            }
        }
    }

    KIRQL irql = PASSIVE_LEVEL;
    KeAcquireSpinLock(&a->QueueLock, &irql);
    (void)a->Tracker.CancelCommand(node, token);
    const bool wakeActive = a->Tracker.IsActiveCompleted();
    KeReleaseSpinLock(&a->QueueLock, irql);

    if (wakeActive) KeSetEvent(&a->TokenEvent, IO_NO_INCREMENT, FALSE);
    KeSetEvent(&a->WorkEvent, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuCalibrateGpuClock(_In_ CONST HANDLE, _In_ UINT NodeOrdinal, _In_ UINT,
                                       _Out_ DXGKARG_CALIBRATEGPUCLOCK* p) {
    if (!p || NodeOrdinal >= epi::npu::kNodes) return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(p, sizeof(*p));
    LARGE_INTEGER freq = {};
    const LARGE_INTEGER qpc = KeQueryPerformanceCounter(&freq);
    p->GpuFrequency = static_cast<ULONGLONG>(freq.QuadPart);
    p->GpuClockCounter = static_cast<ULONGLONG>(qpc.QuadPart);
    p->CpuClockCounter = static_cast<ULONGLONG>(qpc.QuadPart);
    return STATUS_SUCCESS;
}

VOID APIENTRY NpuSetStablePowerState(_In_ CONST HANDLE, _In_ CONST DXGKARG_SETSTABLEPOWERSTATE*) {}

NTSTATUS APIENTRY NpuFormatHistoryBuffer(_In_ CONST HANDLE, _In_ DXGKARG_FORMATHISTORYBUFFER*) { return STATUS_SUCCESS; }

NTSTATUS APIENTRY NpuSetVirtualMachineData(_In_ CONST HANDLE, _In_ CONST DXGKARG_SETVIRTUALMACHINEDATA*) {
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuNotifyAcpiEvent(_In_ CONST HANDLE, _In_ DXGK_EVENT_TYPE, _In_ ULONG, _In_ PVOID, _Out_ PULONG) {
    return STATUS_NOT_SUPPORTED;
}

VOID APIENTRY NpuControlEtwLogging(_In_ BOOLEAN, _In_ ULONG, _In_ UCHAR) {}

NTSTATUS APIENTRY NpuQueryDiagnosticTypesSupport(_In_ PVOID, _Inout_ DXGKARG_QUERYDIAGNOSTICTYPESSUPPORT* p) {
    if (!p) return STATUS_INVALID_PARAMETER;
    p->NoninvasiveTypes.Value = 0;
    p->InvasiveTypes.Value = 0;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuControlDiagnosticReporting(_In_ PVOID, _In_ DXGKARG_CONTROLDIAGNOSTICREPORTING*) {
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY NpuBeginExclusiveAccess(_In_ CONST HANDLE, _In_ DXGKARG_BEGINEXCLUSIVEACCESS*) { return STATUS_SUCCESS; }

NTSTATUS APIENTRY NpuEndExclusiveAccess(_In_ CONST HANDLE, _In_ DXGKARG_ENDEXCLUSIVEACCESS*) { return STATUS_SUCCESS; }

}  // namespace

extern "C" NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath) {
    DRIVER_INITIALIZATION_DATA d = {};
    d.Version = DXGKDDI_INTERFACE_VERSION_WDDM2_6;

    // Core PnP & lifecycle
    d.DxgkDdiAddDevice = NpuAddDevice;
    d.DxgkDdiStartDevice = NpuStartDevice;
    d.DxgkDdiStopDevice = NpuStopDevice;
    d.DxgkDdiRemoveDevice = NpuRemoveDevice;
    d.DxgkDdiResetDevice = NpuResetDevice;
    d.DxgkDdiUnload = NpuUnload;
    d.DxgkDdiSetPowerState = NpuSetPowerState;
    d.DxgkDdiDispatchIoRequest = NpuDispatchIoRequest;
    d.DxgkDdiInterruptRoutine = NpuInterruptRoutine;
    d.DxgkDdiDpcRoutine = NpuDpcRoutine;
    d.DxgkDdiQueryChildRelations = NpuQueryChildRelations;
    d.DxgkDdiQueryChildStatus = NpuQueryChildStatus;
    d.DxgkDdiQueryDeviceDescriptor = NpuQueryDeviceDescriptor;

    // MCDM ComputeOnly adapter, memory, scheduling & telemetry
    d.DxgkDdiQueryAdapterInfo = NpuQueryAdapterInfo;
    d.DxgkDdiGetNodeMetadata = NpuGetNodeMetadata;
    d.DxgkDdiCreateProcess = NpuCreateProcess;
    d.DxgkDdiDestroyProcess = NpuDestroyProcess;
    d.DxgkDdiGetRootPageTableSize = NpuGetRootPageTableSize;
    d.DxgkDdiSetRootPageTable = NpuSetRootPageTable;
    d.DxgkDdiCreateDevice = NpuCreateDevice;
    d.DxgkDdiDestroyDevice = NpuDestroyDevice;
    d.DxgkDdiCreateContext = NpuCreateContext;
    d.DxgkDdiDestroyContext = NpuDestroyContext;
    d.DxgkDdiCreateAllocation = NpuCreateAllocation;
    d.DxgkDdiDestroyAllocation = NpuDestroyAllocation;
    d.DxgkDdiDescribeAllocation = NpuDescribeAllocation;
    d.DxgkDdiGetStandardAllocationDriverData = NpuGetStandardAllocationDriverData;
    d.DxgkDdiOpenAllocation = NpuOpenAllocation;
    d.DxgkDdiCloseAllocation = NpuCloseAllocation;
    d.DxgkDdiBuildPagingBuffer = NpuBuildPagingBuffer;
    d.DxgkDdiRender = NpuRender;
    d.DxgkDdiPatch = NpuPatch;
    d.DxgkDdiSubmitCommand = NpuSubmitCommand;
    d.DxgkDdiSubmitCommandVirtual = NpuSubmitCommandVirtual;
    d.DxgkDdiPreemptCommand = NpuPreemptCommand;
    d.DxgkDdiQueryCurrentFence = NpuQueryCurrentFence;
    d.DxgkDdiQueryDependentEngineGroup = NpuQueryDependentEngineGroup;
    d.DxgkDdiQueryEngineStatus = NpuQueryEngineStatus;
    d.DxgkDdiResetEngine = NpuResetEngine;
    d.DxgkDdiResetFromTimeout = NpuResetFromTimeout;
    d.DxgkDdiRestartFromTimeout = NpuRestartFromTimeout;
    d.DxgkDdiCancelCommand = NpuCancelCommand;
    d.DxgkDdiEscape = NpuEscape;
    d.DxgkDdiCollectDbgInfo = NpuCollectDbgInfo;
    d.DxgkDdiCalibrateGpuClock = NpuCalibrateGpuClock;
    d.DxgkDdiSetStablePowerState = NpuSetStablePowerState;
    d.DxgkDdiFormatHistoryBuffer = NpuFormatHistoryBuffer;
    d.DxgkDdiSetVirtualMachineData = NpuSetVirtualMachineData;
    d.DxgkDdiNotifyAcpiEvent = NpuNotifyAcpiEvent;
    d.DxgkDdiControlEtwLogging = NpuControlEtwLogging;
    d.DxgkDdiQueryDiagnosticTypesSupport = NpuQueryDiagnosticTypesSupport;
    d.DxgkDdiControlDiagnosticReporting = NpuControlDiagnosticReporting;
    d.DxgkDdiBeginExclusiveAccess = NpuBeginExclusiveAccess;
    d.DxgkDdiEndExclusiveAccess = NpuEndExclusiveAccess;

    return DxgkInitialize(DriverObject, RegistryPath, &d);
}
