#include "core/syscall/InvocationDispatch.hpp"
#include "core/syscall/SyscallHandlers.hpp"
#include "core/syscall/SyscallCommon.hpp"
#include "core/CapOperations.hpp"
#include "core/Thread.hpp"
#include "core/Channel.hpp"
#include "core/Notification.hpp"
#include "core/Baton.hpp"
#include "core/Scheduler.hpp"
#include "core/Kernel.hpp"
#include "core/KernelUtils.hpp"
#include "core/CartesianTree.hpp"
#include "core/PageTableObject.hpp"
#include "core/IRQDispatch.hpp"
#include "core/SavedInterruptFrame.hpp"
#include "hardware/x86_64.hpp"

namespace oz {

inline IpcPayload handle_object_derive(ExecutionContext* ctx, Capability* receiver_slot, const InvocationArgs& args) {
    // payload[0] = parent_obj_cptr, payload[1] = dest_cptr, payload[2] = requested_rights, payload[3] = badge
    if (!receiver_slot || receiver_slot->is_null()) {
        return IpcPayload(SYS_ERR_INVALID);
    }

    // 1. 親 Cap の解決 (呼び出し元スレッドの CSpace から)
    auto res_parent = resolve_cslot(ctx, args.payload[0]);
    if (res_parent.error != 0) return IpcPayload(res_parent.error);
    if (!res_parent.slot || res_parent.slot->is_null()) return IpcPayload(SYS_ERR_INVALID);

    // 2. 格納先スロット dest_cptr の解決 (自 CSpace Root 基準)
    auto res_dest = resolve_cslot(ctx, args.payload[1]);
    if (res_dest.error != 0) return IpcPayload(res_dest.error);
    if (!res_dest.slot || !res_dest.slot->is_null()) return IpcPayload(SYS_ERR_BUSY);

    // 親 CNode に対する INSERT 権限の検証
    if (!res_dest.parent_rights.has_object(ObjectRights::CNode::INSERT)) {
        return IpcPayload(SYS_ERR_PERM);
    }

    CapRights requested_rights = CapRights::from_raw(static_cast<std::uint32_t>(args.payload[2]));
    std::uint64_t badge = args.payload[3];

    if (!cap_derive_slot(receiver_slot, res_parent.slot, res_dest.slot, requested_rights, badge, false)) {
        return IpcPayload(SYS_ERR_INVALID);
    }
    return IpcPayload(0);
}

IpcPayload dispatch_cnode_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::CNode) {
        return IpcPayload(SYS_ERR_INVALID_TYPE);
    }
    auto cnode_cap = TypedCap<CNodeData>::from(resolved.slot);
    if (!cnode_cap || !cnode_cap->cnode) return IpcPayload(SYS_ERR_INVALID);
    auto* cnode = cnode_cap->cnode;

    auto resolve_dest = [&](std::uint64_t cptr) -> ResolvedSlot {
        return resolve_cslot(*resolved.slot, cptr, resolved.parent_rights);
    };

    auto resolve_src = [&](std::uint64_t cptr) -> ResolvedSlot {
        return resolve_cslot(*resolved.slot, cptr, resolved.parent_rights);
    };

    auto op = static_cast<CNodeOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE) op = CNodeOp::Derive;
    switch (op) {
        case CNodeOp::Derive: {
            // payload[0] = src_cptr, payload[1] = dest_cptr, payload[2] = requested_rights
            auto res_src = resolve_src(args.payload[0]);
            if (res_src.error != 0) return IpcPayload(res_src.error);
            if (!res_src.slot || res_src.slot->is_null()) return IpcPayload(SYS_ERR_INVALID);

            ResolvedSlot res_dest = resolve_dest(args.payload[1]);
            if (res_dest.error != 0) return IpcPayload(res_dest.error);
            if (!res_dest.slot || !res_dest.slot->is_null()) return IpcPayload(SYS_ERR_BUSY);
            if (!res_dest.parent_rights.has_object(ObjectRights::CNode::INSERT)) {
                return IpcPayload(SYS_ERR_PERM);
            }

            CapRights requested_rights = CapRights::from_raw(static_cast<std::uint32_t>(args.payload[2]));

            if (!cap_derive_slot(resolved.slot, res_src.slot, res_dest.slot, requested_rights, 0, false)) {
                return IpcPayload(SYS_ERR_INVALID);
            }
            return IpcPayload(0);
        }

        case CNodeOp::Copy: {
            // payload[0] = dest_cptr, payload[1] = src_cptr, payload[2] = rights
            ResolvedSlot res_dest = resolve_dest(args.payload[0]);
            if (res_dest.error != 0) return IpcPayload(res_dest.error);
            if (!res_dest.slot || !res_dest.slot->is_null()) return IpcPayload(SYS_ERR_BUSY);
            if (!res_dest.parent_rights.has_object(ObjectRights::CNode::INSERT)) return IpcPayload(SYS_ERR_PERM);

            auto res_src = resolve_src(args.payload[1]);
            if (res_src.error != 0) return IpcPayload(res_src.error);
            if (!res_src.slot || res_src.slot->is_null()) return IpcPayload(SYS_ERR_INVALID);
            if (!res_src.slot->has_rights(CapRights::DUPLICATE)) return IpcPayload(SYS_ERR_PERM);

            CapRights new_rights = static_cast<CapRights>(args.payload[2]);
            if (!cap_copy_slot(res_dest.slot, res_src.slot, new_rights, 0, false)) {
                return IpcPayload(SYS_ERR_INVALID);
            }
            return IpcPayload(0);
        }

        case CNodeOp::Mint: {
            // payload[0] = dest_cptr, payload[1] = src_cptr, payload[2] = rights, payload[3] = badge
            ResolvedSlot res_dest = resolve_dest(args.payload[0]);
            if (res_dest.error != 0) return IpcPayload(res_dest.error);
            if (!res_dest.slot || !res_dest.slot->is_null()) return IpcPayload(SYS_ERR_BUSY);
            if (!res_dest.parent_rights.has_object(ObjectRights::CNode::INSERT)) return IpcPayload(SYS_ERR_PERM);

            auto res_src = resolve_src(args.payload[1]);
            if (res_src.error != 0) return IpcPayload(res_src.error);
            if (!res_src.slot || res_src.slot->is_null()) return IpcPayload(SYS_ERR_INVALID);
            if (!res_src.slot->has_rights(CapRights::DUPLICATE)) return IpcPayload(SYS_ERR_PERM);

            CapRights new_rights = static_cast<CapRights>(args.payload[2]);
            std::uint64_t badge = args.payload[3];

            if (badge != 0) {
                if (res_src.slot->type() == CapType::SendEndpoint) {
                    auto ep = TypedCap<SendEndpointData>::from(res_src.slot);
                    if (!ep || ep->badge != 0) return IpcPayload(SYS_ERR_PERM);
                } else if (res_src.slot->type() == CapType::Notification) {
                    auto notif = TypedCap<NotificationData>::from(res_src.slot);
                    if (!notif || notif->badge != 0) return IpcPayload(SYS_ERR_PERM);
                } else {
                    return IpcPayload(SYS_ERR_INVALID);
                }
            }

            if (!cap_copy_slot(res_dest.slot, res_src.slot, new_rights, badge, badge != 0)) {
                return IpcPayload(SYS_ERR_INVALID);
            }
            return IpcPayload(0);
        }

        case CNodeOp::Move: {
            // payload[0] = dest_cptr, payload[1] = src_cptr
            ResolvedSlot res_dest = resolve_dest(args.payload[0]);
            if (res_dest.error != 0) return IpcPayload(res_dest.error);
            if (!res_dest.slot || !res_dest.slot->is_null()) return IpcPayload(SYS_ERR_BUSY);
            if (!res_dest.parent_rights.has_object(ObjectRights::CNode::INSERT)) return IpcPayload(SYS_ERR_PERM);

            auto res_src = resolve_src(args.payload[1]);
            if (res_src.error != 0) return IpcPayload(res_src.error);
            if (!res_src.slot || res_src.slot->is_null()) return IpcPayload(SYS_ERR_INVALID);
            if (!res_src.slot->has_rights(CapRights::TRANSFER) && !res_src.slot->has_rights(CapRights::WRITE)) {
                return IpcPayload(SYS_ERR_PERM);
            }
            if (!res_src.parent_rights.has_object(ObjectRights::CNode::REMOVE)) return IpcPayload(SYS_ERR_PERM);

            if (!cdt_move_slot(res_dest.slot, res_src.slot)) return IpcPayload(SYS_ERR_INVALID);
            return IpcPayload(0);
        }

        case CNodeOp::Mutate: {
            // payload[0] = dest_cptr, payload[1] = src_cptr, payload[2] = badge
            ResolvedSlot res_dest = resolve_dest(args.payload[0]);
            if (res_dest.error != 0) return IpcPayload(res_dest.error);
            if (!res_dest.slot || !res_dest.slot->is_null()) return IpcPayload(SYS_ERR_BUSY);
            if (!res_dest.parent_rights.has_object(ObjectRights::CNode::INSERT)) return IpcPayload(SYS_ERR_PERM);

            auto res_src = resolve_src(args.payload[1]);
            if (res_src.error != 0) return IpcPayload(res_src.error);
            if (!res_src.slot || res_src.slot->is_null()) return IpcPayload(SYS_ERR_INVALID);
            if (!res_src.slot->has_rights(CapRights::TRANSFER) && !res_src.slot->has_rights(CapRights::WRITE)) {
                return IpcPayload(SYS_ERR_PERM);
            }
            if (!res_src.parent_rights.has_object(ObjectRights::CNode::REMOVE)) return IpcPayload(SYS_ERR_PERM);

            std::uint64_t badge = args.payload[2];
            if (badge != 0) {
                if (res_src.slot->type() == CapType::SendEndpoint) {
                    auto ep = TypedCap<SendEndpointData>::from(res_src.slot);
                    if (!ep || ep->badge != 0) return IpcPayload(SYS_ERR_PERM);
                } else if (res_src.slot->type() == CapType::Notification) {
                    auto notif = TypedCap<NotificationData>::from(res_src.slot);
                    if (!notif || notif->badge != 0) return IpcPayload(SYS_ERR_PERM);
                } else {
                    return IpcPayload(SYS_ERR_INVALID);
                }
            }

            if (!cdt_move_slot(res_dest.slot, res_src.slot)) return IpcPayload(SYS_ERR_INVALID);
            if (badge != 0) {
                if (auto ep = TypedCap<SendEndpointData>::from(res_dest.slot)) {
                    ep->badge = badge;
                } else if (auto notif = TypedCap<NotificationData>::from(res_dest.slot)) {
                    notif->badge = badge;
                }
            }
            return IpcPayload(0);
        }

        case CNodeOp::Delete: {
            // payload[0] = target_cptr
            auto res = resolve_dest(args.payload[0]);
            if (res.error != 0) return IpcPayload(res.error);
            if (!res.slot || res.slot->is_null()) return IpcPayload(SYS_ERR_INVALID);
            if (!res.parent_rights.has_object(ObjectRights::CNode::REMOVE)) return IpcPayload(SYS_ERR_PERM);

            cdt_remove_and_reparent(res.slot);
            return IpcPayload(0);
        }

        case CNodeOp::Revoke: {
            // payload[0] = target_cptr
            auto res = resolve_src(args.payload[0]);
            if (res.error != 0) return IpcPayload(res.error);
            if (!res.slot || res.slot->is_null()) return IpcPayload(SYS_ERR_INVALID);
            if (!res.slot->has_rights(CapRights::REVOKE)) return IpcPayload(SYS_ERR_PERM);

            cdt_revoke_subtree(res.slot);
            return IpcPayload(0);
        }

        case CNodeOp::Swap: {
            // payload[0] = cptr_a, payload[1] = cptr_b
            auto res_a = resolve_dest(args.payload[0]);
            if (res_a.error != 0) return IpcPayload(res_a.error);
            if (!res_a.slot) return IpcPayload(SYS_ERR_INVALID);
            if (!res_a.parent_rights.has_object(ObjectRights::CNode::INSERT | ObjectRights::CNode::REMOVE)) return IpcPayload(SYS_ERR_PERM);

            auto res_b = resolve_dest(args.payload[1]);
            if (res_b.error != 0) return IpcPayload(res_b.error);
            if (!res_b.slot) return IpcPayload(SYS_ERR_INVALID);
            if (!res_b.parent_rights.has_object(ObjectRights::CNode::INSERT | ObjectRights::CNode::REMOVE)) return IpcPayload(SYS_ERR_PERM);

            if (!res_a.slot->is_null() && !res_a.slot->has_rights(CapRights::TRANSFER) && !res_a.slot->has_rights(CapRights::WRITE)) {
                return IpcPayload(SYS_ERR_PERM);
            }
            if (!res_b.slot->is_null() && !res_b.slot->has_rights(CapRights::TRANSFER) && !res_b.slot->has_rights(CapRights::WRITE)) {
                return IpcPayload(SYS_ERR_PERM);
            }

            if (!cdt_swap_slots(res_a.slot, res_b.slot)) {
                return IpcPayload(SYS_ERR_INVALID);
            }
            return IpcPayload(0);
        }

        case CNodeOp::SetGuard: {
            if (!cnode) return IpcPayload(SYS_ERR_INVALID);
            // payload[0] = target_cptr, payload[1] = guard_val, payload[2] = guard_size
            auto res = resolve_dest(args.payload[0]);
            if (res.error != 0) return IpcPayload(res.error);
            if (!res.slot || res.slot->type() != CapType::CNode) return IpcPayload(SYS_ERR_INVALID_TYPE);
            if (!res.parent_rights.has_object(ObjectRights::CNode::INSERT | ObjectRights::CNode::REMOVE)) return IpcPayload(SYS_ERR_PERM);
            if (args.payload[2] > 64) return IpcPayload(SYS_ERR_INVALID);

            if (auto cnode_cap = TypedCap<CNodeData>::from(res.slot)) {
                cnode_cap->guard_val  = args.payload[1];
                cnode_cap->guard_size = static_cast<std::uint8_t>(args.payload[2] & 0xFF);
            }
            return IpcPayload(0);
        }

        case CNodeOp::Identify: {
            // payload[0] = target_cptr, payload[1] = user_info_ptr
            auto res = resolve_dest(args.payload[0]);
            if (res.error != 0) return IpcPayload(res.error);
            if (!res.slot || res.slot->is_null()) return IpcPayload(SYS_ERR_INVALID);
            if (!is_user_buffer(args.payload[1], sizeof(CapInfo))) return IpcPayload(SYS_ERR_INVALID);

            CapInfo info{};
            info.type = static_cast<std::uint8_t>(res.slot->type());
            info.level = 0;
            info.is_mapped = res.slot->has_slot_flag(SLOT_FLAG_IS_MAPPED) ? 1 : 0;
            info.padding = 0;
            info.rights = static_cast<std::uint32_t>(res.slot->rights());
            info.size = 0;

            if (res.slot->type() == CapType::Frame) {
                info.size = 4096;
            } else if (res.slot->type() == CapType::PageTable || res.slot->type() == CapType::VSpace) {
                if (auto pt = TypedCap<PageTableData>::from(res.slot)) {
                    if (pt->self_pt) info.level = pt->self_pt->level();
                }
                info.size = 4096;
            } else if (res.slot->type() == CapType::UntypedMemory) {
                if (auto ut = TypedCap<UntypedData>::from(res.slot)) {
                    info.size = ut->size_bytes;
                }
            }

            utils::memcpy(reinterpret_cast<void*>(args.payload[1]), &info, sizeof(CapInfo));
            return IpcPayload(0);
        }

        case CNodeOp::Write: {
            // payload[0] = user_str_ptr
            if (!is_user_address(args.payload[0])) return IpcPayload(SYS_ERR_INVALID);
            const char* str = reinterpret_cast<const char*>(args.payload[0]);
            constexpr std::size_t MAX_DEBUG_LEN = 4096;
            for (std::size_t i = 0; i < MAX_DEBUG_LEN; ++i) {
                if (!is_user_address(args.payload[0] + i)) break;
                char c = str[i];
                if (c == '\0') break;
                char buf[2] = {c, '\0'};
                dprint(buf);
            }
            return IpcPayload(0);
        }

        default:
            return IpcPayload(SYS_ERR_INVALID);
    }
}

