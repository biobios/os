#include "core/SchedNode.hpp"
#include "core/CpuLocal.hpp"
#include "core/Thread.hpp"
#include "core/Notification.hpp"
#include "core/IRQHandler.hpp"
#include "core/Scheduler.hpp"
#include "core/CartesianTree.hpp"
#include "core/Kernel.hpp"

namespace oz {

SchedNode::SchedNode()
    : ObjectHeader(KernelObjectKind::SchedNode) {}

SchedNodeChainLocation locate_sched_node_chain(SchedNode* node) {
    SchedNodeChainLocation loc{};
    if (!node) return loc;
    SchedNode* curr = node;
    std::size_t depth = 0;
    while (curr->caller_sched != nullptr && depth < 64) {
        curr = curr->caller_sched;
        ++depth;
    }
    if (curr->caller_sched != nullptr) {
        kernel_panic("locate_sched_node_chain: chain depth exceeded 64");
    }
    loc.head = curr;
    if (curr->is_frozen_root()) {
        loc.frozen_root = curr;
    } else if (curr->owner_domain != nullptr) {
        loc.domain = curr->owner_domain;
    }
    return loc;
}

SchedNode* find_frozen_root(SchedNode* node) {
    SchedNode* curr = node ? node->caller_sched : nullptr;
    while (curr) {
        if (curr->is_frozen_root()) {
            return curr;
        }
        curr = curr->caller_sched;
    }
    return nullptr;
}

void SchedNode::detach_callee_link() {
    SchedNode* old_callee = callee_sched;
    callee_sched = nullptr;
    if (old_callee && old_callee->caller_sched == this) {
        old_callee->caller_sched = nullptr;
    }
    if (!callee_cslot.is_null()) {
        cdt_remove_and_reparent(&callee_cslot);
    }
}

void unwind_frozen_from_caller(SchedNode* root, SchedNode* prev, SchedReason reason, std::uint64_t detail) {
    if (!root) return;

    auto is_valid_parent_thread = [](const SchedNode* p) -> bool {
        if (!p || !p->thread) return false;
        return p->thread->is_dispatchable();
    };

    while (prev != nullptr && prev != root) {
        if (is_valid_parent_thread(prev)) {
            break;
        }
        prev->record_unwind(reason, detail);
        Thread* pt = prev->thread;
        SchedReason next_reason = SchedReason::ORPHANED;
        if (!pt) {
            next_reason = SchedReason::ORPHANED;
        } else if (pt->is_blocked()) {
            next_reason = SchedReason::BLOCKED;
        } else {
            kernel_panic("SchedNode: non-dispatchable thread is not blocked");
        }
        if (root->sub_min_sched) {
            cartesianPopLeaf(root->sub_min_sched, prev);
        }
        SchedNode* next_prev = prev->caller_sched;
        prev->detach_chain_links_to_wait_start();
        if (prev->dispatch_state() == SchedNodeDispatchState::Ready) {
            prev->signal_bound_notif();
        }
        if (next_prev) {
            next_prev->detach_callee_link();
        }
        prev = next_prev;
        reason = next_reason;
        detail = 0;
    }

    if (prev == nullptr || prev == root) {
        root->record_unwind(reason, detail);
        root->callee_sched = nullptr;
        root->tail_sched = nullptr;
        root->sub_min_sched = nullptr;
        root->state = SchedNodeState::WAIT_START;
        if (root->thread && !root->thread->is_in_fault_ipc()) {
            set_sched_node_switch_result(root->thread, reason, detail);
        }
    } else {
        prev->record_unwind(reason, detail);
        prev->callee_sched = nullptr;
        prev->state = SchedNodeState::RUNNING;
        root->tail_sched = prev;
        if (prev->thread && !prev->thread->is_in_fault_ipc()) {
            set_sched_node_switch_result(prev->thread, reason, detail);
        }
    }
}

void unwind_frozen_tail(SchedNode* root, SchedNode* tail, SchedReason reason, std::uint64_t detail, bool orphan_tail) {
    if (!root || !tail) return;
    SchedNodeNotifyTx root_tx(root);

    if (root->sub_min_sched) {
        cartesianPopLeaf(root->sub_min_sched, tail);
    }
    SchedNode* prev = tail->caller_sched;
    tail->detach_chain_links_to_wait_start();
    if (orphan_tail) {
        tail->thread = nullptr;
    }
    if (prev) {
        prev->detach_callee_link();
    }

    unwind_frozen_from_caller(root, prev, reason, detail);
}

void SchedNode::on_callee_cslot_released(SchedNode* caller, SchedNode* callee) {
    // Explicit unlink / unwind path already cleared caller->callee_sched before releasing callee_cslot.
    if (!caller || !callee || caller->callee_sched != callee) {
        return;
    }

    SchedNodeChainLocation loc = locate_sched_node_chain(caller);
    const bool has_child = (callee->callee_sched != nullptr);

    if (loc.domain != nullptr) {
        Scheduler& sched = Kernel::instance().getScheduler();
        SchedDomain* dom = loc.domain;
        const bool is_current = (dom == sched.current_domain);
        SchedNode* old_tail = dom->running_sched;
        std::uint64_t consumed_us = 0;

        if (is_current) {
            CpuLocal& cpu = get_cpu_local();
            Thread* charge_t = (cpu.current_thread && cpu.current_thread->last_switched_in != 0)
                                   ? cpu.current_thread
                                   : (old_tail ? old_tail->thread : nullptr);
            consumed_us = sched.chargeAndPause(charge_t, oz::x86_64::rdtsc());
        }

        SchedNode* split_sub = cartesianSplitAt(dom->cartesian_root, callee, 0);
        caller->callee_sched = nullptr;
        callee->caller_sched = nullptr;
        callee->owner_domain = nullptr;

        if (has_child) {
            callee->sub_min_sched = split_sub;
            callee->tail_sched = old_tail;
            callee->state = SchedNodeState::WAIT_START;
        } else {
            callee->sub_min_sched = nullptr;
            callee->tail_sched = nullptr;
            callee->state = SchedNodeState::WAIT_START;
        }
        if (callee->dispatch_state() == SchedNodeDispatchState::Ready) {
            callee->signal_bound_notif();
        }

        dom->running_sched = caller;
        Thread* next = sched.unwindDomain(dom, caller, SchedReason::REVOKED, consumed_us);
        if (is_current) {
            sched.pending_destruction_decision = {next};
        }
        return;
    }

    if (loc.frozen_root != nullptr) {
        SchedNode* root = loc.frozen_root;
        SchedNodeNotifyTx root_tx(root);
        SchedNode* old_tail = root->tail_sched;

        SchedNode* split_sub = cartesianSplitAt(root->sub_min_sched, callee, 0);
        caller->callee_sched = nullptr;
        callee->caller_sched = nullptr;
        callee->owner_domain = nullptr;

        if (has_child) {
            callee->sub_min_sched = split_sub;
            callee->tail_sched = old_tail;
            callee->state = SchedNodeState::WAIT_START;
        } else {
            callee->sub_min_sched = nullptr;
            callee->tail_sched = nullptr;
            callee->state = SchedNodeState::WAIT_START;
        }
        if (callee->dispatch_state() == SchedNodeDispatchState::Ready) {
            callee->signal_bound_notif();
        }

        unwind_frozen_from_caller(root, caller, SchedReason::REVOKED, 0);
        return;
    }

    // Defensive fallback if caller was neither on an active domain nor a frozen root
    caller->callee_sched = nullptr;
    callee->caller_sched = nullptr;
    callee->state = SchedNodeState::WAIT_START;
}

SchedNode::~SchedNode() {
    if (caller_sched != nullptr) {
        kernel_panic("SchedNode::~SchedNode: destroyed while caller_sched != nullptr");
    }

    if (thread != nullptr) {
        orphan_sched_node_waiter(thread);
        thread = nullptr;
    }

    if (!callee_cslot.is_null()) {
        cdt_remove_and_reparent(&callee_cslot);
    } else if (callee_sched != nullptr) {
        on_callee_cslot_released(this, callee_sched);
    }

    Scheduler& sched = Kernel::instance().getScheduler();
    if (is_in_chain()) {
        sched.detachAndUnwindLeafSchedNode(
            this, nullptr, SchedReason::ORPHANED, oz::x86_64::rdtsc(),
            /*orphan_thread=*/true, /*set_pending_decision=*/true);
    }

    if (!bound_notif_cslot.is_null()) {
        cdt_remove_and_reparent(&bound_notif_cslot);
    }

    reset_to_wait_start(/*clear_remaining=*/false);

    if (sched.base_domain.root_sched == this) {
        sched.base_domain.root_sched = nullptr;
    }
}

bool SchedNode::is_dispatch_ready() const {
    if (state == SchedNodeState::WAIT_START) {
        if (is_frozen_root()) {
            return tail_sched != nullptr &&
                   tail_sched->thread != nullptr &&
                   tail_sched->thread->get_active_sched() == tail_sched &&
                   tail_sched->thread->state == ThreadState::Runnable;
        }
        return thread != nullptr &&
               thread->get_active_sched() == this &&
               thread->state == ThreadState::Runnable;
    }
    return false;
}

SchedNodeDispatchState SchedNode::dispatch_state() const {
    if (is_in_chain()) {
        return SchedNodeDispatchState::Active;
    }
    if (is_dispatch_ready()) {
        return SchedNodeDispatchState::Ready;
    }
    return SchedNodeDispatchState::Unready;
}

void SchedNode::signal_bound_notif() {
    Notification* n = get_bound_notification();
    NotifMask m = get_bound_mask();
    if (n && m.non_zero()) {
        n->signal(m.lo, m.hi);
    }
}

} // namespace oz
