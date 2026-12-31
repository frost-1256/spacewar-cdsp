// SPDX-License-Identifier: MIT
// epiqnnprobe.exe — ARM64 Stage-3 verification CLI for QNN HTP v68 FastRPC ABI (libcdsprpc.dll),
// automatic EpiNpu MCDM Node-0 telemetry pulses, and optional Qualcomm QnnHtp.dll smoke testing.
//
// Usage:
//   epiqnnprobe.exe [--skip-dsp] [--unsigned] [--iters <N>] [--batches <B>] [--qnn-dll <path\to\QnnHtp.dll>]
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

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cdsprpc.h"
#include "npu_telemetry.hxx"

namespace {

struct RpcApi {
    HMODULE dll = nullptr;
    decltype(&remote_handle_open) handle_open = nullptr;
    decltype(&remote_handle_invoke) handle_invoke = nullptr;
    decltype(&remote_handle_close) handle_close = nullptr;
    decltype(&remote_handle64_open) handle64_open = nullptr;
    decltype(&remote_handle64_invoke) handle64_invoke = nullptr;
    decltype(&remote_handle64_close) handle64_close = nullptr;
    decltype(&remote_handle_control) handle_control = nullptr;
    decltype(&remote_handle64_control) handle64_control = nullptr;
    decltype(&remote_session_control) session_control = nullptr;
    decltype(&remote_mmap) mmap32 = nullptr;
    decltype(&remote_munmap) munmap32 = nullptr;
    decltype(&remote_mmap64) mmap64 = nullptr;
    decltype(&remote_munmap64) munmap64 = nullptr;
    decltype(&remote_register_buf) register_buf = nullptr;
    decltype(&remote_register_buf_attr) register_buf_attr = nullptr;
    decltype(&remote_register_dma_handle) register_dma_handle = nullptr;
    decltype(&remote_register_dma_handle_attr) register_dma_handle_attr = nullptr;
    decltype(&remote_register_fd) register_fd = nullptr;
    decltype(&rpcmem_init) mem_init = nullptr;
    decltype(&rpcmem_deinit) mem_deinit = nullptr;
    decltype(&rpcmem_alloc) mem_alloc = nullptr;
    decltype(&rpcmem_alloc2) mem_alloc2 = nullptr;
    decltype(&rpcmem_free) mem_free = nullptr;
    decltype(&rpcmem_to_fd) mem_to_fd = nullptr;
    decltype(&remote_set_mode) set_mode = nullptr;
    decltype(&fastrpc_mmap) frpc_mmap = nullptr;
    decltype(&fastrpc_munmap) frpc_munmap = nullptr;
};

template <typename T>
bool LoadSym(HMODULE dll, const char* name, T& out) {
    FARPROC p = GetProcAddress(dll, name);
    if (!p) {
        fprintf(stderr, "  FAIL: missing export '%s'\n", name);
        return false;
    }
    out = reinterpret_cast<T>(p);
    return true;
}

HMODULE LoadCdspRpc() {
    wchar_t exeDir[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(nullptr, exeDir, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        wchar_t* slash = wcsrchr(exeDir, L'\\');
        if (slash) {
            slash[1] = L'\0';
            wchar_t localPath[MAX_PATH] = {};
            if (wcslen(exeDir) + wcslen(L"libcdsprpc.dll") < MAX_PATH) {
                wcscpy_s(localPath, exeDir);
                wcscat_s(localPath, L"libcdsprpc.dll");
                HMODULE h = LoadLibraryW(localPath);
                if (h) return h;
            }
        }
    }
    HMODULE h = LoadLibraryW(L"libcdsprpc.dll");
    if (!h) h = LoadLibraryW(L"C:\\Program Files\\EpiCdsp\\libcdsprpc.dll");
    if (!h) h = LoadLibraryW(L"C:\\ProgramData\\spacewar-cdsp\\libcdsprpc.dll");
    return h;
}

bool CheckExports(RpcApi& api) {
    printf("[1/5] Checking libcdsprpc.dll exports (27 symbols)...\n");
    api.dll = LoadCdspRpc();
    if (!api.dll) {
        fprintf(stderr, "  FAIL: cannot load libcdsprpc.dll (Win32 error %lu)\n", GetLastError());
        return false;
    }
    wchar_t path[MAX_PATH] = {};
    (void)GetModuleFileNameW(api.dll, path, MAX_PATH);
    printf("  Loaded: %ls\n", path);

    bool ok = true;
    ok &= LoadSym(api.dll, "remote_handle_open", api.handle_open);
    ok &= LoadSym(api.dll, "remote_handle_invoke", api.handle_invoke);
    ok &= LoadSym(api.dll, "remote_handle_close", api.handle_close);
    ok &= LoadSym(api.dll, "remote_handle64_open", api.handle64_open);
    ok &= LoadSym(api.dll, "remote_handle64_invoke", api.handle64_invoke);
    ok &= LoadSym(api.dll, "remote_handle64_close", api.handle64_close);
    ok &= LoadSym(api.dll, "remote_handle_control", api.handle_control);
    ok &= LoadSym(api.dll, "remote_handle64_control", api.handle64_control);
    ok &= LoadSym(api.dll, "remote_session_control", api.session_control);
    ok &= LoadSym(api.dll, "remote_mmap", api.mmap32);
    ok &= LoadSym(api.dll, "remote_munmap", api.munmap32);
    ok &= LoadSym(api.dll, "remote_mmap64", api.mmap64);
    ok &= LoadSym(api.dll, "remote_munmap64", api.munmap64);
    ok &= LoadSym(api.dll, "remote_register_buf", api.register_buf);
    ok &= LoadSym(api.dll, "remote_register_buf_attr", api.register_buf_attr);
    ok &= LoadSym(api.dll, "remote_register_dma_handle", api.register_dma_handle);
    ok &= LoadSym(api.dll, "remote_register_dma_handle_attr", api.register_dma_handle_attr);
    ok &= LoadSym(api.dll, "remote_register_fd", api.register_fd);
    ok &= LoadSym(api.dll, "rpcmem_init", api.mem_init);
    ok &= LoadSym(api.dll, "rpcmem_deinit", api.mem_deinit);
    ok &= LoadSym(api.dll, "rpcmem_alloc", api.mem_alloc);
    ok &= LoadSym(api.dll, "rpcmem_alloc2", api.mem_alloc2);
    ok &= LoadSym(api.dll, "rpcmem_free", api.mem_free);
    ok &= LoadSym(api.dll, "rpcmem_to_fd", api.mem_to_fd);
    ok &= LoadSym(api.dll, "remote_set_mode", api.set_mode);
    ok &= LoadSym(api.dll, "fastrpc_mmap", api.frpc_mmap);
    ok &= LoadSym(api.dll, "fastrpc_munmap", api.frpc_munmap);
    if (ok) printf("  PASS: 27/27 FastRPC exports resolved\n");
    return ok;
}

bool CheckCapabilitiesAndControl(const RpcApi& api, bool useUnsigned) {
    printf("[2/5] Checking capabilities & control ABI...\n");
    bool ok = true;

    int32_t domain = -1;
    if (api.session_control(DSPRPC_GET_DOMAIN, &domain, sizeof(domain)) != 0 || domain != CDSP_DOMAIN_ID) {
        fprintf(stderr, "  FAIL: DSPRPC_GET_DOMAIN returned %d\n", domain);
        ok = false;
    }

    remote_rpc_thread_params tp = {CDSP_DOMAIN_ID, 200, 128 * 1024};
    if (api.session_control(FASTRPC_THREAD_PARAMS, &tp, sizeof(tp)) != 0) {
        fprintf(stderr, "  FAIL: FASTRPC_THREAD_PARAMS rejected\n");
        ok = false;
    }

    remote_rpc_control_unsigned_module um = {CDSP_DOMAIN_ID, useUnsigned ? 1 : 0};
    if (api.session_control(DSPRPC_CONTROL_UNSIGNED_MODULE_QCOM, &um, sizeof(um)) != 0) {
        fprintf(stderr, "  FAIL: DSPRPC_CONTROL_UNSIGNED_MODULE (id=2) rejected\n");
        ok = false;
    }
    if (api.session_control(DSPRPC_CONTROL_UNSIGNED_MODULE, &um, sizeof(um)) != 0) {
        fprintf(stderr, "  FAIL: DSPRPC_CONTROL_UNSIGNED_MODULE (id=11) rejected\n");
        ok = false;
    }

    remote_rpc_control_latency lat = {RPC_ADAPTIVE_QOS, 100};
    remote_rpc_control_wakelock wl = {1};
    remote_rpc_control_pm pm = {1000};
    if (api.handle_control(DSPRPC_CONTROL_LATENCY, &lat, sizeof(lat)) != 0 ||
        api.handle_control(DSPRPC_CONTROL_WAKELOCK, &wl, sizeof(wl)) != 0 ||
        api.handle_control(DSPRPC_CONTROL_PM, &pm, sizeof(pm)) != 0 ||
        api.set_mode(REMOTE_MODE_PARALLEL) != 0) {
        fprintf(stderr, "  FAIL: handle_control / remote_set_mode check failed\n");
        ok = false;
    }

    struct CapCheck {
        uint32_t attr;
        const char* name;
        uint32_t expected;
    };
    static constexpr CapCheck kChecks[] = {
        {DOMAIN_SUPPORT, "DOMAIN_SUPPORT", 1u},
        {UNSIGNED_PD_SUPPORT, "UNSIGNED_PD_SUPPORT", 1u},
        {HVX_SUPPORT_128B, "HVX_SUPPORT_128B", 4u},
        {VTCM_PAGE, "VTCM_PAGE", 4u * 1024u * 1024u},
        {VTCM_COUNT, "VTCM_COUNT", 1u},
        {ARCH_VER, "ARCH_VER", 0x68u},
        {HMX_SUPPORT_DEPTH, "HMX_SUPPORT_DEPTH", 1u},
        {HMX_SUPPORT_SPATIAL, "HMX_SUPPORT_SPATIAL", 1u},
        {ASYNC_FASTRPC_SUPPORT, "ASYNC_FASTRPC_SUPPORT", 0u},
        {STATUS_NOTIFICATION_SUPPORT, "STATUS_NOTIFICATION_SUPPORT", 0u},
        {DOMAIN_RPC_SUPPORT, "DOMAIN_RPC_SUPPORT", 1u},
        {DMA_HANDLE_REVERSE_RPC_CAPABILITY, "DMA_HANDLE_REVERSE_RPC_CAPABILITY", 1u},
    };

    for (const CapCheck& c : kChecks) {
        remote_dsp_capability cap = {CDSP_DOMAIN_ID, c.attr, 0u};
        const int rc = api.session_control(DSPRPC_GET_DSP_INFO, &cap, sizeof(cap));
        if (rc != 0 || cap.capability != c.expected) {
            fprintf(stderr, "  FAIL: %s rc=%d val=0x%X (expected 0x%X)\n", c.name, rc, cap.capability, c.expected);
            ok = false;
        } else {
            printf("  %-34s = %u (0x%X)\n", c.name, cap.capability, cap.capability);
        }
    }

    if (ok) printf("  PASS: QNN HTP v68 capability & control ABI verified\n");
    return ok;
}

bool CheckRpcMemAndReg(const RpcApi& api) {
    printf("[3/5] Checking rpcmem / register_* ABI...\n");
    api.mem_init();
    void* p1 = api.mem_alloc(RPCMEM_HEAP_ID_SYSTEM, RPCMEM_DEFAULT_FLAGS, 4096);
    void* p2 = api.mem_alloc2(RPCMEM_HEAP_ID_SYSTEM, RPCMEM_FLAG_CACHED, 8192);
    if (!p1 || !p2) {
        fprintf(stderr, "  FAIL: rpcmem_alloc / rpcmem_alloc2 returned NULL\n");
        return false;
    }
    const int fd1 = api.mem_to_fd(p1);
    const int fd2 = api.mem_to_fd(p2);
    if (fd1 < 0 || fd2 < 0 || fd1 == fd2) {
        fprintf(stderr, "  FAIL: rpcmem_to_fd invalid (fd1=%d fd2=%d)\n", fd1, fd2);
        api.mem_free(p1);
        api.mem_free(p2);
        return false;
    }

    api.register_buf(p1, 4096, fd1);
    api.register_buf_attr(p2, 8192, fd2, FASTRPC_ATTR_COHERENT);
    const int dmaRc = api.register_dma_handle_attr(fd2, 8192u, FASTRPC_ATTR_COHERENT);
    void* regPtr = api.register_fd(777, 4096);
    if (dmaRc != 0 || !regPtr || api.mem_to_fd(regPtr) != 777) {
        fprintf(stderr, "  FAIL: dma_handle / register_fd check failed\n");
        api.mem_free(p1);
        api.mem_free(p2);
        return false;
    }

    api.register_buf(regPtr, 4096, -1);
    api.register_buf(p1, 4096, -1);
    api.register_buf(p2, 8192, -1);
    api.mem_free(p1);
    api.mem_free(p2);
    printf("  PASS: rpcmem_alloc/alloc2/to_fd/free & remote_register_* OK (fd1=%d fd2=%d)\n", fd1, fd2);
    return true;
}

bool CheckDspWorkloadAndTelemetry(const RpcApi& api, uint32_t iters, uint32_t batches) {
    printf("[4/5] Running live Hexagon 770 int8 HMX+HVX conv workload & verifying auto EpiNpu telemetry...\n");

    EPINPU_ESCAPE_INFO npuBefore = {};
    const bool hasNpu = epi::cdsprpc::npu_client::QueryEpiNpuInfo(npuBefore);
    if (hasNpu) {
        printf("  EpiNpu BEFORE: completedJobs=%llu  totalBusyUs=%llu us\n",
               static_cast<unsigned long long>(npuBefore.TotalJobsCompleted),
               static_cast<unsigned long long>(npuBefore.TotalBusyUs));
    } else {
        printf("  NOTE: EpiNpu adapter not present; telemetry delta check will be skipped\n");
    }

    remote_handle64 hBench = 0;
    const int orc = api.handle64_open("file:///libbenchmark_skel.so?benchmark_skel_handle_invoke&_modver=1.0&_dom=cdsp", &hBench);
    if (orc != 0) {
        fprintf(stderr, "  FAIL: remote_handle64_open(libbenchmark_skel.so) failed: %d\n", orc);
        return false;
    }

    // Verify remote_handle64_control on live handle
    remote_dsp_capability archCap = {CDSP_DOMAIN_ID, ARCH_VER, 0u};
    remote_rpc_get_domain dom = {-1};
    if (api.handle64_control(hBench, DSPRPC_GET_DSP_INFO, &archCap, sizeof(archCap)) != 0 || archCap.capability != 0x68u ||
        api.handle64_control(hBench, DSPRPC_GET_DOMAIN, &dom, sizeof(dom)) != 0 || dom.domain != CDSP_DOMAIN_ID) {
        fprintf(stderr, "  FAIL: remote_handle64_control failed on live handle\n");
        (void)api.handle64_close(hBench);
        return false;
    }

    // Verify live remote_mmap64 / remote_munmap64 on active session
    void* buf = api.mem_alloc2(RPCMEM_HEAP_ID_SYSTEM, RPCMEM_DEFAULT_FLAGS, 4096);
    if (buf) {
        const int bfd = api.mem_to_fd(buf);
        uint64_t dspVa = 0;
        const int mrc = api.mmap64(bfd, FASTRPC_MAP_FD, 0u, 4096, &dspVa);
        if (mrc == 0 && dspVa != 0u) {
            const int urc = api.munmap64(dspVa, 4096);
            printf("  remote_mmap64/munmap64 live: dspVa=0x%llX unmap=%d\n", static_cast<unsigned long long>(dspVa), urc);
        } else {
            printf("  NOTE: remote_mmap64 returned %d (dspVa=0x%llX) on this firmware/shell\n", mrc,
                   static_cast<unsigned long long>(dspVa));
        }
        api.mem_free(buf);
    }

    // Boost clocks & query HVX units (method 21 => 512 on SM7325 Hexagon 770)
    int32_t clk[3] = {6, 100, 0};
    remote_arg clkArg[1] = {};
    clkArg[0].buf = {clk, sizeof(clk)};
    (void)api.handle64_invoke(hBench, REMOTE_SCALARS_MAKE(2, 1, 0), clkArg);

    int32_t hvxUnits = 0;
    remote_arg hvxArg[1] = {};
    hvxArg[0].buf = {&hvxUnits, sizeof(hvxUnits)};
    const int hvxRc = api.handle64_invoke(hBench, REMOTE_SCALARS_MAKE(21, 0, 1), hvxArg);
    const int hvxBytes = (hvxRc > 0) ? hvxRc : hvxUnits;
    printf("  benchmark_get_hvx_units: rc=%d hvxBytes=%d (%d x 128B)\n", hvxRc, hvxBytes, hvxBytes / 128);

    uint64_t totalDspUs = 0;
    bool workloadOk = (hvxRc >= 0 && hvxBytes > 0);
    for (uint32_t b = 0; b < batches; ++b) {
        int32_t cIn[4] = {1, 4, static_cast<int32_t>(iters), 0};
        int32_t cStat[2] = {};
        remote_arg cArgs[2] = {};
        cArgs[0].buf = {cIn, sizeof(cIn)};
        cArgs[1].buf = {cStat, sizeof(cStat)};
        const int rc = api.handle64_invoke(hBench, REMOTE_SCALARS_MAKE(26, 1, 1), cArgs);
        if (rc != 0) {
            fprintf(stderr, "  FAIL: convdw_hmx_hvx batch %u failed: %d\n", b, rc);
            workloadOk = false;
            break;
        }
        totalDspUs += static_cast<uint64_t>(cStat[0]);
    }
    (void)api.handle64_close(hBench);

    if (workloadOk) {
        const uint64_t totalIters = static_cast<uint64_t>(iters) * batches;
        printf("  PASS: %llu int8 HMX+HVX conv iters completed in %llu us\n",
               static_cast<unsigned long long>(totalIters), static_cast<unsigned long long>(totalDspUs));
    }

    if (hasNpu) {
        // Brief pause so EpiNpu's worker thread finishes accounting the final pulse fence.
        Sleep(100);
        EPINPU_ESCAPE_INFO npuAfter = {};
        if (!epi::cdsprpc::npu_client::QueryEpiNpuInfo(npuAfter)) {
            fprintf(stderr, "  FAIL: EpiNpu query failed after workload\n");
            return false;
        }
        const uint64_t dJobs = npuAfter.TotalJobsCompleted - npuBefore.TotalJobsCompleted;
        const uint64_t dBusy = npuAfter.TotalBusyUs - npuBefore.TotalBusyUs;
        printf("  EpiNpu AFTER : completedJobs=%llu (+%llu)  totalBusyUs=%llu us (+%llu us)\n",
               static_cast<unsigned long long>(npuAfter.TotalJobsCompleted), static_cast<unsigned long long>(dJobs),
               static_cast<unsigned long long>(npuAfter.TotalBusyUs), static_cast<unsigned long long>(dBusy));
        if (dJobs == 0u || dBusy == 0u) {
            fprintf(stderr, "  FAIL: automatic EpiNpu Node-0 telemetry did not increment (set EPINPU_DISABLE_TELEMETRY=0?)\n");
            return false;
        }
        printf("  PASS: automatic EpiNpu Node-0 telemetry verified (+%llu jobs, +%llu us)\n",
               static_cast<unsigned long long>(dJobs), static_cast<unsigned long long>(dBusy));
    }
    return workloadOk;
}

// Minimal version-agnostic QNN 2.x header types (matches QnnInterface.h prefix).
struct QnnVersion {
    uint32_t major;
    uint32_t minor;
    uint32_t patch;
};
struct QnnApiVersion {
    QnnVersion coreApiVersion;
    QnnVersion backendApiVersion;
};
struct QnnInterfaceHeader {
    uint32_t backendId;
    uint32_t reserved;
    const char* providerName;
    QnnApiVersion apiVersion;
};
using PFN_QnnInterface_getProviders = uint64_t (*)(const QnnInterfaceHeader*** providerList, uint32_t* numProviders);
using PFN_QnnBackend_create = uint64_t (*)(void* logger, const void** config, void** backend);
using PFN_QnnBackend_free = uint64_t (*)(void* backend);
using PFN_QnnDevice_getPlatformInfo = uint64_t (*)(void* logger, const void** platformInfo);
using PFN_QnnDevice_freePlatformInfo = uint64_t (*)(void* logger, const void* platformInfo);

bool CheckQnnDll(const wchar_t* dllPath) {
    printf("[5/5] Probing Qualcomm QNN DLL: %ls\n", dllPath);

    wchar_t dir[MAX_PATH] = {};
    wcscpy_s(dir, dllPath);
    if (wchar_t* slash = wcsrchr(dir, L'\\')) {
        *slash = L'\0';
        (void)SetDllDirectoryW(dir);
    }

    HMODULE hQnn = LoadLibraryW(dllPath);
    if (!hQnn) {
        fprintf(stderr, "  FAIL: LoadLibraryW failed (Win32 error %lu)\n", GetLastError());
        return false;
    }

    auto getProviders = reinterpret_cast<PFN_QnnInterface_getProviders>(GetProcAddress(hQnn, "QnnInterface_getProviders"));
    if (!getProviders) {
        fprintf(stderr, "  FAIL: QnnInterface_getProviders export not found\n");
        FreeLibrary(hQnn);
        return false;
    }

    const QnnInterfaceHeader** providers = nullptr;
    uint32_t numProviders = 0;
    const uint64_t err = getProviders(&providers, &numProviders);
    if (err != 0 || !providers || !numProviders || !providers[0]) {
        fprintf(stderr, "  FAIL: QnnInterface_getProviders returned 0x%llX (count=%u)\n",
                static_cast<unsigned long long>(err), numProviders);
        FreeLibrary(hQnn);
        return false;
    }

    const QnnInterfaceHeader* p0 = providers[0];
    printf("  provider[0]: id=%u name='%s' coreApi=%u.%u.%u backendApi=%u.%u.%u (count=%u)\n",
           p0->backendId, p0->providerName ? p0->providerName : "(null)",
           p0->apiVersion.coreApiVersion.major, p0->apiVersion.coreApiVersion.minor, p0->apiVersion.coreApiVersion.patch,
           p0->apiVersion.backendApiVersion.major, p0->apiVersion.backendApiVersion.minor, p0->apiVersion.backendApiVersion.patch,
           numProviders);

    auto fnCreate = reinterpret_cast<PFN_QnnBackend_create>(GetProcAddress(hQnn, "QnnBackend_create"));
    auto fnFree = reinterpret_cast<PFN_QnnBackend_free>(GetProcAddress(hQnn, "QnnBackend_free"));
    auto fnPlat = reinterpret_cast<PFN_QnnDevice_getPlatformInfo>(GetProcAddress(hQnn, "QnnDevice_getPlatformInfo"));
    auto fnFreePlat = reinterpret_cast<PFN_QnnDevice_freePlatformInfo>(GetProcAddress(hQnn, "QnnDevice_freePlatformInfo"));

    if (fnCreate) {
        void* backend = nullptr;
        const uint64_t crc = fnCreate(nullptr, nullptr, &backend);
        printf("  QnnBackend_create -> 0x%llX (handle=%p)\n", static_cast<unsigned long long>(crc), backend);
        if (crc != 0) {
            FreeLibrary(hQnn);
            return false;
        }
        if (fnPlat) {
            const void* info = nullptr;
            const uint64_t prc = fnPlat(nullptr, &info);
            printf("  QnnDevice_getPlatformInfo -> 0x%llX (info=%p)\n", static_cast<unsigned long long>(prc), info);
            if (prc == 0 && info && fnFreePlat) (void)fnFreePlat(nullptr, info);
        }
        if (backend && fnFree) (void)fnFree(backend);
    } else {
        printf("  NOTE: direct QnnBackend_create C export not present; QnnInterface_getProviders succeeded.\n");
    }

    FreeLibrary(hQnn);
    printf("  PASS: QNN DLL smoke test complete\n");
    return true;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    bool skipDsp = false;
    bool useUnsigned = false;
    uint32_t iters = 100u;
    uint32_t batches = 5u;
    const wchar_t* qnnDll = nullptr;

    for (int i = 1; i < argc; ++i) {
        if (!wcscmp(argv[i], L"--skip-dsp")) {
            skipDsp = true;
        } else if (!wcscmp(argv[i], L"--unsigned")) {
            useUnsigned = true;
        } else if (!wcscmp(argv[i], L"--iters") && i + 1 < argc) {
            iters = static_cast<uint32_t>(wcstoul(argv[++i], nullptr, 0));
            if (!iters) iters = 100u;
        } else if (!wcscmp(argv[i], L"--batches") && i + 1 < argc) {
            batches = static_cast<uint32_t>(wcstoul(argv[++i], nullptr, 0));
            if (!batches) batches = 1u;
        } else if (!wcscmp(argv[i], L"--qnn-dll") && i + 1 < argc) {
            qnnDll = argv[++i];
        } else {
            fprintf(stderr, "Usage: epiqnnprobe.exe [--skip-dsp] [--unsigned] [--iters <N>] [--batches <B>] [--qnn-dll <path>]\n");
            return 2;
        }
    }

    RpcApi api;
    bool ok = true;
    ok &= CheckExports(api);
    if (!ok) return 1;

    ok &= CheckCapabilitiesAndControl(api, useUnsigned);
    ok &= CheckRpcMemAndReg(api);
    if (!skipDsp) {
        ok &= CheckDspWorkloadAndTelemetry(api, iters, batches);
    } else {
        printf("[4/5] SKIP (--skip-dsp)\n");
    }
    if (qnnDll) {
        ok &= CheckQnnDll(qnnDll);
    } else {
        printf("[5/5] SKIP (no --qnn-dll supplied)\n");
    }

    api.mem_deinit();
    printf("epiqnnprobe: %s\n", ok ? "ALL CHECKS PASSED" : "FAILED");
    return ok ? 0 : 1;
}
