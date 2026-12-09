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

InvocationOutcome tcb_unbind_baton(Thread* ctx, TCB* target_tcb, Thread* target_thread, Thread* cur_t) {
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
                                sched.running_baton == old_own);
        if (old_own->state == BatonState::RUNNING && !was_self_active) {
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
        }

        target_tcb->add_ref();
        old_own->add_ref();
        old_own->thread = nullptr;
        target_thread->detach_own_baton_cslot();
        if (was_self_active) {
            set_invocation_result(cur_t, IpcPayload(0));
            std::uint64_t now = oz::x86_64::rdtsc();
            Thread* next = sched.popBatonAndReturnToCaller(
                cur_t, old_own, SchedReason::ORPHANED, now, 0, false, true);
            old_own->release();
            target_tcb->release();
            return InvocationOutcome::dispatch(next, DispatchMode::Normal);
        }
        old_own->release();
        target_tcb->release();
        return InvocationOutcome::payloadOnly(IpcPayload(0));
    }
    target_tcb->add_ref();
    target_thread->detach_own_baton_cslot();
    target_tcb->release();
    return InvocationOutcome::payloadOnly(IpcPayload(0));
}

std::int64_t validate_rebind_switch_target(Thread* attach_target, Thread* cur_t, Thread* target_thread) {
    if (!attach_target || attach_target == cur_t || attach_target->is_dead()) {
        return SYS_ERR_INVALID_STATE;
    }
    if (attach_target->call_prev != nullptr && attach_target->call_root != target_thread) {
        return SYS_ERR_BUSY;
    }
    if (attach_target->pml4_phys.get() == 0) {
        return SYS_ERR_INVALID_STATE;
    }
    if (attach_target->is_ipc_blocked() && attach_target->trap_frame.trap_num != TRAP_NUM_SYSCALL) {
        return SYS_ERR_INVALID_STATE;
    }
    if (attach_target->state != ThreadState::Runnable) {
        return SYS_ERR_INVALID_STATE;
    }
    return 0;
}

