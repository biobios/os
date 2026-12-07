#include "core/syscall/InvocationHelpers.hpp"
#include "core/Baton.hpp"
#include "core/Notification.hpp"
#include "core/Scheduler.hpp"
#include "core/CartesianTree.hpp"
#include "core/Kernel.hpp"
#include "hardware/x86_64.hpp"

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
    if (!slot->rights().has_object(ObjectRights::Baton::USE)) {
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
        if (quantum_us == 0 && !baton->has_budget()) {
            return fail_self(static_cast<std::uint64_t>(SchedReason::TIMEOUT));
        }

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
            sched.spliceFrozenSubchain(cur_b, baton);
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
            std::uint8_t vec = 0;
            terminate_thread_on_pending_fault(actual_t, true_target, false, vec);
            Thread* survivor = static_cast<Thread*>(true_target->thread);
            if (survivor && survivor != cur && survivor->is_dispatchable()) {
                actual_target = survivor;
            } else {
                return unwind_frozen_invalid(SchedReason::FAULT, vec, true, true);
            }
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
            std::uint8_t vec = 0;
            terminate_thread_on_pending_fault(target_t, baton, false, vec);
            Thread* survivor = static_cast<Thread*>(baton->thread);
            if (survivor && survivor != cur && survivor->is_dispatchable()) {
                target = survivor;
                actual_target = survivor;
            } else {
                set_baton_switch_result(cur, SchedReason::FAULT, vec);
                return {cur, DispatchMode::Normal};
            }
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

    std::size_t caller_depth = 0;
    for (Baton* p = current_baton; p != nullptr && caller_depth <= 32; p = p->caller_baton) {
        ++caller_depth;
    }
    std::size_t sub_depth = 1;
    if (baton->state == BatonState::WAIT_START) {
        sub_depth = 0;
        for (Baton* s = baton; s != nullptr && sub_depth <= 32; s = s->callee_baton) {
            ++sub_depth;
        }
    }
    if (caller_depth + sub_depth > 32) {
        return fail_self(static_cast<std::uint64_t>(SYS_ERR_DEADLK));
    }

    sched.chargeActiveChain(cur, oz::x86_64::rdtsc());

    if (baton->state == BatonState::WAIT_START) {
        sched.spliceFrozenSubchain(current_baton, baton);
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
    if (!slot->rights().has_object(ObjectRights::Baton::INJECT)) {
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

    return IpcPayload(0);
}

IpcPayload sys_baton_bind_notification_handler(Capability* slot, Capability* notif_slot, std::uint64_t badge, CNode* notif_parent_cnode) {
    if (!slot || slot->type() != CapType::Baton) {
        return IpcPayload(SYS_ERR_INVALID_TYPE);
    }
    if (!slot->rights().has_object(ObjectRights::Baton::BIND_NOTIF)) {
        return IpcPayload(SYS_ERR_PERM);
    }

    auto baton_cap = TypedCap<BatonData>::from(slot);
    if (!baton_cap || !baton_cap->baton) return IpcPayload(SYS_ERR_INVALID);
    Baton* baton = baton_cap->baton;

    if (notif_slot != nullptr) {
        if (notif_slot->type() != CapType::Notification) {
            return IpcPayload(SYS_ERR_INVALID_TYPE);
        }
        if (!notif_slot->rights().has_object(ObjectRights::Notification::WRITE)) {
            return IpcPayload(SYS_ERR_PERM);
        }
        auto notif_cap = TypedCap<NotificationData>::from(notif_slot);
        if (!notif_cap || !notif_cap->notification) {
            return IpcPayload(SYS_ERR_INVALID);
        }
        if (notif_cap->badge != 0) {
            badge = notif_cap->badge;
        }
    }

    baton->add_ref();
    if (notif_parent_cnode) notif_parent_cnode->add_ref();

    if (!baton->bound_notif_cslot.is_null()) {
        cdt_remove_and_reparent(&baton->bound_notif_cslot);
    }

    bool alive = (baton->get_ref_count() > 1);
    if (alive && notif_slot != nullptr && !notif_slot->is_null()) {
        cap_bind_slot(&baton->bound_notif_cslot, notif_slot, BindingSlotKind::BatonBoundNotif, baton, badge, true);
        if (baton->dispatch_state() == BatonDispatchState::Ready) {
            baton->signal_bound_notif();
        }
    }

    if (notif_parent_cnode) notif_parent_cnode->release();
    baton->release();
    return IpcPayload(0);
}

InvocationOutcome dispatch_baton_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::Baton) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto baton_cap = TypedCap<BatonData>::from(resolved.slot);
    if (!baton_cap || !baton_cap->baton) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));

    auto op = static_cast<BatonOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE) op = BatonOp::Derive;
    switch (op) {
        case BatonOp::Derive:
            return handle_object_derive(ctx, resolved.slot, args);

        case BatonOp::Switch:
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            return InvocationOutcome::dispatch(sys_baton_switch_handler(static_cast<Thread*>(ctx), resolved.slot, args.payload[0]));

        case BatonOp::Inject:
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            return InvocationOutcome::payloadOnly(sys_baton_inject_handler(resolved.slot, args.payload[0]));

        case BatonOp::BindNotif: {
            auto in = resolve_invocation_input_cap(ctx, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);
            return InvocationOutcome::payloadOnly(
                sys_baton_bind_notification_handler(resolved.slot, in.slot, args.payload[0], in.parent_cnode));
        }

        default:
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

} // namespace oz
