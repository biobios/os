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
        return {cur};
    };

    if (!cur) return {nullptr};
    auto& sched = Kernel::instance().getScheduler();
    Baton* current_baton = cur->get_active_baton();
    if (!current_baton) current_baton = sched.current_domain->running_baton;

    auto fail_unwind = [&](SchedReason reason) -> DispatchDecision {
        if (current_baton) {
            current_baton->record_unwind(reason, 0);
        }
        return fail_self(static_cast<std::uint64_t>(reason));
    };

    auto baton_cap = TypedCap<BatonData>::from(slot);
    if (!baton_cap) {
        return fail_self(static_cast<std::uint64_t>(SYS_ERR_INVALID_TYPE));
    }
    if (!baton_cap.has_right(ObjectRights::Baton::USE)) {
        return fail_self(static_cast<std::uint64_t>(SYS_ERR_PERM));
    }
    if (!baton_cap->baton) {
        return fail_unwind(SchedReason::ORPHANED);
    }
    Baton* baton = baton_cap->baton;

    // 1. Common: reject active / waiting-return baton in chain (deadlock guard)
    if (baton->is_in_chain()) {
        return fail_self(static_cast<std::uint64_t>(SYS_ERR_DEADLK));
    }

    // 2. Validate call-chain depth BEFORE any subchain splicing / mutation
    std::size_t caller_depth = 0;
    for (Baton* p = current_baton; p != nullptr && caller_depth <= 32; p = p->get_caller()) {
        ++caller_depth;
    }
    std::size_t sub_depth = 1;
    if (baton->get_state() == BatonState::WAIT_START) {
        sub_depth = 0;
        for (Baton* s = baton; s != nullptr && sub_depth <= 32; s = s->get_callee()) {
            ++sub_depth;
        }
    }
    if (caller_depth + sub_depth > 32) {
        return fail_self(static_cast<std::uint64_t>(SYS_ERR_DEADLK));
    }

    Thread* target = baton->thread;

    if (baton->get_state() == BatonState::WAIT_START) {
        if (quantum_us == 0 && !baton->has_budget()) {
            return fail_unwind(SchedReason::TIMEOUT);
        }

        // 3. WAIT_START: validate tail_baton / actual_target
        Baton* true_target = baton->get_tail() ? baton->get_tail() : baton;
        Thread* actual_target = true_target->thread;
        if (actual_target == cur) {
            return fail_self(static_cast<std::uint64_t>(SYS_ERR_DEADLK));
        }
    } else {
        // 4. IDLE: thread == nullptr
        if (!target) {
            return fail_unwind(SchedReason::ORPHANED);
        }
        // 5. IDLE: reject self switch
        if (target == cur) {
            return fail_self(static_cast<std::uint64_t>(SYS_ERR_DEADLK));
        }
        // 6. IDLE: Blocked* or active baton mismatch
        if (target->is_blocked() || target->get_active_baton() != baton) {
            return fail_unwind(SchedReason::BLOCKED);
        }
    }

    // 8. Validate budget BEFORE mutating baton budget
    if (quantum_us == 0 && !baton->has_budget()) {
        return fail_unwind(SchedReason::TIMEOUT);
    }

    if (quantum_us > 0) {
        baton->set_budget(quantum_us);
    }

    std::uint64_t now = oz::x86_64::rdtsc();
    sched.chargeAndPause(cur, now);

    if (baton->get_state() == BatonState::WAIT_START) {
        sched.spliceFrozenSubchain(current_baton, baton);
        return sched.resolveCurrentDispatch(nullptr, nullptr, {});
    }

    sched.current_domain->push_leaf(current_baton, baton);
    sched.rearmLapicTimerFromCartesianRoot();
    return {target};
}

