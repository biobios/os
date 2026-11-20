#include "core/syscall/InvocationDispatch.hpp"
#include "core/syscall/SyscallHandlers.hpp"
#include "core/syscall/SyscallCommon.hpp"
#include "core/CapOperations.hpp"

namespace oz {

SyscallResult dispatch_cnode_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::CNode) {
        return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
    }
    auto* cnode = reinterpret_cast<CNode*>(resolved.slot->data[0]);
    if (!cnode) return SyscallResult(SYS_ERR_INVALID, 0);

    auto op = static_cast<CNodeOp>(args.op);
    switch (op) {
        case CNodeOp::Copy: {
            // payload[0] = dest_cptr, payload[1] = src_cptr, payload[2] = rights
            auto res_dest = resolve_cslot(ctx, args.payload[0]);
            if (res_dest.error != 0) return SyscallResult(res_dest.error, 0);
            if (!res_dest.slot || !res_dest.slot->is_null()) return SyscallResult(SYS_ERR_BUSY, 0);
            if (!has_rights(res_dest.parent_rights, CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);

            auto res_src = resolve_cslot(ctx, args.payload[1]);
            if (res_src.error != 0) return SyscallResult(res_src.error, 0);
            if (!res_src.slot || res_src.slot->is_null()) return SyscallResult(SYS_ERR_INVALID, 0);
            if (!res_src.slot->has_rights(CapRights::DUPLICATE)) return SyscallResult(SYS_ERR_PERM, 0);

            CapRights new_rights = static_cast<CapRights>(args.payload[2]);
            if (!cap_copy_slot(res_dest.slot, res_src.slot, new_rights, 0, false)) {
                return SyscallResult(SYS_ERR_INVALID, 0);
            }
            return SyscallResult(0, 0);
        }

        case CNodeOp::Mint: {
            // payload[0] = dest_cptr, payload[1] = src_cptr, payload[2] = rights, payload[3] = badge
            auto res_dest = resolve_cslot(ctx, args.payload[0]);
            if (res_dest.error != 0) return SyscallResult(res_dest.error, 0);
            if (!res_dest.slot || !res_dest.slot->is_null()) return SyscallResult(SYS_ERR_BUSY, 0);
            if (!has_rights(res_dest.parent_rights, CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);

            auto res_src = resolve_cslot(ctx, args.payload[1]);
            if (res_src.error != 0) return SyscallResult(res_src.error, 0);
            if (!res_src.slot || res_src.slot->is_null()) return SyscallResult(SYS_ERR_INVALID, 0);
            if (!res_src.slot->has_rights(CapRights::DUPLICATE)) return SyscallResult(SYS_ERR_PERM, 0);

            CapRights new_rights = static_cast<CapRights>(args.payload[2]);
            std::uint64_t badge = args.payload[3];
            if (!cap_copy_slot(res_dest.slot, res_src.slot, new_rights, badge, badge != 0)) {
                return SyscallResult(SYS_ERR_INVALID, 0);
            }
            return SyscallResult(0, 0);
        }

        case CNodeOp::Move: {
            // payload[0] = dest_cptr, payload[1] = src_cptr
            auto res_dest = resolve_cslot(ctx, args.payload[0]);
            if (res_dest.error != 0) return SyscallResult(res_dest.error, 0);
            if (!res_dest.slot || !res_dest.slot->is_null()) return SyscallResult(SYS_ERR_BUSY, 0);
            if (!has_rights(res_dest.parent_rights, CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);

            auto res_src = resolve_cslot(ctx, args.payload[1]);
            if (res_src.error != 0) return SyscallResult(res_src.error, 0);
            if (!res_src.slot || res_src.slot->is_null()) return SyscallResult(SYS_ERR_INVALID, 0);
            if (!res_src.slot->has_rights(CapRights::TRANSFER) && !res_src.slot->has_rights(CapRights::WRITE)) {
                return SyscallResult(SYS_ERR_PERM, 0);
            }
            if (!has_rights(res_src.parent_rights, CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);

            if (!cdt_move_slot(res_dest.slot, res_src.slot)) return SyscallResult(SYS_ERR_INVALID, 0);
            return SyscallResult(0, 0);
        }

        case CNodeOp::Mutate: {
            // payload[0] = dest_cptr, payload[1] = src_cptr, payload[2] = badge
            auto res_dest = resolve_cslot(ctx, args.payload[0]);
            if (res_dest.error != 0) return SyscallResult(res_dest.error, 0);
            if (!res_dest.slot || !res_dest.slot->is_null()) return SyscallResult(SYS_ERR_BUSY, 0);
            if (!has_rights(res_dest.parent_rights, CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);

            auto res_src = resolve_cslot(ctx, args.payload[1]);
            if (res_src.error != 0) return SyscallResult(res_src.error, 0);
            if (!res_src.slot || res_src.slot->is_null()) return SyscallResult(SYS_ERR_INVALID, 0);
            if (!res_src.slot->has_rights(CapRights::TRANSFER) && !res_src.slot->has_rights(CapRights::WRITE)) {
                return SyscallResult(SYS_ERR_PERM, 0);
            }
            if (!has_rights(res_src.parent_rights, CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);

            if (!cdt_move_slot(res_dest.slot, res_src.slot)) return SyscallResult(SYS_ERR_INVALID, 0);
            std::uint64_t badge = args.payload[2];
            if (badge != 0) {
                res_dest.slot->data[1] = badge;
            }
            return SyscallResult(0, 0);
        }

        case CNodeOp::Delete: {
            // payload[0] = target_cptr
            auto res = resolve_cslot(ctx, args.payload[0]);
            if (res.error != 0) return SyscallResult(res.error, 0);
            if (!res.slot || res.slot->is_null()) return SyscallResult(SYS_ERR_INVALID, 0);
            if (!has_rights(res.parent_rights, CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);

            cdt_remove_and_reparent(res.slot);
            handleSelfDestructionIfNeeded(static_cast<Thread*>(ctx));
            return SyscallResult(0, 0);
        }

        case CNodeOp::Revoke: {
            // payload[0] = target_cptr
            auto res = resolve_cslot(ctx, args.payload[0]);
            if (res.error != 0) return SyscallResult(res.error, 0);
            if (!res.slot || res.slot->is_null()) return SyscallResult(SYS_ERR_INVALID, 0);
            if (!res.slot->has_rights(CapRights::REVOKE)) return SyscallResult(SYS_ERR_PERM, 0);

            cdt_revoke_subtree(res.slot);
            handleSelfDestructionIfNeeded(static_cast<Thread*>(ctx));
            return SyscallResult(0, 0);
        }

        case CNodeOp::Swap: {
            // payload[0] = cptr_a, payload[1] = cptr_b
            auto res_a = resolve_cslot(ctx, args.payload[0]);
            if (res_a.error != 0) return SyscallResult(res_a.error, 0);
            if (!res_a.slot) return SyscallResult(SYS_ERR_INVALID, 0);
            if (!has_rights(res_a.parent_rights, CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);

            auto res_b = resolve_cslot(ctx, args.payload[1]);
            if (res_b.error != 0) return SyscallResult(res_b.error, 0);
            if (!res_b.slot) return SyscallResult(SYS_ERR_INVALID, 0);
            if (!has_rights(res_b.parent_rights, CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);

            if (!cdt_swap_slots(res_a.slot, res_b.slot)) {
                return SyscallResult(SYS_ERR_INVALID, 0);
            }
            return SyscallResult(0, 0);
        }

        case CNodeOp::SetGuard: {
            // payload[0] = target_cptr, payload[1] = guard_val, payload[2] = guard_size
            auto res = resolve_cslot(ctx, args.payload[0]);
            if (res.error != 0) return SyscallResult(res.error, 0);
            if (!res.slot || res.slot->type() != CapType::CNode) return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
            if (!has_rights(res.parent_rights, CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);
            if (args.payload[2] > 64) return SyscallResult(SYS_ERR_INVALID, 0);

            res.slot->data[1] = args.payload[1];
            res.slot->data[2] = args.payload[2] & 0xFF;
            return SyscallResult(0, 0);
        }

        default:
            return SyscallResult(SYS_ERR_INVALID, 0);
    }
}

SyscallResult dispatch_tcb_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::TCB) {
        return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
    }
    auto* target_tcb = static_cast<TCB*>(resolved.slot->object());
    if (!target_tcb) return SyscallResult(SYS_ERR_INVALID, 0);
    auto* target_thread = target_tcb->getThread();
    auto* target_ctx = static_cast<ExecutionContext*>(target_thread);
    if (!target_thread) return SyscallResult(SYS_ERR_INVALID, 0);

    auto op = static_cast<TCBOp>(args.op);
    switch (op) {
        case TCBOp::Configure: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);
            auto root_res = resolve_cslot(ctx, args.payload[0]);
            if (root_res.error != 0) return SyscallResult(root_res.error, 0);
            if (!root_res.slot || root_res.slot->is_null()) return SyscallResult(SYS_ERR_INVALID, 0);

            CSpace* target_cs = nullptr;
            if (root_res.slot->type() == CapType::CSpaceCap) {
                auto* cs_cap = reinterpret_cast<CSpaceCap*>(root_res.slot->data[0]);
                if (cs_cap) target_cs = cs_cap->getCSpace();
            } else if (root_res.slot->type() == CapType::CNode) {
                if (ctx) target_cs = ctx->cspace;
            }

            auto vspace_res = resolve_cslot(ctx, args.payload[1]);
            if (vspace_res.error != 0) return SyscallResult(vspace_res.error, 0);
            if (!vspace_res.slot || (vspace_res.slot->type() != CapType::VSpace && vspace_res.slot->type() != CapType::PageTable)) {
                return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
            }
            auto* target_vspace = reinterpret_cast<VSpace*>(vspace_res.slot->data[0]);

            UserAddress rip{args.payload[2]};
            UserAddress rsp{args.payload[3]};
            if (!configure_execution_context(target_ctx, target_cs, target_vspace, rip, rsp)) {
                return SyscallResult(SYS_ERR_INVALID, 0);
            }
            return SyscallResult(0, 0);
        }

        case TCBOp::Resume: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);
            target_ctx->is_blocked = false;
            target_ctx->state = ThreadState::Ready;
            if (target_thread->sched_notif && target_thread->sched_badge != 0) {
                target_thread->sched_notif->signal(target_thread->sched_badge);
                return SyscallResult(0, 0);
            }
            if (target_ctx->baton) {
                target_ctx->baton->notify_if_runnable();
            }
            return SyscallResult(0, 0);
        }

        case TCBOp::Suspend: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);
            target_ctx->is_blocked = true;
            return SyscallResult(0, 0);
        }

        case TCBOp::SetFaultEp: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);
            auto ep_res = resolve_cslot(ctx, args.payload[0]);
            if (ep_res.error != 0) return SyscallResult(ep_res.error, 0);
            if (!ep_res.slot || ep_res.slot->type() != CapType::ChannelEndpoint) return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
            target_tcb->setFaultEndpoint(reinterpret_cast<ChannelEndpoint*>(ep_res.slot->data[0]));
            return SyscallResult(0, 0);
        }

        case TCBOp::BindExitNotif: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);
            auto notif_res = resolve_cslot(ctx, args.payload[0]);
            if (notif_res.error != 0) return SyscallResult(notif_res.error, 0);
            if (!notif_res.slot || notif_res.slot->type() != CapType::Notification) return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
            target_thread->exit_notif = reinterpret_cast<Notification*>(notif_res.slot->data[0]);
            target_thread->exit_badge = args.payload[1];
            return SyscallResult(0, 0);
        }

        case TCBOp::BindSchedNotif: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);
            auto notif_res = resolve_cslot(ctx, args.payload[0]);
            if (notif_res.error != 0) return SyscallResult(notif_res.error, 0);
            if (!notif_res.slot || notif_res.slot->type() != CapType::Notification) return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
            target_thread->sched_notif = reinterpret_cast<Notification*>(notif_res.slot->data[0]);
            target_thread->sched_badge = args.payload[1];
            return SyscallResult(0, 0);
        }

        case TCBOp::SetChannelMode: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);
            auto ep_res = resolve_cslot(ctx, args.payload[0]);
            if (ep_res.error != 0) return SyscallResult(ep_res.error, 0);
            if (!ep_res.slot || ep_res.slot->type() != CapType::ChannelEndpoint) return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
            auto* ep = reinterpret_cast<ChannelEndpoint*>(ep_res.slot->data[0]);
            ep->set_mode(static_cast<ChannelMode>(args.payload[1]));
            return SyscallResult(0, 0);
        }

        case TCBOp::BindChannelNotif: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);
            auto ep_res = resolve_cslot(ctx, args.payload[0]);
            if (ep_res.error != 0) return SyscallResult(ep_res.error, 0);
            if (!ep_res.slot || ep_res.slot->type() != CapType::ChannelEndpoint) return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
            auto* ep = reinterpret_cast<ChannelEndpoint*>(ep_res.slot->data[0]);

            Notification* notif = nullptr;
            if (args.payload[1] != 0 && args.payload[1] != INVALID_CAP_ID) {
                auto notif_res = resolve_cslot(ctx, args.payload[1]);
                if (notif_res.error != 0) return SyscallResult(notif_res.error, 0);
                if (!notif_res.slot || notif_res.slot->type() != CapType::Notification) return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
                notif = reinterpret_cast<Notification*>(notif_res.slot->data[0]);
            }
            ep->bind_notification(notif, args.payload[2]);
            return SyscallResult(0, 0);
        }

        case TCBOp::SetIpcWindows: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);
            if (args.flags & TCB_SET_SEND_WINDOW) {
                target_thread->send_cnode_cptr = args.payload[0];
            }
            if (args.flags & TCB_SET_RECV_WINDOW) {
                target_thread->recv_cnode_cptr = args.payload[1];
            }
            return SyscallResult(0, 0);
        }

        case TCBOp::CancelIPC: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);
            if (!target_thread->is_blocked) return SyscallResult(SYS_ERR_INVALID_STATE, 0);
            if (target_thread->pending_server) {
                if (target_thread->pending_server->reply_target == target_thread) {
                    target_thread->pending_server->reply_target = nullptr;
                }
                target_thread->pending_server = nullptr;
            }
            if (target_thread->reply_target) {
                if (target_thread->reply_target->pending_server == target_thread) {
                    target_thread->reply_target->pending_server = nullptr;
                }
                target_thread->reply_target = nullptr;
            }
            target_thread->is_blocked = false;
            target_thread->state = ThreadState::Ready;
            return SyscallResult(0, 0);
        }

        case TCBOp::GetCPUTime: {
            if (!resolved.slot->has_rights(CapRights::READ)) return SyscallResult(SYS_ERR_PERM, 0);
            std::uintptr_t out_addr = args.payload[0];
            if (!is_user_buffer(out_addr, sizeof(std::uint64_t))) return SyscallResult(SYS_ERR_INVALID, 0);
            std::uint64_t cycles = target_ctx->total_cpu_cycles;
            utils::memcpy(reinterpret_cast<void*>(out_addr), &cycles, sizeof(std::uint64_t));
            return SyscallResult(0, 0);
        }

        default:
            return SyscallResult(SYS_ERR_INVALID, 0);
    }
}

