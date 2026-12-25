#include "core/syscall/InvocationHelpers.hpp"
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

InvocationOutcome tcb_unbind_sched_node(CapSlot* target_slot, Thread* target_thread) {
    SchedNode* old_own = target_thread->own_sched;
    if (!old_own && target_thread->own_sched_cslot.is_null()) {
        return InvocationOutcome::payloadOnly(IpcPayload(0));
    }
    auto target_pin = target_slot->derive_unchecked();
    (void)target_pin;
    if (old_own) {
        old_own->thread = nullptr;
    }
    target_thread->detach_own_sched_cslot();
    return InvocationOutcome::payloadOnly(IpcPayload(0));
}

InvocationOutcome tcb_bind_sched_node(CapSlot* target_slot, Thread* target_thread, CapSlot* sched_slot) {
    auto sched_opt = CapSlotRefOf<SchedNodeData>::try_from(sched_slot);
    if (!sched_opt) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    auto sched_cap = *sched_opt;
    if (!sched_cap.has_right(ObjectRights::SchedNode::USE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
    if (!sched_cap->sched_node) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    SchedNode* new_sched = sched_cap->sched_node.get();

    // Binding own_sched on a call-chain callee (call_prev != nullptr) is permitted;
    // its get_active_sched() remains call_root->own_sched until Reply/CancelIPC, so
    // dispatch/unwind paths treat new_sched as non-dispatchable (BLOCKED) until then.
    Thread* attach_target = target_thread->is_call_root()
                                ? as_thread(find_call_leaf(target_thread))
                                : target_thread;

    bool bound = false;
    {
        auto target_pin = target_slot->derive_unchecked();
        auto sched_pin = sched_slot->derive_unchecked();

        // Capture notify root/state without holding a live SchedNodeNotifyTx across detach,
        // since detaching target_thread->own_sched may destroy a frozen-root ancestor.
        SchedNode* before_notify_node = resolve_notify_sched_node(new_sched);
        SchedNodeDispatchState before_notify_state =
            before_notify_node ? before_notify_node->dispatch_state()
                               : SchedNodeDispatchState::Unready;

        if (new_sched->thread) {
            Thread* holder = new_sched->thread;
            Thread* prev_owner = nullptr;
            if (holder->own_sched == new_sched) {
                prev_owner = holder;
            } else if (holder->call_root != nullptr) {
                Thread* root_t = as_thread(holder->call_root);
                if (root_t && root_t->own_sched == new_sched) {
                    prev_owner = root_t;
                }
            }
            if (prev_owner && prev_owner != target_thread) {
                new_sched->thread = nullptr;
                prev_owner->detach_own_sched_cslot();
            }
        }

        if (target_pin && target_pin->is_valid()) {
            if (target_thread->own_sched) {
                target_thread->own_sched->thread = nullptr;
            }
            target_thread->detach_own_sched_cslot();
        }

        if (target_pin && target_pin->is_valid() && sched_pin && target_thread->own_sched_cslot.is_null()) {
            if (auto sched_ref = CapSlotRefOf<SchedNodeData>::try_from(*sched_pin)) {
                SchedNode* notify_node = resolve_notify_sched_node(new_sched);
                SchedNodeDispatchState notify_before =
                    (notify_node == before_notify_node)
                        ? before_notify_state
                        : (notify_node ? notify_node->dispatch_state()
                                       : SchedNodeDispatchState::Unready);
                target_thread->own_sched_cslot = SchedNodeData::create_bound_own_sched(*sched_ref, target_thread);
                bound = true;
                target_thread->own_sched = new_sched;
                new_sched->thread = attach_target;
                if (notify_node &&
                    notify_before == SchedNodeDispatchState::Unready &&
                    notify_node->dispatch_state() == SchedNodeDispatchState::Ready) {
                    notify_node->signal_bound_notif();
                }
            }
        }
    }

    if (!bound) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
    return InvocationOutcome::payloadOnly(IpcPayload(0));
}

} // namespace

InvocationOutcome dispatch_tcb_invocation(Thread* ctx, CapSlot& receiver_slot, const InvocationArgs& args) {
    if (receiver_slot.type() != CapType::TCB) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto tcb_opt = CapSlotRefOf<TcbData>::try_from(receiver_slot);
    if (!tcb_opt || !(*tcb_opt)->tcb) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    auto tcb_cap = *tcb_opt;
    Thread* target_thread = tcb_cap->tcb.get();

    auto op = static_cast<TCBOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE || op == TCBOp::Derive) {
        return handle_object_derive(ctx, receiver_slot, args);
    }
    if (auto err = require_no_input_cap_unless_accepted(op, args); err != 0) {
        return InvocationOutcome::tier1Error(err);
    }
    switch (op) {
        case TCBOp::SetCSpace: {
            auto in = resolve_invocation_input_cap(ctx, receiver_slot, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!tcb_cap.has_right(ObjectRights::Tcb::CONFIGURE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            if (in.slot.type() != CapType::CNode) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
            CapRights req_rights = in.slot.rights();
            if (args.payload[0] != 0) {
                if (!parse_cap_rights_arg(args.payload[0], req_rights)) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                }
                if (!req_rights.is_subset_of(in.slot.rights())) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                }
            }
            std::int64_t guard_err = validate_tcb_reconfig_guards(target_thread);
            if (guard_err != 0) {
                return InvocationOutcome::payloadOnly(IpcPayload(guard_err));
            }
            bool copied = false;
            {
                auto target_pin = receiver_slot.derive_unchecked();
                auto input_pin = in.slot.derive_unchecked();

                target_thread->root_cslot.reset();

                if (target_pin && target_pin->is_valid() && input_pin && input_pin->is_valid()) {
                    if (auto derived = input_pin->derive(req_rights)) {
                        target_thread->root_cslot = CNodeSlot(std::move(*derived));
                        copied = true;
                    }
                }
            }
            if (!copied) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::SetVSpace: {
            auto in = resolve_invocation_input_cap(ctx, receiver_slot, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!tcb_cap.has_right(ObjectRights::Tcb::CONFIGURE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            auto pt_opt = CapSlotRefOf<PageTableData>::try_from(in.slot);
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
            std::int64_t guard_err = validate_tcb_reconfig_guards(target_thread);
            if (guard_err != 0) {
                return InvocationOutcome::payloadOnly(IpcPayload(guard_err));
            }
            bool bound = false;
            {
                auto target_pin = receiver_slot.derive_unchecked();
                auto input_pin = in.slot.derive_unchecked();

                target_thread->vspace_cslot.reset();

                if (target_pin && target_pin->is_valid() && input_pin) {
                    if (auto pt_ref = CapSlotRefOf<PageTableData>::try_from(*input_pin)) {
                        target_thread->vspace_cslot = PageTableData::create_bound_vspace(*pt_ref, target_thread);
                        bound = true;
                    }
                }
            }
            if (!bound) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::SetContext: {
            if (!tcb_cap.has_right(ObjectRights::Tcb::SET_CONTEXT)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            std::int64_t guard_err = validate_tcb_reconfig_guards(target_thread);
            if (guard_err != 0) {
                return InvocationOutcome::payloadOnly(IpcPayload(guard_err));
            }
            std::uint64_t rip = args.payload[0];
            std::uint64_t user_rsp = args.payload[1];
            UserVirtAddr user_rip{}, user_stack{};
            if (!UserVirtAddr::try_from(rip, user_rip) || !user_rip.is_non_null() ||
                !UserVirtAddr::try_from(user_rsp, user_stack) || !user_stack.is_non_null()) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }

            target_thread->init_user_context(rip, user_rsp);
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::SetFaultEp: {
            auto in = resolve_invocation_input_cap(ctx, receiver_slot, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!tcb_cap.has_right(ObjectRights::Tcb::CONFIGURE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            std::uint32_t effective_mask = 0;
            if (in.has_slot()) {
                if (in.slot.type() != CapType::SendEndpoint) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
                }
                if ((args.payload[0] >> 32) != 0) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                }
                std::uint32_t raw_mask = static_cast<std::uint32_t>(args.payload[0]);
                if ((raw_mask & ~USER_FAULT_EXCEPTION_MASK) != 0) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                }
                const auto* ep_cap = in.slot.as<SendEndpointData>();
                if (!ep_cap || !ep_cap->endpoint) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                effective_mask = (raw_mask == 0) ? DEFAULT_FAULT_EP_MASK : raw_mask;
            }

            bool ok = true;
            {
                auto target_pin = receiver_slot.derive_unchecked();
                std::optional<CapSlot> input_pin;
                if (in.has_slot()) {
                    input_pin = in.slot.derive_unchecked();
                }

                target_thread->fault_ep_mask = 0;
                target_thread->fault_ep_cslot.reset();

                if (in.has_slot()) {
                    ok = false;
                    if (target_pin && target_pin->is_valid() && input_pin) {
                        if (auto ep_ref = CapSlotRefOf<SendEndpointData>::try_from(*input_pin)) {
                            target_thread->fault_ep_cslot = SendEndpointData::create_bound_fault_ep(*ep_ref, target_thread);
                            target_thread->fault_ep_mask = effective_mask;
                            ok = true;
                        }
                    }
                }
            }
            if (!ok) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::SetFaultNotif: {
            auto in = resolve_invocation_input_cap(ctx, receiver_slot, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!tcb_cap.has_right(ObjectRights::Tcb::CONFIGURE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            auto notif_val = validate_notification_binding(in.slot_ptr(), args.payload[0], args.payload[1]);
            if (notif_val.error != 0) {
                return InvocationOutcome::payloadOnly(IpcPayload(notif_val.error));
            }
            NotifMask effective_mask = notif_val.effective_mask;

            bool ok = true;
            {
                auto target_pin = receiver_slot.derive_unchecked();
                std::optional<CapSlot> input_pin;
                if (in.has_slot()) {
                    input_pin = in.slot.derive_unchecked();
                }

                target_thread->fault_notif_cslot.reset();

                if (in.has_slot()) {
                    ok = false;
                    if (target_pin && target_pin->is_valid() && input_pin) {
                        if (auto notif_ref = CapSlotRefOf<SendNotificationData>::try_from(*input_pin)) {
                            target_thread->fault_notif_cslot = SendNotificationData::create_bound_notif(*notif_ref, effective_mask);
                            ok = true;
                        }
                    }
                    if (ok && target_thread->state == ThreadState::BlockedOnFault) {
                        target_thread->signal_fault_notif();
                    }
                }
            }
            if (!ok) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::ResumeFault: {
            if (!tcb_cap.has_right(ObjectRights::Tcb::SET_CONTEXT)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            if (target_thread == ctx) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
            if (target_thread->state != ThreadState::BlockedOnFault || target_thread->call_next != nullptr) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_STATE));
            }

            SchedNodeNotifyTx tx(resolve_notify_sched_node(target_thread->get_active_sched()));
            target_thread->clear_fault_info();
            target_thread->state = ThreadState::Runnable;
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::GetFaultInfo: {
            if (!tcb_cap.has_right(ObjectRights::Tcb::READ_STATE)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (target_thread->state != ThreadState::BlockedOnFault) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_STATE));
            }
            const TcbFaultInfo& f = target_thread->last_fault;
            return InvocationOutcome::payloadOnly(
                IpcPayload(0, f.vector, f.error_code, f.fault_addr, f.rip, f.rsp));
        }

        case TCBOp::CancelIPC: {
            if (!tcb_cap.has_right(ObjectRights::Tcb::CANCEL_IPC)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            if (target_thread->state == ThreadState::BlockedOnCall && target_thread->call_next != nullptr) {
                Thread* cur_t = ctx;
                std::int64_t err = cut_call_chain_after(target_thread, cur_t);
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
            auto target_pin = receiver_slot.derive_unchecked();
            (void)target_pin;
            bool cancel_ok = target_thread->cancel_ipc(/*allow_auto_revoke=*/true);
            if (!cancel_ok) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_STATE));
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::GetCPUTime: {
            if (!tcb_cap.has_right(ObjectRights::Tcb::READ_STATE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            return InvocationOutcome::payloadOnly(IpcPayload(0, target_thread->total_cpu_tsc));
        }

        case TCBOp::BindSchedNode: {
            auto in = resolve_invocation_input_cap(ctx, receiver_slot, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!tcb_cap.has_right(ObjectRights::Tcb::BIND_SCHED_NODE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            if (!in.has_slot()) {
                return tcb_unbind_sched_node(&receiver_slot, target_thread);
            }
            return tcb_bind_sched_node(&receiver_slot, target_thread, in.slot_ptr());
        }

        case TCBOp::GetId: {
            if (!tcb_cap.has_right(ObjectRights::Tcb::READ_STATE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            return InvocationOutcome::payloadOnly(IpcPayload(0, target_thread->id));
        }

        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

} // namespace oz
