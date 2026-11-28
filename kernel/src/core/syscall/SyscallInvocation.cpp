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
        return resolve_cslot(*resolved.slot, cptr);
    };

    auto resolve_src = [&](std::uint64_t cptr) -> ResolvedSlot {
        return resolve_cslot(*resolved.slot, cptr);
    };

    auto op = static_cast<CNodeOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE) op = CNodeOp::Derive;
    switch (op) {
        case CNodeOp::Derive: {
            // payload[0] = src_cptr, payload[1] = dest_cptr, payload[2] = requested_rights, payload[3] = badge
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
            std::uint64_t badge = args.payload[3];

            if (!cap_derive_slot(resolved.slot, res_src.slot, res_dest.slot, requested_rights, badge, false)) {
                return IpcPayload(SYS_ERR_INVALID);
            }
            return IpcPayload(0);
        }

        case CNodeOp::Copy: {
            // payload[0] = dest_cptr, payload[1] = src_cptr, payload[2] = rights
            ResolvedSlot res_dest = resolve_dest(args.payload[0]);
            if (res_dest.error != 0) return IpcPayload(res_dest.error);
            if (!res_dest.slot || !res_dest.slot->is_null()) return IpcPayload(SYS_ERR_BUSY);
            if (!has_rights(res_dest.parent_rights, CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);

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
            if (!has_rights(res_dest.parent_rights, CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);

            auto res_src = resolve_src(args.payload[1]);
            if (res_src.error != 0) return IpcPayload(res_src.error);
            if (!res_src.slot || res_src.slot->is_null()) return IpcPayload(SYS_ERR_INVALID);
            if (!res_src.slot->has_rights(CapRights::DUPLICATE)) return IpcPayload(SYS_ERR_PERM);

            CapRights new_rights = static_cast<CapRights>(args.payload[2]);
            std::uint64_t badge = args.payload[3];

            if (badge != 0) {
                if (res_src.slot->type() == CapType::ChannelEndpoint) {
                    auto ep = TypedCap<EndpointData>::from(res_src.slot);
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
            if (!has_rights(res_dest.parent_rights, CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);

            auto res_src = resolve_src(args.payload[1]);
            if (res_src.error != 0) return IpcPayload(res_src.error);
            if (!res_src.slot || res_src.slot->is_null()) return IpcPayload(SYS_ERR_INVALID);
            if (!res_src.slot->has_rights(CapRights::TRANSFER) && !res_src.slot->has_rights(CapRights::WRITE)) {
                return IpcPayload(SYS_ERR_PERM);
            }
            if (!has_rights(res_src.parent_rights, CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);

            if (!cdt_move_slot(res_dest.slot, res_src.slot)) return IpcPayload(SYS_ERR_INVALID);
            return IpcPayload(0);
        }

        case CNodeOp::Mutate: {
            // payload[0] = dest_cptr, payload[1] = src_cptr, payload[2] = badge
            ResolvedSlot res_dest = resolve_dest(args.payload[0]);
            if (res_dest.error != 0) return IpcPayload(res_dest.error);
            if (!res_dest.slot || !res_dest.slot->is_null()) return IpcPayload(SYS_ERR_BUSY);
            if (!has_rights(res_dest.parent_rights, CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);

            auto res_src = resolve_src(args.payload[1]);
            if (res_src.error != 0) return IpcPayload(res_src.error);
            if (!res_src.slot || res_src.slot->is_null()) return IpcPayload(SYS_ERR_INVALID);
            if (!res_src.slot->has_rights(CapRights::TRANSFER) && !res_src.slot->has_rights(CapRights::WRITE)) {
                return IpcPayload(SYS_ERR_PERM);
            }
            if (!has_rights(res_src.parent_rights, CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);

            std::uint64_t badge = args.payload[2];
            if (badge != 0) {
                if (res_src.slot->type() == CapType::ChannelEndpoint) {
                    auto ep = TypedCap<EndpointData>::from(res_src.slot);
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
                if (auto ep = TypedCap<EndpointData>::from(res_dest.slot)) {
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
            if (!has_rights(res.parent_rights, CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);

            cdt_remove_and_reparent(res.slot);
            handleSelfDestructionIfNeeded(static_cast<Thread*>(ctx));
            return IpcPayload(0);
        }

        case CNodeOp::Revoke: {
            // payload[0] = target_cptr
            auto res = resolve_src(args.payload[0]);
            if (res.error != 0) return IpcPayload(res.error);
            if (!res.slot || res.slot->is_null()) return IpcPayload(SYS_ERR_INVALID);
            if (!res.slot->has_rights(CapRights::REVOKE)) return IpcPayload(SYS_ERR_PERM);

            cdt_revoke_subtree(res.slot);
            handleSelfDestructionIfNeeded(static_cast<Thread*>(ctx));
            return IpcPayload(0);
        }

        case CNodeOp::Swap: {
            // payload[0] = cptr_a, payload[1] = cptr_b
            auto res_a = resolve_dest(args.payload[0]);
            if (res_a.error != 0) return IpcPayload(res_a.error);
            if (!res_a.slot) return IpcPayload(SYS_ERR_INVALID);
            if (!has_rights(res_a.parent_rights, CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);

            auto res_b = resolve_dest(args.payload[1]);
            if (res_b.error != 0) return IpcPayload(res_b.error);
            if (!res_b.slot) return IpcPayload(SYS_ERR_INVALID);
            if (!has_rights(res_b.parent_rights, CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);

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
            if (!has_rights(res.parent_rights, CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);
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

IpcPayload dispatch_tcb_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::TCB) {
        return IpcPayload(SYS_ERR_INVALID_TYPE);
    }
    auto tcb_cap = TypedCap<TcbData>::from(resolved.slot);
    if (!tcb_cap || !tcb_cap->tcb) return IpcPayload(SYS_ERR_INVALID);
    auto* target_tcb = tcb_cap->tcb;
    auto* target_thread = target_tcb->getThread();
    auto* target_ctx = static_cast<ExecutionContext*>(target_thread);
    if (!target_thread) return IpcPayload(SYS_ERR_INVALID);

    auto op = static_cast<TCBOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE) op = TCBOp::Derive;
    switch (op) {
        case TCBOp::Configure: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);
            auto root_res = resolve_cslot(ctx, args.payload[0]);
            if (root_res.error != 0) return IpcPayload(root_res.error);
            if (!root_res.slot || root_res.slot->is_null()) return IpcPayload(SYS_ERR_INVALID);

            if (root_res.slot->type() != CapType::CNode) {
                return IpcPayload(SYS_ERR_INVALID_TYPE);
            }
            if (!target_ctx->root_cslot.is_null()) {
                cdt_remove_and_reparent(&target_ctx->root_cslot);
                target_ctx->root_cslot.clear_without_release();
            }
            if (!cap_copy_slot(&target_ctx->root_cslot, root_res.slot, root_res.slot->rights())) {
                return IpcPayload(SYS_ERR_INVALID);
            }

            auto vspace_res = resolve_cslot(ctx, args.payload[1]);
            if (vspace_res.error != 0) return IpcPayload(vspace_res.error);
            if (!vspace_res.slot || (vspace_res.slot->type() != CapType::VSpace && vspace_res.slot->type() != CapType::PageTable)) {
                return IpcPayload(SYS_ERR_INVALID_TYPE);
            }
            auto pt_cap = TypedCap<PageTableData>::from(vspace_res.slot);
            if (!pt_cap || !pt_cap->self_pt) return IpcPayload(SYS_ERR_INVALID);
            auto* target_vspace = static_cast<VSpace*>(pt_cap->self_pt);

            UserAddress rip{args.payload[2]};
            UserAddress rsp{args.payload[3]};
            if (!configure_execution_context(target_ctx, target_vspace, rip, rsp)) {
                return IpcPayload(SYS_ERR_INVALID);
            }
            return IpcPayload(0);
        }

        case TCBOp::Resume: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);
            target_ctx->is_blocked = false;
            target_ctx->state = ThreadState::Ready;
            if (target_thread->sched_notif && target_thread->sched_badge != 0) {
                target_thread->sched_notif->signal(target_thread->sched_badge);
                return IpcPayload(0);
            }
            if (target_ctx->baton) {
                target_ctx->baton->notify_if_runnable();
            }
            return IpcPayload(0);
        }

        case TCBOp::Suspend: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);
            target_ctx->is_blocked = true;
            target_ctx->state = ThreadState::Blocked;
            return IpcPayload(0);
        }

        case TCBOp::Exit: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);
            Thread* cur = static_cast<Thread*>(ctx);
            // Safety guard: reject exit if holding borrowed baton
            if (cur->borrowed_baton != nullptr) {
                return IpcPayload(SYS_ERR_BUSY);
            }
            if (cur->pending_server) {
                if (cur->pending_server->reply_target == cur) {
                    cur->pending_server->reply_target = nullptr;
                }
                cur->pending_server = nullptr;
            }
            if (cur->reply_target) {
                if (cur->reply_target->pending_server == cur) {
                    cur->reply_target->pending_server = nullptr;
                }
                cur->reply_target = nullptr;
            }
            if (cur->exit_notif && !cur->exit_notif->isRevoked()) {
                std::uint64_t status = args.payload[0] & 0xFFFFFFFFULL;
                cur->exit_notif->signal(cur->exit_badge | status);
            }
            dprint("User process exited.\n\r");
            exit_current_thread();
            return IpcPayload(0);
        }

        case TCBOp::Derive:
            return handle_object_derive(ctx, resolved.slot, args);

        case TCBOp::SetFaultEp: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);
            auto ep_res = resolve_cslot(ctx, args.payload[0]);
            if (ep_res.error != 0) return IpcPayload(ep_res.error);
            if (!ep_res.slot || ep_res.slot->type() != CapType::ChannelEndpoint) return IpcPayload(SYS_ERR_INVALID_TYPE);
            auto ep_cap = TypedCap<EndpointData>::from(ep_res.slot);
            if (!ep_cap || !ep_cap->endpoint) return IpcPayload(SYS_ERR_INVALID);
            target_tcb->setFaultEndpoint(ep_cap->endpoint);
            target_thread->fault_badge = ep_cap->badge;
            return IpcPayload(0);
        }

        case TCBOp::BindExitNotif: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);
            auto notif_res = resolve_cslot(ctx, args.payload[0]);
            if (notif_res.error != 0) return IpcPayload(notif_res.error);
            if (!notif_res.slot || notif_res.slot->type() != CapType::Notification) return IpcPayload(SYS_ERR_INVALID_TYPE);
            auto notif_cap = TypedCap<NotificationData>::from(notif_res.slot);
            if (!notif_cap || !notif_cap->notification) return IpcPayload(SYS_ERR_INVALID);
            target_thread->exit_notif = notif_cap->notification;
            target_thread->exit_badge = args.payload[1];
            return IpcPayload(0);
        }

        case TCBOp::BindSchedNotif: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);
            auto notif_res = resolve_cslot(ctx, args.payload[0]);
            if (notif_res.error != 0) return IpcPayload(notif_res.error);
            if (!notif_res.slot || notif_res.slot->type() != CapType::Notification) return IpcPayload(SYS_ERR_INVALID_TYPE);
            auto notif_cap = TypedCap<NotificationData>::from(notif_res.slot);
            if (!notif_cap || !notif_cap->notification) return IpcPayload(SYS_ERR_INVALID);
            target_thread->sched_notif = notif_cap->notification;
            target_thread->sched_badge = args.payload[1];
            return IpcPayload(0);
        }

        case TCBOp::SetChannelMode: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);
            auto ep_res = resolve_cslot(ctx, args.payload[0]);
            if (ep_res.error != 0) return IpcPayload(ep_res.error);
            if (!ep_res.slot || ep_res.slot->type() != CapType::ChannelEndpoint) return IpcPayload(SYS_ERR_INVALID_TYPE);
            auto ep_cap = TypedCap<EndpointData>::from(ep_res.slot);
            if (!ep_cap || !ep_cap->endpoint) return IpcPayload(SYS_ERR_INVALID);
            ep_cap->endpoint->set_mode(static_cast<ChannelMode>(args.payload[1]));
            return IpcPayload(0);
        }

        case TCBOp::BindChannelNotif: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);
            auto ep_res = resolve_cslot(ctx, args.payload[0]);
            if (ep_res.error != 0) return IpcPayload(ep_res.error);
            if (!ep_res.slot || ep_res.slot->type() != CapType::ChannelEndpoint) return IpcPayload(SYS_ERR_INVALID_TYPE);
            if (!ep_res.slot->has_rights(CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);
            auto ep_cap = TypedCap<EndpointData>::from(ep_res.slot);
            if (!ep_cap || !ep_cap->endpoint) return IpcPayload(SYS_ERR_INVALID);

            Notification* notif = nullptr;
            if (args.payload[1] != 0 && args.payload[1] != INVALID_CAP_ID) {
                auto notif_res = resolve_cslot(ctx, args.payload[1]);
                if (notif_res.error != 0) return IpcPayload(notif_res.error);
                if (!notif_res.slot || notif_res.slot->type() != CapType::Notification) return IpcPayload(SYS_ERR_INVALID_TYPE);
                if (!notif_res.slot->has_rights(CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);
                auto notif_cap = TypedCap<NotificationData>::from(notif_res.slot);
                if (!notif_cap || !notif_cap->notification) return IpcPayload(SYS_ERR_INVALID);
                notif = notif_cap->notification;
            }
            ep_cap->endpoint->bind_notification(notif, args.payload[2]);
            return IpcPayload(0);
        }

        case TCBOp::SetIpcWindows: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);
            if (args.flags & TCB_SET_SEND_WINDOW) {
                target_thread->send_cnode_cptr = args.payload[0];
            }
            if (args.flags & TCB_SET_RECV_WINDOW) {
                target_thread->recv_cnode_cptr = args.payload[1];
            }
            return IpcPayload(0);
        }

        case TCBOp::CancelIPC: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);
            if (!target_thread->cancel_ipc()) return IpcPayload(SYS_ERR_INVALID_STATE);
            return IpcPayload(0);
        }

        case TCBOp::GetCPUTime: {
            if (!resolved.slot->has_rights(CapRights::READ)) return IpcPayload(SYS_ERR_PERM);
            std::uintptr_t out_addr = args.payload[0];
            if (!is_user_buffer(out_addr, sizeof(std::uint64_t))) return IpcPayload(SYS_ERR_INVALID);
            std::uint64_t cycles = target_ctx->total_cpu_cycles;
            utils::memcpy(reinterpret_cast<void*>(out_addr), &cycles, sizeof(std::uint64_t));
            return IpcPayload(0);
        }

        case TCBOp::BindBaton: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);
            Thread* cur_t = ctx ? static_cast<Thread*>(ctx) : nullptr;
            if (cur_t && cur_t->is_irq_handling()) {
                return IpcPayload(static_cast<std::uint64_t>(SYS_ERR_INVALID_STATE));
            }
            std::uint64_t baton_cptr = args.payload[0];
            if (baton_cptr == INVALID_CAP_ID || baton_cptr == 0) {
                Baton* old_b = target_thread->own_baton ? target_thread->own_baton : target_thread->baton;
                if (target_thread->own_baton) {
                    target_thread->own_baton->thread = nullptr;
                    target_thread->own_baton->is_active = false;
                    target_thread->own_baton = nullptr;
                }
                target_thread->baton = target_thread->get_active_baton();
                if (old_b && (target_thread->state == ThreadState::BlockedOnCall ||
                              target_thread->state == ThreadState::BlockedOnReply)) {
                    target_thread->cancel_ipc();
                    target_thread->state = ThreadState::Blocked;
                    target_thread->is_blocked = true;
                }
                if (target_ctx == ctx) {
                    ctx->state = ThreadState::Blocked;
                    ctx->is_blocked = true;
                    std::uint64_t now = oz::x86_64::rdtsc();
                    if (old_b && !old_b->is_infinite) {
                        std::uint64_t slice = (now >= ctx->last_switched_in) ? (now - ctx->last_switched_in) : 0;
                        std::uint64_t tsc_per_us = oz::x86_64::getTSCTicksPerUs();
                        std::uint64_t consumed_us = slice / (tsc_per_us ? tsc_per_us : 1);
                        if (old_b->remaining > consumed_us) {
                            old_b->remaining -= consumed_us;
                        } else {
                            old_b->remaining = 0;
                        }
                        cartesianPushDown(old_b);
                    }
                    Kernel::instance().getScheduler().yieldToSchedulerOrphaned(static_cast<Thread*>(ctx), old_b, now);
                }
                return IpcPayload(0);
            }

            auto baton_res = resolve_cslot(ctx, baton_cptr);
            if (baton_res.error != 0) return IpcPayload(baton_res.error);
            if (!baton_res.slot || baton_res.slot->type() != CapType::Baton) return IpcPayload(SYS_ERR_INVALID_TYPE);
            if (!baton_res.slot->has_rights(CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);

            auto baton_cap = TypedCap<BatonData>::from(baton_res.slot);
            if (!baton_cap || !baton_cap->baton) return IpcPayload(SYS_ERR_INVALID);
            Baton* new_baton = baton_cap->baton;
            if (new_baton->is_irq_baton) {
                return IpcPayload(static_cast<std::uint64_t>(SYS_ERR_INVALID));
            }

            ExecutionContext* current = ctx;
            bool current_held_baton = (current && current->baton == new_baton && new_baton->is_active);

            if (new_baton->thread && new_baton->thread != target_ctx) {
                Thread* prev_t = static_cast<Thread*>(new_baton->thread);
                if (prev_t->own_baton == new_baton) prev_t->own_baton = nullptr;
                if (prev_t->borrowed_baton == new_baton) prev_t->borrowed_baton = nullptr;
                prev_t->baton = prev_t->get_active_baton();
            }

            Thread* t = static_cast<Thread*>(target_ctx);
            if (t->own_baton && t->own_baton != new_baton) {
                t->own_baton->thread = nullptr;
                t->own_baton->is_active = false;
            }
            t->own_baton = new_baton;
            new_baton->thread = t;
            t->baton = t->get_active_baton();
            if (t->state == ThreadState::BlockedOnRecv ||
                t->state == ThreadState::BlockedOnCall || t->state == ThreadState::BlockedOnReply) {
                t->cancel_ipc();
            }
            target_ctx->state = ThreadState::Ready;
            target_ctx->is_blocked = false;
            new_baton->notify_if_runnable();

            // Rebind-and-Switch: current held this baton and rebound it to another context
            if (current_held_baton && current != target_ctx) {
                Thread* cur_thread = static_cast<Thread*>(current);
                if (cur_thread->own_baton == new_baton) cur_thread->own_baton = nullptr;
                cur_thread->baton = cur_thread->get_active_baton();
                current->is_blocked = true;
                current->state = ThreadState::Blocked;
                std::uint64_t now = oz::x86_64::rdtsc();
                Kernel::instance().getScheduler().performContextSwitch(current, target_ctx, now);
            }

            return IpcPayload(0);
        }

        case TCBOp::GetId: {
            if (!resolved.slot->has_rights(CapRights::READ)) return IpcPayload(SYS_ERR_PERM);
            std::uintptr_t out_addr = args.payload[0];
            if (!is_user_buffer(out_addr, sizeof(std::uint64_t))) return IpcPayload(SYS_ERR_INVALID);
            if (out_addr % alignof(std::uint64_t) != 0) return IpcPayload(SYS_ERR_INVALID);
            std::uint64_t id = target_ctx->id;
            utils::memcpy(reinterpret_cast<void*>(out_addr), &id, sizeof(std::uint64_t));
            return IpcPayload(0);
        }

        case TCBOp::Yield: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);
            Thread* current = static_cast<Thread*>(ctx);
            if (!current) return IpcPayload(static_cast<std::uint64_t>(SYS_ERR_INVALID));
            if (current->is_irq_handling()) {
                return IpcPayload(static_cast<std::uint64_t>(SYS_ERR_INVALID_STATE));
            }

            Baton* b = current->get_active_baton();
            ExecutionContext* caller = nullptr;
            Baton* caller_b = nullptr;
            if (b) {
                caller = b->caller_context;
                caller_b = b->caller_baton;
                if (!caller && caller_b) {
                    caller = caller_b->thread;
                }
            }

            if (!caller || caller == current) {
                return IpcPayload(0);
            }

            std::uint64_t now = oz::x86_64::rdtsc();
            std::uint64_t slice = (now >= current->last_switched_in) ? (now - current->last_switched_in) : 0;
            std::uint64_t tsc_per_us = oz::x86_64::getTSCTicksPerUs();
            std::uint64_t consumed_us = slice / (tsc_per_us ? tsc_per_us : 1);
            auto& sched = Kernel::instance().getScheduler();
            if (b && !b->is_infinite) {
                if (b->remaining > consumed_us) {
                    b->remaining -= consumed_us;
                } else {
                    b->remaining = 0;
                }
                cartesianPopLeaf(sched.cartesian_root, b);
                b->state = BatonState::BLOCKED;
                b->is_active = false;
            }

            current->last_consumed_cycles = slice;
            current->total_cpu_cycles += slice;
            current->last_switched_in = 0;
            current->sched_reason = SchedReason::YIELD;

            if (b) {
                b->caller_baton = nullptr;
                if (caller_b) {
                    caller_b->callee_baton = nullptr;
                    caller_b->state = BatonState::RUNNING;
                    cartesianPushDown(caller_b);
                    sched.running_baton = caller_b;
                }
                b->caller_context = nullptr;
            }

            caller->sched_reason = SchedReason::YIELD;
            if (sched.cartesian_root && !sched.cartesian_root->is_infinite) {
                oz::x86_64::setLAPICOneShot(sched.cartesian_root->get_effective_remaining(), oz::x86_64::APIC_TIMER_VECTOR);
            } else {
                oz::x86_64::stopLAPICTimer();
            }
            sched.performContextSwitch(current, caller, now);
            return IpcPayload(0);
        }

        default:
            return IpcPayload(SYS_ERR_INVALID);
    }
}

