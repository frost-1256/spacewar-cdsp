// SPDX-License-Identifier: MIT
// Shared user/kernel IOCTL contract for \\.\EpiCdsp (EpiCdsp.sys <-> libcdsprpc.dll / epicdspctl.exe).
#pragma once
#include "../rpc/cdsp_smmu_guard.hxx"
#include "../rpc/frpc_wire.hxx"

#define EPICDSP_VERSION    1u
#define EPICDSP_WIN32_PATH L"\\\\.\\EpiCdsp"

#define EPICDSP_CTL(function) CTL_CODE(FILE_DEVICE_UNKNOWN, function, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA)

#define IOCTL_EPICDSP_PROBE_SMMU  EPICDSP_CTL(0xA01)  // out: epi::cdsp::smmu::Report (read-only)
#define IOCTL_EPICDSP_STATUS      EPICDSP_CTL(0xA02)  // out: EPICDSP_STATUS
#define IOCTL_EPICDSP_LOG         EPICDSP_CTL(0xA03)  // in: UINT32 first, out: EPICDSP_LOG
#define IOCTL_EPICDSP_INIT_ATTACH EPICDSP_CTL(0xA04)  // in(opt): EPICDSP_INIT_ATTACH_IN, out: EPICDSP_INIT_ATTACH_OUT
#define IOCTL_EPICDSP_INIT_CREATE EPICDSP_CTL(0xA05)  // in: EPICDSP_INIT_CREATE_IN, out: EPICDSP_INIT_CREATE_OUT
#define IOCTL_EPICDSP_INVOKE      EPICDSP_CTL(0xA06)  // in/out: EPICDSP_INVOKE_REQ
#define IOCTL_EPICDSP_MMAP        EPICDSP_CTL(0xA07)  // in: EPICDSP_MMAP_IN, out: EPICDSP_MMAP_OUT
#define IOCTL_EPICDSP_MUNMAP      EPICDSP_CTL(0xA08)  // in: EPICDSP_MUNMAP_IN, out: EPICDSP_MUNMAP_OUT

// Flags for EPICDSP_INIT_CREATE_IN.Flags
#define EPICDSP_CREATE_UNSIGNED      0x00000008u  // FASTRPC_MODE_UNSIGNED_MODULE (uses fastrpc_shell_unsigned_3)
#define EPICDSP_CREATE_USE_VCM       0x00000010u  // Request qcsmmu7325.sys Vcm* Stage-1 mapping on session CB
#define EPICDSP_CREATE_SIX_ATTR_ARGS 0x00000020u  // Pass in=6 (explicit attrs+siglen args) on INIT_CREATE_ATTR
#define EPICDSP_CREATE_NO_LISTENER   0x00000040u  // Skip starting cdsp_default_listener reverse-tunnel thread

// Flags for EPICDSP_MMAP_IN.Flags
#define EPICDSP_MMAP_DSP_MAP         0x00000001u  // Also register buffer on DSP via FASTRPC_RMID_INIT_MEM_MAP (10)
#define EPICDSP_MMAP_LEGACY_MMAP     0x00000002u  // Use FASTRPC_RMID_INIT_MMAP (4) instead of INIT_MEM_MAP (10)

enum EPICDSP_DRIVER_STATE : uint32_t {
    EpiCdspIdle = 0,
    EpiCdspWaitingChannel = 1,
    EpiCdspConnected = 2,
    EpiCdspSmmuRefused = 3,
    EpiCdspAutoBlocked = 4,
};

struct EPICDSP_STATUS {
    uint32_t Version;
    uint32_t DriverState;      // EPICDSP_DRIVER_STATE
    uint32_t GlinkConnected;   // 1 if "cdsp"/"fastrpcglink-apps-dsp" is open
    uint32_t AutoGuardTripped; // 1 if AutoGuard blocked auto-connect
    uint32_t ActiveSessions;
    uint32_t UsedCbMask;       // bit i => CB (25 + i) allocated to a session
    uint32_t InFlightCalls;
    uint32_t AbandonedCalls;
    uint32_t TotalInvokes;
    uint32_t ReverseRequests;
    uint32_t AppsMemAllocs;
    uint32_t LogNext;
    uint64_t AppsMemBytes;
    int32_t  LastNtStatus;
    uint32_t Reserved;
    epi::cdsp::smmu::Report Smmu;
};

