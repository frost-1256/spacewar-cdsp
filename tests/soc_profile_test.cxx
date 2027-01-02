// SPDX-License-Identifier: MIT
// Host x64 ASan unit tests for spacewar-cdsp declarative SoC profiles
// (src/common/cdsp_soc_profile.hxx).

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>

#include "../src/common/cdsp_soc_profile.hxx"
#include "../src/npu/epinpu_core.hxx"
#include "../src/rpc/cdsp_smmu_guard.hxx"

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

void TestCdspSocProfile() {
    using namespace epi::cdsp;

    CHECK(kCdspSocProfileCount == 1u);
    CHECK(&kActiveCdspSocProfile == &kCdspSocProfileSm7325);
    CHECK(kCdspSocProfiles[0] == &kCdspSocProfileSm7325);
    CHECK(FindCdspSocProfile(kSocIdSm7325) == &kCdspSocProfileSm7325);
    CHECK(FindCdspSocProfile(0u) == nullptr);
    CHECK(FindCdspSocProfile(9999u) == nullptr);

    const CdspSocProfile& p = kActiveCdspSocProfile;
    CHECK(p.socId == 475u);
    CHECK(std::strcmp(p.socName, "SM7325") == 0);
    CHECK(std::strcmp(p.hexagonArch, "v68") == 0);
    CHECK(p.hvxUnitCount == 4u);
    CHECK(p.hvxVectorBytes == 128u);
    CHECK(p.hvxExpectedUnitsResult == 512u);

    CHECK(p.smmuBase == 0x15000000u);
    CHECK(p.smmuSmrs == 75u);
    CHECK(p.smmuBanks == 61u);
    CHECK(p.smmuSmrMask == 0x0420u);
    CHECK(p.smmuSidPos == 32u);
    CHECK(p.smmuCbStart == 25u);
    CHECK(p.smmuCbCount == 13u);
    CHECK(p.smmuClientFastrpc == 0x17u);
    CHECK(p.vcmPoolStart == 0x80000000ull);
    CHECK(p.vcmPoolSize == 0x78000000ull);

    for (uint32_t i = 0; i < p.smmuCbCount; ++i) {
        CHECK(p.smmuStreams[i].bank == 25u + i);
        const uint32_t expectedSid = (i < 8u) ? (0x1181u + i) : (0x118Bu + (i - 8u));
        CHECK(p.smmuStreams[i].sid == expectedSid);
        CHECK(smmu::kExpected[i].sid == p.smmuStreams[i].sid);
        CHECK(smmu::kExpected[i].bank == p.smmuStreams[i].bank);
    }

    CHECK(std::strcmp(p.glinkTransport, "SMEM") == 0);
    CHECK(std::strcmp(p.glinkEdge, "cdsp") == 0);
    CHECK(std::strcmp(p.glinkChannel, "fastrpcglink-apps-dsp") == 0);
    CHECK(std::strcmp(p.defaultListenerName, "adsp_default_listener") == 0);

    CHECK(std::wcscmp(p.primaryFwFolder, L"\\SystemRoot\\System32\\drivers\\Firmware\\EpiCdsp") == 0);
    CHECK(std::wcscmp(p.legacyFwFolder, L"\\??\\C:\\ProgramData\\spacewar-cdsp") == 0);
    CHECK(std::strcmp(p.defaultSignedShell, "fastrpc_shell_3") == 0);
    CHECK(std::strcmp(p.defaultUnsignedShell, "fastrpc_shell_unsigned_3") == 0);

    // Confirm cdsp_smmu_guard.hxx re-exports active profile constants
    CHECK(smmu::kBase == p.smmuBase);
    CHECK(smmu::kSmrs == p.smmuSmrs);
    CHECK(smmu::kBanks == p.smmuBanks);
    CHECK(smmu::kStreams == p.smmuCbCount);
    CHECK(smmu::kSmrMask == p.smmuSmrMask);
    CHECK(smmu::kSidPos == p.smmuSidPos);
}

void TestNpuSocProfile() {
    using namespace epi::cdsp;

    CHECK(kNpuSocProfileCount == 1u);
    CHECK(&kActiveNpuSocProfile == &kNpuSocProfileSm7325);
    CHECK(kNpuSocProfiles[0] == &kNpuSocProfileSm7325);
    CHECK(FindNpuSocProfile(kSocIdSm7325) == &kNpuSocProfileSm7325);
    CHECK(FindNpuSocProfile(0u) == nullptr);
    CHECK(FindNpuSocProfile(1234u) == nullptr);

    const NpuSocProfile& n = kActiveNpuSocProfile;
    CHECK(n.socId == 475u);
    CHECK(std::strcmp(n.socName, "SM7325") == 0);
    CHECK(std::strcmp(n.vendorName, "Qualcomm") == 0);
    CHECK(std::strcmp(n.deviceName, "Hexagon 770 NPU") == 0);
    CHECK(std::wcscmp(n.adapterDesc, L"Hexagon 770 (SM7325)") == 0);
    CHECK(std::wcscmp(n.biosVersion, L"CDSP.HT.2.5") == 0);
    CHECK(n.nodeCount == 2u);
    CHECK(std::wcscmp(n.computeNodeName, L"Compute") == 0);
    CHECK(std::wcscmp(n.copyNodeName, L"Copy") == 0);

    CHECK(n.apertureBase == 0x10000000ull);
    CHECK(n.apertureSize == (512ull << 20));
    CHECK(n.ptLevels == 2u);
    CHECK(n.ptIndexBits == 10u);
    CHECK(n.ptEntries == 1024u);
    CHECK(n.ptBytes == 4096u);

    CHECK(n.maxMemoryBandwidth == 51200000000ull);
    CHECK(n.busyMemoryBandwidth == 12000000000ull);
    CHECK(n.memoryFrequency == 3200000000ull);
    CHECK(n.temperatureMax == 1050);
    CHECK(n.temperatureWarning == 950);

    CHECK(n.tsensSrotBase == 0x0C223000ull);
    CHECK(n.tsensTmBase == 0x0C265000ull);
    CHECK(n.tsensSensorMask == 0x18u);
    CHECK(n.tsensSensorCount == 12u);
    CHECK(n.tsensMinDeciC == -400);
    CHECK(n.tsensMaxDeciC == 1300);

    // Confirm epinpu_core.hxx re-exports active profile nodeCount
    CHECK(epi::npu::kNodes == n.nodeCount);
}

}  // namespace

int main() {
    TestCdspSocProfile();
    TestNpuSocProfile();
    std::printf("soc_profile_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
