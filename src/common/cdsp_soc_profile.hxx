// SPDX-License-Identifier: MIT
// Declarative SoC hardware profile tables for spacewar-cdsp (EpiCdsp + EpiNpu).
// Pure C++17 header: zero WDK/Win32/STL heap dependencies, zero floating-point, host-test-safe.
//
// SM7325 (Kodiak / Nothing Phone (1) "spacewar" / Hexagon 770) values match live-verified
// hardware constants in:
//   - src/rpc/cdsp_smmu_guard.hxx (APPS SMMU 0x15000000, CB25..CB37, SMR MASK=0x0420, sid_pos=32)
//   - src/driver/cdsp_smmu_vcm.hxx (qcsmmu7325 client 0x17, IOVA pool 0x80000000..0xF8000000)
//   - src/glink/epi_glink.hxx ("SMEM", "cdsp", "fastrpcglink-apps-dsp")
//   - src/driver/driver.cxx (firmware folders, default signed/unsigned shells)
//   - src/npu/epinpu.cxx & src/npu/epinpu_core.hxx (MCDM ComputeOnly adapter metadata, 2 nodes)
//
// Adding a new CDSP/NPU SoC requires only a new profile record and table entry without changing
// FastRPC framing, multiplexer state, or the IOCTL/Escape ABI contract.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace epi::cdsp {

// Qualcomm socinfo ID for SM7325 (Kodiak / Snapdragon 778G+; matches sandbox.hxx /sys/devices/soc0/soc_id).
inline constexpr uint32_t kSocIdSm7325 = 475U;

// ============================================================================
// 1. CDSP FastRPC SoC Profile
// ============================================================================
inline constexpr uint32_t kCdspMaxSmmuStreams = 16U;

struct CdspSmmuStream {
    uint32_t sid;
    uint32_t bank;
};

struct CdspSocProfile {
    // Identity & Hexagon DSP architecture
    uint32_t       socId;
    const char*    socName;
    const char*    hexagonArch;            // e.g. "v68" (Hexagon 770 on SM7325)
    uint32_t       hvxUnitCount;           // Number of HVX vector units (4 on SM7325)
    uint32_t       hvxVectorBytes;         // Bytes per HVX vector unit (128)
    uint32_t       hvxExpectedUnitsResult; // benchmark_get_hvx_units expected return (4 * 128 = 512)

    // APPS SMMU-500 geometry & CDSP FastRPC context banks (CB25..CB37 on SM7325)
    uint32_t       smmuBase;
    uint32_t       smmuSmrs;
    uint32_t       smmuBanks;
    uint32_t       smmuSmrMask;
    uint32_t       smmuSidPos;
    uint32_t       smmuCbStart;
    uint32_t       smmuCbCount;
    uint32_t       smmuClientFastrpc;
    uint64_t       vcmPoolStart;
    uint64_t       vcmPoolSize;
    CdspSmmuStream smmuStreams[kCdspMaxSmmuStreams];

    // GLINK transport & FastRPC channel/listener names
    const char*    glinkTransport;
    const char*    glinkEdge;
    const char*    glinkChannel;
    const char*    defaultListenerName;

    // Runtime firmware / shell provisioning paths & default filenames
    const wchar_t* primaryFwFolder;
    const wchar_t* legacyFwFolder;
    const char*    defaultSignedShell;
    const char*    defaultUnsignedShell;
};