IpcPayload dispatch_notif_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::Notification) {
        return IpcPayload(SYS_ERR_INVALID_TYPE);
    }
    auto notif_cap = TypedCap<NotificationData>::from(resolved.slot);
    if (!notif_cap || !notif_cap->notification) return IpcPayload(SYS_ERR_INVALID);
    auto* notif = notif_cap->notification;

    auto op = static_cast<NotifOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE) op = NotifOp::Derive;
    switch (op) {
        case NotifOp::Derive:
            return handle_object_derive(ctx, resolved.slot, args);

        case NotifOp::Signal: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);
            notif->signal(args.payload[0]);
            return IpcPayload(0);
        }

        case NotifOp::Wait: {
            if (!resolved.slot->has_rights(CapRights::READ)) return IpcPayload(SYS_ERR_PERM);

            Thread* current = static_cast<Thread*>(ctx);
            if (current && current->is_irq_handling()) {
                return IpcPayload(static_cast<std::uint64_t>(SYS_ERR_INVALID_STATE));
            }

            while (true) {
                if (notif->has_signals()) {
                    current->is_blocked = false;
                    std::uint64_t badge = notif->get_and_clear_value();
                    return IpcPayload(0, badge); // rax = 0 (Success), rdx = badge
                }

                current->state = ThreadState::Blocked;
                current->is_blocked = true;
                notif->add_waiter(current);
                Kernel::instance().getScheduler().yieldToSchedulerBlocked(current, oz::x86_64::rdtsc());
            }
        }

        case NotifOp::Poll: {
            if (!resolved.slot->has_rights(CapRights::READ)) return IpcPayload(SYS_ERR_PERM);
            if (!notif->has_signals()) {
                return IpcPayload(static_cast<std::uint64_t>(SYS_ERR_WOULDBLOCK));
            }
            std::uint64_t badge = notif->get_and_clear_value();
            return IpcPayload(0, badge); // rax = 0 (Success), rdx = badge
        }

        case NotifOp::BindParent: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);
            auto parent_res = resolve_cslot(ctx, args.payload[0]);
            if (parent_res.error != 0) return IpcPayload(parent_res.error);
            if (!parent_res.slot || parent_res.slot->type() != CapType::Notification) {
                return IpcPayload(SYS_ERR_INVALID_TYPE);
            }
            auto parent_notif_cap = TypedCap<NotificationData>::from(parent_res.slot);
            if (!parent_notif_cap || !parent_notif_cap->notification) {
                return IpcPayload(SYS_ERR_INVALID);
            }
            auto* parent_notif = parent_notif_cap->notification;
            int res = notif->bind_parent(parent_notif, args.payload[1]);
            return IpcPayload(res);
        }

        case NotifOp::UnbindParent: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);
            notif->unbind_parent();
            return IpcPayload(0);
        }

        default:
            return IpcPayload(SYS_ERR_INVALID);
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
            if (!has_rights(target_res.parent_rights, CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);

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
                type != ObjectType::ChannelEndpoint &&
                type != ObjectType::Notification &&
                type != ObjectType::Baton &&
                type != ObjectType::CNode) {
                return IpcPayload(SYS_ERR_INVALID);
            }

            if (type == ObjectType::ChannelEndpoint && (count % 2) != 0) {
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
            } else if (type == ObjectType::ChannelEndpoint) {
                for (std::size_t i = 0; i < count; i += 2) {
                    ChannelEndpoint* end0 = untyped_allocate_object<ChannelEndpoint>(ut_slot, true);
                    ChannelEndpoint* end1 = untyped_allocate_object<ChannelEndpoint>(ut_slot, true);
                    end0->set_peer(end1);
                    end1->set_peer(end0);
                    Capability* s0 = get_target_slot(i);
                    Capability* s1 = get_target_slot(i + 1);
                    init_endpoint_slot(s0, end0, CapRights::ALL);
                    init_endpoint_slot(s1, end1, CapRights::ALL);
                    cdt_insert_child(ut_slot, s0);
                    cdt_insert_child(ut_slot, s1);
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

        case UntypedOp::CreateChannel: {
            std::uint64_t target_cs0_id = args.payload[0] >> 32;
            std::uint32_t slot0 = static_cast<std::uint32_t>(args.payload[0] & 0xFFFFFFFF);
            std::uint64_t target_cs1_id = args.payload[1] >> 32;
            std::uint32_t slot1 = static_cast<std::uint32_t>(args.payload[1] & 0xFFFFFFFF);
            std::uint64_t modes_raw = args.payload[2];

            if (ut_cap->is_device != 0) return IpcPayload(SYS_ERR_INVALID);

            CNode* cnode0 = resolve_target_cnode(ctx, target_cs0_id);
            if (!cnode0) return IpcPayload(SYS_ERR_PERM);
            CNode* cnode1 = resolve_target_cnode(ctx, target_cs1_id);
            if (!cnode1) return IpcPayload(SYS_ERR_PERM);

            if (slot0 >= cnode0->slot_count() || slot1 >= cnode1->slot_count()) {
                return IpcPayload(SYS_ERR_INVALID);
            }
            if (cnode0 == cnode1 && slot0 == slot1) {
                return IpcPayload(SYS_ERR_INVALID);
            }

            Capability* s0 = cnode0->getSlot(slot0);
            Capability* s1 = cnode1->getSlot(slot1);
            if (!s0 || !s0->is_null() || !s1 || !s1->is_null()) {
                return IpcPayload(SYS_ERR_BUSY);
            }

            ChannelMode mode0 = static_cast<ChannelMode>(modes_raw & 0xFFFFFFFF);
            ChannelMode mode1 = static_cast<ChannelMode>(modes_raw >> 32);
            if (!is_valid_channel_pair(mode0, mode1)) {
                return IpcPayload(SYS_ERR_INVALID);
            }

            if (!untyped_can_allocate_bulk(ut_slot, ObjectType::ChannelEndpoint, 0, 2)) {
                return IpcPayload(SYS_ERR_NO_MEMORY);
            }

            std::size_t saved_watermark = ut_cap->watermark;
            ChannelEndpoint* end0 = untyped_allocate_object<ChannelEndpoint>(ut_slot, true);
            ChannelEndpoint* end1 = end0 ? untyped_allocate_object<ChannelEndpoint>(ut_slot, true) : nullptr;
            if (!end0 || !end1) {
                if (end0) end0->destroy();
                if (end1) end1->destroy();
                ut_cap->watermark = saved_watermark;
                return IpcPayload(SYS_ERR_NO_MEMORY);
            }

            end0->set_peer(end1);
            end1->set_peer(end0);
            end0->set_mode(mode0);
            end1->set_mode(mode1);

            init_endpoint_slot(s0, end0, CapRights::ALL);
            init_endpoint_slot(s1, end1, CapRights::ALL);

            cdt_insert_child(ut_slot, s0);
            cdt_insert_child(ut_slot, s1);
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
            baton->state = BatonState::READY;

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
                    if (auto ep_cap = TypedCap<EndpointData>::from(target_res.slot)) {
                        handler.setNotificationEndpoint(ep_cap->endpoint);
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
            handleSelfDestructionIfNeeded(static_cast<Thread*>(ctx));
            return IpcPayload(0);
        }

        default:
            return IpcPayload(SYS_ERR_INVALID);
    }
}

IpcPayload dispatch_baton_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::Baton) {
        return IpcPayload(SYS_ERR_INVALID_TYPE);
    }
    auto baton_cap = TypedCap<BatonData>::from(resolved.slot);
    if (!baton_cap || !baton_cap->baton) return IpcPayload(SYS_ERR_INVALID);

    auto op = static_cast<BatonOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE) op = BatonOp::Derive;
    switch (op) {
        case BatonOp::Derive:
            return handle_object_derive(ctx, resolved.slot, args);

        case BatonOp::Switch:
            return sys_baton_switch_handler(resolved.slot, args.payload[0]);

        case BatonOp::Inject:
            return sys_baton_inject_handler(resolved.slot, args.payload[0]);

        case BatonOp::SetBudget:
            return sys_baton_set_budget_handler(resolved.slot, args.payload[0]);

        case BatonOp::BindNotif:
            return sys_baton_bind_notification_handler(ctx, resolved.slot, args.payload[0], args.payload[1]);

        default:
            return IpcPayload(SYS_ERR_INVALID);
    }
}

