#include "core/Thread.hpp"
#include "core/CpuLocal.hpp"
#include "core/Capability.hpp"
#include "core/Channel.hpp"
#include "core/Notification.hpp"
#include "core/Baton.hpp"
#include "core/IRQHandler.hpp"
#include "core/Scheduler.hpp"
#include "core/CartesianTree.hpp"
#include "core/KernelUtils.hpp"
#include "utils/utils.hpp"

namespace oz {

Thread* g_current_irq_thread = nullptr;

static constexpr std::size_t MAX_GLOBAL_THREADS = 512;
static Thread* s_thread_registry[MAX_GLOBAL_THREADS]{};

void register_thread(Thread* t) {
    if (!t) return;
    for (std::size_t i = 0; i < MAX_GLOBAL_THREADS; ++i) {
        if (!s_thread_registry[i] || s_thread_registry[i] == t) {
            s_thread_registry[i] = t;
            return;
        }
    }
}

void for_each_registered_thread_impl(void (*callback)(Thread*, void*), void* data) {
    if (!callback) return;
    for (std::size_t i = 0; i < MAX_GLOBAL_THREADS; ++i) {
        if (Thread* t = s_thread_registry[i]) {
            callback(t, data);
        }
    }
}

void unregister_thread(Thread* t) {
    if (!t) return;
    for (std::size_t i = 0; i < MAX_GLOBAL_THREADS; ++i) {
        if (s_thread_registry[i] == t) {
            s_thread_registry[i] = nullptr;
            return;
        }
    }
}

void unblock_thread_raw(Thread* t) {
    if (!t || t->is_dead()) return;
    t->state = (t->pml4_phys.get() == 0) ? ThreadState::Unconfigured : ThreadState::Runnable;
}

void unblock_thread(Thread* t) {
    if (!t || t->is_dead()) return;
    BatonNotifyTx tx(t->get_active_baton());
    unblock_thread_raw(t);
}

ExecutionContext* get_current_context() {
    return static_cast<ExecutionContext*>(get_cpu_local().current_thread);
}

Thread* get_thread_by_id(std::uint64_t id) {
    if (id == 0) return nullptr;
    for (std::size_t i = 0; i < MAX_GLOBAL_THREADS; ++i) {
        Thread* t = s_thread_registry[i];
        if (t && t->id == id && !t->is_dead()) {
            return t;
        }
    }
    return nullptr;
}

void dump_threads() {
    dprint("[Sched Dump] Registered threads:\n\r");
    for (std::size_t i = 0; i < MAX_GLOBAL_THREADS; ++i) {
        Thread* t = s_thread_registry[i];
        if (t && t->id != 0 && !t->is_dead()) {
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
                case ThreadState::Unconfigured: dprint("Unconfigured"); break;
                case ThreadState::Runnable: dprint("Runnable"); break;
                case ThreadState::BlockedOnRecv: dprint("BlockedOnRecv"); break;
                case ThreadState::BlockedOnCall: dprint("BlockedOnCall"); break;
                case ThreadState::Blocked: dprint("Blocked"); break;
                case ThreadState::Dead: dprint("Dead"); break;
                default: dprint("Unknown"); break;
            }
            dprint(" is_blocked=");
            dprint(t->is_blocked() ? "1" : "0");
            dprint("\n\r");
        }
    }
}

Thread::Thread(std::uint64_t id, PhysicalAddress<PageTable> pml4_phys)
    : ExecutionContext(id, pml4_phys) {
    register_thread(this);
}