InvocationOutcome dispatch_tcb_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::TCB) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto tcb_cap = TypedCap<TcbData>::from(resolved.slot);
    if (!tcb_cap || !tcb_cap->tcb) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    auto* target_tcb = tcb_cap->tcb;
    auto* target_thread = target_tcb->getThread();
    auto* target_ctx = static_cast<ExecutionContext*>(target_thread);
    if (!target_thread) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));

    auto op = static_cast<TCBOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE) op = TCBOp::Derive;
    switch (op) {
        case TCBOp::Configure: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));

            // 1. Validate root CNode without modifying target_ctx->root_cslot yet
            auto root_res = resolve_cslot(ctx, args.payload[0]);
            if (root_res.error != 0) return InvocationOutcome::payloadOnly(IpcPayload(root_res.error));
            if (!root_res.slot || root_res.slot->is_null()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            if (root_res.slot->type() != CapType::CNode) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
            if (!root_res.slot->can_duplicate()) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }

            // 2. Validate VSpace without modifying state
            auto vspace_res = resolve_cslot(ctx, args.payload[1]);
            if (vspace_res.error != 0) return InvocationOutcome::payloadOnly(IpcPayload(vspace_res.error));
            if (!vspace_res.slot || (vspace_res.slot->type() != CapType::VSpace && vspace_res.slot->type() != CapType::PageTable)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
            auto pt_cap = TypedCap<PageTableData>::from(vspace_res.slot);
            if (!pt_cap || !pt_cap->self_pt) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            auto* target_vspace = static_cast<VSpace*>(pt_cap->self_pt);

            // 3. Validate execution context, rip/rsp, thread state, chain & borrowed guards BEFORE mutating root_cslot
            UserAddress rip{args.payload[2]};
            UserAddress rsp{args.payload[3]};
            std::int64_t val_err = validate_configure_execution_context(target_ctx, target_vspace, rip, rsp);
            if (val_err != 0) {
                return InvocationOutcome::payloadOnly(IpcPayload(val_err));
            }

            // 4. All validations passed — atomically update root_cslot and execution context
            if (!target_ctx->root_cslot.is_null()) {
                cdt_remove_and_reparent(&target_ctx->root_cslot);
                target_ctx->root_cslot.clear_without_release();
            }
            if (!cap_copy_slot(&target_ctx->root_cslot, root_res.slot, root_res.slot->rights())) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }

            BatonNotifyTx tx(target_ctx->get_active_baton());
            std::int64_t cfg_err = configure_execution_context(target_ctx, target_vspace, rip, rsp);
            if (cfg_err != 0) {
                tx.cancel();
                return InvocationOutcome::payloadOnly(IpcPayload(cfg_err));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::Derive:
            return InvocationOutcome::payloadOnly(handle_object_derive(ctx, resolved.slot, args));

        case TCBOp::SetFaultEp: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            auto ep_res = resolve_cslot(ctx, args.payload[0]);
            if (ep_res.error != 0) return InvocationOutcome::payloadOnly(IpcPayload(ep_res.error));
            if (!ep_res.slot || (ep_res.slot->type() != CapType::SendEndpoint && ep_res.slot->type() != CapType::RecvEndpoint)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
            if (auto ep_cap = TypedCap<SendEndpointData>::from(ep_res.slot)) {
                target_tcb->setFaultEndpoint(ep_cap->endpoint);
                target_thread->fault_badge = ep_cap->badge;
            } else if (auto recv_cap = TypedCap<RecvEndpointData>::from(ep_res.slot)) {
                target_tcb->setFaultEndpoint(recv_cap->endpoint);
                target_thread->fault_badge = 0;
            } else {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::BindSchedNotif: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            auto notif_res = resolve_cslot(ctx, args.payload[0]);
            if (notif_res.error != 0) return InvocationOutcome::payloadOnly(IpcPayload(notif_res.error));
            if (!notif_res.slot || notif_res.slot->type() != CapType::Notification) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            auto notif_cap = TypedCap<NotificationData>::from(notif_res.slot);
            if (!notif_cap || !notif_cap->notification) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            target_thread->sched_notif = notif_cap->notification;
            target_thread->sched_badge = args.payload[1];
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::SetChannelMode: {
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::BindChannelNotif: {
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
        }

        case TCBOp::SetIpcWindows: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            if (args.flags & TCB_SET_SEND_WINDOW) {
                target_thread->send_cnode_cptr = args.payload[0];
            }
            if (args.flags & TCB_SET_RECV_WINDOW) {
                target_thread->recv_cnode_cptr = args.payload[1];
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::CancelIPC: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            if (target_thread->state == ThreadState::BlockedOnCall && target_thread->call_next != nullptr) {
                Thread* cur_t = ctx ? static_cast<Thread*>(ctx) : nullptr;
                DispatchDecision cut_disp{};
                std::int64_t err = cut_call_chain_after(target_thread, cur_t, &cut_disp);
                if (err != 0) {
                    return InvocationOutcome::payloadOnly(IpcPayload(static_cast<std::uint64_t>(err)));
                }
                if (target_thread->trap_frame.trap_num == TRAP_NUM_SYSCALL) {
                    set_ipc_status_only(target_thread, static_cast<std::uint64_t>(SYS_ERR_CANCELLED));
                } else {
                    target_thread->pending_fault_vector = 14;
                }
                if (cut_disp.next != nullptr) {
                    Scheduler& sched = Kernel::instance().getScheduler();
                    Baton* chain_b = sched.running_baton;
                    oz::unblock_thread_raw(target_thread);
                    set_invocation_result(cur_t, IpcPayload(0));
                    if (!target_thread->is_dead() &&
                        target_thread->state == ThreadState::Runnable &&
                        target_thread->pml4_phys.get() != 0 &&
                        target_thread->pending_fault_vector == 0) {
                        return InvocationOutcome::dispatch(target_thread, DispatchMode::Normal);
                    }
                    std::uint64_t now = oz::x86_64::rdtsc();
                    if (target_thread->pending_fault_vector != 0) {
                        std::uint8_t vec = target_thread->pending_fault_vector;
                        target_thread->pending_fault_vector = 0;
                        target_thread->state = ThreadState::Dead;
                        if (target_thread->own_baton == chain_b) {
                            target_thread->own_baton = nullptr;
                        }
                        Thread* next = sched.popBatonAndReturnToCaller(
                            target_thread, chain_b, SchedReason::FAULT, now, vec, true, true);
                        return InvocationOutcome::dispatch(next, DispatchMode::Normal);
                    }
                    if (!target_thread->is_dead() && target_thread->pml4_phys.get() == 0) {
                        target_thread->state = ThreadState::Unconfigured;
                    }
                    Thread* next = sched.popBatonAndReturnToCaller(
                        target_thread, chain_b, SchedReason::FAULT, now);
                    return InvocationOutcome::dispatch(next, DispatchMode::Normal);
                }
                oz::unblock_thread(target_thread);
                return InvocationOutcome::payloadOnly(IpcPayload(0));
            }
            if (!target_thread->cancel_ipc()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_STATE));
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::GetCPUTime: {
            if (!resolved.slot->has_rights(CapRights::READ)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            std::uintptr_t out_addr = args.payload[0];
            if (!is_user_buffer(out_addr, sizeof(std::uint64_t))) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            std::uint64_t cycles = target_ctx->total_cpu_cycles;
            utils::memcpy(reinterpret_cast<void*>(out_addr), &cycles, sizeof(std::uint64_t));
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::BindBaton: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            if (target_thread->is_dead()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_STATE));
            Thread* cur_t = ctx ? static_cast<Thread*>(ctx) : nullptr;
            if (cur_t && cur_t->is_irq_handling()) {
                return InvocationOutcome::payloadOnly(IpcPayload(static_cast<std::uint64_t>(SYS_ERR_INVALID_STATE)));
            }
            auto is_baton_lent_to_other_chain = [](const Baton* b, const Thread* expected_root) -> bool {
                if (!b || !b->thread) return false;
                const auto* holder = static_cast<const Thread*>(b->thread);
                return holder->call_prev != nullptr &&
                       holder->call_root != static_cast<const CallNode*>(expected_root);
            };
            Scheduler& sched = Kernel::instance().getScheduler();
            std::uint64_t baton_cptr = args.payload[0];
            if (baton_cptr == INVALID_CAP_ID || baton_cptr == 0) {
                Baton* old_own = target_thread->own_baton;
                if (!old_own) {
                    return InvocationOutcome::payloadOnly(IpcPayload(0));
                }
                if (is_baton_lent_to_other_chain(old_own, target_thread)) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
                }
                if (old_own->state == BatonState::WAIT_RETURN || old_own->state == BatonState::WAIT_START) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
                }
                bool was_self_active = (target_ctx == ctx &&
                                        target_thread->get_active_baton() == old_own &&
                                        sched.running_baton == old_own);
                if (old_own->state == BatonState::RUNNING && !was_self_active) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
                }

                old_own->thread = nullptr;
                target_thread->own_baton = nullptr;
                if (was_self_active) {
                    set_invocation_result(cur_t, IpcPayload(0));
                    std::uint64_t now = oz::x86_64::rdtsc();
                    Thread* next = sched.popBatonAndReturnToCaller(
                        cur_t, old_own, SchedReason::ORPHANED, now, 0, false, true);
                    return InvocationOutcome::dispatch(next, DispatchMode::Normal);
                }
                return InvocationOutcome::payloadOnly(IpcPayload(0));
            }

            auto baton_res = resolve_cslot(ctx, baton_cptr);
            if (baton_res.error != 0) return InvocationOutcome::payloadOnly(IpcPayload(baton_res.error));
            if (!baton_res.slot || baton_res.slot->type() != CapType::Baton) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            if (!baton_res.slot->has_rights(CapRights::WRITE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));

            auto baton_cap = TypedCap<BatonData>::from(baton_res.slot);
            if (!baton_cap || !baton_cap->baton) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            Baton* new_baton = baton_cap->baton;
            if (new_baton->is_irq_baton) {
                return InvocationOutcome::payloadOnly(IpcPayload(static_cast<std::uint64_t>(SYS_ERR_INVALID)));
            }

            ExecutionContext* current = ctx;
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
            auto is_chain_or_frozen = [](const Baton* b) -> bool {
                return b->state == BatonState::RUNNING ||
                       b->state == BatonState::WAIT_RETURN ||
                       b->state == BatonState::WAIT_START;
            };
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

            if (is_rebind_switch && current != target_ctx) {
                if (!attach_target || attach_target == cur_t || attach_target->is_dead()) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_STATE));
                }
                if (attach_target->call_prev != nullptr && attach_target->call_root != target_thread) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
                }
                if (attach_target->pml4_phys.get() == 0) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_STATE));
                }
                if ((attach_target->is_ipc_blocked() && attach_target->trap_frame.trap_num != TRAP_NUM_SYSCALL) ||
                    attach_target->pending_fault_vector != 0) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_STATE));
                }
                if (attach_target->state != ThreadState::Runnable) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_STATE));
                }
            }

            BatonNotifyTx tx(new_baton);
            if (new_baton->thread && new_baton->thread != target_ctx && new_baton->thread != attach_target) {
                Thread* prev_t = static_cast<Thread*>(new_baton->thread);
                if (prev_t->own_baton == new_baton) prev_t->own_baton = nullptr;
            }

            Thread* t = static_cast<Thread*>(target_ctx);
            if (t->own_baton && t->own_baton != new_baton) {
                t->own_baton->thread = nullptr;
            }
            t->own_baton = new_baton;
            new_baton->thread = attach_target;

            if (is_rebind_switch && current != target_ctx) {
                tx.commit();
                set_invocation_result(cur_t, IpcPayload(0));
                return InvocationOutcome::dispatch(attach_target, DispatchMode::Normal);
            }

            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::GetId: {
            if (!resolved.slot->has_rights(CapRights::READ)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            std::uintptr_t out_addr = args.payload[0];
            if (!is_user_buffer(out_addr, sizeof(std::uint64_t))) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            if (out_addr % alignof(std::uint64_t) != 0) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            std::uint64_t id = target_ctx->id;
            utils::memcpy(reinterpret_cast<void*>(out_addr), &id, sizeof(std::uint64_t));
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

InvocationOutcome dispatch_notif_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::Notification) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto notif_cap = TypedCap<NotificationData>::from(resolved.slot);
    if (!notif_cap || !notif_cap->notification) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    auto* notif = notif_cap->notification;

    auto op = static_cast<NotifOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE) op = NotifOp::Derive;
    switch (op) {
        case NotifOp::Derive:
            return InvocationOutcome::payloadOnly(handle_object_derive(ctx, resolved.slot, args));

        case NotifOp::Signal: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            notif->signal(args.payload[0]);
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case NotifOp::Wait: {
            if (!resolved.slot->has_rights(CapRights::READ)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));

            Thread* current = static_cast<Thread*>(ctx);
            if (current && current->is_irq_handling()) {
                return InvocationOutcome::payloadOnly(IpcPayload(static_cast<std::uint64_t>(SYS_ERR_INVALID_STATE)));
            }

            if (notif->has_signals()) {
                std::uint64_t badge = notif->get_and_clear_value();
                return InvocationOutcome::payloadOnly(IpcPayload(0, badge));
            }

            current->state = ThreadState::Blocked;
            notif->add_waiter(current);
            std::uint64_t now = oz::x86_64::rdtsc();
            Thread* next = Kernel::instance().getScheduler().popBatonAndReturnToCaller(
                current, current->get_active_baton(), SchedReason::BLOCKED, now);
            return InvocationOutcome::dispatch(next, DispatchMode::Normal);
        }

        case NotifOp::Poll: {
            if (!resolved.slot->has_rights(CapRights::READ)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            if (!notif->has_signals()) {
                return InvocationOutcome::payloadOnly(IpcPayload(static_cast<std::uint64_t>(SYS_ERR_WOULDBLOCK)));
            }
            std::uint64_t badge = notif->get_and_clear_value();
            return InvocationOutcome::payloadOnly(IpcPayload(0, badge));
        }

        case NotifOp::BindParent: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            auto parent_res = resolve_cslot(ctx, args.payload[0]);
            if (parent_res.error != 0) return InvocationOutcome::payloadOnly(IpcPayload(parent_res.error));
            if (!parent_res.slot || parent_res.slot->type() != CapType::Notification) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
            auto parent_notif_cap = TypedCap<NotificationData>::from(parent_res.slot);
            if (!parent_notif_cap || !parent_notif_cap->notification) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            auto* parent_notif = parent_notif_cap->notification;
            int res = notif->bind_parent(parent_notif, args.payload[1]);
            return InvocationOutcome::payloadOnly(IpcPayload(res));
        }

        case NotifOp::UnbindParent: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            notif->unbind_parent();
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