IpcPayload dispatch_irq_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::IRQHandler) {
        return IpcPayload(SYS_ERR_INVALID_TYPE);
    }
    auto irq_cap = TypedCap<IRQHandlerData>::from(resolved.slot);
    if (!irq_cap) return IpcPayload(SYS_ERR_INVALID_TYPE);
    std::uint8_t vector = static_cast<std::uint8_t>(irq_cap->vector);
    IRQHandler& handler = irq_cap->handler ? *irq_cap->handler : oz::g_irq_handlers[vector];

    auto op = static_cast<IRQOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE) op = IRQOp::Derive;
    switch (op) {
        case IRQOp::Derive:
            return handle_object_derive(ctx, resolved.slot, args);

        case IRQOp::SetNotification: {
            if (!resolved.slot->has_rights(CapRights::BIND)) return IpcPayload(SYS_ERR_PERM);
            Notification* notif = nullptr;
            if (args.payload[0] != 0 && args.payload[0] != INVALID_CAP_ID) {
                auto notif_res = resolve_cslot(ctx, args.payload[0]);
                if (notif_res.error != 0) return IpcPayload(notif_res.error);
                if (!notif_res.slot || notif_res.slot->type() != CapType::Notification) {
                    return IpcPayload(SYS_ERR_INVALID_TYPE);
                }
                if (auto notif_cap = TypedCap<NotificationData>::from(notif_res.slot)) {
                    notif = notif_cap->notification;
                }
            }
            handler.setNotification(notif, args.payload[1]);
            return IpcPayload(0);
        }

        case IRQOp::Ack: {
            if (!resolved.slot->has_rights(CapRights::ACK_WAIT)) return IpcPayload(SYS_ERR_PERM);
            handler.acknowledge();
            return IpcPayload(0);
        }

        case IRQOp::Wait: {
            if (!resolved.slot->has_rights(CapRights::ACK_WAIT)) return IpcPayload(SYS_ERR_PERM);
            Thread* current = static_cast<Thread*>(ctx);
            if (!current) return IpcPayload(SYS_ERR_INVALID);

            auto baton_res = resolve_cslot(ctx, args.payload[0]);
            if (baton_res.error != 0) return IpcPayload(baton_res.error);
            if (!baton_res.slot || baton_res.slot->type() != CapType::Baton || !baton_res.slot->has_rights(CapRights::USE)) {
                return IpcPayload(SYS_ERR_INVALID);
            }
            auto baton_cap = TypedCap<BatonData>::from(baton_res.slot);
            if (!baton_cap || !baton_cap->baton) return IpcPayload(SYS_ERR_INVALID);
            Baton* next_irq_baton = baton_cap->baton;

            if (!next_irq_baton->is_irq_baton) {
                return IpcPayload(SYS_ERR_INVALID_TYPE);
            }
            if (next_irq_baton->thread && next_irq_baton->thread != current) {
                return IpcPayload(SYS_ERR_BUSY);
            }
            if (handler.handler_thread && handler.handler_thread != current) {
                return IpcPayload(SYS_ERR_BUSY);
            }

            bool was_handling_irq = false;
            Baton* prev_borrowed = current->borrowed_baton;

            if (prev_borrowed) {
                if (!prev_borrowed->is_irq_baton) {
                    return IpcPayload(SYS_ERR_INVALID_STATE);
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
                prev_borrowed->state = BatonState::READY;
                if (prev_borrowed->bound_irq_handler == &handler) {
                    prev_borrowed->bound_irq_handler = nullptr;
                }
                current->borrowed_baton = nullptr;
                current->baton = current->get_active_baton();
                was_handling_irq = true;
            }

            if (was_handling_irq && handler.hasPending()) {
                handler.clearPending();
                if (next_irq_baton->remaining == 0) {
                    Kernel::instance().getScheduler().perform_irq_timeout_unwind(current);
                    return IpcPayload(0);
                } else {
                    handler.mask();

                    current->borrowed_baton = next_irq_baton;
                    current->baton = current->get_active_baton();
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

                    return IpcPayload(0);
                }
            }

            handler.assigned_irq_baton = next_irq_baton;
            next_irq_baton->bound_irq_handler = &handler;
            handler.handler_thread = current;
            current->bound_irq_handler = &handler;

            current->is_blocked = true;
            current->state = ThreadState::Blocked;
            handler.acknowledge();

            std::uint64_t now = oz::x86_64::rdtsc();

            if (!was_handling_irq) {
                Kernel::instance().getScheduler().yieldToSchedulerBlocked(current, now);
            } else {
                ExecutionContext* interrupted = current->saved_frame.interrupted_context;
                std::uint32_t rem_ticks = current->saved_frame.lapic_remaining_ticks;
                std::uint64_t entry_tsc = current->saved_frame.entry_tsc;
                current->saved_frame.clear();

                if (g_current_irq_thread == current) {
                    g_current_irq_thread = current->next_nested_irq;
                    current->next_nested_irq = nullptr;
                }

                if (interrupted) {
                    Thread* int_t = static_cast<Thread*>(interrupted);
                    if (!int_t->is_irq_handling()) {
                        std::uint64_t irq_duration = now - entry_tsc;
                        interrupted->last_switched_in += irq_duration;
                    }
                }

                if (rem_ticks > 0) {
                    oz::x86_64::setLAPICRemainingTicks(rem_ticks, oz::x86_64::APIC_TIMER_VECTOR);
                } else if (interrupted) {
                    Thread* int_t = static_cast<Thread*>(interrupted);
                    if (int_t->get_active_baton() && !int_t->get_active_baton()->is_infinite) {
                        oz::x86_64::setLAPICRemainingTicks(1, oz::x86_64::APIC_TIMER_VECTOR);
                    }
                }

                if (interrupted) {
                    Kernel::instance().getScheduler().performIRQResume(interrupted, now);
                }
            }

            return IpcPayload(0);
        }

        default:
            return IpcPayload(SYS_ERR_INVALID);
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
            return resolve_cslot(thread->root_cslot, static_cast<std::uint64_t>(cptr30));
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
        CapRights parent_rights = window_res.parent_cnode ? window_res.parent_rights : CapRights::ALL;
        return {window_res.parent_cnode, window_res.slot, parent_rights, 0};
    }

    if (window_res.slot->type() != CapType::CNode) {
        return {nullptr, nullptr, CapRights::NONE, SYS_ERR_LOOKUP_NOT_CNODE};
    }

    if (!window_res.slot->has_rights(CapRights::READ)) {
        return {nullptr, nullptr, CapRights::NONE, SYS_ERR_PERM};
    }

    return resolve_cslot(*window_res.slot, static_cast<std::uint64_t>(cptr30));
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
    bool sender_has_grant_override = false)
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

        if (!has_rights(src_res.parent_rights, CapRights::WRITE)) {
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
                           has_rights(dest_res.parent_rights, CapRights::WRITE) &&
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
                        dummy_ep.set_type(CapType::ChannelEndpoint);
                        dummy_ep.set_rights(CapRights::GRANT_REPLY);
                        ep_slot = &dummy_ep;
                    } else if (sender_has_grant_override) {
                        dummy_ep.clear_without_release();
                        dummy_ep.set_type(CapType::ChannelEndpoint);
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
            cdt_remove_and_reparent(src_res.slot);
            cap_transferred = false;
        }
    }

    out_payload = in_payload;
    return IpcPayload(0);
}

