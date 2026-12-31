// SPDX-License-Identifier: MIT
// Host x64 ASan unit tests for Stage-3 libcdsprpc core (src/userspace/cdsprpc_core.hxx):
//   1. ParseHexagonArchVer & QueryDspCapability (SM7325 / kActiveCdspSocProfile)
//   2. ApplyHandleControl / ApplySessionControl / ApplySetMode (Qualcomm & legacy IDs)
//   3. MemTracker (rpcmem alloc/alloc2/free/to_fd, register_buf/attr, register_dma_handle/attr,
//      register_fd, remote_mmap64/munmap64, fastrpc_mmap/munmap, Deinit leak-freedom)
//   4. NpuTelemetryGate (env opt-out, real-work handle filter, tiny-call cooldown, single in-flight)
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

#include "../src/userspace/cdsprpc_core.hxx"

namespace {

int g_checks = 0;
int g_failures = 0;

void CheckImpl(bool cond, const char* expr, int line) {
    ++g_checks;
    if (!cond) {
        ++g_failures;
        std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
    }
}
#define CHECK(expr) CheckImpl(static_cast<bool>(expr), #expr, __LINE__)

struct MockBackendState {
    bool sessionReady = false;
    bool failEnsure = false;
    bool failMmap = false;
    int32_t nextDriverFd = 10;
    uint64_t nextDspVaddr = 0x90000000ull;
    uint32_t allocCalls = 0;
    uint32_t freeCalls = 0;
    uint32_t reserveCalls = 0;
    uint32_t mmapCalls = 0;
    uint32_t munmapCalls = 0;
    bool lastDspMapFlag = false;
    uint32_t lastAttrs = 0;
    std::map<void*, size_t> liveAllocs;
    std::map<int32_t, uint64_t> liveDriverMaps;

    static void* AllocPages(size_t bytes, bool noAccess, void* ctx) {
        auto* s = static_cast<MockBackendState*>(ctx);
        ++s->allocCalls;
        if (noAccess) ++s->reserveCalls;
        void* p = std::malloc(bytes);
        if (p) s->liveAllocs[p] = bytes;
        return p;
    }
    static void FreePages(void* ptr, size_t, void* ctx) {
        auto* s = static_cast<MockBackendState*>(ctx);
        ++s->freeCalls;
        auto it = s->liveAllocs.find(ptr);
        CHECK(it != s->liveAllocs.end());
        if (it != s->liveAllocs.end()) s->liveAllocs.erase(it);
        std::free(ptr);
    }
    static bool HasSession(void* ctx) { return static_cast<MockBackendState*>(ctx)->sessionReady; }
    static bool EnsureSession(void* ctx) {
        auto* s = static_cast<MockBackendState*>(ctx);
        if (s->failEnsure) return false;
        s->sessionReady = true;
        return true;
    }
    static bool DriverMmap(bool dspMap, uint32_t attrs, uint64_t length, uint64_t,
                           int32_t& outFd, uint64_t& outDspVaddr, uint64_t& outLength, void* ctx) {
        auto* s = static_cast<MockBackendState*>(ctx);
        if (s->failMmap) return false;
        ++s->mmapCalls;
        s->lastDspMapFlag = dspMap;
        s->lastAttrs = attrs;
        const uint64_t aligned = (length + 0xFFFull) & ~0xFFFull;
        outFd = s->nextDriverFd++;
        outDspVaddr = s->nextDspVaddr;
        s->nextDspVaddr += aligned;
        outLength = aligned;
        s->liveDriverMaps[outFd] = outDspVaddr;
        return true;
    }
    static void DriverMunmap(int32_t driverFd, uint64_t dspVaddr, uint64_t, void* ctx) {
        auto* s = static_cast<MockBackendState*>(ctx);
        ++s->munmapCalls;
        auto it = s->liveDriverMaps.find(driverFd);
        CHECK(it != s->liveDriverMaps.end() && it->second == dspVaddr);
        if (it != s->liveDriverMaps.end()) s->liveDriverMaps.erase(it);
    }

