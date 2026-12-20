#include "core/Scheduler.hpp"
#include "core/CpuLocal.hpp"
#include "core/Thread.hpp"
#include "core/CartesianTree.hpp"
#include "core/CapOperations.hpp"
#include "core/syscall/SyscallCommon.hpp"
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
        caller_s->clear_last_unwind();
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

SchedNode* SchedDomain::pop_leaf(SchedNode* leaf, bool orphan_thread) {
    if (!leaf) return nullptr;
    cartesianPopLeaf(cartesian_root, leaf);
    SchedNode* caller_s = leaf->caller_sched;
    leaf->detach_chain_links_to_idle();
    if (orphan_thread) {
        leaf->thread = nullptr;
    }
    if (running_sched == leaf) {
        running_sched = caller_s;
    }
    return caller_s;
}

void Scheduler::rearmLapicTimerFromCartesianRoot() {
    SchedNode* root = current_domain->cartesian_root;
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

    SchedDomain* dom = &irq->domain;
    dom->reset_runtime_state();
    dom->prev_domain = current_domain;
    dom->root_sched = &irq->virtual_sched;
    dom->owner_irq = irq;
    current_domain = dom;

    SchedNode* v_irq = &irq->virtual_sched;
    v_irq->thread = handler_thread;
    dom->push_leaf(nullptr, v_irq);

    irq->virtual_root.virtual_irq_owner = irq;
    irq->virtual_root.own_sched = v_irq;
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

void Scheduler::popIrqDomainOnReply(SchedNode* v_irq) {
    SchedDomain* dom = current_domain;
    if (v_irq) {
        dom->pop_leaf(v_irq, /*orphan_thread=*/true);
    }
    current_domain = dom->prev_domain ? dom->prev_domain : &base_domain;
    dom->reset_runtime_state();
}

void Scheduler::detachIrqRootSubchain(SchedDomain* dom, SchedReason reason, std::uint64_t detail_rdx) {
    if (!dom) return;
    SchedNode* v_irq = dom->root_sched;
    if (!v_irq) return;

    // 1. General leftmost-node removal of V_IRQ from dom->cartesian_root
    cartesianPushDownPathTo(v_irq);
    SchedNode* r = v_irq->cartesian_right;
    SchedNode* p = v_irq->cartesian_parent;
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
    SchedNode* sub_root = dom->cartesian_root;
    dom->cartesian_root = nullptr;

    // 2. Capture child and tail before unlinking
    SchedNode* child = v_irq->callee_sched;
    SchedNode* tail = dom->running_sched;

    // 3. Deliver switch result to V_IRQ's current handler thread if waiting in SchedNodeOp::Switch
    v_irq->record_unwind(reason, detail_rdx);
    Thread* h_t = v_irq->thread;
    if (h_t && !h_t->is_in_fault_ipc()) {
        set_sched_node_switch_result(h_t, reason, detail_rdx);
    }

    // 4. Sever parent-child SchedNode link
    if (child) {
        child->caller_sched = nullptr;
    }
    v_irq->callee_sched = nullptr;

    // 5. Detach child (single IDLE SchedNode or multi-node WAIT_START frozen subchain)
    if (child) {
        if (child == tail) {
            cartesianPushDownPathTo(child);
            child->detach_chain_links_to_idle();
            if (child->dispatch_state() == SchedNodeDispatchState::Ready) {
                child->signal_bound_notif();
            }
        } else {
            cartesianPushDownPathTo(child);
            SchedNode* cr = child->cartesian_right;
            SchedNode* cp = child->cartesian_parent;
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
            child->sub_min_sched = sub_root;
            child->tail_sched = tail;
            child->state = SchedNodeState::WAIT_START;
            if (child->dispatch_state() == SchedNodeDispatchState::Ready) {
                child->signal_bound_notif();
            }
        }
    }

    // 6. Reset V_IRQ and clear domain running_sched
    if (reason == SchedReason::TIMEOUT) {
        v_irq->remaining_us = 0;
    }
    v_irq->reset_to_idle(/*clear_remaining=*/false);
    dom->running_sched = nullptr;
}

static void complete_irq_domain_exit(IRQHandler* irq, SchedNode* v_irq) {
    if (v_irq->remaining_us == 0) {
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

void Scheduler::teardownIrqDomainState(SchedDomain* dom, bool is_timeout) {
    IRQHandler* irq = dom->owner_irq;
    SchedNode* v_irq = &irq->virtual_sched;

    if (irq->virtual_root.call_next != nullptr) {
        cut_call_chain_after(&irq->virtual_root, nullptr);
    }
    if (is_timeout) {
        v_irq->remaining_us = 0;
    }
    v_irq->reset_to_idle(/*clear_remaining=*/false);
}

Thread* Scheduler::finishAndPopIrqDomain(SchedDomain* dom, bool is_timeout) {
    if (!dom || !dom->owner_irq) {
        return nullptr;
    }
    IRQHandler* irq = dom->owner_irq;
    SchedNode* v_irq = &irq->virtual_sched;

    teardownIrqDomainState(dom, is_timeout);

    current_domain = dom->prev_domain ? dom->prev_domain : &base_domain;
    dom->reset_runtime_state();

    complete_irq_domain_exit(irq, v_irq);

    return resolveCurrentDispatch(nullptr, nullptr, {}).next;
}

Thread* Scheduler::unwindDomain(
    SchedDomain* dom,
    SchedNode* caller_s,
    SchedReason reason,
    std::uint64_t detail_rdx)
{
    if (!dom) {
        return nullptr;
    }
    const bool is_current = (dom == current_domain);
    while (caller_s != nullptr) {
        caller_s->record_unwind(reason, detail_rdx);
        caller_s->callee_sched = nullptr;
        caller_s->state = SchedNodeState::RUNNING;
        cartesianPushDownPathTo(caller_s);
        dom->running_sched = caller_s;

        Thread* c = caller_s->thread;
        if (!caller_s->has_remaining_time()) {
            if (c && c->is_dispatchable()) {
                set_sched_node_switch_result(c, reason, detail_rdx);
            }
            caller_s = dom->pop_leaf(caller_s, /*orphan_thread=*/false);
            reason = SchedReason::TIMEOUT;
            detail_rdx = 0;
            continue;
        }
        if (c && c->is_dispatchable()) {
            set_sched_node_switch_result(c, reason, detail_rdx);
            if (is_current) {
                rearmLapicTimerFromCartesianRoot();
                return c;
            }
            return nullptr;
        }

        // Unwind past invalid parent SchedNode
        SchedReason next_reason = SchedReason::ORPHANED;
        if (!c) {
            next_reason = SchedReason::ORPHANED;
        } else if (c->is_blocked()) {
            next_reason = SchedReason::BLOCKED;
        } else {
            kernel_panic("Scheduler: non-dispatchable thread is not blocked");
        }

        caller_s = dom->pop_leaf(caller_s, /*orphan_thread=*/false);
        reason = next_reason;
        detail_rdx = 0;
    }

    dom->running_sched = nullptr;
    if (dom->owner_irq != nullptr) {
        if (is_current) {
            return finishAndPopIrqDomain(dom, reason == SchedReason::TIMEOUT);
        }
        IRQHandler* irq = dom->owner_irq;
        SchedNode* v_irq = &irq->virtual_sched;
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

LeafSchedNodeKind Scheduler::classifyLeafSchedNode(SchedNode* node) const {
    if (!node) {
        return LeafSchedNodeKind::NotLeaf;
    }
    SchedNodeChainLocation loc = locate_sched_node_chain(node);
    if (loc.domain != nullptr && loc.domain == current_domain && loc.domain->running_sched == node) {
        return LeafSchedNodeKind::CurrentDomainRunning;
    }
    if (loc.domain != nullptr && loc.domain != current_domain && loc.domain->running_sched == node) {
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
    SchedReason reason,
    std::uint64_t now,
    bool orphan_thread,
    bool set_pending_decision)
{
    if (!node) {
        return {};
    }
    SchedNodeChainLocation loc = locate_sched_node_chain(node);
    if (loc.domain != nullptr && loc.domain == current_domain && loc.domain->running_sched == node) {
        CpuLocal& cpu = get_cpu_local();
        Thread* charge_t = (cpu.current_thread && cpu.current_thread->last_switched_in != 0)
                               ? cpu.current_thread
                               : fallback_charge_thread;
        std::uint64_t consumed_us = chargeAndPause(charge_t, now);
        SchedNode* caller_s = loc.domain->pop_leaf(node, orphan_thread);
        Thread* next = unwindDomain(loc.domain, caller_s, reason, consumed_us);
        if (set_pending_decision) {
            pending_destruction_decision = {next};
        }
        return {LeafDetachStatus::UnwoundCurrentDomain, next};
    }
    if (loc.domain != nullptr && loc.domain != current_domain && loc.domain->running_sched == node) {
        SchedNode* caller_s = loc.domain->pop_leaf(node, orphan_thread);
        unwindDomain(loc.domain, caller_s, reason, 0);
        return {LeafDetachStatus::UnwoundPausedDomain, nullptr};
    }
    if (loc.frozen_root != nullptr && loc.frozen_root != node && loc.frozen_root->tail_sched == node) {
        unwind_frozen_tail(loc.frozen_root, node, reason, 0);
        node->detach_chain_links_to_idle();
        if (orphan_thread) {
            node->thread = nullptr;
        }
        return {LeafDetachStatus::UnwoundFrozenTail, nullptr};
    }
    return {};
}

Thread* Scheduler::popSchedNodeAndReturnToCaller(
    Thread* current,
    SchedNode* node,
    SchedReason reason,
    std::uint64_t now,
    std::uint64_t override_detail_rdx,
    bool use_override_detail,
    bool orphan_node)
{
    std::uint64_t consumed_us = chargeAndPause(current, now);
    SchedNode* caller_s = current_domain->pop_leaf(node, orphan_node);
    std::uint64_t detail = use_override_detail ? override_detail_rdx : consumed_us;
    return unwindDomain(current_domain, caller_s, reason, detail);
}

void Scheduler::unlinkPausedDomain(SchedDomain* d) {
    if (!d || d == &base_domain) return;
    SchedDomain* curr = current_domain;
    while (curr && curr->prev_domain != d) {
        curr = curr->prev_domain;
    }
    if (curr) {
        curr->prev_domain = d->prev_domain;
    }
    d->reset_runtime_state();
}

DispatchDecision Scheduler::resolveCurrentDispatch(
    Thread* prev_cur, SchedNode* prev_sched, DispatchDecision pending) {
    SchedDomain* dom = current_domain;
    CpuLocal& cpu = get_cpu_local();

    if (pending.next == nullptr &&
        prev_cur != nullptr && cpu.current_thread == prev_cur &&
        dom->running_sched != nullptr && dom->running_sched == prev_sched &&
        dom->running_sched->thread == prev_cur &&
        prev_cur->is_dispatchable() && prev_cur->get_active_sched() == prev_sched) {
        return {prev_cur};
    }

    Thread* cand = pending.next;
    if (cand && cand->is_dispatchable() &&
        dom->running_sched != nullptr &&
        dom->running_sched == cand->get_active_sched() &&
        dom->running_sched->thread == cand) {
        rearmLapicTimerFromCartesianRoot();
        return pending;
    }

    if (dom->running_sched) {
        SchedNode* rb = dom->running_sched;
        Thread* rb_t = rb->thread;
        if (rb_t && rb_t->is_dispatchable() && rb_t->get_active_sched() == rb) {
            rearmLapicTimerFromCartesianRoot();
            return {rb_t};
        }
        std::uint64_t now = oz::x86_64::rdtsc();
        std::uint64_t consumed_us = 0;
        if (cpu.current_thread && cpu.current_thread->last_switched_in != 0) {
            consumed_us = chargeAndPause(cpu.current_thread, now);
        }
        SchedNode* caller_s = dom->pop_leaf(rb, /*orphan_thread=*/false);
        SchedReason reason = SchedReason::ORPHANED;
        if (!rb_t) {
            reason = SchedReason::ORPHANED;
        } else if (rb_t->is_blocked() || rb_t->get_active_sched() != rb) {
            reason = SchedReason::BLOCKED;
        } else {
            kernel_panic("Scheduler: non-dispatchable thread is not blocked");
        }
        return {unwindDomain(dom, caller_s, reason, consumed_us)};
    }

    if (dom->owner_irq != nullptr) {
        return {finishAndPopIrqDomain(dom, false)};
    }
    dom->fractional_tsc = 0;
    oz::x86_64::stopLAPICTimer();
    return {nullptr};
}

SchedNode* Scheduler::spliceFrozenSubchain(SchedNode* caller_s, SchedNode* frozen_root) {
    SchedDomain* dom = current_domain;
    SchedNode* true_target = frozen_root->tail_sched ? frozen_root->tail_sched : frozen_root;

    frozen_root->caller_sched = caller_s;
    if (caller_s) {
        caller_s->clear_last_unwind();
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

Thread* Scheduler::prepareRootSchedNodeResume(SchedNode* rb) {
    if (!rb || !rb->has_remaining_time()) return nullptr;
    if (rb->state != SchedNodeState::IDLE && rb->state != SchedNodeState::WAIT_START) return nullptr;

    if (rb->state == SchedNodeState::WAIT_START) {
        spliceFrozenSubchain(nullptr, rb);
        return resolveCurrentDispatch(nullptr, nullptr, {}).next;
    }

    Thread* actual_target = rb->thread;
    if (!rb->is_dispatch_ready()) return nullptr;
    if (!actual_target) return nullptr;

    SchedDomain* dom = current_domain;
    dom->push_leaf(nullptr, rb);

    rearmLapicTimerFromCartesianRoot();
    return actual_target;
}

DispatchDecision Scheduler::tick() {
    Thread* prev = getCurrentThread();
    if (!prev) {
        return {nullptr};
    }

    SchedDomain* dom = current_domain;
    std::uint64_t now = oz::x86_64::rdtsc();

    if (dom->cartesian_root) {
        if (dom->cartesian_root->is_infinite || oz::x86_64::getLAPICCurrentCount() != 0) {
            return {prev};
        }

        std::uint64_t elapsed_us = chargeAndPause(prev, now);
        SchedNode* expired = dom->cartesian_root;

        if (expired == dom->running_sched) {
            SchedNode* caller_s = dom->pop_leaf(expired, /*orphan_thread=*/false);
            expired->remaining_us = 0;

            prev->state = ThreadState::Runnable;

            Thread* next = unwindDomain(dom, caller_s, SchedReason::TIMEOUT, elapsed_us);
            return {next};
        } else if (dom->owner_irq != nullptr && expired == dom->root_sched) {
            prev->state = ThreadState::Runnable;
            detachIrqRootSubchain(dom, SchedReason::TIMEOUT, elapsed_us);
            Thread* next = unwindDomain(dom, nullptr, SchedReason::TIMEOUT, elapsed_us);
            return {next};
        } else {
            expired->sub_min_sched = cartesianSplitAt(dom->cartesian_root, expired, 0);
            expired->tail_sched = dom->running_sched;

            SchedNode* caller_s = expired->caller_sched;
            if (caller_s == nullptr) {
                expired->owner_domain = nullptr;
            }
            expired->state = SchedNodeState::WAIT_START;
            expired->remaining_us = 0;
            expired->caller_sched = nullptr;

            prev->state = ThreadState::Runnable;

            Thread* next = unwindDomain(dom, caller_s, SchedReason::TIMEOUT, elapsed_us);
            return {next};
        }
    }

    return {prev};
}

} // namespace oz
