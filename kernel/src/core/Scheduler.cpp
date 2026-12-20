#include "core/Scheduler.hpp"
#include "core/CpuLocal.hpp"
#include "core/Thread.hpp"
#include "core/CartesianTree.hpp"
#include "core/CapOperations.hpp"
#include "core/syscall/SyscallCommon.hpp"
#include "hardware/x86_64.hpp"
#include "utils/utils.hpp"

namespace oz {

void BatonDomain::push_leaf(Baton* caller_b, Baton* child) {
    if (!child) return;
    child->caller_baton  = caller_b;
    child->callee_baton  = nullptr;
    child->tail_baton    = nullptr;
    child->sub_min_baton = nullptr;
    if (caller_b) {
        caller_b->clear_last_unwind();
        caller_b->callee_baton = child;
        caller_b->state        = BatonState::WAIT_RETURN;
        child->owner_domain    = nullptr;
    } else {
        child->owner_domain = this;
    }
    child->state = BatonState::RUNNING;
    cartesianPush(cartesian_root, caller_b, child);
    running_baton = child;
}

Baton* BatonDomain::pop_leaf(Baton* leaf, bool orphan_thread) {
    if (!leaf) return nullptr;
    cartesianPopLeaf(cartesian_root, leaf);
    Baton* caller_b = leaf->caller_baton;
    leaf->detach_chain_links_to_idle();
    if (orphan_thread) {
        leaf->thread = nullptr;
    }
    if (running_baton == leaf) {
        running_baton = caller_b;
    }
    return caller_b;
}

void Scheduler::rearmLapicTimerFromCartesianRoot() {
    Baton* root = current_domain->cartesian_root;
    if (root && !root->is_infinite) {
        std::uint64_t eff = root->get_effective_remaining();
        if (eff == 0) {
            oz::x86_64::setLAPICRemainingTicks(1, oz::x86_64::APIC_TIMER_VECTOR);
        } else {
            oz::x86_64::setLAPICOneShot(eff, oz::x86_64::APIC_TIMER_VECTOR);
        }
    } else {
        oz::x86_64::stopLAPICTimer();
    }
}

std::uint64_t Scheduler::chargeAndPause(Thread* cur, std::uint64_t now) {
    std::uint64_t elapsed_us = 0;
    if (cur && cur->last_switched_in != 0 && now >= cur->last_switched_in) {
        std::uint64_t delta_tsc = now - cur->last_switched_in;
        std::uint64_t tsc_per_us = oz::x86_64::getTSCTicksPerUs();
        if (tsc_per_us == 0) tsc_per_us = 1;

        std::uint64_t total_tsc = current_domain->fractional_tsc + delta_tsc;
        elapsed_us = total_tsc / tsc_per_us;
        current_domain->fractional_tsc = total_tsc % tsc_per_us;

        cur->total_cpu_tsc += delta_tsc;
    }
    if (cur) {
        cur->last_switched_in = 0;
    }
    if (current_domain->cartesian_root && elapsed_us > 0) {
        current_domain->cartesian_root->lazy_delta += elapsed_us;
    }
    return elapsed_us;
}

DispatchDecision Scheduler::pushIrqDomain(
    IRQHandler* irq,
    Thread* current,
    Thread* handler_thread,
    std::uint64_t now)
{
    if (!irq || !handler_thread) {
        return {current};
    }
    if (irq->is_domain_active()) {
        kernel_panic("pushIrqDomain: IRQ domain already active");
    }

    if (current != nullptr) {
        chargeAndPause(current, now);
    }

    BatonDomain* dom = &irq->domain;
    dom->reset_runtime_state();
    dom->prev_domain = current_domain;
    dom->root_baton = &irq->virtual_baton;
    dom->owner_irq = irq;
    current_domain = dom;

    Baton* v_irq = &irq->virtual_baton;
    v_irq->thread = handler_thread;
    dom->push_leaf(nullptr, v_irq);

    irq->virtual_root.virtual_irq_owner = irq;
    irq->virtual_root.own_baton = v_irq;
    irq->virtual_root.call_root = &irq->virtual_root;
    irq->virtual_root.call_prev = nullptr;
    irq->virtual_root.call_next = handler_thread;

    handler_thread->call_prev = &irq->virtual_root;
    handler_thread->call_next = nullptr;
    handler_thread->call_root = &irq->virtual_root;

    rearmLapicTimerFromCartesianRoot();
    handler_thread->state = ThreadState::Runnable;
    set_ipc_message_result(handler_thread, 0, irq->vector, IpcPayload(irq->vector));
    return {handler_thread};
}

void Scheduler::popIrqDomainOnReply(Baton* v_irq) {
    BatonDomain* dom = current_domain;
    if (v_irq) {
        dom->pop_leaf(v_irq, /*orphan_thread=*/true);
    }
    current_domain = dom->prev_domain ? dom->prev_domain : &base_domain;
    dom->reset_runtime_state();
}

void Scheduler::detachIrqRootSubchain(BatonDomain* dom, SchedReason reason, std::uint64_t detail_rdx) {
    if (!dom) return;
    Baton* v_irq = dom->root_baton;
    if (!v_irq) return;

    // 1. General leftmost-node removal of V_IRQ from dom->cartesian_root
    cartesianPushDownPathTo(v_irq);
    Baton* r = v_irq->cartesian_right;
    Baton* p = v_irq->cartesian_parent;
    if (p) {
        if (p->cartesian_left == v_irq) {
            p->cartesian_left = r;
        } else if (p->cartesian_right == v_irq) {
            p->cartesian_right = r;
        }
    } else {
        dom->cartesian_root = r;
    }
    if (r) {
        r->cartesian_parent = p;
    }
    v_irq->resetCartesian();
    Baton* sub_root = dom->cartesian_root;
    dom->cartesian_root = nullptr;

    // 2. Capture child and tail before unlinking
    Baton* child = v_irq->callee_baton;
    Baton* tail = dom->running_baton;

    // 3. Deliver switch result to V_IRQ's current handler thread if waiting in BatonOp::Switch
    v_irq->record_unwind(reason, detail_rdx);
    Thread* h_t = v_irq->thread;
    if (h_t && !h_t->is_in_fault_ipc()) {
        set_baton_switch_result(h_t, reason, detail_rdx);
    }

    // 4. Sever parent-child baton link
    if (child) {
        child->caller_baton = nullptr;
    }
    v_irq->callee_baton = nullptr;

    // 5. Detach child (single IDLE baton or multi-node WAIT_START frozen subchain)
    if (child) {
        if (child == tail) {
            cartesianPushDownPathTo(child);
            child->detach_chain_links_to_idle();
            if (child->dispatch_state() == BatonDispatchState::Ready) {
                child->signal_bound_notif();
            }
        } else {
            cartesianPushDownPathTo(child);
            Baton* cr = child->cartesian_right;
            Baton* cp = child->cartesian_parent;
            if (cp) {
                if (cp->cartesian_left == child) {
                    cp->cartesian_left = cr;
                } else if (cp->cartesian_right == child) {
                    cp->cartesian_right = cr;
                }
            } else {
                sub_root = cr;
            }
            if (cr) {
                cr->cartesian_parent = cp;
            }
            child->resetCartesian();
            child->owner_domain = nullptr;
            child->sub_min_baton = sub_root;
            child->tail_baton = tail;
            child->state = BatonState::WAIT_START;
            if (child->dispatch_state() == BatonDispatchState::Ready) {
                child->signal_bound_notif();
            }
        }
    }

    // 6. Reset V_IRQ and clear domain running_baton
    if (reason == SchedReason::TIMEOUT) {
        v_irq->remaining = 0;
    }
    v_irq->reset_to_idle(/*clear_budget=*/false);
    dom->running_baton = nullptr;
}

static void complete_irq_domain_exit(IRQHandler* irq, Baton* v_irq) {
    if (v_irq->remaining == 0) {
        irq->mask();
        cdt_revoke_children(&irq->ep_cap_root);
        irq->notifyBudgetExhausted();
    } else if (irq->isRegistered() &&
               irq->inflight_handler == nullptr &&
               irq->ep_cap_root.first_child() != nullptr &&
               irq->irq_endpoint.is_server_alive()) {
        irq->unmask();
        if (irq->hasPending() && irq->irq_endpoint.has_recv_waiters()) {
            irq->clearPending();
            oz::x86_64::sendLAPICIPI(irq->vector);
        }
    }
}

void Scheduler::teardownIrqDomainState(BatonDomain* dom, bool is_timeout) {
    IRQHandler* irq = dom->owner_irq;
    Baton* v_irq = &irq->virtual_baton;

    if (irq->virtual_root.call_next != nullptr) {
        cut_call_chain_after(&irq->virtual_root, nullptr);
    }
    if (is_timeout) {
        v_irq->remaining = 0;
    }
    v_irq->reset_to_idle(/*clear_budget=*/false);
}

Thread* Scheduler::finishAndPopIrqDomain(BatonDomain* dom, bool is_timeout) {
    if (!dom || !dom->owner_irq) {
        return nullptr;
    }
    IRQHandler* irq = dom->owner_irq;
    Baton* v_irq = &irq->virtual_baton;

    teardownIrqDomainState(dom, is_timeout);

    current_domain = dom->prev_domain ? dom->prev_domain : &base_domain;
    dom->reset_runtime_state();

    complete_irq_domain_exit(irq, v_irq);

    return resolveCurrentDispatch(nullptr, nullptr, {}).next;
}

Thread* Scheduler::unwindDomain(
    BatonDomain* dom,
    Baton* caller_b,
    SchedReason reason,
    std::uint64_t detail_rdx)
{
    if (!dom) {
        return nullptr;
    }
    const bool is_current = (dom == current_domain);
    while (caller_b != nullptr) {
        caller_b->record_unwind(reason, detail_rdx);
        caller_b->callee_baton = nullptr;
        caller_b->state = BatonState::RUNNING;
        cartesianPushDownPathTo(caller_b);
        dom->running_baton = caller_b;

        Thread* c = caller_b->thread;
        if (!caller_b->has_budget()) {
            if (c && c->is_dispatchable()) {
                set_baton_switch_result(c, reason, detail_rdx);
            }
            caller_b = dom->pop_leaf(caller_b, /*orphan_thread=*/false);
            reason = SchedReason::TIMEOUT;
            detail_rdx = 0;
            continue;
        }
        if (c && c->is_dispatchable()) {
            set_baton_switch_result(c, reason, detail_rdx);
            if (is_current) {
                rearmLapicTimerFromCartesianRoot();
                return c;
            }
            return nullptr;
        }

        // Unwind past invalid parent baton
        SchedReason next_reason = SchedReason::ORPHANED;
        if (!c) {
            next_reason = SchedReason::ORPHANED;
        } else if (c->is_blocked()) {
            next_reason = SchedReason::BLOCKED;
        } else {
            kernel_panic("Scheduler: non-dispatchable thread is not blocked");
        }

        caller_b = dom->pop_leaf(caller_b, /*orphan_thread=*/false);
        reason = next_reason;
        detail_rdx = 0;
    }

    dom->running_baton = nullptr;
    if (dom->owner_irq != nullptr) {
        if (is_current) {
            return finishAndPopIrqDomain(dom, reason == SchedReason::TIMEOUT);
        }
        IRQHandler* irq = dom->owner_irq;
        Baton* v_irq = &irq->virtual_baton;
        teardownIrqDomainState(dom, reason == SchedReason::TIMEOUT);
        unlinkPausedDomain(dom);
        complete_irq_domain_exit(irq, v_irq);
        return nullptr;
    }
    dom->fractional_tsc = 0;
    if (is_current) {
        oz::x86_64::stopLAPICTimer();
    }
    return nullptr;
}

LeafBatonKind Scheduler::classifyLeafBaton(Baton* b) const {
    if (!b) {
        return LeafBatonKind::NotLeaf;
    }
    BatonChainLocation loc = locate_baton_chain(b);
    if (loc.domain != nullptr && loc.domain == current_domain && loc.domain->running_baton == b) {
        return LeafBatonKind::CurrentDomainRunning;
    }
    if (loc.domain != nullptr && loc.domain != current_domain && loc.domain->running_baton == b) {
        return LeafBatonKind::PausedDomainRunning;
    }
    if (loc.frozen_root != nullptr && loc.frozen_root != b && loc.frozen_root->tail_baton == b) {
        return LeafBatonKind::FrozenTail;
    }
    return LeafBatonKind::NotLeaf;
}

LeafDetachResult Scheduler::detachAndUnwindLeafBaton(
    Baton* b,
    Thread* fallback_charge_thread,
    SchedReason reason,
    std::uint64_t now,
    bool orphan_thread,
    bool set_pending_decision)
{
    if (!b) {
        return {};
    }
    BatonChainLocation loc = locate_baton_chain(b);
    if (loc.domain != nullptr && loc.domain == current_domain && loc.domain->running_baton == b) {
        CpuLocal& cpu = get_cpu_local();
        Thread* charge_t = (cpu.current_thread && cpu.current_thread->last_switched_in != 0)
                               ? cpu.current_thread
                               : fallback_charge_thread;
        std::uint64_t consumed_us = chargeAndPause(charge_t, now);
        Baton* caller_b = loc.domain->pop_leaf(b, orphan_thread);
        Thread* next = unwindDomain(loc.domain, caller_b, reason, consumed_us);
        if (set_pending_decision) {
            pending_destruction_decision = {next};
        }
        return {LeafDetachStatus::UnwoundCurrentDomain, next};
    }
    if (loc.domain != nullptr && loc.domain != current_domain && loc.domain->running_baton == b) {
        Baton* caller_b = loc.domain->pop_leaf(b, orphan_thread);
        unwindDomain(loc.domain, caller_b, reason, 0);
        return {LeafDetachStatus::UnwoundPausedDomain, nullptr};
    }
    if (loc.frozen_root != nullptr && loc.frozen_root != b && loc.frozen_root->tail_baton == b) {
        unwind_frozen_tail(loc.frozen_root, b, reason, 0);
        b->detach_chain_links_to_idle();
        if (orphan_thread) {
            b->thread = nullptr;
        }
        return {LeafDetachStatus::UnwoundFrozenTail, nullptr};
    }
    return {};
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
    std::uint64_t consumed_us = chargeAndPause(current, now);
    Baton* caller_b = current_domain->pop_leaf(b, orphan_baton);
    std::uint64_t detail = use_override_detail ? override_detail_rdx : consumed_us;
    return unwindDomain(current_domain, caller_b, reason, detail);
}

void Scheduler::unlinkPausedDomain(BatonDomain* d) {
    if (!d || d == &base_domain) return;
    BatonDomain* curr = current_domain;
    while (curr && curr->prev_domain != d) {
        curr = curr->prev_domain;
    }
    if (curr) {
        curr->prev_domain = d->prev_domain;
    }
    d->reset_runtime_state();
}

DispatchDecision Scheduler::resolveCurrentDispatch(
    Thread* prev_cur, Baton* prev_baton, DispatchDecision pending) {
    BatonDomain* dom = current_domain;
    CpuLocal& cpu = get_cpu_local();

    if (pending.next == nullptr &&
        prev_cur != nullptr && cpu.current_thread == prev_cur &&
        dom->running_baton != nullptr && dom->running_baton == prev_baton &&
        dom->running_baton->thread == prev_cur &&
        prev_cur->is_dispatchable() && prev_cur->get_active_baton() == prev_baton) {
        return {prev_cur};
    }

    Thread* cand = pending.next;
    if (cand && cand->is_dispatchable() &&
        dom->running_baton != nullptr &&
        dom->running_baton == cand->get_active_baton() &&
        dom->running_baton->thread == cand) {
        rearmLapicTimerFromCartesianRoot();
        return pending;
    }

    if (dom->running_baton) {
        Baton* rb = dom->running_baton;
        Thread* rb_t = rb->thread;
        if (rb_t && rb_t->is_dispatchable() && rb_t->get_active_baton() == rb) {
            rearmLapicTimerFromCartesianRoot();
            return {rb_t};
        }
        std::uint64_t now = oz::x86_64::rdtsc();
        std::uint64_t consumed_us = 0;
        if (cpu.current_thread && cpu.current_thread->last_switched_in != 0) {
            consumed_us = chargeAndPause(cpu.current_thread, now);
        }
        Baton* caller_b = dom->pop_leaf(rb, /*orphan_thread=*/false);
        SchedReason reason = SchedReason::ORPHANED;
        if (!rb_t) {
            reason = SchedReason::ORPHANED;
        } else if (rb_t->is_blocked() || rb_t->get_active_baton() != rb) {
            reason = SchedReason::BLOCKED;
        } else {
            kernel_panic("Scheduler: non-dispatchable thread is not blocked");
        }
        return {unwindDomain(dom, caller_b, reason, consumed_us)};
    }

    if (dom->owner_irq != nullptr) {
        return {finishAndPopIrqDomain(dom, false)};
    }
    dom->fractional_tsc = 0;
    oz::x86_64::stopLAPICTimer();
    return {nullptr};
}

Baton* Scheduler::spliceFrozenSubchain(Baton* caller_b, Baton* frozen_root) {
    BatonDomain* dom = current_domain;
    Baton* true_target = frozen_root->tail_baton ? frozen_root->tail_baton : frozen_root;

    frozen_root->caller_baton = caller_b;
    if (caller_b) {
        caller_b->clear_last_unwind();
        caller_b->callee_baton = frozen_root;
        caller_b->state = BatonState::WAIT_RETURN;
        frozen_root->owner_domain = nullptr;
    } else {
        frozen_root->owner_domain = dom;
    }

    frozen_root->state = BatonState::WAIT_RETURN;
    true_target->state = BatonState::RUNNING;

    cartesianPush(dom->cartesian_root, caller_b, frozen_root);
    dom->cartesian_root = cartesianZipMerge(dom->cartesian_root, frozen_root->sub_min_baton);
    frozen_root->sub_min_baton = nullptr;
    frozen_root->tail_baton = nullptr;

    if (true_target != frozen_root) {
        cartesianPushDownPathTo(true_target);
    }

    dom->running_baton = true_target;
    return true_target;
}

Thread* Scheduler::prepareRootBatonResume(Baton* rb) {
    if (!rb || !rb->has_budget()) return nullptr;
    if (rb->state != BatonState::IDLE && rb->state != BatonState::WAIT_START) return nullptr;

    if (rb->state == BatonState::WAIT_START) {
        spliceFrozenSubchain(nullptr, rb);
        return resolveCurrentDispatch(nullptr, nullptr, {}).next;
    }

    Thread* actual_target = rb->thread;
    if (!rb->is_dispatch_ready()) return nullptr;
    if (!actual_target) return nullptr;

    BatonDomain* dom = current_domain;
    dom->push_leaf(nullptr, rb);

    rearmLapicTimerFromCartesianRoot();
    return actual_target;
}

DispatchDecision Scheduler::tick() {
    Thread* prev = getCurrentThread();
    if (!prev) {
        return {nullptr};
    }

    BatonDomain* dom = current_domain;
    std::uint64_t now = oz::x86_64::rdtsc();

    if (dom->cartesian_root) {
        if (dom->cartesian_root->is_infinite || oz::x86_64::getLAPICCurrentCount() != 0) {
            return {prev};
        }

        std::uint64_t elapsed_us = chargeAndPause(prev, now);
        Baton* expired = dom->cartesian_root;

        if (expired == dom->running_baton) {
            Baton* caller_b = dom->pop_leaf(expired, /*orphan_thread=*/false);
            expired->remaining = 0;

            prev->state = ThreadState::Runnable;

            Thread* next = unwindDomain(dom, caller_b, SchedReason::TIMEOUT, elapsed_us);
            return {next};
        } else if (dom->owner_irq != nullptr && expired == dom->root_baton) {
            prev->state = ThreadState::Runnable;
            detachIrqRootSubchain(dom, SchedReason::TIMEOUT, elapsed_us);
            Thread* next = unwindDomain(dom, nullptr, SchedReason::TIMEOUT, elapsed_us);
            return {next};
        } else {
            expired->sub_min_baton = cartesianSplitAt(dom->cartesian_root, expired, 0);
            expired->tail_baton = dom->running_baton;

            Baton* caller_b = expired->caller_baton;
            if (caller_b == nullptr) {
                expired->owner_domain = nullptr;
            }
            expired->state = BatonState::WAIT_START;
            expired->remaining = 0;
            expired->caller_baton = nullptr;

            prev->state = ThreadState::Runnable;

            Thread* next = unwindDomain(dom, caller_b, SchedReason::TIMEOUT, elapsed_us);
            return {next};
        }
    }

    return {prev};
}

} // namespace oz