SyscallResult dispatch_notif_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::Notification) {
        return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
    }
    auto* notif = reinterpret_cast<Notification*>(resolved.slot->data[0]);
    if (!notif) return SyscallResult(SYS_ERR_INVALID, 0);

    auto op = static_cast<NotifOp>(args.op);
    switch (op) {
        case NotifOp::Signal: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);
            notif->signal(args.payload[0]);
            return SyscallResult(0, 0);
        }

        case NotifOp::Wait: {
            if (!resolved.slot->has_rights(CapRights::READ)) return SyscallResult(SYS_ERR_PERM, 0);
            std::uintptr_t out_ptr = args.payload[0];
            if (!is_user_buffer(out_ptr, sizeof(std::uint64_t))) return SyscallResult(SYS_ERR_INVALID, 0);

            Thread* current = static_cast<Thread*>(ctx);
            if (current && current->is_irq_handling()) {
                return SyscallResult(static_cast<std::uint64_t>(SYS_ERR_INVALID_STATE), 0);
            }

            while (true) {
                __asm__ volatile("cli");
                if (notif->has_signals()) {
                    __asm__ volatile("sti");
                    current->is_blocked = false;
                    *reinterpret_cast<std::uint64_t*>(out_ptr) = notif->get_and_clear_value();
                    return SyscallResult(0, 0);
                }

                current->state = ThreadState::Blocked;
                current->is_blocked = true;
                notif->add_waiter(current);
                Kernel::instance().getScheduler().yieldToSchedulerBlocked(current, oz::x86_64::rdtsc());
            }
        }

        case NotifOp::Poll: {
            if (!resolved.slot->has_rights(CapRights::READ)) return SyscallResult(SYS_ERR_PERM, 0);
            std::uintptr_t out_ptr = args.payload[0];
            if (!is_user_buffer(out_ptr, sizeof(std::uint64_t))) return SyscallResult(SYS_ERR_INVALID, 0);
            std::uint64_t val = notif->poll();
            utils::memcpy(reinterpret_cast<void*>(out_ptr), &val, sizeof(std::uint64_t));
            return SyscallResult((val != 0) ? 0 : 1, 0);
        }

        case NotifOp::BindParent: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);
            auto parent_res = resolve_cslot(ctx, args.payload[0]);
            if (parent_res.error != 0) return SyscallResult(parent_res.error, 0);
            if (!parent_res.slot || parent_res.slot->type() != CapType::Notification) {
                return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
            }
            auto* parent_notif = reinterpret_cast<Notification*>(parent_res.slot->data[0]);
            int res = notif->bind_parent(parent_notif, args.payload[1]);
            return SyscallResult(res, 0);
        }

        default:
            return SyscallResult(SYS_ERR_INVALID, 0);
    }
}

