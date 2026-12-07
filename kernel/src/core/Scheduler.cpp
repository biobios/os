#include "core/Scheduler.hpp"
#include "core/Thread.hpp"
#include "core/CartesianTree.hpp"
#include "hardware/x86_64.hpp"
#include "utils/utils.hpp"

namespace oz {

void Scheduler::rearmLapicTimerFromCartesianRoot() {
    if (cartesian_root && !cartesian_root->is_infinite) {
        std::uint64_t eff = cartesian_root->get_effective_remaining();
        if (eff == 0) {
            oz::x86_64::setLAPICRemainingTicks(1, oz::x86_64::APIC_TIMER_VECTOR);
        } else {
            oz::x86_64::setLAPICOneShot(eff, oz::x86_64::APIC_TIMER_VECTOR);
        }
    } else {
        oz::x86_64::stopLAPICTimer();
    }
}

std::uint64_t Scheduler::chargeActiveChain(Thread* cur, std::uint64_t now) {
    std::uint64_t elapsed_us = 0;
    if (cur && cur->last_switched_in != 0 && now >= cur->last_switched_in) {
        std::uint64_t slice = now - cur->last_switched_in;
        std::uint64_t tsc_per_us = oz::x86_64::getTSCTicksPerUs();
        elapsed_us = slice / (tsc_per_us ? tsc_per_us : 1);
        cur->total_cpu_cycles += slice;
        cur->last_switched_in = now;
    }
    if (cartesian_root && elapsed_us > 0) {
        cartesian_root->lazy_delta += elapsed_us;
    }
    return elapsed_us;
}

std::uint64_t Scheduler::computeAndDeductBatonBudget(Thread* cur, Baton* b, std::uint64_t now) {
    std::uint64_t consumed_us = 0;
    if (cur && cur->last_switched_in != 0 && now >= cur->last_switched_in) {
        std::uint64_t slice = now - cur->last_switched_in;
        std::uint64_t tsc_per_us = oz::x86_64::getTSCTicksPerUs();
        consumed_us = slice / (tsc_per_us ? tsc_per_us : 1);
    }
    if (b && !b->is_infinite) {
        if (b->remaining > consumed_us) {
            b->remaining -= consumed_us;
        } else {
            b->remaining = 0;
        }
        cartesianPushDown(b);
    }
    return consumed_us;
}

Thread* Scheduler::unwindToValidCaller(
    Baton* caller_b,
    SchedReason reason,
    std::uint64_t detail_rdx)
{
    while (caller_b != nullptr) {
        caller_b->callee_baton = nullptr;
        caller_b->state = BatonState::RUNNING;
        cartesianPushDownPathTo(caller_b);
        running_baton = caller_b;

        Thread* c = static_cast<Thread*>(caller_b->thread);
        if (!caller_b->has_budget()) {
            if (c && c->is_dispatchable()) {
                set_baton_switch_result(c, reason, detail_rdx);
            }
            Baton* next_parent = caller_b->caller_baton;
            cartesianPopLeaf(cartesian_root, caller_b);
            caller_b->state = BatonState::IDLE;
            caller_b->caller_baton = nullptr;
            caller_b = next_parent;
            reason = SchedReason::TIMEOUT;
            detail_rdx = 0;
            continue;
        }
        if (c && c->is_dispatchable()) {
            set_baton_switch_result(c, reason, detail_rdx);
            if (g_current_irq_baton == nullptr) {
                rearmLapicTimerFromCartesianRoot();
            }
            return c;
        }

        // Unwind past invalid parent baton
        SchedReason next_reason = SchedReason::ORPHANED;
        std::uint64_t next_detail = 0;
        if (c && c->pending_fault_vector != 0) {
            std::uint8_t vec = 0;
            if (terminate_thread_on_pending_fault(c, caller_b, true, vec)) {
                DispatchDecision sub = resolvePostDestructionDecision(takePendingDestructionDecision());
                if (sub.next && g_current_irq_baton == nullptr && cartesian_root) {
                    rearmLapicTimerFromCartesianRoot();
                }
                return sub.next;
            }
            next_reason = SchedReason::FAULT;
            next_detail = vec;
        } else if (c && !c->is_dead() && c->pml4_phys.get() == 0) {
            next_reason = SchedReason::FAULT;
            c->state = ThreadState::Unconfigured;
            consume_or_release_recv_placeholder(c);
            cleanup_ipc_send_slot(c);
            teardown_call_chain_on_death(c, false);
        } else if (c && !c->is_dead() && c->is_blocked()) {
            next_reason = SchedReason::BLOCKED;
        } else {
            caller_b->thread = nullptr;
        }

        Baton* next_parent = caller_b->caller_baton;
        cartesianPopLeaf(cartesian_root, caller_b);
        caller_b->state = BatonState::IDLE;
        caller_b->caller_baton = nullptr;
        caller_b = next_parent;
        reason = next_reason;
        detail_rdx = next_detail;
    }

    running_baton = nullptr;
    if (g_current_irq_baton == nullptr) {
        oz::x86_64::stopLAPICTimer();
    }
    return nullptr;
}

Thread* Scheduler::popBatonAndReturnToCaller(
    Thread* current,
    Baton* b,
    SchedReason reason,
    std::uint64_t now,
    std::uint64_t override_detail_rdx,
    bool use_override_detail,
    bool orphan_baton)
{
    std::uint64_t consumed_us = chargeActiveChain(current, now);
    Baton* caller_b = nullptr;
    if (b) {
        cartesianPopLeaf(cartesian_root, b);
        b->state = BatonState::IDLE;
        caller_b = b->caller_baton;
        b->caller_baton = nullptr;
        if (orphan_baton) {
            b->thread = nullptr;
        }
    }
    std::uint64_t detail = use_override_detail ? override_detail_rdx : consumed_us;
    return unwindToValidCaller(caller_b, reason, detail);
}

DispatchDecision Scheduler::resumeInterruptedContext(SavedInterruptFrame& sf, std::uint64_t now) {
    ExecutionContext* interrupted = sf.interrupted_context;
    std::uint32_t rem_ticks = sf.lapic_remaining_ticks;
    std::uint64_t entry_tsc = sf.entry_tsc;
    bool replaced = sf.target_replaced;
    sf.clear();

    if (interrupted == nullptr) {
        oz::x86_64::stopLAPICTimer();
        return {nullptr, DispatchMode::Normal};
    }

    Thread* int_t = static_cast<Thread*>(interrupted);

    if (!int_t->is_irq_handling()) {
        Baton* active_b = int_t->get_active_baton();
        if (active_b == nullptr || running_baton != active_b) {
            if (running_baton) {
                Thread* rb_t = static_cast<Thread*>(running_baton->thread);
                if (rb_t && rb_t->is_dispatchable()) {
                    rearmLapicTimerFromCartesianRoot();
                    return {rb_t, DispatchMode::Normal};
                }
                Thread* next = popBatonAndReturnToCaller(rb_t, running_baton, SchedReason::ORPHANED, now);
                return {next, DispatchMode::Normal};
            }
            oz::x86_64::stopLAPICTimer();
            return {nullptr, DispatchMode::Normal};
        }
    }

    if (!int_t->is_dispatchable()) {
        if (int_t->is_irq_handling()) {
            return perform_irq_timeout_unwind(int_t->get_active_baton());
        }
        SchedReason r = SchedReason::ORPHANED;
        std::uint64_t detail = 0;
        bool use_detail = false;
        if (int_t->pending_fault_vector != 0) {
            Baton* int_active_b = int_t->get_active_baton();
            std::uint8_t vec = 0;
            if (terminate_thread_on_pending_fault(int_t, int_active_b, true, vec)) {
                return resolvePostDestructionDecision(takePendingDestructionDecision());
            }
            Thread* next = popBatonAndReturnToCaller(int_t, int_active_b, SchedReason::FAULT, now, vec, true, true);
            return {next, DispatchMode::Normal};
        } else if (!int_t->is_dead() && int_t->pml4_phys.get() == 0) {
            r = SchedReason::FAULT;
            int_t->state = ThreadState::Unconfigured;
        } else if (!int_t->is_dead() && int_t->is_blocked()) {
            r = SchedReason::BLOCKED;
        }
        Thread* next = popBatonAndReturnToCaller(int_t, int_t->get_active_baton(), r, now, detail, use_detail, int_t->is_dead());
        return {next, DispatchMode::Normal};
    }

    if (replaced && !int_t->is_irq_handling()) {
        rearmLapicTimerFromCartesianRoot();
        return {int_t, DispatchMode::Normal};
    }

    if (!int_t->is_irq_handling()) {
        int_t->last_switched_in += (now - entry_tsc);
    }

    Baton* active_b = int_t->get_active_baton();
    if (rem_ticks > 0) {
        oz::x86_64::setLAPICRemainingTicks(rem_ticks, oz::x86_64::APIC_TIMER_VECTOR);
    } else if (active_b && !active_b->is_infinite) {
        oz::x86_64::setLAPICRemainingTicks(1, oz::x86_64::APIC_TIMER_VECTOR);
    } else {
        oz::x86_64::stopLAPICTimer();
    }

    return {int_t, DispatchMode::IrqResume};
}

void Scheduler::deductIrqBatonBudget(Baton* irq_b) {
    if (!irq_b) return;
    std::uint32_t cur_ticks = oz::x86_64::getLAPICCurrentCount();
    std::uint32_t init_ticks = irq_b->saved_frame.lapic_initial_ticks;
    std::uint64_t ticks_per_us = oz::x86_64::getLAPICTicksPerUs();
    if (ticks_per_us == 0) ticks_per_us = 1;
    std::uint64_t elapsed_us = (init_ticks >= cur_ticks)
        ? ((init_ticks - cur_ticks) / ticks_per_us)
        : irq_b->remaining;
    if (irq_b->remaining > elapsed_us) {
        irq_b->remaining -= elapsed_us;
    } else {
        irq_b->remaining = 0;
    }
}

bool Scheduler::unlinkIrqBatonFromStack(Baton* irq_b) {
    if (!irq_b) return false;
    bool was_top = (g_current_irq_baton == irq_b);
    if (was_top) {
        g_current_irq_baton = irq_b->prev_nested_irq_baton;
        irq_b->prev_nested_irq_baton = nullptr;
    } else {
        Baton* curr = g_current_irq_baton;
        while (curr && curr->prev_nested_irq_baton != irq_b) {
            curr = curr->prev_nested_irq_baton;
        }
        if (curr) {
            curr->prev_nested_irq_baton = irq_b->prev_nested_irq_baton;
        }
        irq_b->prev_nested_irq_baton = nullptr;
    }
    return was_top;
}

DispatchDecision Scheduler::resolvePostDestructionDecision(DispatchDecision pending) {
    Thread* cand = pending.next;
    if (cand && cand->is_dispatchable()) {
        if (pending.mode != DispatchMode::Normal ||
            cand->is_irq_handling() ||
            running_baton == cand->get_active_baton()) {
            return pending;
        }
    }
    if (running_baton) {
        Thread* rb_t = static_cast<Thread*>(running_baton->thread);
        if (rb_t && rb_t->is_dispatchable()) {
            if (g_current_irq_baton == nullptr) {
                rearmLapicTimerFromCartesianRoot();
            }
            return {rb_t, DispatchMode::Normal};
        }
        return {unwindToValidCaller(running_baton, SchedReason::ORPHANED, 0), DispatchMode::Normal};
    }
    return {nullptr, DispatchMode::Normal};
}

Baton* Scheduler::spliceFrozenSubchain(Baton* caller_b, Baton* frozen_root) {
    Baton* true_target = frozen_root->tail_baton ? frozen_root->tail_baton : frozen_root;

    frozen_root->caller_baton = caller_b;
    if (caller_b) {
        caller_b->callee_baton = frozen_root;
        caller_b->state = BatonState::WAIT_RETURN;
    }

    frozen_root->state = BatonState::WAIT_RETURN;
    true_target->state = BatonState::RUNNING;

    cartesianPush(cartesian_root, caller_b, frozen_root);
    cartesian_root = cartesianZipMerge(cartesian_root, frozen_root->sub_min_baton);
    frozen_root->sub_min_baton = nullptr;
    frozen_root->tail_baton = nullptr;

    if (true_target != frozen_root) {
        Baton* ancestors[32];
        int anc_count = 0;
        Baton* curr = true_target;
        while (curr && anc_count < 32) {
            ancestors[anc_count++] = curr;
            curr = curr->cartesian_parent;
        }
        for (int i = anc_count - 1; i >= 0; --i) {
            cartesianPushDown(ancestors[i]);
        }
    }

    running_baton = true_target;
    return true_target;
}

DispatchDecision Scheduler::demoteIrqOnBlockOrExit(Baton* irq_b, bool is_timeout) {
    if (!irq_b || !irq_b->is_irq_baton) {
        return {nullptr, DispatchMode::Normal};
    }

    IRQHandler* irq = irq_b->bound_irq_handler;
    std::uint64_t now = oz::x86_64::rdtsc();

    if (is_timeout) {
        irq_b->remaining = 0;
    } else {
        deductIrqBatonBudget(irq_b);
    }

    unlinkIrqBatonFromStack(irq_b);

    if (irq && irq->virtual_root.call_next != nullptr) {
        cut_call_chain_after(&irq->virtual_root, nullptr, nullptr);
    } else {
        irq_b->thread = nullptr;
        irq_b->state = BatonState::IDLE;
    }

    if (irq_b->remaining == 0 && irq) {
        irq->mask();
        cdt_revoke_children(&irq->ep_cap_root);
        irq->notifyBudgetExhausted();
    }

    SavedInterruptFrame sf = irq_b->saved_frame;
    irq_b->saved_frame.clear();
    return resumeInterruptedContext(sf, now);
}

DispatchDecision Scheduler::perform_irq_timeout_unwind(Baton* irq_b) {
    return demoteIrqOnBlockOrExit(irq_b, true);
}

Thread* Scheduler::prepareRootBatonResume(Baton* rb, std::uint64_t now) {
    if (!rb || !rb->has_budget()) return nullptr;
    if (rb->state != BatonState::IDLE && rb->state != BatonState::WAIT_START) return nullptr;

    Baton* true_target = (rb->state == BatonState::WAIT_START)
                             ? (rb->tail_baton ? rb->tail_baton : rb)
                             : rb;
    Thread* actual_target = static_cast<Thread*>(true_target->thread);

    if (rb->state == BatonState::WAIT_START) {
        true_target = spliceFrozenSubchain(nullptr, rb);
        actual_target = static_cast<Thread*>(true_target->thread);

        if (!actual_target || actual_target->is_dead()) {
            return popBatonAndReturnToCaller(actual_target, true_target, SchedReason::ORPHANED, now, 0, true, true);
        }
        if (actual_target->state == ThreadState::Unconfigured || actual_target->pml4_phys.get() == 0) {
            if (!actual_target->is_dead() && actual_target->pml4_phys.get() == 0) {
                actual_target->state = ThreadState::Unconfigured;
            }
            return popBatonAndReturnToCaller(actual_target, true_target, SchedReason::FAULT, now, 0, true, false);
        }
        if (actual_target->pending_fault_vector != 0) {
            std::uint8_t vec = 0;
            if (terminate_thread_on_pending_fault(actual_target, true_target, true, vec)) {
                DispatchDecision dec = resolvePostDestructionDecision(takePendingDestructionDecision());
                if (g_current_irq_baton == nullptr && cartesian_root) {
                    rearmLapicTimerFromCartesianRoot();
                }
                return dec.next;
            }
            return popBatonAndReturnToCaller(actual_target, true_target, SchedReason::FAULT, now, vec, true, true);
        }
        if (actual_target->is_blocked() || actual_target->get_active_baton() != true_target) {
            return popBatonAndReturnToCaller(actual_target, true_target, SchedReason::BLOCKED, now, 0, true, false);
        }

        rearmLapicTimerFromCartesianRoot();
        return actual_target;
    }

    if (!rb->is_dispatch_ready()) return nullptr;
    if (!actual_target || actual_target->is_dead()) return nullptr;

    rb->caller_baton = nullptr;
    rb->state = BatonState::RUNNING;
    cartesianPush(cartesian_root, nullptr, rb);
    running_baton = rb;

    if (actual_target->pending_fault_vector != 0) {
        std::uint8_t vec = 0;
        if (terminate_thread_on_pending_fault(actual_target, rb, true, vec)) {
            DispatchDecision dec = resolvePostDestructionDecision(takePendingDestructionDecision());
            if (g_current_irq_baton == nullptr && cartesian_root) {
                rearmLapicTimerFromCartesianRoot();
            }
            return dec.next;
        }
        return popBatonAndReturnToCaller(actual_target, rb, SchedReason::FAULT, now, vec, true, true);
    }

    rearmLapicTimerFromCartesianRoot();
    return actual_target;
}

DispatchDecision Scheduler::tick() {
    Thread* prev = getCurrentThread();
    if (!prev) {
        return {nullptr, DispatchMode::Normal};
    }

    std::uint64_t now = oz::x86_64::rdtsc();

    if (g_current_irq_baton != nullptr) {
        return perform_irq_timeout_unwind(g_current_irq_baton);
    }

    if (cartesian_root) {
        if (cartesian_root->is_infinite || oz::x86_64::getLAPICCurrentCount() != 0) {
            return {prev, DispatchMode::Normal};
        }

        std::uint64_t elapsed_us = chargeActiveChain(prev, now);
        Baton* expired = cartesian_root;

        if (expired == running_baton) {
            cartesianPopLeaf(cartesian_root, expired);
            expired->state = BatonState::IDLE;
            expired->remaining = 0;

            prev->state = (prev->pml4_phys.get() == 0) ? ThreadState::Unconfigured : ThreadState::Runnable;

            Baton* caller_b = expired->caller_baton;
            expired->caller_baton = nullptr;
            Thread* next = unwindToValidCaller(caller_b, SchedReason::TIMEOUT, elapsed_us);
            return {next, DispatchMode::Normal};
        } else {
            expired->sub_min_baton = expired->cartesian_right;
            expired->tail_baton = running_baton;

            cartesianSplitAt(cartesian_root, expired, 0);
            expired->state = BatonState::WAIT_START;
            expired->remaining = 0;

            prev->state = (prev->pml4_phys.get() == 0) ? ThreadState::Unconfigured : ThreadState::Runnable;

            Baton* caller_b = expired->caller_baton;
            expired->caller_baton = nullptr;
            Thread* next = unwindToValidCaller(caller_b, SchedReason::TIMEOUT, elapsed_us);
            return {next, DispatchMode::Normal};
        }
    }

    return {prev, DispatchMode::Normal};
}

} // namespace oz