IpcPayload sys_baton_bind_notification_handler(Capability* slot, Capability* notif_slot, NotifMask mask) {
    auto baton_cap = TypedCap<BatonData>::from(slot);
    if (!baton_cap) {
        return IpcPayload(SYS_ERR_INVALID_TYPE);
    }
    if (!baton_cap.has_right(ObjectRights::Baton::BIND_NOTIF)) {
        return IpcPayload(SYS_ERR_PERM);
    }
    if (!baton_cap->baton) return IpcPayload(SYS_ERR_INVALID);
    Baton* baton = baton_cap->baton;

    auto notif_val = validate_notification_binding(notif_slot, mask.lo, mask.hi);
    if (notif_val.error != 0) {
        return IpcPayload(notif_val.error);
    }
    mask = notif_val.effective_mask;

    Capability baton_pin;
    Capability notif_pin;
    cap_derive_temp(slot, &baton_pin);
    if (notif_slot != nullptr) {
        cap_derive_temp(notif_slot, &notif_pin);
    }

    if (!baton->bound_notif_cslot.is_null()) {
        cdt_remove_and_reparent(&baton->bound_notif_cslot);
    }

    bool ok = true;
    if (notif_slot != nullptr) {
        ok = !baton_pin.is_null() && !notif_pin.is_null() &&
             cap_bind_slot<BindingSlotKind::BatonBoundNotif>(&baton->bound_notif_cslot, &notif_pin, baton, mask);
        if (ok && baton->dispatch_state() == BatonDispatchState::Ready) {
            baton->signal_bound_notif();
        }
    }

    return IpcPayload(ok ? 0 : SYS_ERR_INVALID);
}

InvocationOutcome dispatch_baton_invocation(Thread* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::Baton) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto baton_cap = TypedCap<BatonData>::from(resolved.slot);
    if (!baton_cap || !baton_cap->baton) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));

    auto op = static_cast<BatonOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE || op == BatonOp::Derive) {
        return handle_object_derive(ctx, resolved.slot, args);
    }
    if (auto err = require_no_input_cap_unless_accepted(op, args); err != 0) {
        return InvocationOutcome::tier1Error(err);
    }
    switch (op) {
        case BatonOp::Switch:
            return InvocationOutcome::dispatch(sys_baton_switch_handler(ctx, resolved.slot, args.payload[0]));

        case BatonOp::BindNotif: {
            auto in = resolve_invocation_input_cap(ctx, resolved.slot, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);
            return InvocationOutcome::payloadOnly(
                sys_baton_bind_notification_handler(resolved.slot, in.slot, NotifMask{args.payload[0], args.payload[1]}));
        }

        case BatonOp::GetState: {
            if (!baton_cap.has_right(ObjectRights::Baton::READ_STATE)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            const std::uint64_t flags = args.payload[0];
            if ((flags & ~BatonGetStateFlags::PEEK) != 0) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            Baton* baton = baton_cap->baton;
            std::uint64_t remaining_us = 0;
            if (baton->is_infinite) {
                remaining_us = ~0ULL;
            } else {
                BatonChainLocation loc = locate_baton_chain(baton);
                if (baton->is_in_chain() || (loc.frozen_root != nullptr && loc.frozen_root != baton)) {
                    cartesianPushDownPathTo(baton);
                }
                remaining_us = baton->get_effective_remaining();
                Scheduler& sched = Kernel::instance().getScheduler();
                if (loc.domain != nullptr && loc.domain == sched.current_domain &&
                    ctx != nullptr && ctx->last_switched_in != 0) {
                    const std::uint64_t now = oz::x86_64::rdtsc();
                    if (now >= ctx->last_switched_in) {
                        std::uint64_t tsc_per_us = oz::x86_64::getTSCTicksPerUs();
                        if (tsc_per_us == 0) tsc_per_us = 1;
                        const std::uint64_t elapsed_us =
                            (loc.domain->fractional_tsc + (now - ctx->last_switched_in)) / tsc_per_us;
                        remaining_us = (remaining_us > elapsed_us) ? (remaining_us - elapsed_us) : 0;
                    }
                }
            }
            const std::uint64_t meta = pack_baton_state_meta(
                baton->get_state(), baton->dispatch_state(), baton->is_infinite);
            const SchedReason reason = baton->last_unwind_reason();
            const std::uint64_t detail = baton->last_unwind_detail();
            if ((flags & BatonGetStateFlags::PEEK) == 0) {
                baton->clear_last_unwind();
            }
            return InvocationOutcome::payloadOnly(
                IpcPayload(0, meta, remaining_us, static_cast<std::uint64_t>(reason), detail));
        }

        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

} // namespace oz
