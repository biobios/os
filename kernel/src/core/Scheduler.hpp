#pragma once
#include "core/CpuLocal.hpp"
#include "core/Thread.hpp"
#include "core/Baton.hpp"
#include "core/BatonDomain.hpp"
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

class Scheduler {
private:
    std::uint64_t next_thread_id = 1;

public:
    Scheduler() = default;

    std::uint64_t allocateThreadId() { return next_thread_id++; }

    BatonDomain  base_domain{};
    BatonDomain* current_domain{&base_domain};
    DispatchDecision pending_destruction_decision{};

    DispatchDecision takePendingDestructionDecision() {
        DispatchDecision d = pending_destruction_decision;
        pending_destruction_decision = {};
        return d;
    }

    void rearmLapicTimerFromCartesianRoot();
    std::uint64_t chargeActiveChain(Thread* cur, std::uint64_t now);

    Thread* unwindToValidCaller(Baton* caller_b, SchedReason reason, std::uint64_t detail_rdx = 0, std::uint64_t now = 0);
    Thread* popBatonAndReturnToCaller(
        Thread* current,
        Baton* b,
        SchedReason reason,
        std::uint64_t now,
        std::uint64_t override_detail_rdx = 0,
        bool use_override_detail = false,
        bool orphan_baton = false);

    DispatchDecision pushIrqDomain(IRQHandler* irq, Thread* current, Thread* handler_thread, std::uint64_t now);
    void popIrqDomainOnReply(Baton* v_irq);
    void detachIrqRootSubchain(BatonDomain* dom, SchedReason reason, std::uint64_t detail_rdx);
    Thread* finishAndPopIrqDomain(BatonDomain* dom, bool is_timeout, std::uint64_t now);
    Thread* resumeCurrentDomain(std::uint64_t now);
    void unwindPausedDomain(BatonDomain* d, Baton* caller_b, SchedReason reason, std::uint64_t detail_rdx = 0);
    void unlinkPausedDomain(BatonDomain* d);

    Thread* prepareRootBatonResume(Baton* rb, std::uint64_t now);
    DispatchDecision resolveCurrentDispatch(Thread* prev_cur, Baton* prev_baton, DispatchDecision pending);
    DispatchDecision resolvePostDestructionDecision(DispatchDecision pending);
    Baton* spliceFrozenSubchain(Baton* caller_b, Baton* frozen_root);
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
