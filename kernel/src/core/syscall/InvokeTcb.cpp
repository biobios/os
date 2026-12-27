#include "core/syscall/InvocationHelpers.hpp"
#include "core/ipc/DeferredSignalList.hpp"
#include "core/ipc/Notification.hpp"
#include "core/sched/Thread.hpp"
#include "core/sched/SchedNode.hpp"
#include "core/mem/PageTableObject.hpp"
#include "memory/Address.hpp"

namespace oz {

namespace {

std::int64_t validate_tcb_reconfig_guards(Thread* t) {
    if (!t) return SYS_ERR_INVALID;
    if (t == oz::get_current_context()) {
        return SYS_ERR_BUSY;
    }
    if (t->call_prev != nullptr || t->call_next != nullptr) {
        return SYS_ERR_BUSY;
    }
    SchedNode* active_b = t->get_active_sched();
    if (active_b && (active_b->is_in_chain() || active_b->is_frozen_root())) {
        return SYS_ERR_BUSY;
    }
    if (t->state != ThreadState::Runnable &&
        t->state != ThreadState::BlockedOnFault) {
        return SYS_ERR_INVALID_STATE;
    }
    return 0;
}

InvocationOutcome tcb_unbind_sched_node(Thread* target_thread) {
    SchedNode* old_own = target_thread->own_sched;
    if (!old_own && target_thread->own_sched_cslot.is_null()) {
        return InvocationOutcome::payloadOnly(IpcPayload(0));
    }
    target_thread->detach_own_sched_binding();
    return InvocationOutcome::payloadOnly(IpcPayload(0));
}

// Excluded from rebind_cslot: performs mutual own_sched_cslot/tcb_cslot binding
// and captures notify root/state across detach_own_sched_binding().
InvocationOutcome tcb_bind_sched_node(CapSlotRefOf<TcbData>& tcb_cap, CapSlot& sched_slot) {
    Thread* target_thread = tcb_cap->tcb.get();
    auto sched_opt = CapSlotRefOf<SchedNodeData>::try_from(sched_slot);
    if (!sched_opt) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    auto sched_cap = *sched_opt;
    if (!sched_cap.has_right(ObjectRights::SchedNode::USE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
    if (!sched_cap->sched_node) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    SchedNode* new_sched = sched_cap->sched_node.get();

    // Binding own_sched on a call-chain callee (call_prev != nullptr) is permitted;
    // its get_active_sched() remains call_root->own_sched until Reply/CancelIPC, so
    // dispatch/unwind paths treat new_sched as non-dispatchable (BLOCKED) until then.

    // Capture notify root/state without holding a live SchedNodeNotifyTx across detach,
    // since detaching target_thread->own_sched may destroy a frozen-root ancestor.
    SchedNode* before_notify_node = resolve_notify_sched_node(new_sched);
    SchedNodeDispatchState before_notify_state =
        before_notify_node ? before_notify_node->dispatch_state()
                           : SchedNodeDispatchState::Unready;

    Thread* prev_owner = new_sched->get_bound_tcb();
    if (prev_owner && prev_owner != target_thread) {
        prev_owner->detach_own_sched_binding();
    }

    target_thread->detach_own_sched_binding();

    if (!target_thread->own_sched_cslot.is_null() || !new_sched->tcb_cslot.is_null()) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }

    SchedNode* notify_node = resolve_notify_sched_node(new_sched);
    SchedNodeDispatchState notify_before =
        (notify_node == before_notify_node)
            ? before_notify_state
            : (notify_node ? notify_node->dispatch_state()
                           : SchedNodeDispatchState::Unready);
    DetachedCapSlot rollback_own{};
    DeferredSignalList deferred{};
    int err = 0;
    const std::uint32_t target_cpu = find_active_cpu_for_sched(new_sched);
    {
        RemoteCpuStopGuard g_exec(target_cpu);
        ScopedLockSet<ByteSpinlock, 2> g_slots(
            LockRank::Rank1_CapSlot, "tcb_bind_sched_slots", 0,
            &tcb_cap.slot().slot_lock(), &sched_slot.slot_lock());
        SpinlockGuard g_s(new_sched->state_lock());
        SpinlockGuard g_t(target_thread->state_lock());
        if (!target_thread->own_sched_cslot.is_null() || !new_sched->tcb_cslot.is_null()) {
            err = SYS_ERR_INVALID;
        } else {
            {
                ByteSpinlockGuard g_cdt(new_sched->cdt_lock(), LockRank::Rank6_Cdt, "tcb_bind_own_sched_cdt");
                target_thread->own_sched_cslot = SchedNodeData::create_bound_own_sched(sched_cap, target_thread);
            }
            if (target_thread->own_sched_cslot.is_null()) {
                err = SYS_ERR_INVALID;
            } else {
                {
                    ByteSpinlockGuard g_cdt(target_thread->cdt_lock(), LockRank::Rank6_Cdt, "sched_bind_tcb_cdt");
                    new_sched->tcb_cslot = TcbData::create_bound_sched_tcb(tcb_cap, new_sched);
                }
                if (new_sched->tcb_cslot.is_null()) {
                    ByteSpinlockGuard g_cdt(new_sched->cdt_lock(), LockRank::Rank6_Cdt, "tcb_rollback_own_sched_cdt");
                    target_thread->own_sched_cslot.detach_into(rollback_own);
                    err = SYS_ERR_INVALID;
                } else {
                    target_thread->own_sched = new_sched;
                    if (notify_node == new_sched &&
                        notify_before == SchedNodeDispatchState::Unready &&
                        new_sched->dispatch_state() == SchedNodeDispatchState::Ready) {
                        new_sched->collect_bound_notif_locked(deferred);
                    }
                }
            }
        }
    }
    rollback_own.reset();
    if (err == 0 && notify_node && notify_node != new_sched &&
        notify_before == SchedNodeDispatchState::Unready) {
        SpinlockGuard g_n(notify_node->state_lock());
        if (notify_node->dispatch_state() == SchedNodeDispatchState::Ready) {
            notify_node->collect_bound_notif_locked(deferred);
        }
    }
    deferred.flush();
    return InvocationOutcome::payloadOnly(IpcPayload(err));
}

} // namespace

InvocationOutcome dispatch_tcb_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args) {
    return dispatch_typed_invocation<TcbData, TCBOp>(
        ctx, receiver, args,
        [&](PinnedCapRefOf<TcbData>& tcb_cap, TCBOp op) -> InvocationOutcome {
            if (!tcb_cap->tcb) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            Thread* target_thread = tcb_cap->tcb.get();
            switch (op) {
        case TCBOp::SetCSpace: {
            auto in = resolve_invocation_input_cap(ctx, receiver, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!tcb_cap.has_right(ObjectRights::Tcb::CONFIGURE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            if (in.pin.type() != CapType::CNode) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
            CapRights req_rights = in.pin.rights();
            if (args.payload[0] != 0) {
                if (!parse_cap_rights_arg(args.payload[0], req_rights)) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                }
                if (!req_rights.is_subset_of(in.pin.rights())) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                }
            }
            DetachedCapSlot old_root{};
            std::int64_t out_err = 0;
            const std::uint32_t target_cpu = find_active_cpu_for_tcb(target_thread);
            {
                RemoteCpuStopGuard g_exec(target_cpu);
                ScopedLockSet<ByteSpinlock, 2> g_slots(
                    LockRank::Rank1_CapSlot, "tcb_set_cspace_slots", 0,
                    &in.slot_ptr()->slot_lock(), &target_thread->root_cslot.slot().slot_lock());
                SpinlockGuard g_t(target_thread->state_lock());
                std::int64_t guard_err = validate_tcb_reconfig_guards(target_thread);
                if (guard_err != 0) {
                    out_err = guard_err;
                } else if (in.slot_ptr()->is_null()) {
                    out_err = SYS_ERR_INVALID;
                } else {
                    std::optional<CapSlot> derived{};
                    {
                        ByteSpinlockGuard g_cdt(
                            cdt_lock_for_slot(*in.slot_ptr()), LockRank::Rank6_Cdt, "tcb_set_cspace_cdt");
                        derived = in.slot_ptr()->derive(req_rights);
                    }
                    if (!derived) {
                        out_err = SYS_ERR_INVALID;
                    } else {
                        if (!target_thread->root_cslot.is_null()) {
                            ByteSpinlockGuard g_old(
                                cdt_lock_for_slot(target_thread->root_cslot.slot()),
                                LockRank::Rank6_Cdt, "tcb_old_cspace_cdt");
                            target_thread->root_cslot.detach_into(old_root);
                        }
                        target_thread->root_cslot = CNodeSlot(std::move(*derived));
                    }
                }
            }
            old_root.reset();
            return InvocationOutcome::payloadOnly(IpcPayload(out_err));
        }

        case TCBOp::SetVSpace: {
            auto in = resolve_invocation_input_cap(ctx, receiver, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!tcb_cap.has_right(ObjectRights::Tcb::CONFIGURE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            auto pt_opt = PinnedCapRefOf<PageTableData>::try_from(in.pin);
            if (!pt_opt) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
            auto pt_cap = *pt_opt;
            if (!pt_cap.has_right(ObjectRights::PageTable::BIND_VSPACE)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (!pt_cap->self_pt || pt_cap->self_pt->level() != 4) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            DetachedCapSlot old_vspace{};
            std::int64_t err = 0;
            const std::uint32_t target_cpu = find_active_cpu_for_tcb(target_thread);
            {
                RemoteCpuStopGuard g_exec(target_cpu);
                ByteSpinlockGuard g_src(in.slot_ptr()->slot_lock(), LockRank::Rank1_CapSlot, "tcb_set_vspace_slot");
                SpinlockGuard g_t(target_thread->state_lock());
                std::int64_t guard_err = validate_tcb_reconfig_guards(target_thread);
                if (guard_err != 0) {
                    err = guard_err;
                } else {
                    auto src_ref = CapSlotRefOf<PageTableData>::try_from(in.slot_ptr());
                    if (!src_ref || !(*src_ref)->self_pt) {
                        err = SYS_ERR_INVALID;
                    } else {
                        if (!target_thread->vspace_cslot.is_null()) {
                            ByteSpinlockGuard g_old(
                                cdt_lock_for_slot(target_thread->vspace_cslot.slot()),
                                LockRank::Rank6_Cdt, "tcb_unbind_vspace_cdt");
                            target_thread->vspace_cslot.detach_into(old_vspace);
                        }
                        {
                            ByteSpinlockGuard g_cdt(
                                (*src_ref)->self_pt->cdt_lock(), LockRank::Rank6_Cdt, "tcb_bind_vspace_cdt");
                            target_thread->vspace_cslot = PageTableData::create_bound_vspace(*src_ref, target_thread);
                        }
                        if (target_thread->vspace_cslot.is_null()) {
                            err = SYS_ERR_INVALID;
                        }
                    }
                }
            }
            old_vspace.reset();
            return InvocationOutcome::payloadOnly(IpcPayload(err));
        }

        case TCBOp::SetContext: {
            if (!tcb_cap.has_right(ObjectRights::Tcb::SET_CONTEXT)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            std::uint64_t rip = args.payload[0];
            std::uint64_t user_rsp = args.payload[1];
            UserVirtAddr user_rip{}, user_stack{};
            if (!UserVirtAddr::try_from(rip, user_rip) || !user_rip.is_non_null() ||
                !UserVirtAddr::try_from(user_rsp, user_stack) || !user_stack.is_non_null()) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            std::int64_t guard_err = 0;
            const std::uint32_t target_cpu = find_active_cpu_for_tcb(target_thread);
            {
                RemoteCpuStopGuard g_exec(target_cpu);
                SpinlockGuard g_t(target_thread->state_lock());
                guard_err = validate_tcb_reconfig_guards(target_thread);
                if (guard_err == 0) {
                    target_thread->init_user_context(rip, user_rsp);
                }
            }
            return InvocationOutcome::payloadOnly(IpcPayload(guard_err));
        }

        case TCBOp::SetFaultEp: {
            auto in = resolve_invocation_input_cap(ctx, receiver, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!tcb_cap.has_right(ObjectRights::Tcb::CONFIGURE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            std::uint32_t effective_mask = 0;
            if (in.has_slot()) {
                if (in.pin.type() != CapType::SendEndpoint) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
                }
                if ((args.payload[0] >> 32) != 0) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                }
                std::uint32_t raw_mask = static_cast<std::uint32_t>(args.payload[0]);
                if ((raw_mask & ~USER_FAULT_EXCEPTION_MASK) != 0) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                }
                const auto* ep_cap = in.pin.as<SendEndpointData>();
                if (!ep_cap || !ep_cap->endpoint) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                effective_mask = (raw_mask == 0) ? DEFAULT_FAULT_EP_MASK : raw_mask;
            }

            DetachedCapSlot old_ep{};
            int err = 0;
            {
                ScopedLockSet<ByteSpinlock, 1> g_src(
                    LockRank::Rank1_CapSlot, "tcb_set_fep_slot", 0,
                    in.has_slot() ? &in.slot_ptr()->slot_lock() : nullptr);
                SpinlockGuard g_t(target_thread->state_lock());
                target_thread->fault_ep_mask = 0;
                if (in.has_slot()) {
                    auto src_ref = CapSlotRefOf<SendEndpointData>::try_from(in.slot_ptr());
                    if (!src_ref || !(*src_ref)->endpoint) {
                        err = SYS_ERR_INVALID;
                    } else {
                        if (!target_thread->fault_ep_cslot.is_null()) {
                            ByteSpinlockGuard g_old(
                                cdt_lock_for_slot(target_thread->fault_ep_cslot.slot()),
                                LockRank::Rank6_Cdt, "tcb_unbind_fep_cdt");
                            target_thread->fault_ep_cslot.detach_into(old_ep);
                        }
                        {
                            ByteSpinlockGuard g_cdt(
                                (*src_ref)->endpoint->cdt_lock(),
                                LockRank::Rank6_Cdt, "tcb_bind_fep_cdt");
                            target_thread->fault_ep_cslot = SendEndpointData::create_bound_fault_ep(*src_ref, target_thread);
                        }
                        if (target_thread->fault_ep_cslot.is_null()) {
                            err = SYS_ERR_INVALID;
                        } else {
                            target_thread->fault_ep_mask = effective_mask;
                        }
                    }
                } else if (!target_thread->fault_ep_cslot.is_null()) {
                    ByteSpinlockGuard g_old(
                        cdt_lock_for_slot(target_thread->fault_ep_cslot.slot()),
                        LockRank::Rank6_Cdt, "tcb_unbind_fep_cdt");
                    target_thread->fault_ep_cslot.detach_into(old_ep);
                }
            }
            old_ep.reset();
            return InvocationOutcome::payloadOnly(IpcPayload(err));
        }

        case TCBOp::SetFaultNotif: {
            auto in = resolve_invocation_input_cap(ctx, receiver, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!tcb_cap.has_right(ObjectRights::Tcb::CONFIGURE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            auto notif_val = validate_notification_binding(in.slot_ptr(), args.payload[0], args.payload[1]);
            if (notif_val.error != 0) {
                return InvocationOutcome::payloadOnly(IpcPayload(notif_val.error));
            }
            NotifMask effective_mask = notif_val.effective_mask;

            DetachedCapSlot old_notif{};
            DeferredSignalList deferred{};
            int err = 0;
            {
                ScopedLockSet<ByteSpinlock, 1> g_src(
                    LockRank::Rank1_CapSlot, "tcb_set_fnotif_slot", 0,
                    in.has_slot() ? &in.slot_ptr()->slot_lock() : nullptr);
                SpinlockGuard g_t(target_thread->state_lock());
                if (in.has_slot()) {
                    auto src_ref = CapSlotRefOf<SendNotificationData>::try_from(in.slot_ptr());
                    if (!src_ref || !(*src_ref)->notification) {
                        err = SYS_ERR_INVALID;
                    } else {
                        if (!target_thread->fault_notif_cslot.is_null()) {
                            ByteSpinlockGuard g_old(
                                cdt_lock_for_slot(target_thread->fault_notif_cslot.slot()),
                                LockRank::Rank6_Cdt, "tcb_unbind_fnotif_cdt");
                            target_thread->fault_notif_cslot.detach_into(old_notif);
                        }
                        {
                            ByteSpinlockGuard g_cdt(
                                (*src_ref)->notification->cdt_lock(),
                                LockRank::Rank6_Cdt, "tcb_bind_fnotif_cdt");
                            target_thread->fault_notif_cslot = SendNotificationData::create_bound_notif(*src_ref, effective_mask);
                        }
                        if (target_thread->fault_notif_cslot.is_null()) {
                            err = SYS_ERR_INVALID;
                        } else if (target_thread->state == ThreadState::BlockedOnFault) {
                            (void)target_thread->collect_fault_notif_locked(deferred);
                        }
                    }
                } else if (!target_thread->fault_notif_cslot.is_null()) {
                    ByteSpinlockGuard g_old(
                        cdt_lock_for_slot(target_thread->fault_notif_cslot.slot()),
                        LockRank::Rank6_Cdt, "tcb_unbind_fnotif_cdt");
                    target_thread->fault_notif_cslot.detach_into(old_notif);
                }
            }
            old_notif.reset();
            deferred.flush();
            return InvocationOutcome::payloadOnly(IpcPayload(err));
        }

        case TCBOp::ResumeFault: {
            if (!tcb_cap.has_right(ObjectRights::Tcb::SET_CONTEXT)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            if (target_thread == ctx) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
            RefPtr<SchedNode> notify_pin{};
            {
                SpinlockGuard g_t(target_thread->state_lock());
                if (target_thread->state != ThreadState::BlockedOnFault || target_thread->call_next != nullptr) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_STATE));
                }
                SchedNode* active_s = resolve_notify_sched_node(target_thread->get_active_sched());
                if (active_s && active_s->get_ref_count() > 0) {
                    notify_pin = ref_from_this(active_s);
                }
                target_thread->clear_fault_info();
                target_thread->state = ThreadState::Runnable;
            }
            if (notify_pin) {
                DeferredSignalList deferred{};
                {
                    SpinlockGuard g_s(notify_pin->state_lock());
                    if (notify_pin->dispatch_state() == SchedNodeDispatchState::Ready) {
                        notify_pin->collect_bound_notif_locked(deferred);
                    }
                }
                deferred.flush();
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::GetFaultInfo: {
            if (!tcb_cap.has_right(ObjectRights::Tcb::READ_STATE)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            TcbFaultInfo f{};
            {
                SpinlockGuard g_t(target_thread->state_lock());
                if (target_thread->state != ThreadState::BlockedOnFault) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_STATE));
                }
                f = target_thread->last_fault;
            }
            return InvocationOutcome::payloadOnly(
                IpcPayload(0, f.vector, f.error_code, f.fault_addr, f.rip, f.rsp));
        }

        case TCBOp::CancelIPC: {
            if (!tcb_cap.has_right(ObjectRights::Tcb::CANCEL_IPC)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            if (target_thread->state == ThreadState::BlockedOnCall && target_thread->call_next != nullptr) {
                Thread* cur_t = ctx;
                std::int64_t err = 0;
                DeferredSignalList deferred{};
                const std::uint32_t target_cpu = find_active_cpu_for_tcb(target_thread);
                {
                    RemoteCpuStopGuard g_exec(target_cpu);
                    err = cut_call_chain_after(target_thread, cur_t, &deferred);
                }
                deferred.flush();
                if (err != 0) {
                    return InvocationOutcome::payloadOnly(IpcPayload(static_cast<std::uint64_t>(err)));
                }
                bool is_fault_ipc = target_thread->is_in_fault_ipc();
                while (consume_or_release_recv_placeholder(target_thread)) {}
                if (!is_fault_ipc) {
                    set_ipc_status_only(target_thread, static_cast<std::uint64_t>(SYS_ERR_CANCELLED));
                }
                if (is_fault_ipc) {
                    enter_blocked_on_fault_from_ipc_cancel(target_thread);
                } else {
                    oz::unblock_thread(target_thread);
                }
                cleanup_ipc_send_slot(target_thread, /*allow_auto_revoke=*/true);
                return InvocationOutcome::payloadOnly(IpcPayload(0));
            }
            bool cancel_ok = target_thread->cancel_ipc(/*allow_auto_revoke=*/true);
            if (!cancel_ok) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_STATE));
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::GetCPUTime: {
            if (!tcb_cap.has_right(ObjectRights::Tcb::READ_STATE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            std::uint64_t tsc = 0;
            {
                SpinlockGuard g_t(target_thread->state_lock());
                tsc = target_thread->total_cpu_tsc;
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0, tsc));
        }

        case TCBOp::BindSchedNode: {
            auto in = resolve_invocation_input_cap(ctx, receiver, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!tcb_cap.has_right(ObjectRights::Tcb::BIND_SCHED_NODE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            if (!in.has_slot()) {
                return tcb_unbind_sched_node(target_thread);
            }
            auto tcb_slot_ref = CapSlotRefOf<TcbData>::try_from(receiver.cdt_parent_slot());
            if (!tcb_slot_ref) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            return tcb_bind_sched_node(*tcb_slot_ref, *in.slot_ptr());
        }

        case TCBOp::GetId: {
            if (!tcb_cap.has_right(ObjectRights::Tcb::READ_STATE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            return InvocationOutcome::payloadOnly(IpcPayload(0, target_thread->id));
        }

        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
        });
}

} // namespace oz
