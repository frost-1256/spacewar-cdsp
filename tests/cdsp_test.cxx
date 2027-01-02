// SPDX-License-Identifier: MIT
// Comprehensive x64 ASan host unit tests for EpiCdsp pure integer C++17 core:
//   1. cdsp_smmu_guard.hxx (all 13 CB25..CB37, SMR=0x84200000|sid, sid_pos=32, fault & bad-config rejection)
//   2. frpc_wire.hxx       (64 args, handles, multi-page PhysPage[], RMIDs 0..11, unsigned PD, replies, tunnel)
//   3. frpc_mux.hxx        (64-slot concurrent dispatch, OOO replies, stale-seq rejection, abandon/drain, SSR abort)
//   4. apps_mem.hxx        (map64/unmap64, map32/unmap32, limits, double-unmap rejection, leak-free ReleaseAll)
//   5. sandbox.hxx + apps_std.hxx (CDSP trees, bare .so lookup, getenv, read-only enforcement, path-traversal rejection)
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../src/common/autoguard.hxx"
#include "../src/rpc/apps_mem.hxx"
#include "../src/rpc/apps_std.hxx"
#include "../src/rpc/cdsp_smmu_guard.hxx"
#include "../src/rpc/frpc_mux.hxx"
#include "../src/rpc/frpc_wire.hxx"
#include "../src/rpc/sandbox.hxx"
#include "../src/rpc/text.hxx"
#include "../src/npu/epinpu_core.hxx"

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

// =================================================================================================================
// 1. CDSP SMMU Guard tests (all 13 SM7325 CB25..CB37, SMR MASK=0x0420, sid_pos=32)
// =================================================================================================================

class FakeSmmu {
public:
    FakeSmmu() {
        gr0[0x000] = 0x00000000u;  // sCR0: CLIENTPD = 0 (SMMU enabled)
        gr0[0x020] = 75u;          // IDR0: 75 SMRs
        gr0[0x024] = (6u << 28) | 61u;  // IDR1: 4K pages (bit31=0), NUMPAGENDXB=6 => firstBank=128, 61 banks
        gr0[0x048] = 0u;           // sGFSR = 0
        // Populate live-verified SMR[26..38] -> S2CR[26..38] -> CB25..CB37
        for (uint32_t i = 0; i < epi::cdsp::smmu::kStreams; ++i) {
            const uint32_t idx = 26u + i;
            const auto& exp = epi::cdsp::smmu::kExpected[i];
            gr0[0x800u + 4u * idx] = epi::cdsp::smmu::ExpectedSmr(exp.sid);  // 0x84200000 | sid
            gr0[0xC00u + 4u * idx] = exp.bank;                               // TYPE=0 (TRANS), CBNDX=bank
        }
    }

    bool Open(uint32_t physicalPage) {
        if (failPage && physicalPage == failPage) return false;
        currentPage = physicalPage;
        openedPages.push_back(physicalPage);
        return true;
    }

    uint32_t Read(uint32_t offset) const {
        if (currentPage == epi::cdsp::smmu::kBase) {
            auto it = gr0.find(offset);
            return it != gr0.end() ? it->second : 0u;
        }
        const uint32_t bank = ((currentPage - epi::cdsp::smmu::kBase) >> 12) - 128u;
        auto bit = banks.find(bank);
        if (bit == banks.end()) return 0u;
        auto rit = bit->second.find(offset);
        return rit != bit->second.end() ? rit->second : 0u;
    }

    void Close() { currentPage = 0; }

    std::map<uint32_t, uint32_t> gr0;
    std::map<uint32_t, std::map<uint32_t, uint32_t>> banks;
    std::vector<uint32_t> openedPages;
    uint32_t currentPage = 0;
    uint32_t failPage = 0;
};

void TestSmmuGuard() {
    namespace smmu = epi::cdsp::smmu;

    // Verify table matches SM7325 hardware map (CB25..CB37, 0x1181..0x1188 + 0x118B..0x118F, skipping 0x1189/0x118A)
    CHECK(smmu::kStreams == 13u);
    CHECK(smmu::ExpectedSmr(0x1181u) == 0x84201181u);
    CHECK(smmu::ExpectedSmr(0x1188u) == 0x84201188u);
    CHECK(smmu::ExpectedSmr(0x118Bu) == 0x8420118Bu);
    CHECK(smmu::ExpectedSmr(0x118Fu) == 0x8420118Fu);

    // sid_pos = 32 device address encoding + UsableMemory checks
    CHECK(smmu::DeviceAddress(0x88F00000ull, 0x1181u) == 0x0000000188F00000ull);
    CHECK(smmu::DeviceAddress(0x80001000ull, 0x118Bu) == 0x0000000B80001000ull);
    CHECK(smmu::DeviceAddress(0xF7FFF000ull, 0x118Fu) == 0x0000000FF7FFF000ull);
    CHECK(smmu::UsableMemory(0x80000000ull, 0x00400000ull));
    CHECK(smmu::UsableMemory(0xFFFFF000ull, 0x00001000ull));
    CHECK(!smmu::UsableMemory(0xFFFFF000ull, 0x00002000ull));  // crosses 4 GiB
    CHECK(!smmu::UsableMemory(0x100000000ull, 0x1000ull));     // >= 4 GiB
    CHECK(!smmu::UsableMemory(0x80000001ull, 0x1000ull));      // not page aligned
    CHECK(!smmu::UsableMemory(0x80000000ull, 0ull));           // empty

    // Happy path: all 13 CBs clean
    FakeSmmu hw;
    smmu::Report rep = {};
    smmu::Inspect(hw, rep);
    CHECK(rep.ran == 1u);
    CHECK(rep.blockers == 0u);
    CHECK(smmu::SafeCount(rep) == 13u);
    for (uint32_t i = 0; i < smmu::kStreams; ++i) {
        CHECK(rep.streams[i].blockers == 0u);
        CHECK(rep.streams[i].matches == 1u);
        CHECK(rep.streams[i].index == 26u + i);
        CHECK(rep.streams[i].bank == 25u + i);
        CHECK(rep.streams[i].bankRead == 1u);
    }

    // ChooseStream with usedMask allocates all 13 CBs uniquely then returns nullptr
    uint32_t usedMask = 0;
    for (uint32_t i = 0; i < 13u; ++i) {
        uint32_t idx = 99u;
        const smmu::Stream* s = smmu::ChooseStream(rep, usedMask, &idx);
        CHECK(s != nullptr && idx == i && s->bank == 25u + i);
        usedMask |= (1u << idx);
    }
    CHECK(smmu::ChooseStream(rep, usedMask) == nullptr);

    // Stage-1 active on CB25 blocks CB25 only; CB26 is chosen next
    hw.banks[25u][0x000u] = 1u;  // SCTLR.M = 1
    smmu::Inspect(hw, rep);
    CHECK((rep.streams[0].blockers & smmu::kStage1On) != 0);
    CHECK(smmu::SafeCount(rep) == 12u);
    const smmu::Stream* next = smmu::ChooseStream(rep);
    CHECK(next != nullptr && next->sid == 0x1182u && next->bank == 26u);
    hw.banks[25u][0x000u] = 0u;

    // Bank fault on CB27 (FSR bit 1 = TF)
    hw.banks[27u][0x058u] = 0x00000002u;
    smmu::Inspect(hw, rep);
    CHECK((rep.streams[2].blockers & smmu::kBankFault) != 0);
    CHECK(smmu::SafeCount(rep) == 12u);
    hw.banks[27u][0x058u] = 0u;

    // Wrong SMR mask (0x0000 instead of 0x0420) on SMR[28] -> kEntry and bank NOT read
    hw.gr0[0x800u + 4u * 28u] = 0x80001183u;
    smmu::Inspect(hw, rep);
    CHECK((rep.streams[2].blockers & smmu::kEntry) != 0);
    CHECK(rep.streams[2].bankRead == 0u);
    hw.gr0[0x800u + 4u * 28u] = smmu::ExpectedSmr(0x1183u);

    // Duplicate SMR match on 0x1184 -> kMatch
    hw.gr0[0x800u + 4u * 70u] = smmu::ExpectedSmr(0x1184u);
    smmu::Inspect(hw, rep);
    CHECK((rep.streams[3].blockers & smmu::kMatch) != 0);
    hw.gr0[0x800u + 4u * 70u] = 0u;

    // Wrong S2CR bank on 0x118F (CB36 instead of CB37) -> kBank and bank NOT read
    hw.gr0[0xC00u + 4u * 38u] = 36u;
    smmu::Inspect(hw, rep);
    CHECK((rep.streams[12].blockers & smmu::kBank) != 0);
    CHECK(rep.streams[12].bankRead == 0u);
    hw.gr0[0xC00u + 4u * 38u] = 37u;

    // Global fault (sGFSR != 0) blocks all 13 streams
    hw.gr0[0x048u] = 0x00000002u;
    smmu::Inspect(hw, rep);
    CHECK((rep.blockers & smmu::kGlobalFault) != 0);
    CHECK(smmu::SafeCount(rep) == 0u);
    hw.gr0[0x048u] = 0u;

    // SMMU disabled (sCR0.CLIENTPD = 1) blocks all 13 streams
    hw.gr0[0x000u] = 1u;
    smmu::Inspect(hw, rep);
    CHECK((rep.blockers & smmu::kSmmuOff) != 0);
    CHECK(smmu::SafeCount(rep) == 0u);
    hw.gr0[0x000u] = 0u;

    // Bad IDR0 geometry -> kLayout, no bank pages mapped
    hw.openedPages.clear();
    hw.gr0[0x020u] = 64u;
    smmu::Inspect(hw, rep);
    CHECK((rep.blockers & smmu::kLayout) != 0);
    CHECK(hw.openedPages.size() == 1u);
}

