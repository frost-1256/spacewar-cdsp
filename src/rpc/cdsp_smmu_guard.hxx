// SPDX-License-Identifier: MIT
// Read-only APPS SMMU guard for all 13 SM7325 Hexagon CDSP FastRPC context banks (CB25..CB37).
//
// Live AppsSmmuGr0.bin, qcsmmu7325.inf (Client 0x17, S1_COMPUTE_0_1..13), and qcadsprpc7325.inf agree on:
//   SMR[26..38] -> S2CR[26..38] -> CB25..CB37
//   Base SIDs: 0x1181..0x1188, 0x118B..0x118F (cb9/0x1189 is TZ-managed secure CB and intentionally absent)
//   SMR MASK : 0x0420 (covers compute_dsp_1_tbu 0x1000..0x13FF and compute_dsp_0_tbu 0x1400..0x17FF + bit 5)
//   Expected SMR value: 0x84200000u | sid
//   Device address encoding (sid_pos = 32): (addr32 & 0xFFFFFFFFull) | ((uint64_t)(sid & 0xFu) << 32)
//
// Nothing in this header writes any hardware register. Pure integer C++17, zero WDK dependencies.
// Io supplies: bool Open(uint32_t physicalPage), uint32_t Read(uint32_t offset), void Close().
#pragma once
#include <stdint.h>

#include "../common/cdsp_soc_profile.hxx"

