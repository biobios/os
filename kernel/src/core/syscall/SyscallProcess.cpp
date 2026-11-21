#include "core/syscall/SyscallHandlers.hpp"
#include "core/syscall/SyscallDispatch.hpp"
#include "core/CNode.hpp"

namespace oz {

SyscallResult sys_exit_handler(const SyscallArgs& args) {
    // exit
    Thread* cur = get_current_thread();
    if (cur) {
        // Safety guard: reject exit if holding borrowed baton
        if (cur->borrowed_baton != nullptr) {
            return SYS_ERR_BUSY;
        }
        if (cur->pending_server) {
            if (cur->pending_server->reply_target == cur) {
                cur->pending_server->reply_target = nullptr;
            }
            cur->pending_server = nullptr;
        }
        if (cur->reply_target) {
            if (cur->reply_target->pending_server == cur) {
                cur->reply_target->pending_server = nullptr;
            }
            cur->reply_target = nullptr;
        }
        if (cur->exit_notif && !cur->exit_notif->isRevoked()) {
            std::uint64_t status = args.rdi & 0xFFFFFFFFULL;
            cur->exit_notif->signal(cur->exit_badge | status);
        }
    }
    dprint("User process exited.\n\r");
    exit_current_thread();
    return 0;
}



SyscallResult sys_baton_switch_handler(Capability* slot, std::uint64_t quantum_us) {
    if (!slot || slot->type() != CapType::Baton) {
        return SyscallResult(static_cast<std::uint64_t>(SYS_ERR_INVALID_TYPE), 0);
    }
    if (!slot->has_rights(CapRights::WRITE)) {
        return SyscallResult(static_cast<std::uint64_t>(SYS_ERR_PERM), 0);
    }

    ExecutionContext* current = get_current_context();
    if (!current) return SyscallResult(static_cast<std::uint64_t>(SYS_ERR_INVALID), 0);

    Thread* cur_t = static_cast<Thread*>(current);
    if (cur_t->is_irq_handling()) {
        return SyscallResult(static_cast<std::uint64_t>(SYS_ERR_INVALID_STATE), 0);
    }

    Baton* baton = reinterpret_cast<Baton*>(slot->data[0]);
    if (!baton) {
        return SyscallResult(static_cast<std::uint64_t>(SchedReason::ORPHANED), 0);
    }

    // 不変条件 2（デカルト木非所属不変条件）: target が irq_baton の場合は SYS_ERR_INVALID で拒絶
    if (baton->is_irq_baton) {
        return SyscallResult(static_cast<std::uint64_t>(SYS_ERR_INVALID), 0);
    }

    if (!baton->thread) {
        return SyscallResult(static_cast<std::uint64_t>(SchedReason::ORPHANED), 0);
    }

    // 1. ループ検出 (デッドロック防止: 設計書 4.2 不変条件2, 5.2 (1))
    if (baton->state == BatonState::WAIT_RETURN) {
        return SyscallResult(static_cast<std::uint64_t>(SYS_ERR_DEADLK), 0);
    }

    ExecutionContext* target = baton->thread;
    if (target->is_dead) {
        baton->thread = nullptr;
        return SyscallResult(static_cast<std::uint64_t>(SchedReason::EXIT), 0);
    }

    // 走行中コンテキスト自身へのスイッチ禁止
    if (target == current) {
        return SyscallResult(static_cast<std::uint64_t>(SYS_ERR_DEADLK), 0);
    }

    // 2. クォンタムの明示的注入 (設計書 5.2 (2))
    if (quantum_us > 0) {
        baton->quantum = quantum_us;
        baton->remaining = quantum_us;
        baton->lazy_delta = 0;
    }

    if (!baton->has_budget()) {
        return SyscallResult(static_cast<std::uint64_t>(SchedReason::TIMEOUT), 0);
    }

    if (target->is_blocked || target->state != ThreadState::Ready ||
        (baton->state != BatonState::WAIT_START && target->baton != baton)) {
        return SyscallResult(static_cast<std::uint64_t>(SchedReason::BLOCKED), 0);
    }

    auto& sched = Kernel::instance().getScheduler();
    Baton* current_baton = cur_t ? cur_t->get_active_baton() : current->baton;
    if (!current_baton) current_baton = sched.running_baton;

    baton->caller_context = current;
    baton->is_active = true;

    ExecutionContext* actual_target = target;
    if (baton->state == BatonState::WAIT_START) {
        // 3. 分断バトンの自由な再開とダイレクト・フォワーディング (設計書 5.2 (3))
        Baton* true_target = baton->tail_baton ? baton->tail_baton : baton;
        actual_target = true_target->thread ? true_target->thread : target;

        baton->caller_baton = current_baton;
        if (current_baton) {
            current_baton->callee_baton = baton;
            current_baton->state = BatonState::WAIT_RETURN;
        }

        baton->state = BatonState::WAIT_RETURN;
        true_target->state = BatonState::RUNNING;

        cartesianPush(sched.cartesian_root, current_baton, baton);
        sched.cartesian_root = cartesianZipMerge(sched.cartesian_root, baton->sub_min_baton);
        baton->sub_min_baton = nullptr;

        // 真の実行末尾 true_target の祖先ノードの遅延タグを pushDown
        if (true_target != baton) {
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

        sched.running_baton = true_target;

        if (sched.cartesian_root && !sched.cartesian_root->is_infinite) {
            oz::x86_64::setLAPICOneShot(sched.cartesian_root->get_effective_remaining(), oz::x86_64::APIC_TIMER_VECTOR);
        } else {
            oz::x86_64::stopLAPICTimer();
        }

        current->sched_reason = SchedReason::NONE;
        std::uint64_t now = oz::x86_64::rdtsc();
        sched.performContextSwitch(current, actual_target, now);
    } else {
        // 4. 通常スイッチ (Target が READY / BLOCKED: 設計書 5.2 (4))
        baton->caller_baton = current_baton;
        if (current_baton) {
            current_baton->callee_baton = baton;
            current_baton->state = BatonState::WAIT_RETURN;
        }

        baton->state = BatonState::RUNNING;

        cartesianPush(sched.cartesian_root, current_baton, baton);
        sched.running_baton = baton;

        if (sched.cartesian_root && !sched.cartesian_root->is_infinite) {
            oz::x86_64::setLAPICOneShot(sched.cartesian_root->get_effective_remaining(), oz::x86_64::APIC_TIMER_VECTOR);
        } else {
            oz::x86_64::stopLAPICTimer();
        }

        current->sched_reason = SchedReason::NONE;
        std::uint64_t now = oz::x86_64::rdtsc();
        sched.performContextSwitch(current, target, now);
    }

    // ===== 復帰処理 (親スレッドのコンテキストで再開) =====
    baton->is_active = false;
    baton->caller_context = nullptr;

    std::uint64_t slice = actual_target->last_consumed_cycles;
    std::uint64_t tsc_per_us = oz::x86_64::getTSCTicksPerUs();
    std::uint64_t consumed_us = slice / (tsc_per_us ? tsc_per_us : 1);

    SchedReason reason = current->sched_reason;
    current->sched_reason = SchedReason::NONE;

    if (baton->thread == nullptr || target->is_dead) {
        if (reason == SchedReason::NONE) {
            reason = (baton->thread == nullptr) ? SchedReason::ORPHANED : SchedReason::EXIT;
        }
    } else if (reason == SchedReason::NONE) {
        reason = target->is_blocked ? SchedReason::BLOCKED : SchedReason::YIELD;
    }

    std::uint64_t rdx_val = 0;
    if (reason == SchedReason::PREEMPTED) {
        rdx_val = current->preempted_irq_vector;
    } else {
        rdx_val = consumed_us;
    }

    return SyscallResult(static_cast<std::uint64_t>(reason), rdx_val);
}

SyscallResult sys_baton_inject_handler(Capability* slot, std::uint64_t budget_us) {
    if (!slot || slot->type() != CapType::Baton) {
        return SyscallResult(static_cast<std::uint64_t>(SYS_ERR_INVALID_TYPE), 0);
    }
    if (!slot->has_rights(CapRights::WRITE)) {
        return SyscallResult(static_cast<std::uint64_t>(SYS_ERR_PERM), 0);
    }

    Baton* baton = reinterpret_cast<Baton*>(slot->data[0]);
    if (!baton) {
        return SyscallResult(static_cast<std::uint64_t>(SYS_ERR_INVALID), 0);
    }

    // 走行中保護
    if (baton->state == BatonState::RUNNING) {
        return SyscallResult(static_cast<std::uint64_t>(SYS_ERR_BUSY), 0);
    }

    // 1.3 【禁止規則】 ① チェーンに含まれるバトンへの注入禁止
    if (baton->is_active) {
        return SyscallResult(static_cast<std::uint64_t>(SYS_ERR_INVALID), 0);
    }

    baton->quantum = budget_us;
    baton->remaining = budget_us;
    baton->lazy_delta = 0;

    if (budget_us > 0) {
        IRQHandler* h = baton->bound_irq_handler;
        if (!h) {
            for (int v = 0; v < 256; ++v) {
                IRQHandler* cand = oz::irq::getHandler(v);
                if (cand && cand->assigned_irq_baton == baton) {
                    h = cand;
                    break;
                }
            }
        }
        if (h && h->assigned_irq_baton == baton && h->hasPending()) {
            h->clearPending();
            h->unmask();
            oz::x86_64::sendLAPICIPI(h->vector);
        }
    }

    return SyscallResult(0, 0);
}

SyscallResult sys_yield_handler(const SyscallArgs& args) {
    (void)args;
    // sys_yield()
    Thread* current = get_current_thread();
    if (!current) return SyscallResult(static_cast<std::uint64_t>(SYS_ERR_INVALID), 0);
    if (current->is_irq_handling()) {
        return SyscallResult(static_cast<std::uint64_t>(SYS_ERR_INVALID_STATE), 0);
    }

    std::uint64_t now = oz::x86_64::rdtsc();
    std::uint64_t slice = (now >= current->last_switched_in) ? (now - current->last_switched_in) : 0;
    std::uint64_t tsc_per_us = oz::x86_64::getTSCTicksPerUs();
    std::uint64_t consumed_us = slice / (tsc_per_us ? tsc_per_us : 1);
    auto& sched = Kernel::instance().getScheduler();
    Baton* b = current->get_active_baton();
    if (b && !b->is_infinite) {
        if (b->remaining > consumed_us) {
            b->remaining -= consumed_us;
        } else {
            b->remaining = 0;
        }
        cartesianPopLeaf(sched.cartesian_root, b);
        b->state = BatonState::BLOCKED;
        b->is_active = false;
    }

    current->last_consumed_cycles = slice;
    current->total_cpu_cycles += slice;
    current->last_switched_in = 0;
    current->sched_reason = SchedReason::YIELD;

    ExecutionContext* caller = nullptr;
    if (b) {
        caller = b->caller_context;
        Baton* caller_b = b->caller_baton;
        b->caller_baton = nullptr;
        if (caller_b) {
            caller_b->callee_baton = nullptr;
            caller_b->state = BatonState::RUNNING;
            cartesianPushDown(caller_b);
            sched.running_baton = caller_b;
            if (!caller) caller = caller_b->thread;
        }
        b->caller_context = nullptr;
    }

    if (caller && caller != current) {
        caller->sched_reason = SchedReason::YIELD;
        if (sched.cartesian_root && !sched.cartesian_root->is_infinite) {
            oz::x86_64::setLAPICOneShot(sched.cartesian_root->get_effective_remaining(), oz::x86_64::APIC_TIMER_VECTOR);
        } else {
            oz::x86_64::stopLAPICTimer();
        }
        sched.performContextSwitch(current, caller, now);
    }
    return SyscallResult(0, 0);
}

SyscallResult sys_baton_bind_notification_handler(ExecutionContext* ctx, Capability* slot, std::uint64_t notif_cptr, std::uint64_t badge) {
    if (!slot || slot->type() != CapType::Baton) {
        return SyscallResult(static_cast<std::uint64_t>(SYS_ERR_INVALID_TYPE), 0);
    }
    if (!slot->has_rights(CapRights::WRITE)) {
        return SyscallResult(static_cast<std::uint64_t>(SYS_ERR_PERM), 0);
    }

    Baton* baton = reinterpret_cast<Baton*>(slot->data[0]);
    if (!baton) return SyscallResult(static_cast<std::uint64_t>(SYS_ERR_INVALID), 0);

    Notification* notif = nullptr;
    if (notif_cptr != 0) {
        ResolvedSlot notif_res = resolve_cslot(ctx, notif_cptr);
        if (notif_res.error != 0 || !notif_res.slot || notif_res.slot->type() != CapType::Notification) {
            return SyscallResult(static_cast<std::uint64_t>(SYS_ERR_INVALID), 0);
        }
        if (!notif_res.slot->has_rights(CapRights::WRITE)) {
            return SyscallResult(static_cast<std::uint64_t>(SYS_ERR_PERM), 0);
        }
        notif = reinterpret_cast<Notification*>(notif_res.slot->data[0]);
    }

    baton->bound_notif = notif;
    baton->bound_badge = badge;
    if (baton->is_runnable()) {
        baton->notify_if_runnable();
    }
    return SyscallResult(0, 0);
}

SyscallResult sys_baton_set_budget_handler(Capability* slot, std::uint64_t budget_us) {
    if (!slot || slot->type() != CapType::Baton) {
        return SyscallResult(static_cast<std::uint64_t>(SYS_ERR_INVALID_TYPE), 0);
    }
    if (!slot->has_rights(CapRights::WRITE)) {
        return SyscallResult(static_cast<std::uint64_t>(SYS_ERR_PERM), 0);
    }

    Baton* baton = reinterpret_cast<Baton*>(slot->data[0]);
    if (!baton) {
        return SyscallResult(static_cast<std::uint64_t>(SYS_ERR_INVALID), 0);
    }

    if (!baton->is_irq_baton) {
        return SyscallResult(static_cast<std::uint64_t>(SYS_ERR_INVALID_TYPE), 0);
    }

    // 1. 走行中保護
    if (baton->state == BatonState::RUNNING) {
        return SyscallResult(static_cast<std::uint64_t>(SYS_ERR_BUSY), 0);
    }

    // 2. 時間代入 (加算ではなく set)
    baton->remaining = budget_us;
    baton->quantum = budget_us;
    baton->lazy_delta = 0;

    // 3. 保留割り込みの自然なディスパッチ
    if (budget_us > 0) {
        IRQHandler* h = baton->bound_irq_handler;
        if (!h) {
            for (int v = 0; v < 256; ++v) {
                IRQHandler* cand = oz::irq::getHandler(v);
                if (cand && cand->assigned_irq_baton == baton) {
                    h = cand;
                    break;
                }
            }
        }
        if (h && h->assigned_irq_baton == baton && h->hasPending()) {
            h->clearPending();
            h->unmask();
            oz::x86_64::sendLAPICIPI(h->vector);
        }
    }

    return SyscallResult(0, 0);
}

} // namespace oz