inline constexpr CdspSocProfile kCdspSocProfileSm7325 = {
    kSocIdSm7325,
    "SM7325",
    "v68",           // Hexagon 770 ISA
    4U,              // 4 x 128-byte HVX units (live-verified benchmark_get_hvx_units == 512)
    128U,
    512U,

    0x15000000U,     // APPS SMMU-500 GR0 base
    75U,             // IDR0 NUMSMRG
    61U,             // IDR1 NUMCB
    0x0420U,         // SMR MASK (compute_dsp_0/1_tbu + bit 5)
    32U,             // sid_pos = 32
    25U,             // CB25..CB37
    13U,
    0x17U,           // qcsmmu7325 FASTRPC client ID
    0x80000000ULL,   // qcom,iommu-dma-addr-pool start
    0x78000000ULL,   // qcom,iommu-dma-addr-pool size
    {
        {0x1181U, 25U}, {0x1182U, 26U}, {0x1183U, 27U}, {0x1184U, 28U},
        {0x1185U, 29U}, {0x1186U, 30U}, {0x1187U, 31U}, {0x1188U, 32U},
        {0x118BU, 33U}, {0x118CU, 34U}, {0x118DU, 35U}, {0x118EU, 36U},
        {0x118FU, 37U},
    },

    "SMEM",
    "cdsp",
    "fastrpcglink-apps-dsp",
    "adsp_default_listener",

    L"\\SystemRoot\\System32\\drivers\\Firmware\\EpiCdsp",
    L"\\??\\C:\\ProgramData\\spacewar-cdsp",
    "fastrpc_shell_3",
    "fastrpc_shell_unsigned_3",
};

inline constexpr const CdspSocProfile* kCdspSocProfiles[] = {
    &kCdspSocProfileSm7325,
};
inline constexpr size_t kCdspSocProfileCount = sizeof(kCdspSocProfiles) / sizeof(kCdspSocProfiles[0]);

constexpr const CdspSocProfile* FindCdspSocProfile(uint32_t socId) noexcept {
    for (size_t i = 0; i < kCdspSocProfileCount; ++i) {
        if (kCdspSocProfiles[i]->socId == socId) {
            return kCdspSocProfiles[i];
        }
    }
    return nullptr;
}

inline constexpr const CdspSocProfile& kActiveCdspSocProfile = kCdspSocProfileSm7325;

// ============================================================================
// 2. MCDM NPU SoC Profile (EpiNpu.sys)
// ============================================================================
struct NpuSocProfile {
    uint32_t       socId;
    const char*    socName;
    const char*    vendorName;
    const char*    deviceName;
    const wchar_t* adapterDesc;            // DXGK_GPUVERSION.GpuArchitecture
    const wchar_t* biosVersion;            // DXGK_GPUVERSION.BiosVersion
    uint32_t       nodeCount;              // 0 = Compute (HVX/HMX), 1 = Copy/Paging
    const wchar_t* computeNodeName;
    const wchar_t* copyNodeName;

    // Shared Aperture & GpuMmu 2-level page table geometry
    uint64_t       apertureBase;
    uint64_t       apertureSize;
    uint32_t       ptLevels;
    uint32_t       ptIndexBits;
    uint32_t       ptEntries;
    uint32_t       ptBytes;

    // Telemetry / perf data caps
    uint64_t       maxMemoryBandwidth;
    uint64_t       busyMemoryBandwidth;
    uint64_t       memoryFrequency;
    int32_t        temperatureMax;
    int32_t        temperatureWarning;

    // On-die TSENS v2.6 thermal sensor bank (strictly read-only MMIO)
    uint64_t       tsensSrotBase;
    uint64_t       tsensTmBase;
    uint32_t       tsensSensorMask;
    uint32_t       tsensSensorCount;
    int32_t        tsensMinDeciC;
    int32_t        tsensMaxDeciC;
};