// =================================================================================================================
// 2. frpc_wire.hxx tests (64 args, multi-page PhysPage[], handles, RMIDs 0..11, unsigned PD)
// =================================================================================================================

void TestFrpcWire() {
    using namespace epi::frpc;

    // Hexagon CDSP firmware & fastrpc_shell_3 register "adsp_default_listener"
    CHECK(!strcmp(kDefaultListenerCdsp, "adsp_default_listener"));
    CHECK(sizeof(InitMmapIn) == 24 && sizeof(InitMunmapIn) == 24);
    CHECK(sizeof(InitMemMapIn) == 32 && sizeof(InitMemUnmapIn) == 24);

    // Scalars & context encoding
    const uint32_t sc = Scalars(7u, 30u, 20u, 8u, 6u, 3u);
    CHECK(ScalarsAttr(sc) == 3u);
    CHECK(ScalarsMethod(sc) == 7u);
    CHECK(ScalarsIn(sc) == 30u);
    CHECK(ScalarsOut(sc) == 20u);
    CHECK(ScalarsInHandles(sc) == 8u);
    CHECK(ScalarsOutHandles(sc) == 6u);
    CHECK(ScalarsHandles(sc) == 14u);
    CHECK(ScalarsTotal(sc) == 64u);

    const uint64_t ctx = MakeContext(0x123456ull, 63u, kDomainCdsp);
    CHECK(ContextSeq(ctx) == 0x123456ull);
    CHECK(ContextSlot(ctx) == 63u);
    CHECK(ContextDomain(ctx) == kDomainCdsp);

    // 64-argument inline call packing
    uint32_t vals[32];
    InArg in32[32];
    OutArg out32[32];
    uint32_t outs[32] = {};
    for (uint32_t i = 0; i < 32; ++i) {
        vals[i] = 0xA0000000u + i;
        in32[i] = {&vals[i], 4u};
        out32[i] = {&outs[i], 4u};
    }
    CallLayout lay64;
    CHECK(LayoutCall(in32, 32u, out32, 32u, 0x10000u, lay64));
    CHECK(lay64.totalArgs == 64u && lay64.totalPages == 64u);
    std::vector<uint8_t> block(0x10000u, 0xAA);
    const uint64_t devBase = 0x00000001'8100'0000ull;
    FillCall(block.data(), devBase, in32, 32u, out32, 32u, lay64);
    // Spot-check arg 0 and arg 31 payload + RemoteArg + InvokeBuf + PhysPage
    uint32_t copied31 = 0;
    memcpy(&copied31, block.data() + lay64.offset[31], 4);
    CHECK(copied31 == 0xA000001Fu);
    RemoteArg ra31 = {};
    memcpy(&ra31, block.data() + 31u * sizeof(RemoteArg), sizeof(ra31));
    CHECK(ra31.length == 4u && ra31.pv == (static_cast<uint32_t>(devBase) + lay64.offset[31]));
    // 65 args rejected
    CallArg args65[65];
    CHECK(!LayoutCallEx(args65, 65u, 0x20000u, lay64));

    // Multi-page external scatter-gather PhysPage[] + DMA handle packing
    const PhysPage sgPages[3] = {
        {0x00000002'8200'0000ull, 0x1000u},
        {0x00000002'8205'0000ull, 0x2000u},
        {0x00000002'8209'0000ull, 0x1000u},
    };
    const uint32_t hdrVal = 0xDEADBEEFu;
    CallArg exArgs[3] = {};
    exArgs[0].inData = &hdrVal;
    exArgs[0].size = 4u;
    exArgs[1].external = true;
    exArgs[1].size = 0x3800u;
    exArgs[1].pages = sgPages;
    exArgs[1].pageCount = 3u;
    exArgs[1].pageOffset = 0x200u;
    exArgs[2].isHandle = true;
    exArgs[2].handleFd = 42;
    exArgs[2].size = 0x4000u;

    CallLayout exLay;
    CHECK(LayoutCallEx(exArgs, 3u, 0x2000u, exLay));
    CHECK(exLay.totalArgs == 3u && exLay.totalPages == 4u);  // 1 inline + 3 SG + 0 non-ext handle
    std::vector<uint8_t> exBlock(0x2000u, 0xEE);
    FillCallEx(exBlock.data(), 0x00000002'8100'0000ull, exArgs, 3u, exLay);

    const uint32_t ibBase = 3u * sizeof(RemoteArg);
    const uint32_t ppBase = ibBase + 3u * sizeof(InvokeBuf);
    InvokeBuf ib1 = {};
    memcpy(&ib1, exBlock.data() + ibBase + 1u * sizeof(InvokeBuf), sizeof(ib1));
    CHECK(ib1.count == 3u && ib1.pageIndex == 1u);
    PhysPage ppOut[3] = {};
    memcpy(ppOut, exBlock.data() + ppBase + 1u * sizeof(PhysPage), sizeof(ppOut));
    CHECK(ppOut[0].address == sgPages[0].address && ppOut[1].size == 0x2000u && ppOut[2].address == sgPages[2].address);
    RemoteArg ra1 = {}, ra2 = {};
    memcpy(&ra1, exBlock.data() + 1u * sizeof(RemoteArg), sizeof(ra1));
    memcpy(&ra2, exBlock.data() + 2u * sizeof(RemoteArg), sizeof(ra2));
    CHECK(ra1.pv == 0x82000200u && ra1.length == 0x3800u);
    CHECK(ra2.pv == 42u && ra2.length == 0x4000u);

    // INIT_CREATE (signed) & INIT_CREATE_ATTR (unsigned PD, 4-arg and 6-arg variants)
    InitCreateCall icSigned;
    CHECK(BuildInitCreate(100, "calc_signed", 12u, 0x00000001'8300'0000ull, 0x54321u, 0x00000001'8400'0000ull, 0x400000u, 0u, 0u, false,
                          icSigned));
    CHECK(icSigned.argCount == 4u);
    CHECK(ScalarsMethod(icSigned.scalars) == kRmidInitCreate && ScalarsIn(icSigned.scalars) == 4u);
    CHECK(icSigned.args[0].size == 16u && icSigned.args[2].external && icSigned.shellPage.size == 0x55000u);

    InitCreateCall icUnsigned4;
    CHECK(BuildInitCreate(101, "calc_uns", 9u, 0x0000000B'8300'0000ull, 0x60000u, 0x0000000B'8400'0000ull, 0x400000u, kModeUnsignedModule,
                          0u, false, icUnsigned4));
    CHECK(icUnsigned4.argCount == 4u);
    CHECK(ScalarsMethod(icUnsigned4.scalars) == kRmidInitCreateAttr && ScalarsIn(icUnsigned4.scalars) == 4u);
    CHECK(icUnsigned4.inbuf.attrs == kModeUnsignedModule && icUnsigned4.args[0].size == 24u);

    InitCreateCall icUnsigned6;
    CHECK(BuildInitCreate(102, "calc_uns6", 10u, 0x0000000F'8300'0000ull, 0x60000u, 0x0000000F'8400'0000ull, 0x400000u,
                          kModeUnsignedModule, 0u, true, icUnsigned6));
    CHECK(icUnsigned6.argCount == 6u);
    CHECK(ScalarsMethod(icUnsigned6.scalars) == kRmidInitCreateAttr && ScalarsIn(icUnsigned6.scalars) == 6u);
    CHECK(icUnsigned6.args[4].size == 4u && icUnsigned6.args[5].size == 4u);

    // Unaligned imem rejected
    CHECK(!BuildInitCreate(103, "bad", 4u, 0x1000u, 0x1000u, 0x2000u, 0x1234u, 0u, 0u, false, icSigned));

    // Reply parsing (12, 16, 24 bytes including early vs final flags)
    uint8_t raw[24] = {};
    const uint64_t rctx = MakeContext(99, 7, kDomainCdsp);
    const int32_t rres = -14;
    memcpy(raw, &rctx, 8);
    memcpy(raw + 8, &rres, 4);
    Reply rep = {};
    CHECK(!ParseReply(raw, 11, rep));
    CHECK(ParseReply(raw, 12, rep) && rep.context == rctx && rep.result == -14 && rep.final);
    for (uint32_t fl = 0; fl < 5; ++fl) {
        memcpy(raw + 12, &fl, 4);
        CHECK(ParseReply(raw, 24, rep) && rep.final == (fl == 0 || fl == 3));
    }
}

