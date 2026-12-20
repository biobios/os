#include "core/syscall/InvocationHelpers.hpp"
#include "core/SchedNode.hpp"
#include "core/Notification.hpp"
#include "core/Scheduler.hpp"
#include "core/CartesianTree.hpp"
#include "core/Kernel.hpp"
#include "hardware/x86_64.hpp"

namespace oz {

DispatchDecision sys_sched_node_switch_handler(Thread* cur, Capability* slot, std::uint64_t time_limit_us) {
    auto fail_self = [&](std::uint64_t status) -> DispatchDecision {
        set_invocation_result(cur, IpcPayload(status));
        return {cur};
    };

    if (!cur) return {nullptr};
    auto& sched = Kernel::instance().getScheduler();
    SchedNode* current_sched = cur->get_active_sched();
    if (!current_sched) current_sched = sched.current_domain->running_sched;

    auto fail_unwind = [&](SchedReason reason) -> DispatchDecision {
        if (current_sched) {
            current_sched->record_unwind(reason, 0);
        }
        return fail_self(static_cast<std::uint64_t>(reason));
    };

    auto sched_cap = TypedCap<SchedNodeData>::from(slot);
    if (!sched_cap) {
        return fail_self(static_cast<std::uint64_t>(SYS_ERR_INVALID_TYPE));
    }
    if (!sched_cap.has_right(ObjectRights::SchedNode::USE)) {
        return fail_self(static_cast<std::uint64_t>(SYS_ERR_PERM));
    }
    if (!sched_cap->sched_node) {
        return fail_unwind(SchedReason::ORPHANED);
    }
    SchedNode* node = sched_cap->sched_node;

    // 1. Common: reject active / waiting-return SchedNode in chain (deadlock guard)
    if (node->is_in_chain()) {
        return fail_self(static_cast<std::uint64_t>(SYS_ERR_DEADLK));
    }

    // 2. Validate call-chain depth BEFORE any subchain splicing / mutation
    std::size_t caller_depth = 0;
    for (SchedNode* p = current_sched; p != nullptr && caller_depth <= 32; p = p->get_caller()) {
        ++caller_depth;
    }
    std::size_t sub_depth = 1;
    if (node->is_frozen_root()) {
        sub_depth = 0;
        for (SchedNode* s = node; s != nullptr && sub_depth <= 32; s = s->get_callee()) {
            ++sub_depth;
        }
    }
    if (caller_depth + sub_depth > 32) {
        return fail_self(static_cast<std::uint64_t>(SYS_ERR_DEADLK));
    }

    Thread* target = node->thread;

    if (node->is_frozen_root()) {
        // 3. Frozen WAIT_START: validate tail_sched / actual_target
        SchedNode* true_target = node->get_tail() ? node->get_tail() : node;
        Thread* actual_target = true_target->thread;
        if (actual_target == cur) {
            return fail_self(static_cast<std::uint64_t>(SYS_ERR_DEADLK));
        }
    } else {
        // 4. Standalone WAIT_START: thread == nullptr
        if (!target) {
            return fail_unwind(SchedReason::ORPHANED);
        }
        // 5. Standalone WAIT_START: reject self switch
        if (target == cur) {
            return fail_self(static_cast<std::uint64_t>(SYS_ERR_DEADLK));
        }
        // 6. Standalone WAIT_START: Blocked* or active SchedNode mismatch
        if (target->is_blocked() || target->get_active_sched() != node) {
            return fail_unwind(SchedReason::BLOCKED);
        }
    }

    // 8. Validate remaining time BEFORE mutating SchedNode remaining_us
    if (time_limit_us == 0 && !node->has_remaining_time()) {
        return fail_unwind(SchedReason::TIMEOUT);
    }

    if (current_sched) {
        if (!current_sched->callee_cslot.is_null()) {
            return fail_self(static_cast<std::uint64_t>(SYS_ERR_BUSY));
        }
        if (!cap_bind_slot<BindingSlotKind::SchedNodeCallee>(&current_sched->callee_cslot, slot, current_sched)) {
            return fail_self(static_cast<std::uint64_t>(SYS_ERR_INVALID));
        }
    }

    if (time_limit_us > 0) {
        node->set_remaining_time(time_limit_us);
    }

    std::uint64_t now = oz::x86_64::rdtsc();
    sched.chargeAndPause(cur, now);

    if (node->is_frozen_root()) {
        sched.spliceFrozenSubchain(current_sched, node);
        return sched.resolveCurrentDispatch(nullptr, nullptr, {});
    }

    sched.current_domain->push_leaf(current_sched, node);
    sched.rearmLapicTimerFromCartesianRoot();
    return {target};
}

IpcPayload sys_sched_node_bind_notification_handler(Capability* slot, Capability* notif_slot, NotifMask mask) {
    auto sched_cap = TypedCap<SchedNodeData>::from(slot);
    if (!sched_cap) {
        return IpcPayload(SYS_ERR_INVALID_TYPE);
    }
    if (!sched_cap.has_right(ObjectRights::SchedNode::BIND_NOTIF)) {
        return IpcPayload(SYS_ERR_PERM);
    }
    if (!sched_cap->sched_node) return IpcPayload(SYS_ERR_INVALID);
    SchedNode* node = sched_cap->sched_node;

    auto notif_val = validate_notification_binding(notif_slot, mask.lo, mask.hi);
    if (notif_val.error != 0) {
        return IpcPayload(notif_val.error);
    }
    mask = notif_val.effective_mask;

    Capability sched_pin;
    Capability notif_pin;
    cap_derive_temp(slot, &sched_pin);
    if (notif_slot != nullptr) {
        cap_derive_temp(notif_slot, &notif_pin);
    }

    if (!node->bound_notif_cslot.is_null()) {
        cdt_remove_and_reparent(&node->bound_notif_cslot);
    }

    bool ok = true;
    if (notif_slot != nullptr) {
        ok = !sched_pin.is_null() && !notif_pin.is_null() &&
             cap_bind_slot<BindingSlotKind::SchedNodeBoundNotif>(&node->bound_notif_cslot, &notif_pin, node, mask);
        if (ok && node->dispatch_state() == SchedNodeDispatchState::Ready) {
            node->signal_bound_notif();
        }
    }

    return IpcPayload(ok ? 0 : SYS_ERR_INVALID);
}

InvocationOutcome dispatch_sched_node_invocation(Thread* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::SchedNode) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto sched_cap = TypedCap<SchedNodeData>::from(resolved.slot);
    if (!sched_cap || !sched_cap->sched_node) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));

    auto op = static_cast<SchedNodeOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE || op == SchedNodeOp::Derive) {
        return handle_object_derive(ctx, resolved.slot, args);
    }
    if (auto err = require_no_input_cap_unless_accepted(op, args); err != 0) {
        return InvocationOutcome::tier1Error(err);
    }
    switch (op) {
        case SchedNodeOp::Switch:
            return InvocationOutcome::dispatch(sys_sched_node_switch_handler(ctx, resolved.slot, args.payload[0]));

        case SchedNodeOp::BindNotif: {
            auto in = resolve_invocation_input_cap(ctx, resolved.slot, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);
            return InvocationOutcome::payloadOnly(
                sys_sched_node_bind_notification_handler(resolved.slot, in.slot, NotifMask{args.payload[0], args.payload[1]}));
        }

        case SchedNodeOp::GetState: {
            if (!sched_cap.has_right(ObjectRights::SchedNode::READ_STATE)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            const std::uint64_t flags = args.payload[0];
            if ((flags & ~SchedNodeGetStateFlags::PEEK) != 0) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            SchedNode* node = sched_cap->sched_node;
            std::uint64_t remaining_us = 0;
            if (node->is_infinite) {
                remaining_us = ~0ULL;
            } else {
                SchedNodeChainLocation loc = locate_sched_node_chain(node);
                if (node->is_in_chain() || (loc.frozen_root != nullptr && loc.frozen_root != node)) {
                    cartesianPushDownPathTo(node);
                }
                remaining_us = node->get_effective_remaining();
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
            const std::uint64_t meta = pack_sched_node_state_meta(
                node->get_state(), node->dispatch_state(), node->is_infinite);
            const SchedReason reason = node->last_unwind_reason();
            const std::uint64_t detail = node->last_unwind_detail();
            if ((flags & SchedNodeGetStateFlags::PEEK) == 0) {
                node->clear_last_unwind();
            }
            return InvocationOutcome::payloadOnly(
                IpcPayload(0, meta, remaining_us, static_cast<std::uint64_t>(reason), detail));
        }

        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

} // namespace oz
