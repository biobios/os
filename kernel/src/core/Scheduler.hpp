#pragma once
#include "core/CpuLocal.hpp"
#include "core/Thread.hpp"
#include "core/SchedNode.hpp"
#include "core/SchedDomain.hpp"
#include "core/IScheduler.hpp"
#include "core/IRQHandler.hpp"
#include "core/Notification.hpp"
#include "core/CartesianTree.hpp"
#include "hardware/x86_64.hpp"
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
    std::uint64_t next_thread_id = 1;

    void teardownIrqDomainState(SchedDomain* dom, bool is_timeout);

public:
    Scheduler() = default;

    std::uint64_t allocateThreadId() { return next_thread_id++; }

    SchedDomain  base_domain{};
    SchedDomain* current_domain{&base_domain};
    DispatchDecision pending_destruction_decision{};

    DispatchDecision takePendingDestructionDecision() {
        DispatchDecision d = pending_destruction_decision;
        pending_destruction_decision = {};
        return d;
    }

    void rearmLapicTimerFromCartesianRoot();
    std::uint64_t chargeAndPause(Thread* cur, std::uint64_t now);

    Thread* unwindDomain(
        SchedDomain* dom,
        SchedNode* caller_s,
        SchedReason reason,
        std::uint64_t detail_rdx = 0);
    LeafSchedNodeKind classifyLeafSchedNode(SchedNode* node) const;
    LeafDetachResult detachAndUnwindLeafSchedNode(
        SchedNode* node,
        Thread* fallback_charge_thread,
        SchedReason reason,
        std::uint64_t now,
        bool orphan_thread,
        bool set_pending_decision);
    Thread* popSchedNodeAndReturnToCaller(
        Thread* current,
        SchedNode* node,
        SchedReason reason,
        std::uint64_t now,
        std::uint64_t override_detail_rdx = 0,
        bool use_override_detail = false,
        bool orphan_node = false);

    DispatchDecision pushIrqDomain(IRQHandler* irq, Thread* current, Thread* handler_thread, std::uint64_t now);
    void popIrqDomainOnReply(SchedNode* v_irq);
    void detachIrqRootSubchain(SchedDomain* dom, SchedReason reason, std::uint64_t detail_rdx);
    Thread* finishAndPopIrqDomain(SchedDomain* dom, bool is_timeout);
    void unlinkPausedDomain(SchedDomain* d);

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
