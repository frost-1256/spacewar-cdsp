// SPDX-License-Identifier: MIT
// Shared KMD <-> user-mode Escape & Node-0 job synchronization ABI for EpiNpu.sys (MCDM WDDM 2.6).
#pragma once
#include <stdint.h>

#define EPINPU_ESCAPE_MAGIC          0x504E5045u  // 'EPNP'
#define EPINPU_ABI_VERSION           1u

// Escape opcodes (passed in EPINPU_ESCAPE_HEADER.Op via D3DKMTEscape)
#define EPINPU_ESCAPE_QUERY_INFO     1u
#define EPINPU_ESCAPE_COMPLETE_JOB   2u

// Command buffer payload submitted to Node 0 ("Compute") via D3DKMTRender / D3DKMTSubmitCommand
#define EPINPU_CMD_MAGIC             0x434E5045u  // 'EPNC'
#define EPINPU_CMD_NOP               0u
#define EPINPU_CMD_WAIT_TOKEN        1u  // Holds Node 0 busy until EPINPU_ESCAPE_COMPLETE_JOB(Token) or TimeoutMs

#pragma pack(push, 1)

struct EPINPU_ESCAPE_HEADER {
    uint32_t Magic;    // EPINPU_ESCAPE_MAGIC
    uint32_t Op;       // EPINPU_ESCAPE_*
};

struct EPINPU_ESCAPE_INFO {
    uint32_t Magic;               // in/out: EPINPU_ESCAPE_MAGIC
    uint32_t Op;                  // in: EPINPU_ESCAPE_QUERY_INFO
    uint32_t Version;             // out: EPINPU_ABI_VERSION
    uint32_t WddmVersion;         // out: DXGKDDI_WDDMv2_6 (0x2600)
    uint32_t NodeCount;           // out: 2 (0=Compute, 1=Copy/Paging)
    uint32_t ActiveJobs;          // out: currently executing Node-0 compute jobs
    uint64_t TotalJobsCompleted;  // out: total completed compute DMA submissions
    uint64_t TotalBusyUs;         // out: cumulative Node-0 execution time (microseconds)
    uint64_t SharedMemBytes;      // out: aperture shared memory segment size
    uint32_t QaiMaskLow;          // out: bitmask of DXGKQAITYPE 0..31 queried by dxgkrnl
    uint32_t QaiMaskHigh;         // out: bitmask of DXGKQAITYPE 32..63 queried by dxgkrnl
    uint32_t LastNotifyStatus;    // out: last DxgkCbNotifyInterrupt / sync status
    uint32_t Reserved;
};

struct EPINPU_ESCAPE_COMPLETE {
    uint32_t Magic;     // in: EPINPU_ESCAPE_MAGIC
    uint32_t Op;        // in: EPINPU_ESCAPE_COMPLETE_JOB
    uint64_t JobToken;  // in: token matching EPINPU_CMD_PACKET.JobToken
    uint32_t DspUsec;   // in: optional DSP-reported microsecond duration (diagnostic)
    uint32_t Matched;   // out: 1 if an active or pending job token was matched
};

struct EPINPU_CMD_PACKET {
    uint32_t Magic;      // EPINPU_CMD_MAGIC
    uint32_t Op;         // EPINPU_CMD_NOP or EPINPU_CMD_WAIT_TOKEN
    uint64_t JobToken;   // unique non-zero caller token
    uint32_t TimeoutMs;  // safety cap (clamped to [1, 1000] ms in KMD to prevent TDR)
    uint32_t Reserved;
};

#pragma pack(pop)
