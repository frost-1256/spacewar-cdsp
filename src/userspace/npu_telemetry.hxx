// SPDX-License-Identifier: MIT
// Dynamic, fail-open EpiNpu MCDM Node-0 telemetry client & probe helper.
// Uses ONLY LoadLibraryW("gdi32.dll") (+ optional dynamic DXCore.dll fallback) so callers
// such as libcdsprpc.dll maintain strictly inbox KERNEL32.dll static imports.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef NTDDI_VERSION
#define NTDDI_VERSION 0x0A00000C
#endif
#include <windows.h>

typedef _Return_type_success_(return >= 0) LONG NTSTATUS;
#pragma warning(push)
#pragma warning(disable : 4201)
#include <d3dkmthk.h>
#pragma warning(pop)

#include <stdint.h>

#include "../npu/epinpu_escape.h"
#include "cdsprpc_core.hxx"

namespace epi::cdsprpc::npu_client {

// Matches DmaBufPriv in src/npu/epinpu.cxx (Magic = 'EPND').
constexpr uint32_t kEpiNpuSubmitMagic = 0x444E5045u;
constexpr uint32_t kMaxEnumAdapters = 16u;
constexpr uint32_t kDefaultPulseTimeoutMs = 500u;

struct SubmitPriv {
    uint32_t Magic;
    uint32_t Op;
    uint64_t Token;
    uint32_t TimeoutMs;
    uint32_t Reserved;
};

using PFN_EnumAdapters2 = NTSTATUS(APIENTRY*)(D3DKMT_ENUMADAPTERS2*);
using PFN_EnumAdapters3 = NTSTATUS(APIENTRY*)(D3DKMT_ENUMADAPTERS3*);
using PFN_OpenAdapterFromLuid = NTSTATUS(APIENTRY*)(D3DKMT_OPENADAPTERFROMLUID*);
using PFN_CloseAdapter = NTSTATUS(APIENTRY*)(const D3DKMT_CLOSEADAPTER*);
using PFN_CreateDevice = NTSTATUS(APIENTRY*)(D3DKMT_CREATEDEVICE*);
using PFN_DestroyDevice = NTSTATUS(APIENTRY*)(const D3DKMT_DESTROYDEVICE*);
using PFN_CreateContextVirtual = NTSTATUS(APIENTRY*)(D3DKMT_CREATECONTEXTVIRTUAL*);
using PFN_DestroyContext = NTSTATUS(APIENTRY*)(const D3DKMT_DESTROYCONTEXT*);
using PFN_SubmitCommand = NTSTATUS(APIENTRY*)(const D3DKMT_SUBMITCOMMAND*);
using PFN_Escape = NTSTATUS(APIENTRY*)(const D3DKMT_ESCAPE*);

struct KmtThunks {
    HMODULE gdi = nullptr;
    PFN_EnumAdapters2 EnumAdapters2 = nullptr;
    PFN_EnumAdapters3 EnumAdapters3 = nullptr;
    PFN_OpenAdapterFromLuid OpenLuid = nullptr;
    PFN_CloseAdapter CloseAdapter = nullptr;
    PFN_CreateDevice CreateDevice = nullptr;
    PFN_DestroyDevice DestroyDevice = nullptr;
    PFN_CreateContextVirtual CreateContextVirtual = nullptr;
    PFN_DestroyContext DestroyContext = nullptr;
    PFN_SubmitCommand SubmitCommand = nullptr;
    PFN_Escape Escape = nullptr;

