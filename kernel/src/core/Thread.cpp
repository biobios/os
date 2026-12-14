#include "core/Thread.hpp"
#include "core/CpuLocal.hpp"
#include "core/Capability.hpp"
#include "core/Endpoint.hpp"
#include "core/Notification.hpp"
#include "core/Baton.hpp"
#include "core/IRQHandler.hpp"
#include "core/PageTableObject.hpp"
#include "core/Kernel.hpp"
#include "core/Scheduler.hpp"
#include "core/CartesianTree.hpp"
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
    if (!t->is_ipc_blocked() && t->state != ThreadState::Blocked) return;
    t->state = ThreadState::Runnable;
}

void unblock_thread(Thread* t) {
    if (!t) return;
    BatonNotifyTx tx(resolve_notify_baton(t->get_active_baton()));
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
                while (val > 0) { tmp[tpos++] = '0' + (val % 10); val /= 10; }
                while (tpos > 0) buf[pos++] = tmp[--tpos];
            }
            buf[pos] = '\0';
            dprint(buf);
            dprint("] state=");
            switch (t->state) {
                case ThreadState::Runnable: dprint("Runnable"); break;
                case ThreadState::BlockedOnRecv: dprint("BlockedOnRecv"); break;
                case ThreadState::BlockedOnCall: dprint("BlockedOnCall"); break;
                case ThreadState::Blocked: dprint("Blocked"); break;
                case ThreadState::BlockedOnFault: dprint("BlockedOnFault"); break;
                default: dprint("Unknown"); break;
            }
            dprint(" is_blocked=");
            dprint(t->is_blocked() ? "1" : "0");
            dprint("\n\r");
        }
    }
}

Thread::Thread(std::uint64_t id, PhysicalAddress<PageTable> pml4_phys)
    : id(id), state(ThreadState::Runnable), pml4_phys(pml4_phys) {
    init_user_context(0, 0);
    register_thread(this);
}

void promote_call_subchain(CallNode* new_root) {
    if (!new_root) return;
    BatonNotifyTx tx(new_root->own_baton);
    new_root->call_prev = nullptr;
    if (new_root->call_next == nullptr) {
        new_root->call_root = nullptr;
        if (new_root->own_baton) {
            new_root->own_baton->thread = as_thread(new_root);
        }
        return;
    }

    CallNode* leaf = new_root;
    for (CallNode* p = new_root; p != nullptr; p = p->call_next) {
        p->call_root = new_root;
        leaf = p;
    }
    if (new_root->own_baton) {
        new_root->own_baton->thread = as_thread(leaf);
    }
}