// =================================================================================================================
// 3. frpc_mux.hxx tests (64-slot concurrent dispatch, OOO replies, stale-seq rejection, SSR abort)
// =================================================================================================================

class MockMuxOs final : public epi::frpc::MuxOs {
public:
    MockMuxOs() = default;

    bool Send(const void* data, uint32_t size) override {
        if (failSend.load()) return false;
        epi::frpc::Message m = {};
        if (size == sizeof(m)) memcpy(&m, data, sizeof(m));
        {
            std::lock_guard<std::mutex> lk(sentMu);
            sent.push_back(m);
        }
        sentCv.notify_all();
        return true;
    }

    epi::frpc::Wait WaitSlot(uint32_t slot, uint32_t timeoutMs, bool) override {
        std::unique_lock<std::mutex> lk(slotMu[slot]);
        if (timeoutMs == epi::frpc::kForever) {
            slotCv[slot].wait(lk, [&] { return signalled[slot]; });
            signalled[slot] = false;
            return epi::frpc::Wait::Signalled;
        }
        const bool ok = slotCv[slot].wait_for(lk, std::chrono::milliseconds(timeoutMs), [&] { return signalled[slot]; });
        if (!ok) return epi::frpc::Wait::Timeout;
        signalled[slot] = false;
        return epi::frpc::Wait::Signalled;
    }

    void SignalSlot(uint32_t slot) override {
        {
            std::lock_guard<std::mutex> lk(slotMu[slot]);
            signalled[slot] = true;
        }
        slotCv[slot].notify_all();
    }

    void ResetSlot(uint32_t slot) override {
        std::lock_guard<std::mutex> lk(slotMu[slot]);
        signalled[slot] = false;
    }

    void Lock() override { muxMu.lock(); }
    void Unlock() override { muxMu.unlock(); }
    void Barrier() override { std::atomic_thread_fence(std::memory_order_seq_cst); }

    bool WaitSentCount(size_t target, uint32_t timeoutMs = 2000u) {
        std::unique_lock<std::mutex> lk(sentMu);
        return sentCv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&] { return sent.size() >= target; });
    }

    std::atomic<bool> failSend{false};
    std::mutex muxMu;
    std::mutex sentMu;
    std::condition_variable sentCv;
    std::vector<epi::frpc::Message> sent;
    std::mutex slotMu[epi::frpc::kMuxSlots];
    std::condition_variable slotCv[epi::frpc::kMuxSlots];
    bool signalled[epi::frpc::kMuxSlots] = {};
};