SyscallResult dispatch_pt_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || (resolved.slot->type() != CapType::PageTable && resolved.slot->type() != CapType::VSpace)) {
        return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
    }
    auto* pt_obj = resolved.slot->pagetable_object();
    if (!pt_obj) return SyscallResult(SYS_ERR_INVALID, 0);

    auto op = static_cast<PTOp>(args.op);
    switch (op) {
        case PTOp::MapFrame: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);
            auto frame_res = resolve_cslot(ctx, args.payload[0]);
            if (frame_res.error != 0) return SyscallResult(frame_res.error, 0);
            if (!frame_res.slot || frame_res.slot->type() != CapType::Frame || !frame_res.slot->has_rights(CapRights::READ)) {
                return SyscallResult(SYS_ERR_INVALID, 0);
            }
            std::uint64_t vaddr_or_index = args.payload[1];
            std::size_t index = vaddr_or_index;
            if (vaddr_or_index >= 512) {
                index = (vaddr_or_index >> (12 + (pt_obj->level() - 1) * 9)) & 0x1FF;
            }
            if (index >= 512 || (pt_obj->level() == 4 && index >= 256)) return SyscallResult(SYS_ERR_INVALID, 0);
            int res = pt_obj->map_frame(index, frame_res.slot, args.payload[2]);
            return SyscallResult(res, 0);
        }

        case PTOp::MapChild: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);
            auto child_res = resolve_cslot(ctx, args.payload[0]);
            if (child_res.error != 0) return SyscallResult(child_res.error, 0);
            if (!child_res.slot || (child_res.slot->type() != CapType::PageTable && child_res.slot->type() != CapType::VSpace)) {
                return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
            }
            std::uint64_t vaddr_or_index = args.payload[1];
            std::size_t index = vaddr_or_index;
            if (vaddr_or_index >= 512) {
                index = (vaddr_or_index >> (12 + (pt_obj->level() - 1) * 9)) & 0x1FF;
            }
            if (index >= 512 || (pt_obj->level() == 4 && index >= 256)) return SyscallResult(SYS_ERR_INVALID, 0);
            int res = pt_obj->map_child_table(index, child_res.slot);
            return SyscallResult(res, 0);
        }

        case PTOp::Unmap: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);
            auto target_res = resolve_cslot(ctx, args.payload[0]);
            if (target_res.error == 0 && target_res.slot && target_res.slot->has_slot_flag(SLOT_FLAG_IS_MAPPED)) {
                if (unmap_capability_slot(target_res.slot)) {
                    return SyscallResult(0, 0);
                }
            }
            if (resolved.slot->has_slot_flag(SLOT_FLAG_IS_MAPPED)) {
                if (unmap_capability_slot(resolved.slot)) {
                    return SyscallResult(0, 0);
                }
            }
            return SyscallResult(0, 0);
        }

        default:
            return SyscallResult(SYS_ERR_INVALID, 0);
    }
}

