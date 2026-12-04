#include "core/syscall/SyscallHandlers.hpp"
#include "core/syscall/SyscallDispatch.hpp"
#include "core/CNode.hpp"

namespace oz {

DispatchDecision sys_baton_switch_handler(Thread* cur, Capability* slot, std::uint64_t quantum_us) {
    auto fail_self = [&](std::uint64_t status) -> DispatchDecision {
        set_invocation_result(cur, IpcPayload(status));
        return {cur, DispatchMode::Normal};
    };

    if (!cur) return {nullptr, DispatchMode::Normal};
    if (!slot || slot->type() != CapType::Baton) {
        return fail_self(static_cast<std::uint64_t>(SYS_ERR_INVALID_TYPE));
    }
    if (!slot->has_rights(CapRights::WRITE)) {
        return fail_self(static_cast<std::uint64_t>(SYS_ERR_PERM));
    }
    if (cur->is_irq_handling()) {
        return fail_self(static_cast<std::uint64_t>(SYS_ERR_INVALID_STATE));
    }

    auto baton_cap = TypedCap<BatonData>::from(slot);
    if (!baton_cap || !baton_cap->baton) {
        return fail_self(static_cast<std::uint64_t>(SchedReason::ORPHANED));
    }
    Baton* baton = baton_cap->baton;

    // 1. Common: reject IRQ baton
    if (baton->is_irq_baton) {
        return fail_self(static_cast<std::uint64_t>(SYS_ERR_INVALID));
    }

    // 2. Common: reject active / waiting-return baton in chain (deadlock guard)
    if (baton->is_in_chain()) {
        return fail_self(static_cast<std::uint64_t>(SYS_ERR_DEADLK));
    }

    ExecutionContext* target = baton->thread;
    ExecutionContext* actual_target = target;

    if (baton->state == BatonState::WAIT_START) {
        // 3. WAIT_START: validate tail_baton / actual_target
        Baton* true_target = baton->tail_baton ? baton->tail_baton : baton;
        actual_target = true_target->thread;
        if (actual_target == cur) {
            return fail_self(static_cast<std::uint64_t>(SYS_ERR_DEADLK));
        }

        auto unwind_frozen_invalid = [&](SchedReason reason, std::uint64_t detail,
                                         bool use_detail, bool orphan_target) -> DispatchDecision {
            Thread* actual_t = static_cast<Thread*>(actual_target);
            if (true_target == baton) {
                baton->state = BatonState::IDLE;
                baton->tail_baton = nullptr;
                baton->sub_min_baton = nullptr;
                if (orphan_target) {
                    baton->thread = nullptr;
                }
                set_baton_switch_result(cur, reason, detail);
                return {cur, DispatchMode::Normal};
            }
            if (quantum_us > 0) {
                baton->quantum = quantum_us;
                baton->remaining = quantum_us;
                baton->lazy_delta = 0;
            }
            Scheduler& sched = Kernel::instance().getScheduler();
            Baton* cur_b = cur->get_active_baton();
            if (!cur_b) cur_b = sched.running_baton;
            baton->caller_baton = cur_b;
            if (cur_b) {
                cur_b->callee_baton = baton;
                cur_b->state = BatonState::WAIT_RETURN;
            }
            baton->state = BatonState::WAIT_RETURN;
            true_target->state = BatonState::RUNNING;
            cartesianPush(sched.cartesian_root, cur_b, baton);
            sched.cartesian_root = cartesianZipMerge(sched.cartesian_root, baton->sub_min_baton);
            baton->sub_min_baton = nullptr;
            baton->tail_baton = nullptr;
            sched.running_baton = true_target;
            Thread* next = sched.popBatonAndReturnToCaller(
                actual_t, true_target, reason, oz::x86_64::rdtsc(), detail, use_detail, orphan_target);
            return {next, DispatchMode::Normal};
        };

        if (!actual_target || actual_target->is_dead()) {
            return unwind_frozen_invalid(SchedReason::ORPHANED, 0, true, true);
        }
        if (actual_target->state == ThreadState::Unconfigured || actual_target->pml4_phys.get() == 0) {
            if (!actual_target->is_dead() && actual_target->pml4_phys.get() == 0) {
                actual_target->state = ThreadState::Unconfigured;
            }
            return unwind_frozen_invalid(SchedReason::FAULT, 0, true, false);
        }
        Thread* actual_t = static_cast<Thread*>(actual_target);
        if (actual_t->pending_fault_vector != 0) {
            std::uint8_t vec = actual_t->pending_fault_vector;
            actual_t->pending_fault_vector = 0;
            actual_t->state = ThreadState::Dead;
            if (actual_t->own_baton == true_target) actual_t->own_baton = nullptr;
            if (actual_t->borrowed_baton == true_target) actual_t->borrowed_baton = nullptr;
            true_target->thread = nullptr;
            return unwind_frozen_invalid(SchedReason::FAULT, vec, true, true);
        }
        if (actual_target->is_blocked() || actual_target->get_active_baton() != true_target) {
            return unwind_frozen_invalid(SchedReason::BLOCKED, 0, true, false);
        }
    } else {
        // 4. IDLE: thread == nullptr or Dead
        if (!target || target->is_dead()) {
            baton->thread = nullptr;
            return fail_self(static_cast<std::uint64_t>(SchedReason::ORPHANED));
        }
        // 5. IDLE: reject self switch
        if (target == cur) {
            return fail_self(static_cast<std::uint64_t>(SYS_ERR_DEADLK));
        }
        // 6. IDLE: Unconfigured / no VSpace
        if (target->state == ThreadState::Unconfigured || target->pml4_phys.get() == 0) {
            return fail_self(static_cast<std::uint64_t>(SYS_ERR_INVALID_STATE));
        }
        Thread* target_t = static_cast<Thread*>(target);
        if (target_t->pending_fault_vector != 0) {
            std::uint8_t vec = target_t->pending_fault_vector;
            target_t->pending_fault_vector = 0;
            target_t->state = ThreadState::Dead;
            if (target_t->own_baton == baton) target_t->own_baton = nullptr;
            if (target_t->borrowed_baton == baton) target_t->borrowed_baton = nullptr;
            baton->thread = nullptr;
            set_baton_switch_result(cur, SchedReason::FAULT, vec);
            return {cur, DispatchMode::Normal};
        }
        // 7. IDLE: Blocked* or active baton mismatch
        if (target->is_blocked() || target->get_active_baton() != baton) {
            return fail_self(static_cast<std::uint64_t>(SchedReason::BLOCKED));
        }
    }

    // 8. Explicit quantum injection and budget check after passing all validations
    if (quantum_us > 0) {
        baton->quantum = quantum_us;
        baton->remaining = quantum_us;
        baton->lazy_delta = 0;
    }

    if (!baton->has_budget()) {
        return fail_self(static_cast<std::uint64_t>(SchedReason::TIMEOUT));
    }

    auto& sched = Kernel::instance().getScheduler();
    Baton* current_baton = cur->get_active_baton();
    if (!current_baton) current_baton = sched.running_baton;

    if (baton->state == BatonState::WAIT_START) {
        Baton* true_target = baton->tail_baton ? baton->tail_baton : baton;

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
        sched.rearmLapicTimerFromCartesianRoot();
        return {static_cast<Thread*>(actual_target), DispatchMode::Normal};
    }

    baton->caller_baton = current_baton;
    if (current_baton) {
        current_baton->callee_baton = baton;
        current_baton->state = BatonState::WAIT_RETURN;
    }

    baton->state = BatonState::RUNNING;
    cartesianPush(sched.cartesian_root, current_baton, baton);
    sched.running_baton = baton;
    sched.rearmLapicTimerFromCartesianRoot();
    return {static_cast<Thread*>(target), DispatchMode::Normal};
}

IpcPayload sys_baton_inject_handler(Capability* slot, std::uint64_t budget_us) {
    if (!slot || slot->type() != CapType::Baton) {
        return IpcPayload(SYS_ERR_INVALID_TYPE);
    }
    if (!slot->has_rights(CapRights::WRITE)) {
        return IpcPayload(SYS_ERR_PERM);
    }

    auto baton_cap = TypedCap<BatonData>::from(slot);
    if (!baton_cap || !baton_cap->baton) {
        return IpcPayload(static_cast<std::uint64_t>(SYS_ERR_INVALID));
    }
    Baton* baton = baton_cap->baton;

    if (baton->state == BatonState::RUNNING) {
        return IpcPayload(SYS_ERR_BUSY);
    }
    if (baton->state == BatonState::WAIT_RETURN) {
        return IpcPayload(SYS_ERR_INVALID);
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

    return IpcPayload(0);
}

IpcPayload sys_baton_bind_notification_handler(ExecutionContext* ctx, Capability* slot, std::uint64_t notif_cptr, std::uint64_t badge) {
    if (!slot || slot->type() != CapType::Baton) {
        return IpcPayload(SYS_ERR_INVALID_TYPE);
    }
    if (!slot->has_rights(CapRights::WRITE)) {
        return IpcPayload(SYS_ERR_PERM);
    }

    auto baton_cap = TypedCap<BatonData>::from(slot);
    if (!baton_cap || !baton_cap->baton) return IpcPayload(SYS_ERR_INVALID);
    Baton* baton = baton_cap->baton;

    Notification* notif = nullptr;
    if (notif_cptr != 0) {
        ResolvedSlot notif_res = resolve_cslot(ctx, notif_cptr);
        if (notif_res.error != 0 || !notif_res.slot || notif_res.slot->type() != CapType::Notification) {
            return IpcPayload(SYS_ERR_INVALID);
        }
        if (!notif_res.slot->has_rights(CapRights::WRITE)) {
            return IpcPayload(SYS_ERR_PERM);
        }
        if (auto notif_cap = TypedCap<NotificationData>::from(notif_res.slot)) {
            notif = notif_cap->notification;
        }
    }

    baton->bound_notif = notif;
    baton->bound_badge = badge;
    if (baton->dispatch_state() == BatonDispatchState::Ready) {
        baton->signal_bound_notif();
    }
    return IpcPayload(0);
}

IpcPayload sys_baton_set_budget_handler(Capability* slot, std::uint64_t budget_us) {
    if (!slot || slot->type() != CapType::Baton) {
        return IpcPayload(SYS_ERR_INVALID_TYPE);
    }
    if (!slot->has_rights(CapRights::WRITE)) {
        return IpcPayload(SYS_ERR_PERM);
    }

    auto baton_cap = TypedCap<BatonData>::from(slot);
    if (!baton_cap || !baton_cap->baton) {
        return IpcPayload(SYS_ERR_INVALID);
    }
    Baton* baton = baton_cap->baton;

    if (!baton->is_irq_baton) {
        return IpcPayload(SYS_ERR_INVALID_TYPE);
    }

    if (baton->state == BatonState::RUNNING) {
        return IpcPayload(SYS_ERR_BUSY);
    }

    baton->remaining = budget_us;
    baton->quantum = budget_us;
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

    return IpcPayload(0);
}

} // namespace oz