namespace epi::cdsp::smmu {

constexpr uint32_t kBase = kActiveCdspSocProfile.smmuBase;
constexpr uint32_t kSmrs = kActiveCdspSocProfile.smmuSmrs;
constexpr uint32_t kBanks = kActiveCdspSocProfile.smmuBanks;
constexpr uint32_t kFaultBits = 0x1FEu;
constexpr uint32_t kStreams = kActiveCdspSocProfile.smmuCbCount;
constexpr uint32_t kSmrValid = 0x80000000u;
constexpr uint32_t kSmrMask = kActiveCdspSocProfile.smmuSmrMask;
constexpr uint32_t kExpectedSmrPrefix = kSmrValid | (kSmrMask << 16);  // 0x84200000u
constexpr uint32_t kSidPos = kActiveCdspSocProfile.smmuSidPos;

using Expected = CdspSmmuStream;

static_assert(kStreams == 13u, "Report::streams ABI size matches SM7325 CB25..CB37");
constexpr Expected kExpected[kStreams] = {
    kActiveCdspSocProfile.smmuStreams[0],  kActiveCdspSocProfile.smmuStreams[1],
    kActiveCdspSocProfile.smmuStreams[2],  kActiveCdspSocProfile.smmuStreams[3],
    kActiveCdspSocProfile.smmuStreams[4],  kActiveCdspSocProfile.smmuStreams[5],
    kActiveCdspSocProfile.smmuStreams[6],  kActiveCdspSocProfile.smmuStreams[7],
    kActiveCdspSocProfile.smmuStreams[8],  kActiveCdspSocProfile.smmuStreams[9],
    kActiveCdspSocProfile.smmuStreams[10], kActiveCdspSocProfile.smmuStreams[11],
    kActiveCdspSocProfile.smmuStreams[12],
};

enum Blocker : uint32_t {
    kNotMapped = 1u << 0,    // MMIO page could not be mapped
    kSmmuOff = 1u << 1,      // sCR0.CLIENTPD is set
    kLayout = 1u << 2,       // IDR0/IDR1 geometry does not match SM7325 Apps SMMU
    kMatch = 1u << 3,        // not exactly one SMR matched this SID
    kEntry = 1u << 4,        // SMR does not equal (0x84200000u | sid)
    kType = 1u << 5,         // S2CR.TYPE != 0 (translation)
    kBank = 1u << 6,         // S2CR.CBNDX != expected CB25..CB37
    kStage1On = 1u << 7,     // SCTLR.M == 1 (bank actively translating; bypass DMA would fault)
    kBankFault = 1u << 8,    // CB FSR has fault bits set
    kGlobalFault = 1u << 9,  // sGFSR != 0
};

struct Stream {
    uint32_t sid;
    uint32_t blockers;  // 0: safe for Stage-1-off bypass DMA
    uint32_t matches;
    uint32_t index;
    uint32_t smr;
    uint32_t s2cr;
    uint32_t bank;
    uint32_t bankRead;
    uint32_t sctlr;
    uint32_t ttbr0Lo;
    uint32_t ttbr0Hi;
    uint32_t tcr;
    uint32_t fsr;
    uint32_t farLo;
    uint32_t farHi;
    uint32_t fsynr0;
};

struct Report {
    uint32_t ran;
    uint32_t blockers;  // global blockers (also OR'd into every stream)
    uint32_t scr0;
    uint32_t idr0;
    uint32_t idr1;
    uint32_t sgfsr;
    Stream streams[kStreams];
};

constexpr uint32_t ExpectedSmr(uint32_t sid) { return kExpectedSmrPrefix | (sid & 0x7FFFu); }

constexpr uint32_t SidNibble(uint32_t sid) { return sid & 0xFu; }

// Device address passed to Hexagon CDSP: low 32 bits are physical (< 4 GiB bypass) or 32-bit Vcm* IOVA,
// bits [35:32] carry the 4-bit stream low nibble (sid_pos = 32).
constexpr uint64_t DeviceAddress(uint64_t addr32, uint32_t sid) {
    return (addr32 & 0xFFFFFFFFull) | (static_cast<uint64_t>(sid & 0xFu) << kSidPos);
}

// Page aligned, non-empty, and entirely below 4 GiB (required for Stage-1-off bypass mode).
constexpr bool UsableMemory(uint64_t physical, uint64_t size) {
    return size != 0 && !((physical | size) & 0xFFFull) && physical < (1ull << 32) && size <= (1ull << 32) - physical;
}

template <class Io>
void Inspect(Io& io, Report& r) {
    r = Report{};
    r.ran = 1;
    for (uint32_t i = 0; i < kStreams; ++i) r.streams[i].sid = kExpected[i].sid;

    const auto blockAll = [&r](uint32_t why) {
        r.blockers |= why;
        for (Stream& s : r.streams) s.blockers |= why;
    };

    if (!io.Open(kBase)) {
        blockAll(kNotMapped);
        return;
    }

    r.scr0 = io.Read(0x000u);
    r.idr0 = io.Read(0x020u);
    r.idr1 = io.Read(0x024u);
    r.sgfsr = io.Read(0x048u);

    const uint32_t shift = (r.idr1 >> 31) ? 16u : 12u;
    const uint32_t firstBank = 1u << (((r.idr1 >> 28) & 7u) + 1u);
    const bool layout = (r.idr0 & 0xFFu) == kSmrs && (r.idr1 & 0xFFu) == kBanks && shift == 12u && firstBank == 128u;
    if (layout) {
        for (uint32_t i = 0; i < kSmrs; ++i) {
            const uint32_t smr = io.Read(0x800u + 4u * i);
            if (!(smr >> 31)) continue;
            const uint32_t mask = (smr >> 16) & 0x7FFFu;
            const uint32_t id = smr & 0x7FFFu;
            for (Stream& s : r.streams) {
                if (((s.sid ^ id) & ~mask) != 0) continue;
                if (!s.matches++) {
                    s.index = i;
                    s.smr = smr;
                }
            }
        }
        for (Stream& s : r.streams) {
            if (s.matches) s.s2cr = io.Read(0xC00u + 4u * s.index);
        }
    }
    io.Close();

    if (!layout) {
        blockAll(kLayout);
        return;
    }
    if (r.scr0 & 1u) blockAll(kSmmuOff);
    if (r.sgfsr) blockAll(kGlobalFault);

    for (uint32_t i = 0; i < kStreams; ++i) {
        Stream& s = r.streams[i];
        s.bank = s.s2cr & 0xFFu;
        if (s.matches != 1u) s.blockers |= kMatch;
        if (s.smr != ExpectedSmr(s.sid)) s.blockers |= kEntry;
        if ((s.s2cr >> 16) & 3u) s.blockers |= kType;
        if (s.bank != kExpected[i].bank) s.blockers |= kBank;
        if (s.blockers & (kMatch | kEntry | kType | kBank)) continue;  // never touch an unexpected bank

        if (!io.Open(kBase + ((firstBank + s.bank) << shift))) {
            s.blockers |= kNotMapped;
            continue;
        }
        s.sctlr = io.Read(0x000u);
        s.ttbr0Lo = io.Read(0x020u);
        s.ttbr0Hi = io.Read(0x024u);
        s.tcr = io.Read(0x030u);
        s.fsr = io.Read(0x058u);
        s.farLo = io.Read(0x060u);
        s.farHi = io.Read(0x064u);
        s.fsynr0 = io.Read(0x068u);
        s.bankRead = 1;
        io.Close();

        if (s.sctlr & 1u) s.blockers |= kStage1On;
        if (s.fsr & kFaultBits) s.blockers |= kBankFault;
    }
}

// Read-only check of a single already-validated bank (e.g. after VcmActivate to confirm SCTLR.M == 1 & FSR == 0).
template <class Io>
bool ReadBank(Io& io, uint32_t bank, Stream& out) {
    if (bank >= kBanks) return false;
    if (!io.Open(kBase + ((128u + bank) << 12))) return false;
    out.bank = bank;
    out.sctlr = io.Read(0x000u);
    out.ttbr0Lo = io.Read(0x020u);
    out.ttbr0Hi = io.Read(0x024u);
    out.tcr = io.Read(0x030u);
    out.fsr = io.Read(0x058u);
    out.farLo = io.Read(0x060u);
    out.farHi = io.Read(0x064u);
    out.fsynr0 = io.Read(0x068u);
    out.bankRead = 1;
    io.Close();
    return true;
}

// First safe CDSP stream whose bit is clear in `usedMask`, or nullptr if none is safe & free.
inline const Stream* ChooseStream(const Report& r, uint32_t usedMask = 0, uint32_t* outIndex = nullptr) {
    if (!r.ran) return nullptr;
    for (uint32_t i = 0; i < kStreams; ++i) {
        if ((usedMask & (1u << i)) != 0) continue;
        if (r.streams[i].blockers == 0) {
            if (outIndex) *outIndex = i;
            return &r.streams[i];
        }
    }
    return nullptr;
}

inline const Stream* FindStream(const Report& r, uint32_t sid) {
    if (!r.ran) return nullptr;
    for (const Stream& s : r.streams) {
        if (s.sid == sid) return &s;
    }
    return nullptr;
}

inline const Stream* FindByBank(const Report& r, uint32_t bank) {
    if (!r.ran) return nullptr;
    for (const Stream& s : r.streams) {
        if (s.bank == bank) return &s;
    }
    return nullptr;
}

inline uint32_t SafeCount(const Report& r) {
    if (!r.ran) return 0;
    uint32_t count = 0;
    for (const Stream& s : r.streams) {
        if (s.blockers == 0) ++count;
    }
    return count;
}

inline bool FaultChanged(const Stream& before, const Stream& after) {
    return (after.fsr & kFaultBits) != 0 || after.fsr != before.fsr || after.farLo != before.farLo || after.farHi != before.farHi ||
           after.fsynr0 != before.fsynr0;
}

}  // namespace epi::cdsp::smmu
