#include "core/Scheduler.hpp"
#include "core/Kernel.hpp"
#include "core/Syscall.hpp"

namespace oz {

Thread* Scheduler::initThread(Thread* thread, void* stack, std::uint64_t stack_size, void (*entry)(void*), void* arg) {
    thread->id = next_thread_id++;
    thread->stack_base = stack;
    thread->stack_size = stack_size;
    setupThreadContext(thread, entry, arg);
    return thread;
}

void Scheduler::setupThreadContext(Thread* thread, void (*entry)(void*), void* arg) {
    thread->gs_base = oz::x86_64::readMSR(0xC0000101);
    thread->kernel_gs_base = oz::x86_64::readMSR(0xC0000102);

    // Set up stack for switch_context
    std::uint64_t rsp = reinterpret_cast<std::uint64_t>(thread->stack_base) + thread->stack_size;
    rsp &= ~15ULL; // 16-byte align

    rsp -= sizeof(ThreadContext);
    thread->rsp = reinterpret_cast<void*>(rsp);

    ThreadContext* ctx = reinterpret_cast<ThreadContext*>(rsp);
    ctx->rip = reinterpret_cast<std::uint64_t>(&thread_stub);
    ctx->r12 = reinterpret_cast<std::uint64_t>(entry);
    ctx->rbx = reinterpret_cast<std::uint64_t>(arg);
    ctx->r13 = reinterpret_cast<std::uint64_t>(&Scheduler::exit_thread_stub);
    ctx->r14 = reinterpret_cast<std::uint64_t>(this); // Pass scheduler ptr
    ctx->r15 = 0;
    ctx->rbp = 0;
}

void Scheduler::initMainThread() {
    alignas(Thread) static std::uint8_t main_thread_storage[sizeof(Thread)];
    alignas(16) static std::uint8_t main_stack[4096];
    Thread* thread = new (main_thread_storage) Thread(
        next_thread_id++, main_stack, sizeof(main_stack), PageBlock<>{nullptr}, 0
    );
    thread->state = ThreadState::Runnable;
    thread->last_switched_in = oz::x86_64::rdtsc();
    current_thread = thread;
    main_thread = thread;
}

void Scheduler::finishIRQAndResume(ExecutionContext* interrupted, std::uint32_t rem_ticks, std::uint64_t entry_tsc, std::uint64_t now) {
    if (!interrupted) return;

    if (interrupted != main_thread && (interrupted->is_dead() || interrupted->pml4_phys.get() == 0)) {
        Thread* int_t = static_cast<Thread*>(interrupted);
        if (!int_t->is_dead() && int_t->pml4_phys.get() == 0) {
            int_t->state = ThreadState::Unconfigured;
        }
        if (int_t->is_irq_handling()) {
            perform_irq_timeout_unwind(int_t);
            return;
        }
        Baton* int_b = int_t->get_active_baton();
        if (!int_b) int_b = running_baton;
        ExecutionContext* next_ctx = nullptr;
        if (int_b) {
            cartesianPopLeaf(cartesian_root, int_b);
            int_b->state = BatonState::IDLE;
            Baton* caller_b = int_b->caller_baton;
            ExecutionContext* caller = int_b->caller_context;
            int_b->caller_baton = nullptr;
            int_b->caller_context = nullptr;
            if (caller_b) {
                caller_b->callee_baton = nullptr;
                caller_b->state = BatonState::RUNNING;
                cartesianPushDown(caller_b);
                running_baton = caller_b;
                if (!caller) caller = caller_b->thread;
            } else if (running_baton == int_b) {
                running_baton = nullptr;
            }
            if (caller && caller != int_t && !caller->is_dead()) {
                caller->sched_reason = SchedReason::FAULT;
                next_ctx = caller;
            }
        }
        if (cartesian_root && !cartesian_root->is_infinite) {
            oz::x86_64::setLAPICOneShot(cartesian_root->get_effective_remaining(), oz::x86_64::APIC_TIMER_VECTOR);
        } else {
            oz::x86_64::stopLAPICTimer();
        }
        performIRQResume(next_ctx ? next_ctx : main_thread, now);
        return;
    }

    // No Time Theft 補正:
    Thread* int_t = static_cast<Thread*>(interrupted);
    if (!int_t->is_irq_handling()) {
        interrupted->last_switched_in += (now - entry_tsc);
    }

    if (rem_ticks > 0) {
        oz::x86_64::setLAPICRemainingTicks(rem_ticks, oz::x86_64::APIC_TIMER_VECTOR);
    } else if (int_t->get_active_baton() && !int_t->get_active_baton()->is_infinite) {
        oz::x86_64::setLAPICRemainingTicks(1, oz::x86_64::APIC_TIMER_VECTOR);
    }

    performIRQResume(interrupted, now);
}

void Scheduler::perform_irq_timeout_unwind(Thread* handler) {
    Baton* irq_b = handler->borrowed_baton;
    if (irq_b && irq_b->is_irq_baton) {
        // 1. 借用バトンの強制解除
        irq_b->thread = nullptr;
        irq_b->state = BatonState::IDLE;
        irq_b->remaining = 0;
        handler->borrowed_baton = nullptr;
    }

    // 2. ネストスタックのポップ
    if (g_current_irq_thread == handler) {
        g_current_irq_thread = handler->next_nested_irq;
        handler->next_nested_irq = nullptr;
    }

    // 3. 親スケジューラ / 通知先へのタイムアウト非同期通知 (Notification)
    if (handler->bound_notification) {
        handler->bound_notification->signal(
            handler->sched_badge ? handler->sched_badge : (1ULL << 61));
    }

    // 4. ハンドラをタイムアウト中断状態 (Runnable) に設定
    handler->state = (handler->pml4_phys.get() == 0) ? ThreadState::Unconfigured : ThreadState::Runnable;
    handler->sched_reason = SchedReason::TIMEOUT;

    // 5. 被割り込みスレッド T (または下位ハンドラ H1) の救出
    ExecutionContext* interrupted = handler->saved_frame.interrupted_context;
    std::uint32_t rem_ticks = handler->saved_frame.lapic_remaining_ticks;
    std::uint64_t entry_tsc = handler->saved_frame.entry_tsc;
    handler->saved_frame.clear();

    std::uint64_t now = oz::x86_64::rdtsc();
    finishIRQAndResume(interrupted, rem_ticks, entry_tsc, now);
}

void Scheduler::resumeRootBatonFromIdle(Baton* rb, std::uint64_t now) {
    if (!rb || !rb->is_dispatch_ready() || !rb->has_budget()) return;
    ExecutionContext* actual_target = rb->thread;

    if (rb->state == BatonState::WAIT_START) {
        Baton* true_target = rb->tail_baton ? rb->tail_baton : rb;
        actual_target = true_target->thread ? true_target->thread : rb->thread;
        rb->caller_baton = nullptr;
        rb->caller_context = nullptr;
        rb->state = BatonState::WAIT_RETURN;
        true_target->state = BatonState::RUNNING;

        cartesianPush(cartesian_root, nullptr, rb);
        cartesian_root = cartesianZipMerge(cartesian_root, rb->sub_min_baton);
        rb->sub_min_baton = nullptr;

        if (true_target != rb) {
            Baton* ancestors[32];
            int anc_count = 0;
            Baton* curr = true_target;
            while (curr && anc_count < 32) {
                ancestors[anc_count++] = curr;
                curr = curr->cartesian_parent;
            }
            for (int i = anc_count - 1; i >= 0; --i) {
                cartesianPushDown(ancestors[i]);
            }
        }
        running_baton = true_target;
    } else {
        rb->caller_baton = nullptr;
        rb->caller_context = nullptr;
        rb->state = BatonState::RUNNING;
        cartesianPush(cartesian_root, nullptr, rb);
        running_baton = rb;
    }

    if (cartesian_root && !cartesian_root->is_infinite) {
        oz::x86_64::setLAPICOneShot(cartesian_root->get_effective_remaining(), oz::x86_64::APIC_TIMER_VECTOR);
    } else {
        oz::x86_64::stopLAPICTimer();
    }

    if (actual_target && main_thread) {
        performContextSwitch(main_thread, actual_target, now);
    }
}

void Scheduler::tick() {
    InterruptGuard guard;
    ExecutionContext* prev = current_thread;
    if (!prev) return;
    std::uint64_t now = oz::x86_64::rdtsc();

    Thread* prev_t = static_cast<Thread*>(prev);
    if (prev_t->is_irq_handling()) {
        perform_irq_timeout_unwind(prev_t);
        return;
    }

    // デカルト木に基づくタイムアウト処理
    if (cartesian_root) {
        std::uint64_t slice = (prev->last_switched_in != 0) ? (now - prev->last_switched_in) : 0;
        std::uint64_t tsc_per_us = oz::x86_64::getTSCTicksPerUs();
        std::uint64_t elapsed_us = slice / (tsc_per_us ? tsc_per_us : 1);

        Baton* expired = cartesian_root;

        if (expired == running_baton) {
            // 下位タイムアウト (末尾自体の枯渇)
            cartesianPopLeaf(cartesian_root, expired);
            expired->state = BatonState::IDLE;
            expired->remaining = 0;

            prev->sched_reason = SchedReason::TIMEOUT;
            prev->state = (prev->pml4_phys.get() == 0) ? ThreadState::Unconfigured : ThreadState::Runnable;

            Baton* caller_b = expired->caller_baton;
            ExecutionContext* caller_ctx = expired->caller_context;
            expired->caller_baton = nullptr;
            expired->caller_context = nullptr;
            if (caller_b) {
                caller_b->callee_baton = nullptr;
                caller_b->state = BatonState::RUNNING;
                cartesianPushDown(caller_b);
                running_baton = caller_b;
                if (!caller_ctx) caller_ctx = caller_b->thread;
            } else if (running_baton == expired) {
                running_baton = nullptr;
            }
            if (caller_ctx) {
                caller_ctx->sched_reason = SchedReason::TIMEOUT;
            }
            if (cartesian_root && !cartesian_root->is_infinite) {
                oz::x86_64::setLAPICOneShot(cartesian_root->get_effective_remaining(), oz::x86_64::APIC_TIMER_VECTOR);
            } else {
                oz::x86_64::stopLAPICTimer();
            }
            ExecutionContext* next_ctx = caller_ctx ? caller_ctx : main_thread;
            if (next_ctx && next_ctx != prev) {
                performContextSwitch(prev, next_ctx, now);
            }
            return;
        } else {
            // 上位タイムアウト (親・祖先バトンの枯渇)
            expired->sub_min_baton = expired->cartesian_right;
            expired->tail_baton = running_baton;

            cartesianSplitAt(cartesian_root, expired, elapsed_us);
            expired->state = BatonState::WAIT_START;
            expired->remaining = 0;

            prev->sched_reason = SchedReason::TIMEOUT;
            prev->state = (prev->pml4_phys.get() == 0) ? ThreadState::Unconfigured : ThreadState::Runnable;

            Baton* caller_b = expired->caller_baton;
            ExecutionContext* caller_ctx = expired->caller_context;
            expired->caller_baton = nullptr;
            expired->caller_context = nullptr;
            if (caller_b) {
                caller_b->callee_baton = nullptr;
                caller_b->state = BatonState::RUNNING;
                cartesianPushDown(caller_b);
                running_baton = caller_b;
                if (!caller_ctx) caller_ctx = caller_b->thread;
            } else if (running_baton == expired) {
                running_baton = nullptr;
            }
            if (caller_ctx) {
                caller_ctx->sched_reason = SchedReason::TIMEOUT;
            }
            if (cartesian_root && !cartesian_root->is_infinite) {
                oz::x86_64::setLAPICOneShot(cartesian_root->get_effective_remaining(), oz::x86_64::APIC_TIMER_VECTOR);
            } else {
                oz::x86_64::stopLAPICTimer();
            }
            ExecutionContext* next_ctx = caller_ctx ? caller_ctx : main_thread;
            if (next_ctx && next_ctx != prev) {
                performContextSwitch(prev, next_ctx, now);
            }
            return;
        }
    }
}

void Scheduler::performContextSwitch(ExecutionContext* prev_thread, ExecutionContext* next_thread, std::uint64_t now) {
    if (prev_thread) {
        if (prev_thread->last_switched_in != 0) {
            std::uint64_t slice = now - prev_thread->last_switched_in;
            prev_thread->total_cpu_cycles += slice;
            prev_thread->last_consumed_cycles = slice;
        }
        prev_thread->last_switched_in = 0;
        prev_thread->gs_base = oz::x86_64::readMSR(0xC0000101);
        prev_thread->kernel_gs_base = oz::x86_64::readMSR(0xC0000102);
        prev_thread->syscall_user_rsp = g_syscall_context.user_rsp;
    }

    next_thread->last_switched_in = now;
    current_thread = next_thread;

    if (next_thread->gs_base != 0 || next_thread->kernel_gs_base != 0) {
        oz::x86_64::writeMSR(0xC0000101, next_thread->gs_base);
        oz::x86_64::writeMSR(0xC0000102, next_thread->kernel_gs_base);
    }
    
    std::uint64_t kernel_stack_top = reinterpret_cast<std::uint64_t>(next_thread->stack_base) + next_thread->stack_size;
    setSyscallKernelStack(kernel_stack_top);
    x86_64::setKernelStack(kernel_stack_top);
    g_syscall_context.user_rsp = next_thread->syscall_user_rsp;
    
    std::uint64_t target_cr3 = next_thread->pml4_phys.get();
    if (target_cr3 == 0 && getMasterPML4()) {
        target_cr3 = reinterpret_cast<std::uintptr_t>(getMasterPML4()) - oz::KERNEL_VIRT_OFFSET;
    }
    if (target_cr3 != 0) {
        std::uint64_t current_cr3;
        __asm__ volatile("mov %%cr3, %0" : "=r"(current_cr3));
        if ((current_cr3 & ~0xFFFULL) != (target_cr3 & ~0xFFFULL)) {
            __asm__ volatile("mov %0, %%cr3" :: "r"(target_cr3) : "memory");
        }
    }
    
    if (prev_thread) {
        if (prev_thread != next_thread) {
            switch_context(&prev_thread->rsp, next_thread->rsp);
        }
    } else {
        void* dummy_rsp;
        switch_context(&dummy_rsp, next_thread->rsp);
    }
}

[[noreturn]] void Scheduler::abandonCurrentContextTo(ExecutionContext* next_thread, std::uint64_t now) {
    if (!next_thread || next_thread->is_dead()) {
        next_thread = main_thread;
    }

    next_thread->last_switched_in = now;
    current_thread = next_thread;

    if (next_thread->gs_base != 0 || next_thread->kernel_gs_base != 0) {
        oz::x86_64::writeMSR(0xC0000101, next_thread->gs_base);
        oz::x86_64::writeMSR(0xC0000102, next_thread->kernel_gs_base);
    }

    std::uint64_t kernel_stack_top = reinterpret_cast<std::uint64_t>(next_thread->stack_base) + next_thread->stack_size;
    setSyscallKernelStack(kernel_stack_top);
    x86_64::setKernelStack(kernel_stack_top);
    g_syscall_context.user_rsp = next_thread->syscall_user_rsp;

    std::uint64_t target_cr3 = next_thread->pml4_phys.get();
    if (target_cr3 == 0 && getMasterPML4()) {
        target_cr3 = reinterpret_cast<std::uintptr_t>(getMasterPML4()) - oz::KERNEL_VIRT_OFFSET;
    }
    if (target_cr3 != 0) {
        std::uint64_t current_cr3;
        __asm__ volatile("mov %%cr3, %0" : "=r"(current_cr3));
        if ((current_cr3 & ~0xFFFULL) != (target_cr3 & ~0xFFFULL)) {
            __asm__ volatile("mov %0, %%cr3" :: "r"(target_cr3) : "memory");
        }
    }

    if (cartesian_root && !cartesian_root->is_infinite) {
        oz::x86_64::setLAPICOneShot(cartesian_root->get_effective_remaining(), oz::x86_64::APIC_TIMER_VECTOR);
    } else {
        oz::x86_64::stopLAPICTimer();
    }

    load_context_noreturn(next_thread->rsp);
}

void Scheduler::performIRQSwitchTo(Thread* handler_thread, std::uint64_t now) {
    ExecutionContext* prev = current_thread;
    if (prev) {
        prev->gs_base = oz::x86_64::readMSR(0xC0000101);
        prev->kernel_gs_base = oz::x86_64::readMSR(0xC0000102);
        prev->syscall_user_rsp = g_syscall_context.user_rsp;
    }

    handler_thread->last_switched_in = now;
    current_thread = handler_thread;

    if (handler_thread->gs_base != 0 || handler_thread->kernel_gs_base != 0) {
        oz::x86_64::writeMSR(0xC0000101, handler_thread->gs_base);
        oz::x86_64::writeMSR(0xC0000102, handler_thread->kernel_gs_base);
    }

    std::uint64_t kernel_stack_top = reinterpret_cast<std::uint64_t>(handler_thread->stack_base) + handler_thread->stack_size;
    setSyscallKernelStack(kernel_stack_top);
    x86_64::setKernelStack(kernel_stack_top);
    g_syscall_context.user_rsp = handler_thread->syscall_user_rsp;

    if (handler_thread->pml4_phys.get() != 0) {
        std::uint64_t current_cr3;
        __asm__ volatile("mov %%cr3, %0" : "=r"(current_cr3));
        if (current_cr3 != static_cast<std::uint64_t>(handler_thread->pml4_phys.get())) {
            __asm__ volatile("mov %0, %%cr3" :: "r"(static_cast<std::uint64_t>(handler_thread->pml4_phys.get())));
        }
    }

    if (prev) {
        if (prev != handler_thread) {
            switch_context(&prev->rsp, handler_thread->rsp);
        }
    } else {
        void* dummy_rsp;
        switch_context(&dummy_rsp, handler_thread->rsp);
    }
}

void Scheduler::performIRQResume(ExecutionContext* interrupted, std::uint64_t now) {
    ExecutionContext* prev = current_thread;
    if (prev) {
        if (prev->last_switched_in != 0) {
            std::uint64_t slice = now - prev->last_switched_in;
            prev->total_cpu_cycles += slice;
            prev->last_consumed_cycles = slice;
        }
        prev->last_switched_in = 0;
        prev->gs_base = oz::x86_64::readMSR(0xC0000101);
        prev->kernel_gs_base = oz::x86_64::readMSR(0xC0000102);
        prev->syscall_user_rsp = g_syscall_context.user_rsp;
    }

    current_thread = interrupted;

    if (interrupted->gs_base != 0 || interrupted->kernel_gs_base != 0) {
        oz::x86_64::writeMSR(0xC0000101, interrupted->gs_base);
        oz::x86_64::writeMSR(0xC0000102, interrupted->kernel_gs_base);
    }

    std::uint64_t kernel_stack_top = reinterpret_cast<std::uint64_t>(interrupted->stack_base) + interrupted->stack_size;
    setSyscallKernelStack(kernel_stack_top);
    x86_64::setKernelStack(kernel_stack_top);
    g_syscall_context.user_rsp = interrupted->syscall_user_rsp;

    if (interrupted->pml4_phys.get() != 0) {
        std::uint64_t current_cr3;
        __asm__ volatile("mov %%cr3, %0" : "=r"(current_cr3));
        if (current_cr3 != static_cast<std::uint64_t>(interrupted->pml4_phys.get())) {
            __asm__ volatile("mov %0, %%cr3" :: "r"(static_cast<std::uint64_t>(interrupted->pml4_phys.get())));
        }
    }

    if (prev) {
        if (prev != interrupted) {
            switch_context(&prev->rsp, interrupted->rsp);
        }
    } else {
        void* dummy_rsp;
        switch_context(&dummy_rsp, interrupted->rsp);
    }
}

void Scheduler::yieldToSchedulerBlocked(Thread* current, std::uint64_t now, Baton* target_baton) {
    if (!current) return;
    current->sched_reason = SchedReason::BLOCKED;
    Baton* b = target_baton ? target_baton : current->get_active_baton();
    if (b) {
        cartesianPopLeaf(cartesian_root, b);
        b->state = BatonState::IDLE;
        Baton* caller_b = b->caller_baton;
        ExecutionContext* caller = b->caller_context;
        b->caller_baton = nullptr;
        b->caller_context = nullptr;
        if (caller_b) {
            caller_b->callee_baton = nullptr;
            caller_b->state = BatonState::RUNNING;
            cartesianPushDown(caller_b);
            running_baton = caller_b;
            if (!caller) caller = caller_b->thread;
        } else if (running_baton == b) {
            running_baton = nullptr;
        }
        if (cartesian_root && !cartesian_root->is_infinite) {
            oz::x86_64::setLAPICOneShot(cartesian_root->get_effective_remaining(), oz::x86_64::APIC_TIMER_VECTOR);
        } else {
            oz::x86_64::stopLAPICTimer();
        }
        if (caller && caller != current) {
            caller->sched_reason = SchedReason::BLOCKED;
            performContextSwitch(current, caller, now);
            return;
        }
        if (main_thread && current != main_thread) {
            performContextSwitch(current, main_thread, now);
            return;
        }
        return;
    }
    schedule();
}

void Scheduler::yieldToSchedulerOrphaned(Thread* current, Baton* b, std::uint64_t now, SchedReason reason) {
    if (!current) return;
    current->sched_reason = reason;
    if (b) {
        cartesianPopLeaf(cartesian_root, b);
        b->state = BatonState::IDLE;
        b->thread = nullptr;
        Baton* caller_b = b->caller_baton;
        ExecutionContext* caller = b->caller_context;
        b->caller_baton = nullptr;
        b->caller_context = nullptr;
        if (caller_b) {
            caller_b->callee_baton = nullptr;
            caller_b->state = BatonState::RUNNING;
            cartesianPushDown(caller_b);
            running_baton = caller_b;
            if (!caller) caller = caller_b->thread;
        } else if (running_baton == b) {
            running_baton = nullptr;
        }
        if (cartesian_root && !cartesian_root->is_infinite) {
            oz::x86_64::setLAPICOneShot(cartesian_root->get_effective_remaining(), oz::x86_64::APIC_TIMER_VECTOR);
        } else {
            oz::x86_64::stopLAPICTimer();
        }
        if (caller && caller != current) {
            caller->sched_reason = reason;
            performContextSwitch(current, caller, now);
            return;
        }
        if (main_thread && current != main_thread) {
            performContextSwitch(current, main_thread, now);
            return;
        }
        return;
    }
    schedule();
}

void Scheduler::schedule() {
    InterruptGuard guard;
    std::uint64_t now = oz::x86_64::rdtsc();

    if (current_thread) {
        current_thread->sched_reason = SchedReason::BLOCKED;
        if (Baton* b = current_thread->get_active_baton()) {
            cartesianPopLeaf(cartesian_root, b);
            b->state = BatonState::IDLE;
            Baton* caller_b = b->caller_baton;
            ExecutionContext* caller = b->caller_context;
            b->caller_baton = nullptr;
            b->caller_context = nullptr;
            if (caller_b) {
                caller_b->callee_baton = nullptr;
                caller_b->state = BatonState::RUNNING;
                cartesianPushDown(caller_b);
                running_baton = caller_b;
                if (!caller) caller = caller_b->thread;
            } else if (running_baton == b) {
                running_baton = nullptr;
            }
            if (cartesian_root && !cartesian_root->is_infinite) {
                oz::x86_64::setLAPICOneShot(cartesian_root->get_effective_remaining(), oz::x86_64::APIC_TIMER_VECTOR);
            } else {
                oz::x86_64::stopLAPICTimer();
            }
            if (caller && caller != current_thread) {
                caller->sched_reason = SchedReason::BLOCKED;
                performContextSwitch(current_thread, caller, now);
                return;
            }
        }
        if (main_thread && current_thread != main_thread) {
            oz::x86_64::stopLAPICTimer();
            performContextSwitch(current_thread, main_thread, now);
            return;
        }
    }
}

void Scheduler::exitThread() {
    Thread* cur = getCurrentThread();
    if (cur && cur->is_irq_handling()) {
        perform_irq_timeout_unwind(cur);
        return;
    }
    if (cur && cur->bound_irq_handler) {
        if (cur->bound_irq_handler->handler_thread == cur) {
            cur->bound_irq_handler->handler_thread = nullptr;
            cur->bound_irq_handler->assigned_irq_baton = nullptr;
        }
        cur->bound_irq_handler = nullptr;
    }
    bool had_baton = false;
    ExecutionContext* caller = nullptr;
    {
        InterruptGuard guard;
        current_thread->state = ThreadState::Dead;
        
        if (Baton* b = current_thread->get_active_baton()) {
            cartesianPopLeaf(cartesian_root, b);
            b->state = BatonState::IDLE;
            caller = b->caller_context;
            Baton* caller_b = b->caller_baton;
            b->caller_baton = nullptr;
            if (caller_b) {
                caller_b->callee_baton = nullptr;
                caller_b->state = BatonState::RUNNING;
                cartesianPushDown(caller_b);
                running_baton = caller_b;
                if (!caller) caller = caller_b->thread;
            } else if (running_baton == b) {
                running_baton = nullptr;
            }
            b->caller_context = nullptr;
            b->thread = nullptr;
            if (cur) {
                if (cur->own_baton == b) cur->own_baton = nullptr;
                if (cur->borrowed_baton == b) cur->borrowed_baton = nullptr;
            }
            had_baton = true;
        }

        // Add to zombie queue
        if (cur) {
            cur->next_zombie = nullptr;
            if (zombie_queue_tail) {
                zombie_queue_tail->next_zombie = cur;
                zombie_queue_tail = cur;
            } else {
                zombie_queue_head = zombie_queue_tail = cur;
            }
        }
    }

    reapZombies();
    
    if (caller) {
        InterruptGuard guard;
        std::uint64_t now = oz::x86_64::rdtsc();
        caller->sched_reason = had_baton ? SchedReason::ORPHANED : SchedReason::EXIT;
        if (cartesian_root && !cartesian_root->is_infinite) {
            oz::x86_64::setLAPICOneShot(cartesian_root->get_effective_remaining(), oz::x86_64::APIC_TIMER_VECTOR);
        } else {
            oz::x86_64::stopLAPICTimer();
        }
        performContextSwitch(current_thread, caller, now);
        while (1) __asm__ volatile("cli; hlt");
    }

    while (1) __asm__ volatile("cli; hlt");
}

void Scheduler::reapZombies() {
    Thread* current_zombie;
    {
        InterruptGuard guard;
        current_zombie = zombie_queue_head;
        zombie_queue_head = nullptr;
        zombie_queue_tail = nullptr;
    }
    
    while (current_zombie) {
        Thread* next_z = current_zombie->next_zombie;
        
        if (current_zombie->cleanup) {
            current_zombie->cleanup(current_zombie->user_data);
        }
        
        current_zombie = next_z;
    }
}

void Scheduler::directSwitchTo(ExecutionContext* next_thread) {
    if (!next_thread || next_thread == current_thread) return;
    InterruptGuard guard;
    ExecutionContext* prev_thread = current_thread;
    std::uint64_t now = oz::x86_64::rdtsc();
    performContextSwitch(prev_thread, next_thread, now);
}

} // namespace oz