std::int64_t cut_call_chain_after(CallNode* s, Thread* cur, DispatchDecision* out_dispatch) {
    if (out_dispatch) {
        *out_dispatch = {};
    }
    if (!s || !s->call_next) {
        return SYS_ERR_INVALID_STATE;
    }

    Scheduler* sched = g_scheduler_ptr;
    Baton* b = get_call_chain_baton(s);
    Thread* leaf = as_thread(find_call_leaf(s));

    if (s->is_virtual_irq) {
        CallNode* child = s->call_next;
        s->call_next = nullptr;
        s->call_root = nullptr;
        if (b) {
            b->thread = nullptr;
            b->state = BatonState::IDLE;
        }
        promote_call_subchain(child);
        return 0;
    }

    bool self_leaf_handback = (cur != nullptr && cur == leaf &&
                               b != nullptr && sched != nullptr &&
                               sched->current_domain->running_baton == b);
    if (b != nullptr) {
        if (b->state == BatonState::WAIT_RETURN || b->state == BatonState::WAIT_START) {
            return SYS_ERR_BUSY;
        }
        if (b->state == BatonState::RUNNING && !self_leaf_handback) {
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

    if (out_dispatch && self_leaf_handback) {
        *out_dispatch = {s_thread};
    }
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
    bool handled_running_baton = false;

    // Step 1: Downstream children exist
    if (t->call_next != nullptr) {
        CallNode* child = t->call_next;
        Baton* call_b = get_call_chain_baton(t);
        Thread* leaf = as_thread(find_call_leaf(t));
        t->call_next = nullptr;

        if (t->call_prev == nullptr) {
            // t was root of the call chain
            t->call_root = nullptr;
            if (call_b) {
                BatonChainLocation loc = locate_baton_chain(call_b);
                if (sched && loc.domain == sched->current_domain && loc.domain->running_baton == call_b) {
                    CpuLocal& cpu = get_cpu_local();
                    Thread* charge_t = (cpu.current_thread && cpu.current_thread->last_switched_in != 0)
                                           ? cpu.current_thread
                                           : (leaf ? leaf : t);
                    std::uint64_t consumed_us = sched->chargeActiveChain(charge_t, now);
                    if (charge_t) {
                        charge_t->last_switched_in = 0;
                    }
                    cartesianPopLeaf(loc.domain->cartesian_root, call_b);
                    Baton* caller_b = call_b->caller_baton;
                    if (caller_b == nullptr) {
                        call_b->owner_domain = nullptr;
                    }
                    call_b->state = BatonState::IDLE;
                    call_b->thread = nullptr;
                    call_b->caller_baton = nullptr;
                    Thread* next = sched->unwindToValidCaller(caller_b, SchedReason::ORPHANED, consumed_us, now);
                    if (set_pending_decision) {
                        sched->pending_destruction_decision = {next};
                    }
                    handled_running_baton = true;
                } else if (sched && loc.domain != nullptr && loc.domain != sched->current_domain &&
                           loc.domain->running_baton == call_b) {
                    cartesianPopLeaf(loc.domain->cartesian_root, call_b);
                    Baton* caller_b = call_b->caller_baton;
                    if (caller_b == nullptr) {
                        call_b->owner_domain = nullptr;
                    }
                    call_b->state = BatonState::IDLE;
                    call_b->thread = nullptr;
                    call_b->caller_baton = nullptr;
                    sched->unwindPausedDomain(loc.domain, caller_b, SchedReason::ORPHANED, 0);
                } else if (loc.frozen_root != nullptr && loc.frozen_root != call_b &&
                           loc.frozen_root->tail_baton == call_b) {
                    unwind_frozen_tail(loc.frozen_root, call_b, SchedReason::ORPHANED, 0);
                    call_b->state = BatonState::IDLE;
                    call_b->thread = nullptr;
                } else {
                    if ((call_b->state == BatonState::WAIT_RETURN || call_b->state == BatonState::WAIT_START) &&
                        call_b->thread != t) {
                        orphan_baton_waiter(call_b->thread);
                    }
                    call_b->thread = nullptr;
                }
            }
            if (t->own_baton == call_b) {
                t->own_baton = nullptr;
            }
        }
        promote_call_subchain(child);
    }

    // Step 2: Upstream caller exists
    if (t->call_prev != nullptr) {
        CallNode* caller_node = t->call_prev;
        Baton* call_b = get_call_chain_baton(t);
        if (caller_node->is_virtual_irq) {
            IRQHandler* irq = IRQHandler::from_virtual_root(caller_node);
            if (irq && irq->inflight_handler == t) {
                irq->inflight_handler = nullptr;
            }
            if (call_b && call_b->state == BatonState::WAIT_RETURN) {
                if (call_b->thread != nullptr && call_b->thread != t &&
                    call_b->thread->trap_frame.trap_num == TRAP_NUM_SYSCALL) {
                    set_baton_switch_result(call_b->thread, SchedReason::ORPHANED, 0);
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
                    BatonChainLocation loc = locate_baton_chain(call_b);
                    if (sched && loc.domain == sched->current_domain && loc.domain->running_baton == call_b) {
                        CpuLocal& cpu = get_cpu_local();
                        Thread* charge_t = (cpu.current_thread && cpu.current_thread->last_switched_in != 0)
                                               ? cpu.current_thread
                                               : (call_b->thread ? call_b->thread : t);
                        Thread* next = sched->popBatonAndReturnToCaller(
                            charge_t, call_b, SchedReason::ORPHANED, now, 0, false, true);
                        handled_running_baton = true;
                        if (set_pending_decision) {
                            sched->pending_destruction_decision = {next};
                        }
                    } else if (sched && loc.domain != nullptr && loc.domain != sched->current_domain &&
                               loc.domain->running_baton == call_b) {
                        cartesianPopLeaf(loc.domain->cartesian_root, call_b);
                        if (call_b->caller_baton == nullptr) {
                            call_b->owner_domain = nullptr;
                        }
                        Baton* caller_b = call_b->caller_baton;
                        call_b->caller_baton = nullptr;
                        call_b->state = BatonState::IDLE;
                        call_b->thread = nullptr;
                        sched->unwindPausedDomain(loc.domain, caller_b, SchedReason::ORPHANED, 0);
                    } else {
                        call_b->thread = nullptr;
                        call_b->state = BatonState::IDLE;
                    }
                }
            }
            cleanup_t_if_alive();
            return handled_running_baton;
        }

        caller_node->call_next = nullptr;
        if (caller_node->call_prev == nullptr) {
            caller_node->call_root = nullptr;
        }
        t->call_prev = nullptr;
        t->call_root = nullptr;

        Thread* caller = as_thread(caller_node);
        std::uint64_t caller_id = caller ? caller->id : 0;
        BatonNotifyTx call_tx(resolve_notify_baton(call_b));
        if (call_b) {
            call_b->thread = caller;
        }
        if (caller) {
            consume_or_release_recv_placeholder(caller);
            if (caller->trap_frame.trap_num == TRAP_NUM_SYSCALL) {
                set_ipc_status_only(caller, static_cast<std::uint64_t>(SYS_ERR_CANCELLED));
                oz::unblock_thread_raw(caller);
            } else {
                enter_blocked_on_fault_from_ipc_cancel(caller);
            }
        }
        call_tx.commit();

        BatonChainLocation loc = locate_baton_chain(call_b);
        bool call_b_is_current_running = (call_b != nullptr && sched &&
                                          loc.domain == sched->current_domain &&
                                          loc.domain->running_baton == call_b);
        bool call_b_is_paused_running  = (call_b != nullptr && sched &&
                                          loc.domain != nullptr && loc.domain != sched->current_domain &&
                                          loc.domain->running_baton == call_b);
        bool call_b_is_frozen_tail     = (call_b != nullptr &&
                                          loc.frozen_root != nullptr && loc.frozen_root != call_b &&
                                          loc.frozen_root->tail_baton == call_b);

        if (caller) {
            cleanup_ipc_send_slot(caller);
        }
        bool caller_alive = (caller_id != 0 && get_thread_by_id(caller_id) == caller);
        loc = locate_baton_chain(call_b);
        bool still_current_running = (call_b != nullptr && sched &&
                                      loc.domain == sched->current_domain &&
                                      loc.domain->running_baton == call_b);
        bool still_paused_running  = (call_b != nullptr && sched &&
                                      loc.domain != nullptr && loc.domain != sched->current_domain &&
                                      loc.domain->running_baton == call_b);
        bool still_frozen_tail     = (call_b != nullptr &&
                                      loc.frozen_root != nullptr && loc.frozen_root != call_b &&
                                      loc.frozen_root->tail_baton == call_b);

        bool was_running_anywhere = call_b_is_current_running || call_b_is_paused_running || call_b_is_frozen_tail;
        bool is_running_anywhere  = still_current_running || still_paused_running || still_frozen_tail;

        if (was_running_anywhere && !is_running_anywhere) {
            if (call_b_is_current_running) {
                handled_running_baton = true;
            }
        } else if (still_current_running) {
            handled_running_baton = true;
            if (set_pending_decision && sched) {
                Thread* safe_caller = caller_alive ? caller : nullptr;
                if (safe_caller && safe_caller->is_dispatchable()) {
                    CpuLocal& cpu = get_cpu_local();
                    if (t == cpu.current_thread && t->last_switched_in != 0) {
                        sched->chargeActiveChain(t, now);
                        t->last_switched_in = 0;
                    }
                    sched->pending_destruction_decision = {safe_caller};
                } else {
                    CpuLocal& cpu = get_cpu_local();
                    Thread* charge_t = (cpu.current_thread && cpu.current_thread->last_switched_in != 0)
                                           ? cpu.current_thread
                                           : t;
                    Thread* next = sched->popBatonAndReturnToCaller(
                        charge_t, call_b, safe_caller ? SchedReason::BLOCKED : SchedReason::ORPHANED,
                        now, 0, false, safe_caller == nullptr);
                    sched->pending_destruction_decision = {next};
                }
            }
        } else if (still_paused_running) {
            Thread* safe_caller = caller_alive ? caller : nullptr;
            if (!safe_caller || !safe_caller->is_dispatchable()) {
                cartesianPopLeaf(loc.domain->cartesian_root, call_b);
                if (call_b->caller_baton == nullptr) {
                    call_b->owner_domain = nullptr;
                }
                Baton* caller_b = call_b->caller_baton;
                call_b->caller_baton = nullptr;
                call_b->state = BatonState::IDLE;
                if (!safe_caller) {
                    call_b->thread = nullptr;
                }
                sched->unwindPausedDomain(loc.domain, caller_b,
                                          safe_caller ? SchedReason::BLOCKED : SchedReason::ORPHANED, 0);
            }
        } else if (still_frozen_tail) {
            Thread* safe_caller = caller_alive ? caller : nullptr;
            if (!safe_caller || !safe_caller->is_dispatchable()) {
                unwind_frozen_tail(loc.frozen_root, call_b,
                                   safe_caller ? SchedReason::BLOCKED : SchedReason::ORPHANED, 0);
            }
        }
    }

    cleanup_t_if_alive();
    return handled_running_baton;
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

    remove_thread_from_all_notifications(this);

    for (std::size_t i = 0; i < 256; ++i) {
        if (g_irq_handlers[i].inflight_handler == this) {
            g_irq_handlers[i].inflight_handler = nullptr;
        }
    }

    if (sched) {
        bool chain_handled = teardown_call_chain_on_death(this, true);
        if (!chain_handled) {
            Baton* b = this->get_active_baton();
            BatonChainLocation loc = locate_baton_chain(b);
            if (b && loc.domain == sched->current_domain && loc.domain->running_baton == b) {
                std::uint64_t now = oz::x86_64::rdtsc();
                Thread* charge_t = (is_self && this->last_switched_in != 0) ? this : nullptr;
                std::uint64_t consumed_us = sched->chargeActiveChain(charge_t, now);
                if (charge_t) {
                    charge_t->last_switched_in = 0;
                }
                cartesianPopLeaf(loc.domain->cartesian_root, b);
                b->state = BatonState::IDLE;
                Baton* caller_b = b->caller_baton;
                if (caller_b == nullptr) {
                    b->owner_domain = nullptr;
                }
                b->caller_baton = nullptr;
                b->thread = nullptr;
                Thread* next = sched->unwindToValidCaller(caller_b, SchedReason::ORPHANED, consumed_us, now);
                if (is_self) {
                    sched->pending_destruction_decision = {next};
                }
            } else if (b && loc.domain != nullptr && loc.domain != sched->current_domain &&
                       loc.domain->running_baton == b) {
                cartesianPopLeaf(loc.domain->cartesian_root, b);
                b->state = BatonState::IDLE;
                Baton* caller_b = b->caller_baton;
                if (caller_b == nullptr) {
                    b->owner_domain = nullptr;
                }
                b->caller_baton = nullptr;
                b->thread = nullptr;
                sched->unwindPausedDomain(loc.domain, caller_b, SchedReason::ORPHANED, 0);
            } else if (b && loc.frozen_root != nullptr && loc.frozen_root != b &&
                       loc.frozen_root->tail_baton == b) {
                unwind_frozen_tail(loc.frozen_root, b, SchedReason::ORPHANED, 0);
                b->state = BatonState::IDLE;
                b->thread = nullptr;
                if (is_self && sched->pending_destruction_decision.next == nullptr) {
                    sched->pending_destruction_decision = {nullptr};
                }
            } else if (is_self && sched->pending_destruction_decision.next == nullptr) {
                sched->pending_destruction_decision = {nullptr};
            }
        }
    }

    if (this->own_baton) {
        if (this->own_baton->thread == this) {
            this->own_baton->thread = nullptr;
        }
        this->own_baton = nullptr;
    }

    if (is_self) {
        cpu.current_thread = nullptr;
        cpu.current_trap_frame_end = 0;
        oz::x86_64::setKernelStack(0);
    }

    unbind_thread_from_all_batons(this);

    // キャッシュを先行クリアして内部 CSlot 解放フックの再入退避を防ぐ
    this->pml4_phys = PhysicalAddressProvider::nullPhysicalAddress<PageTable>();
    this->fault_ep_mask = 0;
    if (!own_baton_cslot.is_null()) {
        cdt_remove_and_reparent(&own_baton_cslot);
    }
    if (!sched_notif_cslot.is_null()) {
        cdt_remove_and_reparent(&sched_notif_cslot);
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
    std::uintptr_t my_phys = old_pt->phys_addr();
    if (t->pml4_phys.get() != my_phys) return;

    t->pml4_phys = PhysicalAddressProvider::nullPhysicalAddress<PageTable>();
    if ((x86_64::readCR3() & ~0xFFFULL) == (my_phys & ~0xFFFULL)) {
        Kernel::instance().getKernelSpace().activate();
    }
}

void Thread::signal_fault_notif() {
    Notification* n = get_fault_notif();
    std::uint64_t b = get_fault_notif_badge();
    if (n && b != 0) {
        n->signal(b);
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
        t->trap_frame.trap_num != TRAP_NUM_SYSCALL) {
        old_ep->remove_send_waiter(t);
        t->blocking_ep = nullptr;
        enter_blocked_on_fault_from_ipc_cancel(t);
    }
}

void Thread::on_own_baton_cslot_released(Thread* t, Baton* old_baton) {
    if (!t || !old_baton) return;
    if (t->own_baton != old_baton) return;
    if (old_baton->state != BatonState::IDLE) {
        old_baton->detach_from_execution();
        t->own_baton = nullptr;
    } else {
        t->own_baton = nullptr;
        Thread* leaf = as_thread(find_call_leaf(t));
        if (old_baton->thread == t || (leaf != nullptr && old_baton->thread == leaf)) {
            BatonNotifyTx tx(old_baton);
            old_baton->thread = nullptr;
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
    consume_or_release_recv_placeholder(this);
    return true;
}

bool Thread::cancel_ipc_raw() {
    if (!detach_ipc_wait_state()) {
        return false;
    }
    complete_ipc_cancel_status(this, static_cast<int>(SYS_ERR_CANCELLED));
    oz::unblock_thread_raw(this);
    cleanup_ipc_send_slot(this);
    return true;
}

bool Thread::cancel_ipc() {
    if (!detach_ipc_wait_state()) {
        return false;
    }
    complete_ipc_cancel_status(this, static_cast<int>(SYS_ERR_CANCELLED));
    oz::unblock_thread(this);
    cleanup_ipc_send_slot(this);
    return true;
}

} // namespace oz