IpcPayload dispatch_pt_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || (resolved.slot->type() != CapType::PageTable && resolved.slot->type() != CapType::VSpace)) {
        return IpcPayload(SYS_ERR_INVALID_TYPE);
    }
    auto pt_cap = TypedCap<PageTableData>::from(resolved.slot);
    if (!pt_cap || !pt_cap->self_pt) return IpcPayload(SYS_ERR_INVALID);
    auto* pt_obj = pt_cap->self_pt;

    auto op = static_cast<PTOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE) op = PTOp::Derive;
    switch (op) {
        case PTOp::Derive:
            return handle_object_derive(ctx, resolved.slot, args);

        case PTOp::MapFrame: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);
            auto frame_res = resolve_cslot(ctx, args.payload[0]);
            if (frame_res.error != 0) return IpcPayload(frame_res.error);
            if (!frame_res.slot || frame_res.slot->type() != CapType::Frame || !frame_res.slot->has_rights(CapRights::READ)) {
                return IpcPayload(SYS_ERR_INVALID);
            }
            std::uint64_t vaddr_or_index = args.payload[1];
            std::size_t index = vaddr_or_index;
            if (vaddr_or_index >= 512) {
                index = (vaddr_or_index >> (12 + (pt_obj->level() - 1) * 9)) & 0x1FF;
            }
            if (index >= 512 || (pt_obj->level() == 4 && index >= 256)) return IpcPayload(SYS_ERR_INVALID);
            int res = pt_obj->map_frame(index, frame_res.slot, args.payload[2]);
            return IpcPayload(res);
        }

        case PTOp::MapChild: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);
            auto child_res = resolve_cslot(ctx, args.payload[0]);
            if (child_res.error != 0) return IpcPayload(child_res.error);
            if (!child_res.slot || (child_res.slot->type() != CapType::PageTable && child_res.slot->type() != CapType::VSpace)) {
                return IpcPayload(SYS_ERR_INVALID_TYPE);
            }
            std::uint64_t vaddr_or_index = args.payload[1];
            std::size_t index = vaddr_or_index;
            if (vaddr_or_index >= 512) {
                index = (vaddr_or_index >> (12 + (pt_obj->level() - 1) * 9)) & 0x1FF;
            }
            if (index >= 512 || (pt_obj->level() == 4 && index >= 256)) return IpcPayload(SYS_ERR_INVALID);
            int res = pt_obj->map_child_table(index, child_res.slot);
            return IpcPayload(res);
        }

        case PTOp::Unmap: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);
            auto target_res = resolve_cslot(ctx, args.payload[0]);
            if (target_res.error == 0 && target_res.slot && target_res.slot->has_slot_flag(SLOT_FLAG_IS_MAPPED)) {
                if (unmap_capability_slot(target_res.slot)) {
                    return IpcPayload(0);
                }
            }
            if (resolved.slot->has_slot_flag(SLOT_FLAG_IS_MAPPED)) {
                if (unmap_capability_slot(resolved.slot)) {
                    return IpcPayload(0);
                }
            }
            return IpcPayload(0);
        }

        default:
            return IpcPayload(SYS_ERR_INVALID);
    }
}

