#include "core/sched/SchedNode.hpp"
#include "core/sched/CpuLocal.hpp"
#include "core/sched/Thread.hpp"
#include "core/ipc/DeferredSignalList.hpp"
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
    RefPtr<SchedNode> callee_pin{};
    {
        SpinlockGuard g(state_lock_);
        SchedNode* old_callee = callee_sched ? callee_sched : get_bound_callee();
        if (old_callee && old_callee->get_ref_count() > 0) {
            callee_pin = ref_from_this(old_callee);
        }
    }

    DetachedCapSlot old_callee_cslot{};
    DetachedCapSlot old_caller_cslot{};
    if (callee_pin) {
        auto pair = lock_two_ordered(state_lock_, callee_pin->state_lock());
        callee_sched = nullptr;
        if (callee_pin->caller_sched == this) {
            callee_pin->caller_sched = nullptr;
        }
        if (!callee_cslot.is_null()) {
            ByteSpinlockGuard g_cdt(
                cdt_lock_for_slot(callee_cslot.slot()),
                LockRank::Rank6_Cdt, "sched_detach_callee_cdt");
            callee_cslot.detach_into(old_callee_cslot);
        }
        if (callee_pin->get_bound_caller() == this && !callee_pin->caller_cslot.is_null()) {
            ByteSpinlockGuard g_cdt(
                cdt_lock_for_slot(callee_pin->caller_cslot.slot()),
                LockRank::Rank6_Cdt, "sched_detach_caller_cdt");
            callee_pin->caller_cslot.detach_into(old_caller_cslot);
        }
    } else {
        SpinlockGuard g(state_lock_);
        callee_sched = nullptr;
        if (!callee_cslot.is_null()) {
            ByteSpinlockGuard g_cdt(
                cdt_lock_for_slot(callee_cslot.slot()),
                LockRank::Rank6_Cdt, "sched_detach_callee_cdt");
            callee_cslot.detach_into(old_callee_cslot);
        }
    }
    old_callee_cslot.reset();
    old_caller_cslot.reset();
}

void SchedNode::attach_prelinked_callee(SchedNode* child, DeferredSignalList* out_deferred) {
    if (!child) return;
    SchedNodeDispatchState before = dispatch_state();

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

    if (before == SchedNodeDispatchState::Unready &&
        dispatch_state() == SchedNodeDispatchState::Ready) {
        if (out_deferred) {
            SpinlockGuard g(state_lock_);
            collect_bound_notif_locked(*out_deferred);
        } else {
            signal_bound_notif();
        }
    }
}