static std::uint64_t handle_reply_recv_internal(
    Syscall sys_type,
    std::uint64_t rdi, std::uint64_t rsi, std::uint64_t rdx,
    std::uint64_t r10, std::uint64_t r8,  std::uint64_t r9,
    std::uint64_t raw_rax)
{
    Thread* cur = get_current_thread();
    if (!cur) return static_cast<std::uint64_t>(SYS_ERR_INVALID);

    Baton* cur_baton = cur->get_active_baton();
    if (!cur_baton) {
        dprint("[KERNEL PANIC] Invariant violation: sys_ipc invoked without active baton!\n\r");
        while (true) { __asm__ volatile("cli; hlt"); }
    }

    cur->ipc_cancelled = false;
    cur->ipc_error = 0;
    cur->saved_rax = 0;

    std::uint32_t send_cptr30 = get_send_cptr(raw_rax);
    std::uint32_t recv_cptr30 = get_recv_cptr(raw_rax);
    bool nonblock = is_nonblock(raw_rax);

    IpcPayload in_payload{rsi, rdx, r10, r8, r9};

    enum class NextAction {
        NONE,
        DIRECT_SWITCH_CLIENT,
        YIELD_TO_SCHEDULER_BLOCKED,
        YIELD_TO_SCHEDULER_ORPHANED,
        CONTINUE_SELF
    };
    NextAction action = NextAction::NONE;
    Thread* client_to_switch = nullptr;
    Baton* orphaned_b = nullptr;

    // Phase 1: Reply Phase (ReplyRecv or Reply)
    if (sys_type == Syscall::ReplyRecv || sys_type == Syscall::Reply) {
        Thread* client = cur->reply_target;
        Baton* b_baton = cur->borrowed_baton;

        if (sys_type == Syscall::Reply && client == nullptr) {
            return static_cast<std::uint64_t>(SYS_ERR_INVALID);
        }

        if (client != nullptr && b_baton == nullptr) {
            dprint("[KERNEL PANIC] Invariant violation: reply_target != nullptr but borrowed_baton == nullptr!\n\r");
            while (true) { __asm__ volatile("cli; hlt"); }
        }

        if (client == nullptr && b_baton != nullptr) {
            orphaned_b = b_baton;
            cur->borrowed_baton = nullptr;
            cur->baton = cur->get_active_baton();
            action = NextAction::YIELD_TO_SCHEDULER_ORPHANED;
        } else if (client != nullptr && b_baton != nullptr) {
            std::uint32_t client_recv_cptr30 = get_recv_cptr(client->saved_rax);
            IpcPayload out_payload{};
            bool cap_transferred = false;
            auto res = perform_hybrid_cap_and_data_transfer(
                cur, client, nullptr, true, send_cptr30, client_recv_cptr30,
                in_payload, out_payload, cap_transferred
            );
            if (res.data[0] != 0) {
                client->saved_rax = res.data[0];
                client->ipc_error = res.data[0];
                client->saved_rdi = 0;
                if (client->syscall_frame) {
                    client->syscall_frame->rdi = 0;
                }
                cur->borrowed_baton = nullptr;
                cur->reply_target = nullptr;
                cur->baton = cur->get_active_baton();

                client->pending_server = nullptr;
                if (client->reply_target != nullptr) {
                    client->borrowed_baton = b_baton;
                } else {
                    client->own_baton = b_baton;
                }
                client->baton = client->get_active_baton();
                b_baton->thread = client;
                b_baton->is_active = true;
                client->state = ThreadState::Ready;
                client->is_blocked = false;
                unblock_thread(client);
                return res.data[0];
            }

            client->ipc_data[0] = out_payload.data[0];
            client->ipc_data[1] = out_payload.data[1];
            client->ipc_data[2] = out_payload.data[2];
            client->ipc_data[3] = out_payload.data[3];
            client->ipc_data[4] = out_payload.data[4];
            client->saved_rax = cap_transferred ? IPC_FLAG_ATTACH_CAP : (client->ipc_error ? client->ipc_error : 0);
            client->saved_rdi = 0;
            if (client->syscall_frame) {
                client->syscall_frame->rdi = 0;
                client->syscall_frame->rsi = out_payload.data[0];
                client->syscall_frame->rdx = out_payload.data[1];
                client->syscall_frame->r10 = out_payload.data[2];
                client->syscall_frame->r8  = out_payload.data[3];
                client->syscall_frame->r9  = out_payload.data[4];
            }

            cur->borrowed_baton = nullptr;
            cur->reply_target = nullptr;
            cur->baton = cur->get_active_baton();

            client->pending_server = nullptr;
            if (client->reply_target != nullptr) {
                client->borrowed_baton = b_baton;
            } else {
                client->own_baton = b_baton;
            }
            client->baton = client->get_active_baton();
            b_baton->thread = client;
            b_baton->is_active = true;
            client->state = ThreadState::Ready;
            client->is_blocked = false;
            unblock_thread(client);
            client_to_switch = client;
            action = NextAction::DIRECT_SWITCH_CLIENT;
        }
    }

    // Phase 2: Recv Phase (ReplyRecv or Recv)
    bool recv_nonblock_wouldblock = false;
    if (sys_type == Syscall::ReplyRecv || sys_type == Syscall::Recv) {
        ResolvedSlot ep_res = resolve_cslot(cur, rdi);
        if (ep_res.error != 0) {
            if (client_to_switch && cur->own_baton == nullptr) {
                Kernel::instance().getScheduler().performContextSwitch(cur, client_to_switch, oz::x86_64::rdtsc());
            }
            return static_cast<std::uint64_t>(ep_res.error);
        }
        if (!ep_res.slot || ep_res.slot->type() != CapType::ChannelEndpoint || !ep_res.slot->has_rights(CapRights::READ)) {
            if (client_to_switch && cur->own_baton == nullptr) {
                Kernel::instance().getScheduler().performContextSwitch(cur, client_to_switch, oz::x86_64::rdtsc());
            }
            return static_cast<std::uint64_t>(SYS_ERR_PERM);
        }

        auto ep_cap = TypedCap<EndpointData>::from(ep_res.slot);
        if (!ep_cap || !ep_cap->endpoint || ep_cap->endpoint->is_peer_closed()) {
            if (client_to_switch && cur->own_baton == nullptr) {
                Kernel::instance().getScheduler().performContextSwitch(cur, client_to_switch, oz::x86_64::rdtsc());
            }
            return static_cast<std::uint64_t>(SYS_ERR_INVALID);
        }
        ChannelEndpoint* ep = ep_cap->endpoint;
        ChannelEndpoint* peer = ep->get_peer();

        Thread* sender = peer ? peer->pop_call_waiter() : nullptr;
        while (sender != nullptr) {
            std::uint32_t sender_send_cptr30 = get_send_cptr(sender->saved_rax);
            IpcPayload s_in_payload{sender->ipc_data[0], sender->ipc_data[1], sender->ipc_data[2], sender->ipc_data[3], sender->ipc_data[4]};
            IpcPayload s_out_payload{};
            bool cap_transferred = false;
            auto res = perform_hybrid_cap_and_data_transfer(
                sender, cur, nullptr, false, sender_send_cptr30, recv_cptr30,
                s_in_payload, s_out_payload, cap_transferred, sender->ipc_has_grant
            );
            if (res.data[0] != 0) {
                sender->ipc_error = static_cast<int>(res.data[0]);
                sender->saved_rax = res.data[0];
                sender->state = ThreadState::Ready;
                sender->is_blocked = false;
                unblock_thread(sender);

                sender = peer ? peer->pop_call_waiter() : nullptr;
                continue;
            }

            cur->ipc_data[0] = s_out_payload.data[0];
            cur->ipc_data[1] = s_out_payload.data[1];
            cur->ipc_data[2] = s_out_payload.data[2];
            cur->ipc_data[3] = s_out_payload.data[3];
            cur->ipc_data[4] = s_out_payload.data[4];
            cur->saved_rax = cap_transferred ? IPC_FLAG_ATTACH_CAP : 0;
            cur->saved_rdi = sender->ipc_badge;
            if (cur->syscall_frame) {
                cur->syscall_frame->rdi = cur->saved_rdi;
                cur->syscall_frame->rsi = s_out_payload.data[0];
                cur->syscall_frame->rdx = s_out_payload.data[1];
                cur->syscall_frame->r10 = s_out_payload.data[2];
                cur->syscall_frame->r8  = s_out_payload.data[3];
                cur->syscall_frame->r9  = s_out_payload.data[4];
            }

            Baton* sender_baton = sender->get_active_baton();
            cur->borrowed_baton = sender_baton;
            cur->reply_target = sender;
            sender->pending_server = cur;
            if (sender_baton) {
                sender_baton->thread = cur;
                sender_baton->is_active = true;
            }
            if (sender->borrowed_baton == sender_baton) {
                sender->borrowed_baton = nullptr;
            }
            sender->baton = sender->get_active_baton();
            sender->state = ThreadState::BlockedOnCall;
            sender->is_blocked = true;

            cur->baton = cur->get_active_baton();
            cur->state = ThreadState::Ready;
            cur->is_blocked = false;
            if (sender_baton) {
                sender_baton->notify_if_runnable();
            }

            if (peer->has_call_waiters() && ep->get_bound_notification()) {
                ep->get_bound_notification()->signal(ep->get_bound_badge());
            }

            if (action == NextAction::NONE) {
                action = NextAction::YIELD_TO_SCHEDULER_BLOCKED;
            }
            break;
        }

        if (!sender) {
            // No sender waiting
            bool is_nonblk = nonblock;
            if (is_nonblk) {
                recv_nonblock_wouldblock = true;
                cur->state = ThreadState::Ready;
                cur->is_blocked = false;
                if (cur->own_baton && cur->own_baton->bound_notif && cur->own_baton->bound_badge != 0) {
                    cur->own_baton->bound_notif->signal(cur->own_baton->bound_badge);
                }
                if (action == NextAction::NONE) {
                    action = NextAction::CONTINUE_SELF;
                }
            } else {
                cur->state = ThreadState::BlockedOnRecv;
                cur->is_blocked = true;
                cur->blocking_ep = ep;
                cur->saved_rax = raw_rax;
                ep->add_recv_waiter(cur);
                if (action == NextAction::NONE) {
                    action = NextAction::YIELD_TO_SCHEDULER_BLOCKED;
                }
            }
        }
    } else {
        // Reply only
        if (action == NextAction::NONE) {
            action = NextAction::CONTINUE_SELF;
        }
    }

    // Phase 3: Switch / Return
    std::uint64_t now = oz::x86_64::rdtsc();
    switch (action) {
        case NextAction::CONTINUE_SELF:
            return recv_nonblock_wouldblock ? static_cast<std::uint64_t>(SYS_ERR_WOULDBLOCK)
                                            : cur->saved_rax;

        case NextAction::DIRECT_SWITCH_CLIENT: {
            if (client_to_switch) {
                Kernel::instance().getScheduler().performContextSwitch(cur, client_to_switch, now);
            }
            if (cur->state != ThreadState::BlockedOnRecv) {
                cur->blocking_ep = nullptr;
            }
            if (sys_type != Syscall::Reply) {
                if (cur->syscall_frame) {
                    cur->syscall_frame->rdi = cur->saved_rdi;
                    cur->syscall_frame->rsi = cur->ipc_data[0];
                    cur->syscall_frame->rdx = cur->ipc_data[1];
                    cur->syscall_frame->r10 = cur->ipc_data[2];
                    cur->syscall_frame->r8  = cur->ipc_data[3];
                    cur->syscall_frame->r9  = cur->ipc_data[4];
                }
            }
            if (cur->ipc_error != 0) {
                int err = cur->ipc_error;
                cur->ipc_error = 0;
                return static_cast<std::uint64_t>(err);
            }
            if (cur->ipc_cancelled) {
                cur->ipc_cancelled = false;
                return static_cast<std::uint64_t>(SYS_ERR_CANCELLED);
            }
            if (recv_nonblock_wouldblock) {
                return static_cast<std::uint64_t>(SYS_ERR_WOULDBLOCK);
            }
            return cur->saved_rax;
        }

        case NextAction::YIELD_TO_SCHEDULER_BLOCKED: {
            Baton* b = cur->own_baton ? cur->own_baton : cur->baton;
            if (b && !b->is_infinite) {
                std::uint64_t slice = (now >= cur->last_switched_in) ? (now - cur->last_switched_in) : 0;
                std::uint64_t tsc_per_us = oz::x86_64::getTSCTicksPerUs();
                std::uint64_t consumed_us = slice / (tsc_per_us ? tsc_per_us : 1);
                if (b->remaining > consumed_us) b->remaining -= consumed_us;
                else b->remaining = 0;
                cartesianPushDown(b);
            }
            cur->sched_reason = SchedReason::BLOCKED;
            Kernel::instance().getScheduler().yieldToSchedulerBlocked(static_cast<Thread*>(cur), now, b);

            cur->blocking_ep = nullptr;
            if (cur->syscall_frame) {
                cur->syscall_frame->rdi = cur->saved_rdi;
                cur->syscall_frame->rsi = cur->ipc_data[0];
                cur->syscall_frame->rdx = cur->ipc_data[1];
                cur->syscall_frame->r10 = cur->ipc_data[2];
                cur->syscall_frame->r8  = cur->ipc_data[3];
                cur->syscall_frame->r9  = cur->ipc_data[4];
            }
            if (cur->ipc_error != 0) {
                int err = cur->ipc_error;
                cur->ipc_error = 0;
                return static_cast<std::uint64_t>(err);
            }
            if (cur->ipc_cancelled) {
                cur->ipc_cancelled = false;
                return static_cast<std::uint64_t>(SYS_ERR_CANCELLED);
            }
            return cur->saved_rax;
        }

        case NextAction::YIELD_TO_SCHEDULER_ORPHANED: {
            if (orphaned_b && !orphaned_b->is_infinite) {
                std::uint64_t slice = (now >= cur->last_switched_in) ? (now - cur->last_switched_in) : 0;
                std::uint64_t tsc_per_us = oz::x86_64::getTSCTicksPerUs();
                std::uint64_t consumed_us = slice / (tsc_per_us ? tsc_per_us : 1);
                if (orphaned_b->remaining > consumed_us) {
                    orphaned_b->remaining -= consumed_us;
                } else {
                    orphaned_b->remaining = 0;
                }
                cartesianPushDown(orphaned_b);
            }
            cur->sched_reason = SchedReason::ORPHANED;
            Kernel::instance().getScheduler().yieldToSchedulerOrphaned(static_cast<Thread*>(cur), orphaned_b, now);

            cur->blocking_ep = nullptr;
            if (cur->syscall_frame) {
                cur->syscall_frame->rdi = cur->saved_rdi;
                cur->syscall_frame->rsi = cur->ipc_data[0];
                cur->syscall_frame->rdx = cur->ipc_data[1];
                cur->syscall_frame->r10 = cur->ipc_data[2];
                cur->syscall_frame->r8  = cur->ipc_data[3];
                cur->syscall_frame->r9  = cur->ipc_data[4];
            }
            if (cur->ipc_error != 0) {
                int err = cur->ipc_error;
                cur->ipc_error = 0;
                return static_cast<std::uint64_t>(err);
            }
            if (cur->ipc_cancelled) {
                cur->ipc_cancelled = false;
                return static_cast<std::uint64_t>(SYS_ERR_CANCELLED);
            }
            return static_cast<std::uint64_t>(SYS_ERR_WOULDBLOCK);
        }

        default:
            return 0;
    }
}

