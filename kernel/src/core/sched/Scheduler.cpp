#include "core/sched/Scheduler.hpp"
#include "core/sched/CpuLocal.hpp"
#include "core/sched/Thread.hpp"
#include "core/sched/CartesianTree.hpp"
#include "core/ipc/IpcPayload.hpp"
#include "hardware/x86_64.hpp"
#include "utils/utils.hpp"

namespace oz {

void SchedDomain::push_leaf(SchedNode* caller_s, SchedNode* child) {
    if (!child) return;
    child->caller_sched  = caller_s;
    child->callee_sched  = nullptr;
    child->tail_sched    = nullptr;
    child->sub_min_sched = nullptr;
    if (caller_s) {
        caller_s->callee_sched = child;
        caller_s->state        = SchedNodeState::WAIT_RETURN;
        child->owner_domain    = nullptr;
    } else {
        child->owner_domain = this;
    }
    child->state = SchedNodeState::RUNNING;
    cartesianPush(cartesian_root, caller_s, child);
    running_sched = child;
}

RefPtr<SchedNode> SchedDomain::pop_leaf(SchedNode* leaf) {
    if (!leaf) return {};
    RefPtr<SchedNode> leaf_pin = ref_from_this(leaf);
    cartesianPopLeaf(cartesian_root, leaf);
    SchedNode* caller_s = leaf->caller_sched;
    RefPtr<SchedNode> caller_pin = caller_s ? ref_from_this(caller_s) : RefPtr<SchedNode>{};
    if (running_sched == leaf) {
        running_sched = caller_s;
    }
    if (caller_s) {
        caller_s->detach_callee_link();
    }
    leaf->detach_chain_links_to_wait_start();
    return caller_pin;
}

void Scheduler::rearmLapicTimerFromCartesianRoot() {
    SchedNode* root = currentDomain()->cartesian_root;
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

std::uint64_t Scheduler::computeElapsedUs(
    std::uint64_t fractional_tsc,
    std::uint64_t delta_tsc,
    std::uint64_t* out_remainder)
{
    std::uint64_t tsc_per_us = oz::x86_64::getTSCTicksPerUs();
    if (tsc_per_us == 0) tsc_per_us = 1;

    const std::uint64_t total_tsc = fractional_tsc + delta_tsc;
    if (out_remainder) {
        *out_remainder = total_tsc % tsc_per_us;
    }
    return total_tsc / tsc_per_us;
}

std::uint64_t Scheduler::chargeAndPause(Thread* cur, std::uint64_t now) {
    SchedDomain* dom = currentDomain();
    std::uint64_t elapsed_us = 0;
    if (cur && cur->last_switched_in != 0 && now >= cur->last_switched_in) {
        std::uint64_t delta_tsc = now - cur->last_switched_in;
        elapsed_us = computeElapsedUs(
            dom->fractional_tsc, delta_tsc, &dom->fractional_tsc);

        cur->total_cpu_tsc += delta_tsc;
    }
    if (cur) {
        cur->last_switched_in = 0;
    }
    if (dom->cartesian_root && elapsed_us > 0) {
        dom->cartesian_root->lazy_delta += elapsed_us;
    }
    return elapsed_us;
}

DispatchDecision Scheduler::pushIrqDomain(
    IRQHandler* irq,
    Thread* current,
    SchedNode* target_sched,
    std::uint64_t now)
{
    if (!irq || !target_sched) {
        return {current};
    }
    if (irq->is_domain_active()) {
        kernel_panic("pushIrqDomain: IRQ domain already active");
    }

    if (current != nullptr) {
        (void)chargeAndPause(current, now);
    }

    SchedDomain* dom = &irq->domain;
    dom->reset_runtime_state();
    dom->prev_domain = currentDomain();
    dom->root_sched = &irq->virtual_sched;
    dom->owner_irq = irq;
    dom->owner_cpu_id = get_cpu_local().cpu_id;
    currentDomain() = dom;

    SchedNode* v_irq = &irq->virtual_sched;
    if (!target_sched->caller_cslot.is_null()) {
        kernel_panic("pushIrqDomain: target_sched caller_cslot is bound");
    }
    if (!v_irq->callee_cslot.is_null() || !v_irq->caller_cslot.is_null()) {
        kernel_panic("pushIrqDomain: virtual_sched has bound delegation cslot");
    }
    const std::uint64_t cum_rem = v_irq->remaining_us;
    const std::uint64_t per_lim = irq->per_irq_limit_us;
    const std::uint64_t effective_limit =
        (per_lim > 0 && per_lim < cum_rem) ? per_lim : cum_rem;

    dom->push_leaf(nullptr, v_irq);
    target_sched->set_remaining_time(effective_limit);

    if (target_sched->is_frozen_root()) {
        spliceFrozenSubchain(v_irq, target_sched);
        return resolveCurrentDispatch(nullptr, nullptr, {});
    }

    dom->push_leaf(v_irq, target_sched);
    rearmLapicTimerFromCartesianRoot();
    return {target_sched->get_effective_thread()};
}

static void complete_irq_domain_exit(IRQHandler* irq, SchedNode* notify_s) {
    if (!irq) return;
    if (irq->virtual_sched.remaining_us == 0) {
        irq->virtual_sched.signal_bound_notif();
    }
    if (notify_s && notify_s->dispatch_state() == SchedNodeDispatchState::Ready) {
        notify_s->signal_bound_notif();
    }
}

void Scheduler::detachIrqDomainNodes(SchedDomain* dom, SchedNode*& notify_s) {
    IRQHandler* irq = dom->owner_irq;
    SchedNode* v_irq = &irq->virtual_sched;

    if (SchedNode* unlinked = irq->unlink_irq_callee()) {
        if (!notify_s) {
            notify_s = unlinked;
        }
    }
    if (v_irq->is_in_chain()) {
        (void)dom->pop_leaf(v_irq);
    } else {
        v_irq->reset_to_wait_start(/*clear_remaining=*/false);
    }
}

Thread* Scheduler::finishAndPopIrqDomain(SchedDomain* dom, SchedNode* notify_s) {
    if (!dom || !dom->owner_irq) {
        return nullptr;
    }
    IRQHandler* irq = dom->owner_irq;

    detachIrqDomainNodes(dom, notify_s);

    currentDomain() = dom->prev_domain ? dom->prev_domain : &baseDomain();
    dom->reset_runtime_state();

    complete_irq_domain_exit(irq, notify_s);

    return resolveCurrentDispatch(nullptr, nullptr, {}).next;
}

void Scheduler::finishPausedIrqDomain(SchedDomain* dom, SchedNode* notify_s) {
    if (!dom || !dom->owner_irq) {
        return;
    }
    IRQHandler* irq = dom->owner_irq;

    detachIrqDomainNodes(dom, notify_s);
    unlinkPausedDomain(dom);

    complete_irq_domain_exit(irq, notify_s);
}

Thread* Scheduler::unwindDomain(
    SchedDomain* dom,
    SchedNode* caller_s,
    UnwindReason reason,
    SchedNode* unwound_callee)
{
    if (!dom) {
        return nullptr;
    }
    (void)reason;
    const bool is_current = (dom == currentDomain());
    RefPtr<SchedNode> cur_caller = caller_s ? ref_from_this(caller_s) : RefPtr<SchedNode>{};
    RefPtr<SchedNode> notify_pin = unwound_callee ? ref_from_this(unwound_callee) : RefPtr<SchedNode>{};
    while (cur_caller != nullptr) {
        if (dom->owner_irq != nullptr && cur_caller.get() == dom->root_sched) {
            if (is_current) {
                return finishAndPopIrqDomain(dom, notify_pin.get());
            }
            finishPausedIrqDomain(dom, notify_pin.get());
            return nullptr;
        }
        if (dom->owner_irq == nullptr && cur_caller->is_virtual_root) {
            (void)dom->pop_leaf(cur_caller.get());
            cur_caller.reset();
            break;
        }

        cur_caller->callee_sched = nullptr;
        cur_caller->state = SchedNodeState::RUNNING;
        cartesianPushDownPathTo(cur_caller.get());
        dom->running_sched = cur_caller.get();
        cur_caller->signal_bound_notif();

        Thread* c = cur_caller->get_effective_thread();
        if (!cur_caller->has_remaining_time()) {
            notify_pin = cur_caller;
            cur_caller = dom->pop_leaf(cur_caller.get());
            continue;
        }
        const ThreadState c_state = c ? c->load_state_acquire() : ThreadState::Runnable;
        const SchedNode* c_active = c ? c->get_active_sched() : nullptr;
        if (c && c_state == ThreadState::Runnable && c_active == cur_caller.get()) {
            if (is_current) {
                rearmLapicTimerFromCartesianRoot();
                return c;
            }
            return nullptr;
        }

        // Unwind past invalid parent SchedNode
        if (c && !Thread::is_blocked_state(c_state) && c_active == cur_caller.get()) {
            kernel_panic("Scheduler: non-dispatchable thread is not blocked");
        }

        notify_pin = cur_caller;
        cur_caller = dom->pop_leaf(cur_caller.get());
    }

    dom->running_sched = nullptr;
    if (dom->owner_irq != nullptr) {
        if (is_current) {
            return finishAndPopIrqDomain(dom, notify_pin.get());
        }
        finishPausedIrqDomain(dom, notify_pin.get());
        return nullptr;
    }
    dom->fractional_tsc = 0;
    if (is_current) {
        oz::x86_64::stopLAPICTimer();
    }
    return nullptr;
}

LeafSchedNodeKind Scheduler::classifyLeafSchedNode(SchedNode* node) const {
    if (!node) {
        return LeafSchedNodeKind::NotLeaf;
    }
    SchedNodeChainLocation loc = locate_sched_node_chain(node);
    if (loc.domain != nullptr && loc.domain == currentDomain() && loc.domain->running_sched == node) {
        return LeafSchedNodeKind::CurrentDomainRunning;
    }
    if (loc.domain != nullptr && loc.domain != currentDomain() && loc.domain->running_sched == node) {
        return LeafSchedNodeKind::PausedDomainRunning;
    }
    if (loc.frozen_root != nullptr && loc.frozen_root != node && loc.frozen_root->tail_sched == node) {
        return LeafSchedNodeKind::FrozenTail;
    }
    return LeafSchedNodeKind::NotLeaf;
}

LeafDetachResult Scheduler::detachAndUnwindLeafSchedNode(
    SchedNode* node,
    Thread* fallback_charge_thread,
    UnwindReason reason,
    std::uint64_t now,
    bool set_pending_decision)
{
    if (!node) {
        return {};
    }
    SchedNodeChainLocation loc = locate_sched_node_chain(node);
    if (loc.domain != nullptr && loc.domain == currentDomain() && loc.domain->running_sched == node) {
        CpuLocal& cpu = get_cpu_local();
        Thread* charge_t = (cpu.current_thread && cpu.current_thread->last_switched_in != 0)
                               ? cpu.current_thread
                               : fallback_charge_thread;
        (void)chargeAndPause(charge_t, now);
        RefPtr<SchedNode> caller_s = loc.domain->pop_leaf(node);
        Thread* next = unwindDomain(loc.domain, caller_s.get(), reason);
        if (set_pending_decision) {
            setPendingDestructionDecision({next});
        }
        return {LeafDetachStatus::UnwoundCurrentDomain, next};
    }
    if (loc.domain != nullptr && loc.domain != currentDomain() && loc.domain->running_sched == node) {
        RefPtr<SchedNode> caller_s = loc.domain->pop_leaf(node);
        unwindDomain(loc.domain, caller_s.get(), reason);
        return {LeafDetachStatus::UnwoundPausedDomain, nullptr};
    }
    if (loc.frozen_root != nullptr && loc.frozen_root != node && loc.frozen_root->tail_sched == node) {
        unwind_frozen_tail(loc.frozen_root, node);
        return {LeafDetachStatus::UnwoundFrozenTail, nullptr};
    }
    return {};
}

Thread* Scheduler::popSchedNodeAndReturnToCaller(
    Thread* current,
    SchedNode* node,
    UnwindReason reason,
    std::uint64_t now)
{
    (void)chargeAndPause(current, now);
    RefPtr<SchedNode> caller_s = currentDomain()->pop_leaf(node);
    return unwindDomain(currentDomain(), caller_s.get(), reason);
}

void Scheduler::unlinkPausedDomain(SchedDomain* d) {
    if (!d || d == &baseDomain()) return;
    SchedDomain* curr = currentDomain();
    while (curr && curr->prev_domain != d) {
        curr = curr->prev_domain;
    }
    if (curr) {
        curr->prev_domain = d->prev_domain;
    }
    d->reset_runtime_state();
}

DispatchDecision Scheduler::handleExpiredRoot(
    SchedDomain* dom, SchedNode* expired, Thread* prev_to_runnable)
{
    RefPtr<SchedNode> expired_pin = ref_from_this(expired);
    if (dom->owner_irq != nullptr && expired == dom->root_sched) {
        if (prev_to_runnable) {
            prev_to_runnable->state = ThreadState::Runnable;
        }
        SchedNode* s = dom->owner_irq->unlink_irq_callee();
        RefPtr<SchedNode> s_pin = s ? ref_from_this(s) : RefPtr<SchedNode>{};
        expired->remaining_us = 0;
        (void)dom->pop_leaf(expired);
        return {finishAndPopIrqDomain(dom, s_pin.get())};
    }
    if (expired == dom->running_sched) {
        expired->remaining_us = 0;
        RefPtr<SchedNode> caller_s = dom->pop_leaf(expired);
        if (prev_to_runnable) {
            prev_to_runnable->state = ThreadState::Runnable;
        }
        return {unwindDomain(dom, caller_s.get(), UnwindReason::Timeout, expired)};
    }
    expired->sub_min_sched = cartesianSplitAt(dom->cartesian_root, expired, 0);
    expired->tail_sched = dom->running_sched;
    SchedNode* caller_s = expired->caller_sched;
    RefPtr<SchedNode> caller_pin = caller_s ? ref_from_this(caller_s) : RefPtr<SchedNode>{};
    if (caller_s == nullptr) {
        expired->owner_domain = nullptr;
    }
    expired->state = SchedNodeState::WAIT_START;
    expired->remaining_us = 0;
    expired->caller_sched = nullptr;
    if (prev_to_runnable) {
        prev_to_runnable->state = ThreadState::Runnable;
    }
    if (caller_s) {
        caller_s->detach_callee_link();
    }
    return {unwindDomain(dom, caller_pin.get(), UnwindReason::Timeout, expired)};
}

DispatchDecision Scheduler::resolveCurrentDispatch(
    Thread* prev_cur, SchedNode* prev_sched, DispatchDecision pending) {
    SchedDomain* dom = currentDomain();
    CpuLocal& cpu = get_cpu_local();

    if (pending.next == nullptr &&
        prev_cur != nullptr && cpu.current_thread == prev_cur &&
        dom->running_sched != nullptr && dom->running_sched == prev_sched &&
        dom->running_sched->get_effective_thread() == prev_cur &&
        prev_cur->is_dispatchable() && prev_cur->get_active_sched() == prev_sched) {
        return {prev_cur};
    }

    Thread* cand = pending.next;
    if (cand && cand->is_dispatchable() &&
        dom->running_sched != nullptr &&
        dom->running_sched == cand->get_active_sched() &&
        dom->running_sched->get_effective_thread() == cand &&
        (!dom->cartesian_root || dom->cartesian_root->has_remaining_time())) {
        rearmLapicTimerFromCartesianRoot();
        return pending;
    }

    if (dom->running_sched) {
        SchedNode* rb = dom->running_sched;
        if (cpu.current_thread && cpu.current_thread->last_switched_in != 0) {
            (void)chargeAndPause(cpu.current_thread, oz::x86_64::rdtsc());
        }
        if (dom->cartesian_root && !dom->cartesian_root->has_remaining_time()) {
            return handleExpiredRoot(dom, dom->cartesian_root, nullptr);
        }

        Thread* rb_t = rb->get_effective_thread();
        const ThreadState rb_state = rb_t ? rb_t->load_state_acquire() : ThreadState::Runnable;
        const SchedNode* rb_active = rb_t ? rb_t->get_active_sched() : nullptr;
        if (rb_t && rb_state == ThreadState::Runnable && rb_active == rb) {
            rearmLapicTimerFromCartesianRoot();
            return {rb_t};
        }
        RefPtr<SchedNode> rb_pin = ref_from_this(rb);
        RefPtr<SchedNode> caller_s = dom->pop_leaf(rb);
        UnwindReason reason = UnwindReason::Orphaned;
        if (!rb_t) {
            reason = UnwindReason::Orphaned;
        } else if (Thread::is_blocked_state(rb_state) || rb_active != rb) {
            reason = UnwindReason::Blocked;
        } else {
            kernel_panic("Scheduler: non-dispatchable thread is not blocked");
        }
        return {unwindDomain(dom, caller_s.get(), reason, rb)};
    }

    if (dom->owner_irq != nullptr) {
        return {finishAndPopIrqDomain(dom, nullptr)};
    }
    dom->fractional_tsc = 0;
    oz::x86_64::stopLAPICTimer();
    return {nullptr};
}

SchedNode* Scheduler::spliceFrozenSubchain(SchedNode* caller_s, SchedNode* frozen_root) {
    SchedDomain* dom = currentDomain();
    SchedNode* true_target = frozen_root->tail_sched ? frozen_root->tail_sched : frozen_root;

    frozen_root->caller_sched = caller_s;
    if (caller_s) {
        caller_s->callee_sched = frozen_root;
        caller_s->state = SchedNodeState::WAIT_RETURN;
        frozen_root->owner_domain = nullptr;
    } else {
        frozen_root->owner_domain = dom;
    }

    frozen_root->state = SchedNodeState::WAIT_RETURN;
    true_target->state = SchedNodeState::RUNNING;

    cartesianPush(dom->cartesian_root, caller_s, frozen_root);
    dom->cartesian_root = cartesianZipMerge(dom->cartesian_root, frozen_root->sub_min_sched);
    frozen_root->sub_min_sched = nullptr;
    frozen_root->tail_sched = nullptr;

    if (true_target != frozen_root) {
        cartesianPushDownPathTo(true_target);
    }

    dom->running_sched = true_target;
    return true_target;
}

Thread* Scheduler::prepareBaseDomainResume(CpuLocal& cpu, SchedNode* rb) {
    if (!rb || !rb->has_remaining_time()) return nullptr;
    if (rb->state != SchedNodeState::WAIT_START) return nullptr;

    SchedDomain* dom = &cpu.sched.base_domain;
    cpu.sched.current_domain = dom;
    SchedNode* v_base = cpu.virtual_base_sched;
    if (!v_base) {
        return nullptr;
    }
    if (v_base->state != SchedNodeState::WAIT_START) {
        v_base->reset_to_wait_start(/*clear_remaining=*/false);
    }
    dom->push_leaf(nullptr, v_base);

    if (rb->is_frozen_root()) {
        spliceFrozenSubchain(v_base, rb);
        return resolveCurrentDispatch(nullptr, nullptr, {}).next;
    }

    Thread* actual_target = rb->get_effective_thread();
    if (!rb->is_dispatch_ready() || !actual_target) {
        (void)dom->pop_leaf(v_base);
        return nullptr;
    }

    dom->push_leaf(v_base, rb);
    rearmLapicTimerFromCartesianRoot();
    return actual_target;
}

Thread* Scheduler::prepareRootSchedNodeResume(SchedNode* rb) {
    return prepareBaseDomainResume(get_cpu_local(), rb);
}

DispatchDecision Scheduler::tick() {
    Thread* prev = getCurrentThread();
    if (!prev) {
        return {nullptr};
    }

    SchedDomain* dom = currentDomain();
    std::uint64_t now = oz::x86_64::rdtsc();

    if (dom->cartesian_root) {
        if (dom->cartesian_root->is_infinite || oz::x86_64::getLAPICCurrentCount() != 0) {
            return {prev};
        }

        (void)chargeAndPause(prev, now);
        return handleExpiredRoot(dom, dom->cartesian_root, prev);
    }

    return {prev};
}

} // namespace oz