struct EPICDSP_LOG_LINE {
    uint32_t Number;
    uint32_t TimeMs;
    int32_t  Result;
    uint32_t Value;
    char     Name[20];
    char     Path[108];
};

#define EPICDSP_LOG_LINES 28u
struct EPICDSP_LOG {
    uint32_t Count;
    uint32_t Lost;
    EPICDSP_LOG_LINE Lines[EPICDSP_LOG_LINES];
};

struct EPICDSP_INIT_ATTACH_IN {
    uint32_t Flags;            // optional: EPICDSP_CREATE_NO_LISTENER
    uint32_t TimeoutMs;        // 0 => default 5000 ms
};

struct EPICDSP_INIT_ATTACH_OUT {
    uint32_t ClientId;
    uint32_t Sid;
    uint32_t Bank;
    uint32_t ListenerStarted;
    int32_t  DspResult;
    uint32_t Reserved;
};

struct EPICDSP_INIT_CREATE_IN {
    uint32_t Flags;            // EPICDSP_CREATE_UNSIGNED | ...
    uint32_t ImemSize;         // 0 => default 4 MiB (page aligned)
    uint32_t TimeoutMs;        // 0 => default 10000 ms
    uint32_t SigLen;           // optional test-sig length (0 for unsigned/default)
    char     ProcName[64];     // NUL-terminated process name (empty => "epicdsp")
    char     ShellName[64];    // NUL-terminated filename under C:\ProgramData\spacewar-cdsp\ (empty => default shell)
};

struct EPICDSP_INIT_CREATE_OUT {
    uint32_t ClientId;
    uint32_t Sid;
    uint32_t Bank;
    uint32_t UsingVcm;         // 1 if qcsmmu7325 Vcm* active on CB, 0 if bypass < 4 GiB
    uint64_t ImemDevAddr;
    uint64_t ImemSize;
    uint32_t ShellSize;
    uint32_t ListenerStarted;
    int32_t  DspResult;
    uint32_t Reserved;
};

struct EPICDSP_INVOKE_ARG {
    uint64_t UserPtr;          // user-mode VA (for inBufs/outBufs)
    uint32_t Length;           // byte length
    int32_t  Fd;               // >= 0 for MMAP-backed DMA buffer / handle, -1 for normal user buffer
    uint32_t Offset;           // offset within FD buffer
    uint32_t Flags;            // reserved (0)
};

struct EPICDSP_INVOKE_REQ {
    uint32_t Handle;           // DSP remote handle (0 = remotectl, 1 = process group, >= 4 = user handle)
    uint32_t Scalars;          // REMOTE_SCALARS_MAKEX(attr, method, in, out, inHandles, outHandles)
    uint32_t TimeoutMs;        // 0 => default 10000 ms
    uint32_t ArgCount;         // must match ScalarsTotal(Scalars), <= 64
    int32_t  DspResult;        // out: DSP return code
    uint32_t CallStatus;       // out: epi::frpc::CallStatus
    EPICDSP_INVOKE_ARG Args[epi::frpc::kMaxCallArgs];
};

struct EPICDSP_MMAP_IN {
    uint32_t Flags;            // EPICDSP_MMAP_*
    uint32_t Attrs;            // FastRPC memory attributes
    uint64_t Length;           // requested byte size (page-aligned up by driver)
    uint64_t DspVaddrIn;       // optional requested DSP VA (0 for auto)
};

struct EPICDSP_MMAP_OUT {
    int32_t  Fd;               // session-local buffer FD (> 0)
    int32_t  DspResult;        // DSP return code if EPICDSP_MMAP_DSP_MAP was set
    uint64_t DevAddr;          // CDSP device address (addr32 | (sid & 0xF) << 32)
    uint64_t DspVaddr;         // DSP-side virtual address returned by INIT_MEM_MAP / INIT_MMAP
    uint64_t Length;           // actual page-aligned byte length
    uint64_t UserAddress;      // reserved (0 unless mapped to user space)
};

struct EPICDSP_MUNMAP_IN {
    int32_t  Fd;               // FD returned by IOCTL_EPICDSP_MMAP
    uint32_t Flags;            // EPICDSP_MMAP_LEGACY_MMAP if mapped with legacy INIT_MMAP
    uint64_t DspVaddr;         // DSP VA returned by IOCTL_EPICDSP_MMAP
    uint64_t Length;           // length returned by IOCTL_EPICDSP_MMAP
};

struct EPICDSP_MUNMAP_OUT {
    int32_t  DspResult;
    uint32_t Reserved;
};