std::uint64_t sys_reply_recv_handler(
    std::uint64_t rdi, std::uint64_t rsi, std::uint64_t rdx,
    std::uint64_t r10, std::uint64_t r8,  std::uint64_t r9,
    std::uint64_t raw_rax)
{
    return handle_reply_recv_internal(Syscall::ReplyRecv, rdi, rsi, rdx, r10, r8, r9, raw_rax);
}

std::uint64_t sys_recv_handler(
    std::uint64_t rdi, std::uint64_t rsi, std::uint64_t rdx,
    std::uint64_t r10, std::uint64_t r8,  std::uint64_t r9,
    std::uint64_t raw_rax)
{
    return handle_reply_recv_internal(Syscall::Recv, rdi, rsi, rdx, r10, r8, r9, raw_rax);
}

std::uint64_t sys_reply_handler(
    std::uint64_t rdi, std::uint64_t rsi, std::uint64_t rdx,
    std::uint64_t r10, std::uint64_t r8,  std::uint64_t r9,
    std::uint64_t raw_rax)
{
    return handle_reply_recv_internal(Syscall::Reply, rdi, rsi, rdx, r10, r8, r9, raw_rax);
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

IpcPayload dispatch_endpoint_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::ChannelEndpoint) {
        return IpcPayload(SYS_ERR_INVALID_TYPE);
    }

    auto op = static_cast<EndpointOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE || op == EndpointOp::Derive) {
        return handle_object_derive(ctx, resolved.slot, args);
    }
    if (op == EndpointOp::BindNotification) {
        if (!resolved.slot->has_rights(CapRights::WRITE)) return IpcPayload(SYS_ERR_PERM);
        auto ep_cap = TypedCap<EndpointData>::from(resolved.slot);
        if (!ep_cap || !ep_cap->endpoint) return IpcPayload(SYS_ERR_INVALID);
        auto* ep = ep_cap->endpoint;
        if (args.payload[0] == INVALID_CAP_ID || args.payload[0] == 0) {
            ep->unbind_notification();
            return IpcPayload(0);
        }
        auto notif_res = resolve_cslot(ctx, args.payload[0]);
        if (notif_res.error != 0) return IpcPayload(notif_res.error);
        if (!notif_res.slot || notif_res.slot->type() != CapType::Notification || !notif_res.slot->has_rights(CapRights::WRITE)) {
            return IpcPayload(SYS_ERR_INVALID_TYPE);
        }
        auto notif_cap = TypedCap<NotificationData>::from(notif_res.slot);
        if (!notif_cap || !notif_cap->notification) return IpcPayload(SYS_ERR_INVALID);
        auto* notif = notif_cap->notification;
        ep->bind_notification(notif, args.payload[1]);
        return IpcPayload(0);
    }

    return IpcPayload(SYS_ERR_INVALID);
}