void TestFrpcMux() {
    using namespace epi::frpc;

    MockMuxOs os;
    Mux mux;
    mux.Init(&os, kDomainCdsp, kMuxSlots, 1u /* slot 0 reserved for listener */);

    std::vector<std::vector<uint8_t>> slotBufs(kMuxSlots, std::vector<uint8_t>(4096u, 0));
    for (uint32_t i = 0; i < kMuxSlots; ++i) mux.SetSlotBlock(i, {slotBufs[i].data(), 4096u});

    // 1. Launch 48 concurrent calls + 1 dedicated listener call on slot 0, reply out-of-order (reverse order!)
    constexpr uint32_t kNumCalls = 48u;
    std::vector<std::thread> threads;
    std::vector<int32_t> results(kNumCalls, -999);
    std::vector<CallStatus> statuses(kNumCalls, CallStatus::SendFailed);
    std::vector<uint32_t> outVals(kNumCalls, 0);

    for (uint32_t i = 0; i < kNumCalls; ++i) {
        threads.emplace_back([&, i]() {
            const uint32_t inVal = 0x1000u + i;
            const InArg in = {&inVal, sizeof(inVal)};
            const OutArg out = {&outVals[i], sizeof(outVals[i])};
            const uint32_t pref = (i == 0) ? 0u : kAnySlot;
            statuses[i] = mux.Call(0x5000u, i + 1u, 10u + i, 2u, &in, 1u, &out, 1u, 0x00000001'8000'0000ull + i * 0x1000ull, 5000u, true,
                                   results[i], pref);
        });
    }

    CHECK(os.WaitSentCount(kNumCalls));
    CHECK(mux.InFlightCount() == kNumCalls);

    // Send an early non-final reply first (must NOT complete the call), plus wrong-domain and stale-seq replies
    std::vector<Message> snapshot;
    {
        std::lock_guard<std::mutex> lk(os.sentMu);
        snapshot = os.sent;
    }
    CHECK(!mux.OnReply({MakeContext(999999, 5, kDomainCdsp), 0, true}));                  // stale/unknown seq
    CHECK(!mux.OnReply({MakeContext(ContextSeq(snapshot[0].context), ContextSlot(snapshot[0].context), kDomainAdsp), 0, true}));  // wrong domain
    CHECK(mux.OnReply({snapshot[0].context, 0, false}));                                  // early non-final
    CHECK(mux.InFlightCount() == kNumCalls);

    // Write output values into each slot's shared memory and reply in REVERSE order
    for (int idx = static_cast<int>(kNumCalls) - 1; idx >= 0; --idx) {
        const Message& m = snapshot[static_cast<size_t>(idx)];
        const uint32_t slot = ContextSlot(m.context);
        // Locate out arg offset from RemoteArg[1] (pv low bits - deviceBase low bits)
        RemoteArg raOut = {};
        memcpy(&raOut, slotBufs[slot].data() + sizeof(RemoteArg), sizeof(raOut));
        const uint32_t outOffset = static_cast<uint32_t>(raOut.pv - static_cast<uint32_t>(m.address));
        const uint32_t echo = m.handle * 100u;
        memcpy(slotBufs[slot].data() + outOffset, &echo, sizeof(echo));
        CHECK(mux.OnReply({m.context, static_cast<int32_t>(m.handle), true}));
    }

    for (auto& t : threads) t.join();
    CHECK(mux.InFlightCount() == 0u && mux.AbandonedCount() == 0u);
    for (uint32_t i = 0; i < kNumCalls; ++i) {
        CHECK(statuses[i] == CallStatus::Ok);
        CHECK(results[i] == static_cast<int32_t>(10u + i));
        CHECK(outVals[i] == (10u + i) * 100u);
    }

    // 2. Timeout -> Abandoned slot -> stale reply rejection vs matching late reply reclaim
    os.sent.clear();
    uint64_t timedOutCtx = 0;
    int32_t r = 0;
    const CallStatus tSt = mux.Call(1u, 1u, 5u, 0u, nullptr, 0u, nullptr, 0u, 0x00000001'8000'0000ull, 20u, true, r, 0u, nullptr, &timedOutCtx);
    CHECK(tSt == CallStatus::Timeout);
    CHECK(mux.AbandonedCount() == 1u);
    // Reusing abandoned slot 0 directly must fail with Abandoned
    CHECK(mux.Call(1u, 1u, 5u, 0u, nullptr, 0u, nullptr, 0u, 0x00000001'8000'0000ull, 20u, true, r, 0u) == CallStatus::Abandoned);
    // Stale seq on slot 0 rejected
    CHECK(!mux.OnReply({MakeContext(ContextSeq(timedOutCtx) - 1u, 0u, kDomainCdsp), 0, true}));
    CHECK(mux.AbandonedCount() == 1u);
    // Late matching final reply reclaims abandoned slot 0
    CHECK(mux.OnReply({timedOutCtx, 0, true}));
    CHECK(mux.AbandonedCount() == 0u);

    // 3. SSR / GLINK disconnect cancellation wakes all concurrent waiters cleanly
    os.sent.clear();
    constexpr uint32_t kSsrThreads = 16u;
    std::vector<std::thread> ssrThreads;
    std::vector<CallStatus> ssrStatus(kSsrThreads, CallStatus::Ok);
    for (uint32_t i = 0; i < kSsrThreads; ++i) {
        ssrThreads.emplace_back([&, i]() {
            int32_t res = 0;
            ssrStatus[i] = mux.Call(2u, i + 1u, 20u, 0u, nullptr, 0u, nullptr, 0u, 0x00000001'8000'0000ull, kForever, true, res);
        });
    }
    CHECK(os.WaitSentCount(kSsrThreads));
    CHECK(mux.InFlightCount() == kSsrThreads);
    const uint32_t aborted = mux.AbortAll(CallStatus::Lost);
    CHECK(aborted == kSsrThreads);
    for (auto& t : ssrThreads) t.join();
    CHECK(mux.InFlightCount() == 0u && mux.AbandonedCount() == 0u);
    for (uint32_t i = 0; i < kSsrThreads; ++i) CHECK(ssrStatus[i] == CallStatus::Lost);
}

// =================================================================================================================
// 4. apps_mem.hxx tests (map64/unmap64, map32/unmap32, limits, double-unmap rejection, ReleaseAll)
// =================================================================================================================

class MockMemAllocator final : public epi::frpc::MemAllocator {
public:
    int32_t Map(int32_t, uint32_t, uint32_t, uint64_t, uint64_t size, epi::frpc::MemMapping& out) override {
        const uint64_t id = ++nextId;
        const uint64_t addr32 = 0x80000000ull + (id * 0x01000000ull);
        out.hostCookie = id;
        out.vapps = addr32;
        out.vadsp = epi::cdsp::smmu::DeviceAddress(addr32, 0x1181u);  // sid nibble = 1
        out.size = size;
        live[id] = size;
        ++mapCalls;
        return 0;
    }

    void Unmap(const epi::frpc::MemMapping& mapping) override {
        ++unmapCalls;
        auto it = live.find(mapping.hostCookie);
        CHECK(it != live.end());
        if (it != live.end()) live.erase(it);
    }

    uint64_t nextId = 0;
    uint32_t mapCalls = 0;
    uint32_t unmapCalls = 0;
    std::map<uint64_t, uint64_t> live;
};

void TestAppsMem() {
    using namespace epi::frpc;

    MockMemAllocator alloc;
    AppsMemServer srv;
    // Cap at 4 MiB single, 8 MiB session for limit tests
    srv.Init(&alloc, 4ull << 20, 8ull << 20);

    auto callMap64 = [&](uint64_t vin, int64_t len, uint64_t& vapps, uint64_t& vadsp) -> int32_t {
        uint8_t inBuf[32] = {};
        uint8_t outBuf[16] = {};
        const int32_t heapId = 25;
        const uint32_t ionFlags = 1, rflags = 4;
        memcpy(inBuf + 0, &heapId, 4);
        memcpy(inBuf + 4, &ionFlags, 4);
        memcpy(inBuf + 8, &rflags, 4);
        memcpy(inBuf + 16, &vin, 8);
        memcpy(inBuf + 24, &len, 8);
        TunnelCall tc;
        tc.inCount = 1;
        tc.outCount = 1;
        tc.in[0] = {inBuf, sizeof(inBuf)};
        OutArg out[1] = {{outBuf, sizeof(outBuf)}};
        const int32_t rc = srv.Invoke(kAppsMemRequestMap64, tc, out);
        memcpy(&vapps, outBuf + 0, 8);
        memcpy(&vadsp, outBuf + 8, 8);
        return rc;
    };

    auto callUnmap64 = [&](uint64_t vadsp, int64_t len) -> int32_t {
        uint8_t inBuf[16] = {};
        memcpy(inBuf + 0, &vadsp, 8);
        memcpy(inBuf + 8, &len, 8);
        TunnelCall tc;
        tc.inCount = 1;
        tc.outCount = 0;
        tc.in[0] = {inBuf, sizeof(inBuf)};
        return srv.Invoke(kAppsMemRequestUnmap64, tc, nullptr);
    };

    // Valid map64 (rounds 5000 -> 8192)
    uint64_t vapps1 = 0, vadsp1 = 0;
    CHECK(callMap64(0, 5000, vapps1, vadsp1) == 0);
    CHECK((vadsp1 >> 32) == 1ull && srv.ActiveCount() == 1u && srv.TotalMappedBytes() == 8192ull);

    // Invalid size <= 0 rejected
    uint64_t dummyA = 0, dummyB = 0;
    CHECK(callMap64(0, 0, dummyA, dummyB) == static_cast<int32_t>(kAeeBadParm));
    CHECK(callMap64(0, -4096, dummyA, dummyB) == static_cast<int32_t>(kAeeBadParm));

    // Over single-alloc limit (> 4 MiB) rejected
    CHECK(callMap64(0, static_cast<int64_t>(5ull << 20), dummyA, dummyB) == static_cast<int32_t>(kAeeNoMemory));

    // Fill up to session limit (4 MiB + 3 MiB = 7 MiB + 8 KiB OK; another 2 MiB fails)
    uint64_t vapps2 = 0, vadsp2 = 0, vapps3 = 0, vadsp3 = 0;
    CHECK(callMap64(0, static_cast<int64_t>(4ull << 20), vapps2, vadsp2) == 0);
    CHECK(callMap64(0, static_cast<int64_t>(3ull << 20), vapps3, vadsp3) == 0);
    CHECK(callMap64(0, static_cast<int64_t>(2ull << 20), dummyA, dummyB) == static_cast<int32_t>(kAeeNoMemory));

    // Unmap mismatch length rejected; valid unmap succeeds; double-unmap rejected
    CHECK(callUnmap64(vadsp1, 4096) == static_cast<int32_t>(kAeeBadParm));
    CHECK(callUnmap64(vadsp1, 5000) == 0);
    CHECK(callUnmap64(vadsp1, 5000) == static_cast<int32_t>(kAeeBadParm));
    CHECK(srv.ActiveCount() == 2u);

    // ReleaseAll frees remaining 2 mappings with zero leaks
    srv.ReleaseAll();
    CHECK(srv.ActiveCount() == 0u && srv.TotalMappedBytes() == 0u && alloc.live.empty());
    CHECK(alloc.mapCalls == alloc.unmapCalls);

    // Max 64-slot limit test
    AppsMemServer srv64;
    srv64.Init(&alloc, 1ull << 20, 64ull << 20);
    for (uint32_t i = 0; i < kMaxAppsMemAllocs; ++i) {
        uint8_t in32[20] = {}, out32[8] = {};
        const int32_t len = 4096;
        memcpy(in32 + 16, &len, 4);
        TunnelCall tc;
        tc.inCount = 1;
        tc.outCount = 1;
        tc.in[0] = {in32, sizeof(in32)};
        OutArg out[1] = {{out32, sizeof(out32)}};
        CHECK(srv64.Invoke(kAppsMemRequestMap, tc, out) == 0);
    }
    // 65th allocation rejected
    {
        uint8_t in32[20] = {}, out32[8] = {};
        const int32_t len = 4096;
        memcpy(in32 + 16, &len, 4);
        TunnelCall tc;
        tc.inCount = 1;
        tc.outCount = 1;
        tc.in[0] = {in32, sizeof(in32)};
        OutArg out[1] = {{out32, sizeof(out32)}};
        CHECK(srv64.Invoke(kAppsMemRequestMap, tc, out) == static_cast<int32_t>(kAeeNoMemory));
    }
    srv64.ReleaseAll();
    CHECK(srv64.ActiveCount() == 0u && alloc.live.empty());
}

