// SPDX-License-Identifier: MIT
// 64-slot concurrent FastRPC context multiplexer for Hexagon CDSP (domain = 3).
//
// Context ID format: ctx = (seq << 16) | (slot << 6) | domainId
//   - Allows up to 64 simultaneous in-flight invocations across multiple threads and sessions
//     alongside reverse-tunnel (init2/next2) listeners.
//   - Monotonic 48-bit `seq` ensures a late reply from a timed-out/abandoned call never matches a reused slot.
//   - Clean SSR / GLINK disconnect cancellation wakes every waiting caller immediately and forgives abandoned slots.
//
// Pure integer C++17, zero WDK dependencies, 100% host-testable.
#pragma once
#include "frpc_wire.hxx"

namespace epi::frpc {

constexpr uint32_t kMuxSlots = 64u;
constexpr uint32_t kForever = 0xFFFFFFFFu;
constexpr uint32_t kAnySlot = 0xFFFFFFFFu;

enum class Wait : uint32_t { Signalled, Timeout, Stopped, Lost };
enum class CallStatus : uint32_t {
    Ok,
    SendFailed,
    Timeout,
    Stopped,
    Lost,
    TooLarge,
    NoSlot,
    Abandoned,
    InvalidArg,
};

struct Block {
    uint8_t* memory = nullptr;
    uint32_t size = 0;
};

class MuxOs {
public:
    virtual bool Send(const void* data, uint32_t size) = 0;
    virtual Wait WaitSlot(uint32_t slot, uint32_t timeoutMs, bool interruptible) = 0;
    virtual void SignalSlot(uint32_t slot) = 0;  // safe at DISPATCH_LEVEL
    virtual void ResetSlot(uint32_t slot) = 0;
    virtual void Lock() = 0;                     // spinlock in kernel (DISPATCH_LEVEL safe)
    virtual void Unlock() = 0;
    virtual void Barrier() = 0;

protected:
    ~MuxOs() = default;
};

class Mux {
public:
    void Init(MuxOs* os, uint32_t domainId = kDomainCdsp, uint32_t slotCount = kMuxSlots, uint32_t reservedSlots = 0) {
        m_os = os;
        m_domainId = domainId & 0x3u;
        m_slotCount = slotCount > kMuxSlots ? kMuxSlots : slotCount;
        m_reservedSlots = reservedSlots < m_slotCount ? reservedSlots : 0u;
        m_seq = 0;
        for (uint32_t i = 0; i < kMuxSlots; ++i) m_slots[i] = Slot{};
    }

    // Bind a per-slot shared-memory metadata/bounce block (optional if caller supplies a per-call block).
    void SetSlotBlock(uint32_t slot, const Block& block) {
        if (slot < m_slotCount) m_blocks[slot] = block;
    }

