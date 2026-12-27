#include <oz/SchedTypes.hpp>
#include "core/syscall/InvocationHelpers.hpp"
#include "core/sched/SchedNode.hpp"
#include "core/ipc/DeferredSignalList.hpp"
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
                                   loc_a.domain == sched.currentDomain() &&
                                   loc_a.domain->running_sched == caller_node);
    const bool a_is_standalone_wait = (caller_node->get_state() == SchedNodeState::WAIT_START &&
                                       !caller_node->is_frozen_root() &&
                                       caller_node->get_caller() == nullptr);
    if (!a_is_active_leaf && !a_is_standalone_wait) {
        return fail(SYS_ERR_BUSY);
    }

    // 2. Validate callee (B): must not be in an active chain, bound to a BaseDomain, or already a child of another node
    if (callee_node->is_in_chain() || callee_node->get_caller() != nullptr ||
        !callee_node->caller_cslot.is_null() || callee_node->bound_base_cpu_id() != INVALID_CPU_ID) {
        return fail(SYS_ERR_DEADLK);
    }

    // 3. Validate cycle & call-chain depth (<= 32, excluding internal virtual root) BEFORE any mutation
    std::size_t caller_depth = 0;
    for (SchedNode* p = caller_node; p != nullptr && caller_depth <= 32; p = p->get_caller()) {
        if (!p->is_virtual_root) {
            ++caller_depth;
        }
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
        if (true_target->get_effective_thread() == cur) {
            return fail(SYS_ERR_DEADLK);
        }
    }

    // 5. Phase 1: discover active CPUs; Phase 2: Rank 0 (CpuId asc) -> Rank 1 -> Rank 4 -> Rank 6
    const std::uint32_t cpu_a = find_active_cpu_for_sched(caller_node);
    const std::uint32_t cpu_b = find_active_cpu_for_sched(callee_node);
    DetachedCapSlot rollback_callee_cslot{};
    DeferredSignalList deferred{};
    std::int64_t bind_err = 0;
    {
        RemoteCpuStopPair g_exec(cpu_a, cpu_b);
        {
            auto g_slots = lock_set_ordered(
                "sched_switch_slots",
                caller_slot.slot_lock(), callee_slot.slot_lock());
            auto g_nodes = lock_two_ordered(caller_node->state_lock(), callee_node->state_lock());
            if (caller_node->get_callee() != nullptr || !caller_node->callee_cslot.is_null()) {
                bind_err = SYS_ERR_BUSY;
            } else if (callee_node->is_in_chain() || callee_node->get_caller() != nullptr ||
                       !callee_node->caller_cslot.is_null() || callee_node->bound_base_cpu_id() != INVALID_CPU_ID) {
                bind_err = SYS_ERR_DEADLK;
            } else {
                {
                    SpinlockGuard g_cdt(callee_node->cdt_lock(), "sched_switch_callee_cdt");
                    caller_node->callee_cslot = SchedNodeData::create_bound_callee_sched(callee_cap, caller_node);
                }
                if (caller_node->callee_cslot.is_null()) {
                    bind_err = SYS_ERR_NO_MEMORY;
                } else {
                    {
                        SpinlockGuard g_cdt(caller_node->cdt_lock(), "sched_switch_caller_cdt");
                        callee_node->caller_cslot = SchedNodeData::create_bound_caller_sched(caller_cap, callee_node);
                    }
                    if (callee_node->caller_cslot.is_null()) {
                        SpinlockGuard g_cdt(callee_node->cdt_lock(), "sched_switch_rollback_cdt");
                        caller_node->callee_cslot.detach_into(rollback_callee_cslot);
                        bind_err = SYS_ERR_NO_MEMORY;
                    } else {
                        // 6. Apply TimeLimit if specified (0 preserves existing RemainingTime)
                        if (time_limit_us > 0) {
                            callee_node->set_remaining_time(time_limit_us);
                        }
                    }
                }
            }
        }
        if (bind_err == 0) {
            // 7. Attach as frozen pre-link or push onto active domain and let resolveCurrentDispatch switch/unwind
            if (a_is_standalone_wait) {
                caller_node->attach_prelinked_callee(callee_node, &deferred);
            } else {
                std::uint64_t now = oz::x86_64::rdtsc();
                (void)sched.chargeAndPause(cur, now);

                if (callee_node->is_frozen_root()) {
                    sched.spliceFrozenSubchain(caller_node, callee_node);
                } else {
                    sched.currentDomain()->push_leaf(caller_node, callee_node);
                }
            }
        }
    }
    if (!rollback_callee_cslot.is_null()) {
        rollback_callee_cslot.reset();
    }
    deferred.flush();
    if (bind_err == 0 && a_is_standalone_wait && caller_node->is_dispatch_ready()) {
        wake_idle_cpu_for_root_sched(caller_node);
    }
    if (bind_err != 0) {
        return fail(bind_err);
    }
    // Return payloadOnly(0) so finalize_kernel_invocation writes immediate success to cur
    // before resolveCurrentDispatch switches to callee's tail or immediately unwinds back to A.
    return InvocationOutcome::payloadOnly(IpcPayload(0));
}