// =================================================================================================================
// 5. sandbox.hxx & apps_std.hxx tests (CDSP paths, bare libs, read-only, path traversal)
// =================================================================================================================

class MemFileStore final : public epi::frpc::FileStore {
public:
    std::map<std::string, std::string> files;

    int Open(const char* path, epi::frpc::OpenMode, void** file) override {
        auto it = files.find(path);
        if (it == files.end()) return epi::cdsp::sandbox::kENOENT;
        *file = &it->second;
        return 0;
    }
    int Read(void* file, uint64_t offset, void* data, uint32_t size, uint32_t* done) override {
        const auto& s = *static_cast<const std::string*>(file);
        if (offset >= s.size()) {
            *done = 0;
            return 0;
        }
        const uint64_t avail = s.size() - offset;
        *done = static_cast<uint32_t>(avail < size ? avail : size);
        memcpy(data, s.data() + offset, *done);
        return 0;
    }
    int Size(void* file, uint64_t* size) override {
        *size = static_cast<const std::string*>(file)->size();
        return 0;
    }
    void Close(void*) override {}
    int Stat(const char* path, epi::frpc::FileInfo* info) override {
        if (!path || !path[0]) {
            info->directory = true;
            return 0;
        }
        auto it = files.find(path);
        if (it == files.end()) return epi::cdsp::sandbox::kENOENT;
        info->directory = false;
        info->size = it->second.size();
        return 0;
    }
    int OpenDirectory(const char*, void** dir) override {
        *dir = reinterpret_cast<void*>(1);
        return 0;
    }
    int NextName(void*, char* name) override {
        name[0] = 0;
        return 0;
    }
};

