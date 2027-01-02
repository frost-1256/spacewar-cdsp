// SPDX-License-Identifier: MIT
// Pure integer C++17 core for EpiNpu.sys (MCDM WDDM 2.6 Hexagon 770 NPU miniport):
//   - Bounded Node-0/Node-1 submission queue
//   - Out-of-order early-completion token ring (handles EPINPU_ESCAPE_COMPLETE_JOB arriving
//     either before or while the Node-0 worker processes the matching DMA submission)
//   - Strict timeout clamping so a crashed user process can never trigger a WDDM TDR
//
// Zero WDK dependencies, zero allocation, zero floating point, 100% host-testable under ASan.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "../common/cdsp_soc_profile.hxx"
#include "epinpu_escape.h"

namespace epi::npu {

constexpr uint32_t kNodes = epi::cdsp::kActiveNpuSocProfile.nodeCount;  // 0 = Compute (Hexagon HVX/HMX), 1 = Copy/Paging
constexpr uint32_t kNodeCompute = 0u;
constexpr uint32_t kNodeCopy = 1u;
constexpr uint32_t kMaxQueueDepth = 64u;
constexpr uint32_t kCompletedRingSize = 64u;
constexpr uint32_t kMaxJobTimeoutMs = 1000u; // Hard cap well below Windows 2s TDR timeout

// Qualcomm TSENS v2.6 strictly read-only register offsets & masks
constexpr uint32_t kTsensSrotCtrlOffset = 0x04u;   // bit 0: enabled, bits 3..18: per-sensor enable mask
constexpr uint32_t kTsensTmStatusOffset = 0xA0u;   // + 4*i per sensor: bit 21 valid, bits 0..11 signed deci-C
constexpr uint32_t kTsensTmTrdyOffset = 0xE4u;     // bit 3: all sensors sampled at least once
constexpr uint32_t kTsensStatusValidBit = 1u << 21;
constexpr uint32_t kTsensTrdyReadyBit = 1u << 3;
constexpr uint32_t kTsensMaxStatusRetries = 3u;

inline constexpr int32_t SignExtend12(uint32_t raw) noexcept {
    return static_cast<int32_t>(raw & 0xFFFu) - ((raw & 0x800u) != 0u ? 0x1000 : 0);
}

// Pure-integer TSENS v2.6 reader (strictly read-only, zero floating-point).
// Io must provide:
//   uint32_t ReadSrot(uint32_t offset);
//   uint32_t ReadTm(uint32_t offset);
// Returns hottest valid positive temperature in deci-Celsius across masked sensors, or 0 if unavailable.
template <class Io>
inline uint32_t ReadTsensMaxDeciC(Io& io, uint32_t sensorCount, uint32_t sensorMask, int32_t minDeciC,
                                  int32_t maxDeciC) noexcept {
    if (sensorCount == 0u || sensorMask == 0u || minDeciC > maxDeciC) return 0u;
    if (sensorCount > 16u) sensorCount = 16u;

    const uint32_t ctrl = io.ReadSrot(kTsensSrotCtrlOffset);
    const uint32_t trdy = io.ReadTm(kTsensTmTrdyOffset);
    if (ctrl == 0xFFFFFFFFu || trdy == 0xFFFFFFFFu || (ctrl & 1u) == 0u || (trdy & kTsensTrdyReadyBit) == 0u) {
        return 0u;
    }

    bool haveValid = false;
    int32_t hottest = 0;
    for (uint32_t i = 0u; i < sensorCount; ++i) {
        if ((sensorMask & (1u << i)) == 0u) continue;
        if (((ctrl >> (3u + i)) & 1u) == 0u) continue;

        uint32_t raw = 0u;
        for (uint32_t tries = 0u; tries < kTsensMaxStatusRetries && (raw & kTsensStatusValidBit) == 0u; ++tries) {
            raw = io.ReadTm(kTsensTmStatusOffset + 4u * i);
        }
        if (raw == 0xFFFFFFFFu || (raw & kTsensStatusValidBit) == 0u) continue;

        const int32_t deciC = SignExtend12(raw);
        if (deciC < minDeciC || deciC > maxDeciC) continue;

        if (!haveValid || deciC > hottest) {
            hottest = deciC;
            haveValid = true;
        }
    }

    if (!haveValid || hottest <= 0) return 0u;
    return static_cast<uint32_t>(hottest);
}

struct JobDesc {
    bool valid = false;
    bool paging = false;
    uint32_t node = 0;
    uint32_t fence = 0;
    uint32_t op = EPINPU_CMD_NOP;
    uint64_t token = 0;
    uint32_t timeoutMs = 0;
};

inline uint32_t ClampTimeoutMs(uint32_t rawMs) {
    if (rawMs == 0u) return 250u;
    return rawMs > kMaxJobTimeoutMs ? kMaxJobTimeoutMs : rawMs;
}

inline void ParseCommandPacket(const void* data, uint32_t size, JobDesc& out) {
    out.op = EPINPU_CMD_NOP;
    out.token = 0;
    out.timeoutMs = 0;
    if (!data || size < sizeof(EPINPU_CMD_PACKET)) return;
    EPINPU_CMD_PACKET pkt = {};
    memcpy(&pkt, data, sizeof(pkt));
    if (pkt.Magic != EPINPU_CMD_MAGIC) return;
    if (pkt.Op == EPINPU_CMD_WAIT_TOKEN && pkt.JobToken != 0ull) {
        out.op = EPINPU_CMD_WAIT_TOKEN;
        out.token = pkt.JobToken;
        out.timeoutMs = ClampTimeoutMs(pkt.TimeoutMs);
    }
}

class JobTracker {
public:
    void Reset() {
        m_head = 0;
        m_tail = 0;
        m_count = 0;
        m_activeNode = 0;
        m_activeToken = 0;
        m_activeCompleted = false;
        m_earlyHead = 0;
        for (JobDesc& j : m_queue) j = JobDesc{};
        for (uint64_t& t : m_earlyTokens) t = 0;
        for (uint32_t i = 0; i < kNodes; ++i) {
            m_preemptPending[i] = false;
            m_preemptFence[i] = 0;
            m_lastDoneFence[i] = 0;
        }
    }