InvocationOutcome tcb_bind_baton(Thread* ctx, TCB* target_tcb, Thread* target_thread, Thread* cur_t, Capability* baton_slot, CNode* baton_parent_cnode) {
    if (baton_slot->type() != CapType::Baton) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    if (!baton_slot->rights().has_object(ObjectRights::Baton::USE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));

    auto baton_cap = TypedCap<BatonData>::from(baton_slot);
    if (!baton_cap || !baton_cap->baton) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    Baton* new_baton = baton_cap->baton;
    if (new_baton->is_irq_baton) {
        return InvocationOutcome::payloadOnly(IpcPayload(static_cast<std::uint64_t>(SYS_ERR_INVALID)));
    }

    Scheduler& sched = Kernel::instance().getScheduler();
    bool is_rebind_switch = (
        cur_t != nullptr &&
        cur_t->call_prev == nullptr &&
        cur_t->own_baton == new_baton &&
        sched.running_baton == new_baton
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

    target_tcb->add_ref();
    if (baton_parent_cnode) {
        baton_parent_cnode->add_ref();
    }
    new_baton->add_ref();

    BatonNotifyTx tx(new_baton);
    if (new_baton->thread && new_baton->thread != target_thread) {
        Thread* prev_t = new_baton->thread;
        if (prev_t->own_baton == new_baton) {
            prev_t->detach_own_baton_cslot();
        }
    }

    if (target_thread->own_baton && target_thread->own_baton != new_baton) {
        target_thread->own_baton->thread = nullptr;
    }
    target_thread->detach_own_baton_cslot();

    bool target_alive = !target_thread->is_dead() && target_tcb->get_ref_count() > 1;
    bool src_alive = (baton_parent_cnode != nullptr)
        ? (!baton_slot->is_null())
        : (get_cpu_local().current_thread == ctx && !ctx->is_dead() && !baton_slot->is_null());

    bool bound = false;
    if (target_alive && src_alive) {
        bound = cap_bind_slot(&target_thread->own_baton_cslot, baton_slot,
                              BindingSlotKind::ThreadOwnBaton, target_thread);
        if (bound) {
            target_thread->own_baton = new_baton;
            new_baton->thread = attach_target;
        }
    }

    if (is_rebind_switch && ctx != target_thread && bound) {
        tx.commit();
        new_baton->release();
        if (baton_parent_cnode) {
            baton_parent_cnode->release();
        }
        target_tcb->release();
        set_invocation_result(cur_t, IpcPayload(0), false, true);
        return InvocationOutcome::dispatch(attach_target, DispatchMode::Normal);
    }

    tx.commit();
    new_baton->release();
    if (baton_parent_cnode) {
        baton_parent_cnode->release();
    }
    target_tcb->release();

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
            target_tcb->add_ref();
            if (in.parent_cnode) {
                in.parent_cnode->add_ref();
            }
            if (!target_thread->root_cslot.is_null()) {
                cdt_remove_and_reparent(&target_thread->root_cslot);
            }
            bool target_alive = !target_thread->is_dead() && target_tcb->get_ref_count() > 1;
            bool src_alive = (in.parent_cnode != nullptr)
                ? (!in.slot->is_null())
                : (get_cpu_local().current_thread == ctx && !ctx->is_dead() && !in.slot->is_null());
            bool copied = false;
            if (target_alive && src_alive) {
                target_thread->root_cslot.clear_without_release();
                copied = cap_copy_slot(&target_thread->root_cslot, in.slot, in.slot->rights());
            }
            if (in.parent_cnode) {
                in.parent_cnode->release();
            }
            target_tcb->release();
            if (!target_alive || !src_alive || !copied) {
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
            ThreadState saved_state = target_thread->state;

            target_tcb->add_ref();
            if (in.parent_cnode) {
                in.parent_cnode->add_ref();
            }
            target_thread->clear_pml4_cache();
            if (!target_thread->vspace_cslot.is_null()) {
                cdt_remove_and_reparent(&target_thread->vspace_cslot);
            }

            bool target_alive = !target_thread->is_dead() && target_tcb->get_ref_count() > 1;
            bool src_alive = (in.parent_cnode != nullptr)
                ? (!in.slot->is_null())
                : (get_cpu_local().current_thread == ctx && !ctx->is_dead() && !in.slot->is_null());
            bool bound = false;
            if (target_alive && src_alive) {
                bound = cap_bind_slot(&target_thread->vspace_cslot, in.slot,
                                      BindingSlotKind::ThreadVSpace, target_thread);
                if (bound) {
                    target_thread->pml4_phys = target_vspace->getPhysicalPML4();
                    if (saved_state == ThreadState::Runnable ||
                        saved_state == ThreadState::BlockedOnFault) {
                        target_thread->state = saved_state;
                    }
                }
            }
            if (!bound && !target_thread->is_dead() && target_tcb->get_ref_count() > 1) {
                target_thread->state = ThreadState::Unconfigured;
            }
            if (in.parent_cnode) {
                in.parent_cnode->release();
            }
            target_tcb->release();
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
            if (target_thread->pml4_phys.get() == 0) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_STATE));
            }
            std::uint64_t rip = args.payload[0];
            std::uint64_t user_rsp = args.payload[1];
            if (rip == 0 || rip >= USER_SPACE_LIMIT || user_rsp == 0 || user_rsp >= USER_SPACE_LIMIT) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }

            BatonNotifyTx tx(resolve_notify_baton(target_thread->get_active_baton()));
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

            target_tcb->add_ref();
            if (in.parent_cnode) {
                in.parent_cnode->add_ref();
            }
            target_thread->fault_ep_mask = 0;
            if (!target_thread->fault_ep_cslot.is_null()) {
                cdt_remove_and_reparent(&target_thread->fault_ep_cslot);
            }

            bool ok = true;
            if (in.slot) {
                bool target_alive = !target_thread->is_dead() && target_tcb->get_ref_count() > 1;
                bool src_alive = (in.parent_cnode != nullptr)
                    ? (!in.slot->is_null())
                    : (get_cpu_local().current_thread == ctx && !ctx->is_dead() && !in.slot->is_null());
                ok = target_alive && src_alive &&
                     cap_bind_slot(&target_thread->fault_ep_cslot, in.slot,
                                   BindingSlotKind::ThreadFaultEp, target_thread);
                if (ok) {
                    target_thread->fault_ep_mask = effective_mask;
                }
            }
            if (in.parent_cnode) {
                in.parent_cnode->release();
            }
            target_tcb->release();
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

            target_tcb->add_ref();
            if (in.parent_cnode) {
                in.parent_cnode->add_ref();
            }
            if (!target_thread->fault_notif_cslot.is_null()) {
                cdt_remove_and_reparent(&target_thread->fault_notif_cslot);
            }

            bool ok = true;
            if (in.slot) {
                bool target_alive = !target_thread->is_dead() && target_tcb->get_ref_count() > 1;
                bool src_alive = (in.parent_cnode != nullptr)
                    ? (!in.slot->is_null())
                    : (get_cpu_local().current_thread == ctx && !ctx->is_dead() && !in.slot->is_null());
                ok = target_alive && src_alive &&
                     cap_bind_slot(&target_thread->fault_notif_cslot, in.slot,
                                   BindingSlotKind::ThreadFaultNotif, target_thread, effective_badge, true);
                if (ok && target_thread->state == ThreadState::BlockedOnFault && !target_thread->is_dead()) {
                    target_thread->signal_fault_notif();
                }
            }
            if (in.parent_cnode) {
                in.parent_cnode->release();
            }
            target_tcb->release();
            if (!ok) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::ResumeFault: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            if (!resolved.slot->rights().has_object(ObjectRights::Tcb::SET_CONTEXT)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            if (target_thread->is_dead()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_STATE));
            if (target_thread == ctx) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
            if (target_thread->state != ThreadState::BlockedOnFault || target_thread->call_next != nullptr) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_STATE));
            }
            if (target_thread->pml4_phys.get() == 0) {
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
            }

            target_tcb->add_ref();
            if (in.parent_cnode) {
                in.parent_cnode->add_ref();
            }
            if (!target_thread->sched_notif_cslot.is_null()) {
                cdt_remove_and_reparent(&target_thread->sched_notif_cslot);
            }

            bool ok = true;
            if (in.slot) {
                bool target_alive = !target_thread->is_dead() && target_tcb->get_ref_count() > 1;
                bool src_alive = (in.parent_cnode != nullptr)
                    ? (!in.slot->is_null())
                    : (get_cpu_local().current_thread == ctx && !ctx->is_dead() && !in.slot->is_null());
                ok = target_alive && src_alive &&
                     cap_bind_slot(&target_thread->sched_notif_cslot, in.slot,
                                   BindingSlotKind::ThreadSchedNotif, target_thread, effective_badge, true);
            }
            if (in.parent_cnode) {
                in.parent_cnode->release();
            }
            target_tcb->release();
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
                    Baton* chain_b = sched.running_baton;
                    if (is_fault_ipc) {
                        enter_blocked_on_fault_from_ipc_cancel(target_thread);
                    } else {
                        oz::unblock_thread_raw(target_thread);
                    }
                    set_invocation_result(cur_t, IpcPayload(0));
                    cleanup_ipc_send_slot(target_thread);
                    bool target_alive = (target_id != 0 && get_thread_by_id(target_id) == target_thread);
                    DispatchDecision pending_dec = sched.takePendingDestructionDecision();
                    if (!target_alive || sched.running_baton != chain_b || chain_b->thread != target_thread) {
                        return InvocationOutcome::dispatch(sched.resolvePostDestructionDecision(pending_dec));
                    }
                    if (target_thread->is_dispatchable()) {
                        return InvocationOutcome::dispatch(target_thread, DispatchMode::Normal);
                    }
                    std::uint64_t now = oz::x86_64::rdtsc();
                    if (!target_thread->is_dead() && target_thread->pml4_phys.get() == 0) {
                        target_thread->state = ThreadState::Unconfigured;
                    }
                    Thread* charge_t = (get_cpu_local().current_thread == cur_t && !cur_t->is_dead()) ? cur_t : nullptr;
                    Thread* next = sched.popBatonAndReturnToCaller(
                        charge_t, chain_b, SchedReason::BLOCKED, now);
                    return InvocationOutcome::dispatch(next, DispatchMode::Normal);
                }
                if (is_fault_ipc) {
                    enter_blocked_on_fault_from_ipc_cancel(target_thread);
                } else {
                    oz::unblock_thread(target_thread);
                }
                cleanup_ipc_send_slot(target_thread);
                return InvocationOutcome::payloadOnly(IpcPayload(0));
            }
            if (!target_thread->cancel_ipc()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_STATE));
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
            if (target_thread->is_dead()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_STATE));
            Thread* cur_t = ctx;
            if (cur_t && cur_t->is_irq_handling()) {
                return InvocationOutcome::payloadOnly(IpcPayload(static_cast<std::uint64_t>(SYS_ERR_INVALID_STATE)));
            }
            if (!in.slot) {
                return tcb_unbind_baton(ctx, target_tcb, target_thread, cur_t);
            }
            return tcb_bind_baton(ctx, target_tcb, target_thread, cur_t, in.slot, in.parent_cnode);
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
