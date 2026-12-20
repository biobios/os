#include "core/Thread.hpp"
#include "core/CpuLocal.hpp"
#include "core/Capability.hpp"
#include "core/Endpoint.hpp"
#include "core/Notification.hpp"
#include "core/SchedNode.hpp"
#include "core/IRQHandler.hpp"
#include "core/PageTableObject.hpp"
#include "core/Kernel.hpp"
#include "core/Scheduler.hpp"
#include "core/KernelUtils.hpp"
#include "hardware/x86_64.hpp"
#include "utils/utils.hpp"

namespace oz {

static Thread* s_thread_list_head = nullptr;

struct ThreadIterFrame {
    Thread* next;
    ThreadIterFrame* prev;
};
static ThreadIterFrame* s_active_thread_iters = nullptr;

void register_thread(Thread* t) {
    if (!t || t->is_registered_) return;
    t->reg_prev_ = nullptr;
    t->reg_next_ = s_thread_list_head;
    if (s_thread_list_head) {
        s_thread_list_head->reg_prev_ = t;
    }
    s_thread_list_head = t;
    t->is_registered_ = true;
}

void for_each_registered_thread_impl(void (*callback)(Thread*, void*), void* data) {
    if (!callback) return;
    ThreadIterFrame frame{s_thread_list_head, s_active_thread_iters};
    s_active_thread_iters = &frame;
    while (frame.next != nullptr) {
        Thread* t = frame.next;
        frame.next = t->reg_next_;
        callback(t, data);
    }
    s_active_thread_iters = frame.prev;
}

void unregister_thread(Thread* t) {
    if (!t || !t->is_registered_) return;
    for (ThreadIterFrame* f = s_active_thread_iters; f != nullptr; f = f->prev) {
        if (f->next == t) {
            f->next = t->reg_next_;
        }
    }
    if (t->reg_prev_) {
        t->reg_prev_->reg_next_ = t->reg_next_;
    } else if (s_thread_list_head == t) {
        s_thread_list_head = t->reg_next_;
    }
    if (t->reg_next_) {
        t->reg_next_->reg_prev_ = t->reg_prev_;
    }
    t->reg_prev_ = nullptr;
    t->reg_next_ = nullptr;
    t->is_registered_ = false;
}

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

Thread* get_thread_by_id(std::uint64_t id) {
    if (id == 0) return nullptr;
    for (Thread* t = s_thread_list_head; t != nullptr; t = t->reg_next_) {
        if (t->id == id) {
            return t;
        }
    }
    return nullptr;
}

void dump_threads() {
    dprint("[Sched Dump] Registered threads:\n\r");
    for (Thread* t = s_thread_list_head; t != nullptr; t = t->reg_next_) {
        if (t->id != 0) {
            dprint("  [TID ");
            char buf[16];
            int pos = 0;
            std::uint64_t val = t->id;
            if (val == 0) buf[pos++] = '0';
            else {
                char tmp[16];
                int tpos = 0;
                while (val > 0) { tmp[tpos++] = static_cast<char>('0' + (val % 10)); val /= 10; }
                while (tpos > 0) buf[pos++] = tmp[--tpos];
            }
            buf[pos] = '\0';
            dprint(buf);
            dprint("] state=");
            switch (t->state) {
                case ThreadState::Runnable: dprint("Runnable"); break;
                case ThreadState::BlockedOnRecv: dprint("BlockedOnRecv"); break;
                case ThreadState::BlockedOnCall: dprint("BlockedOnCall"); break;
                case ThreadState::BlockedOnNotif: dprint("BlockedOnNotif"); break;
                case ThreadState::BlockedOnFault: dprint("BlockedOnFault"); break;
                default: dprint("Unknown"); break;
            }
            dprint(" is_blocked=");
            dprint(t->is_blocked() ? "1" : "0");
            dprint("\n\r");
        }
    }
}

Thread::Thread(std::uint64_t id)
    : ObjectHeader(KernelObjectKind::TCB), id(id), state(ThreadState::Runnable) {
    init_user_context(0, 0);
    register_thread(this);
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

    if (s->is_virtual_irq()) {
        CallNode* child = s->call_next;
        s->call_next = nullptr;
        s->call_root = nullptr;
        if (b) {
            b->reset_to_wait_start(/*clear_remaining=*/false);
        }
        promote_call_subchain(child);
        return 0;
    }

    bool self_leaf_handback = (cur != nullptr && cur == leaf &&
                               b != nullptr && sched != nullptr &&
                               sched->current_domain->running_sched == b);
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
    std::uint64_t t_id = t->id;
    bool needs_cleanup_t = !t->ipc_send_slot.is_null();
    auto cleanup_t_if_alive = [&]() {
        if (needs_cleanup_t && t_id != 0 && get_thread_by_id(t_id) == t) {
            cleanup_ipc_send_slot(t);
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
                          call_b, leaf ? leaf : t, SchedReason::ORPHANED, now,
                          /*orphan_thread=*/true, set_pending_decision)
                    : LeafDetachResult{};
                if (res.status == LeafDetachStatus::UnwoundCurrentDomain) {
                    handled_running_sched = true;
                } else if (res.status == LeafDetachStatus::NotLeaf) {
                    if ((call_b->get_state() == SchedNodeState::WAIT_RETURN || call_b->is_frozen_root()) &&
                        call_b->thread != t) {
                        orphan_sched_node_waiter(call_b->thread);
                    }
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
        if (caller_node->is_virtual_irq()) {
            IRQHandler* irq = IRQHandler::from_virtual_root(caller_node);
            if (irq && irq->inflight_handler == t) {
                irq->inflight_handler = nullptr;
            }
            if (call_b && call_b->get_state() == SchedNodeState::WAIT_RETURN) {
                if (call_b->thread != nullptr && call_b->thread != t &&
                    !call_b->thread->is_in_fault_ipc()) {
                    set_sched_node_switch_result(call_b->thread, SchedReason::ORPHANED, 0);
                }
                caller_node->call_next = nullptr;
                caller_node->call_root = nullptr;
                t->call_prev = nullptr;
                t->call_root = nullptr;
                call_b->thread = nullptr;
            } else {
                caller_node->call_next = nullptr;
                caller_node->call_root = nullptr;
                t->call_prev = nullptr;
                t->call_root = nullptr;
                if (call_b) {
                    LeafDetachResult res = sched
                        ? sched->detachAndUnwindLeafSchedNode(
                              call_b, call_b->thread ? call_b->thread : t,
                              SchedReason::ORPHANED, now,
                              /*orphan_thread=*/true, set_pending_decision)
                        : LeafDetachResult{};
                    if (res.status == LeafDetachStatus::UnwoundCurrentDomain) {
                        handled_running_sched = true;
                    } else if (res.status == LeafDetachStatus::NotLeaf) {
                        call_b->reset_to_wait_start(/*clear_remaining=*/false);
                    }
                }
            }
            cleanup_t_if_alive();
            return handled_running_sched;
        }

        caller_node->call_next = nullptr;
        if (caller_node->call_prev == nullptr) {
            caller_node->call_root = nullptr;
        }
        t->call_prev = nullptr;
        t->call_root = nullptr;

        Thread* caller = as_thread(caller_node);
        std::uint64_t caller_id = caller ? caller->id : 0;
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
            cleanup_ipc_send_slot(caller);
        }
        bool caller_alive = (caller_id != 0 && get_thread_by_id(caller_id) == caller);
        LeafSchedNodeKind after_kind = sched ? sched->classifyLeafSchedNode(call_b) : LeafSchedNodeKind::NotLeaf;

        if (before_kind != LeafSchedNodeKind::NotLeaf && after_kind == LeafSchedNodeKind::NotLeaf) {
            if (before_kind == LeafSchedNodeKind::CurrentDomainRunning) {
                handled_running_sched = true;
            }
        } else if (after_kind != LeafSchedNodeKind::NotLeaf) {
            Thread* safe_caller = caller_alive ? caller : nullptr;
            if (after_kind == LeafSchedNodeKind::CurrentDomainRunning &&
                safe_caller && safe_caller->is_dispatchable()) {
                handled_running_sched = true;
                if (set_pending_decision && sched) {
                    CpuLocal& cpu = get_cpu_local();
                    if (t == cpu.current_thread && t->last_switched_in != 0) {
                        sched->chargeAndPause(t, now);
                    }
                    sched->pending_destruction_decision = {safe_caller};
                }
            } else if (!safe_caller || !safe_caller->is_dispatchable()) {
                if (sched) {
                    LeafDetachResult res = sched->detachAndUnwindLeafSchedNode(
                        call_b, t,
                        safe_caller ? SchedReason::BLOCKED : SchedReason::ORPHANED,
                        now, /*orphan_thread=*/safe_caller == nullptr,
                        set_pending_decision);
                    if (res.status == LeafDetachStatus::UnwoundCurrentDomain) {
                        handled_running_sched = true;
                    }
                }
            }
        }
    }

    cleanup_t_if_alive();
    return handled_running_sched;
}

Thread::~Thread() {
    unregister_thread(this);

    Scheduler* sched = g_scheduler_ptr;
    if (sched && sched->pending_destruction_decision.next == this) {
        sched->pending_destruction_decision = {};
    }

    CpuLocal& cpu = get_cpu_local();
    bool is_self = (cpu.current_thread == this);

    detach_ipc_wait_state();
    while (consume_or_release_recv_placeholder(this)) {}
    cleanup_ipc_send_slot(this);

    for (std::size_t i = 0; i < 256; ++i) {
        if (g_irq_handlers[i].inflight_handler == this) {
            g_irq_handlers[i].inflight_handler = nullptr;
        }
    }

    if (sched) {
        bool chain_handled = teardown_call_chain_on_death(this, true);
        if (!chain_handled) {
            SchedNode* b = this->get_active_sched();
            LeafDetachResult res = b
                ? sched->detachAndUnwindLeafSchedNode(
                      b, nullptr, SchedReason::ORPHANED, oz::x86_64::rdtsc(),
                      /*orphan_thread=*/true, /*set_pending_decision=*/is_self)
                : LeafDetachResult{};
            if (res.status == LeafDetachStatus::NotLeaf && is_self &&
                sched->pending_destruction_decision.next == nullptr) {
                sched->pending_destruction_decision = {nullptr};
            }
        }
    }

    if (this->own_sched) {
        if (this->own_sched->thread == this) {
            this->own_sched->thread = nullptr;
        }
        this->own_sched = nullptr;
    }

    if (is_self) {
        cpu.current_thread = nullptr;
        cpu.current_trap_frame_end = 0;
        oz::x86_64::setKernelStack(0);
    }

    // 内部 CSlot 解放前にフォールトマスクをクリア
    this->fault_ep_mask = 0;
    if (!own_sched_cslot.is_null()) {
        cdt_remove_and_reparent(&own_sched_cslot);
    }
    if (!fault_notif_cslot.is_null()) {
        cdt_remove_and_reparent(&fault_notif_cslot);
    }
    if (!fault_ep_cslot.is_null()) {
        cdt_remove_and_reparent(&fault_ep_cslot);
    }
    if (!vspace_cslot.is_null()) {
        cdt_remove_and_reparent(&vspace_cslot);
    }

    if (!root_cslot.is_null()) {
        cdt_remove_and_reparent(&root_cslot);
    }
}

void Thread::on_vspace_cslot_released(Thread* t, PageTableObject* old_pt) {
    if (!t || !old_pt) return;
    PhysFrame my_phys = old_pt->phys_addr();
    if (t == get_cpu_local().current_thread &&
        (x86_64::readCR3() & ~PAGE_MASK) == my_phys.raw()) {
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

void Thread::on_own_sched_cslot_released(Thread* t, SchedNode* old_sched) {
    if (!t || !old_sched) return;
    if (t->own_sched != old_sched) return;
    t->own_sched = nullptr;

    Thread* leaf = as_thread(find_call_leaf(t));
    const bool owns_thread_ptr = (old_sched->thread == t || (leaf != nullptr && old_sched->thread == leaf));

    if (old_sched->get_state() == SchedNodeState::RUNNING) {
        Scheduler& sched = Kernel::instance().getScheduler();
        LeafDetachResult res = sched.detachAndUnwindLeafSchedNode(
            old_sched, old_sched->thread, SchedReason::ORPHANED, oz::x86_64::rdtsc(),
            /*orphan_thread=*/true, /*set_pending_decision=*/true);
        if (res.status == LeafDetachStatus::NotLeaf && owns_thread_ptr) {
            old_sched->thread = nullptr;
        }
    } else if (old_sched->get_state() == SchedNodeState::WAIT_RETURN || old_sched->is_frozen_root()) {
        if (owns_thread_ptr) {
            orphan_sched_node_waiter(old_sched->thread);
            old_sched->thread = nullptr;
        }
    } else {
        if (owns_thread_ptr) {
            SchedNodeNotifyTx tx(old_sched);
            old_sched->thread = nullptr;
        }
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
    cleanup_ipc_send_slot(this);
    return true;
}

bool Thread::cancel_ipc() {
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
    cleanup_ipc_send_slot(this);
    return true;
}

} // namespace oz