    epi::cdsprpc::RpcMemBackend Make() {
        epi::cdsprpc::RpcMemBackend be = {};
        be.allocPages = AllocPages;
        be.freePages = FreePages;
        be.hasSession = HasSession;
        be.ensureSession = EnsureSession;
        be.driverMmap = DriverMmap;
        be.driverMunmap = DriverMunmap;
        be.ctx = this;
        return be;
    }
};

void TestCapabilitiesAndControl() {
    using namespace epi::cdsprpc;

    CHECK(ParseHexagonArchVer("v68") == 0x68u);
    CHECK(ParseHexagonArchVer("V73") == 0x73u);
    CHECK(ParseHexagonArchVer(epi::cdsp::kActiveCdspSocProfile.hexagonArch) == 0x68u);
    CHECK(ParseHexagonArchVer("invalid") == 0u);
    CHECK(ParseHexagonArchVer(nullptr) == 0u);

    uint32_t val = 999u;
    // DOMAIN_SUPPORT
    CHECK(QueryDspCapability(CDSP_DOMAIN_ID, DOMAIN_SUPPORT, val) == 0 && val == 1u);
    CHECK(QueryDspCapability(ADSP_DOMAIN_ID, DOMAIN_SUPPORT, val) == 0 && val == 0u);
    CHECK(QueryDspCapability(SDSP_DOMAIN_ID, DOMAIN_SUPPORT, val) == 0 && val == 0u);
    CHECK(QueryDspCapability(MDSP_DOMAIN_ID, DOMAIN_SUPPORT, val) == 0 && val == 0u);
    // Non-CDSP domain fails for CDSP-specific attrs
    CHECK(QueryDspCapability(ADSP_DOMAIN_ID, ARCH_VER, val) != 0);
    // SM7325 Hexagon 770 capabilities
    CHECK(QueryDspCapability(CDSP_DOMAIN_ID, UNSIGNED_PD_SUPPORT, val) == 0 && val == 1u);
    CHECK(QueryDspCapability(CDSP_DOMAIN_ID, HVX_SUPPORT_64B, val) == 0 && val == 0u);
    CHECK(QueryDspCapability(CDSP_DOMAIN_ID, HVX_SUPPORT_128B, val) == 0 && val == 4u);
    CHECK(QueryDspCapability(CDSP_DOMAIN_ID, VTCM_PAGE, val) == 0 && val == (4u * 1024u * 1024u));
    CHECK(QueryDspCapability(CDSP_DOMAIN_ID, VTCM_COUNT, val) == 0 && val == 1u);
    CHECK(QueryDspCapability(CDSP_DOMAIN_ID, ARCH_VER, val) == 0 && val == 0x68u);
    CHECK(QueryDspCapability(CDSP_DOMAIN_ID, HMX_SUPPORT_DEPTH, val) == 0 && val == 1u);
    CHECK(QueryDspCapability(CDSP_DOMAIN_ID, HMX_SUPPORT_SPATIAL, val) == 0 && val == 1u);
    CHECK(QueryDspCapability(CDSP_DOMAIN_ID, ASYNC_FASTRPC_SUPPORT, val) == 0 && val == 0u);
    CHECK(QueryDspCapability(CDSP_DOMAIN_ID, STATUS_NOTIFICATION_SUPPORT, val) == 0 && val == 0u);
    CHECK(QueryDspCapability(CDSP_DOMAIN_ID, DOMAIN_RPC_SUPPORT, val) == 0 && val == 1u);
    CHECK(QueryDspCapability(CDSP_DOMAIN_ID, DMA_HANDLE_REVERSE_RPC_CAPABILITY, val) == 0 && val == 1u);
    CHECK(QueryDspCapability(CDSP_DOMAIN_ID, 0x99u, val) != 0);

    ControlConfig cfg = {};
    // Handle control: latency, dsp info, wakelock, domain, pm, thread params (12 bytes)
    CHECK(ApplyHandleControl(cfg, DSPRPC_CONTROL_LATENCY, nullptr, 8) != 0);
    remote_rpc_control_latency badLat = {99u, 10u};
    CHECK(ApplyHandleControl(cfg, DSPRPC_CONTROL_LATENCY, &badLat, sizeof(badLat)) != 0);
    remote_rpc_control_latency goodLat = {RPC_ADAPTIVE_QOS, 250u};
    CHECK(ApplyHandleControl(cfg, DSPRPC_CONTROL_LATENCY, &goodLat, sizeof(goodLat)) == 0);
    CHECK(cfg.latencyEnable == RPC_ADAPTIVE_QOS && cfg.latencyValue == 250u);

    remote_rpc_control_wakelock wl = {1u};
    CHECK(ApplyHandleControl(cfg, DSPRPC_CONTROL_WAKELOCK, &wl, sizeof(wl)) == 0 && cfg.wakelockEnable == 1u);

    remote_rpc_control_pm pm = {500u};
    CHECK(ApplyHandleControl(cfg, DSPRPC_CONTROL_PM, &pm, sizeof(pm)) == 0 && cfg.pmTimeout == 500u);

    remote_rpc_get_domain dom = {-1};
    CHECK(ApplyHandleControl(cfg, DSPRPC_GET_DOMAIN, &dom, sizeof(dom)) == 0 && dom.domain == CDSP_DOMAIN_ID);

    remote_dsp_capability cap = {CDSP_DOMAIN_ID, ARCH_VER, 0u};
    CHECK(ApplyHandleControl(cfg, DSPRPC_GET_DSP_INFO, &cap, sizeof(cap)) == 0 && cap.capability == 0x68u);

    remote_rpc_thread_params tp = {CDSP_DOMAIN_ID, 180, 65536};
    CHECK(ApplyHandleControl(cfg, FASTRPC_THREAD_PARAMS, &tp, sizeof(tp)) == 0);
    CHECK(cfg.threadPrio == 180 && cfg.threadStackSize == 65536);

    // Session control: thread params, unsigned module (both Qualcomm id=2 and legacy id=11), capability query (id=2, 12 bytes)
    remote_rpc_thread_params tp2 = {-1, 210, 131072};
    CHECK(ApplySessionControl(cfg, FASTRPC_THREAD_PARAMS, &tp2, sizeof(tp2)) == 0);
    CHECK(cfg.threadPrio == 210 && cfg.threadStackSize == 131072);

    remote_rpc_control_unsigned_module umOn = {CDSP_DOMAIN_ID, 1};
    CHECK(ApplySessionControl(cfg, DSPRPC_CONTROL_UNSIGNED_MODULE_QCOM, &umOn, sizeof(umOn)) == 0 && cfg.unsignedModule);
    remote_rpc_control_unsigned_module umOff = {CDSP_DOMAIN_ID, 0};
    CHECK(ApplySessionControl(cfg, DSPRPC_CONTROL_UNSIGNED_MODULE, &umOff, sizeof(umOff)) == 0 && !cfg.unsignedModule);
    remote_rpc_control_unsigned_module umBad = {ADSP_DOMAIN_ID, 1};
    CHECK(ApplySessionControl(cfg, DSPRPC_CONTROL_UNSIGNED_MODULE_QCOM, &umBad, sizeof(umBad)) != 0);

    remote_dsp_capability sessCap = {CDSP_DOMAIN_ID, VTCM_PAGE, 0u};
    CHECK(ApplySessionControl(cfg, DSPRPC_GET_DSP_INFO, &sessCap, sizeof(sessCap)) == 0 && sessCap.capability == (4u * 1024u * 1024u));

    // Mode control
    CHECK(ApplySetMode(cfg, REMOTE_MODE_SERIAL) == 0 && cfg.mode == REMOTE_MODE_SERIAL);
    CHECK(ApplySetMode(cfg, REMOTE_MODE_PARALLEL) == 0 && cfg.mode == REMOTE_MODE_PARALLEL);
    CHECK(ApplySetMode(cfg, 9u) != 0);
}

void TestMemTracker() {
    using namespace epi::cdsprpc;

    MockBackendState st;
    const RpcMemBackend be = st.Make();
    MemTracker mt;

    // 1. Offline rpcmem_alloc (no active session) uses unique fallback FDs
    void* p1 = mt.Alloc(be, RPCMEM_DEFAULT_FLAGS, 100u);
    void* p2 = mt.Alloc(be, RPCMEM_FLAG_CACHED, 8192u);
    CHECK(p1 != nullptr && p2 != nullptr);
    CHECK(mt.ToFd(p1) == 0x1000 && mt.ToFd(p2) == 0x1001);
    CHECK(mt.ToFd(nullptr) == -1);
    CHECK(st.mmapCalls == 0u);
    // Zero-size & overflow rejected
    CHECK(mt.Alloc(be, 0u, 0u) == nullptr);
    CHECK(mt.Alloc(be, 0u, SIZE_MAX) == nullptr);

    // 2. Register buf/attr, deregister does NOT free rpcmem-owned allocation
    mt.RegisterBufAttr(be, p1, 4096, mt.ToFd(p1), FASTRPC_ATTR_COHERENT);
    mt.RegisterBufAttr(be, p1, 4096, -1, 0);
    CHECK(mt.ToFd(p1) == 0x1000);
    CHECK(mt.ActiveMemCount() == 2u);

    // 3. remote_register_fd reserves a no-access sentinel, deregister releases it cleanly
    void* fdSentinel = mt.RegisterFd(be, 55, 5000);
    CHECK(fdSentinel != nullptr && st.reserveCalls == 1u);
    CHECK(mt.ToFd(fdSentinel) == 55);
    CHECK(mt.RegisterFd(be, 55, 5000) == fdSentinel);  // idempotent for same fd
    mt.RegisterBufAttr(be, fdSentinel, 5000, -1, 0);
    CHECK(mt.ToFd(fdSentinel) == -1 && mt.ActiveMemCount() == 2u);

    // 4. DMA handle registration
    CHECK(mt.RegisterDmaHandleAttr(77, 16384u, FASTRPC_ATTR_COHERENT) == 0);
    CHECK(mt.RegisterDmaHandleAttr(-5, 16384u, 0u) != 0);
    CHECK(mt.RegisterDmaHandleAttr(78, 0u, 0u) != 0);
    uint32_t dLen = 0, dAttr = 0;
    CHECK(mt.LookupDmaHandle(77, dLen, dAttr) && dLen == 16384u && dAttr == FASTRPC_ATTR_COHERENT);
    CHECK(mt.RegisterDmaHandleAttr(-1, 0u, 0u) == 0);  // deregister no-op OK

    // 5. remote_mmap64 / munmap64 when ensureSession fails -> -1 cleanly
    st.failEnsure = true;
    uint64_t va = 0;
    CHECK(mt.Mmap64(be, 10, FASTRPC_MAP_FD, 0u, 4096, &va) != 0);
    st.failEnsure = false;

    // 6. remote_mmap64 / munmap64 with active session (verifies dspMap=true and attrs preserved)
    CHECK(mt.Mmap64(be, mt.ToFd(p2), FASTRPC_MAP_FD, 0u, 8192, &va) == 0 && va == 0x90000000ull);
    CHECK(st.lastDspMapFlag && st.lastAttrs == FASTRPC_MAP_FD);
    CHECK(mt.ActiveMmapCount() == 1u);
    CHECK(mt.Munmap64(be, va, 8192) == 0 && mt.ActiveMmapCount() == 0u);
    CHECK(mt.Munmap64(be, va, 8192) != 0);  // double unmap rejected

    // 7. fastrpc_mmap / fastrpc_munmap
    uint8_t dummyUser[4096] = {};
    CHECK(mt.FastrpcMmap(be, ADSP_DOMAIN_ID, 33, dummyUser, 0, 4096, FASTRPC_MAP_FD) != 0);
    CHECK(mt.FastrpcMmap(be, CDSP_DOMAIN_ID, 33, dummyUser, 128, 4096, FASTRPC_MAP_FD_DELAYED) == 0);
    CHECK(mt.ActiveMmapCount() == 1u && st.lastAttrs == FASTRPC_MAP_FD_DELAYED);
    CHECK(mt.FastrpcMunmap(be, CDSP_DOMAIN_ID, 33, dummyUser, 4096) == 0 && mt.ActiveMmapCount() == 0u);

    // 8. Active-session rpcmem_alloc uses driver mmap (dspMap=false) and frees cleanly
    void* p3 = mt.Alloc(be, RPCMEM_DEFAULT_FLAGS, 4096u);
    CHECK(p3 != nullptr && !st.lastDspMapFlag && mt.ToFd(p3) >= 10 && mt.ToFd(p3) < 0x1000);
    mt.Free(be, p3);
    CHECK(mt.ToFd(p3) == -1);

    // 9. Leave one mmap + one alloc open and confirm Deinit frees everything with zero leaks
    CHECK(mt.Mmap64(be, 44, FASTRPC_MAP_FD, 0u, 4096, &va) == 0);
    mt.Deinit(be);
    CHECK(mt.ActiveMemCount() == 0u && mt.ActiveMmapCount() == 0u && mt.ActiveDmaRegCount() == 0u);
    CHECK(st.liveAllocs.empty() && st.liveDriverMaps.empty());
    CHECK(st.allocCalls == st.freeCalls && st.mmapCalls == st.munmapCalls);
}

void TestNpuTelemetryGate() {
    using namespace epi::cdsprpc;

    CHECK(IsTelemetryDisabledEnvValue("1"));
    CHECK(!IsTelemetryDisabledEnvValue("0"));
    CHECK(!IsTelemetryDisabledEnvValue(""));
    CHECK(!IsTelemetryDisabledEnvValue("10"));
    CHECK(!IsTelemetryDisabledEnvValue(nullptr));

    CHECK(!IsRealDspWorkHandle(0u));
    CHECK(!IsRealDspWorkHandle(1u));
    CHECK(!IsRealDspWorkHandle(3u));
    CHECK(IsRealDspWorkHandle(4u));
    CHECK(IsRealDspWorkHandle(0x100u));

    NpuTelemetryGate gate;
    gate.Configure(true);  // disabled via env var
    CHECK(gate.TryBeginPulse(4u, 1000ull) == 0u);

    gate.Configure(false);
    // Control handles never pulse
    CHECK(gate.TryBeginPulse(0u, 1000ull) == 0u);
    CHECK(gate.TryBeginPulse(1u, 1000ull) == 0u);
    CHECK(gate.TryBeginPulse(3u, 1000ull) == 0u);

    // Real compute call (27 ms) pulses immediately and allows immediate next pulse
    const uint64_t t1 = gate.TryBeginPulse(4u, 1000ull);
    CHECK(t1 != 0u);
    CHECK(gate.TryBeginPulse(4u, 2000ull) == 0u);  // single in-flight guard
    CHECK(gate.EndPulse(t1, 28000ull) == 27000u);

    const uint64_t t2 = gate.TryBeginPulse(4u, 28100ull);
    CHECK(t2 != 0u && t2 != t1);
    // Tiny call (100 us) triggers cooldown for next 5 ms
    CHECK(gate.EndPulse(t2, 28200ull) == 100u);
    CHECK(gate.TryBeginPulse(4u, 29000ull) == 0u);
    CHECK(gate.TryBeginPulse(4u, 33200ull) != 0u);
}

}  // namespace

int main() {
    TestCapabilitiesAndControl();
    TestMemTracker();
    TestNpuTelemetryGate();
    std::printf("cdsprpc_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
