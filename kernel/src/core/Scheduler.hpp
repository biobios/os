#pragma once
#include "core/CpuLocal.hpp"
#include "core/Thread.hpp"
#include "core/Baton.hpp"
#include "core/IScheduler.hpp"
#include "core/IRQHandler.hpp"
#include "core/Notification.hpp"
#include "core/SavedInterruptFrame.hpp"
#include "core/CartesianTree.hpp"
#include "hardware/x86_64.hpp"
#include <cstdint>

void dprint(const char*);
void dprint_hex(std::uint64_t);
void dprint_dec(std::uint64_t);

namespace oz {

PageTable* getMasterPML4();

class Scheduler {
private:
    std::uint64_t next_thread_id = 1;

public:
    Scheduler() = default;

    std::uint64_t allocateThreadId() { return next_thread_id++; }

    Baton* cartesian_root{nullptr};
    Baton* running_baton{nullptr};
    Baton* root_baton{nullptr};
    DispatchDecision pending_destruction_decision{};

    DispatchDecision takePendingDestructionDecision() {
        DispatchDecision d = pending_destruction_decision;
        pending_destruction_decision = {};
        return d;
    }

    void rearmLapicTimerFromCartesianRoot();
    std::uint64_t computeAndDeductBatonBudget(Thread* cur, Baton* b, std::uint64_t now);
    std::uint64_t chargeActiveChain(Thread* cur, std::uint64_t now);

    Thread* unwindToValidCaller(Baton* caller_b, SchedReason reason, std::uint64_t detail_rdx = 0);
    Thread* popBatonAndReturnToCaller(
        Thread* current,
        Baton* b,
        SchedReason reason,
        std::uint64_t now,
        std::uint64_t override_detail_rdx = 0,
        bool use_override_detail = false,
        bool orphan_baton = false);

    DispatchDecision resumeInterruptedContext(SavedInterruptFrame& sf, std::uint64_t now);
    DispatchDecision demoteIrqOnBlockOrExit(Baton* irq_b, bool is_timeout);
    DispatchDecision perform_irq_timeout_unwind(Baton* irq_b);
    Thread* prepareRootBatonResume(Baton* rb, std::uint64_t now);
    DispatchDecision resolvePostDestructionDecision(DispatchDecision pending);
    void deductIrqBatonBudget(Baton* irq_b);
    bool unlinkIrqBatonFromStack(Baton* irq_b);
    Baton* spliceFrozenSubchain(Baton* caller_b, Baton* frozen_root);
    DispatchDecision tick();

    ExecutionContext* getCurrentContext() {
        return static_cast<ExecutionContext*>(get_cpu_local().current_thread);
    }

    Thread* getCurrentThread() {
        return get_cpu_local().current_thread;
    }
};

static_assert(scheduler<Scheduler>);

extern Scheduler* g_scheduler_ptr;

} // namespace oz
