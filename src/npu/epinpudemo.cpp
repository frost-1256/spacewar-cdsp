// SPDX-License-Identifier: MIT
// epinpudemo.exe — ARM64 verification & live Task Manager NPU utilization demo for EpiNpu.sys + EpiCdsp.sys.
//
// Commands:
//   epinpudemo.exe info                     Enumerate DXCore NPU adapters & query EpiNpu KMD via D3DKMTEscape
//   epinpudemo.exe load [seconds]           Run real Hexagon 770 HVX + HMX kernels via libcdsprpc.dll while
//                                           submitting Node-0 commands to EpiNpu so Task Manager's NPU graph moves live!
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <initguid.h>
#include <dxcore.h>
#include <dxcore_interface.h>

typedef _Return_type_success_(return >= 0) LONG NTSTATUS;
#pragma warning(push)
#pragma warning(disable : 4201)
#include <d3dkmthk.h>
#pragma warning(pop)

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../userspace/cdsprpc.h"
#include "epinpu_escape.h"

namespace {

using PFN_OpenAdapterFromLuid = NTSTATUS(APIENTRY*)(D3DKMT_OPENADAPTERFROMLUID*);
using PFN_CloseAdapter = NTSTATUS(APIENTRY*)(const D3DKMT_CLOSEADAPTER*);
using PFN_CreateDevice = NTSTATUS(APIENTRY*)(D3DKMT_CREATEDEVICE*);
using PFN_DestroyDevice = NTSTATUS(APIENTRY*)(const D3DKMT_DESTROYDEVICE*);
using PFN_CreateContextVirtual = NTSTATUS(APIENTRY*)(D3DKMT_CREATECONTEXTVIRTUAL*);
using PFN_DestroyContext = NTSTATUS(APIENTRY*)(const D3DKMT_DESTROYCONTEXT*);
using PFN_SubmitCommand = NTSTATUS(APIENTRY*)(const D3DKMT_SUBMITCOMMAND*);
using PFN_Escape = NTSTATUS(APIENTRY*)(const D3DKMT_ESCAPE*);
using PFN_QueryAdapterInfo = NTSTATUS(APIENTRY*)(const D3DKMT_QUERYADAPTERINFO*);
using PFN_DXCoreCreateAdapterFactory = HRESULT(WINAPI*)(REFIID, void**);

struct KmtApi {
    HMODULE gdi = nullptr;
    PFN_OpenAdapterFromLuid OpenLuid = nullptr;
    PFN_CloseAdapter CloseAdapter = nullptr;
    PFN_CreateDevice CreateDevice = nullptr;
    PFN_DestroyDevice DestroyDevice = nullptr;
    PFN_CreateContextVirtual CreateContextVirtual = nullptr;
    PFN_DestroyContext DestroyContext = nullptr;
    PFN_SubmitCommand SubmitCommand = nullptr;
    PFN_Escape Escape = nullptr;
    PFN_QueryAdapterInfo QueryAdapterInfo = nullptr;