SyscallResult dispatch_untyped_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::UntypedMemory) {
        return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
    }
    auto* ut_slot = resolved.slot;
    if (!ut_slot->has_rights(CapRights::WRITE) && !ut_slot->has_rights(CapRights::DERIVE)) {
        return SyscallResult(SYS_ERR_PERM, 0);
    }

    auto op = static_cast<UntypedOp>(args.op);
    switch (op) {
        case UntypedOp::Retype: {
            auto type = static_cast<ObjectType>(args.payload[0]);
            std::uint64_t size_bits = args.payload[1];
            auto target_res = resolve_cslot(ctx, args.payload[2]);
            if (target_res.error != 0) return SyscallResult(target_res.error, 0);
            if (!target_res.slot || !target_res.slot->is_null()) return SyscallResult(SYS_ERR_BUSY, 0);
            if (!has_rights(target_res.parent_rights, CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);

            std::size_t size_or_arg = (type == ObjectType::CNode) ? size_bits : (1ULL << size_bits);
            if (type == ObjectType::Frame) size_or_arg = 4096;

            if (!untyped_can_allocate_bulk(ut_slot, type, size_or_arg, 1)) {
                return SyscallResult(SYS_ERR_NO_MEMORY, 0);
            }

            if (type == ObjectType::Notification) {
                Notification* notif = untyped_allocate_object<Notification>(ut_slot, true);
                init_kernel_object_slot(target_res.slot, notif, CapRights::ALL);
                cdt_insert_child(ut_slot, target_res.slot);
            } else if (type == ObjectType::TCB) {
                TCB* tcb = untyped_retype_tcb(ut_slot);
                init_kernel_object_slot(target_res.slot, tcb, CapRights::ALL);
                cdt_insert_child(ut_slot, target_res.slot);
            } else if (type == ObjectType::Baton) {
                Baton* baton = untyped_allocate_object<Baton>(ut_slot, true);
                init_kernel_object_slot(target_res.slot, baton, CapRights::ALL);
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
                init_untyped_slot(target_res.slot, sub_phys, size_or_arg, ut_slot->untyped_is_device());
                cdt_insert_child(ut_slot, target_res.slot);
            } else {
                return SyscallResult(SYS_ERR_INVALID, 0);
            }
            return SyscallResult(0, 0);
        }

        case UntypedOp::RetypeBulk: {
            auto type = static_cast<ObjectType>(args.payload[0]);
            std::uint64_t size_bits = args.payload[1];
            auto dest_res = resolve_cslot(ctx, args.payload[2]);
            if (dest_res.error != 0) return SyscallResult(dest_res.error, 0);
            if (!dest_res.slot || dest_res.slot->type() != CapType::CNode) return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
            auto* cnode = reinterpret_cast<CNode*>(dest_res.slot->data[0]);
            if (!cnode) return SyscallResult(SYS_ERR_INVALID, 0);

            std::size_t count = args.payload[3];
            if (count == 0 || count > cnode->slot_count()) return SyscallResult(SYS_ERR_INVALID, 0);

            for (std::size_t i = 0; i < count; ++i) {
                Capability* s = cnode->getSlot(i);
                if (!s || !s->is_null()) return SyscallResult(SYS_ERR_BUSY, 0);
            }

            std::size_t size_or_arg = (type == ObjectType::CNode) ? size_bits : (1ULL << size_bits);
            if (type == ObjectType::Frame) size_or_arg = 4096;

            if (!untyped_can_allocate_bulk(ut_slot, type, size_or_arg, count)) {
                return SyscallResult(SYS_ERR_NO_MEMORY, 0);
            }

            for (std::size_t i = 0; i < count; ++i) {
                Capability* s = cnode->getSlot(i);
                if (type == ObjectType::Notification) {
                    Notification* notif = untyped_allocate_object<Notification>(ut_slot, true);
                    init_kernel_object_slot(s, notif, CapRights::ALL);
                } else if (type == ObjectType::Frame) {
                    std::uintptr_t phys = 0;
                    untyped_allocate_bytes(ut_slot, 4096, 4096, phys);
                    init_frame_slot(s, phys, CapRights::ALL, true);
                } else if (type == ObjectType::Baton) {
                    Baton* baton = untyped_allocate_object<Baton>(ut_slot, true);
                    init_kernel_object_slot(s, baton, CapRights::ALL);
                } else if (type == ObjectType::CNode) {
                    CNode* cn = untyped_retype_cnode(ut_slot, static_cast<std::uint8_t>(size_bits));
                    init_cnode_slot(s, cn, CapRights::ALL);
                }
                cdt_insert_child(ut_slot, s);
            }
            return SyscallResult(0, 0);
        }

        default:
            return SyscallResult(SYS_ERR_INVALID, 0);
    }
}

