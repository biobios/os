#include "core/SchedNode.hpp"
#include "core/CpuLocal.hpp"
#include "core/Thread.hpp"
#include "core/Notification.hpp"
#include "core/IRQHandler.hpp"
#include "core/Scheduler.hpp"
#include "core/CartesianTree.hpp"
#include "core/Kernel.hpp"

namespace oz {

static SchedNode* s_sched_node_list_head = nullptr;

SchedNode::SchedNode()
    : ObjectHeader(KernelObjectKind::SchedNode) {
    reg_prev_ = nullptr;
    reg_next_ = s_sched_node_list_head;
    if (s_sched_node_list_head) {
        s_sched_node_list_head->reg_prev_ = this;
    }
    s_sched_node_list_head = this;
}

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
    if (curr->state == SchedNodeState::WAIT_START) {
        loc.frozen_root = curr;
    } else if (curr->owner_domain != nullptr) {
        loc.domain = curr->owner_domain;
    }
    return loc;
}

SchedNode* find_frozen_root(SchedNode* node) {
    SchedNode* curr = node ? node->caller_sched : nullptr;
    while (curr) {
        if (curr->state == SchedNodeState::WAIT_START) {
            return curr;
        }
        curr = curr->caller_sched;
    }
    return nullptr;
}

void remove_from_frozen_cartesian(SchedNode* root, SchedNode* target) {
    if (!root || !target) return;
    bool in_frozen_tree = (target->cartesian_parent != nullptr ||
                           target->cartesian_left != nullptr ||
                           target->cartesian_right != nullptr ||
                           root->sub_min_sched == target);
    if (!in_frozen_tree) return;

    cartesianPushDownPathTo(target);
    SchedNode* merged = cartesianZipMerge(target->cartesian_left, target->cartesian_right);
    if (target->cartesian_parent) {
        if (target->cartesian_parent->cartesian_left == target) {
            target->cartesian_parent->cartesian_left = merged;
        } else if (target->cartesian_parent->cartesian_right == target) {
            target->cartesian_parent->cartesian_right = merged;
        }
    }
    if (merged) {
        merged->cartesian_parent = target->cartesian_parent;
    }
    if (root->sub_min_sched == target) {
        root->sub_min_sched = merged;
    }
    target->resetCartesian();
}

void unwind_frozen_tail(SchedNode* root, SchedNode* tail, SchedReason reason, std::uint64_t detail) {
    if (!root || !tail) return;
    SchedNodeNotifyTx root_tx(root);

    remove_from_frozen_cartesian(root, tail);
    SchedNode* prev = tail->caller_sched;
    tail->caller_sched = nullptr;
    tail->callee_sched = nullptr;
    tail->state = SchedNodeState::IDLE;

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
        std::uint64_t next_detail = 0;
        if (!pt) {
            next_reason = SchedReason::ORPHANED;
        } else if (pt->is_blocked()) {
            next_reason = SchedReason::BLOCKED;
        } else {
            kernel_panic("SchedNode: non-dispatchable thread is not blocked");
        }
        remove_from_frozen_cartesian(root, prev);
        SchedNode* next_prev = prev->caller_sched;
        prev->caller_sched = nullptr;
        prev->callee_sched = nullptr;
        prev->state = SchedNodeState::IDLE;
        if (prev->dispatch_state() == SchedNodeDispatchState::Ready) {
            prev->signal_bound_notif();
        }
        prev = next_prev;
        reason = next_reason;
        detail = next_detail;
    }

    if (prev == nullptr || prev == root) {
        root->record_unwind(reason, detail);
        root->callee_sched = nullptr;
        root->tail_sched = nullptr;
        root->sub_min_sched = nullptr;
        root->state = SchedNodeState::IDLE;
        if (root->thread) {
            Thread* rt = root->thread;
            if (!rt->is_in_fault_ipc()) {
                set_sched_node_switch_result(rt, reason, detail);
            }
        }
    } else {
        prev->record_unwind(reason, detail);
        prev->callee_sched = nullptr;
        prev->state = SchedNodeState::RUNNING;
        root->tail_sched = prev;
        if (prev->thread) {
            Thread* pt = prev->thread;
            if (!pt->is_in_fault_ipc()) {
                set_sched_node_switch_result(pt, reason, detail);
            }
        }
    }
}

