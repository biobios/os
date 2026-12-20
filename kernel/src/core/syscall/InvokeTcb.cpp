#include "core/syscall/InvocationHelpers.hpp"
#include "core/Thread.hpp"
#include "core/SchedNode.hpp"
#include "core/Scheduler.hpp"
#include "core/Kernel.hpp"
#include "core/PageTableObject.hpp"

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

InvocationOutcome tcb_unbind_sched_node(Capability* target_slot, Thread* target_thread) {
    SchedNode* old_own = target_thread->own_sched;
    if (!old_own && target_thread->own_sched_cslot.is_null()) {
        return InvocationOutcome::payloadOnly(IpcPayload(0));
    }
    Capability target_pin;
    cap_derive_temp(target_slot, &target_pin);
    if (old_own) {
        old_own->thread = nullptr;
    }
    target_thread->detach_own_sched_cslot();
    return InvocationOutcome::payloadOnly(IpcPayload(0));
}

InvocationOutcome tcb_bind_sched_node(Capability* target_slot, Thread* target_thread, Capability* sched_slot) {
    auto sched_cap = TypedCap<SchedNodeData>::from(sched_slot);
    if (!sched_cap) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    if (!sched_cap.has_right(ObjectRights::SchedNode::USE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
    if (!sched_cap->sched_node) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    SchedNode* new_sched = sched_cap->sched_node;

    // Binding own_sched on a call-chain callee (call_prev != nullptr) is permitted;
    // its get_active_sched() remains call_root->own_sched until Reply/CancelIPC, so
    // dispatch/unwind paths treat new_sched as non-dispatchable (BLOCKED) until then.
    Thread* attach_target = target_thread->is_call_root()
                                ? as_thread(find_call_leaf(target_thread))
                                : target_thread;

    bool bound = false;
    {
        Capability target_pin;
        Capability sched_pin;
        cap_derive_temp(target_slot, &target_pin);
        cap_derive_temp(sched_slot, &sched_pin);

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

        if (!target_pin.is_null()) {
            if (target_thread->own_sched) {
                target_thread->own_sched->thread = nullptr;
            }
            target_thread->detach_own_sched_cslot();
        }

        if (!target_pin.is_null() && !sched_pin.is_null()) {
            SchedNode* notify_node = resolve_notify_sched_node(new_sched);
            SchedNodeDispatchState notify_before =
                (notify_node == before_notify_node)
                    ? before_notify_state
                    : (notify_node ? notify_node->dispatch_state()
                                   : SchedNodeDispatchState::Unready);
            bound = cap_bind_slot<BindingSlotKind::ThreadOwnSchedNode>(
                &target_thread->own_sched_cslot, &sched_pin, target_thread);
            if (bound) {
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

InvocationOutcome dispatch_tcb_invocation(Thread* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::TCB) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto tcb_cap = TypedCap<TcbData>::from(resolved.slot);
    if (!tcb_cap || !tcb_cap->tcb) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    Thread* target_thread = tcb_cap->tcb;

    auto op = static_cast<TCBOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE || op == TCBOp::Derive) {
        return handle_object_derive(ctx, resolved.slot, args);
    }
    if (auto err = require_no_input_cap_unless_accepted(op, args); err != 0) {
        return InvocationOutcome::tier1Error(err);
    }
    switch (op) {
        case TCBOp::SetCSpace: {
            auto in = resolve_invocation_input_cap(ctx, resolved.slot, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!tcb_cap.has_right(ObjectRights::Tcb::CONFIGURE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            if (in.slot->type() != CapType::CNode) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
            CapRights req_rights = in.slot->rights();
            if (args.payload[0] != 0) {
                if (!parse_cap_rights_arg(args.payload[0], req_rights)) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                }
                if (!req_rights.is_subset_of(in.slot->rights())) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                }
            }
            std::int64_t guard_err = validate_tcb_reconfig_guards(target_thread);
            if (guard_err != 0) {
                return InvocationOutcome::payloadOnly(IpcPayload(guard_err));
            }
            bool copied = false;
            {
                Capability target_pin;
                Capability input_pin;
                cap_derive_temp(resolved.slot, &target_pin);
                cap_derive_temp(in.slot, &input_pin);

                if (!target_thread->root_cslot.is_null()) {
                    cdt_remove_and_reparent(&target_thread->root_cslot);
                }

                if (!target_pin.is_null() && !input_pin.is_null()) {
                    copied = cap_copy_slot(&target_thread->root_cslot, &input_pin, req_rights);
                }
            }
            if (!copied) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::SetVSpace: {
            auto in = resolve_invocation_input_cap(ctx, resolved.slot, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!tcb_cap.has_right(ObjectRights::Tcb::CONFIGURE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            auto pt_cap = TypedCap<PageTableData>::from(in.slot);
            if (!pt_cap) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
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
                Capability target_pin;
                Capability input_pin;
                cap_derive_temp(resolved.slot, &target_pin);
                cap_derive_temp(in.slot, &input_pin);

                if (!target_thread->vspace_cslot.is_null()) {
                    cdt_remove_and_reparent(&target_thread->vspace_cslot);
                }

                if (!target_pin.is_null() && !input_pin.is_null()) {
                    bound = cap_bind_slot<BindingSlotKind::ThreadVSpace>(
                        &target_thread->vspace_cslot, &input_pin, target_thread);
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
            auto in = resolve_invocation_input_cap(ctx, resolved.slot, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!tcb_cap.has_right(ObjectRights::Tcb::CONFIGURE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            std::uint32_t effective_mask = 0;
            if (in.slot) {
                if (in.slot->type() != CapType::SendEndpoint) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
                }
                if ((args.payload[0] >> 32) != 0) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                }
                std::uint32_t raw_mask = static_cast<std::uint32_t>(args.payload[0]);
                if ((raw_mask & ~USER_FAULT_EXCEPTION_MASK) != 0) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                }
                auto ep_cap = TypedCap<SendEndpointData>::from(in.slot);
                if (!ep_cap || !ep_cap->endpoint) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                effective_mask = (raw_mask == 0) ? DEFAULT_FAULT_EP_MASK : raw_mask;
            }

            bool ok = true;
            {
                Capability target_pin;
                Capability input_pin;
                cap_derive_temp(resolved.slot, &target_pin);
                if (in.slot) {
                    cap_derive_temp(in.slot, &input_pin);
                }

                target_thread->fault_ep_mask = 0;
                if (!target_thread->fault_ep_cslot.is_null()) {
                    cdt_remove_and_reparent(&target_thread->fault_ep_cslot);
                }

                if (in.slot) {
                    ok = !target_pin.is_null() && !input_pin.is_null() &&
                         cap_bind_slot<BindingSlotKind::ThreadFaultEp>(
                             &target_thread->fault_ep_cslot, &input_pin, target_thread);
                    if (ok) {
                        target_thread->fault_ep_mask = effective_mask;
                    }
                }
            }
            if (!ok) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::SetFaultNotif: {
            auto in = resolve_invocation_input_cap(ctx, resolved.slot, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!tcb_cap.has_right(ObjectRights::Tcb::CONFIGURE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            auto notif_val = validate_notification_binding(in.slot, args.payload[0], args.payload[1]);
            if (notif_val.error != 0) {
                return InvocationOutcome::payloadOnly(IpcPayload(notif_val.error));
            }
            NotifMask effective_mask = notif_val.effective_mask;

            bool ok = true;
            {
                Capability target_pin;
                Capability input_pin;
                cap_derive_temp(resolved.slot, &target_pin);
                if (in.slot) {
                    cap_derive_temp(in.slot, &input_pin);
                }

                if (!target_thread->fault_notif_cslot.is_null()) {
                    cdt_remove_and_reparent(&target_thread->fault_notif_cslot);
                }

                if (in.slot) {
                    ok = !target_pin.is_null() && !input_pin.is_null() &&
                         cap_bind_slot<BindingSlotKind::ThreadFaultNotif>(
                             &target_thread->fault_notif_cslot, &input_pin, target_thread, effective_mask);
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
                cleanup_ipc_send_slot(target_thread);
                return InvocationOutcome::payloadOnly(IpcPayload(0));
            }
            Capability target_pin;
            cap_derive_temp(resolved.slot, &target_pin);
            bool cancel_ok = target_thread->cancel_ipc();
            if (!cancel_ok) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_STATE));
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::GetCPUTime: {
            if (!tcb_cap.has_right(ObjectRights::Tcb::READ_STATE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            return InvocationOutcome::payloadOnly(IpcPayload(0, target_thread->total_cpu_tsc));
        }

        case TCBOp::BindSchedNode: {
            auto in = resolve_invocation_input_cap(ctx, resolved.slot, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!tcb_cap.has_right(ObjectRights::Tcb::BIND_SCHED_NODE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            if (!in.slot) {
                return tcb_unbind_sched_node(resolved.slot, target_thread);
            }
            return tcb_bind_sched_node(resolved.slot, target_thread, in.slot);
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