SyscallResult dispatch_baton_invocation(ExecutionContext* /*ctx*/, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::Baton) {
        return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
    }
    auto* baton = reinterpret_cast<Baton*>(resolved.slot->data[0]);
    if (!baton) return SyscallResult(SYS_ERR_INVALID, 0);

    auto op = static_cast<BatonOp>(args.op);
    switch (op) {
        case BatonOp::Switch: {
            SyscallArgs sc_args{args.receiver_cptr, args.payload[0], 0, 0, 0, 0, Syscall::BatonSwitch};
            return sys_baton_switch_handler(sc_args);
        }

        case BatonOp::Inject: {
            SyscallArgs sc_args{args.receiver_cptr, args.payload[1], 0, 0, 0, 0, Syscall::BatonInject};
            return sys_baton_inject_handler(sc_args);
        }

        case BatonOp::SetBudget: {
            SyscallArgs sc_args{args.receiver_cptr, args.payload[0], 0, 0, 0, 0, Syscall::BatonSetBudget};
            return sys_baton_set_budget_handler(sc_args);
        }

        case BatonOp::BindNotif: {
            SyscallArgs sc_args{args.receiver_cptr, args.payload[0], args.payload[1], 0, 0, 0, Syscall::BatonSetTimeoutNotification};
            return sys_baton_bind_notification_handler(sc_args);
        }

        default:
            return SyscallResult(SYS_ERR_INVALID, 0);
    }
}

