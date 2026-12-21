#include "core/sched/SchedNode.hpp"
#include "core/sched/CpuLocal.hpp"
#include "core/sched/Thread.hpp"
#include "core/ipc/Notification.hpp"
#include "core/device/IRQHandler.hpp"
#include "core/sched/Scheduler.hpp"
#include "core/sched/CartesianTree.hpp"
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

void SchedNode::attach_prelinked_callee(SchedNode* child) {
    if (!child) return;
    SchedNodeNotifyTx self_tx(this);

    callee_sched = child;
    child->caller_sched = this;

    if (child->is_frozen_root()) {
        SchedNode* true_tail = child->tail_sched ? child->tail_sched : child;
        SchedNode* child_sub = child->sub_min_sched;
        child->sub_min_sched = nullptr;
        child->tail_sched    = nullptr;
        child->state         = SchedNodeState::WAIT_RETURN;
        true_tail->state     = SchedNodeState::RUNNING;
        child->resetCartesian();
        sub_min_sched = cartesianZipMerge(child, child_sub);
        tail_sched    = true_tail;
    } else {
        child->state = SchedNodeState::RUNNING;
        child->resetCartesian();
        sub_min_sched = child;
        tail_sched    = child;
    }
    state = SchedNodeState::WAIT_START;
}

void unwind_frozen_from_caller(SchedNode* root, SchedNode* prev) {
    if (!root) return;

    auto is_valid_parent_thread = [](const SchedNode* p) -> bool {
        if (!p || !p->thread) return false;
        return p->thread->is_dispatchable() && p->thread->get_active_sched() == p;
    };

    while (prev != nullptr && prev != root) {
        if (is_valid_parent_thread(prev)) {
            break;
        }
        Thread* pt = prev->thread;
        if (pt && !pt->is_blocked() && pt->get_active_sched() == prev) {
            kernel_panic("SchedNode: non-dispatchable thread is not blocked");
        }
        prev->signal_bound_notif();
        if (root->sub_min_sched) {
            cartesianPopLeaf(root->sub_min_sched, prev);
        }
        SchedNode* next_prev = prev->caller_sched;
        prev->detach_chain_links_to_wait_start();
        if (next_prev) {
            next_prev->detach_callee_link();
        }
        prev = next_prev;
    }

    if (prev == nullptr || prev == root) {
        root->callee_sched = nullptr;
        root->tail_sched = nullptr;
        root->sub_min_sched = nullptr;
        root->state = SchedNodeState::WAIT_START;
        root->signal_bound_notif();
    } else {
        prev->callee_sched = nullptr;
        prev->state = SchedNodeState::RUNNING;
        root->tail_sched = prev;
        prev->signal_bound_notif();
    }
}

void unwind_frozen_tail(SchedNode* root, SchedNode* tail, bool orphan_tail) {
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

    unwind_frozen_from_caller(root, prev);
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
        if (is_current) {
            CpuLocal& cpu = get_cpu_local();
            Thread* charge_t = (cpu.current_thread && cpu.current_thread->last_switched_in != 0)
                                   ? cpu.current_thread
                                   : (old_tail ? old_tail->thread : nullptr);
            (void)sched.chargeAndPause(charge_t, oz::x86_64::rdtsc());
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
        Thread* next = sched.unwindDomain(dom, caller, UnwindReason::Revoked);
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

        unwind_frozen_from_caller(root, caller);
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
            this, nullptr, UnwindReason::Orphaned, oz::x86_64::rdtsc(),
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