IpcPayload sys_sched_node_bind_notification_handler(
    const PinnedCapRefOf<SchedNodeData>& sched_cap, CapSlot* notif_slot, NotifMask mask) {
    if (!sched_cap.has_right(ObjectRights::SchedNode::BIND_NOTIF)) {
        return IpcPayload(SYS_ERR_PERM);
    }
    if (!sched_cap->sched_node) return IpcPayload(SYS_ERR_INVALID);
    SchedNode* node = sched_cap->sched_node.get();

    DetachedCapSlot old_notif{};
    DeferredSignalList deferred{};
    int err = 0;
    {
        SpinlockGuard g_src(maybe_slot_lock(notif_slot), "sched_bind_notif_slot");
        auto notif_val = validate_notification_binding(notif_slot, mask.lo, mask.hi);
        if (notif_val.error != 0) {
            return IpcPayload(notif_val.error);
        }
        mask = notif_val.effective_mask;

        SpinlockGuard g_s(node->state_lock());
        if (notif_slot && !notif_slot->is_null()) {
            auto src_ref = CapSlotRefOf<SendNotificationData>::try_from(notif_slot);
            if (!src_ref || !(*src_ref)->notification) {
                return IpcPayload(SYS_ERR_INVALID);
            }
            if (!node->bound_notif_cslot.is_null()) {
                SpinlockGuard g_old(
                    cdt_lock_for_slot(node->bound_notif_cslot.slot()),
                    "sched_unbind_notif_cdt");
                node->bound_notif_cslot.detach_into(old_notif);
            }
            {
                SpinlockGuard g_cdt(
                    (*src_ref)->notification->cdt_lock(),
                    "sched_bind_notif_cdt");
                node->bound_notif_cslot = SendNotificationData::create_bound_notif(*src_ref, mask);
                if (node->bound_notif_cslot.is_null()) {
                    err = SYS_ERR_INVALID;
                }
            }
            if (err == 0 && !node->bound_notif_cslot.is_null() &&
                node->dispatch_state() == SchedNodeDispatchState::Ready) {
                node->collect_bound_notif_locked(deferred);
            }
        } else if (!node->bound_notif_cslot.is_null()) {
            SpinlockGuard g_old(
                cdt_lock_for_slot(node->bound_notif_cslot.slot()),
                "sched_unbind_notif_cdt");
            node->bound_notif_cslot.detach_into(old_notif);
        }
    }
    old_notif.reset();
    deferred.flush();
    return IpcPayload(err);
}

InvocationOutcome dispatch_sched_node_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args) {
    return dispatch_typed_invocation<SchedNodeData, SchedNodeOp>(
        ctx, receiver, args,
        [&](PinnedCapRefOf<SchedNodeData>& sched_cap, SchedNodeOp op) -> InvocationOutcome {
            if (!sched_cap->sched_node) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            switch (op) {
        case SchedNodeOp::Switch: {
            auto in = resolve_invocation_input_cap(ctx, receiver, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);
            return sys_sched_node_switch_handler(ctx, *receiver.cdt_parent_slot(), *in.slot_ptr(), args.payload[0]);
        }

        case SchedNodeOp::BindNotif: {
            auto in = resolve_invocation_input_cap(ctx, receiver, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);
            return InvocationOutcome::payloadOnly(
                sys_sched_node_bind_notification_handler(sched_cap, in.slot_ptr(), NotifMask{args.payload[0], args.payload[1]}));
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
            std::uint64_t meta = 0;
            {
                SpinlockGuard g_s(node->state_lock());
                if (node->is_infinite) {
                    remaining_us = ~0ULL;
                } else {
                    SchedNodeChainLocation loc = locate_sched_node_chain(node);
                    if (node->is_in_chain() || (loc.frozen_root != nullptr && loc.frozen_root != node)) {
                        cartesianPushDownPathTo(node);
                    }
                    remaining_us = node->get_effective_remaining();
                    Scheduler& sched = Kernel::instance().getScheduler();
                    if (loc.domain != nullptr && loc.domain == sched.currentDomain() &&
                        ctx != nullptr && ctx->last_switched_in != 0) {
                        const std::uint64_t now = oz::x86_64::rdtsc();
                        if (now >= ctx->last_switched_in) {
                            const std::uint64_t elapsed_us = Scheduler::computeElapsedUs(
                                loc.domain->fractional_tsc, now - ctx->last_switched_in, nullptr);
                            remaining_us = (remaining_us > elapsed_us) ? (remaining_us - elapsed_us) : 0;
                        }
                    }
                }
                meta = pack_sched_node_state_meta(
                    node->get_state(),
                    node->dispatch_state(),
                    node->is_infinite,
                    node->get_callee() != nullptr,
                    node->get_bound_tcb() != nullptr);
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0, meta, remaining_us));
        }

        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
        });
}

} // namespace oz