SyscallResult dispatch_irq_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::IRQHandler) {
        return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
    }
    std::uint8_t vector = resolved.slot->irq_vector();
    IRQHandler& handler = oz::g_irq_handlers[vector];

    auto op = static_cast<IRQOp>(args.op);
    switch (op) {
        case IRQOp::SetNotification: {
            if (!resolved.slot->has_rights(CapRights::BIND)) return SyscallResult(SYS_ERR_PERM, 0);
            Notification* notif = nullptr;
            if (args.payload[0] != 0 && args.payload[0] != INVALID_CAP_ID) {
                auto notif_res = resolve_cslot(ctx, args.payload[0]);
                if (notif_res.error != 0) return SyscallResult(notif_res.error, 0);
                if (!notif_res.slot || notif_res.slot->type() != CapType::Notification) {
                    return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
                }
                notif = reinterpret_cast<Notification*>(notif_res.slot->data[0]);
            }
            handler.setNotification(notif, args.payload[1]);
            return SyscallResult(0, 0);
        }

        case IRQOp::Ack: {
            if (!resolved.slot->has_rights(CapRights::ACK_WAIT)) return SyscallResult(SYS_ERR_PERM, 0);
            handler.acknowledge();
            return SyscallResult(0, 0);
        }

        default:
            return SyscallResult(SYS_ERR_INVALID, 0);
    }
}