void TestSandboxAndAppsServer() {
    namespace sb = epi::cdsp::sandbox;
    using namespace epi::frpc;

    auto resolveOk = [](const char* p, sb::Kind k, const char* rel) -> bool {
        sb::Target t;
        const int err = sb::Resolve(p, static_cast<uint32_t>(strlen(p)), t);
        return err == 0 && t.kind == k && strcmp(t.relative, rel) == 0;
    };

    // Allowed CDSP paths
    CHECK(resolveOk("/vendor/dsp/cdsp/fastrpc_shell_unsigned_3", sb::Kind::ReadOnly, "fastrpc_shell_unsigned_3"));
    CHECK(resolveOk("/vendor/dsp/cdsp/fastrpc_shell_3", sb::Kind::ReadOnly, "fastrpc_shell_3"));
    CHECK(resolveOk("/dsp/cdsp/libsysmonquery_skel.so", sb::Kind::ReadOnly, "libsysmonquery_skel.so"));
    CHECK(resolveOk("/vendor/dsp/cdsp/sub/libcalc_skel.so", sb::Kind::ReadOnly, "sub\\libcalc_skel.so"));
    CHECK(resolveOk("/vendor/dsp/cdsp/sub/../libcalc_skel.so", sb::Kind::ReadOnly, "libcalc_skel.so"));
    CHECK(resolveOk("/vendor/dsp/cdsp", sb::Kind::ReadOnly, ""));
    CHECK(resolveOk("/dsp/cdsp", sb::Kind::ReadOnly, ""));
    CHECK(resolveOk("/", sb::Kind::Ancestor, ""));
    CHECK(resolveOk("/vendor/dsp", sb::Kind::Ancestor, ""));
    CHECK(resolveOk("/sys/devices/soc0/soc_id", sb::Kind::Virtual, ""));

    // Bare library name resolution (for fopen_with_env)
    sb::Target t;
    CHECK(sb::ResolveLibrary("libcalc_skel.so", 15u, t) == 0 && t.kind == sb::Kind::ReadOnly && !strcmp(t.relative, "libcalc_skel.so"));
    CHECK(sb::ResolveLibrary("../evil.so", 10u, t) == sb::kEACCES);
    CHECK(sb::ResolveLibrary("sub/evil.so", 11u, t) == sb::kEACCES);
    CHECK(sb::ResolveLibrary("sub\\evil.so", 11u, t) == sb::kEACCES);
    CHECK(sb::ResolveLibrary("NUL.so", 6u, t) == sb::kEACCES);
    CHECK(sb::ResolveLibrary("CON", 3u, t) == sb::kEACCES);

    // Strict path-traversal, Windows-special, and out-of-tree rejections
    const char* badAccess[] = {
        "/vendor/dsp/cdsp/..",
        "/vendor/dsp/cdsp/../../etc/passwd",
        "/vendor/dsp/cdsp/a/../../secret",
        "/dsp/cdsp/..",
        "/dsp/cdsp/../cdsp/x.so",
        "/dsp/cdsp/a\\..\\b",
        "/dsp/cdsp/C:",
        "/dsp/cdsp/x:stream",
        "/dsp/cdsp/name.",
        "/dsp/cdsp/.hidden",
        "/dsp/cdsp/COM1.so",
        "/dsp/cdsp/LPT9",
        "/dsp/cdsp/a b.so",
        "/dsp/cdsp/x*",
        "/..",
    };
    for (const char* p : badAccess) {
        CHECK(sb::Resolve(p, static_cast<uint32_t>(strlen(p)), t) == sb::kEACCES);
    }

    const char* notFound[] = {
        "/etc/passwd",
        "/vendor/etc/sensors/sns_reg_config",
        "/data/local/tmp/x.so",
        "relative.so",
        "",
    };
    for (const char* p : notFound) {
        CHECK(sb::Resolve(p, static_cast<uint32_t>(strlen(p)), t) == sb::kENOENT);
    }

    // AppsServer end-to-end: apps_remotectl opens apps_std (1) & apps_mem (2), fopen_with_env reads ELF, fwrite refused
    MemFileStore store;
    store.files["libcalc_skel.so"] = "ELF_CALC_SKEL_DATA";
    MockMemAllocator memAlloc;
    AppsMemServer memSrv;
    memSrv.Init(&memAlloc);
    AppsServer srv;
    srv.Init(&store, &memSrv, nullptr);

    auto openIface = [&](const char* name, uint32_t& outHandle, int32_t& outErr) -> int32_t {
        const uint32_t sizes[2] = {static_cast<uint32_t>(strlen(name) + 1), 32u};
        uint8_t out0[8] = {}, out1[32] = {};
        TunnelCall tc;
        tc.inCount = 2;
        tc.outCount = 2;
        tc.in[0] = {sizes, sizeof(sizes)};
        tc.in[1] = {name, sizes[0]};
        OutArg out[2] = {{out0, sizeof(out0)}, {out1, sizeof(out1)}};
        const int32_t rc = srv.Invoke(kIfRemotectl, Scalars(0, 2, 2), tc, out);
        memcpy(&outHandle, out0, 4);
        memcpy(&outErr, out0 + 4, 4);
        return rc;
    };

    uint32_t hStd = 0, hMem = 0, hBad = 0;
    int32_t eStd = -1, eMem = -1, eBad = 0;
    CHECK(openIface("apps_std", hStd, eStd) == 0 && hStd == kIfAppsStd && eStd == 0);
    CHECK(openIface("apps_mem", hMem, eMem) == 0 && hMem == kIfAppsMem && eMem == 0);
    CHECK(openIface("apps_evil", hBad, eBad) == 0 && hBad == 0 && eBad == -5);

    // fopen_with_env("ADSP_LIBRARY_PATH", ";", "libcalc_skel.so", "r") -> fread -> fclose
    {
        const char* var = "ADSP_LIBRARY_PATH";
        const char* delim = ";";
        const char* fname = "libcalc_skel.so";
        const char* mode = "r";
        const uint32_t lens[4] = {18u, 2u, 16u, 2u};
        uint32_t fd = 0;
        TunnelCall tc;
        tc.inCount = 5;
        tc.outCount = 1;
        tc.in[0] = {lens, sizeof(lens)};
        tc.in[1] = {var, 18u};
        tc.in[2] = {delim, 2u};
        tc.in[3] = {fname, 16u};
        tc.in[4] = {mode, 2u};
        OutArg out[1] = {{&fd, 4u}};
        CHECK(srv.Invoke(kIfAppsStd, Scalars(19, 5, 1), tc, out) == 0 && fd != 0);

        // Read back contents
        const uint32_t readIn[2] = {fd, 32u};
        uint32_t readHdr[2] = {};
        char buf[32] = {};
        TunnelCall rtc;
        rtc.inCount = 1;
        rtc.outCount = 2;
        rtc.in[0] = {readIn, sizeof(readIn)};
        OutArg rout[2] = {{readHdr, sizeof(readHdr)}, {buf, sizeof(buf)}};
        CHECK(srv.Invoke(kIfAppsStd, Scalars(4, 1, 2), rtc, rout) == 0);
        CHECK(readHdr[0] == 18u && readHdr[1] == 1u && !memcmp(buf, "ELF_CALC_SKEL_DATA", 18));

        // Write attempt must return EROFS
        const uint32_t writeIn[2] = {fd, 4u};
        uint32_t writeOut[2] = {};
        TunnelCall wtc;
        wtc.inCount = 2;
        wtc.outCount = 1;
        wtc.in[0] = {writeIn, sizeof(writeIn)};
        wtc.in[1] = {"abcd", 4u};
        OutArg wout[1] = {{writeOut, sizeof(writeOut)}};
        CHECK(srv.Invoke(kIfAppsStd, Scalars(5, 2, 1), wtc, wout) == sb::kEROFS);

        // Close
        TunnelCall ctc;
        ctc.inCount = 1;
        ctc.outCount = 0;
        ctc.in[0] = {&fd, 4u};
        CHECK(srv.Invoke(kIfAppsStd, Scalars(3, 1, 0), ctc, nullptr) == 0);
    }

    // apps_std getenv("ADSP_LIBRARY_PATH") returns "/vendor/dsp/cdsp;/dsp/cdsp"
    {
        const uint32_t in0[2] = {18u, 64u};
        uint32_t outLen = 0;
        char val[64] = {};
        TunnelCall tc;
        tc.inCount = 2;
        tc.outCount = 2;
        tc.in[0] = {in0, sizeof(in0)};
        tc.in[1] = {"ADSP_LIBRARY_PATH", 18u};
        OutArg out[2] = {{&outLen, 4u}, {val, sizeof(val)}};
        CHECK(srv.Invoke(kIfAppsStd, Scalars(16, 2, 2), tc, out) == 0);
        CHECK(!strcmp(val, "/vendor/dsp/cdsp;/dsp/cdsp"));
    }

    // Journal Line<N> formatter sanity
    epi::Line<64> line;
    line << "cb=" << "25" << " sid=";
    line.Hex(0x1181u) << " n=";
    line.Dec(13u);
    CHECK(!strcmp(line.Text(), "cb=25 sid=0x1181 n=13"));
}

// =================================================================================================================
// 6. EpiNpu MCDM JobTracker & command packet tests
// =================================================================================================================