inline constexpr NpuSocProfile kNpuSocProfileSm7325 = {
    kSocIdSm7325,
    "SM7325",
    "Qualcomm",
    "Hexagon 770 NPU",
    L"Hexagon 770 (SM7325)",
    L"CDSP.HT.2.5",
    2U,
    L"Compute",
    L"Copy",

    0x10000000ULL,     // kApertureBase
    512ULL << 20,      // kApertureSize (512 MiB shared NPU memory)
    2U,                // kPtLevels (10 + 10 + 12 = 32-bit VA)
    10U,               // kPtIndexBits
    1024U,             // kPtEntries
    4096U,             // kPtBytes

    51200000000ULL,    // maxMemoryBandwidth
    12000000000ULL,    // busyMemoryBandwidth
    3200000000ULL,     // memoryFrequency
    1050,              // temperatureMax
    950,               // temperatureWarning

    0x0C223000ULL,     // tsensSrotBase (SM7325 TSENS Bank 1 SROT, AOSS always-on)
    0x0C265000ULL,     // tsensTmBase   (SM7325 TSENS Bank 1 TM, AOSS always-on)
    0x18U,             // tsensSensorMask (channels 3 & 4 = Hexagon NPU/CDSP die sensors)
    12U,               // tsensSensorCount (Bank 1 channels 0..11)
    -400,              // tsensMinDeciC (-40.0 C)
    1300,              // tsensMaxDeciC (130.0 C)
};

inline constexpr const NpuSocProfile* kNpuSocProfiles[] = {
    &kNpuSocProfileSm7325,
};
inline constexpr size_t kNpuSocProfileCount = sizeof(kNpuSocProfiles) / sizeof(kNpuSocProfiles[0]);

constexpr const NpuSocProfile* FindNpuSocProfile(uint32_t socId) noexcept {
    for (size_t i = 0; i < kNpuSocProfileCount; ++i) {
        if (kNpuSocProfiles[i]->socId == socId) {
            return kNpuSocProfiles[i];
        }
    }
    return nullptr;
}

inline constexpr const NpuSocProfile& kActiveNpuSocProfile = kNpuSocProfileSm7325;

// Compile-time sanity checks on the active SM7325 profiles.
static_assert(kCdspSocProfileSm7325.smmuCbCount == 13U &&
                  kCdspSocProfileSm7325.smmuCbCount <= kCdspMaxSmmuStreams,
              "SM7325 CDSP context bank count must be 13 (CB25..CB37)");
static_assert(kCdspSocProfileSm7325.smmuStreams[0].bank == kCdspSocProfileSm7325.smmuCbStart &&
                  kCdspSocProfileSm7325.smmuStreams[kCdspSocProfileSm7325.smmuCbCount - 1U].bank ==
                      kCdspSocProfileSm7325.smmuCbStart + kCdspSocProfileSm7325.smmuCbCount - 1U,
              "CDSP SMMU context banks must span smmuCbStart..smmuCbStart+smmuCbCount-1");
static_assert(kCdspSocProfileSm7325.hvxUnitCount * kCdspSocProfileSm7325.hvxVectorBytes ==
                  kCdspSocProfileSm7325.hvxExpectedUnitsResult,
              "SM7325 HVX expectation mismatch");
static_assert(kNpuSocProfileSm7325.nodeCount == 2U, "MCDM ComputeOnly NPU expects 2 nodes");
static_assert((kNpuSocProfileSm7325.tsensSrotBase & 0xFFFULL) == 0ULL &&
                  (kNpuSocProfileSm7325.tsensTmBase & 0xFFFULL) == 0ULL,
              "TSENS SROT/TM physical bases must be 4 KiB page-aligned");
static_assert(kNpuSocProfileSm7325.tsensSensorCount == 12U &&
                  kNpuSocProfileSm7325.tsensSensorCount <= 16U,
              "SM7325 TSENS Bank 1 must have 12 channels (<= 16 SROT_CTRL bits)");
static_assert(kNpuSocProfileSm7325.tsensSensorMask != 0U &&
                  (kNpuSocProfileSm7325.tsensSensorMask &
                   ~((1U << kNpuSocProfileSm7325.tsensSensorCount) - 1U)) == 0U,
              "TSENS sensor mask must only reference channels within tsensSensorCount");
static_assert(kNpuSocProfileSm7325.tsensMinDeciC < kNpuSocProfileSm7325.tsensMaxDeciC,
              "TSENS valid temperature range must be non-empty");

}  // namespace epi::cdsp