IpcPayload dispatch_untyped_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (args.op == GENERIC_OP_DERIVE) return IpcPayload(SYS_ERR_INVALID);
    if (!resolved.slot || resolved.slot->type() != CapType::UntypedMemory) {
        return IpcPayload(SYS_ERR_INVALID_TYPE);
    }
    auto* ut_slot = resolved.slot;
    if (!ut_slot->rights().has_object(static_cast<std::uint16_t>(ObjectRights::Untyped::RETYPE)) &&
        !ut_slot->has_rights(CapRights::WRITE) &&
        !ut_slot->has_rights(CapRights::DERIVE)) {
        return IpcPayload(SYS_ERR_PERM);
    }
    auto ut_cap = TypedCap<UntypedData>::from(ut_slot);
    if (!ut_cap) return IpcPayload(SYS_ERR_INVALID_TYPE);

    auto op = static_cast<UntypedOp>(args.op);
    switch (op) {
        case UntypedOp::Retype: {
            auto type = static_cast<ObjectType>(args.payload[0]);
            std::uint64_t size_bits = args.payload[1];
            auto target_res = resolve_cslot(ctx, args.payload[2]);
            if (target_res.error != 0) return IpcPayload(target_res.error);
            if (!target_res.slot || !target_res.slot->is_null()) return IpcPayload(SYS_ERR_BUSY);
            if (!target_res.parent_rights.has_object(ObjectRights::CNode::INSERT)) return IpcPayload(SYS_ERR_PERM);

            if (type == ObjectType::CNode) {
                if (size_bits == 0 || size_bits > MAX_CNODE_SIZE_BITS) {
                    return IpcPayload(SYS_ERR_INVALID);
                }
            } else if (type != ObjectType::Frame) {
                if (size_bits >= 64) {
                    return IpcPayload(SYS_ERR_INVALID);
                }
            }

            std::size_t size_or_arg = (type == ObjectType::CNode) ? size_bits : (1ULL << size_bits);
            if (type == ObjectType::Frame) size_or_arg = 4096;

            if (!untyped_can_allocate_bulk(ut_slot, type, size_or_arg, 1)) {
                return IpcPayload(SYS_ERR_NO_MEMORY);
            }

            if (type == ObjectType::Notification) {
                Notification* notif = untyped_allocate_object<Notification>(ut_slot, true);
                init_notification_slot(target_res.slot, notif, CapRights::ALL);
                cdt_insert_child(ut_slot, target_res.slot);
            } else if (type == ObjectType::RecvEndpoint) {
                Endpoint* ep = untyped_allocate_object<Endpoint>(ut_slot, true);
                init_recv_endpoint_slot(target_res.slot, ep, CapRights::ALL);
                cdt_insert_child(ut_slot, target_res.slot);
            } else if (type == ObjectType::TCB) {
                TCB* tcb = untyped_retype_tcb(ut_slot);
                init_tcb_slot(target_res.slot, tcb, CapRights::ALL);
                cdt_insert_child(ut_slot, target_res.slot);
            } else if (type == ObjectType::Baton) {
                Baton* baton = untyped_allocate_object<Baton>(ut_slot, true);
                init_baton_slot(target_res.slot, baton, CapRights::ALL);
                cdt_insert_child(ut_slot, target_res.slot);
            } else if (type == ObjectType::CNode) {
                CNode* cnode = untyped_retype_cnode(ut_slot, static_cast<std::uint8_t>(size_bits));
                init_cnode_slot(target_res.slot, cnode, CapRights::ALL);
                cdt_insert_child(ut_slot, target_res.slot);
            } else if (type == ObjectType::Frame) {
                std::uintptr_t phys_base = 0;
                untyped_allocate_bytes(ut_slot, 4096, 4096, phys_base);
                init_frame_slot(target_res.slot, phys_base, CapRights::ALL, true);
                cdt_insert_child(ut_slot, target_res.slot);
            } else if (type == ObjectType::UntypedMemory) {
                std::uintptr_t sub_phys = 0;
                untyped_allocate_bytes(ut_slot, size_or_arg, 4096, sub_phys);
                init_untyped_slot(target_res.slot, sub_phys, size_or_arg, ut_cap->is_device != 0);
                cdt_insert_child(ut_slot, target_res.slot);
            } else {
                return IpcPayload(SYS_ERR_INVALID);
            }
            return IpcPayload(0);
        }

        case UntypedOp::RetypeBulk: {
            auto type = static_cast<ObjectType>(args.payload[0]);
            std::uint64_t size_or_arg = args.payload[1];
            std::uint64_t dest_packed = args.payload[2];
            std::size_t count = args.payload[3];

            if (count == 0) return IpcPayload(SYS_ERR_INVALID);

            std::uint64_t target_cnode_cptr = dest_packed >> 32;
            std::uint32_t start_slot = static_cast<std::uint32_t>(dest_packed & 0xFFFFFFFF);

            CNode* target_cnode = resolve_target_cnode(ctx, target_cnode_cptr);
            if (!target_cnode) return IpcPayload(SYS_ERR_PERM);

            if (start_slot >= target_cnode->slot_count() || count > target_cnode->slot_count() - start_slot) {
                return IpcPayload(SYS_ERR_INVALID);
            }

            for (std::size_t i = 0; i < count; ++i) {
                Capability* s = target_cnode->getSlot(start_slot + i);
                if (!s || !s->is_null()) return IpcPayload(SYS_ERR_BUSY);
            }

            auto get_target_slot = [&](std::size_t i) -> Capability* {
                return target_cnode->getSlot(start_slot + i);
            };

            if (type != ObjectType::Frame &&
                type != ObjectType::UntypedMemory &&
                type != ObjectType::TCB &&
                type != ObjectType::RecvEndpoint &&
                type != ObjectType::Notification &&
                type != ObjectType::Baton &&
                type != ObjectType::CNode) {
                return IpcPayload(SYS_ERR_INVALID);
            }

            if (type == ObjectType::UntypedMemory) {
                if (size_or_arg == 0 || (size_or_arg % 4096) != 0) {
                    return IpcPayload(SYS_ERR_INVALID);
                }
            } else if (type == ObjectType::Frame) {
                if (size_or_arg != 0 && size_or_arg != 4096) {
                    return IpcPayload(SYS_ERR_INVALID);
                }
                size_or_arg = 4096;
            } else if (type == ObjectType::CNode) {
                if (size_or_arg == 0 || size_or_arg > MAX_CNODE_SIZE_BITS) {
                    return IpcPayload(SYS_ERR_INVALID);
                }
            }

            if (ut_cap->is_device != 0) {
                if (type != ObjectType::Frame && type != ObjectType::UntypedMemory) {
                    return IpcPayload(SYS_ERR_INVALID);
                }
            }

            if (!untyped_can_allocate_bulk(ut_slot, type, size_or_arg, count)) {
                return IpcPayload(SYS_ERR_NO_MEMORY);
            }

            if (type == ObjectType::Frame) {
                std::uintptr_t phys_base = 0;
                untyped_allocate_bytes(ut_slot, count * 4096, 4096, phys_base);
                for (std::size_t i = 0; i < count; ++i) {
                    Capability* s = get_target_slot(i);
                    init_frame_slot(s, phys_base + i * 4096, CapRights::ALL, true);
                    cdt_insert_child(ut_slot, s);
                }
            } else if (type == ObjectType::RecvEndpoint) {
                for (std::size_t i = 0; i < count; ++i) {
                    Endpoint* ep = untyped_allocate_object<Endpoint>(ut_slot, true);
                    Capability* s = get_target_slot(i);
                    init_recv_endpoint_slot(s, ep, CapRights::ALL);
                    cdt_insert_child(ut_slot, s);
                }
            } else if (type == ObjectType::UntypedMemory) {
                for (std::size_t i = 0; i < count; ++i) {
                    std::uintptr_t sub_phys = 0;
                    untyped_allocate_bytes(ut_slot, size_or_arg, 4096, sub_phys);
                    Capability* s = get_target_slot(i);
                    init_untyped_slot(s, sub_phys, size_or_arg, ut_cap->is_device != 0);
                    cdt_insert_child(ut_slot, s);
                }
            } else if (type == ObjectType::TCB) {
                for (std::size_t i = 0; i < count; ++i) {
                    TCB* tcb = untyped_retype_tcb(ut_slot);
                    Capability* s = get_target_slot(i);
                    init_tcb_slot(s, tcb, CapRights::ALL);
                    cdt_insert_child(ut_slot, s);
                }
            } else if (type == ObjectType::Notification) {
                for (std::size_t i = 0; i < count; ++i) {
                    Notification* notif = untyped_allocate_object<Notification>(ut_slot, true);
                    Capability* s = get_target_slot(i);
                    init_notification_slot(s, notif, CapRights::ALL);
                    cdt_insert_child(ut_slot, s);
                }
            } else if (type == ObjectType::Baton) {
                for (std::size_t i = 0; i < count; ++i) {
                    Baton* baton = untyped_allocate_object<Baton>(ut_slot, true);
                    Capability* s = get_target_slot(i);
                    init_baton_slot(s, baton, CapRights::ALL);
                    cdt_insert_child(ut_slot, s);
                }
            } else if (type == ObjectType::CNode) {
                for (std::size_t i = 0; i < count; ++i) {
                    CNode* cnode = untyped_retype_cnode(ut_slot, static_cast<std::uint8_t>(size_or_arg));
                    Capability* s = get_target_slot(i);
                    init_cnode_slot(s, cnode, CapRights::ALL);
                    cdt_insert_child(ut_slot, s);
                }
            }
            return IpcPayload(0);
        }

        case UntypedOp::CreatePageTable: {
            std::uint64_t frame_cap_id = args.payload[0];
            std::uint32_t level = static_cast<std::uint32_t>(args.payload[1]);
            std::uint64_t target_cnode_cptr = args.payload[2];
            CapID target_slot = static_cast<CapID>(args.payload[3]);

            if (level < 1 || level > 4) return IpcPayload(SYS_ERR_INVALID);

            CNode* target_cnode = resolve_target_cnode(ctx, target_cnode_cptr);
            if (!target_cnode) return IpcPayload(SYS_ERR_PERM);
            if (target_slot >= target_cnode->slot_count()) return IpcPayload(SYS_ERR_INVALID);

            Capability* target_slot_cap = target_cnode->getSlot(target_slot);
            if (!target_slot_cap || !target_slot_cap->is_null()) {
                return IpcPayload(SYS_ERR_BUSY);
            }

            if (ut_cap->is_device != 0) return IpcPayload(SYS_ERR_INVALID);

            auto frame_res = resolve_cslot(ctx, frame_cap_id);
            if (frame_res.error != 0) return IpcPayload(frame_res.error);
            Capability* frame_slot = frame_res.slot;
            if (!PageTableObject::validate_backing_frame(frame_slot)) {
                return IpcPayload(SYS_ERR_INVALID);
            }

            std::size_t saved_watermark = ut_cap->watermark;
            auto* pt_obj = untyped_allocate_object<PageTableObject>(ut_slot, static_cast<std::uint8_t>(level));
            if (!pt_obj) {
                ut_cap->watermark = saved_watermark;
                return IpcPayload(SYS_ERR_NO_MEMORY);
            }

            pt_obj->bind_backing_frame(frame_slot, static_cast<std::uint8_t>(level));
            init_pagetable_object_slot(target_slot_cap, pt_obj, static_cast<std::uint8_t>(level));
            cdt_insert_child(ut_slot, target_slot_cap);
            return IpcPayload(0);
        }

        case UntypedOp::CreateIRQBaton: {
            std::uint64_t ctrl_cap_id = args.payload[0];
            std::uint64_t budget = args.payload[1];
            std::uint64_t target_cnode_cptr = args.payload[2];
            CapID target_slot = static_cast<CapID>(args.payload[3]);

            auto ctrl_res = resolve_cslot(ctx, ctrl_cap_id);
            if (ctrl_res.error != 0) return IpcPayload(ctrl_res.error);
            if (!ctrl_res.slot || ctrl_res.slot->type() != CapType::IRQBatonControl) {
                return IpcPayload(SYS_ERR_PERM);
            }

            if (ut_cap->is_device != 0) return IpcPayload(SYS_ERR_INVALID);

            CNode* target_cnode = resolve_target_cnode(ctx, target_cnode_cptr);
            if (!target_cnode) return IpcPayload(SYS_ERR_PERM);
            if (target_slot >= target_cnode->slot_count()) return IpcPayload(SYS_ERR_INVALID);

            Capability* slot = target_cnode->getSlot(target_slot);
            if (!slot || !slot->is_null()) {
                return IpcPayload(SYS_ERR_BUSY);
            }

            if (!untyped_can_allocate_bulk(ut_slot, ObjectType::Baton, sizeof(Baton), 1)) {
                return IpcPayload(SYS_ERR_NO_MEMORY);
            }

            Baton* baton = untyped_allocate_object<Baton>(ut_slot, true);
            if (!baton) return IpcPayload(SYS_ERR_NO_MEMORY);

            baton->is_irq_baton = true;
            baton->remaining = budget;
            baton->quantum = budget;
            baton->state = BatonState::IDLE;

            init_baton_slot(slot, baton, CapRights::ALL);
            cdt_insert_child(ut_slot, slot);
            return IpcPayload(0);
        }

        case UntypedOp::CreateIRQHandler: {
            std::uint8_t vector = static_cast<std::uint8_t>(args.payload[0]);
            std::uint64_t ep_or_notif_cap = args.payload[1];
            std::uint64_t target_cnode_cptr = args.payload[2];
            CapID target_slot = static_cast<CapID>(args.payload[3]);

            if (vector < 0x30 || vector > 0x4F) {
                return IpcPayload(SYS_ERR_INVALID);
            }
            if (oz::irq::getHandler(vector) != nullptr && oz::irq::getHandler(vector)->isRegistered()) {
                return IpcPayload(SYS_ERR_BUSY);
            }

            CNode* target_cnode = resolve_target_cnode(ctx, target_cnode_cptr);
            if (!target_cnode) return IpcPayload(SYS_ERR_PERM);
            if (target_slot >= target_cnode->slot_count()) return IpcPayload(SYS_ERR_INVALID);

            Capability* target_slot_cap = target_cnode->getSlot(target_slot);
            if (!target_slot_cap || !target_slot_cap->is_null()) {
                return IpcPayload(SYS_ERR_BUSY);
            }

            IRQHandler& handler = oz::g_irq_handlers[vector];
            handler.vector = vector;
            handler.unregisterAndReset();

            if (ep_or_notif_cap != 0 && ep_or_notif_cap != INVALID_CAP_ID) {
                auto target_res = resolve_cslot(ctx, ep_or_notif_cap);
                if (target_res.error == 0 && target_res.slot && !target_res.slot->is_null()) {
                    if (auto ep_cap = TypedCap<SendEndpointData>::from(target_res.slot)) {
                        handler.setNotificationEndpoint(ep_cap->endpoint);
                    } else if (auto recv_cap = TypedCap<RecvEndpointData>::from(target_res.slot)) {
                        handler.setNotificationEndpoint(recv_cap->endpoint);
                    } else if (auto notif_cap = TypedCap<NotificationData>::from(target_res.slot)) {
                        handler.setNotification(notif_cap->notification, notif_cap->badge);
                    }
                }
            }
            handler.registerHandler();

            init_irq_handler_slot(target_slot_cap, vector, &handler);
            cdt_insert_child(ut_slot, target_slot_cap);
            return IpcPayload(0);
        }

        case UntypedOp::Revoke: {
            if (!ut_slot->has_rights(CapRights::REVOKE)) {
                return IpcPayload(SYS_ERR_PERM);
            }
            cdt_revoke_subtree(ut_slot);
            return IpcPayload(0);
        }

        default:
            return IpcPayload(SYS_ERR_INVALID);
    }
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
            return InvocationOutcome::payloadOnly(handle_object_derive(ctx, resolved.slot, args));

        case BatonOp::Switch:
            return InvocationOutcome::dispatch(sys_baton_switch_handler(static_cast<Thread*>(ctx), resolved.slot, args.payload[0]));

        case BatonOp::Inject:
            return InvocationOutcome::payloadOnly(sys_baton_inject_handler(resolved.slot, args.payload[0]));

        case BatonOp::SetBudget:
            return InvocationOutcome::payloadOnly(sys_baton_set_budget_handler(resolved.slot, args.payload[0]));

        case BatonOp::BindNotif:
            return InvocationOutcome::payloadOnly(sys_baton_bind_notification_handler(ctx, resolved.slot, args.payload[0], args.payload[1]));

        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

