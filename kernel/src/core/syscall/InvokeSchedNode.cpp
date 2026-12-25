#include <oz/SchedTypes.hpp>
#include "core/syscall/InvocationHelpers.hpp"
#include "core/sched/SchedNode.hpp"
#include "core/ipc/Notification.hpp"
#include "core/sched/Scheduler.hpp"
#include "core/sched/CartesianTree.hpp"
#include "core/Kernel.hpp"
#include "hardware/x86_64.hpp"

namespace oz {

InvocationOutcome sys_sched_node_switch_handler(
    Thread* cur, CapSlot& caller_slot, CapSlot& callee_slot, std::uint64_t time_limit_us) {
    auto fail = [](std::int64_t status) -> InvocationOutcome {
        return InvocationOutcome::payloadOnly(IpcPayload(static_cast<std::uint64_t>(status)));
    };

    if (!cur) return InvocationOutcome::dispatch(static_cast<Thread*>(nullptr));
    auto& sched = Kernel::instance().getScheduler();

    auto caller_opt = CapSlotRefOf<SchedNodeData>::try_from(caller_slot);
    if (!caller_opt) {
        return fail(SYS_ERR_INVALID_TYPE);
    }
    auto caller_cap = *caller_opt;
    if (!caller_cap.has_right(ObjectRights::SchedNode::USE)) {
        return fail(SYS_ERR_PERM);
    }
    if (!caller_cap->sched_node) {
        return fail(SYS_ERR_INVALID);
    }

    auto callee_opt = CapSlotRefOf<SchedNodeData>::try_from(callee_slot);
    if (!callee_opt) {
        return fail(SYS_ERR_INVALID_TYPE);
    }
    auto callee_cap = *callee_opt;
    if (!callee_cap.has_right(ObjectRights::SchedNode::USE)) {
        return fail(SYS_ERR_PERM);
    }
    if (!callee_cap->sched_node) {
        return fail(SYS_ERR_INVALID);
    }

    SchedNode* caller_node = caller_cap->sched_node.get();
    SchedNode* callee_node = callee_cap->sched_node.get();

    if (caller_node == callee_node) {
        return fail(SYS_ERR_DEADLK);
    }

    // 1. Validate caller (A): must be either current active leaf or standalone WAIT_START with no callee
    if (caller_node->get_callee() != nullptr || !caller_node->callee_cslot.is_null()) {
        return fail(SYS_ERR_BUSY);
    }
    SchedNodeChainLocation loc_a = locate_sched_node_chain(caller_node);
    const bool a_is_active_leaf = (loc_a.domain != nullptr &&
                                   loc_a.domain == sched.current_domain &&
                                   loc_a.domain->running_sched == caller_node);
    const bool a_is_standalone_wait = (caller_node->get_state() == SchedNodeState::WAIT_START &&
                                       !caller_node->is_frozen_root() &&
                                       caller_node->get_caller() == nullptr);
    if (!a_is_active_leaf && !a_is_standalone_wait) {
        return fail(SYS_ERR_BUSY);
    }

    // 2. Validate callee (B): must not be in an active chain or already a child of another node
    if (callee_node->is_in_chain() || callee_node->get_caller() != nullptr || !callee_node->caller_cslot.is_null()) {
        return fail(SYS_ERR_DEADLK);
    }

    // 3. Validate cycle & call-chain depth (<= 32) BEFORE any mutation
    std::size_t caller_depth = 0;
    for (SchedNode* p = caller_node; p != nullptr && caller_depth <= 32; p = p->get_caller()) {
        ++caller_depth;
    }
    std::size_t sub_depth = 1;
    if (callee_node->is_frozen_root()) {
        sub_depth = 0;
        for (SchedNode* s = callee_node; s != nullptr && sub_depth <= 32; s = s->get_callee()) {
            if (s == caller_node) {
                return fail(SYS_ERR_DEADLK);
            }
            ++sub_depth;
        }
    }
    if (caller_depth + sub_depth > 32) {
        return fail(SYS_ERR_DEADLK);
    }

    // 4. Active leaf self-thread deadlock guard
    if (a_is_active_leaf) {
        SchedNode* true_target = callee_node->is_frozen_root()
                                     ? (callee_node->get_tail() ? callee_node->get_tail() : callee_node)
                                     : callee_node;
        if (true_target->thread == cur) {
            return fail(SYS_ERR_DEADLK);
        }
    }

    // 5. Bind mutual CDT delegation link A <-> B
    caller_node->callee_cslot = SchedNodeData::create_bound_callee_sched(callee_cap, caller_node);
    if (caller_node->callee_cslot.is_null()) {
        return fail(SYS_ERR_NO_MEMORY);
    }
    callee_node->caller_cslot = SchedNodeData::create_bound_caller_sched(caller_cap, callee_node);
    if (callee_node->caller_cslot.is_null()) {
        caller_node->callee_cslot.reset();
        return fail(SYS_ERR_NO_MEMORY);
    }

    // 6. Apply TimeLimit if specified (0 preserves existing RemainingTime)
    if (time_limit_us > 0) {
        callee_node->set_remaining_time(time_limit_us);
    }

    // 7. Attach as frozen pre-link or push onto active domain and let resolveCurrentDispatch switch/unwind
    if (a_is_standalone_wait) {
        caller_node->attach_prelinked_callee(callee_node);
        return InvocationOutcome::payloadOnly(IpcPayload(0));
    }

    std::uint64_t now = oz::x86_64::rdtsc();
    (void)sched.chargeAndPause(cur, now);

    if (callee_node->is_frozen_root()) {
        sched.spliceFrozenSubchain(caller_node, callee_node);
    } else {
        sched.current_domain->push_leaf(caller_node, callee_node);
    }
    // Return payloadOnly(0) so finalize_kernel_invocation writes immediate success to cur
    // before resolveCurrentDispatch switches to callee's tail or immediately unwinds back to A.
    return InvocationOutcome::payloadOnly(IpcPayload(0));
}

IpcPayload sys_sched_node_bind_notification_handler(CapSlot& slot, CapSlot* notif_slot, NotifMask mask) {
    auto sched_opt = CapSlotRefOf<SchedNodeData>::try_from(slot);
    if (!sched_opt) {
        return IpcPayload(SYS_ERR_INVALID_TYPE);
    }
    auto sched_cap = *sched_opt;
    if (!sched_cap.has_right(ObjectRights::SchedNode::BIND_NOTIF)) {
        return IpcPayload(SYS_ERR_PERM);
    }
    if (!sched_cap->sched_node) return IpcPayload(SYS_ERR_INVALID);
    SchedNode* node = sched_cap->sched_node.get();

    auto notif_val = validate_notification_binding(notif_slot, mask.lo, mask.hi);
    if (notif_val.error != 0) {
        return IpcPayload(notif_val.error);
    }
    mask = notif_val.effective_mask;

    node->bound_notif_cslot.reset();

    if (notif_slot) {
        auto notif_ref = CapSlotRefOf<SendNotificationData>::try_from(notif_slot);
        if (!notif_ref) {
            return IpcPayload(SYS_ERR_INVALID);
        }
        node->bound_notif_cslot = SendNotificationData::create_bound_notif(*notif_ref, mask);
        if (node->dispatch_state() == SchedNodeDispatchState::Ready) {
            node->signal_bound_notif();
        }
    }

    return IpcPayload(0);
}

InvocationOutcome dispatch_sched_node_invocation(Thread* ctx, CapSlot& receiver_slot, const InvocationArgs& args) {
    if (receiver_slot.type() != CapType::SchedNode) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto sched_opt = CapSlotRefOf<SchedNodeData>::try_from(receiver_slot);
    if (!sched_opt || !(*sched_opt)->sched_node) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    auto sched_cap = *sched_opt;

    auto op = static_cast<SchedNodeOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE || op == SchedNodeOp::Derive) {
        return handle_object_derive(ctx, receiver_slot, args);
    }
    if (auto err = require_no_input_cap_unless_accepted(op, args); err != 0) {
        return InvocationOutcome::tier1Error(err);
    }
    switch (op) {
        case SchedNodeOp::Switch: {
            auto in = resolve_invocation_input_cap(ctx, receiver_slot, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);
            return sys_sched_node_switch_handler(ctx, receiver_slot, in.slot, args.payload[0]);
        }

        case SchedNodeOp::BindNotif: {
            auto in = resolve_invocation_input_cap(ctx, receiver_slot, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);
            return InvocationOutcome::payloadOnly(
                sys_sched_node_bind_notification_handler(receiver_slot, in.slot_ptr(), NotifMask{args.payload[0], args.payload[1]}));
        }

        case SchedNodeOp::GetState: {
            if (!sched_cap.has_right(ObjectRights::SchedNode::READ_STATE)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (args.payload[0] != 0) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            SchedNode* node = sched_cap->sched_node.get();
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
                node->get_state(),
                node->dispatch_state(),
                node->is_infinite,
                node->get_callee() != nullptr,
                node->thread != nullptr);
            return InvocationOutcome::payloadOnly(IpcPayload(0, meta, remaining_us));
        }

        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

} // namespace oz
