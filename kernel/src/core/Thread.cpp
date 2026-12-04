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

Thread::~Thread() {
    Scheduler* sched = g_scheduler_ptr;
    if (sched && sched->pending_destruction_decision.next == this) {
        sched->pending_destruction_decision = {};
    }

    CpuLocal& cpu = get_cpu_local();
    bool is_self = (cpu.current_thread == this);
    bool was_irq = this->is_irq_handling();

    detach_ipc_wait_state();
    if (this->pending_server) {
        if (this->pending_server->reply_target == this) {
            this->pending_server->reply_target = nullptr;
        }
        this->pending_server = nullptr;
    }
    if (this->reply_target) {
        if (this->reply_target->pending_server == this) {
            this->reply_target->pending_server = nullptr;
        }
        this->reply_target = nullptr;
    }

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
        Baton* irq_b = this->borrowed_baton;
        if (irq_b) {
            irq_b->thread = nullptr;
            irq_b->state = BatonState::IDLE;
            irq_b->remaining = 0;
            this->borrowed_baton = nullptr;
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
    if (this->borrowed_baton) {
        if (this->borrowed_baton->thread == this) {
            this->borrowed_baton->thread = nullptr;
        }
        this->borrowed_baton = nullptr;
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
    if (this->pending_server) {
        if (this->pending_server->reply_target == this) {
            this->pending_server->reply_target = nullptr;
        }
        this->pending_server = nullptr;
    }
    if (this->reply_target) {
        if (this->reply_target->pending_server == this) {
            this->reply_target->pending_server = nullptr;
        }
        this->reply_target = nullptr;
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