void unwind_frozen_from_caller(SchedNode* root, SchedNode* prev) {
    if (!root) return;
    RefPtr<SchedNode> root_pin = ref_from_this(root);
    RefPtr<SchedNode> cur_prev = prev ? ref_from_this(prev) : RefPtr<SchedNode>{};

    auto is_valid_parent_thread = [](const SchedNode* p) -> bool {
        Thread* pt = p ? p->get_effective_thread() : nullptr;
        if (!pt) return false;
        return pt->is_dispatchable() && pt->get_active_sched() == p;
    };

    while (cur_prev != nullptr && cur_prev.get() != root) {
        if (is_valid_parent_thread(cur_prev.get())) {
            break;
        }
        Thread* pt = cur_prev->get_effective_thread();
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

void unwind_frozen_tail(SchedNode* root, SchedNode* tail) {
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

SchedNode* SchedNode::detachCalleeFromTree(SchedNode*& tree_root, SchedNode* old_tail) {
    SchedNode* callee = callee_sched;
    if (!callee) {
        return nullptr;
    }
    const bool has_child = (callee->callee_sched != nullptr);
    SchedNode* split_sub = (tree_root != nullptr)
                               ? cartesianSplitAt(tree_root, callee, 0)
                               : nullptr;

    callee_sched = nullptr;
    callee->caller_sched = nullptr;
    callee->owner_domain = nullptr;

    if (has_child) {
        callee->sub_min_sched = split_sub;
        callee->tail_sched = old_tail;
    } else {
        callee->sub_min_sched = nullptr;
        callee->tail_sched = nullptr;
    }
    callee->state = SchedNodeState::WAIT_START;
    return callee;
}

void SchedNode::on_delegation_link_released(SchedNode* caller, SchedNode* callee) {
    // Explicit unlink / unwind or peer CSlot reset already cleared caller->callee_sched.
    if (!caller || !callee || caller->callee_sched != callee) {
        return;
    }

    RefPtr<SchedNode> caller_pin = ref_from_this(caller);
    RefPtr<SchedNode> callee_pin = ref_from_this(callee);

    auto detach_peer_cslots = [](SchedNode* c, SchedNode* e,
                                 DetachedCapSlot& out_callee,
                                 DetachedCapSlot& out_caller) {
        auto pair = lock_two_ordered(c->state_lock_, e->state_lock_);
        if (c->get_bound_callee() == e && !c->callee_cslot.is_null()) {
            ByteSpinlockGuard g_cdt(
                cdt_lock_for_slot(c->callee_cslot.slot()),
                LockRank::Rank6_Cdt, "sched_unlink_callee_cdt");
            c->callee_cslot.detach_into(out_callee);
        }
        if (e->get_bound_caller() == c && !e->caller_cslot.is_null()) {
            ByteSpinlockGuard g_cdt(
                cdt_lock_for_slot(e->caller_cslot.slot()),
                LockRank::Rank6_Cdt, "sched_unlink_caller_cdt");
            e->caller_cslot.detach_into(out_caller);
        }
    };

    const std::uint32_t target_cpu = find_active_cpu_for_sched(caller);
    DetachedCapSlot old_callee_cslot{};
    DetachedCapSlot old_caller_cslot{};
    SchedNodeChainLocation loc = locate_sched_node_chain(caller);

    if (loc.domain != nullptr) {
        Scheduler& sched = Kernel::instance().getScheduler();
        SchedDomain* dom = loc.domain;
        const bool is_current = (dom == sched.currentDomain());
        Thread* next = nullptr;
        {
            RemoteCpuStopGuard g_exec(target_cpu);
            SchedNode* old_tail = dom->running_sched;
            if (is_current) {
                CpuLocal& cpu = get_cpu_local();
                Thread* charge_t = (cpu.current_thread && cpu.current_thread->last_switched_in != 0)
                                       ? cpu.current_thread
                                       : (old_tail ? old_tail->get_effective_thread() : nullptr);
                (void)sched.chargeAndPause(charge_t, oz::x86_64::rdtsc());
            }

            (void)caller->detachCalleeFromTree(dom->cartesian_root, old_tail);
            detach_peer_cslots(caller, callee, old_callee_cslot, old_caller_cslot);
            dom->running_sched = caller;
        }
        old_callee_cslot.reset();
        old_caller_cslot.reset();

        if (callee->dispatch_state() == SchedNodeDispatchState::Ready) {
            callee->signal_bound_notif();
        }

        next = sched.unwindDomain(dom, caller, UnwindReason::Revoked);
        if (is_current) {
            sched.setPendingDestructionDecision({next});
        }
        return;
    }

    if (loc.frozen_root != nullptr) {
        SchedNode* root = loc.frozen_root;
        RefPtr<SchedNode> root_pin = ref_from_this(root);
        SchedNodeNotifyTx root_tx(root);
        SchedNode* old_tail = root->tail_sched;

        (void)caller->detachCalleeFromTree(root->sub_min_sched, old_tail);
        detach_peer_cslots(caller, callee, old_callee_cslot, old_caller_cslot);
        old_callee_cslot.reset();
        old_caller_cslot.reset();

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
    detach_peer_cslots(caller, callee, old_callee_cslot, old_caller_cslot);
    old_callee_cslot.reset();
    old_caller_cslot.reset();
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

    if (!tcb_cslot.is_null()) {
        kernel_panic("SchedNode::~SchedNode: destroyed while tcb_cslot still bound");
    }

    Scheduler& sched = Kernel::instance().getScheduler();
    if (is_in_chain()) {
        sched.detachAndUnwindLeafSchedNode(
            this, nullptr, UnwindReason::Orphaned, oz::x86_64::rdtsc(),
            /*set_pending_decision=*/true);
    }

    bound_notif_cslot.reset();

    reset_to_wait_start(/*clear_remaining=*/false);

    if (sched.baseDomain().root_sched == this) {
        sched.baseDomain().root_sched = nullptr;
    }
}

Thread* SchedNode::get_effective_thread() const {
    Thread* root = get_bound_tcb();
    return root ? root->get_call_leaf() : nullptr;
}

bool SchedNode::is_dispatch_ready() const {
    if (state == SchedNodeState::WAIT_START) {
        if (is_frozen_root()) {
            Thread* tail_t = tail_sched ? tail_sched->get_effective_thread() : nullptr;
            return tail_t != nullptr &&
                   tail_t->get_active_sched() == tail_sched &&
                   tail_t->state == ThreadState::Runnable;
        }
        Thread* eff = get_effective_thread();
        return eff != nullptr &&
               eff->get_active_sched() == this &&
               eff->state == ThreadState::Runnable;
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

void SchedNode::collect_bound_notif_locked(DeferredSignalList& out) const {
    const auto* cap = bound_notif_cslot.get();
    if (!cap || !cap->notification) {
        return;
    }
    const NotifMask m{cap->mask[0], cap->mask[1]};
    if (m.non_zero()) {
        (void)out.push(cap->notification, m);
    }
}

void SchedNode::signal_bound_notif() {
    DeferredSignalList deferred{};
    {
        SpinlockGuard g(state_lock_);
        collect_bound_notif_locked(deferred);
    }
    deferred.flush();
}

} // namespace oz
