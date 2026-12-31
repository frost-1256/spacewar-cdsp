// SPDX-License-Identifier: MIT
// Optional qcsmmu7325.sys Vcm* kernel interface client for SM7325 CDSP FastRPC context banks (CB25..CB37).
//
// Client ID = 0x17 (FASTRPC, S1_COMPUTE_0_1..13), IOVA pool = 0x80000000..0xF8000000 (size 0x78000000,
// matching spacewar.dts qcom,iommu-dma-addr-pool).
// Always runs at PASSIVE_LEVEL. Never writes to SMMU registers directly.
#pragma once
#include <ntifs.h>
#include <stddef.h>
#include <stdint.h>

#include "../common/cdsp_soc_profile.hxx"

namespace epi::cdsp::vcm {

constexpr GUID kClass = {0x36079AE4, 0x78E8, 0x452D, {0xAF, 0x50, 0x0C, 0xFF, 0x78, 0xB2, 0xF1, 0xCA}};
constexpr GUID kInterface = {0xB7DDB2A6, 0x7C10, 0x4129, {0x81, 0xCC, 0x4B, 0xC5, 0x2B, 0x48, 0xED, 0x95}};
constexpr USHORT kSize = 0x190;
constexpr USHORT kVersion = 0;
constexpr ULONG kTag = 0x49554D4Du;  // 'MMUI'
constexpr ULONG64 kNoAddress = 1ull;

constexpr ULONG kClientFastrpc = kActiveCdspSocProfile.smmuClientFastrpc;
constexpr ULONG kMaxRecords = 12u;  // 8 + 12 * 24 = 0x128 bytes
constexpr ULONG64 kPoolStart = kActiveCdspSocProfile.vcmPoolStart;
constexpr ULONG64 kPoolSize = kActiveCdspSocProfile.vcmPoolSize;
constexpr ULONG64 kReserveUnit = 0x4000ull;
constexpr ULONG kReserveFlags = 0x1E1u;  // read/write, non-cached

struct BankRecord {
    UCHAR Bank;
    void* Handle;
    ULONG Flags;
};
struct BankList {
    ULONG64 Count;
    BankRecord Record[kMaxRecords];
};
static_assert(sizeof(BankRecord) == 0x18 && sizeof(BankList) == 0x128, "qcsmmu BankList layout");

struct Interface {
    USHORT Size, Version;
    void* Context;
    void (*Reference)(void* context);
    void (*Dereference)(void* context);
    ULONG Tag;
    NTSTATUS (*SetState)(void* context, BOOLEAN on);
    NTSTATUS (*GetContextBankConfig)(void* context, ULONG client, BankList* out);
    void* Unused38[3];
    void* (*VcmCreate)(ULONG64 start, ULONG64 size, ULONG flags);
    NTSTATUS (*VcmFree)(void* vcm);
    void* (*VcmReserve)(void* vcm, ULONG64 size, ULONG flags);
    void* Unused68[2];
    NTSTATUS (*VcmUnreserve)(void* reservation);
    void* Unused80[2];
    NTSTATUS (*VcmBack)(void* reservation, PMDL mdl);
    NTSTATUS (*VcmUnBack)(void* reservation);
    void* (*VcmAssoc)(void* vcm, void* bank, ULONG flags);
    NTSTATUS (*VcmDisassoc)(void* association);
    NTSTATUS (*VcmActivate)(void* association);
    NTSTATUS (*VcmDeactivate)(void* association);
    ULONG64 (*VcmGetDevAddr)(void* reservation);
    void* UnusedC8[23];
    BOOLEAN (*IsIommu)(void);
    void* Unused188;
};
static_assert(sizeof(Interface) == kSize, "qcsmmu Interface layout");

struct SessionVcm {
    PFILE_OBJECT File = nullptr;
    Interface I = {};
    bool Queried = false;
    void* BankHandle = nullptr;
    void* Vcm = nullptr;
    void* Assoc = nullptr;
    bool Powered = false;
    bool Active = false;
    uint32_t Bank = 0;
};

struct Reservation {
    void* Handle = nullptr;
    uint64_t Iova = 0;
    bool Backed = false;
};

inline bool Complete(const Interface& i) {
    return i.Dereference && i.SetState && i.GetContextBankConfig && i.VcmCreate && i.VcmFree && i.VcmReserve && i.VcmUnreserve &&
           i.VcmBack && i.VcmUnBack && i.VcmAssoc && i.VcmDisassoc && i.VcmActivate && i.VcmDeactivate && i.VcmGetDevAddr && i.IsIommu;
}

inline NTSTATUS VcmQueryComplete(PDEVICE_OBJECT, PIRP, PVOID context) {
    KeSetEvent(static_cast<PKEVENT>(context), IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

inline NTSTATUS QueryInterface(PDEVICE_OBJECT device, Interface* out) {
    KEVENT done;
    KeInitializeEvent(&done, NotificationEvent, FALSE);
    PIRP irp = IoAllocateIrp(device->StackSize, FALSE);
    if (!irp) return STATUS_INSUFFICIENT_RESOURCES;
    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    irp->IoStatus.Information = 0;
    PIO_STACK_LOCATION next = IoGetNextIrpStackLocation(irp);
    next->MajorFunction = IRP_MJ_PNP;
    next->MinorFunction = IRP_MN_QUERY_INTERFACE;
    next->Parameters.QueryInterface.InterfaceType = &kInterface;
    next->Parameters.QueryInterface.Size = kSize;
    next->Parameters.QueryInterface.Version = kVersion;
    next->Parameters.QueryInterface.Interface = reinterpret_cast<PINTERFACE>(out);
    next->Parameters.QueryInterface.InterfaceSpecificData = nullptr;
    IoSetCompletionRoutine(irp, VcmQueryComplete, &done, TRUE, TRUE, TRUE);
    NTSTATUS st = IoCallDriver(device, irp);
    if (st == STATUS_PENDING) {
        (void)KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, nullptr);
        st = irp->IoStatus.Status;
    }
    IoFreeIrp(irp);
    return st;
}

inline void Close(SessionVcm& s) {
    if (s.Active && s.I.VcmDeactivate && s.Assoc) (void)s.I.VcmDeactivate(s.Assoc);
    s.Active = false;
    if (s.Powered && s.I.SetState) (void)s.I.SetState(s.I.Context, FALSE);
    s.Powered = false;
    if (s.Assoc && s.I.VcmDisassoc) (void)s.I.VcmDisassoc(s.Assoc);
    s.Assoc = nullptr;
    if (s.Vcm && s.I.VcmFree) (void)s.I.VcmFree(s.Vcm);
    s.Vcm = nullptr;
    if (s.Queried && s.I.Dereference) s.I.Dereference(s.I.Context);
    s.Queried = false;
    if (s.File) ObDereferenceObject(s.File);
    s.File = nullptr;
    s.BankHandle = nullptr;
    s.Bank = 0;
}

// Acquires a specific CDSP CB (25..37) from qcsmmu7325.sys and activates a VCM pool [0x80000000, 0xF8000000).
inline NTSTATUS OpenAndActivate(SessionVcm& s, uint32_t bank) {
    Close(s);
    PWSTR list = nullptr;
    NTSTATUS st = IoGetDeviceInterfaces(&kClass, nullptr, 0, &list);
    if (!NT_SUCCESS(st)) return st;
    if (!list || !list[0]) {
        if (list) ExFreePool(list);
        return STATUS_NOT_FOUND;
    }

    UNICODE_STRING name;
    RtlInitUnicodeString(&name, list);
    PDEVICE_OBJECT device = nullptr;
    st = IoGetDeviceObjectPointer(&name, FILE_ALL_ACCESS, &s.File, &device);
    ExFreePool(list);
    if (!NT_SUCCESS(st)) {
        s.File = nullptr;
        return st;
    }

    st = QueryInterface(device, &s.I);
    if (!NT_SUCCESS(st)) {
        Close(s);
        return st;
    }
    s.Queried = true;
    if (s.I.Size != kSize || s.I.Version != kVersion || s.I.Tag != kTag || !Complete(s.I) || s.I.IsIommu()) {
        Close(s);
        return STATUS_REVISION_MISMATCH;
    }

    // Note: qcsmmu7325 returns up to 12 records in a 0x128-byte BankList for Client 0x17.
    BankList banks = {};
    st = s.I.GetContextBankConfig(s.I.Context, kClientFastrpc, &banks);
    if (!NT_SUCCESS(st)) {
        Close(s);
        return st;
    }
    const ULONG count = banks.Count > kMaxRecords ? kMaxRecords : static_cast<ULONG>(banks.Count);
    for (ULONG i = 0; i < count; ++i) {
        if (banks.Record[i].Bank == bank && banks.Record[i].Handle) {
            s.BankHandle = banks.Record[i].Handle;
            break;
        }
    }
    if (!s.BankHandle) {
        Close(s);
        return STATUS_NOT_FOUND;
    }

    s.Vcm = s.I.VcmCreate(kPoolStart, kPoolSize, 0);
    if (!s.Vcm) {
        Close(s);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    s.Assoc = s.I.VcmAssoc(s.Vcm, s.BankHandle, 0);
    if (!s.Assoc) {
        Close(s);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    st = s.I.SetState(s.I.Context, TRUE);
    if (!NT_SUCCESS(st)) {
        Close(s);
        return st;
    }
    s.Powered = true;
    st = s.I.VcmActivate(s.Assoc);
    if (!NT_SUCCESS(st)) {
        Close(s);
        return st;
    }
    s.Active = true;
    s.Bank = bank;
    return STATUS_SUCCESS;
}

inline NTSTATUS MapMdl(SessionVcm& s, PMDL mdl, uint64_t size, Reservation& out) {
    out = Reservation{};
    if (!s.Active || !mdl || !size || size > kPoolSize) return STATUS_INVALID_PARAMETER;
    const ULONG64 aligned = (size + kReserveUnit - 1ull) & ~(kReserveUnit - 1ull);
    out.Handle = s.I.VcmReserve(s.Vcm, aligned, kReserveFlags);
    if (!out.Handle) return STATUS_INSUFFICIENT_RESOURCES;
    const NTSTATUS st = s.I.VcmBack(out.Handle, mdl);
    if (!NT_SUCCESS(st)) {
        (void)s.I.VcmUnreserve(out.Handle);
        out = Reservation{};
        return st;
    }
    out.Backed = true;
    const ULONG64 addr = s.I.VcmGetDevAddr(out.Handle);
    if (addr == kNoAddress || addr < kPoolStart || (addr & 0xFFFull) != 0 || addr > 0xFFFFFFFFull - size) {
        (void)s.I.VcmUnBack(out.Handle);
        (void)s.I.VcmUnreserve(out.Handle);
        out = Reservation{};
        return STATUS_UNSUCCESSFUL;
    }
    out.Iova = addr;
    return STATUS_SUCCESS;
}

inline void UnmapMdl(SessionVcm& s, Reservation& r) {
    if (!r.Handle) return;
    if (r.Backed && s.I.VcmUnBack) (void)s.I.VcmUnBack(r.Handle);
    if (s.I.VcmUnreserve) (void)s.I.VcmUnreserve(r.Handle);
    r = Reservation{};
}

}  // namespace epi::cdsp::vcm