    bool Load() {
        gdi = LoadLibraryW(L"gdi32.dll");
        if (!gdi) return false;
        OpenLuid = reinterpret_cast<PFN_OpenAdapterFromLuid>(GetProcAddress(gdi, "D3DKMTOpenAdapterFromLuid"));
        CloseAdapter = reinterpret_cast<PFN_CloseAdapter>(GetProcAddress(gdi, "D3DKMTCloseAdapter"));
        CreateDevice = reinterpret_cast<PFN_CreateDevice>(GetProcAddress(gdi, "D3DKMTCreateDevice"));
        DestroyDevice = reinterpret_cast<PFN_DestroyDevice>(GetProcAddress(gdi, "D3DKMTDestroyDevice"));
        CreateContextVirtual = reinterpret_cast<PFN_CreateContextVirtual>(GetProcAddress(gdi, "D3DKMTCreateContextVirtual"));
        DestroyContext = reinterpret_cast<PFN_DestroyContext>(GetProcAddress(gdi, "D3DKMTDestroyContext"));
        SubmitCommand = reinterpret_cast<PFN_SubmitCommand>(GetProcAddress(gdi, "D3DKMTSubmitCommand"));
        Escape = reinterpret_cast<PFN_Escape>(GetProcAddress(gdi, "D3DKMTEscape"));
        QueryAdapterInfo = reinterpret_cast<PFN_QueryAdapterInfo>(GetProcAddress(gdi, "D3DKMTQueryAdapterInfo"));
        return OpenLuid && CloseAdapter && CreateDevice && DestroyDevice && CreateContextVirtual && DestroyContext && SubmitCommand &&
               Escape && QueryAdapterInfo;
    }
};

bool FindNpuAdapter(LUID& outLuid, bool verbose) {
    HMODULE hDx = LoadLibraryW(L"DXCore.dll");
    if (!hDx) {
        fprintf(stderr, "error: DXCore.dll not found\n");
        return false;
    }
    auto fnCreate = reinterpret_cast<PFN_DXCoreCreateAdapterFactory>(GetProcAddress(hDx, "DXCoreCreateAdapterFactory"));
    if (!fnCreate) {
        fprintf(stderr, "error: DXCoreCreateAdapterFactory not exported\n");
        return false;
    }

    IDXCoreAdapterFactory* factory = nullptr;
    HRESULT hr = fnCreate(IID_PPV_ARGS(&factory));
    if (FAILED(hr) || !factory) {
        fprintf(stderr, "error: DXCoreCreateAdapterFactory failed (0x%08lX)\n", hr);
        return false;
    }

    const GUID filters[] = {DXCORE_HARDWARE_TYPE_ATTRIBUTE_NPU};
    IDXCoreAdapterList* list = nullptr;
    hr = factory->CreateAdapterList(1, filters, IID_PPV_ARGS(&list));
    if (FAILED(hr) || !list) {
        fprintf(stderr, "error: CreateAdapterList(NPU) failed (0x%08lX)\n", hr);
        factory->Release();
        return false;
    }

    const uint32_t count = list->GetAdapterCount();
    if (verbose) printf("DXCore NPU adapters found: %u\n", count);

    bool found = false;
    for (uint32_t i = 0; i < count; ++i) {
        IDXCoreAdapter* adp = nullptr;
        if (FAILED(list->GetAdapter(i, IID_PPV_ARGS(&adp))) || !adp) continue;

        char desc[256] = {};
        LUID luid = {};
        uint64_t sharedMem = 0;
        uint64_t driverVer = 0;
        (void)adp->GetProperty(DXCoreAdapterProperty::DriverDescription, sizeof(desc), desc);
        (void)adp->GetProperty(DXCoreAdapterProperty::InstanceLuid, sizeof(luid), &luid);
        (void)adp->GetProperty(DXCoreAdapterProperty::SharedSystemMemory, sizeof(sharedMem), &sharedMem);
        (void)adp->GetProperty(DXCoreAdapterProperty::DriverVersion, sizeof(driverVer), &driverVer);

        if (verbose) {
            printf("  [%u] %s  LUID=%08lX:%08lX  SharedMem=%llu MiB  DriverVer=%u.%u.%u.%u\n", i, desc, luid.HighPart, luid.LowPart,
                   static_cast<unsigned long long>(sharedMem >> 20), static_cast<unsigned>((driverVer >> 48) & 0xFFFF),
                   static_cast<unsigned>((driverVer >> 32) & 0xFFFF), static_cast<unsigned>((driverVer >> 16) & 0xFFFF),
                   static_cast<unsigned>(driverVer & 0xFFFF));
        }
        if (!found) {
            outLuid = luid;
            found = true;
        }
        adp->Release();
    }

    list->Release();
    factory->Release();
    return found;
}

int CmdInfo() {
    LUID luid = {};
    if (!FindNpuAdapter(luid, true)) return 1;

    KmtApi kmt;
    if (!kmt.Load()) {
        fprintf(stderr, "error: D3DKMT thunks unavailable\n");
        return 2;
    }

    D3DKMT_OPENADAPTERFROMLUID open = {luid, 0};
    NTSTATUS st = kmt.OpenLuid(&open);
    if (st < 0) {
        fprintf(stderr, "D3DKMTOpenAdapterFromLuid failed: 0x%08lX\n", st);
        return 1;
    }

    EPINPU_ESCAPE_INFO info = {};
    info.Magic = EPINPU_ESCAPE_MAGIC;
    info.Op = EPINPU_ESCAPE_QUERY_INFO;
    D3DKMT_ESCAPE esc = {};
    esc.hAdapter = open.hAdapter;
    esc.Type = D3DKMT_ESCAPE_DRIVERPRIVATE;
    esc.pPrivateDriverData = &info;
    esc.PrivateDriverDataSize = sizeof(info);
    st = kmt.Escape(&esc);

    D3DKMT_ADAPTER_PERFDATA perf = {};
    perf.PhysicalAdapterIndex = 0;
    D3DKMT_QUERYADAPTERINFO qaiPerf = {};
    qaiPerf.hAdapter = open.hAdapter;
    qaiPerf.Type = KMTQAITYPE_ADAPTERPERFDATA;
    qaiPerf.pPrivateDriverData = &perf;
    qaiPerf.PrivateDriverDataSize = sizeof(perf);
    const NTSTATUS perfSt = kmt.QueryAdapterInfo(&qaiPerf);

    D3DKMT_ADAPTER_PERFDATACAPS perfCaps = {};
    perfCaps.PhysicalAdapterIndex = 0;
    D3DKMT_QUERYADAPTERINFO qaiCaps = {};
    qaiCaps.hAdapter = open.hAdapter;
    qaiCaps.Type = KMTQAITYPE_ADAPTERPERFDATA_CAPS;
    qaiCaps.pPrivateDriverData = &perfCaps;
    qaiCaps.PrivateDriverDataSize = sizeof(perfCaps);
    const NTSTATUS capsSt = kmt.QueryAdapterInfo(&qaiCaps);

    D3DKMT_CLOSEADAPTER cl = {open.hAdapter};
    kmt.CloseAdapter(&cl);

    if (st < 0) {
        fprintf(stderr, "D3DKMTEscape(QUERY_INFO) failed: 0x%08lX\n", st);
        return 1;
    }

    printf("EpiNpu KMD v%u  WDDM=0x%X  nodes=%u  sharedMem=%llu MiB\n", info.Version, info.WddmVersion, info.NodeCount,
           static_cast<unsigned long long>(info.SharedMemBytes >> 20));
    printf("  activeJobs=%u  completedJobs=%llu  totalBusyUs=%llu us  qaiMask=0x%08X_%08X\n", info.ActiveJobs,
           static_cast<unsigned long long>(info.TotalJobsCompleted), static_cast<unsigned long long>(info.TotalBusyUs), info.QaiMaskHigh,
           info.QaiMaskLow);
    if (perfSt >= 0) {
        if (perf.Temperature > 0) {
            printf("  temperature=%lu.%lu C (raw=%lu deci-C)", perf.Temperature / 10UL, perf.Temperature % 10UL, perf.Temperature);
        } else {
            printf("  temperature=N/A (raw=0)");
        }
        if (capsSt >= 0) {
            printf("  warn=%lu.%lu C  max=%lu.%lu C", perfCaps.TemperatureWarning / 10UL, perfCaps.TemperatureWarning % 10UL,
                   perfCaps.TemperatureMax / 10UL, perfCaps.TemperatureMax % 10UL);
        }
        printf("\n");
    } else {
        fprintf(stderr, "  D3DKMTQueryAdapterInfo(ADAPTERPERFDATA) failed: 0x%08lX\n", perfSt);
    }
    return 0;
}

int CmdLoad(uint32_t seconds) {
    if (seconds < 1) seconds = 5;
    if (seconds > 60) seconds = 60;

    LUID luid = {};
    if (!FindNpuAdapter(luid, true)) return 1;

    KmtApi kmt;
    if (!kmt.Load()) return 2;

    HMODULE hRpc = LoadLibraryW(L"libcdsprpc.dll");
    if (!hRpc) hRpc = LoadLibraryW(L"C:\\Program Files\\EpiCdsp\\libcdsprpc.dll");
    if (!hRpc) hRpc = LoadLibraryW(L"C:\\ProgramData\\spacewar-cdsp\\libcdsprpc.dll");
    if (!hRpc) {
        fprintf(stderr, "error: cannot load libcdsprpc.dll\n");
        return 2;
    }
    auto fnOpen = reinterpret_cast<decltype(&remote_handle64_open)>(GetProcAddress(hRpc, "remote_handle64_open"));
    auto fnInvoke = reinterpret_cast<decltype(&remote_handle64_invoke)>(GetProcAddress(hRpc, "remote_handle64_invoke"));
    auto fnClose = reinterpret_cast<decltype(&remote_handle64_close)>(GetProcAddress(hRpc, "remote_handle64_close"));
    if (!fnOpen || !fnInvoke || !fnClose) return 2;

    D3DKMT_OPENADAPTERFROMLUID open = {luid, 0};
    NTSTATUS st = kmt.OpenLuid(&open);
    if (st < 0) {
        fprintf(stderr, "D3DKMTOpenAdapterFromLuid failed: 0x%08lX\n", st);
        return 1;
    }
    D3DKMT_CREATEDEVICE dev = {};
    dev.hAdapter = open.hAdapter;
    st = kmt.CreateDevice(&dev);
    if (st < 0) {
        fprintf(stderr, "D3DKMTCreateDevice failed: 0x%08lX\n", st);
        D3DKMT_CLOSEADAPTER cl = {open.hAdapter};
        kmt.CloseAdapter(&cl);
        return 1;
    }
    D3DKMT_CREATECONTEXTVIRTUAL ctx = {};
    ctx.hDevice = dev.hDevice;
    ctx.NodeOrdinal = 0;  // Node 0 = Compute (Hexagon HVX/HMX)
    ctx.EngineAffinity = 1;
    st = kmt.CreateContextVirtual(&ctx);
    if (st < 0) {
        fprintf(stderr, "D3DKMTCreateContextVirtual failed: 0x%08lX\n", st);
        D3DKMT_DESTROYDEVICE dd = {dev.hDevice};
        kmt.DestroyDevice(&dd);
        D3DKMT_CLOSEADAPTER cl = {open.hAdapter};
        kmt.CloseAdapter(&cl);
        return 1;
    }

    remote_handle64 hBench = 0;
    const int orc = fnOpen("file:///libbenchmark_skel.so?benchmark_skel_handle_invoke&_modver=1.0&_dom=cdsp", &hBench);
    if (orc != 0) {
        fprintf(stderr, "remote_handle64_open(libbenchmark_skel.so) failed: %d\n", orc);
        return 1;
    }
    int32_t clk[3] = {6, 100, 0};
    remote_arg clkArg[1] = {};
    clkArg[0].buf = {clk, sizeof(clk)};
    (void)fnInvoke(hBench, REMOTE_SCALARS_MAKE(2, 1, 0), clkArg);

    printf("Running live Hexagon 770 HMX+HVX workload for %u s (Node 0 synchronized with Task Manager NPU)...\n", seconds);

    const ULONGLONG tEnd = GetTickCount64() + static_cast<ULONGLONG>(seconds) * 1000ULL;
    uint64_t token = 1;
    uint64_t totalIters = 0;
    uint64_t totalDspUs = 0;
    uint64_t submitOk = 0;

    // Matches DmaBufPriv in epinpu.cxx (Magic = 'EPND')
    struct SubmitPriv {
        uint32_t Magic;
        uint32_t Op;
        uint64_t Token;
        uint32_t TimeoutMs;
        uint32_t Reserved;
    };

    while (GetTickCount64() < tEnd) {
        // 1. Submit Node-0 virtual command to EpiNpu BEFORE launching Hexagon HMX+HVX kernel
        SubmitPriv priv = {0x444E5045u, EPINPU_CMD_WAIT_TOKEN, token, 500u, 0u};
        D3DKMT_SUBMITCOMMAND sub = {};
        sub.Commands = 0x10000ULL;
        sub.CommandLength = 8u;
        sub.BroadcastContextCount = 1u;
        sub.BroadcastContext[0] = ctx.hContext;
        sub.pPrivateDriverData = &priv;
        sub.PrivateDriverDataSize = sizeof(priv);
        const NTSTATUS sst = kmt.SubmitCommand(&sub);
        if (sst >= 0) {
            ++submitOk;
        } else if (token == 1) {
            fprintf(stderr, "D3DKMTSubmitCommand returned 0x%08lX\n", sst);
        }

        // 2. Run 100 iterations of real Hexagon HMX + 4xHVX AI depthwise convolution (~27 ms on silicon)
        int32_t cIn[4] = {1, 4, 100, 0};
        int32_t cStat[2] = {};
        remote_arg cArgs[2] = {};
        cArgs[0].buf = {cIn, sizeof(cIn)};
        cArgs[1].buf = {cStat, sizeof(cStat)};
        const int rc = fnInvoke(hBench, REMOTE_SCALARS_MAKE(26, 1, 1), cArgs);

        // 3. Complete Node-0 job immediately upon Hexagon completion
        EPINPU_ESCAPE_COMPLETE comp = {};
        comp.Magic = EPINPU_ESCAPE_MAGIC;
        comp.Op = EPINPU_ESCAPE_COMPLETE_JOB;
        comp.JobToken = token;
        comp.DspUsec = static_cast<uint32_t>(cStat[0]);
        D3DKMT_ESCAPE esc = {};
        esc.hAdapter = open.hAdapter;
        esc.hDevice = dev.hDevice;
        esc.hContext = ctx.hContext;
        esc.Type = D3DKMT_ESCAPE_DRIVERPRIVATE;
        esc.pPrivateDriverData = &comp;
        esc.PrivateDriverDataSize = sizeof(comp);
        (void)kmt.Escape(&esc);

        if (rc != 0) {
            fprintf(stderr, "Hexagon convdw_hmx_hvx failed: %d\n", rc);
            break;
        }
        totalIters += 100;
        totalDspUs += static_cast<uint64_t>(cStat[0]);
        ++token;
    }

    (void)fnClose(hBench);

    D3DKMT_DESTROYCONTEXT dc = {ctx.hContext};
    kmt.DestroyContext(&dc);
    D3DKMT_DESTROYDEVICE dd = {dev.hDevice};
    kmt.DestroyDevice(&dd);
    D3DKMT_CLOSEADAPTER cl = {open.hAdapter};
    kmt.CloseAdapter(&cl);

    printf("Done: %llu HMX+HVX conv iters, %llu us real Hexagon compute (%.1f us/iter), %llu Node-0 MCDM submits OK\n",
           static_cast<unsigned long long>(totalIters), static_cast<unsigned long long>(totalDspUs),
           totalIters ? static_cast<double>(totalDspUs) / static_cast<double>(totalIters) : 0.0,
           static_cast<unsigned long long>(submitOk));
    return CmdInfo();
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2 || !strcmp(argv[1], "info")) return CmdInfo();
    if (!strcmp(argv[1], "load")) {
        const uint32_t sec = (argc >= 3) ? static_cast<uint32_t>(strtoul(argv[2], nullptr, 0)) : 5u;
        return CmdLoad(sec);
    }
    fprintf(stderr, "Usage: epinpudemo.exe [info | load [seconds]]\n");
    return 2;
}