SyscallResult dispatch_endpoint_invocation(ExecutionContext* /*ctx*/, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::ChannelEndpoint) {
        return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
    }
    auto op = static_cast<EndpointOp>(args.op);
    switch (op) {
        case EndpointOp::Call: {
            SyscallArgs call_args{args.receiver_cptr, args.payload[0], args.payload[1], args.payload[2], args.payload[3], 0, Syscall::Call};
            return handleSyscallChannel(call_args);
        }
        case EndpointOp::ReplyRecv: {
            SyscallArgs rep_args{args.receiver_cptr, args.payload[0], args.payload[1], args.payload[2], args.payload[3], 0, Syscall::ReplyAndRecv};
            return handleSyscallChannel(rep_args);
        }
        default:
            return SyscallResult(0, 0);
    }
}

SyscallResult handleSyscallInvoke(
    std::uint64_t rdi, std::uint64_t rsi, std::uint64_t rdx,
    std::uint64_t r10, std::uint64_t r8,  std::uint64_t r9,
    std::uint64_t raw_rax) {
    Thread* cur = get_current_thread();
    if (!cur) return SyscallResult(SYS_ERR_INVALID, 0);

    InvocationArgs args = make_invocation_args(rdi, rsi, rdx, r10, r8, r9, raw_rax);

    ResolvedSlot resolved = resolve_cslot(cur, args.receiver_cptr);
    if (resolved.error != 0) {
        return SyscallResult(resolved.error, 0);
    }
    if (!resolved.slot || resolved.slot->is_null()) {
        return SyscallResult(SYS_ERR_INVALID_CPTR, 0);
    }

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
        default:
            return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
    }
}

} // namespace oz