void promote_call_subchain(CallNode* new_root) {
    if (!new_root) return;
    if (new_root->call_next == nullptr) {
        new_root->call_root = nullptr;
        if (new_root->own_baton) {
            BatonNotifyTx tx(new_root->own_baton);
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
        BatonNotifyTx tx(new_root->own_baton);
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

    bool self_leaf_handback = (cur != nullptr && cur == leaf &&
                               b != nullptr && sched != nullptr && sched->running_baton == b);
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
    child->call_prev = nullptr;
    if (s->call_prev == nullptr) {
        s->call_root = nullptr;
    }

    Thread* s_thread = as_thread(s);
    if (b) {
        b->thread = s_thread;
    }

    promote_call_subchain(child);

    if (out_dispatch && self_leaf_handback) {
        *out_dispatch = {s_thread, DispatchMode::Normal};
    }
    return 0;
}

bool teardown_call_chain_on_death(Thread* t, bool set_pending_decision) {
    if (!t) return false;
    Scheduler* sched = g_scheduler_ptr;
    std::uint64_t now = oz::x86_64::rdtsc();
    bool handled_running_baton = false;

    // Step 1: Downstream children exist
    if (t->call_next != nullptr) {
        CallNode* child = t->call_next;
        Baton* call_b = get_call_chain_baton(t);
        Thread* leaf = as_thread(find_call_leaf(t));
        t->call_next = nullptr;
        child->call_prev = nullptr;

        if (t->call_prev == nullptr) {
            // t was root of the call chain
            t->call_root = nullptr;
            if (call_b) {
                if (sched && sched->running_baton == call_b) {
                    std::uint64_t consumed_us = sched->computeAndDeductBatonBudget(leaf ? leaf : t, call_b, now);
                    cartesianPopLeaf(sched->cartesian_root, call_b);
                    call_b->state = BatonState::IDLE;
                    call_b->thread = nullptr;
                    Baton* caller_b = call_b->caller_baton;
                    call_b->caller_baton = nullptr;
                    Thread* next = sched->unwindToValidCaller(caller_b, SchedReason::ORPHANED, consumed_us);
                    if (set_pending_decision) {
                        sched->pending_destruction_decision = {next, DispatchMode::Normal};
                    }
                    handled_running_baton = true;
                } else if (call_b->state == BatonState::RUNNING && sched && sched->running_baton != call_b) {
                    if (Baton* frozen_root = find_frozen_root(call_b)) {
                        unwind_frozen_tail(frozen_root, call_b, SchedReason::ORPHANED, 0);
                    }
                    call_b->state = BatonState::IDLE;
                    call_b->thread = nullptr;
                } else {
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
        caller_node->call_next = nullptr;
        if (caller_node->call_prev == nullptr) {
            caller_node->call_root = nullptr;
        }
        t->call_prev = nullptr;
        t->call_root = nullptr;

        Thread* caller = as_thread(caller_node);
        BatonNotifyTx call_tx(call_b);
        if (call_b) {
            call_b->thread = caller;
        }
        if (caller) {
            if (caller->trap_frame.trap_num == TRAP_NUM_SYSCALL) {
                set_ipc_status_only(caller, static_cast<std::uint64_t>(SYS_ERR_CANCELLED));
            } else {
                caller->pending_fault_vector = 14;
            }
            oz::unblock_thread_raw(caller);
        }
        call_tx.commit();

        if (call_b && sched && sched->running_baton == call_b) {
            handled_running_baton = true;
            if (set_pending_decision) {
                if (caller && !caller->is_dead() && caller->state == ThreadState::Runnable &&
                    caller->pml4_phys.get() != 0 && caller->pending_fault_vector == 0) {
                    sched->pending_destruction_decision = {caller, DispatchMode::Normal};
                } else if (caller && caller->pending_fault_vector != 0) {
                    std::uint8_t vec = caller->pending_fault_vector;
                    caller->pending_fault_vector = 0;
                    caller->state = ThreadState::Dead;
                    if (caller->own_baton == call_b) {
                        caller->own_baton = nullptr;
                    }
                    Thread* next = sched->popBatonAndReturnToCaller(
                        caller, call_b, SchedReason::FAULT, now, vec, true, true);
                    sched->pending_destruction_decision = {next, DispatchMode::Normal};
                } else {
                    Thread* next = sched->popBatonAndReturnToCaller(
                        caller, call_b, SchedReason::FAULT, now);
                    sched->pending_destruction_decision = {next, DispatchMode::Normal};
                }
            }
        }
    }

    return handled_running_baton;
}

Thread::~Thread() {
    Scheduler* sched = g_scheduler_ptr;
    if (sched && sched->pending_destruction_decision.next == this) {
        sched->pending_destruction_decision = {};
    }

    CpuLocal& cpu = get_cpu_local();
    bool is_self = (cpu.current_thread == this);
    bool was_irq = this->is_irq_handling();

    detach_ipc_wait_state();

    this->state = ThreadState::Dead;

    remove_thread_from_all_notifications(this);

    auto remove_from_irq_list = [](Thread* target) {
        if (g_current_irq_thread == target) {
            g_current_irq_thread = target->next_nested_irq;
            target->next_nested_irq = nullptr;
            return;
        }
        Thread* curr = g_current_irq_thread;
        while (curr && curr->next_nested_irq != target) {
            curr = curr->next_nested_irq;
        }
        if (curr) {
            curr->next_nested_irq = target->next_nested_irq;
            target->next_nested_irq = nullptr;
        }
    };

    if (was_irq) {
        Baton* irq_b = this->active_irq_baton;
        if (irq_b) {
            irq_b->thread = nullptr;
            irq_b->state = BatonState::IDLE;
            irq_b->remaining = 0;
            this->active_irq_baton = nullptr;
        }

        // Hand off nested interrupted frame if another IRQ handler interrupted this one
        for (Thread* h = g_current_irq_thread; h != nullptr; h = h->next_nested_irq) {
            if (h != this && h->saved_frame.interrupted_context == this) {
                h->saved_frame.interrupted_context = this->saved_frame.interrupted_context;
                h->saved_frame.lapic_remaining_ticks = this->saved_frame.lapic_remaining_ticks;
                h->saved_frame.entry_tsc = this->saved_frame.entry_tsc;
                h->saved_frame.target_replaced = this->saved_frame.target_replaced;
            }
        }

        remove_from_irq_list(this);

        SavedInterruptFrame sf = this->saved_frame;
        this->saved_frame.clear();
        if (is_self && sched) {
            sched->pending_destruction_decision = sched->resumeInterruptedContext(sf, oz::x86_64::rdtsc());
        }
    } else if (sched) {
        bool chain_handled = teardown_call_chain_on_death(this, true);
        if (!chain_handled) {
            Baton* b = this->get_active_baton();
            if (b && sched->running_baton == b) {
                std::uint64_t now = oz::x86_64::rdtsc();
                std::uint64_t consumed_us = sched->computeAndDeductBatonBudget(this, b, now);
                cartesianPopLeaf(sched->cartesian_root, b);
                b->state = BatonState::IDLE;
                Baton* caller_b = b->caller_baton;
                b->caller_baton = nullptr;
                Thread* next = sched->unwindToValidCaller(caller_b, SchedReason::ORPHANED, consumed_us);
                if (is_self) {
                    sched->pending_destruction_decision = {next, DispatchMode::Normal};
                }
            } else if (b && b->state == BatonState::RUNNING && sched->running_baton != b) {
                if (Baton* frozen_root = find_frozen_root(b)) {
                    unwind_frozen_tail(frozen_root, b, SchedReason::ORPHANED, 0);
                }
                b->state = BatonState::IDLE;
                b->thread = nullptr;
                if (is_self) {
                    sched->pending_destruction_decision = {nullptr, DispatchMode::Normal};
                }
            } else if (is_self) {
                sched->pending_destruction_decision = {nullptr, DispatchMode::Normal};
            }
        }

        // Safely update any nested IRQ handler whose interrupted_context pointed to this thread
        ExecutionContext* replacement = sched->running_baton ? sched->running_baton->thread : nullptr;
        for (Thread* h = g_current_irq_thread; h != nullptr; h = h->next_nested_irq) {
            if (h->saved_frame.interrupted_context == this) {
                h->saved_frame.interrupted_context = replacement;
                h->saved_frame.lapic_remaining_ticks = 0;
                h->saved_frame.target_replaced = true;
            }
        }
    }

    if (this->own_baton) {
        if (this->own_baton->thread == this) {
            this->own_baton->thread = nullptr;
        }
        this->own_baton = nullptr;
    }
    if (this->active_irq_baton) {
        if (this->active_irq_baton->thread == this) {
            this->active_irq_baton->thread = nullptr;
        }
        this->active_irq_baton = nullptr;
    }

    unbind_thread_from_all_batons(this);

    if (this->bound_irq_handler) {
        if (this->bound_irq_handler->handler_thread == this) {
            this->bound_irq_handler->handler_thread = nullptr;
            this->bound_irq_handler->assigned_irq_baton = nullptr;
        }
        this->bound_irq_handler = nullptr;
    }

    unregister_thread(this);

    if (is_self) {
        cpu.current_thread = nullptr;
        cpu.current_trap_frame_end = 0;
        oz::x86_64::setKernelStack(0);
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
    return true;
}

bool Thread::cancel_ipc_raw() {
    if (!detach_ipc_wait_state()) {
        return false;
    }
    if (trap_frame.trap_num == TRAP_NUM_SYSCALL) {
        set_ipc_status_only(this, static_cast<std::uint64_t>(SYS_ERR_CANCELLED));
    } else {
        pending_fault_vector = 14;
    }
    oz::unblock_thread_raw(this);
    return true;
}

bool Thread::cancel_ipc() {
    if (!detach_ipc_wait_state()) {
        return false;
    }
    if (trap_frame.trap_num == TRAP_NUM_SYSCALL) {
        set_ipc_status_only(this, static_cast<std::uint64_t>(SYS_ERR_CANCELLED));
    } else {
        pending_fault_vector = 14;
    }
    oz::unblock_thread(this);
    return true;
}

} // namespace oz