IpcPayload dispatch_kernel_invocation(Thread* cur, const ResolvedSlot& resolved, const InvocationArgs& args) {
    switch (resolved.slot->type()) {
        case CapType::ChannelEndpoint:
            return dispatch_endpoint_invocation(cur, resolved, args);
        case CapType::CNode:
            return dispatch_cnode_invocation(cur, resolved, args);
        case CapType::TCB:
            return dispatch_tcb_invocation(cur, resolved, args);
        case CapType::Notification:
            return dispatch_notif_invocation(cur, resolved, args);
        case CapType::PageTable:
        case CapType::VSpace:
            return dispatch_pt_invocation(cur, resolved, args);
        case CapType::UntypedMemory:
            return dispatch_untyped_invocation(cur, resolved, args);
        case CapType::Baton:
            return dispatch_baton_invocation(cur, resolved, args);
        case CapType::IRQHandler:
            return dispatch_irq_invocation(cur, resolved, args);
        case CapType::IOPort:
            return dispatch_ioport_invocation(cur, resolved, args);
        case CapType::Frame:
            return dispatch_frame_invocation(cur, resolved, args);
        default:
            return IpcPayload(SYS_ERR_INVALID_TYPE);
    }
}

std::uint64_t sys_call_handler(
    std::uint64_t rdi, std::uint64_t rsi, std::uint64_t rdx,
    std::uint64_t r10, std::uint64_t r8,  std::uint64_t r9,
    std::uint64_t raw_rax)
{
    Thread* cur = get_current_thread();
    if (!cur) return static_cast<std::uint64_t>(SYS_ERR_INVALID);

    Baton* cur_baton = cur->get_active_baton();
    if (!cur_baton) {
        dprint("[KERNEL PANIC] Invariant violation: sys_ipc invoked without active baton!\n\r");
        while (true) { __asm__ volatile("cli; hlt"); }
    }

    ResolvedSlot resolved = resolve_cslot(cur, rdi);
    if (resolved.error != 0) {
        return static_cast<std::uint64_t>(resolved.error);
    }
    if (!resolved.slot || resolved.slot->is_null()) {
        return static_cast<std::uint64_t>(SYS_ERR_INVALID_CPTR);
    }

    if (resolved.slot->type() == CapType::ChannelEndpoint) {
        // Process-to-process IPC Call
        Capability* sender_ep_slot = resolved.slot;
        if (!sender_ep_slot->has_rights(CapRights::WRITE)) {
            return static_cast<std::uint64_t>(SYS_ERR_PERM);
        }
        auto ep_cap = TypedCap<EndpointData>::from(sender_ep_slot);
        if (!ep_cap || !ep_cap->endpoint || ep_cap->endpoint->is_peer_closed()) return static_cast<std::uint64_t>(SYS_ERR_INVALID);
        ChannelEndpoint* ep = ep_cap->endpoint;
        ChannelEndpoint* peer = ep->get_peer();
        if (!peer) return static_cast<std::uint64_t>(SYS_ERR_INVALID);

        Baton* baton_to_lend = cur_baton;

        std::uint32_t send_cptr30 = get_send_cptr(raw_rax);
        if (send_cptr30 != COMPACT30_CPTR_NULL) {
            if (!sender_ep_slot->has_rights(CapRights::GRANT)) {
                return static_cast<std::uint64_t>(SYS_ERR_PERM);
            }
            DecodedCptr dec = decode_compact30_cptr(send_cptr30);
            if (!dec.is_root && dec.address == 0) {
                return static_cast<std::uint64_t>(SYS_ERR_INVALID);
            }
            ResolvedSlot src_res = resolve_ipc_window_cptr(cur, cur->send_cnode_cptr, send_cptr30);
            if (src_res.error != 0 || !src_res.slot || src_res.slot->is_null()) {
                return static_cast<std::uint64_t>(src_res.error != 0 ? src_res.error : SYS_ERR_INVALID);
            }
            if (!has_rights(src_res.parent_rights, CapRights::WRITE) || !src_res.slot->has_rights(CapRights::TRANSFER)) {
                return static_cast<std::uint64_t>(SYS_ERR_PERM);
            }
        }

        bool nonblock = is_nonblock(raw_rax) || (ep->get_mode() == ChannelMode::CALL_NONBLOCK);
        if (nonblock && !peer->has_recv_waiters()) {
            return static_cast<std::uint64_t>(SYS_ERR_WOULDBLOCK);
        }

        cur->reply_grant_allowed = sender_ep_slot->has_rights(CapRights::GRANT);
        cur->saved_rax = raw_rax;
        cur->saved_rdi = 0;
        cur->ipc_data[0] = rsi;
        cur->ipc_data[1] = rdx;
        cur->ipc_data[2] = r10;
        cur->ipc_data[3] = r8;
        cur->ipc_data[4] = r9;
        auto ep_data = TypedCap<EndpointData>::from(sender_ep_slot);
        std::uint64_t sender_badge = ep_data ? ep_data->badge : 0;
        cur->ipc_badge = sender_badge;
        cur->ipc_has_grant = sender_ep_slot->has_rights(CapRights::GRANT);
        cur->blocking_ep = ep;
        cur->ipc_error = 0;
        cur->ipc_cancelled = false;

        Thread* receiver = peer->pop_recv_waiter();
        if (receiver) {
            std::uint32_t receiver_recv_cptr30 = get_recv_cptr(receiver->saved_rax);
            IpcPayload in_payload{rsi, rdx, r10, r8, r9};
            IpcPayload out_payload{};
            bool cap_transferred = false;
            auto res = perform_hybrid_cap_and_data_transfer(
                cur, receiver, sender_ep_slot, false, send_cptr30, receiver_recv_cptr30,
                in_payload, out_payload, cap_transferred
            );
            if (res.rax != 0) {
                peer->push_front_recv_waiter(receiver);
                cur->blocking_ep = nullptr;
                return res.rax;
            }

            receiver->ipc_data[0] = out_payload.data[0];
            receiver->ipc_data[1] = out_payload.data[1];
            receiver->ipc_data[2] = out_payload.data[2];
            receiver->ipc_data[3] = out_payload.data[3];
            receiver->ipc_data[4] = out_payload.data[4];
            receiver->saved_rax = cap_transferred ? IPC_FLAG_ATTACH_CAP : 0;
            receiver->saved_rdi = sender_badge;
            if (receiver->syscall_frame) {
                receiver->syscall_frame->rdi = receiver->saved_rdi;
                receiver->syscall_frame->rsi = out_payload.data[0];
                receiver->syscall_frame->rdx = out_payload.data[1];
                receiver->syscall_frame->r10 = out_payload.data[2];
                receiver->syscall_frame->r8  = out_payload.data[3];
                receiver->syscall_frame->r9  = out_payload.data[4];
            }

            receiver->reply_target = cur;
            cur->pending_server = receiver;

            if (cur->borrowed_baton == baton_to_lend) {
                cur->borrowed_baton = nullptr;
            }
            receiver->borrowed_baton = baton_to_lend;
            if (baton_to_lend) {
                baton_to_lend->thread = receiver;
                baton_to_lend->is_active = true;
            }
            cur->baton = cur->get_active_baton();
            receiver->baton = receiver->get_active_baton();

            cur->state = ThreadState::BlockedOnCall;
            cur->is_blocked = true;

            receiver->state = ThreadState::Ready;
            receiver->is_blocked = false;
            unblock_thread(receiver);

            std::uint64_t now = oz::x86_64::rdtsc();
            Kernel::instance().getScheduler().performContextSwitch(cur, receiver, now);

            cur->blocking_ep = nullptr;
            if (cur->syscall_frame) {
                cur->syscall_frame->rsi = cur->ipc_data[0];
                cur->syscall_frame->rdx = cur->ipc_data[1];
                cur->syscall_frame->r10 = cur->ipc_data[2];
                cur->syscall_frame->r8  = cur->ipc_data[3];
                cur->syscall_frame->r9  = cur->ipc_data[4];
                cur->syscall_frame->rdi = 0;
            }
            if (cur->ipc_error != 0) {
                int err = cur->ipc_error;
                cur->ipc_error = 0;
                return static_cast<std::uint64_t>(err);
            }
            if (cur->ipc_cancelled) {
                cur->ipc_cancelled = false;
                return static_cast<std::uint64_t>(SYS_ERR_CANCELLED);
            }
            return cur->saved_rax;
        }

        // Server not waiting
        cur->state = ThreadState::BlockedOnCall;
        cur->is_blocked = true;
        ep->add_call_waiter(cur);

        if (peer->get_bound_notification()) {
            peer->get_bound_notification()->signal(peer->get_bound_badge());
        }

        std::uint64_t now = oz::x86_64::rdtsc();
        if (baton_to_lend && !baton_to_lend->is_infinite) {
            std::uint64_t slice = (now >= cur->last_switched_in) ? (now - cur->last_switched_in) : 0;
            std::uint64_t tsc_per_us = oz::x86_64::getTSCTicksPerUs();
            std::uint64_t consumed_us = slice / (tsc_per_us ? tsc_per_us : 1);
            if (baton_to_lend->remaining > consumed_us) {
                baton_to_lend->remaining -= consumed_us;
            } else {
                baton_to_lend->remaining = 0;
            }
            cartesianPushDown(baton_to_lend);
        }
        cur->sched_reason = SchedReason::BLOCKED;
        Kernel::instance().getScheduler().yieldToSchedulerBlocked(static_cast<Thread*>(cur), now);

        cur->blocking_ep = nullptr;
        if (cur->syscall_frame) {
            cur->syscall_frame->rsi = cur->ipc_data[0];
            cur->syscall_frame->rdx = cur->ipc_data[1];
            cur->syscall_frame->r10 = cur->ipc_data[2];
            cur->syscall_frame->r8  = cur->ipc_data[3];
            cur->syscall_frame->r9  = cur->ipc_data[4];
            cur->syscall_frame->rdi = 0;
        }
        if (cur->ipc_error != 0) {
            int err = cur->ipc_error;
            cur->ipc_error = 0;
            return static_cast<std::uint64_t>(err);
        }
        if (cur->ipc_cancelled) {
            cur->ipc_cancelled = false;
            return static_cast<std::uint64_t>(SYS_ERR_CANCELLED);
        }
        return cur->saved_rax;
    }

    // Kernel Object Invocation
    InvocationArgs args = make_invocation_args(rdi, rsi, rdx, r10, r8, r9, raw_rax);
    IpcPayload res_payload = dispatch_kernel_invocation(cur, resolved, args);
    if (cur->syscall_frame) {
        cur->syscall_frame->rsi = res_payload.data[0];
        cur->syscall_frame->rdx = res_payload.data[1];
        cur->syscall_frame->r10 = res_payload.data[2];
        cur->syscall_frame->r8  = res_payload.data[3];
        cur->syscall_frame->r9  = res_payload.data[4];
        cur->syscall_frame->rdi = 0;
    }
    return 0; // Tier 1 kernel dispatch success
}

} // namespace oz
