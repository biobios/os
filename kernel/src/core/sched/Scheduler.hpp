#pragma once
#include "core/sched/CpuLocal.hpp"
#include "core/sched/Thread.hpp"
#include "core/sched/SchedNode.hpp"
#include "core/sched/SchedDomain.hpp"
#include "core/sched/IScheduler.hpp"
#include "core/device/IRQHandler.hpp"
#include "core/ipc/Notification.hpp"
#include "core/sched/CartesianTree.hpp"
#include "hardware/x86_64.hpp"
#include <atomic>
#include <cstdint>

void dprint(const char*);
void dprint_hex(std::uint64_t);
void dprint_dec(std::uint64_t);

namespace oz {

PageTable* getMasterPML4();

enum class LeafSchedNodeKind : std::uint8_t {
    NotLeaf,
    CurrentDomainRunning,
    PausedDomainRunning,
    FrozenTail,
};

enum class LeafDetachStatus : std::uint8_t {
    NotLeaf,
    UnwoundCurrentDomain,
    UnwoundPausedDomain,
    UnwoundFrozenTail,
};

struct LeafDetachResult {
    LeafDetachStatus status{LeafDetachStatus::NotLeaf};
    Thread*          next_thread{nullptr};
};

class Scheduler {
private:
    std::atomic<std::uint64_t> next_thread_id{1};

    void detachIrqDomainNodes(SchedDomain* dom, SchedNode*& notify_s);
    DispatchDecision handleExpiredRoot(
        SchedDomain* dom, SchedNode* expired, Thread* prev_to_runnable);

public:
    Scheduler() = default;

    std::uint64_t allocateThreadId() {
        return next_thread_id.fetch_add(1, std::impl::memory_order::relaxed);
    }

    SchedDomain& baseDomain() { return get_cpu_local().sched.base_domain; }
    const SchedDomain& baseDomain() const { return get_cpu_local().sched.base_domain; }
    SchedDomain*& currentDomain() { return get_cpu_local().sched.current_domain; }
    SchedDomain* currentDomain() const { return get_cpu_local().sched.current_domain; }
    DispatchDecision& pendingDestructionDecision() {
        return get_cpu_local().sched.pending_destruction_decision;
    }
    void setPendingDestructionDecision(DispatchDecision d) {
        get_cpu_local().sched.pending_destruction_decision = d;
    }

    DispatchDecision takePendingDestructionDecision() {
        DispatchDecision& pending = get_cpu_local().sched.pending_destruction_decision;
        DispatchDecision d = pending;
        pending = {};
        return d;
    }

    void rearmLapicTimerFromCartesianRoot();
    static std::uint64_t computeElapsedUs(
        std::uint64_t fractional_tsc,
        std::uint64_t delta_tsc,
        std::uint64_t* out_remainder = nullptr);
    std::uint64_t chargeAndPause(Thread* cur, std::uint64_t now);

    Thread* unwindDomain(
        SchedDomain* dom,
        SchedNode* caller_s,
        UnwindReason reason,
        SchedNode* unwound_callee = nullptr);
    LeafSchedNodeKind classifyLeafSchedNode(SchedNode* node) const;
    LeafDetachResult detachAndUnwindLeafSchedNode(
        SchedNode* node,
        Thread* fallback_charge_thread,
        UnwindReason reason,
        std::uint64_t now,
        bool set_pending_decision);
    Thread* popSchedNodeAndReturnToCaller(
        Thread* current,
        SchedNode* node,
        UnwindReason reason,
        std::uint64_t now);

    DispatchDecision pushIrqDomain(IRQHandler* irq, Thread* current, SchedNode* target_sched, std::uint64_t now);
    Thread* finishAndPopIrqDomain(SchedDomain* dom, SchedNode* notify_s = nullptr);
    void finishPausedIrqDomain(SchedDomain* dom, SchedNode* notify_s = nullptr);
    void unlinkPausedDomain(SchedDomain* d);

    Thread* prepareBaseDomainResume(CpuLocal& cpu, SchedNode* rb);
    Thread* prepareRootSchedNodeResume(SchedNode* rb);
    DispatchDecision resolveCurrentDispatch(Thread* prev_cur, SchedNode* prev_sched, DispatchDecision pending);
    SchedNode* spliceFrozenSubchain(SchedNode* caller_s, SchedNode* frozen_root);
    DispatchDecision tick();

    Thread* getCurrentContext() {
        return get_cpu_local().current_thread;
    }

    Thread* getCurrentThread() {
        return get_cpu_local().current_thread;
    }
};

static_assert(scheduler<Scheduler>);

extern Scheduler* g_scheduler_ptr;

} // namespace oz