    bool Load() noexcept {
        if (!gdi) gdi = LoadLibraryW(L"gdi32.dll");
        if (!gdi) return false;
        EnumAdapters2 = reinterpret_cast<PFN_EnumAdapters2>(GetProcAddress(gdi, "D3DKMTEnumAdapters2"));
        EnumAdapters3 = reinterpret_cast<PFN_EnumAdapters3>(GetProcAddress(gdi, "D3DKMTEnumAdapters3"));
        OpenLuid = reinterpret_cast<PFN_OpenAdapterFromLuid>(GetProcAddress(gdi, "D3DKMTOpenAdapterFromLuid"));
        CloseAdapter = reinterpret_cast<PFN_CloseAdapter>(GetProcAddress(gdi, "D3DKMTCloseAdapter"));
        CreateDevice = reinterpret_cast<PFN_CreateDevice>(GetProcAddress(gdi, "D3DKMTCreateDevice"));
        DestroyDevice = reinterpret_cast<PFN_DestroyDevice>(GetProcAddress(gdi, "D3DKMTDestroyDevice"));
        CreateContextVirtual = reinterpret_cast<PFN_CreateContextVirtual>(GetProcAddress(gdi, "D3DKMTCreateContextVirtual"));
        DestroyContext = reinterpret_cast<PFN_DestroyContext>(GetProcAddress(gdi, "D3DKMTDestroyContext"));
        SubmitCommand = reinterpret_cast<PFN_SubmitCommand>(GetProcAddress(gdi, "D3DKMTSubmitCommand"));
        Escape = reinterpret_cast<PFN_Escape>(GetProcAddress(gdi, "D3DKMTEscape"));
        return OpenLuid && CloseAdapter && CreateDevice && DestroyDevice && CreateContextVirtual && DestroyContext && SubmitCommand &&
               Escape && (EnumAdapters3 || EnumAdapters2);
    }
};

inline bool ProbeAdapterEscape(const KmtThunks& kmt, D3DKMT_HANDLE hAdapter, EPINPU_ESCAPE_INFO* outInfo) noexcept {
    EPINPU_ESCAPE_INFO info = {};
    info.Magic = EPINPU_ESCAPE_MAGIC;
    info.Op = EPINPU_ESCAPE_QUERY_INFO;
    D3DKMT_ESCAPE esc = {};
    esc.hAdapter = hAdapter;
    esc.Type = D3DKMT_ESCAPE_DRIVERPRIVATE;
    esc.pPrivateDriverData = &info;
    esc.PrivateDriverDataSize = sizeof(info);
    if (kmt.Escape(&esc) >= 0 && info.Magic == EPINPU_ESCAPE_MAGIC) {
        if (outInfo) *outInfo = info;
        return true;
    }
    return false;
}

inline bool FindEpiNpuAdapter(const KmtThunks& kmt, LUID& outLuid, EPINPU_ESCAPE_INFO* outInfo) noexcept {
    D3DKMT_ADAPTERINFO infos[kMaxEnumAdapters] = {};

    // Prefer D3DKMTEnumAdapters3 with IncludeComputeOnly=1 (MCDM ComputeOnly adapters are hidden by EnumAdapters2).
    if (kmt.EnumAdapters3) {
        D3DKMT_ENUMADAPTERS3 e3 = {};
        e3.Filter.IncludeComputeOnly = 1;
        e3.NumAdapters = kMaxEnumAdapters;
        e3.pAdapters = infos;
        if (kmt.EnumAdapters3(&e3) >= 0) {
            const ULONG count = e3.NumAdapters <= kMaxEnumAdapters ? e3.NumAdapters : kMaxEnumAdapters;
            bool found = false;
            for (ULONG i = 0; i < count; ++i) {
                if (!found && ProbeAdapterEscape(kmt, infos[i].hAdapter, outInfo)) {
                    outLuid = infos[i].AdapterLuid;
                    found = true;
                }
                D3DKMT_CLOSEADAPTER cl = {infos[i].hAdapter};
                (void)kmt.CloseAdapter(&cl);
            }
            if (found) return true;
        }
    }

    if (kmt.EnumAdapters2) {
        D3DKMT_ENUMADAPTERS2 e2 = {};
        e2.NumAdapters = kMaxEnumAdapters;
        e2.pAdapters = infos;
        if (kmt.EnumAdapters2(&e2) >= 0) {
            const ULONG count = e2.NumAdapters <= kMaxEnumAdapters ? e2.NumAdapters : kMaxEnumAdapters;
            bool found = false;
            for (ULONG i = 0; i < count; ++i) {
                if (!found && ProbeAdapterEscape(kmt, infos[i].hAdapter, outInfo)) {
                    outLuid = infos[i].AdapterLuid;
                    found = true;
                }
                D3DKMT_CLOSEADAPTER cl = {infos[i].hAdapter};
                (void)kmt.CloseAdapter(&cl);
            }
            if (found) return true;
        }
    }
    return false;
}

inline bool QueryEpiNpuInfo(EPINPU_ESCAPE_INFO& outInfo) noexcept {
    KmtThunks kmt;
    if (!kmt.Load()) return false;
    LUID luid = {};
    return FindEpiNpuAdapter(kmt, luid, &outInfo);
}

inline uint64_t QueryNowUs() noexcept {
    static LARGE_INTEGER s_freq = {};
    if (!s_freq.QuadPart) (void)QueryPerformanceFrequency(&s_freq);
    LARGE_INTEGER now = {};
    if (!s_freq.QuadPart || !QueryPerformanceCounter(&now)) return 0u;
    const uint64_t q = static_cast<uint64_t>(now.QuadPart);
    const uint64_t f = static_cast<uint64_t>(s_freq.QuadPart);
    return (q / f) * 1000000ull + ((q % f) * 1000000ull) / f;
}

class AutoNpuReporter {
public:
    uint64_t BeginWork(uint32_t handle) noexcept {
        if (!IsRealDspWorkHandle(handle)) return 0u;
        if (!TryAcquireSRWLockExclusive(&m_lock)) return 0u;

        if (!EnsureInitializedLocked()) {
            ReleaseSRWLockExclusive(&m_lock);
            return 0u;
        }

        const uint64_t token = m_gate.TryBeginPulse(handle, QueryNowUs());
        if (!token) {
            ReleaseSRWLockExclusive(&m_lock);
            return 0u;
        }

        SubmitPriv priv = {kEpiNpuSubmitMagic, EPINPU_CMD_WAIT_TOKEN, token, kDefaultPulseTimeoutMs, 0u};
        D3DKMT_SUBMITCOMMAND sub = {};
        sub.Commands = 0x10000ULL;
        sub.CommandLength = 8u;
        sub.BroadcastContextCount = 1u;
        sub.BroadcastContext[0] = m_hContext;
        sub.pPrivateDriverData = &priv;
        sub.PrivateDriverDataSize = sizeof(priv);
        if (m_kmt.SubmitCommand(&sub) < 0) {
            (void)m_gate.EndPulse(token, QueryNowUs());
            ReleaseSRWLockExclusive(&m_lock);
            return 0u;
        }

        ReleaseSRWLockExclusive(&m_lock);
        return token;
    }

