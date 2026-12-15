#include "core/syscall/InvocationHelpers.hpp"
#include "core/TCB.hpp"
#include "core/Baton.hpp"
#include "core/Scheduler.hpp"
#include "core/Kernel.hpp"
#include "core/PageTableObject.hpp"
#include "hardware/x86_64.hpp"

namespace oz {

namespace {

bool is_baton_lent_to_other_chain(const Baton* b, const Thread* expected_root) {
    if (!b || !b->thread) return false;
    const Thread* holder = b->thread;
    return holder->call_prev != nullptr &&
           holder->call_root != static_cast<const CallNode*>(expected_root);
}

bool is_chain_or_frozen(const Baton* b) {
    return b->state == BatonState::RUNNING ||
           b->state == BatonState::WAIT_RETURN ||
           b->state == BatonState::WAIT_START;
}

InvocationOutcome tcb_unbind_baton(Thread* ctx, Capability* target_slot, Thread* target_thread) {
    Scheduler& sched = Kernel::instance().getScheduler();
    Baton* old_own = target_thread->own_baton;
    if (!old_own && target_thread->own_baton_cslot.is_null()) {
        return InvocationOutcome::payloadOnly(IpcPayload(0));
    }
    if (old_own) {
        if (is_baton_lent_to_other_chain(old_own, target_thread)) {
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
        }
        if (old_own->state == BatonState::WAIT_RETURN || old_own->state == BatonState::WAIT_START) {
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
        }
        bool was_self_active = (target_thread == ctx &&
                                target_thread->get_active_baton() == old_own &&
                                sched.current_domain->running_baton == old_own);
        if (old_own->state == BatonState::RUNNING && !was_self_active) {
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
        }

        Capability target_pin;
        cap_derive_temp(target_slot, &target_pin);
        old_own->thread = nullptr;
        target_thread->detach_own_baton_cslot();
        return InvocationOutcome::payloadOnly(IpcPayload(0));
    }
    Capability target_pin;
    cap_derive_temp(target_slot, &target_pin);
    target_thread->detach_own_baton_cslot();
    return InvocationOutcome::payloadOnly(IpcPayload(0));
}

std::int64_t validate_rebind_switch_target(Thread* attach_target, Thread* cur_t, Thread* target_thread) {
    if (!attach_target || attach_target == cur_t) {
        return SYS_ERR_INVALID_STATE;
    }
    if (attach_target->call_prev != nullptr && attach_target->call_root != target_thread) {
        return SYS_ERR_BUSY;
    }
    if (attach_target->is_ipc_blocked() && attach_target->trap_frame.trap_num != TRAP_NUM_SYSCALL) {
        return SYS_ERR_INVALID_STATE;
    }
    if (attach_target->state != ThreadState::Runnable) {
        return SYS_ERR_INVALID_STATE;
    }
    return 0;
}

InvocationOutcome tcb_bind_baton(Thread* ctx, Capability* target_slot, Thread* target_thread, Thread* cur_t, Capability* baton_slot) {
    if (baton_slot->type() != CapType::Baton) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    if (!baton_slot->rights().has_object(ObjectRights::Baton::USE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));

    auto baton_cap = TypedCap<BatonData>::from(baton_slot);
    if (!baton_cap || !baton_cap->baton) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    Baton* new_baton = baton_cap->baton;

    Scheduler& sched = Kernel::instance().getScheduler();
    bool is_rebind_switch = (
        cur_t != nullptr &&
        cur_t->call_prev == nullptr &&
        cur_t->own_baton == new_baton &&
        sched.current_domain->running_baton == new_baton
    );

    if (is_baton_lent_to_other_chain(new_baton, target_thread) ||
        is_baton_lent_to_other_chain(target_thread->own_baton, target_thread)) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
    }
    if (!is_rebind_switch && is_chain_or_frozen(new_baton)) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
    }
    if (target_thread->own_baton != nullptr && target_thread->own_baton != new_baton &&
        is_chain_or_frozen(target_thread->own_baton)) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
    }

    Thread* attach_target = target_thread->is_call_root()
                                ? as_thread(find_call_leaf(target_thread))
                                : target_thread;

    if (is_rebind_switch && ctx != target_thread) {
        std::int64_t err = validate_rebind_switch_target(attach_target, cur_t, target_thread);
        if (err != 0) {
            return InvocationOutcome::payloadOnly(IpcPayload(err));
        }
    }

    std::uint64_t attach_target_id = attach_target ? attach_target->id : 0;
    bool bound = false;
    {
        Capability target_pin;
        Capability baton_pin;
        cap_derive_temp(target_slot, &target_pin);
        cap_derive_temp(baton_slot, &baton_pin);

        BatonNotifyTx tx(new_baton);
        if (new_baton->thread && new_baton->thread != target_thread) {
            Thread* prev_t = new_baton->thread;
            if (prev_t->own_baton == new_baton) {
                prev_t->detach_own_baton_cslot();
            }
        }

        if (!target_pin.is_null()) {
            if (target_thread->own_baton && target_thread->own_baton != new_baton) {
                target_thread->own_baton->thread = nullptr;
            }
            target_thread->detach_own_baton_cslot();
        }

        if (baton_pin.is_null()) {
            tx.cancel();
        }

        if (!target_pin.is_null() && !baton_pin.is_null()) {
            bound = cap_bind_slot(&target_thread->own_baton_cslot, &baton_pin,
                                  BindingSlotKind::ThreadOwnBaton, target_thread);
            if (bound) {
                target_thread->own_baton = new_baton;
                new_baton->thread = attach_target;
            }
        }

        if (is_rebind_switch && !bound) {
            if (!baton_pin.is_null() && new_baton->thread == cur_t &&
                (get_cpu_local().current_thread != cur_t || cur_t->own_baton == nullptr)) {
                new_baton->thread = nullptr;
            }
        }
    }

    if (is_rebind_switch && ctx != target_thread && bound) {
        if (get_cpu_local().current_thread == cur_t) {
            set_invocation_result(cur_t, IpcPayload(0), false, true);
        }
        DispatchDecision pending_dec = sched.takePendingDestructionDecision();
        bool attach_alive = (attach_target_id != 0 && get_thread_by_id(attach_target_id) == attach_target);
        if (!attach_alive || !attach_target->is_dispatchable() ||
            sched.current_domain->running_baton != new_baton ||
            new_baton->thread != attach_target) {
            return InvocationOutcome::dispatch(sched.resolvePostDestructionDecision(pending_dec));
        }
        return InvocationOutcome::dispatch(attach_target);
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
    auto* target_tcb = tcb_cap->tcb;
    auto* target_thread = target_tcb->getThread();
    if (!target_thread) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));

    auto op = static_cast<TCBOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE) op = TCBOp::Derive;
    switch (op) {
        case TCBOp::SetCSpace: {
            auto in = resolve_invocation_input_cap(ctx, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!resolved.slot->rights().has_object(ObjectRights::Tcb::CONFIGURE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            if (in.slot->type() != CapType::CNode) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
            if (!in.slot->can_duplicate()) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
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
                    copied = cap_copy_slot(&target_thread->root_cslot, &input_pin, input_pin.rights());
                }
            }
            if (!copied) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::SetVSpace: {
            auto in = resolve_invocation_input_cap(ctx, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!resolved.slot->rights().has_object(ObjectRights::Tcb::CONFIGURE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            if (in.slot->type() != CapType::VSpace && in.slot->type() != CapType::PageTable) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
            if (!in.slot->rights().has_object(ObjectRights::PageTable::BIND_VSPACE)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            auto pt_cap = TypedCap<PageTableData>::from(in.slot);
            if (!pt_cap || !pt_cap->self_pt || !pt_cap->self_pt->is_bound() || pt_cap->self_pt->level() != 4) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            std::int64_t guard_err = validate_tcb_reconfig_guards(target_thread);
            if (guard_err != 0) {
                return InvocationOutcome::payloadOnly(IpcPayload(guard_err));
            }
            auto* target_vspace = static_cast<VSpace*>(pt_cap->self_pt);

            bool bound = false;
            {
                Capability target_pin;
                Capability input_pin;
                cap_derive_temp(resolved.slot, &target_pin);
                cap_derive_temp(in.slot, &input_pin);

                target_thread->clear_pml4_cache();
                if (!target_thread->vspace_cslot.is_null()) {
                    cdt_remove_and_reparent(&target_thread->vspace_cslot);
                }

                if (!target_pin.is_null() && !input_pin.is_null()) {
                    bound = cap_bind_slot(&target_thread->vspace_cslot, &input_pin,
                                          BindingSlotKind::ThreadVSpace, target_thread);
                    if (bound) {
                        target_thread->pml4_phys = target_vspace->getPhysicalPML4();
                    }
                }
            }
            if (!bound) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::SetContext: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) {
                return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            }
            if (!resolved.slot->rights().has_object(ObjectRights::Tcb::SET_CONTEXT)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            std::int64_t guard_err = validate_tcb_reconfig_guards(target_thread);
            if (guard_err != 0) {
                return InvocationOutcome::payloadOnly(IpcPayload(guard_err));
            }
            std::uint64_t rip = args.payload[0];
            std::uint64_t user_rsp = args.payload[1];
            if (rip == 0 || rip >= USER_SPACE_LIMIT || user_rsp == 0 || user_rsp >= USER_SPACE_LIMIT) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }

            target_thread->init_user_context(rip, user_rsp);
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::Derive:
            return handle_object_derive(ctx, resolved.slot, args);

        case TCBOp::SetFaultEp: {
            auto in = resolve_invocation_input_cap(ctx, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!resolved.slot->rights().has_object(ObjectRights::Tcb::CONFIGURE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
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
                         cap_bind_slot(&target_thread->fault_ep_cslot, &input_pin,
                                       BindingSlotKind::ThreadFaultEp, target_thread);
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
            auto in = resolve_invocation_input_cap(ctx, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!resolved.slot->rights().has_object(ObjectRights::Tcb::CONFIGURE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            std::uint64_t effective_badge = args.payload[0];
            if (in.slot) {
                if (in.slot->type() != CapType::Notification) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
                if (!in.slot->rights().has_object(ObjectRights::Notification::WRITE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                auto notif_cap = TypedCap<NotificationData>::from(in.slot);
                if (!notif_cap || !notif_cap->notification) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                if (notif_cap->badge != 0) {
                    effective_badge = notif_cap->badge;
                }
                if (effective_badge == 0) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                }
            }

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
                         cap_bind_slot(&target_thread->fault_notif_cslot, &input_pin,
                                       BindingSlotKind::ThreadFaultNotif, target_thread, effective_badge, true);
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
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            if (!resolved.slot->rights().has_object(ObjectRights::Tcb::SET_CONTEXT)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            if (target_thread == ctx) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
            if (target_thread->state != ThreadState::BlockedOnFault || target_thread->call_next != nullptr) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_STATE));
            }

            BatonNotifyTx tx(resolve_notify_baton(target_thread->get_active_baton()));
            target_thread->state = ThreadState::Runnable;
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::BindSchedNotif: {
            auto in = resolve_invocation_input_cap(ctx, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!resolved.slot->rights().has_object(ObjectRights::Tcb::CONFIGURE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            std::uint64_t effective_badge = args.payload[0];
            if (in.slot) {
                if (in.slot->type() != CapType::Notification) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
                if (!in.slot->rights().has_object(ObjectRights::Notification::WRITE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                auto notif_cap = TypedCap<NotificationData>::from(in.slot);
                if (!notif_cap || !notif_cap->notification) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                if (notif_cap->badge != 0) {
                    effective_badge = notif_cap->badge;
                }
                if (effective_badge == 0) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                }
            }

            bool ok = true;
            {
                Capability target_pin;
                Capability input_pin;
                cap_derive_temp(resolved.slot, &target_pin);
                if (in.slot) {
                    cap_derive_temp(in.slot, &input_pin);
                }

                if (!target_thread->sched_notif_cslot.is_null()) {
                    cdt_remove_and_reparent(&target_thread->sched_notif_cslot);
                }

                if (in.slot) {
                    ok = !target_pin.is_null() && !input_pin.is_null() &&
                         cap_bind_slot(&target_thread->sched_notif_cslot, &input_pin,
                                       BindingSlotKind::ThreadSchedNotif, target_thread, effective_badge, true);
                }
            }
            if (!ok) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::CancelIPC: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            if (!resolved.slot->rights().has_object(ObjectRights::Tcb::CANCEL_IPC)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            if (target_thread->state == ThreadState::BlockedOnCall && target_thread->call_next != nullptr) {
                Thread* cur_t = ctx;
                DispatchDecision cut_disp{};
                std::int64_t err = cut_call_chain_after(target_thread, cur_t, &cut_disp);
                if (err != 0) {
                    return InvocationOutcome::payloadOnly(IpcPayload(static_cast<std::uint64_t>(err)));
                }
                std::uint64_t target_id = target_thread->id;
                bool is_fault_ipc = (target_thread->trap_frame.trap_num != TRAP_NUM_SYSCALL);
                while (consume_or_release_recv_placeholder(target_thread)) {}
                if (!is_fault_ipc) {
                    set_ipc_status_only(target_thread, static_cast<std::uint64_t>(SYS_ERR_CANCELLED));
                }
                if (cut_disp.next != nullptr) {
                    Scheduler& sched = Kernel::instance().getScheduler();
                    Baton* chain_b = sched.current_domain->running_baton;
                    if (is_fault_ipc) {
                        enter_blocked_on_fault_from_ipc_cancel(target_thread);
                    } else {
                        oz::unblock_thread_raw(target_thread);
                    }
                    set_invocation_result(cur_t, IpcPayload(0));
                    cleanup_ipc_send_slot(target_thread);
                    bool target_alive = (target_id != 0 && get_thread_by_id(target_id) == target_thread);
                    DispatchDecision pending_dec = sched.takePendingDestructionDecision();
                    if (!target_alive || sched.current_domain->running_baton != chain_b || chain_b->thread != target_thread) {
                        return InvocationOutcome::dispatch(sched.resolvePostDestructionDecision(pending_dec));
                    }
                    if (target_thread->is_dispatchable()) {
                        return InvocationOutcome::dispatch(target_thread);
                    }
                    std::uint64_t now = oz::x86_64::rdtsc();
                    Thread* charge_t = (get_cpu_local().current_thread == cur_t) ? cur_t : nullptr;
                    Thread* next = sched.popBatonAndReturnToCaller(
                        charge_t, chain_b, SchedReason::BLOCKED, now);
                    return InvocationOutcome::dispatch(next);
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
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            if (!resolved.slot->rights().has_object(ObjectRights::Tcb::READ_STATE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            return InvocationOutcome::payloadOnly(IpcPayload(0, target_thread->total_cpu_tsc));
        }

        case TCBOp::BindBaton: {
            auto in = resolve_invocation_input_cap(ctx, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!resolved.slot->rights().has_object(ObjectRights::Tcb::BIND_BATON)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            Thread* cur_t = ctx;
            if (!in.slot) {
                return tcb_unbind_baton(ctx, resolved.slot, target_thread);
            }
            return tcb_bind_baton(ctx, resolved.slot, target_thread, cur_t, in.slot);
        }

        case TCBOp::GetId: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            if (!resolved.slot->rights().has_object(ObjectRights::Tcb::READ_STATE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            return InvocationOutcome::payloadOnly(IpcPayload(0, target_thread->id));
        }

        default:
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

} // namespace oz