InvocationOutcome dispatch_irq_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::IRQHandler) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto irq_cap = TypedCap<IRQHandlerData>::from(resolved.slot);
    if (!irq_cap) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    std::uint8_t vector = static_cast<std::uint8_t>(irq_cap->vector);
    IRQHandler& handler = irq_cap->handler ? *irq_cap->handler : oz::g_irq_handlers[vector];

    auto op = static_cast<IRQOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE) op = IRQOp::Derive;
    switch (op) {
        case IRQOp::Derive:
            return InvocationOutcome::payloadOnly(handle_object_derive(ctx, resolved.slot, args));

        case IRQOp::SetNotification: {
            if (!resolved.slot->has_rights(CapRights::BIND)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            Notification* notif = nullptr;
            if (args.payload[0] != 0 && args.payload[0] != INVALID_CAP_ID) {
                auto notif_res = resolve_cslot(ctx, args.payload[0]);
                if (notif_res.error != 0) return InvocationOutcome::payloadOnly(IpcPayload(notif_res.error));
                if (!notif_res.slot || notif_res.slot->type() != CapType::Notification) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
                }
                if (auto notif_cap = TypedCap<NotificationData>::from(notif_res.slot)) {
                    notif = notif_cap->notification;
                }
            }
            handler.setNotification(notif, args.payload[1]);
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case IRQOp::Ack: {
            if (!resolved.slot->has_rights(CapRights::ACK_WAIT)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            handler.acknowledge();
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case IRQOp::Wait: {
            if (!resolved.slot->has_rights(CapRights::ACK_WAIT)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            Thread* current = static_cast<Thread*>(ctx);
            if (!current) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));

            auto baton_res = resolve_cslot(ctx, args.payload[0]);
            if (baton_res.error != 0) return InvocationOutcome::payloadOnly(IpcPayload(baton_res.error));
            if (!baton_res.slot || baton_res.slot->type() != CapType::Baton || !baton_res.slot->has_rights(CapRights::USE)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            auto baton_cap = TypedCap<BatonData>::from(baton_res.slot);
            if (!baton_cap || !baton_cap->baton) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            Baton* next_irq_baton = baton_cap->baton;

            if (!next_irq_baton->is_irq_baton) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
            if (next_irq_baton->thread && next_irq_baton->thread != current) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
            }
            if (handler.handler_thread && handler.handler_thread != current) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
            }

            bool was_handling_irq = false;
            Baton* prev_borrowed = current->active_irq_baton;

            if (prev_borrowed) {
                if (!prev_borrowed->is_irq_baton) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_STATE));
                }

                std::uint32_t current_ticks = oz::x86_64::getLAPICCurrentCount();
                std::uint32_t init_ticks = current->saved_frame.lapic_initial_ticks;
                std::uint64_t ticks_per_us = oz::x86_64::getLAPICTicksPerUs();
                if (ticks_per_us == 0) ticks_per_us = 1;
                std::uint64_t elapsed_us = (init_ticks >= current_ticks) ?
                    ((init_ticks - current_ticks) / ticks_per_us) : prev_borrowed->remaining;

                if (prev_borrowed->remaining > elapsed_us) {
                    prev_borrowed->remaining -= elapsed_us;
                } else {
                    prev_borrowed->remaining = 0;
                }

                prev_borrowed->thread = nullptr;
                prev_borrowed->state = BatonState::IDLE;
                if (prev_borrowed->bound_irq_handler == &handler) {
                    prev_borrowed->bound_irq_handler = nullptr;
                }
                current->active_irq_baton = nullptr;
                was_handling_irq = true;
            }

            if (was_handling_irq && handler.hasPending()) {
                handler.clearPending();
                if (next_irq_baton->remaining == 0) {
                    // Explicit completion status before timeout unwind (timer path leaves trap_frame intact)
                    set_invocation_result(current, IpcPayload(0));
                    return InvocationOutcome::dispatch(
                        Kernel::instance().getScheduler().perform_irq_timeout_unwind(current));
                } else {
                    handler.mask();

                    current->active_irq_baton = next_irq_baton;
                    next_irq_baton->thread = current;
                    next_irq_baton->state = BatonState::RUNNING;

                    std::uint64_t ticks_per_us = oz::x86_64::getLAPICTicksPerUs();
                    if (ticks_per_us == 0) ticks_per_us = 1;
                    std::uint64_t init_ticks = next_irq_baton->remaining * ticks_per_us;
                    if (init_ticks > 0xFFFFFFFFULL) init_ticks = 0xFFFFFFFFULL;
                    current->saved_frame.lapic_initial_ticks = static_cast<std::uint32_t>(init_ticks);
                    oz::x86_64::setLAPICOneShot(next_irq_baton->remaining, oz::x86_64::APIC_TIMER_VECTOR);

                    handler.handler_thread = nullptr;
                    current->bound_irq_handler = nullptr;

                    return InvocationOutcome::payloadOnly(IpcPayload(0));
                }
            }

            handler.assigned_irq_baton = next_irq_baton;
            next_irq_baton->bound_irq_handler = &handler;
            handler.handler_thread = current;
            current->bound_irq_handler = &handler;

            current->state = ThreadState::Blocked;
            set_invocation_result(current, IpcPayload(0));
            handler.acknowledge();

            std::uint64_t now = oz::x86_64::rdtsc();

            if (!was_handling_irq) {
                Thread* next = Kernel::instance().getScheduler().popBatonAndReturnToCaller(
                    current, current->get_active_baton(), SchedReason::BLOCKED, now);
                return InvocationOutcome::dispatch(next, DispatchMode::Normal);
            } else {
                if (g_current_irq_thread == current) {
                    g_current_irq_thread = current->next_nested_irq;
                    current->next_nested_irq = nullptr;
                } else {
                    Thread* c = g_current_irq_thread;
                    while (c && c->next_nested_irq != current) c = c->next_nested_irq;
                    if (c) {
                        c->next_nested_irq = current->next_nested_irq;
                        current->next_nested_irq = nullptr;
                    }
                }
                return InvocationOutcome::dispatch(
                    Kernel::instance().getScheduler().resumeInterruptedContext(current->saved_frame, now));
            }
        }

        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

// ===========================================================================
// Hybrid Capability Transfer & Zero-Copy IPC Helpers
// ===========================================================================

inline ResolvedSlot resolve_ipc_window_cptr(Thread* thread, std::uint64_t window_cptr, std::uint32_t cptr30) {
    if (cptr30 == COMPACT30_CPTR_NULL) {
        return {};
    }

    if (window_cptr == CPTR_ROOT) {
        if (cptr30 == COMPACT30_CPTR_ROOT) {
            // Root CNode itself cannot be moved via compact cptr
            return {nullptr, nullptr, CapRights::NONE, SYS_ERR_PERM};
        }
        if (thread->root_cslot.type() == CapType::CNode) {
            return resolve_cslot(thread->root_cslot, static_cast<std::uint64_t>(cptr30), CapRights::NONE);
        }
        return {nullptr, nullptr, CapRights::NONE, SYS_ERR_LOOKUP_NOT_CNODE};
    }

    ResolvedSlot window_res = resolve_cslot(static_cast<ExecutionContext*>(thread), window_cptr);
    if (window_res.error != 0 || !window_res.slot) {
        return {nullptr, nullptr, CapRights::NONE, SYS_ERR_INVALID_CPTR};
    }

    if (cptr30 == COMPACT30_CPTR_ROOT) {
        if (window_res.slot == &thread->root_cslot && window_res.slot->type() == CapType::CNode) {
            return {nullptr, nullptr, CapRights::NONE, SYS_ERR_PERM};
        }
        CapRights parent_rights = window_res.parent_cnode ? window_res.parent_rights : CapRights::NONE;
        return {window_res.parent_cnode, window_res.slot, parent_rights, 0};
    }

    if (window_res.slot->type() != CapType::CNode) {
        return {nullptr, nullptr, CapRights::NONE, SYS_ERR_LOOKUP_NOT_CNODE};
    }

    if (!window_res.slot->rights().has_object(ObjectRights::CNode::LOOKUP)) {
        return {nullptr, nullptr, CapRights::NONE, SYS_ERR_PERM};
    }

    return resolve_cslot(*window_res.slot, static_cast<std::uint64_t>(cptr30), window_res.parent_rights);
}

