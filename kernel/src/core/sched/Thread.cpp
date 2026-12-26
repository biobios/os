#include "core/sched/Thread.hpp"
#include "core/sched/CpuLocal.hpp"
#include "core/cap/Capability.hpp"
#include "core/ipc/Endpoint.hpp"
#include "core/ipc/Notification.hpp"
#include "core/sched/SchedNode.hpp"
#include "core/mem/PageTableObject.hpp"
#include "core/Kernel.hpp"
#include "core/sched/Scheduler.hpp"
#include "core/KernelUtils.hpp"
#include "arch/x86_64/CpuContext.hpp"
#include "arch/x86_64/MmuOps.hpp"
#include "hardware/x86_64.hpp"
#include "utils/utils.hpp"

namespace oz {

void unblock_thread_raw(Thread* t) {
    if (!t) return;
    if (!t->is_ipc_blocked()) return;
    t->state = ThreadState::Runnable;
}

void unblock_thread(Thread* t) {
    if (!t) return;
    SchedNodeNotifyTx tx(resolve_notify_sched_node(t->get_active_sched()));
    unblock_thread_raw(t);
}

Thread* get_current_context() {
    return get_cpu_local().current_thread;
}

Thread::Thread(std::uint64_t id)
    : ObjectHeader(KernelObjectKind::TCB), id(id), state(ThreadState::Runnable) {
    init_user_context(0, 0);
}

void promote_call_subchain(CallNode* new_root) {
    if (!new_root) return;
    SchedNodeNotifyTx tx(new_root->own_sched);
    new_root->call_prev = nullptr;
    if (new_root->call_next == nullptr) {
        new_root->call_root = nullptr;
        if (new_root->own_sched) {
            new_root->own_sched->thread = as_thread(new_root);
        }
        return;
    }

    CallNode* leaf = new_root;
    for (CallNode* p = new_root; p != nullptr; p = p->call_next) {
        p->call_root = new_root;
        leaf = p;
    }
    if (new_root->own_sched) {
        new_root->own_sched->thread = as_thread(leaf);
    }
}

std::int64_t cut_call_chain_after(CallNode* s, Thread* cur) {
    if (!s || !s->call_next) {
        return SYS_ERR_INVALID_STATE;
    }

    Scheduler* sched = g_scheduler_ptr;
    SchedNode* b = get_call_chain_sched(s);
    Thread* leaf = as_thread(find_call_leaf(s));

    bool self_leaf_handback = (cur != nullptr && cur == leaf &&
                               b != nullptr && sched != nullptr &&
                               sched->currentDomain()->running_sched == b);
    if (b != nullptr) {
        if (b->get_state() == SchedNodeState::WAIT_RETURN || b->is_frozen_root()) {
            return SYS_ERR_BUSY;
        }
        if (b->get_state() == SchedNodeState::RUNNING && !self_leaf_handback) {
            return SYS_ERR_BUSY;
        }
    }

    CallNode* child = s->call_next;
    s->call_next = nullptr;
    if (s->call_prev == nullptr) {
        s->call_root = nullptr;
    }

    Thread* s_thread = as_thread(s);
    if (b) {
        b->thread = s_thread;
    }

    promote_call_subchain(child);

    return 0;
}

bool teardown_call_chain_on_death(Thread* t, bool set_pending_decision) {
    if (!t) return false;
    RefPtr<Thread> t_pin = (t->get_ref_count() > 0) ? ref_from_this(t) : RefPtr<Thread>{};
    bool needs_cleanup_t = !t->ipc_send_slot.is_null();
    auto cleanup_t_if_alive = [&]() {
        if (needs_cleanup_t) {
            cleanup_ipc_send_slot(t, /*allow_auto_revoke=*/false);
        }
    };
    consume_or_release_recv_placeholder(t);
    Scheduler* sched = g_scheduler_ptr;
    std::uint64_t now = oz::x86_64::rdtsc();
    bool handled_running_sched = false;

    // Step 1: Downstream children exist
    if (t->call_next != nullptr) {
        CallNode* child = t->call_next;
        SchedNode* call_b = get_call_chain_sched(t);
        Thread* leaf = as_thread(find_call_leaf(t));
        t->call_next = nullptr;

        if (t->call_prev == nullptr) {
            // t was root of the call chain
            t->call_root = nullptr;
            if (call_b) {
                LeafDetachResult res = sched
                    ? sched->detachAndUnwindLeafSchedNode(
                          call_b, leaf ? leaf : t, UnwindReason::Orphaned, now,
                          /*orphan_thread=*/true, set_pending_decision)
                    : LeafDetachResult{};
                if (res.status == LeafDetachStatus::UnwoundCurrentDomain) {
                    handled_running_sched = true;
                } else if (res.status == LeafDetachStatus::NotLeaf) {
                    call_b->thread = nullptr;
                }
            }
            if (t->own_sched == call_b) {
                t->own_sched = nullptr;
            }
        }
        promote_call_subchain(child);
    }

    // Step 2: Upstream caller exists
    if (t->call_prev != nullptr) {
        CallNode* caller_node = t->call_prev;
        SchedNode* call_b = get_call_chain_sched(t);

        caller_node->call_next = nullptr;
        if (caller_node->call_prev == nullptr) {
            caller_node->call_root = nullptr;
        }
        t->call_prev = nullptr;
        t->call_root = nullptr;

        Thread* caller = as_thread(caller_node);
        RefPtr<Thread> caller_pin =
            (caller && caller->get_ref_count() > 0) ? ref_from_this(caller) : RefPtr<Thread>{};
        SchedNodeNotifyTx call_tx(resolve_notify_sched_node(call_b));
        if (call_b) {
            call_b->thread = caller;
        }
        if (caller) {
            consume_or_release_recv_placeholder(caller);
            if (!caller->is_in_fault_ipc()) {
                set_ipc_status_only(caller, static_cast<std::uint64_t>(SYS_ERR_CANCELLED));
                oz::unblock_thread_raw(caller);
            } else {
                enter_blocked_on_fault_from_ipc_cancel(caller);
            }
        }
        call_tx.commit();

        LeafSchedNodeKind before_kind = sched ? sched->classifyLeafSchedNode(call_b) : LeafSchedNodeKind::NotLeaf;

        if (caller) {
            cleanup_ipc_send_slot(caller, /*allow_auto_revoke=*/false);
        }
        bool caller_alive = false;
        bool caller_pending_drain_with_upstream = false;
        if (caller) {
            if (caller_pin) {
                caller_alive = (caller->get_ref_count() > 1);
                if (!caller_alive) {
                    caller_pending_drain_with_upstream =
                        is_in_destruction_drain() && (caller->call_prev != nullptr);
                    caller_pin.reset();
                }
            } else {
                // caller->get_ref_count() == 0: already queued in dead list during drain
                caller_pending_drain_with_upstream =
                    is_in_destruction_drain() && (caller->call_prev != nullptr);
            }
        }
        LeafSchedNodeKind after_kind = sched ? sched->classifyLeafSchedNode(call_b) : LeafSchedNodeKind::NotLeaf;

        if (before_kind != LeafSchedNodeKind::NotLeaf && after_kind == LeafSchedNodeKind::NotLeaf) {
            if (before_kind == LeafSchedNodeKind::CurrentDomainRunning) {
                handled_running_sched = true;
            }
        } else if (after_kind != LeafSchedNodeKind::NotLeaf) {
            if (!caller_alive && !caller_pending_drain_with_upstream && call_b && call_b->thread != caller) {
                if (after_kind == LeafSchedNodeKind::CurrentDomainRunning) {
                    handled_running_sched = true;
                }
            } else {
                Thread* safe_caller = (caller_alive || caller_pending_drain_with_upstream) ? caller : nullptr;
                if (after_kind == LeafSchedNodeKind::CurrentDomainRunning &&
                    safe_caller && safe_caller->is_dispatchable()) {
                    handled_running_sched = true;
                    if (set_pending_decision && sched) {
                        CpuLocal& cpu = get_cpu_local();
                        if (t == cpu.current_thread && t->last_switched_in != 0) {
                            sched->chargeAndPause(t, now);
                        }
                        sched->setPendingDestructionDecision({safe_caller});
                    }
                } else if (!safe_caller || !safe_caller->is_dispatchable()) {
                    if (sched) {
                        LeafDetachResult res = sched->detachAndUnwindLeafSchedNode(
                            call_b, t,
                            safe_caller ? UnwindReason::Blocked : UnwindReason::Orphaned,
                            now, /*orphan_thread=*/safe_caller == nullptr,
                            set_pending_decision);
                        if (res.status == LeafDetachStatus::UnwoundCurrentDomain) {
                            handled_running_sched = true;
                        }
                    }
                }
            }
        }
    }

    cleanup_t_if_alive();
    return handled_running_sched;
}

Thread::~Thread() {
    if (this->own_sched != nullptr) {
        kernel_panic("Thread::~Thread: destroyed while own_sched != nullptr");
    }
    if (!own_sched_cslot.is_null()) {
        kernel_panic("Thread::~Thread: destroyed while own_sched_cslot still bound");
    }

    Scheduler* sched = g_scheduler_ptr;
    if (sched && sched->pendingDestructionDecision().next == this) {
        sched->setPendingDestructionDecision({});
    }

    CpuLocal& cpu = get_cpu_local();
    bool is_self = (cpu.current_thread == this);

    detach_ipc_wait_state();
    ipc_wait_cslot.reset();
    while (consume_or_release_recv_placeholder(this)) {}
    cleanup_ipc_send_slot(this, /*allow_auto_revoke=*/false);

    if (sched) {
        bool chain_handled = teardown_call_chain_on_death(this, true);
        if (!chain_handled) {
            SchedNode* b = this->get_active_sched();
            LeafDetachResult res = b
                ? sched->detachAndUnwindLeafSchedNode(
                      b, nullptr, UnwindReason::Orphaned, oz::x86_64::rdtsc(),
                      /*orphan_thread=*/true, /*set_pending_decision=*/is_self)
                : LeafDetachResult{};
            if (res.status == LeafDetachStatus::NotLeaf && is_self &&
                sched->pendingDestructionDecision().next == nullptr) {
                sched->setPendingDestructionDecision({nullptr});
            }
        }
    }

    if (is_self) {
        cpu.current_thread = nullptr;
        cpu.current_trap_frame_end = 0;
        oz::arch::set_current_kernel_stack(0);
    }

    // 内部 CSlot 解放前にフォールトマスクをクリア
    this->fault_ep_mask = 0;
    ipc_wait_cslot.reset();
    fault_notif_cslot.reset();
    fault_ep_cslot.reset();
    vspace_cslot.reset();

    root_cslot.reset();
}

void Thread::on_vspace_cslot_released(Thread* t, PageTableObject* old_pt) {
    if (!t || !old_pt) return;
    PhysFrame my_phys = old_pt->phys_addr();
    if (t == get_cpu_local().current_thread &&
        arch::is_address_space_active(my_phys)) {
        Kernel::instance().getKernelSpace().activate();
    }
}

void Thread::signal_fault_notif() {
    Notification* n = get_fault_notif();
    NotifMask m = get_fault_notif_mask();
    if (n && m.non_zero()) {
        n->signal(m.lo, m.hi);
    }
}

void Thread::notify_or_log_fault() {
    if (get_fault_notif() != nullptr) {
        signal_fault_notif();
        return;
    }
    char hexBuf[17];
    dprint("[Kernel] Unhandled user fault -> BlockedOnFault: TID=");
    dprint_dec(id);
    dprint(" vec=");
    dprint_dec(trap_frame.trap_num);
    dprint(" RIP=0x");
    oz::utils::to_hex(trap_frame.rip, hexBuf);
    dprint(hexBuf);
    dprint(" RSP=0x");
    oz::utils::to_hex(trap_frame.rsp, hexBuf);
    dprint(hexBuf);
    dprint(" err=0x");
    oz::utils::to_hex(trap_frame.error_code, hexBuf);
    dprint(hexBuf);
    if (trap_frame.trap_num == 14) {
        dprint(" CR2=0x");
        oz::utils::to_hex(fault_addr, hexBuf);
        dprint(hexBuf);
    }
    dprint("\n\r");
}

void Thread::on_fault_ep_cslot_released(Thread* t, Endpoint* old_ep) {
    if (!t) return;
    t->fault_ep_mask = 0;
    if (!old_ep) return;
    if (t->state == ThreadState::BlockedOnCall && t->blocking_ep == old_ep &&
        t->is_in_fault_ipc()) {
        old_ep->remove_send_waiter(t);
        t->blocking_ep = nullptr;
        enter_blocked_on_fault_from_ipc_cancel(t);
    }
}

void Thread::detach_own_sched_binding() {
    RefPtr<Thread> self_pin = ref_from_this(this);
    SchedNode* old_sched = own_sched ? own_sched : get_bound_own_sched();
    RefPtr<SchedNode> sched_pin = old_sched ? ref_from_this(old_sched) : RefPtr<SchedNode>{};
    own_sched = nullptr;
    if (old_sched) {
        Thread* leaf = as_thread(find_call_leaf(this));
        if (old_sched->thread == this || (leaf != nullptr && old_sched->thread == leaf)) {
            old_sched->thread = nullptr;
        }
    }
    own_sched_cslot.reset();
    if (old_sched && old_sched->get_bound_tcb() == this) {
        old_sched->tcb_cslot.reset();
    }
}

void Thread::on_own_sched_cslot_released(Thread* t, SchedNode* old_sched) {
    on_own_sched_binding_released(t, old_sched);
}

void Thread::on_own_sched_binding_released(Thread* t, SchedNode* old_sched) {
    if (!t || !old_sched || t->own_sched != old_sched) return;

    RefPtr<Thread> thread_pin = ref_from_this(t);
    RefPtr<SchedNode> sched_pin = ref_from_this(old_sched);

    t->own_sched = nullptr;

    Thread* leaf = as_thread(find_call_leaf(t));
    const bool owns_thread_ptr = (old_sched->thread == t || (leaf != nullptr && old_sched->thread == leaf));

    if (old_sched->get_state() == SchedNodeState::RUNNING) {
        Scheduler& sched = Kernel::instance().getScheduler();
        LeafDetachResult res = sched.detachAndUnwindLeafSchedNode(
            old_sched, old_sched->thread, UnwindReason::Orphaned, oz::x86_64::rdtsc(),
            /*orphan_thread=*/true, /*set_pending_decision=*/true);
        if (res.status == LeafDetachStatus::NotLeaf && owns_thread_ptr) {
            old_sched->thread = nullptr;
        }
    } else if (old_sched->get_state() == SchedNodeState::WAIT_RETURN || old_sched->is_frozen_root()) {
        if (owns_thread_ptr) {
            old_sched->thread = nullptr;
        }
    } else {
        if (owns_thread_ptr) {
            SchedNodeNotifyTx tx(old_sched);
            old_sched->thread = nullptr;
        }
    }

    if (t->get_bound_own_sched() == old_sched) {
        t->own_sched_cslot.reset();
    }
    if (old_sched->get_bound_tcb() == t) {
        old_sched->tcb_cslot.reset();
    }
}

bool Thread::detach_ipc_wait_state() {
    if (!is_ipc_blocked()) {
        return false;
    }
    if (blocking_ep) {
        if (state == ThreadState::BlockedOnRecv) {
            blocking_ep->remove_recv_waiter(this);
        } else if (state == ThreadState::BlockedOnCall) {
            blocking_ep->remove_send_waiter(this);
        }
        blocking_ep = nullptr;
    }
    if (blocking_notif) {
        blocking_notif->remove_waiter(this);
        blocking_notif = nullptr;
    }
    ipc_wait_cslot.reset();
    consume_or_release_recv_placeholder(this);
    return true;
}

bool Thread::cancel_ipc_raw() {
    const bool was_notif = (state == ThreadState::BlockedOnNotif);
    if (!detach_ipc_wait_state()) {
        return false;
    }
    if (was_notif) {
        set_invocation_result_words(this, static_cast<std::uint64_t>(SYS_ERR_CANCELLED), 0, 0);
    } else {
        complete_ipc_cancel_status(this, static_cast<int>(SYS_ERR_CANCELLED));
    }
    oz::unblock_thread_raw(this);
    cleanup_ipc_send_slot(this, /*allow_auto_revoke=*/false);
    return true;
}

bool Thread::cancel_ipc(bool allow_auto_revoke) {
    const bool was_notif = (state == ThreadState::BlockedOnNotif);
    if (!detach_ipc_wait_state()) {
        return false;
    }
    if (was_notif) {
        set_invocation_result_words(this, static_cast<std::uint64_t>(SYS_ERR_CANCELLED), 0, 0);
    } else {
        complete_ipc_cancel_status(this, static_cast<int>(SYS_ERR_CANCELLED));
    }
    oz::unblock_thread(this);
    cleanup_ipc_send_slot(this, allow_auto_revoke);
    return true;
}

} // namespace oz