    // Generalized concurrent FastRPC call (up to 64 args, handles, external PhysPage[] or inline bounce).
    // `preferredSlot`: kAnySlot to allocate dynamically, or an explicit slot index (e.g. reserved for a listener).
    // `overrideBlock`: if non-null and size > 0, uses caller's block instead of m_blocks[slot].
    CallStatus InvokeEx(uint32_t pid, uint32_t tid, uint32_t handle, uint32_t scalars, const CallArg* args, uint32_t argCount,
                        uint64_t deviceBase, uint32_t timeoutMs, bool interruptible, int32_t& result, uint32_t preferredSlot = kAnySlot,
                        const Block* overrideBlock = nullptr, uint64_t* outContext = nullptr) {
        if (!m_os || argCount > kMaxCallArgs) return CallStatus::InvalidArg;
        if (argCount != ScalarsTotal(scalars)) return CallStatus::InvalidArg;

        uint32_t slot = 0;
        uint64_t ctx = 0;
        Block block = {};

        m_os->Lock();
        if (preferredSlot != kAnySlot) {
            if (preferredSlot >= m_slotCount) {
                m_os->Unlock();
                return CallStatus::InvalidArg;
            }
            if (m_slots[preferredSlot].state == SlotState::Abandoned) {
                m_os->Unlock();
                return CallStatus::Abandoned;
            }
            if (m_slots[preferredSlot].state != SlotState::Free) {
                m_os->Unlock();
                return CallStatus::NoSlot;
            }
            slot = preferredSlot;
        } else {
            bool found = false;
            for (uint32_t i = m_reservedSlots; i < m_slotCount; ++i) {
                if (m_slots[i].state == SlotState::Free) {
                    slot = i;
                    found = true;
                    break;
                }
            }
            if (!found) {
                m_os->Unlock();
                return CallStatus::NoSlot;
            }
        }

        block = (overrideBlock && overrideBlock->memory && overrideBlock->size) ? *overrideBlock : m_blocks[slot];
        if (!block.memory || !block.size) {
            m_os->Unlock();
            return CallStatus::TooLarge;
        }

        CallLayout layout;
        if (!LayoutCallEx(args, argCount, block.size, layout)) {
            m_os->Unlock();
            return CallStatus::TooLarge;
        }

        ctx = MakeContext(++m_seq, slot, m_domainId);
        Slot& s = m_slots[slot];
        s.state = SlotState::InFlight;
        s.context = ctx;
        s.result = 0;
        s.completed = false;
        s.aborted = false;
        s.abortReason = CallStatus::Lost;
        m_os->ResetSlot(slot);
        m_os->Unlock();

        if (outContext) *outContext = ctx;

        FillCallEx(block.memory, deviceBase, args, argCount, layout);

        Message msg = {};
        msg.pid = pid;
        msg.tid = tid;
        msg.context = ctx;
        msg.handle = handle;
        msg.scalars = scalars;
        msg.address = deviceBase;
        msg.size = AlignUp(layout.used, kPage);

        m_os->Barrier();
        if (!m_os->Send(&msg, sizeof(msg))) {
            m_os->Lock();
            const bool alreadyDone = s.completed;
            const int32_t doneResult = s.result;
            if (s.context == ctx) {
                s.state = SlotState::Free;
                s.context = 0;
            }
            m_os->Unlock();
            if (alreadyDone) {
                m_os->Barrier();
                CopyOutInline(block.memory, args, argCount, layout);
                result = doneResult;
                return CallStatus::Ok;
            }
            return CallStatus::SendFailed;
        }

        const Wait w = m_os->WaitSlot(slot, timeoutMs, interruptible);

        m_os->Lock();
        if (s.context == ctx && s.completed) {
            result = s.result;
            s.state = SlotState::Free;
            s.context = 0;
            m_os->Unlock();
            m_os->Barrier();
            CopyOutInline(block.memory, args, argCount, layout);
            return CallStatus::Ok;
        }
        if (s.context == ctx && s.aborted) {
            const CallStatus reason = s.abortReason;
            s.state = SlotState::Free;
            s.context = 0;
            m_os->Unlock();
            return reason;
        }
        // Early return while DSP still owns the shared memory block: mark Abandoned until late reply or AbortAll/ForgiveAll.
        if (s.context == ctx) s.state = SlotState::Abandoned;
        m_os->Unlock();

        switch (w) {
        case Wait::Timeout: return CallStatus::Timeout;
        case Wait::Stopped: return CallStatus::Stopped;
        case Wait::Lost: return CallStatus::Lost;
        case Wait::Signalled: return CallStatus::Lost;
        }
        return CallStatus::Lost;
    }

    // Convenience helper for inline-only calls (inBufs + outBufs, no handles).
    CallStatus Call(uint32_t pid, uint32_t tid, uint32_t handle, uint32_t method, const InArg* in, uint32_t inCount, const OutArg* out,
                    uint32_t outCount, uint64_t deviceBase, uint32_t timeoutMs, bool interruptible, int32_t& result,
                    uint32_t preferredSlot = kAnySlot, const Block* overrideBlock = nullptr, uint64_t* outContext = nullptr) {
        if (inCount > kMaxCallArgs || outCount > kMaxCallArgs || inCount + outCount > kMaxCallArgs) return CallStatus::InvalidArg;
        CallArg args[kMaxCallArgs];
        for (uint32_t i = 0; i < inCount; ++i) {
            args[i].inData = in[i].data;
            args[i].size = in[i].size;
        }
        for (uint32_t i = 0; i < outCount; ++i) {
            args[inCount + i].outData = out[i].data;
            args[inCount + i].size = out[i].size;
            args[inCount + i].isOutput = true;
        }
        return InvokeEx(pid, tid, handle, Scalars(method, inCount, outCount), args, inCount + outCount, deviceBase, timeoutMs, interruptible,
                        result, preferredSlot, overrideBlock, outContext);
    }