inline IpcPayload perform_hybrid_cap_and_data_transfer(
    Thread* sender,
    Thread* receiver,
    Capability* sender_ep_cap,
    bool is_reply,
    std::uint32_t send_cptr30,
    std::uint32_t recv_cptr30,
    const IpcPayload& in_payload,
    IpcPayload& out_payload,
    bool& cap_transferred,
    bool sender_has_grant_override = false,
    Capability** deferred_delete_slot = nullptr)
{
    cap_transferred = false;

    if (send_cptr30 != COMPACT30_CPTR_NULL) {
        DecodedCptr dec = decode_compact30_cptr(send_cptr30);
        if (!dec.is_valid) {
            return IpcPayload(SYS_ERR_INVALID);
        }

        if (is_reply) {
            if (!receiver->reply_grant_allowed) {
                return IpcPayload(SYS_ERR_PERM);
            }
        } else {
            bool has_grant = sender_ep_cap ? sender_ep_cap->has_rights(CapRights::GRANT) : sender_has_grant_override;
            if (!has_grant) {
                return IpcPayload(SYS_ERR_PERM);
            }
        }

        ResolvedSlot src_res = resolve_ipc_window_cptr(sender, sender->send_cnode_cptr, send_cptr30);
        if (src_res.error != 0 || !src_res.slot || src_res.slot->is_null()) {
            return IpcPayload(src_res.error != 0 ? src_res.error : SYS_ERR_INVALID);
        }

        bool src_is_move = (src_res.slot->type() == CapType::UntypedMemory || !src_res.slot->rights().has(SlotRights::DUPLICATE));
        if (src_is_move && !src_res.parent_rights.has_object(ObjectRights::CNode::REMOVE)) {
            return IpcPayload(SYS_ERR_PERM);
        }

        if (!src_res.slot->has_rights(CapRights::TRANSFER) && !src_res.slot->has_rights(CapRights::GRANT)) {
            return IpcPayload(SYS_ERR_PERM);
        }

        bool can_receive = false;
        ResolvedSlot dest_res{};
        if (recv_cptr30 != COMPACT30_CPTR_NULL) {
            dest_res = resolve_ipc_window_cptr(receiver, receiver->recv_cnode_cptr, recv_cptr30);
            can_receive = (dest_res.error == 0 &&
                           dest_res.parent_rights.has_object(ObjectRights::CNode::INSERT) &&
                           dest_res.slot &&
                           dest_res.slot->is_null());
        }

        if (can_receive) {
            if (src_res.slot->type() == CapType::UntypedMemory || !src_res.slot->rights().has(SlotRights::DUPLICATE)) {
                if (!src_res.slot->rights().has(SlotRights::TRANSFER) && !src_res.slot->has_rights(CapRights::WRITE)) {
                    return IpcPayload(SYS_ERR_PERM);
                }
                if (!cdt_move_slot(dest_res.slot, src_res.slot)) {
                    return IpcPayload(SYS_ERR_INVALID);
                }
                src_res.slot->clear_without_release();
                cap_transferred = true;
            } else {
                Capability* ep_slot = sender_ep_cap;
                Capability dummy_ep;
                if (!ep_slot) {
                    if (is_reply) {
                        dummy_ep.clear_without_release();
                        dummy_ep.set_type(CapType::RecvEndpoint);
                        dummy_ep.set_rights(CapRights::GRANT_REPLY);
                        ep_slot = &dummy_ep;
                    } else if (sender_has_grant_override) {
                        dummy_ep.clear_without_release();
                        dummy_ep.set_type(CapType::SendEndpoint);
                        dummy_ep.set_rights(CapRights::GRANT);
                        ep_slot = &dummy_ep;
                    }
                }

                CapRights target_rights = src_res.slot->rights();
                if (!cap_derive_slot(ep_slot, src_res.slot, dest_res.slot, target_rights, 0, is_reply)) {
                    return IpcPayload(SYS_ERR_PERM);
                }
                cap_transferred = true;
            }
        } else {
            if (!is_reply) {
                return IpcPayload(SYS_ERR_BUSY);
            }
            if (deferred_delete_slot) {
                *deferred_delete_slot = src_res.slot;
            } else {
                cdt_remove_and_reparent(src_res.slot);
            }
            cap_transferred = false;
        }
    }

    out_payload = in_payload;
    return IpcPayload(0);
}

static DispatchDecision handle_reply_recv_internal(
    Syscall sys_type,
    Thread* cur,
    TrapFrame* tf)
{
    if (!cur || !tf) return {nullptr, DispatchMode::Normal};

    Baton* cur_baton = cur->get_active_baton();
    if (!cur_baton) {
        kernel_panic("sys_ipc invoked without active baton");
    }

    if (sys_type == Syscall::Recv && (cur->is_irq_handling() || cur->call_prev != nullptr)) {
        set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID_STATE));
        return {cur, DispatchMode::Normal};
    }

    Scheduler& sched = Kernel::instance().getScheduler();
    Baton* saved_own = cur->own_baton;
    BatonDispatchState own_before = saved_own ? saved_own->dispatch_state() : BatonDispatchState::Unready;
    auto commit_own_if_alive = [&]() {
        Thread* now_cur = get_cpu_local().current_thread;
        if (now_cur == cur && !cur->is_dead() &&
            cur->own_baton == saved_own && saved_own != nullptr &&
            own_before == BatonDispatchState::Unready &&
            saved_own->dispatch_state() == BatonDispatchState::Ready) {
            saved_own->signal_bound_notif();
        }
    };

    std::uint64_t rdi = tf->rdi;
    std::uint64_t raw_rax = tf->rax;
    IpcPayload in_payload{tf->rsi, tf->rdx, tf->r10, tf->r8, tf->r9};

    std::uint32_t send_cptr30 = get_send_cptr(raw_rax);
    std::uint32_t recv_cptr30 = get_recv_cptr(raw_rax);
    bool nonblock = is_nonblock(raw_rax);

    std::uint64_t now = oz::x86_64::rdtsc();
    bool phase1_relinquished = false;
    Thread* phase1_next = nullptr;

    // Phase 1: Reply Phase (ReplyRecv or Reply)
    if (sys_type == Syscall::ReplyRecv || sys_type == Syscall::Reply) {
        CallNode* prev_node = cur->call_prev;
        Thread* client = as_thread(prev_node);
        Baton* b_baton = (prev_node != nullptr) ? get_call_chain_baton(cur) : nullptr;

        if (sys_type == Syscall::Reply && prev_node == nullptr) {
            set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID));
            return {cur, DispatchMode::Normal};
        }

        if (prev_node != nullptr && client != nullptr) {
            if (client->pending_fault_vector != 0) {
                std::uint8_t vec = client->pending_fault_vector;
                client->pending_fault_vector = 0;
                client->state = ThreadState::Dead;
                prev_node->call_next = nullptr;
                if (prev_node->call_prev == nullptr) {
                    prev_node->call_root = nullptr;
                }
                cur->call_prev = nullptr;
                cur->call_root = nullptr;
                if (b_baton && client->own_baton == b_baton && prev_node->call_prev == nullptr) {
                    client->own_baton = nullptr;
                }
                phase1_relinquished = true;
                phase1_next = sched.popBatonAndReturnToCaller(cur, b_baton, SchedReason::FAULT, now, vec, true, true);
            } else if (client->state == ThreadState::Unconfigured || client->pml4_phys.get() == 0) {
                prev_node->call_next = nullptr;
                if (prev_node->call_prev == nullptr) {
                    prev_node->call_root = nullptr;
                }
                cur->call_prev = nullptr;
                cur->call_root = nullptr;
                if (b_baton) {
                    b_baton->thread = client;
                }
                phase1_relinquished = true;
                phase1_next = sched.popBatonAndReturnToCaller(cur, b_baton, SchedReason::FAULT, now);
            } else {
                std::uint32_t client_recv_cptr30 = (client->trap_frame.trap_num == TRAP_NUM_SYSCALL)
                                                       ? get_recv_cptr(client->trap_frame.rax)
                                                       : 0;
                IpcPayload out_payload{};
                bool cap_transferred = false;
                Capability* slot_to_delete = nullptr;
                auto res = perform_hybrid_cap_and_data_transfer(
                    cur, client, nullptr, true, send_cptr30, client_recv_cptr30,
                    in_payload, out_payload, cap_transferred, false, &slot_to_delete
                );
                if (res.data[0] != 0) {
                    set_ipc_status_only(cur, res.data[0]);
                    return {cur, DispatchMode::Normal};
                }

                set_ipc_message_result(client, cap_transferred ? IPC_FLAG_ATTACH_CAP : 0, 0, out_payload);

                prev_node->call_next = nullptr;
                if (prev_node->call_prev == nullptr) {
                    prev_node->call_root = nullptr;
                }
                cur->call_prev = nullptr;
                cur->call_root = nullptr;

                if (b_baton) {
                    b_baton->thread = client;
                }
                unblock_thread_raw(client);
                phase1_relinquished = true;
                phase1_next = client;

                if (slot_to_delete) {
                    cdt_remove_and_reparent(slot_to_delete);
                    (void)sched.takePendingDestructionDecision();

                    if (sched.running_baton != b_baton) {
                        Baton* rb = sched.running_baton;
                        if (rb) {
                            Thread* rb_t = static_cast<Thread*>(rb->thread);
                            if (rb_t && !rb_t->is_dead() && rb_t->state == ThreadState::Runnable &&
                                rb_t->pml4_phys.get() != 0 && rb_t->pending_fault_vector == 0) {
                                phase1_next = rb_t;
                            } else {
                                phase1_next = sched.unwindToValidCaller(rb, SchedReason::ORPHANED, 0);
                            }
                        } else {
                            phase1_next = nullptr;
                        }
                    } else if (client->is_dead() || client->state != ThreadState::Runnable ||
                               client->pml4_phys.get() == 0) {
                        if (!client->is_dead() && client->pml4_phys.get() == 0) {
                            client->state = ThreadState::Unconfigured;
                        }
                        phase1_next = sched.popBatonAndReturnToCaller(client, b_baton, SchedReason::FAULT, now);
                    }

                    Thread* now_cur = get_cpu_local().current_thread;
                    if (now_cur != cur || cur->is_dead()) {
                        return {phase1_next, DispatchMode::Normal};
                    }
                    if (cur->pml4_phys.get() == 0) {
                        cur->state = ThreadState::Unconfigured;
                        return {phase1_next, DispatchMode::Normal};
                    }
                }
            }
        }

        if (sys_type == Syscall::Reply) {
            set_ipc_status_only(cur, 0);
            commit_own_if_alive();
            return {phase1_next, DispatchMode::Normal};
        }
    }

    // Phase 2: Recv Phase (ReplyRecv or Recv)
    auto return_phase2_error = [&](std::int64_t err) -> DispatchDecision {
        set_ipc_status_only(cur, static_cast<std::uint64_t>(err));
        if (phase1_relinquished) {
            commit_own_if_alive();
            return {phase1_next, DispatchMode::Normal};
        }
        return {cur, DispatchMode::Normal};
    };

    Endpoint* ep = nullptr;
    ResolvedSlot ep_res = resolve_cslot(cur, rdi);
    if (ep_res.error != 0) {
        return return_phase2_error(ep_res.error);
    }
    if (!ep_res.slot || ep_res.slot->type() != CapType::RecvEndpoint) {
        return return_phase2_error(SYS_ERR_INVALID_TYPE);
    }
    auto ep_cap = TypedCap<RecvEndpointData>::from(ep_res.slot);
    if (!ep_cap || !ep_cap->endpoint) {
        return return_phase2_error(SYS_ERR_INVALID);
    }
    ep = ep_cap->endpoint;

    while (Thread* sender = ep->pop_send_waiter()) {
        sender->blocking_ep = nullptr;

        bool is_fault_sender = (sender->trap_frame.trap_num != TRAP_NUM_SYSCALL);
        std::uint32_t sender_send_cptr30 = is_fault_sender ? 0 : get_send_cptr(sender->trap_frame.rax);
        bool sender_has_grant = is_fault_sender ? false : sender->ipc_has_grant;
        std::uint64_t sender_badge = is_fault_sender ? sender->fault_badge : sender->ipc_badge;
        IpcPayload s_in_payload = is_fault_sender
            ? IpcPayload(0, sender->fault_addr, sender->trap_frame.error_code, sender->trap_frame.rip, sender->trap_frame.rsp)
            : IpcPayload(sender->trap_frame.rsi, sender->trap_frame.rdx, sender->trap_frame.r10, sender->trap_frame.r8, sender->trap_frame.r9);

        IpcPayload s_out_payload{};
        bool cap_transferred = false;
        auto res = perform_hybrid_cap_and_data_transfer(
            sender, cur, nullptr, false, sender_send_cptr30, recv_cptr30,
            s_in_payload, s_out_payload, cap_transferred, sender_has_grant
        );
        if (res.data[0] != 0) {
            if (is_fault_sender) {
                sender->pending_fault_vector = 14;
            } else {
                set_ipc_status_only(sender, res.data[0]);
            }
            unblock_thread(sender);
            continue;
        }

        set_ipc_message_result(cur, cap_transferred ? IPC_FLAG_ATTACH_CAP : 0, sender_badge, s_out_payload);

        CallNode* root = (sender->call_root != nullptr) ? sender->call_root : static_cast<CallNode*>(sender);
        Baton* sender_baton = root->own_baton;
        BatonNotifyTx sender_tx(sender_baton);
        sender->call_root = root;
        sender->call_next = cur;
        cur->call_prev = sender;
        cur->call_next = nullptr;
        cur->call_root = root;
        if (sender_baton) {
            sender_baton->thread = cur;
        }
        sender->state = ThreadState::BlockedOnCall;
        cur->state = ThreadState::Runnable;
        sender_tx.commit();

        if (ep->has_send_waiters() && ep->get_bound_notification()) {
            ep->get_bound_notification()->signal(ep->get_bound_badge());
        }

        if (phase1_relinquished) {
            commit_own_if_alive();
            return {phase1_next, DispatchMode::Normal};
        }
        Thread* next = sched.popBatonAndReturnToCaller(cur, cur->own_baton, SchedReason::BLOCKED, now);
        return {next, DispatchMode::Normal};
    }

    if (nonblock) {
        return return_phase2_error(SYS_ERR_WOULDBLOCK);
    }

    cur->state = ThreadState::BlockedOnRecv;
    cur->blocking_ep = ep;
    ep->add_recv_waiter(cur);
    if (phase1_relinquished) {
        commit_own_if_alive();
        return {phase1_next, DispatchMode::Normal};
    }
    Thread* next = sched.popBatonAndReturnToCaller(cur, cur->own_baton, SchedReason::BLOCKED, now);
    return {next, DispatchMode::Normal};
}