    bool Enqueue(const JobDesc& job) {
        if (job.node >= kNodes || m_count >= kMaxQueueDepth) return false;
        m_queue[m_tail] = job;
        m_queue[m_tail].valid = true;
        m_tail = (m_tail + 1u) % kMaxQueueDepth;
        ++m_count;
        return true;
    }

    bool Dequeue(JobDesc& out) {
        while (m_count > 0u) {
            JobDesc j = m_queue[m_head];
            m_queue[m_head] = JobDesc{};
            m_head = (m_head + 1u) % kMaxQueueDepth;
            --m_count;
            if (j.valid) {
                out = j;
                return true;
            }
        }
        return false;
    }

    // Marks the currently running token; returns true immediately if already completed early.
    bool BeginActiveToken(uint64_t token, uint32_t node = kNodeCompute) {
        m_activeNode = node;
        m_activeToken = token;
        m_activeCompleted = false;
        if (!token) return true;
        for (uint64_t& slot : m_earlyTokens) {
            if (slot == token) {
                slot = 0;
                m_activeCompleted = true;
                return true;
            }
        }
        return false;
    }

    void EndActiveToken() {
        m_activeNode = 0;
        m_activeToken = 0;
        m_activeCompleted = false;
    }

    // Cancels matching pending/active wait-token commands on `node` without dropping fences.
    // Every already-submitted fence still completes cleanly once via the worker thread.
    uint32_t CancelCommand(uint32_t node, uint64_t token) {
        if (node >= kNodes) return 0u;
        uint32_t affected = 0u;
        if (m_activeToken != 0ull && m_activeNode == node && (token == 0ull || m_activeToken == token)) {
            m_activeCompleted = true;
            ++affected;
        }
        for (uint32_t i = 0; i < m_count; ++i) {
            const uint32_t idx = (m_head + i) % kMaxQueueDepth;
            if (m_queue[idx].valid && m_queue[idx].node == node && m_queue[idx].op == EPINPU_CMD_WAIT_TOKEN &&
                (token == 0ull || m_queue[idx].token == token)) {
                m_queue[idx].op = EPINPU_CMD_NOP;
                m_queue[idx].token = 0ull;
                ++affected;
            }
        }
        if (token != 0ull && affected == 0u) {
            m_earlyTokens[m_earlyHead] = token;
            m_earlyHead = (m_earlyHead + 1u) % kCompletedRingSize;
        }
        return affected;
    }

    bool IsActiveCompleted() const { return m_activeCompleted; }

    // Called from EPINPU_ESCAPE_COMPLETE_JOB. Returns true if it matched the active job or was recorded.
    bool SignalToken(uint64_t token) {
        if (!token) return false;
        if (m_activeToken == token) {
            m_activeCompleted = true;
            return true;
        }
        // Check if queued or arriving slightly before worker dequeues it; record in early ring.
        bool queued = false;
        for (uint32_t i = 0; i < m_count; ++i) {
            const uint32_t idx = (m_head + i) % kMaxQueueDepth;
            if (m_queue[idx].valid && m_queue[idx].token == token) {
                queued = true;
                break;
            }
        }
        m_earlyTokens[m_earlyHead] = token;
        m_earlyHead = (m_earlyHead + 1u) % kCompletedRingSize;
        return queued || true;
    }

    // Drops unstarted jobs on `node` and records preemption fence.
    uint32_t PreemptNode(uint32_t node, uint32_t fence) {
        if (node >= kNodes) return 0;
        uint32_t dropped = 0;
        for (uint32_t i = 0; i < m_count; ++i) {
            const uint32_t idx = (m_head + i) % kMaxQueueDepth;
            if (m_queue[idx].valid && m_queue[idx].node == node) {
                m_queue[idx].valid = false;
                ++dropped;
            }
        }
        m_preemptPending[node] = true;
        m_preemptFence[node] = fence;
        return dropped;
    }

    bool TakePreempt(uint32_t node, uint32_t& outFence) {
        if (node >= kNodes || !m_preemptPending[node]) return false;
        m_preemptPending[node] = false;
        outFence = m_preemptFence[node];
        return true;
    }

    void SetLastDoneFence(uint32_t node, uint32_t fence) {
        if (node < kNodes) m_lastDoneFence[node] = fence;
    }

    uint32_t LastDoneFence(uint32_t node) const { return node < kNodes ? m_lastDoneFence[node] : 0u; }
    uint32_t PendingCount() const { return m_count; }

private:
    JobDesc m_queue[kMaxQueueDepth] = {};
    uint32_t m_head = 0;
    uint32_t m_tail = 0;
    uint32_t m_count = 0;
    uint32_t m_activeNode = 0;
    uint64_t m_activeToken = 0;
    bool m_activeCompleted = false;
    uint64_t m_earlyTokens[kCompletedRingSize] = {};
    uint32_t m_earlyHead = 0;
    bool m_preemptPending[kNodes] = {};
    uint32_t m_preemptFence[kNodes] = {};
    uint32_t m_lastDoneFence[kNodes] = {};
};

}  // namespace epi::npu
