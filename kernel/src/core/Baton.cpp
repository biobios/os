#include "core/Baton.hpp"
#include "core/CpuLocal.hpp"
#include "core/Thread.hpp"
#include "core/Notification.hpp"
#include "core/IRQHandler.hpp"
#include "core/Scheduler.hpp"
#include "core/CartesianTree.hpp"
#include "core/Kernel.hpp"

namespace oz {

static Baton* s_baton_list_head = nullptr;

Baton::Baton()
    : ObjectHeader(KernelObjectKind::Baton) {
    reg_prev_ = nullptr;
    reg_next_ = s_baton_list_head;
    if (s_baton_list_head) {
        s_baton_list_head->reg_prev_ = this;
    }
    s_baton_list_head = this;
}

BatonChainLocation locate_baton_chain(Baton* b) {
    BatonChainLocation loc{};
    if (!b) return loc;
    Baton* curr = b;
    std::size_t depth = 0;
    while (curr->caller_baton != nullptr && depth < 64) {
        curr = curr->caller_baton;
        ++depth;
    }
    if (curr->caller_baton != nullptr) {
        kernel_panic("locate_baton_chain: chain depth exceeded 64");
    }
    loc.head = curr;
    if (curr->state == BatonState::WAIT_START) {
        loc.frozen_root = curr;
    } else if (curr->owner_domain != nullptr) {
        loc.domain = curr->owner_domain;
    }
    return loc;
}

Baton* find_frozen_root(Baton* b) {
    Baton* curr = b ? b->caller_baton : nullptr;
    while (curr) {
        if (curr->state == BatonState::WAIT_START) {
            return curr;
        }
        curr = curr->caller_baton;
    }
    return nullptr;
}

void remove_from_frozen_cartesian(Baton* root, Baton* target) {
    if (!root || !target) return;
    bool in_frozen_tree = (target->cartesian_parent != nullptr ||
                           target->cartesian_left != nullptr ||
                           target->cartesian_right != nullptr ||
                           root->sub_min_baton == target);
    if (!in_frozen_tree) return;

    cartesianPushDownPathTo(target);
    Baton* merged = cartesianZipMerge(target->cartesian_left, target->cartesian_right);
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
    if (root->sub_min_baton == target) {
        root->sub_min_baton = merged;
    }
    target->resetCartesian();
}

void unwind_frozen_tail(Baton* root, Baton* tail, SchedReason reason, std::uint64_t detail) {
    if (!root || !tail) return;
    BatonNotifyTx root_tx(root);

    remove_from_frozen_cartesian(root, tail);
    Baton* prev = tail->caller_baton;
    tail->caller_baton = nullptr;
    tail->callee_baton = nullptr;
    tail->state = BatonState::IDLE;

    auto is_valid_parent_thread = [](const Baton* p) -> bool {
        if (!p || !p->thread) return false;
        return p->thread->is_dispatchable();
    };

    while (prev != nullptr && prev != root) {
        if (is_valid_parent_thread(prev)) {
            break;
        }
        Thread* pt = prev->thread;
        SchedReason next_reason = SchedReason::ORPHANED;
        std::uint64_t next_detail = 0;
        if (!pt) {
            next_reason = SchedReason::ORPHANED;
        } else if (pt->is_blocked()) {
            next_reason = SchedReason::BLOCKED;
        } else {
            kernel_panic("Baton: non-dispatchable thread is not blocked");
        }
        remove_from_frozen_cartesian(root, prev);
        Baton* next_prev = prev->caller_baton;
        prev->caller_baton = nullptr;
        prev->callee_baton = nullptr;
        prev->state = BatonState::IDLE;
        if (prev->dispatch_state() == BatonDispatchState::Ready) {
            prev->signal_bound_notif();
        }
        prev = next_prev;
        reason = next_reason;
        detail = next_detail;
    }

    if (prev == nullptr || prev == root) {
        root->callee_baton = nullptr;
        root->tail_baton = nullptr;
        root->sub_min_baton = nullptr;
        root->state = BatonState::IDLE;
        if (root->thread) {
            Thread* rt = root->thread;
            if (rt->trap_frame.trap_num == TRAP_NUM_SYSCALL) {
                set_baton_switch_result(rt, reason, detail);
            }
        }
    } else {
        prev->callee_baton = nullptr;
        prev->state = BatonState::RUNNING;
        root->tail_baton = prev;
        if (prev->thread) {
            Thread* pt = prev->thread;
            if (pt->trap_frame.trap_num == TRAP_NUM_SYSCALL) {
                set_baton_switch_result(pt, reason, detail);
            }
        }
    }
}

void Baton::detach_from_execution() {
    Scheduler& sched = Kernel::instance().getScheduler();
    CpuLocal& cpu = get_cpu_local();
    bool is_active_on_current = (cpu.current_thread != nullptr &&
                                 cpu.current_thread->get_active_baton() == this);

    if (state == BatonState::WAIT_START) {
        // Case A: Frozen root B is destroyed -> push down frozen Cartesian subtree top-down,
        // then release all subordinate nodes in subchain.
        orphan_baton_waiter(thread);
        if (sub_min_baton) {
            Baton* stack[64];
            int sp = 0;
            stack[sp++] = sub_min_baton;
            while (sp > 0) {
                Baton* cur_sub = stack[--sp];
                cartesianPushDown(cur_sub);
                if (cur_sub->cartesian_right) {
                    if (sp >= 64) kernel_panic("Baton::detach_from_execution: cartesian stack overflow");
                    stack[sp++] = cur_sub->cartesian_right;
                }
                if (cur_sub->cartesian_left) {
                    if (sp >= 64) kernel_panic("Baton::detach_from_execution: cartesian stack overflow");
                    stack[sp++] = cur_sub->cartesian_left;
                }
            }
        }
        Baton* node = callee_baton;
        while (node != nullptr) {
            Baton* next_node = node->callee_baton;
            if (node->state == BatonState::WAIT_RETURN) {
                orphan_baton_waiter(node->thread);
            }
            node->resetCartesian();
            node->owner_domain = nullptr;
            node->caller_baton = nullptr;
            node->callee_baton = nullptr;
            node->tail_baton = nullptr;
            node->sub_min_baton = nullptr;
            node->state = BatonState::IDLE;
            if (node->dispatch_state() == BatonDispatchState::Ready) {
                node->signal_bound_notif();
            }
            node = next_node;
        }
        callee_baton = nullptr;
        tail_baton = nullptr;
        sub_min_baton = nullptr;
    } else {
        BatonChainLocation loc = locate_baton_chain(this);
        if (loc.frozen_root != nullptr) {
            // Case B: Node inside a frozen subchain is destroyed
            remove_from_frozen_cartesian(loc.frozen_root, this);
            if (this == loc.frozen_root->tail_baton) {
                unwind_frozen_tail(loc.frozen_root, this, SchedReason::ORPHANED, 0);
            } else {
                orphan_baton_waiter(thread);
                if (caller_baton) {
                    caller_baton->callee_baton = callee_baton;
                }
                if (callee_baton) {
                    callee_baton->caller_baton = caller_baton;
                }
            }
        } else if (loc.domain != nullptr) {
            BatonDomain* d = loc.domain;
            bool is_current_dom = (d == sched.current_domain);
            bool was_running_baton = (d->running_baton == this);

            std::uint64_t now = 0;
            std::uint64_t consumed_us = 0;
            if (is_current_dom && was_running_baton) {
                now = oz::x86_64::rdtsc();
                Thread* charge_t = (cpu.current_thread && cpu.current_thread->last_switched_in != 0)
                                       ? cpu.current_thread
                                       : thread;
                consumed_us = sched.chargeActiveChain(charge_t, now);
                if (charge_t) {
                    charge_t->last_switched_in = 0;
                }
            }

            bool in_cartesian = (cartesian_parent != nullptr || cartesian_left != nullptr ||
                                 cartesian_right != nullptr || d->cartesian_root == this);
            bool root_changed = (d->cartesian_root == this);
            if (in_cartesian) {
                cartesianPushDownPathTo(this);
                Baton* merged_child = cartesianZipMerge(cartesian_left, cartesian_right);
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
                if (is_current_dom && root_changed && !was_running_baton) {
                    sched.rearmLapicTimerFromCartesianRoot();
                }
            }

            Baton* caller_b = caller_baton;
            Baton* callee_b = callee_baton;
            if (caller_b) {
                caller_b->callee_baton = callee_b;
            }
            if (callee_b) {
                callee_b->caller_baton = caller_b;
            }
            if (caller_b == nullptr) {
                owner_domain = nullptr;
                if (callee_b) {
                    callee_b->owner_domain = d;
                }
            }

            if (was_running_baton) {
                if (caller_b) {
                    caller_b->callee_baton = nullptr;
                }
                if (is_current_dom) {
                    Thread* next = sched.unwindToValidCaller(caller_b, SchedReason::ORPHANED, consumed_us, now);
                    (void)is_active_on_current;
                    sched.pending_destruction_decision = {next};
                } else {
                    sched.unwindPausedDomain(d, caller_b, SchedReason::ORPHANED, 0);
                }
            } else {
                orphan_baton_waiter(thread);
            }
        }
    }

    owner_domain = nullptr;
    thread = nullptr;
    caller_baton = nullptr;
    callee_baton = nullptr;
    tail_baton = nullptr;
    sub_min_baton = nullptr;
    state = BatonState::IDLE;
}

Baton::~Baton() {
    if (reg_prev_) {
        reg_prev_->reg_next_ = reg_next_;
    } else if (s_baton_list_head == this) {
        s_baton_list_head = reg_next_;
    }
    if (reg_next_) {
        reg_next_->reg_prev_ = reg_prev_;
    }
    reg_prev_ = nullptr;
    reg_next_ = nullptr;

    detach_from_execution();

    for_each_registered_thread([this](Thread* t) {
        if (!t) return;
        if (t->own_baton == this) t->own_baton = nullptr;
    });

    Scheduler& sched = Kernel::instance().getScheduler();
    if (sched.base_domain.root_baton == this) {
        sched.base_domain.root_baton = nullptr;
    }
    if (!bound_notif_cslot.is_null()) {
        cdt_remove_and_reparent(&bound_notif_cslot);
    }
}

bool Baton::is_dispatch_ready() const {
    if (state == BatonState::IDLE) {
        return thread != nullptr &&
               thread->get_active_baton() == this &&
               thread->state == ThreadState::Runnable;
    }
    if (state == BatonState::WAIT_START) {
        return tail_baton != nullptr &&
               tail_baton->thread != nullptr &&
               tail_baton->thread->get_active_baton() == tail_baton &&
               tail_baton->thread->state == ThreadState::Runnable;
    }
    return false;
}

BatonDispatchState Baton::dispatch_state() const {
    if (is_in_chain()) {
        return BatonDispatchState::Active;
    }
    if (is_dispatch_ready()) {
        return BatonDispatchState::Ready;
    }
    return BatonDispatchState::Unready;
}

void Baton::signal_bound_notif() {
    Notification* n = get_bound_notification();
    std::uint64_t b = get_bound_badge();
    if (n && b != 0) {
        n->signal(b);
    }
}

void unbind_thread_from_all_batons(Thread* ctx) {
    if (!ctx) return;
    for (Baton* b = s_baton_list_head; b != nullptr; b = b->reg_next_) {
        if (b->thread == ctx) {
            b->thread = nullptr;
        }
    }
}

} // namespace oz