DispatchDecision sys_reply_recv_handler(Thread* cur, TrapFrame* tf) {
    return handle_reply_recv_internal(Syscall::ReplyRecv, cur, tf);
}

DispatchDecision sys_recv_handler(Thread* cur, TrapFrame* tf) {
    return handle_reply_recv_internal(Syscall::Recv, cur, tf);
}

DispatchDecision sys_reply_handler(Thread* cur, TrapFrame* tf) {
    return handle_reply_recv_internal(Syscall::Reply, cur, tf);
}

IpcPayload dispatch_ioport_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::IOPort) {
        return IpcPayload(SYS_ERR_INVALID_TYPE);
    }
    auto io_cap = TypedCap<IOPortData>::from(resolved.slot);
    if (!io_cap) return IpcPayload(SYS_ERR_INVALID_TYPE);

    std::uint16_t base_port = io_cap->base_port;
    std::uint32_t port_count = io_cap->port_count;

    auto op = static_cast<IOPortOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE || op == IOPortOp::Derive) {
        return handle_object_derive(ctx, resolved.slot, args);
    }
    switch (op) {
        case IOPortOp::Create: {
            if (!resolved.slot->rights().has(SlotRights::REVOKE) && !resolved.slot->rights().has(SlotRights::DUPLICATE)) return IpcPayload(SYS_ERR_PERM);

            std::uint16_t parent_base = base_port;
            std::uint32_t parent_count = port_count;

            std::uint16_t new_base_port = static_cast<std::uint16_t>(args.payload[0]);
            std::uint32_t new_port_count = static_cast<std::uint32_t>(args.payload[1]);
            std::uint64_t target_cnode_cptr = args.payload[2];
            CapID target_slot = static_cast<CapID>(args.payload[3]);

            std::uint64_t req_end = static_cast<std::uint64_t>(new_base_port) + static_cast<std::uint64_t>(new_port_count);
            std::uint64_t parent_end = static_cast<std::uint64_t>(parent_base) + static_cast<std::uint64_t>(parent_count);
            if (new_port_count == 0 || new_base_port < parent_base || req_end > parent_end) {
                return IpcPayload(SYS_ERR_INVALID);
            }

            CNode* target_cnode = resolve_target_cnode(ctx, target_cnode_cptr);
            if (!target_cnode) return IpcPayload(SYS_ERR_PERM);
            if (target_slot >= target_cnode->slot_count()) return IpcPayload(SYS_ERR_INVALID);

            Capability* target_slot_cap = target_cnode->getSlot(target_slot);
            if (!target_slot_cap || !target_slot_cap->is_null()) {
                return IpcPayload(SYS_ERR_BUSY);
            }

            init_ioport_slot(target_slot_cap, new_base_port, new_port_count);
            target_slot_cap->set_rights(resolved.slot->rights());
            cdt_insert_child(resolved.slot, target_slot_cap);
            return IpcPayload(0);
        }

        case IOPortOp::In: {
            if (!resolved.slot->has_rights(CapRights::IN)) return IpcPayload(SYS_ERR_PERM);

            std::uint16_t port = static_cast<std::uint16_t>(args.payload[0]);
            std::uint64_t size = args.payload[1];

            if (port < base_port || static_cast<std::uint64_t>(port) + size > static_cast<std::uint64_t>(base_port) + static_cast<std::uint64_t>(port_count)) {
                return IpcPayload(SYS_ERR_INVALID);
            }

            if (size == 1) {
                return IpcPayload(0, static_cast<std::uint64_t>(oz::x86_64::readIO8(port)));
            } else if (size == 2) {
                return IpcPayload(0, static_cast<std::uint64_t>(oz::x86_64::readIO16(port)));
            } else if (size == 4) {
                return IpcPayload(0, static_cast<std::uint64_t>(oz::x86_64::readIO32(port)));
            }
            return IpcPayload(SYS_ERR_INVALID);
        }

        case IOPortOp::Out: {
            if (!resolved.slot->has_rights(CapRights::OUT)) return IpcPayload(SYS_ERR_PERM);

            std::uint16_t port = static_cast<std::uint16_t>(args.payload[0]);
            std::uint64_t value = args.payload[1];
            std::uint64_t size = args.payload[2];

            if (port < base_port || static_cast<std::uint64_t>(port) + size > static_cast<std::uint64_t>(base_port) + static_cast<std::uint64_t>(port_count)) {
                return IpcPayload(SYS_ERR_INVALID);
            }

            if (size == 1) {
                oz::x86_64::writeIO8(port, static_cast<std::uint8_t>(value));
            } else if (size == 2) {
                oz::x86_64::writeIO16(port, static_cast<std::uint16_t>(value));
            } else if (size == 4) {
                oz::x86_64::writeIO32(port, static_cast<std::uint32_t>(value));
            } else {
                return IpcPayload(SYS_ERR_INVALID);
            }
            return IpcPayload(0);
        }

        default:
            return IpcPayload(SYS_ERR_INVALID);
    }
}

IpcPayload dispatch_frame_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::Frame) {
        return IpcPayload(SYS_ERR_INVALID_TYPE);
    }

    auto op = static_cast<FrameOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE || op == FrameOp::Derive) {
        return handle_object_derive(ctx, resolved.slot, args);
    }

    if (!resolved.slot->has_rights(CapRights::READ)) {
        return IpcPayload(SYS_ERR_PERM);
    }
    switch (op) {
        case FrameOp::GetPhys:
            if (auto frame = TypedCap<FrameData>::from(resolved.slot)) {
                return IpcPayload(0, static_cast<std::uint64_t>(frame->phys_addr));
            }
            return IpcPayload(SYS_ERR_INVALID);
        case FrameOp::GetSize:
            return IpcPayload(0, 4096);
        default:
            return IpcPayload(SYS_ERR_INVALID);
    }
}

IpcPayload dispatch_recv_endpoint_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::RecvEndpoint) {
        return IpcPayload(SYS_ERR_INVALID_TYPE);
    }
    auto recv_cap = TypedCap<RecvEndpointData>::from(resolved.slot);
    if (!recv_cap || !recv_cap->endpoint) {
        return IpcPayload(SYS_ERR_INVALID);
    }
    Endpoint* ep = recv_cap->endpoint;

    auto op = static_cast<RecvEndpointOp>(args.op);
    switch (op) {
        case RecvEndpointOp::CreateSendEndpoint: {
            if (!resolved.slot->rights().has(SlotRights::DUPLICATE)) {
                return IpcPayload(SYS_ERR_PERM);
            }
            std::uint64_t dest_cptr = args.payload[0];
            auto dest_res = resolve_cslot(ctx, dest_cptr);
            if (dest_res.error != 0) return IpcPayload(dest_res.error);
            if (!dest_res.slot || !dest_res.slot->is_null()) return IpcPayload(SYS_ERR_BUSY);
            if (!dest_res.parent_rights.has_object(ObjectRights::CNode::INSERT)) {
                return IpcPayload(SYS_ERR_PERM);
            }

            CapRights req_rights = CapRights::from_raw(static_cast<std::uint32_t>(args.payload[1]));
            if (!req_rights.is_subset_of(resolved.slot->rights())) {
                return IpcPayload(SYS_ERR_PERM);
            }
            std::uint64_t badge = args.payload[2];
            std::uint64_t mode = args.payload[3];

            init_send_endpoint_slot(dest_res.slot, ep, req_rights, badge, mode);
            ep->add_ref();

            cdt_insert_child(resolved.slot, dest_res.slot);
            return IpcPayload(0);
        }

        case RecvEndpointOp::DeriveSendEndpoint: {
            std::uint64_t parent_cptr = args.payload[0];
            auto parent_res = resolve_cslot(ctx, parent_cptr);
            if (parent_res.error != 0) return IpcPayload(parent_res.error);
            if (!parent_res.slot || parent_res.slot->is_null()) return IpcPayload(SYS_ERR_INVALID);
            if (parent_res.slot->type() != CapType::SendEndpoint) return IpcPayload(SYS_ERR_INVALID_TYPE);
            if (!parent_res.slot->rights().has(SlotRights::DUPLICATE)) return IpcPayload(SYS_ERR_PERM);

            auto parent_send = TypedCap<SendEndpointData>::from(parent_res.slot);
            if (!parent_send || parent_send->endpoint != ep) {
                return IpcPayload(SYS_ERR_INVALID);
            }

            CapRights req_rights = CapRights::from_raw(static_cast<std::uint32_t>(args.payload[2]));
            if (!req_rights.is_subset_of(parent_res.slot->rights())) {
                return IpcPayload(SYS_ERR_PERM);
            }

            std::uint64_t dest_cptr = args.payload[1];
            auto dest_res = resolve_cslot(ctx, dest_cptr);
            if (dest_res.error != 0) return IpcPayload(dest_res.error);
            if (!dest_res.slot || !dest_res.slot->is_null()) return IpcPayload(SYS_ERR_BUSY);
            if (!dest_res.parent_rights.has_object(ObjectRights::CNode::INSERT)) {
                return IpcPayload(SYS_ERR_PERM);
            }

            std::uint64_t badge = args.payload[3];
            std::uint64_t mode = parent_send->mode;
            init_send_endpoint_slot(dest_res.slot, ep, req_rights, badge, mode);
            ep->add_ref();

            cdt_insert_child(parent_res.slot, dest_res.slot);
            return IpcPayload(0);
        }

        case RecvEndpointOp::BindNotification: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) {
                return IpcPayload(SYS_ERR_PERM);
            }
            std::uint64_t notif_cptr = args.payload[0];
            std::uint64_t badge = args.payload[1];
            if (notif_cptr == 0 || notif_cptr == INVALID_CAP_ID) {
                ep->unbind_notification();
                return IpcPayload(0);
            }
            auto notif_res = resolve_cslot(ctx, notif_cptr);
            if (notif_res.error != 0) return IpcPayload(notif_res.error);
            if (!notif_res.slot || notif_res.slot->is_null() || notif_res.slot->type() != CapType::Notification) {
                return IpcPayload(SYS_ERR_INVALID_TYPE);
            }
            if (!notif_res.slot->has_rights(CapRights::WRITE)) {
                return IpcPayload(SYS_ERR_PERM);
            }
            auto notif_data = TypedCap<NotificationData>::from(notif_res.slot);
            if (!notif_data || !notif_data->notification) return IpcPayload(SYS_ERR_INVALID);
            ep->bind_notification(notif_data->notification, badge);
            return IpcPayload(0);
        }

        case RecvEndpointOp::UnbindNotification: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) {
                return IpcPayload(SYS_ERR_PERM);
            }
            ep->unbind_notification();
            return IpcPayload(0);
        }

        default:
            return IpcPayload(SYS_ERR_INVALID);
    }
}