void SchedNode::detach_from_execution() {
    Scheduler& sched = Kernel::instance().getScheduler();

    if (state == SchedNodeState::WAIT_START) {
        // Case A: Frozen root B is destroyed -> push down frozen Cartesian subtree top-down,
        // then release all subordinate nodes in subchain.
        orphan_sched_node_waiter(thread);
        if (sub_min_sched) {
            SchedNode* stack[64];
            int sp = 0;
            stack[sp++] = sub_min_sched;
            while (sp > 0) {
                SchedNode* cur_sub = stack[--sp];
                cartesianPushDown(cur_sub);
                if (cur_sub->cartesian_right) {
                    if (sp >= 64) kernel_panic("SchedNode::detach_from_execution: cartesian stack overflow");
                    stack[sp++] = cur_sub->cartesian_right;
                }
                if (cur_sub->cartesian_left) {
                    if (sp >= 64) kernel_panic("SchedNode::detach_from_execution: cartesian stack overflow");
                    stack[sp++] = cur_sub->cartesian_left;
                }
            }
        }
        SchedNode* node = callee_sched;
        while (node != nullptr) {
            SchedNode* next_node = node->callee_sched;
            if (node->state == SchedNodeState::WAIT_RETURN) {
                node->record_unwind(SchedReason::ORPHANED, 0);
                orphan_sched_node_waiter(node->thread);
            }
            node->detach_chain_links_to_idle();
            if (node->dispatch_state() == SchedNodeDispatchState::Ready) {
                node->signal_bound_notif();
            }
            node = next_node;
        }
        callee_sched = nullptr;
        tail_sched = nullptr;
        sub_min_sched = nullptr;
    } else {
        LeafDetachResult leaf_res = sched.detachAndUnwindLeafSchedNode(
            this, thread, SchedReason::ORPHANED, oz::x86_64::rdtsc(),
            /*orphan_thread=*/true, /*set_pending_decision=*/true);
        if (leaf_res.status == LeafDetachStatus::NotLeaf) {
            // Intermediate node (not a running leaf or frozen tail)
            SchedNodeChainLocation loc = locate_sched_node_chain(this);
            if (loc.frozen_root != nullptr) {
                remove_from_frozen_cartesian(loc.frozen_root, this);
                orphan_sched_node_waiter(thread);
                if (caller_sched) {
                    caller_sched->callee_sched = callee_sched;
                }
                if (callee_sched) {
                    callee_sched->caller_sched = caller_sched;
                }
            } else if (loc.domain != nullptr) {
                SchedDomain* d = loc.domain;
                bool is_current_dom = (d == sched.current_domain);

                bool in_cartesian = (cartesian_parent != nullptr || cartesian_left != nullptr ||
                                     cartesian_right != nullptr || d->cartesian_root == this);
                bool root_changed = (d->cartesian_root == this);
                if (in_cartesian) {
                    cartesianPushDownPathTo(this);
                    SchedNode* merged_child = cartesianZipMerge(cartesian_left, cartesian_right);
                    if (cartesian_parent) {
                        if (cartesian_parent->cartesian_left == this) {
                            cartesian_parent->cartesian_left = merged_child;
                        } else if (cartesian_parent->cartesian_right == this) {
                            cartesian_parent->cartesian_right = merged_child;
                        }
                    }
                    if (merged_child) {
                        merged_child->cartesian_parent = cartesian_parent;
                    }
                    if (d->cartesian_root == this) {
                        d->cartesian_root = merged_child;
                    }
                    resetCartesian();
                    if (is_current_dom && root_changed) {
                        sched.rearmLapicTimerFromCartesianRoot();
                    }
                }

                SchedNode* caller_s = caller_sched;
                SchedNode* callee_s = callee_sched;
                if (caller_s) {
                    caller_s->callee_sched = callee_s;
                }
                if (callee_s) {
                    callee_s->caller_sched = caller_s;
                }
                if (caller_s == nullptr) {
                    owner_domain = nullptr;
                    if (callee_s) {
                        callee_s->owner_domain = d;
                    }
                }
                orphan_sched_node_waiter(thread);
            }
        }
    }

    reset_to_idle(/*clear_remaining=*/false);
}

SchedNode::~SchedNode() {
    if (reg_prev_) {
        reg_prev_->reg_next_ = reg_next_;
    } else if (s_sched_node_list_head == this) {
        s_sched_node_list_head = reg_next_;
    }
    if (reg_next_) {
        reg_next_->reg_prev_ = reg_prev_;
    }
    reg_prev_ = nullptr;
    reg_next_ = nullptr;

    detach_from_execution();

    for_each_registered_thread([this](Thread* t) {
        if (!t) return;
        if (t->own_sched == this) t->own_sched = nullptr;
    });

    Scheduler& sched = Kernel::instance().getScheduler();
    if (sched.base_domain.root_sched == this) {
        sched.base_domain.root_sched = nullptr;
    }
}

bool SchedNode::is_dispatch_ready() const {
    if (state == SchedNodeState::IDLE) {
        return thread != nullptr &&
               thread->get_active_sched() == this &&
               thread->state == ThreadState::Runnable;
    }
    if (state == SchedNodeState::WAIT_START) {
        return tail_sched != nullptr &&
               tail_sched->thread != nullptr &&
               tail_sched->thread->get_active_sched() == tail_sched &&
               tail_sched->thread->state == ThreadState::Runnable;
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

void unbind_thread_from_all_sched_nodes(Thread* ctx) {
    if (!ctx) return;
    for (SchedNode* n = s_sched_node_list_head; n != nullptr; n = n->reg_next_) {
        if (n->thread == ctx) {
            n->thread = nullptr;
        }
    }
}

} // namespace oz