    void EndWork(uint64_t token) noexcept {
        if (!token) return;
        if (!TryAcquireSRWLockExclusive(&m_lock)) return;
        if (!m_ready) {
            ReleaseSRWLockExclusive(&m_lock);
            return;
        }

        const uint32_t elapsedUs = m_gate.EndPulse(token, QueryNowUs());
        EPINPU_ESCAPE_COMPLETE comp = {};
        comp.Magic = EPINPU_ESCAPE_MAGIC;
        comp.Op = EPINPU_ESCAPE_COMPLETE_JOB;
        comp.JobToken = token;
        comp.DspUsec = elapsedUs;

        D3DKMT_ESCAPE esc = {};
        esc.hAdapter = m_hAdapter;
        esc.hDevice = m_hDevice;
        esc.hContext = m_hContext;
        esc.Type = D3DKMT_ESCAPE_DRIVERPRIVATE;
        esc.pPrivateDriverData = &comp;
        esc.PrivateDriverDataSize = sizeof(comp);
        (void)m_kmt.Escape(&esc);
        ReleaseSRWLockExclusive(&m_lock);
    }

    void Shutdown(bool processTerminating) noexcept {
        if (processTerminating) return;  // Avoid D3DKMT / FreeLibrary under loader lock during exit.
        AcquireSRWLockExclusive(&m_lock);
        CleanupHandlesLocked();
        if (m_kmt.gdi) {
            FreeLibrary(m_kmt.gdi);
            m_kmt = KmtThunks{};
        }
        m_initAttempted = false;
        ReleaseSRWLockExclusive(&m_lock);
    }

private:
    bool EnsureInitializedLocked() noexcept {
        if (m_ready) return true;
        if (m_initAttempted) return false;
        m_initAttempted = true;

        char envBuf[16] = {};
        const DWORD n = GetEnvironmentVariableA("EPINPU_DISABLE_TELEMETRY", envBuf, sizeof(envBuf));
        if (n > 0 && n < sizeof(envBuf) && IsTelemetryDisabledEnvValue(envBuf)) {
            m_gate.Configure(true);
            return false;
        }
        m_gate.Configure(false);

        if (!m_kmt.Load()) return false;

        LUID luid = {};
        if (!FindEpiNpuAdapter(m_kmt, luid, nullptr)) return false;

        D3DKMT_OPENADAPTERFROMLUID open = {luid, 0};
        if (m_kmt.OpenLuid(&open) < 0) return false;
        m_hAdapter = open.hAdapter;

        D3DKMT_CREATEDEVICE dev = {};
        dev.hAdapter = m_hAdapter;
        if (m_kmt.CreateDevice(&dev) < 0) {
            CleanupHandlesLocked();
            return false;
        }
        m_hDevice = dev.hDevice;

        D3DKMT_CREATECONTEXTVIRTUAL ctx = {};
        ctx.hDevice = m_hDevice;
        ctx.NodeOrdinal = 0u;  // Node 0 = Compute (Hexagon HVX/HMX)
        ctx.EngineAffinity = 1u;
        if (m_kmt.CreateContextVirtual(&ctx) < 0) {
            CleanupHandlesLocked();
            return false;
        }
        m_hContext = ctx.hContext;
        m_ready = true;
        return true;
    }

    void CleanupHandlesLocked() noexcept {
        if (m_hContext && m_kmt.DestroyContext) {
            D3DKMT_DESTROYCONTEXT dc = {m_hContext};
            (void)m_kmt.DestroyContext(&dc);
            m_hContext = 0;
        }
        if (m_hDevice && m_kmt.DestroyDevice) {
            D3DKMT_DESTROYDEVICE dd = {m_hDevice};
            (void)m_kmt.DestroyDevice(&dd);
            m_hDevice = 0;
        }
        if (m_hAdapter && m_kmt.CloseAdapter) {
            D3DKMT_CLOSEADAPTER cl = {m_hAdapter};
            (void)m_kmt.CloseAdapter(&cl);
            m_hAdapter = 0;
        }
        m_ready = false;
    }

    SRWLOCK m_lock = SRWLOCK_INIT;
    KmtThunks m_kmt = {};
    NpuTelemetryGate m_gate;
    bool m_initAttempted = false;
    bool m_ready = false;
    D3DKMT_HANDLE m_hAdapter = 0;
    D3DKMT_HANDLE m_hDevice = 0;
    D3DKMT_HANDLE m_hContext = 0;
};

}  // namespace epi::cdsprpc::npu_client