void TestEpiNpuCore() {
    using namespace epi::npu;

    // Timeout clamping
    CHECK(ClampTimeoutMs(0u) == 250u);
    CHECK(ClampTimeoutMs(50u) == 50u);
    CHECK(ClampTimeoutMs(5000u) == kMaxJobTimeoutMs);

    // Command packet parsing
    EPINPU_CMD_PACKET pkt = {};
    pkt.Magic = EPINPU_CMD_MAGIC;
    pkt.Op = EPINPU_CMD_WAIT_TOKEN;
    pkt.JobToken = 0x123456789ABCDEF0ull;
    pkt.TimeoutMs = 9999u;
    JobDesc parsed = {};
    ParseCommandPacket(&pkt, sizeof(pkt), parsed);
    CHECK(parsed.op == EPINPU_CMD_WAIT_TOKEN && parsed.token == 0x123456789ABCDEF0ull && parsed.timeoutMs == kMaxJobTimeoutMs);

    // Bad magic ignored safely
    pkt.Magic = 0xDEADBEEFu;
    ParseCommandPacket(&pkt, sizeof(pkt), parsed);
    CHECK(parsed.op == EPINPU_CMD_NOP && parsed.token == 0ull);

    // Enqueue / Dequeue / Early completion token matching / Preemption
    JobTracker jt;
    jt.Reset();
    JobDesc j1 = {};
    j1.node = kNodeCompute;
    j1.fence = 10u;
    j1.op = EPINPU_CMD_WAIT_TOKEN;
    j1.token = 42ull;
    j1.timeoutMs = 200u;
    CHECK(jt.Enqueue(j1));
    CHECK(jt.PendingCount() == 1u);

    // Early signal before worker starts job 42
    CHECK(jt.SignalToken(42ull));
    JobDesc out = {};
    CHECK(jt.Dequeue(out) && out.fence == 10u && out.token == 42ull);
    CHECK(jt.BeginActiveToken(out.token));  // Must be immediately completed!
    jt.EndActiveToken();
    jt.SetLastDoneFence(kNodeCompute, 10u);
    CHECK(jt.LastDoneFence(kNodeCompute) == 10u);

    // Active signal while running
    CHECK(!jt.BeginActiveToken(99ull));
    CHECK(!jt.IsActiveCompleted());
    CHECK(jt.SignalToken(99ull));
    CHECK(jt.IsActiveCompleted());
    jt.EndActiveToken();

    // Node preemption drops queued unstarted jobs on node 0 while preserving node 1
    JobDesc n0 = {}, n1 = {};
    n0.node = kNodeCompute;
    n0.fence = 11u;
    n1.node = kNodeCopy;
    n1.fence = 21u;
    CHECK(jt.Enqueue(n0));
    CHECK(jt.Enqueue(n1));
    CHECK(jt.PreemptNode(kNodeCompute, 12u) == 1u);
    uint32_t pf = 0;
    CHECK(jt.TakePreempt(kNodeCompute, pf) && pf == 12u);
    CHECK(!jt.TakePreempt(kNodeCompute, pf));
    CHECK(jt.Dequeue(out) && out.node == kNodeCopy && out.fence == 21u);
    CHECK(!jt.Dequeue(out));

    // CancelCommand: wakes active wait on matching node/token, converts queued waits to NOP without dropping fences
    JobDesc c1 = {}, c2 = {}, c3 = {};
    c1.node = kNodeCompute; c1.fence = 30u; c1.op = EPINPU_CMD_WAIT_TOKEN; c1.token = 701ull;
    c2.node = kNodeCompute; c2.fence = 31u; c2.op = EPINPU_CMD_WAIT_TOKEN; c2.token = 702ull;
    c3.node = kNodeCopy;    c3.fence = 40u; c3.op = EPINPU_CMD_WAIT_TOKEN; c3.token = 702ull;
    CHECK(jt.Enqueue(c1));
    CHECK(jt.Enqueue(c2));
    CHECK(jt.Enqueue(c3));
    CHECK(jt.Dequeue(out) && out.fence == 30u);
    CHECK(!jt.BeginActiveToken(out.token, out.node));
    // Cancel on wrong node must not affect compute active job
    CHECK(jt.CancelCommand(kNodeCopy, 701ull) == 0u);
    CHECK(!jt.IsActiveCompleted());
    // Cancel active compute token 701
    CHECK(jt.CancelCommand(kNodeCompute, 701ull) == 1u);
    CHECK(jt.IsActiveCompleted());
    jt.EndActiveToken();
    // Cancel queued compute token 702 -> converted to NOP, fence preserved; copy node 702 untouched
    CHECK(jt.CancelCommand(kNodeCompute, 702ull) == 1u);
    CHECK(jt.Dequeue(out) && out.node == kNodeCompute && out.fence == 31u && out.op == EPINPU_CMD_NOP && out.token == 0ull);
    CHECK(jt.Dequeue(out) && out.node == kNodeCopy && out.fence == 40u && out.op == EPINPU_CMD_WAIT_TOKEN && out.token == 702ull);
    // Generic cancel (token == 0) on node wakes active job on that node
    CHECK(!jt.BeginActiveToken(888ull, kNodeCompute));
    CHECK(jt.CancelCommand(kNodeCompute, 0ull) == 1u);
    CHECK(jt.IsActiveCompleted());
    jt.EndActiveToken();
}

// =================================================================================================================
// 6b. EpiNpu TSENS v2.6 pure-integer thermal reader tests
// =================================================================================================================

class FakeTsensIo {
public:
    uint32_t srotCtrl = 0x1u | (0xFFFu << 3);  // enabled + all 12 channels enabled
    uint32_t tmTrdy = epi::npu::kTsensTrdyReadyBit;
    std::map<uint32_t, std::vector<uint32_t>> statusSeq;
    std::map<uint32_t, size_t> statusReads;
    uint32_t srotReads = 0;
    uint32_t trdyReads = 0;

    static uint32_t EncodeRaw(int32_t deciC, bool valid = true) {
        return (static_cast<uint32_t>(deciC) & 0xFFFu) | (valid ? epi::npu::kTsensStatusValidBit : 0u);
    }

    void SetChannel(uint32_t ch, std::initializer_list<uint32_t> vals) {
        statusSeq[ch] = vals;
        statusReads[ch] = 0u;
    }

    uint32_t ReadSrot(uint32_t offset) {
        ++srotReads;
        CHECK(offset == epi::npu::kTsensSrotCtrlOffset);
        return srotCtrl;
    }

    uint32_t ReadTm(uint32_t offset) {
        if (offset == epi::npu::kTsensTmTrdyOffset) {
            ++trdyReads;
            return tmTrdy;
        }
        CHECK(offset >= epi::npu::kTsensTmStatusOffset);
        CHECK(((offset - epi::npu::kTsensTmStatusOffset) % 4u) == 0u);
        const uint32_t ch = (offset - epi::npu::kTsensTmStatusOffset) / 4u;
        const size_t idx = statusReads[ch]++;
        auto it = statusSeq.find(ch);
        if (it == statusSeq.end() || it->second.empty()) return 0u;
        return it->second[idx < it->second.size() ? idx : (it->second.size() - 1u)];
    }
};

