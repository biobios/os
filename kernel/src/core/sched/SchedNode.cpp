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
    RefPtr<SchedNode> self_pin = ref_from_this(this);
    SchedNode* old_callee = callee_sched ? callee_sched : get_bound_callee();
    RefPtr<SchedNode> callee_pin = old_callee ? ref_from_this(old_callee) : RefPtr<SchedNode>{};
    callee_sched = nullptr;
    if (old_callee && old_callee->caller_sched == this) {
        old_callee->caller_sched = nullptr;
    }
    callee_cslot.reset();
    if (old_callee && old_callee->get_bound_caller() == this) {
        old_callee->caller_cslot.reset();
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
    RefPtr<SchedNode> root_pin = ref_from_this(root);
    RefPtr<SchedNode> cur_prev = prev ? ref_from_this(prev) : RefPtr<SchedNode>{};

    auto is_valid_parent_thread = [](const SchedNode* p) -> bool {
        if (!p || !p->thread) return false;
        return p->thread->is_dispatchable() && p->thread->get_active_sched() == p;
    };

    while (cur_prev != nullptr && cur_prev.get() != root) {
        if (is_valid_parent_thread(cur_prev.get())) {
            break;
        }
        Thread* pt = cur_prev->thread;
        if (pt && !pt->is_blocked() && pt->get_active_sched() == cur_prev.get()) {
            kernel_panic("SchedNode: non-dispatchable thread is not blocked");
        }
        cur_prev->signal_bound_notif();
        if (root->sub_min_sched) {
            cartesianPopLeaf(root->sub_min_sched, cur_prev.get());
        }
        SchedNode* next_prev = cur_prev->caller_sched;
        RefPtr<SchedNode> next_pin = next_prev ? ref_from_this(next_prev) : RefPtr<SchedNode>{};
        if (next_prev) {
            next_prev->detach_callee_link();
        }
        cur_prev->detach_chain_links_to_wait_start();
        cur_prev = std::move(next_pin);
    }

    if (cur_prev == nullptr || cur_prev.get() == root) {
        root->callee_sched = nullptr;
        root->tail_sched = nullptr;
        root->sub_min_sched = nullptr;
        root->state = SchedNodeState::WAIT_START;
        root->signal_bound_notif();
    } else {
        cur_prev->callee_sched = nullptr;
        cur_prev->state = SchedNodeState::RUNNING;
        root->tail_sched = cur_prev.get();
        cur_prev->signal_bound_notif();
    }
}

void unwind_frozen_tail(SchedNode* root, SchedNode* tail, bool orphan_tail) {
    if (!root || !tail) return;
    RefPtr<SchedNode> root_pin = ref_from_this(root);
    RefPtr<SchedNode> tail_pin = ref_from_this(tail);
    SchedNodeNotifyTx root_tx(root);

    if (root->sub_min_sched) {
        cartesianPopLeaf(root->sub_min_sched, tail);
    }
    SchedNode* prev = tail->caller_sched;
    RefPtr<SchedNode> prev_pin = prev ? ref_from_this(prev) : RefPtr<SchedNode>{};
    if (prev) {
        prev->detach_callee_link();
    }
    tail->detach_chain_links_to_wait_start();
    if (orphan_tail) {
        tail->thread = nullptr;
    }

    unwind_frozen_from_caller(root, prev_pin.get());
}

void SchedNode::on_callee_cslot_released(SchedNode* caller, SchedNode* callee) {
    on_delegation_link_released(caller, callee);
}

void SchedNode::on_caller_cslot_released(SchedNode* callee, SchedNode* caller) {
    on_delegation_link_released(caller, callee);
}

void SchedNode::on_tcb_cslot_released(SchedNode* sched, Thread* t) {
    Thread::on_own_sched_binding_released(t, sched);
}

void SchedNode::on_delegation_link_released(SchedNode* caller, SchedNode* callee) {
    // Explicit unlink / unwind or peer CSlot reset already cleared caller->callee_sched.
    if (!caller || !callee || caller->callee_sched != callee) {
        return;
    }

    RefPtr<SchedNode> caller_pin = ref_from_this(caller);
    RefPtr<SchedNode> callee_pin = ref_from_this(callee);

    auto reset_peer_cslots = [](SchedNode* c, SchedNode* e) {
        if (c->get_bound_callee() == e) {
            c->callee_cslot.reset();
        }
        if (e->get_bound_caller() == c) {
            e->caller_cslot.reset();
        }
    };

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

        reset_peer_cslots(caller, callee);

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
        RefPtr<SchedNode> root_pin = ref_from_this(root);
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

        reset_peer_cslots(caller, callee);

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
    reset_peer_cslots(caller, callee);
}

SchedNode::~SchedNode() {
    if (caller_sched != nullptr) {
        kernel_panic("SchedNode::~SchedNode: destroyed while caller_sched != nullptr");
    }
    if (callee_sched != nullptr) {
        kernel_panic("SchedNode::~SchedNode: destroyed while callee_sched != nullptr");
    }
    if (!caller_cslot.is_null()) {
        kernel_panic("SchedNode::~SchedNode: destroyed while caller_cslot still bound");
    }
    if (!callee_cslot.is_null()) {
        kernel_panic("SchedNode::~SchedNode: destroyed while callee_cslot still bound");
    }

    if (thread != nullptr) {
        kernel_panic("SchedNode::~SchedNode: destroyed while thread != nullptr");
    }
    if (!tcb_cslot.is_null()) {
        kernel_panic("SchedNode::~SchedNode: destroyed while tcb_cslot still bound");
    }

    Scheduler& sched = Kernel::instance().getScheduler();
    if (is_in_chain()) {
        sched.detachAndUnwindLeafSchedNode(
            this, nullptr, UnwindReason::Orphaned, oz::x86_64::rdtsc(),
            /*orphan_thread=*/true, /*set_pending_decision=*/true);
    }

    bound_notif_cslot.reset();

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