    // Dispatch an incoming GLINK FastRPC reply (DISPATCH_LEVEL safe).
    // Returns true if the reply matched an active or abandoned in-flight context.
    bool OnReply(const Reply& r) {
        if (!m_os || ContextDomain(r.context) != m_domainId || ContextSeq(r.context) == 0) return false;
        const uint32_t slot = ContextSlot(r.context);
        if (slot >= m_slotCount) return false;

        bool signal = false;
        bool matched = false;
        m_os->Lock();
        Slot& s = m_slots[slot];
        if ((s.state == SlotState::InFlight || s.state == SlotState::Abandoned) && s.context == r.context) {
            matched = true;
            if (r.final) {
                if (s.state == SlotState::InFlight) {
                    s.result = r.result;
                    s.completed = true;
                    signal = true;
                } else {
                    // Late final reply for an abandoned slot: reclaim cleanly and wake any Drain waiter.
                    s.state = SlotState::Free;
                    s.context = 0;
                    signal = true;
                }
            }
        }
        m_os->Unlock();

        if (signal) m_os->SignalSlot(slot);
        return matched;
    }

    // Cancels all in-flight calls and forgives all abandoned slots (called on SSR / GLINK disconnect).
    uint32_t AbortAll(CallStatus reason = CallStatus::Lost) {
        if (!m_os) return 0;
        uint64_t toSignalMask = 0;
        uint32_t affected = 0;

        m_os->Lock();
        for (uint32_t i = 0; i < m_slotCount; ++i) {
            Slot& s = m_slots[i];
            if (s.state == SlotState::InFlight) {
                s.aborted = true;
                s.abortReason = reason;
                toSignalMask |= (1ull << i);
                ++affected;
            } else if (s.state == SlotState::Abandoned) {
                s.state = SlotState::Free;
                s.context = 0;
                toSignalMask |= (1ull << i);
                ++affected;
            }
        }
        m_os->Unlock();

        for (uint32_t i = 0; i < m_slotCount; ++i) {
            if (toSignalMask & (1ull << i)) m_os->SignalSlot(i);
        }
        return affected;
    }

    // Wait for a specific abandoned slot to receive its late reply (e.g. next2 after INIT_RELEASE).
    bool DrainSlot(uint32_t slot, uint32_t timeoutMs) {
        if (!m_os || slot >= m_slotCount) return true;
        m_os->Lock();
        const bool abandoned = (m_slots[slot].state == SlotState::Abandoned);
        m_os->Unlock();
        if (!abandoned) return true;
        (void)m_os->WaitSlot(slot, timeoutMs, false);
        m_os->Lock();
        const bool clean = (m_slots[slot].state == SlotState::Free);
        m_os->Unlock();
        return clean;
    }

    uint32_t InFlightCount() const {
        if (!m_os) return 0;
        m_os->Lock();
        uint32_t count = 0;
        for (uint32_t i = 0; i < m_slotCount; ++i) {
            if (m_slots[i].state == SlotState::InFlight) ++count;
        }
        m_os->Unlock();
        return count;
    }

    uint32_t AbandonedCount() const {
        if (!m_os) return 0;
        m_os->Lock();
        uint32_t count = 0;
        for (uint32_t i = 0; i < m_slotCount; ++i) {
            if (m_slots[i].state == SlotState::Abandoned) ++count;
        }
        m_os->Unlock();
        return count;
    }

    uint32_t DomainId() const { return m_domainId; }
    uint32_t SlotCount() const { return m_slotCount; }

private:
    enum class SlotState : uint8_t { Free = 0, InFlight = 1, Abandoned = 2 };

    struct Slot {
        SlotState state = SlotState::Free;
        bool completed = false;
        bool aborted = false;
        CallStatus abortReason = CallStatus::Lost;
        uint64_t context = 0;
        int32_t result = 0;
    };

    static void CopyOutInline(const uint8_t* block, const CallArg* args, uint32_t argCount, const CallLayout& layout) {
        for (uint32_t i = 0; i < argCount; ++i) {
            if (args[i].isOutput && !args[i].external && !args[i].isHandle && args[i].size && args[i].outData) {
                memcpy(args[i].outData, block + layout.offset[i], args[i].size);
            }
        }
    }

    MuxOs* m_os = nullptr;
    uint32_t m_domainId = kDomainCdsp;
    uint32_t m_slotCount = kMuxSlots;
    uint32_t m_reservedSlots = 0;
    uint64_t m_seq = 0;
    Block m_blocks[kMuxSlots] = {};
    Slot m_slots[kMuxSlots] = {};
};

}  // namespace epi::frpc