InvocationOutcome dispatch_kernel_invocation(Thread* cur, const ResolvedSlot& resolved, const InvocationArgs& args) {
    switch (resolved.slot->type()) {
        case CapType::RecvEndpoint:
            return InvocationOutcome::payloadOnly(dispatch_recv_endpoint_invocation(cur, resolved, args));
        case CapType::CNode:
            return InvocationOutcome::payloadOnly(dispatch_cnode_invocation(cur, resolved, args));
        case CapType::TCB:
            return dispatch_tcb_invocation(cur, resolved, args);
        case CapType::Notification:
            return dispatch_notif_invocation(cur, resolved, args);
        case CapType::PageTable:
        case CapType::VSpace:
            return InvocationOutcome::payloadOnly(dispatch_pt_invocation(cur, resolved, args));
        case CapType::UntypedMemory:
            return InvocationOutcome::payloadOnly(dispatch_untyped_invocation(cur, resolved, args));
        case CapType::Baton:
            return dispatch_baton_invocation(cur, resolved, args);
        case CapType::IRQHandler:
            return dispatch_irq_invocation(cur, resolved, args);
        case CapType::IOPort:
            return InvocationOutcome::payloadOnly(dispatch_ioport_invocation(cur, resolved, args));
        case CapType::Frame:
            return InvocationOutcome::payloadOnly(dispatch_frame_invocation(cur, resolved, args));
        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
}

DispatchDecision sys_call_handler(Thread* cur, TrapFrame* tf) {
    if (!cur || !tf) return {nullptr, DispatchMode::Normal};

    Baton* cur_baton = cur->get_active_baton();
    if (!cur_baton) {
        kernel_panic("sys_ipc invoked without active baton");
    }

    std::uint64_t rdi = tf->rdi;
    std::uint64_t rsi = tf->rsi;
    std::uint64_t rdx = tf->rdx;
    std::uint64_t r10 = tf->r10;
    std::uint64_t r8  = tf->r8;
    std::uint64_t r9  = tf->r9;
    std::uint64_t raw_rax = tf->rax;

    ResolvedSlot resolved = resolve_cslot(cur, rdi);
    if (resolved.error != 0) {
        set_ipc_status_only(cur, static_cast<std::uint64_t>(resolved.error));
        return {cur, DispatchMode::Normal};
    }
    if (!resolved.slot || resolved.slot->is_null()) {
        set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID_CPTR));
        return {cur, DispatchMode::Normal};
    }

    if (resolved.slot->type() == CapType::SendEndpoint) {
        Capability* sender_ep_slot = resolved.slot;
        auto ep_cap = TypedCap<SendEndpointData>::from(sender_ep_slot);
        if (!ep_cap || !ep_cap->endpoint) {
            set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID));
            return {cur, DispatchMode::Normal};
        }
        Endpoint* ep = ep_cap->endpoint;
        if (!ep->is_server_alive()) {
            set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID));
            return {cur, DispatchMode::Normal};
        }

        Baton* baton_to_lend = cur_baton;

        std::uint32_t send_cptr30 = get_send_cptr(raw_rax);
        if (send_cptr30 != COMPACT30_CPTR_NULL) {
            if (!sender_ep_slot->has_rights(CapRights::GRANT)) {
                set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_PERM));
                return {cur, DispatchMode::Normal};
            }
            DecodedCptr dec = decode_compact30_cptr(send_cptr30);
            if (!dec.is_root && dec.address == 0) {
                set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID));
                return {cur, DispatchMode::Normal};
            }
            ResolvedSlot src_res = resolve_ipc_window_cptr(cur, cur->send_cnode_cptr, send_cptr30);
            if (src_res.error != 0 || !src_res.slot || src_res.slot->is_null()) {
                set_ipc_status_only(cur, static_cast<std::uint64_t>(src_res.error != 0 ? src_res.error : SYS_ERR_INVALID));
                return {cur, DispatchMode::Normal};
            }
            bool src_is_move = (src_res.slot->type() == CapType::UntypedMemory || !src_res.slot->rights().has(SlotRights::DUPLICATE));
            if ((src_is_move && !src_res.parent_rights.has_object(ObjectRights::CNode::REMOVE)) ||
                !src_res.slot->has_rights(CapRights::TRANSFER)) {
                set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_PERM));
                return {cur, DispatchMode::Normal};
            }
        }

        Thread* receiver = ep->pop_recv_waiter();
        while (receiver && (receiver->is_dead() || receiver->pml4_phys.get() == 0)) {
            receiver->blocking_ep = nullptr;
            receiver = ep->pop_recv_waiter();
        }

        bool nonblock = is_nonblock(raw_rax) || (ep_cap->mode == static_cast<std::uint64_t>(ChannelMode::CALL_NONBLOCK));
        if (nonblock && !receiver) {
            set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_WOULDBLOCK));
            return {cur, DispatchMode::Normal};
        }

        std::uint64_t sender_badge = ep_cap->badge;
        cur->reply_grant_allowed = sender_ep_slot->rights().has(CommRights::GRANT) ||
                                   sender_ep_slot->rights().has(CommRights::GRANT_REPLY);
        cur->ipc_badge = sender_badge;
        cur->ipc_has_grant = sender_ep_slot->has_rights(CapRights::GRANT);

        if (receiver) {
            receiver->blocking_ep = nullptr;
            std::uint32_t receiver_recv_cptr30 = (receiver->trap_frame.trap_num == TRAP_NUM_SYSCALL)
                                                     ? get_recv_cptr(receiver->trap_frame.rax)
                                                     : 0;
            IpcPayload in_payload{rsi, rdx, r10, r8, r9};
            IpcPayload out_payload{};
            bool cap_transferred = false;
            auto res = perform_hybrid_cap_and_data_transfer(
                cur, receiver, sender_ep_slot, false, send_cptr30, receiver_recv_cptr30,
                in_payload, out_payload, cap_transferred
            );
            if (res.rax != 0) {
                receiver->blocking_ep = ep;
                ep->push_front_recv_waiter(receiver);
                set_ipc_status_only(cur, res.rax);
                return {cur, DispatchMode::Normal};
            }

            set_ipc_message_result(receiver, cap_transferred ? IPC_FLAG_ATTACH_CAP : 0, sender_badge, out_payload);

            CallNode* root = (cur->call_root != nullptr) ? cur->call_root : static_cast<CallNode*>(cur);
            cur->call_root = root;
            cur->call_next = receiver;
            receiver->call_prev = cur;
            receiver->call_next = nullptr;
            receiver->call_root = root;
            if (baton_to_lend) {
                baton_to_lend->thread = receiver;
            }

            cur->state = ThreadState::BlockedOnCall;
            cur->blocking_ep = nullptr;

            unblock_thread_raw(receiver);
            return {receiver, DispatchMode::Normal};
        }

        // Server not waiting
        cur->state = ThreadState::BlockedOnCall;
        cur->blocking_ep = ep;
        ep->add_send_waiter(cur);

        if (ep->get_bound_notification()) {
            ep->get_bound_notification()->signal(ep->get_bound_badge());
        }

        std::uint64_t now = oz::x86_64::rdtsc();
        Thread* next = Kernel::instance().getScheduler().popBatonAndReturnToCaller(
            cur, baton_to_lend, SchedReason::BLOCKED, now);
        return {next, DispatchMode::Normal};
    }

    // Kernel Object Invocation
    InvocationArgs args = make_invocation_args(rdi, rsi, rdx, r10, r8, r9, raw_rax);
    InvocationOutcome outcome = dispatch_kernel_invocation(cur, resolved, args);

    Scheduler& sched = Kernel::instance().getScheduler();
    CpuLocal& cpu = get_cpu_local();
    DispatchDecision pending = sched.takePendingDestructionDecision();

    if (outcome.decided) {
        return outcome.decision;
    }

    auto resolve_safe_fallback = [&](DispatchDecision p) -> DispatchDecision {
        Thread* cand = p.next;
        if (cand && !cand->is_dead() && cand->state == ThreadState::Runnable &&
            cand->pml4_phys.get() != 0 && cand->pending_fault_vector == 0) {
            if (p.mode != DispatchMode::Normal ||
                (!cand->is_irq_handling() && sched.running_baton == cand->get_active_baton()) ||
                cand->is_irq_handling()) {
                return p;
            }
        }
        if (sched.running_baton) {
            Thread* rb_t = static_cast<Thread*>(sched.running_baton->thread);
            if (rb_t && !rb_t->is_dead() && rb_t->state == ThreadState::Runnable &&
                rb_t->pml4_phys.get() != 0 && rb_t->pending_fault_vector == 0) {
                return {rb_t, DispatchMode::Normal};
            }
            return {sched.unwindToValidCaller(sched.running_baton, SchedReason::ORPHANED, 0), DispatchMode::Normal};
        }
        return {nullptr, DispatchMode::Normal};
    };

    // 1. Check self-TCB destruction BEFORE writing TrapFrame
    if (cpu.current_thread == nullptr || cur->is_dead()) {
        return resolve_safe_fallback(pending);
    }

    // 2. Write invocation result payload safely while cur is confirmed alive
    set_invocation_result(cur, outcome.payload);

    // 3. Check self VSpace eviction
    if (cur->pml4_phys.get() == 0) {
        cur->state = ThreadState::Unconfigured;
        std::uint64_t now = oz::x86_64::rdtsc();
        if (cur->is_irq_handling()) {
            return sched.perform_irq_timeout_unwind(cur);
        }
        if (cur->call_prev != nullptr || cur->call_next != nullptr) {
            if (teardown_call_chain_on_death(cur, true)) {
                return resolve_safe_fallback(sched.takePendingDestructionDecision());
            }
        }
        Thread* next = sched.popBatonAndReturnToCaller(cur, cur->get_active_baton(), SchedReason::FAULT, now);
        return {next, DispatchMode::Normal};
    }

    // 4. Check self Baton destruction or chain preemption
    if (!cur->get_active_baton() || (!cur->is_irq_handling() && sched.running_baton != cur->get_active_baton())) {
        if (!cur->is_irq_handling()) {
            cur->state = (cur->pml4_phys.get() == 0) ? ThreadState::Unconfigured : ThreadState::Runnable;
        }
        return resolve_safe_fallback(pending);
    }

    return {cur, DispatchMode::Normal};
}

} // namespace oz