void TestEpiNpuTsens() {
    using namespace epi::npu;
    const auto& prof = epi::cdsp::kActiveNpuSocProfile;

    // SignExtend12 edge values
    CHECK(SignExtend12(0x000u) == 0);
    CHECK(SignExtend12(0x190u) == 400);
    CHECK(SignExtend12(0x514u) == 1300);
    CHECK(SignExtend12(0x7FFu) == 2047);
    CHECK(SignExtend12(0x800u) == -2048);
    CHECK(SignExtend12(0xFFFu) == -1);
    CHECK(SignExtend12(0xE70u) == -400);  // -400 == -0x190 -> 0x1000 - 0x190 = 0xE70

    // 1. Dual-channel max: ch3=412 (41.2 C), ch4=438 (43.8 C) -> 438; unmasked channels untouched
    {
        FakeTsensIo io;
        io.SetChannel(0u, {FakeTsensIo::EncodeRaw(900)});
        io.SetChannel(3u, {FakeTsensIo::EncodeRaw(412)});
        io.SetChannel(4u, {FakeTsensIo::EncodeRaw(438)});
        io.SetChannel(5u, {FakeTsensIo::EncodeRaw(950)});
        CHECK(ReadTsensMaxDeciC(io, prof.tsensSensorCount, prof.tsensSensorMask, prof.tsensMinDeciC, prof.tsensMaxDeciC) == 438u);
        CHECK(io.statusReads[0u] == 0u && io.statusReads[5u] == 0u);
        CHECK(io.statusReads[3u] == 1u && io.statusReads[4u] == 1u);
    }

    // Reverse dual-channel max: ch3=515, ch4=490 -> 515
    {
        FakeTsensIo io;
        io.SetChannel(3u, {FakeTsensIo::EncodeRaw(515)});
        io.SetChannel(4u, {FakeTsensIo::EncodeRaw(490)});
        CHECK(ReadTsensMaxDeciC(io, prof.tsensSensorCount, prof.tsensSensorMask, prof.tsensMinDeciC, prof.tsensMaxDeciC) == 515u);
    }

    // 2. Single valid channel: ch3 disabled in SROT_CTRL, ch4 valid -> 385
    {
        FakeTsensIo io;
        io.srotCtrl = 0x1u | (1u << (3u + 4u));
        io.SetChannel(3u, {FakeTsensIo::EncodeRaw(600)});
        io.SetChannel(4u, {FakeTsensIo::EncodeRaw(385)});
        CHECK(ReadTsensMaxDeciC(io, prof.tsensSensorCount, prof.tsensSensorMask, prof.tsensMinDeciC, prof.tsensMaxDeciC) == 385u);
        CHECK(io.statusReads[3u] == 0u && io.statusReads[4u] == 1u);
    }

    // Single valid channel: ch3 returns bus-fault 0xFFFFFFFF, ch4 valid -> 372
    {
        FakeTsensIo io;
        io.SetChannel(3u, {0xFFFFFFFFu});
        io.SetChannel(4u, {FakeTsensIo::EncodeRaw(372)});
        CHECK(ReadTsensMaxDeciC(io, prof.tsensSensorCount, prof.tsensSensorMask, prof.tsensMinDeciC, prof.tsensMaxDeciC) == 372u);
    }

    // 3. Retry until bit 21 valid: 2 invalid reads then valid on 3rd try succeeds; never valid after 3 tries skipped
    {
        FakeTsensIo io;
        io.SetChannel(3u, {FakeTsensIo::EncodeRaw(400, false), FakeTsensIo::EncodeRaw(400, false), FakeTsensIo::EncodeRaw(444, true)});
        io.SetChannel(4u, {FakeTsensIo::EncodeRaw(999, false), FakeTsensIo::EncodeRaw(999, false), FakeTsensIo::EncodeRaw(999, false)});
        CHECK(ReadTsensMaxDeciC(io, prof.tsensSensorCount, prof.tsensSensorMask, prof.tsensMinDeciC, prof.tsensMaxDeciC) == 444u);
        CHECK(io.statusReads[3u] == 3u && io.statusReads[4u] == 3u);
    }

    // 4. Disabled ctrl (bit 0 = 0) and all-ones ctrl (0xFFFFFFFF) -> 0 without reading status
    {
        FakeTsensIo io;
        io.srotCtrl = (0xFFFu << 3);  // bit 0 = 0
        io.SetChannel(3u, {FakeTsensIo::EncodeRaw(420)});
        CHECK(ReadTsensMaxDeciC(io, prof.tsensSensorCount, prof.tsensSensorMask, prof.tsensMinDeciC, prof.tsensMaxDeciC) == 0u);
        CHECK(io.statusReads[3u] == 0u);

        io.srotCtrl = 0xFFFFFFFFu;
        CHECK(ReadTsensMaxDeciC(io, prof.tsensSensorCount, prof.tsensSensorMask, prof.tsensMinDeciC, prof.tsensMaxDeciC) == 0u);
        CHECK(io.statusReads[3u] == 0u);
    }

    // 5. TRDY not ready (bit 3 = 0) or all-ones -> 0 without reading status
    {
        FakeTsensIo io;
        io.tmTrdy = 0x7u;
        io.SetChannel(3u, {FakeTsensIo::EncodeRaw(420)});
        CHECK(ReadTsensMaxDeciC(io, prof.tsensSensorCount, prof.tsensSensorMask, prof.tsensMinDeciC, prof.tsensMaxDeciC) == 0u);
        CHECK(io.statusReads[3u] == 0u);

        io.tmTrdy = 0xFFFFFFFFu;
        CHECK(ReadTsensMaxDeciC(io, prof.tsensSensorCount, prof.tsensSensorMask, prof.tsensMinDeciC, prof.tsensMaxDeciC) == 0u);
        CHECK(io.statusReads[3u] == 0u);
    }

    // 6. Negative & zero temperatures clamped to 0; mixed negative + positive returns positive
    {
        FakeTsensIo io;
        io.SetChannel(3u, {FakeTsensIo::EncodeRaw(-50)});
        io.SetChannel(4u, {FakeTsensIo::EncodeRaw(-120)});
        CHECK(ReadTsensMaxDeciC(io, prof.tsensSensorCount, prof.tsensSensorMask, prof.tsensMinDeciC, prof.tsensMaxDeciC) == 0u);

        io.SetChannel(3u, {FakeTsensIo::EncodeRaw(0)});
        io.SetChannel(4u, {FakeTsensIo::EncodeRaw(-10)});
        CHECK(ReadTsensMaxDeciC(io, prof.tsensSensorCount, prof.tsensSensorMask, prof.tsensMinDeciC, prof.tsensMaxDeciC) == 0u);

        io.SetChannel(3u, {FakeTsensIo::EncodeRaw(-50)});
        io.SetChannel(4u, {FakeTsensIo::EncodeRaw(25)});
        CHECK(ReadTsensMaxDeciC(io, prof.tsensSensorCount, prof.tsensSensorMask, prof.tsensMinDeciC, prof.tsensMaxDeciC) == 25u);
    }

    // 7. Out-of-range rejection (< minDeciC or > maxDeciC)
    {
        FakeTsensIo io;
        io.SetChannel(3u, {FakeTsensIo::EncodeRaw(1301)});
        io.SetChannel(4u, {FakeTsensIo::EncodeRaw(-401)});
        CHECK(ReadTsensMaxDeciC(io, prof.tsensSensorCount, prof.tsensSensorMask, prof.tsensMinDeciC, prof.tsensMaxDeciC) == 0u);

        // One out-of-range + one at exact upper bound (1300) -> 1300
        io.SetChannel(3u, {FakeTsensIo::EncodeRaw(1301)});
        io.SetChannel(4u, {FakeTsensIo::EncodeRaw(1300)});
        CHECK(ReadTsensMaxDeciC(io, prof.tsensSensorCount, prof.tsensSensorMask, prof.tsensMinDeciC, prof.tsensMaxDeciC) == 1300u);
    }

    // 8. Empty mask or zero sensorCount returns 0 immediately without touching MMIO
    {
        FakeTsensIo io;
        CHECK(ReadTsensMaxDeciC(io, prof.tsensSensorCount, 0u, prof.tsensMinDeciC, prof.tsensMaxDeciC) == 0u);
        CHECK(ReadTsensMaxDeciC(io, 0u, prof.tsensSensorMask, prof.tsensMinDeciC, prof.tsensMaxDeciC) == 0u);
        CHECK(io.srotReads == 0u && io.trdyReads == 0u);
    }
}

// =================================================================================================================
// 7. AutoGuard opt-in policy tests (default OFF, opt-in ON for new-SoC bring-up)
// =================================================================================================================

void TestAutoGuard() {
    using namespace epi::cdsp;

    uint32_t readCalls = 0u;
    uint32_t guardRegVal = 1u;
    auto readGuard = [&]() -> uint32_t {
        ++readCalls;
        return guardRegVal;
    };

    // AutoConnect = 0: always Skip, never reads AutoGuard regardless of EnableAutoGuard.
    CHECK(DecideAutoStart(false, false, readGuard) == AutoStartAction::Skip);
    CHECK(DecideAutoStart(false, true, readGuard) == AutoStartAction::Skip);
    CHECK(readCalls == 0u);

    // Default OFF (AutoConnect = 1, EnableAutoGuard = 0): ignores stale AutoGuard = 1, never reads or arms.
    guardRegVal = 1u;
    CHECK(DecideAutoStart(true, false, readGuard) == AutoStartAction::StartUnguarded);
    CHECK(readCalls == 0u);
    CHECK(!ShouldWriteAutoGuard(true, false));
    CHECK(!ShouldWriteAutoGuard(false, false));

    // Opt-in ON (AutoConnect = 1, EnableAutoGuard = 1): preserves exact existing AutoGuard behavior.
    guardRegVal = 0u;
    CHECK(DecideAutoStart(true, true, readGuard) == AutoStartAction::StartGuarded);
    CHECK(readCalls == 1u);
    CHECK(ShouldWriteAutoGuard(true, true));
    CHECK(!ShouldWriteAutoGuard(false, true));

    guardRegVal = 1u;
    CHECK(DecideAutoStart(true, true, readGuard) == AutoStartAction::BlockedByGuard);
    CHECK(readCalls == 2u);
}

}  // namespace

int main() {
    TestSmmuGuard();
    TestFrpcWire();
    TestFrpcMux();
    TestAppsMem();
    TestSandboxAndAppsServer();
    TestEpiNpuCore();
    TestEpiNpuTsens();
    TestAutoGuard();
    std::printf("cdsp_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
