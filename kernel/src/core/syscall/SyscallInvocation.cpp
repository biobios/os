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
#include "hardware/x86_64.hpp"

namespace oz {

SyscallResult dispatch_cnode_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || (resolved.slot->type() != CapType::CNode && resolved.slot->type() != CapType::CSpaceCap)) {
        return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
    }
    auto* cnode = (resolved.slot->type() == CapType::CNode) ? reinterpret_cast<CNode*>(resolved.slot->data[0]) : nullptr;
    if (!cnode && resolved.slot->type() == CapType::CNode) return SyscallResult(SYS_ERR_INVALID, 0);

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
            if (!cnode) return SyscallResult(SYS_ERR_INVALID, 0);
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
            if (!target_thread->cancel_ipc()) return SyscallResult(SYS_ERR_INVALID_STATE, 0);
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

// ===========================================================================
// Hybrid Capability Transfer & Zero-Copy IPC Helpers
// ===========================================================================

inline ResolvedSlot resolve_ipc_window_cptr(Thread* thread, std::uint64_t window_cptr, std::uint16_t cptr16) {
    if (cptr16 == COMPACT_CPTR_NULL) {
        return {};
    }

    if (window_cptr == CPTR_ROOT) {
        if (cptr16 == COMPACT_CPTR_ROOT) {
            // Root CNode / Root CSpace itself cannot be moved via compact cptr
            return {nullptr, nullptr, CapRights::NONE, SYS_ERR_PERM};
        }
        if (thread->root_cslot.type() == CapType::CNode) {
            return resolve_cslot(thread->root_cslot, static_cast<std::uint64_t>(cptr16));
        }
        // Legacy flat CSpace fallback
        if (thread->cspace) {
            DecodedCptr d = decode_cptr(static_cast<std::uint64_t>(cptr16));
            if (d.is_valid && d.address < CSpace::MAX_CAPS) {
                Capability* slot = thread->cspace->getSlot(static_cast<CapID>(d.address));
                if (slot) {
                    return {nullptr, slot, CapRights::ALL, 0};
                }
            }
            return {nullptr, nullptr, CapRights::NONE, SYS_ERR_INVALID_CPTR};
        }
        return {nullptr, nullptr, CapRights::NONE, SYS_ERR_LOOKUP_NOT_CNODE};
    }

    ResolvedSlot window_res = resolve_cslot(static_cast<ExecutionContext*>(thread), window_cptr);
    if (window_res.error != 0 || !window_res.slot) {
        return {nullptr, nullptr, CapRights::NONE, SYS_ERR_INVALID_CPTR};
    }

    if (cptr16 == COMPACT_CPTR_ROOT) {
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

    return resolve_cslot(*window_res.slot, static_cast<std::uint64_t>(cptr16));
}

struct IpcRegisters {
    std::uint64_t rdx{0};
    std::uint64_t r10{0};
    std::uint64_t r8{0};
    std::uint64_t r9{0};
};

inline SyscallResult perform_hybrid_cap_and_data_transfer(
    Thread* sender,
    Thread* receiver,
    Capability* sender_ep_cap,
    bool is_reply,
    std::uint16_t send_cptr16,
    std::uint16_t recv_cptr16,
    std::uint64_t send_rsi,
    const IpcRegisters& in_regs,
    std::uint64_t badge,
    IpcRegisters& out_regs,
    std::uint64_t& out_rsi,
    bool sender_has_grant_override = false)
{
    auto min_u8 = [](std::uint8_t a, std::uint8_t b) -> std::uint8_t { return a < b ? a : b; };
    std::uint8_t msg_len = min_u8(get_ipc_msglen(send_rsi), 4);
    if (msg_len == 0 && (in_regs.rdx || in_regs.r10 || in_regs.r8 || in_regs.r9)) {
        msg_len = 4;
    }

    bool cap_transferred = false;

    if (send_cptr16 != COMPACT_CPTR_NULL) {
        if (is_reply) {
            bool has_grant_reply = sender_ep_cap && sender_ep_cap->has_rights(CapRights::GRANT_REPLY);
            if (!has_grant_reply || !receiver->reply_grant_allowed) {
                return SyscallResult(SYS_ERR_PERM, 0);
            }
        } else {
            bool has_grant = sender_ep_cap ? sender_ep_cap->has_rights(CapRights::GRANT) : sender_has_grant_override;
            if (!has_grant) {
                return SyscallResult(SYS_ERR_PERM, 0);
            }
        }

        ResolvedSlot src_res = resolve_ipc_window_cptr(sender, sender->send_cnode_cptr, send_cptr16);
        if (src_res.error != 0 || !src_res.slot || src_res.slot->is_null()) {
            return SyscallResult(src_res.error != 0 ? src_res.error : SYS_ERR_INVALID, 0);
        }

        if (!has_rights(src_res.parent_rights, CapRights::WRITE)) {
            return SyscallResult(SYS_ERR_PERM, 0);
        }

        if (!src_res.slot->has_rights(CapRights::TRANSFER)) {
            return SyscallResult(SYS_ERR_PERM, 0);
        }

        bool can_receive = false;
        ResolvedSlot dest_res{};
        if (recv_cptr16 != COMPACT_CPTR_NULL) {
            dest_res = resolve_ipc_window_cptr(receiver, receiver->recv_cnode_cptr, recv_cptr16);
            can_receive = (dest_res.error == 0 &&
                           has_rights(dest_res.parent_rights, CapRights::WRITE) &&
                           dest_res.slot &&
                           dest_res.slot->is_null());
            if (!can_receive) {
            }
        }

        if (can_receive) {
            cdt_move_slot(dest_res.slot, src_res.slot);
            src_res.slot->clear_without_release();
            cap_transferred = true;
        } else {
            if (is_reply) {
                cdt_remove_and_reparent(src_res.slot);
                receiver->ipc_error = SYS_ERR_BUSY;
            } else {
                return SyscallResult(dest_res.error != 0 ? dest_res.error : SYS_ERR_BUSY, 0);
            }
        }
    }

    out_regs = in_regs;
    if (msg_len < 4) out_regs.r9 = 0;
    if (msg_len < 3) out_regs.r8 = 0;
    if (msg_len < 2) out_regs.r10 = 0;
    if (msg_len < 1) out_regs.rdx = 0;

    out_rsi = (badge << IPC_BADGE_SHIFT) |
              (static_cast<std::uint64_t>(msg_len) << IPC_MSGLEN_SHIFT);
    if (!is_reply) {
        out_rsi |= (send_rsi & 0xFFFFULL);
    }
    if (cap_transferred) {
        out_rsi |= IPC_FLAG_ATTACH_CAP;
    }

    return SyscallResult(0, 0);
}

SyscallResult handle_user_ipc_call(Thread* cur, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::ChannelEndpoint) {
        return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
    }
    auto* ep = reinterpret_cast<ChannelEndpoint*>(resolved.slot->data[0]);
    if (!ep || ep->is_peer_closed()) {
        return SyscallResult(SYS_ERR_INVALID, 0);
    }
    ChannelEndpoint* peer = ep->get_peer();
    if (!peer) {
        return SyscallResult(SYS_ERR_INVALID, 0);
    }

    auto op = static_cast<EndpointOp>(args.op);
    std::uint16_t send_cptr16 = get_send_slot(args.raw_rax);
    std::uint16_t recv_cptr16 = get_recv_slot(args.raw_rax);
    std::uint64_t flags = args.flags;
    auto min_u8 = [](std::uint8_t a, std::uint8_t b) -> std::uint8_t { return a < b ? a : b; };
    std::uint8_t msg_len = min_u8(get_ipc_msglen(args.raw_rsi), 4);
    if (msg_len == 0 && (args.payload[0] || args.payload[1] || args.payload[2] || args.payload[3])) {
        msg_len = 4;
    }

    IpcRegisters in_regs{args.payload[0], args.payload[1], args.payload[2], args.payload[3]};

    // -------------------------------------------------------------
    // EndpointOp::Call & Transparent Interception Forwarding
    // -------------------------------------------------------------
    bool is_call = false;
    if (!resolved.slot->has_rights(CapRights::READ)) {
        is_call = (op != EndpointOp::Send);
    } else {
        is_call = (op == EndpointOp::Call) ||
                  (op != EndpointOp::Send &&
                   op != EndpointOp::ReplyRecv &&
                   op != EndpointOp::Recv &&
                   op != EndpointOp::Reply);
    }

    if (is_call) {
        if (!resolved.slot->has_rights(CapRights::WRITE)) {
            return SyscallResult(SYS_ERR_PERM, 0);
        }
        Baton* baton_to_lend = cur->get_active_baton();
        if (!baton_to_lend) {
            dprint("[KERNEL PANIC] Invariant violation: sys_call invoked without active baton!\n\r");
            while (true) { __asm__ volatile("cli; hlt"); }
        }

        // Fail-Fast Verification: send_cptr16 permissions
        if (send_cptr16 != COMPACT_CPTR_NULL) {
            if (!resolved.slot->has_rights(CapRights::GRANT)) {
                return SyscallResult(SYS_ERR_PERM, 0);
            }
            ResolvedSlot src_res = resolve_ipc_window_cptr(cur, cur->send_cnode_cptr, send_cptr16);
            if (src_res.error != 0 || !src_res.slot || src_res.slot->is_null()) {
                return SyscallResult(src_res.error != 0 ? src_res.error : SYS_ERR_INVALID, 0);
            }
            if (!has_rights(src_res.parent_rights, CapRights::WRITE)) {
                return SyscallResult(SYS_ERR_PERM, 0);
            }
            if (!src_res.slot->has_rights(CapRights::TRANSFER)) {
                return SyscallResult(SYS_ERR_PERM, 0);
            }
        }

        // SEND_NONBLOCK check
        bool block_forced = (flags & (IPC_FLAG_BLOCK | IPC_INVOKE_FLAG_BLOCK)) != 0;
        if (ep->get_mode() == ChannelMode::SEND_NONBLOCK && !block_forced) {
            if (!peer->has_recv_waiters()) {
                return SyscallResult(SYS_ERR_WOULDBLOCK, 0);
            }
        }

        cur->reply_grant_allowed = resolved.slot->has_rights(CapRights::GRANT);
        cur->saved_rax = args.raw_rax;
        cur->saved_rsi = args.raw_rsi;
        cur->ipc_data[0] = args.payload[0];
        cur->ipc_data[1] = args.payload[1];
        cur->ipc_data[2] = args.payload[2];
        cur->ipc_data[3] = args.payload[3];
        cur->ipc_msg_len = msg_len;
        cur->ipc_badge = resolved.slot->badge();
        cur->ipc_has_grant = resolved.slot->has_rights(CapRights::GRANT);
        cur->blocking_ep = ep;
        cur->ipc_error = 0;

        Thread* receiver = peer->pop_recv_waiter();
        if (receiver) {
            std::uint16_t receiver_recv_cptr16 = get_recv_slot(receiver->saved_rax);
            IpcRegisters out_regs{};
            std::uint64_t out_rsi = 0;
            auto res = perform_hybrid_cap_and_data_transfer(
                cur, receiver, resolved.slot, false, send_cptr16, receiver_recv_cptr16,
                args.raw_rsi, in_regs, resolved.slot->badge(), out_regs, out_rsi
            );
            if (res.rax != 0) {
                peer->push_front_recv_waiter(receiver);
                cur->blocking_ep = nullptr;
                return res;
            }

            receiver->ipc_data[0] = out_regs.rdx;
            receiver->ipc_data[1] = out_regs.r10;
            receiver->ipc_data[2] = out_regs.r8;
            receiver->ipc_data[3] = out_regs.r9;
            receiver->saved_rsi = out_rsi;
            receiver->saved_rax = 0;
            if (receiver->syscall_frame) {
                receiver->syscall_frame->rsi = out_rsi;
                receiver->syscall_frame->rdx = out_regs.rdx;
                receiver->syscall_frame->r10 = out_regs.r10;
                receiver->syscall_frame->r8  = out_regs.r8;
                receiver->syscall_frame->r9  = out_regs.r9;
            }

            // Link caller and callee
            receiver->reply_target = cur;
            cur->pending_server = receiver;

            // Hand-off baton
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
                cur->syscall_frame->rsi = cur->saved_rsi;
                cur->syscall_frame->rdx = cur->ipc_data[0];
                cur->syscall_frame->r10 = cur->ipc_data[1];
                cur->syscall_frame->r8  = cur->ipc_data[2];
                cur->syscall_frame->r9  = cur->ipc_data[3];
            }
            if (cur->ipc_error != 0) {
                int err = cur->ipc_error;
                cur->ipc_error = 0;
                return SyscallResult(err, 0);
            }
            if (cur->ipc_cancelled) {
                cur->ipc_cancelled = false;
                return SyscallResult(SYS_ERR_CANCELLED, 0);
            }
            return SyscallResult(cur->saved_rax, cur->ipc_data[0]);
        }

        // Server not waiting: Call 先行 -> Recv 到着
        cur->state = ThreadState::BlockedOnCall;
        cur->is_blocked = true;
        ep->add_send_waiter(cur);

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
            cur->syscall_frame->rsi = cur->saved_rsi;
            cur->syscall_frame->rdx = cur->ipc_data[0];
            cur->syscall_frame->r10 = cur->ipc_data[1];
            cur->syscall_frame->r8  = cur->ipc_data[2];
            cur->syscall_frame->r9  = cur->ipc_data[3];
        }
        if (cur->ipc_error != 0) {
            int err = cur->ipc_error;
            cur->ipc_error = 0;
            return SyscallResult(err, 0);
        }
        if (cur->ipc_cancelled) {
            cur->ipc_cancelled = false;
            return SyscallResult(SYS_ERR_CANCELLED, 0);
        }
        return SyscallResult(cur->saved_rax, cur->ipc_data[0]);
    }

    // -------------------------------------------------------------
    // EndpointOp::Send
    // -------------------------------------------------------------
    if (op == EndpointOp::Send) {
        if (!resolved.slot->has_rights(CapRights::WRITE)) {
            return SyscallResult(SYS_ERR_PERM, 0);
        }
        // Fail-Fast Verification: send_cptr16 permissions
        if (send_cptr16 != COMPACT_CPTR_NULL) {
            if (!resolved.slot->has_rights(CapRights::GRANT)) {
                return SyscallResult(SYS_ERR_PERM, 0);
            }
            ResolvedSlot src_res = resolve_ipc_window_cptr(cur, cur->send_cnode_cptr, send_cptr16);
            if (src_res.error != 0 || !src_res.slot || src_res.slot->is_null()) {
                return SyscallResult(src_res.error != 0 ? src_res.error : SYS_ERR_INVALID, 0);
            }
            if (!has_rights(src_res.parent_rights, CapRights::WRITE)) {
                return SyscallResult(SYS_ERR_PERM, 0);
            }
            if (!src_res.slot->has_rights(CapRights::TRANSFER)) {
                return SyscallResult(SYS_ERR_PERM, 0);
            }
        }

        bool block_forced = (flags & (IPC_FLAG_BLOCK | IPC_INVOKE_FLAG_BLOCK)) != 0;
        if (ep->get_mode() == ChannelMode::SEND_NONBLOCK && !block_forced) {
            if (!peer->has_recv_waiters()) {
                return SyscallResult(SYS_ERR_WOULDBLOCK, 0);
            }
        }

        cur->saved_rax = args.raw_rax;
        cur->saved_rsi = args.raw_rsi;
        cur->ipc_data[0] = args.payload[0];
        cur->ipc_data[1] = args.payload[1];
        cur->ipc_data[2] = args.payload[2];
        cur->ipc_data[3] = args.payload[3];
        cur->ipc_msg_len = msg_len;
        cur->ipc_badge = resolved.slot->badge();
        cur->ipc_has_grant = resolved.slot->has_rights(CapRights::GRANT);
        cur->blocking_ep = ep;
        cur->ipc_error = 0;

        Thread* receiver = peer->pop_recv_waiter();
        if (receiver) {
            std::uint16_t receiver_recv_cptr16 = get_recv_slot(receiver->saved_rax);
            IpcRegisters out_regs{};
            std::uint64_t out_rsi = 0;
            auto res = perform_hybrid_cap_and_data_transfer(
                cur, receiver, resolved.slot, false, send_cptr16, receiver_recv_cptr16,
                args.raw_rsi, in_regs, resolved.slot->badge(), out_regs, out_rsi
            );
            if (res.rax != 0) {
                peer->push_front_recv_waiter(receiver);
                cur->blocking_ep = nullptr;
                return res;
            }

            receiver->ipc_data[0] = out_regs.rdx;
            receiver->ipc_data[1] = out_regs.r10;
            receiver->ipc_data[2] = out_regs.r8;
            receiver->ipc_data[3] = out_regs.r9;
            receiver->saved_rsi = out_rsi;
            receiver->saved_rax = 0;
            if (receiver->syscall_frame) {
                receiver->syscall_frame->rsi = out_rsi;
                receiver->syscall_frame->rdx = out_regs.rdx;
                receiver->syscall_frame->r10 = out_regs.r10;
                receiver->syscall_frame->r8  = out_regs.r8;
                receiver->syscall_frame->r9  = out_regs.r9;
            }

            receiver->state = ThreadState::Ready;
            receiver->is_blocked = false;
            unblock_thread(receiver);
            if (receiver->get_active_baton()) {
                receiver->get_active_baton()->notify_if_runnable();
            }

            cur->blocking_ep = nullptr;
            return SyscallResult(0, 0);
        }

        // Receiver not waiting: block on send
        cur->state = ThreadState::BlockedOnSend;
        cur->is_blocked = true;
        ep->add_send_waiter(cur);

        if (peer->get_bound_notification()) {
            peer->get_bound_notification()->signal(peer->get_bound_badge());
        }

        std::uint64_t now = oz::x86_64::rdtsc();
        Baton* b = cur->get_active_baton();
        if (b && !b->is_infinite) {
            std::uint64_t slice = (now >= cur->last_switched_in) ? (now - cur->last_switched_in) : 0;
            std::uint64_t tsc_per_us = oz::x86_64::getTSCTicksPerUs();
            std::uint64_t consumed_us = slice / (tsc_per_us ? tsc_per_us : 1);
            if (b->remaining > consumed_us) b->remaining -= consumed_us;
            else b->remaining = 0;
            cartesianPushDown(b);
        }
        cur->sched_reason = SchedReason::BLOCKED;
        Kernel::instance().getScheduler().yieldToSchedulerBlocked(static_cast<Thread*>(cur), now);

        cur->blocking_ep = nullptr;
        if (cur->ipc_error != 0) {
            int err = cur->ipc_error;
            cur->ipc_error = 0;
            return SyscallResult(err, 0);
        }
        if (cur->ipc_cancelled) {
            cur->ipc_cancelled = false;
            return SyscallResult(SYS_ERR_CANCELLED, 0);
        }
        return SyscallResult(0, 0);
    }

    // -------------------------------------------------------------
    // EndpointOp::ReplyRecv, EndpointOp::Recv, EndpointOp::Reply
    // -------------------------------------------------------------
    if (op == EndpointOp::ReplyRecv || op == EndpointOp::Recv || op == EndpointOp::Reply) {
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

        // Phase 1: Reply Phase (only for ReplyRecv and Reply)
        if (op == EndpointOp::ReplyRecv || op == EndpointOp::Reply) {
            Thread* client = cur->reply_target;
            Baton* b_baton = cur->borrowed_baton;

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
                std::uint16_t client_recv_cptr16 = get_recv_slot(client->saved_rax);
                IpcRegisters out_regs{};
                std::uint64_t out_rsi = 0;
                auto res = perform_hybrid_cap_and_data_transfer(
                    cur, client, resolved.slot, true, send_cptr16, client_recv_cptr16,
                    args.raw_rsi, in_regs, 0, out_regs, out_rsi
                );
                if (res.rax != 0) {
                    return res;
                }

                client->ipc_data[0] = out_regs.rdx;
                client->ipc_data[1] = out_regs.r10;
                client->ipc_data[2] = out_regs.r8;
                client->ipc_data[3] = out_regs.r9;
                client->saved_rsi = out_rsi;
                client->saved_rax = client->ipc_error ? client->ipc_error : 0;
                if (client->syscall_frame) {
                    client->syscall_frame->rsi = out_rsi;
                    client->syscall_frame->rdx = out_regs.rdx;
                    client->syscall_frame->r10 = out_regs.r10;
                    client->syscall_frame->r8  = out_regs.r8;
                    client->syscall_frame->r9  = out_regs.r9;
                }

                // Return borrowed_baton to client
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

        // Phase 2: Recv Phase (only for ReplyRecv and Recv)
        bool recv_nonblock_wouldblock = false;
        if (op == EndpointOp::ReplyRecv || op == EndpointOp::Recv) {
            if (!resolved.slot->has_rights(CapRights::READ)) {
                if (client_to_switch && cur->own_baton == nullptr) {
                    Kernel::instance().getScheduler().performContextSwitch(cur, client_to_switch, oz::x86_64::rdtsc());
                }
                return SyscallResult(SYS_ERR_PERM, 0);
            }

            Thread* sender = peer ? peer->pop_send_waiter() : nullptr;
            if (sender) {
                std::uint16_t sender_send_cptr16 = get_send_slot(sender->saved_rax);
                IpcRegisters s_in_regs{sender->ipc_data[0], sender->ipc_data[1], sender->ipc_data[2], sender->ipc_data[3]};
                IpcRegisters s_out_regs{};
                std::uint64_t s_out_rsi = 0;
                auto res = perform_hybrid_cap_and_data_transfer(
                    sender, cur, nullptr, false, sender_send_cptr16, recv_cptr16,
                    sender->saved_rsi, s_in_regs, sender->ipc_badge, s_out_regs, s_out_rsi, sender->ipc_has_grant
                );
                if (res.rax != 0) {
                    sender->ipc_error = static_cast<int>(res.rax);
                    sender->saved_rax = res.rax;
                    sender->state = ThreadState::Ready;
                    sender->is_blocked = false;
                    unblock_thread(sender);
                } else {
                    cur->ipc_data[0] = s_out_regs.rdx;
                    cur->ipc_data[1] = s_out_regs.r10;
                    cur->ipc_data[2] = s_out_regs.r8;
                    cur->ipc_data[3] = s_out_regs.r9;
                    cur->saved_rsi = s_out_rsi;
                    cur->saved_rax = 0;
                    if (cur->syscall_frame) {
                        cur->syscall_frame->rsi = s_out_rsi;
                        cur->syscall_frame->rdx = s_out_regs.rdx;
                        cur->syscall_frame->r10 = s_out_regs.r10;
                        cur->syscall_frame->r8  = s_out_regs.r8;
                        cur->syscall_frame->r9  = s_out_regs.r9;
                    }

                    if (sender->state == ThreadState::BlockedOnCall) {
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
                    } else {
                        sender->saved_rax = 0;
                        sender->state = ThreadState::Ready;
                        sender->is_blocked = false;
                        unblock_thread(sender);
                    }

                    if (peer->has_send_waiters() && ep->get_bound_notification()) {
                        ep->get_bound_notification()->signal(ep->get_bound_badge());
                    }

                    if (action == NextAction::NONE) {
                        action = NextAction::YIELD_TO_SCHEDULER_BLOCKED;
                    }
                }
            } else {
                // No sender waiting
                bool block_forced = (flags & (IPC_FLAG_BLOCK | IPC_INVOKE_FLAG_BLOCK)) != 0;
                bool is_nonblock = (ep->get_mode() == ChannelMode::RECV_NONBLOCK) && !block_forced;
                if (is_nonblock) {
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
                    cur->saved_rax = args.raw_rax;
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
                return recv_nonblock_wouldblock ? SyscallResult(SYS_ERR_WOULDBLOCK, 0)
                                                : SyscallResult(cur->saved_rax, cur->ipc_data[0]);

            case NextAction::DIRECT_SWITCH_CLIENT: {
                if (client_to_switch) {
                    Kernel::instance().getScheduler().performContextSwitch(cur, client_to_switch, now);
                }
                cur->blocking_ep = nullptr;
                if (cur->syscall_frame) {
                    cur->syscall_frame->rsi = cur->saved_rsi;
                    cur->syscall_frame->rdx = cur->ipc_data[0];
                    cur->syscall_frame->r10 = cur->ipc_data[1];
                    cur->syscall_frame->r8  = cur->ipc_data[2];
                    cur->syscall_frame->r9  = cur->ipc_data[3];
                }
                if (cur->ipc_error != 0) {
                    int err = cur->ipc_error;
                    cur->ipc_error = 0;
                    return SyscallResult(err, 0);
                }
                if (cur->ipc_cancelled) {
                    cur->ipc_cancelled = false;
                    return SyscallResult(SYS_ERR_CANCELLED, 0);
                }
                if (recv_nonblock_wouldblock) {
                    return SyscallResult(SYS_ERR_WOULDBLOCK, 0);
                }
                return SyscallResult(cur->saved_rax, cur->ipc_data[0]);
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
                    cur->syscall_frame->rsi = cur->saved_rsi;
                    cur->syscall_frame->rdx = cur->ipc_data[0];
                    cur->syscall_frame->r10 = cur->ipc_data[1];
                    cur->syscall_frame->r8  = cur->ipc_data[2];
                    cur->syscall_frame->r9  = cur->ipc_data[3];
                }
                if (cur->ipc_error != 0) {
                    int err = cur->ipc_error;
                    cur->ipc_error = 0;
                    return SyscallResult(err, 0);
                }
                if (cur->ipc_cancelled) {
                    cur->ipc_cancelled = false;
                    return SyscallResult(SYS_ERR_CANCELLED, 0);
                }
                return SyscallResult(cur->saved_rax, cur->ipc_data[0]);
            }

            case NextAction::YIELD_TO_SCHEDULER_ORPHANED: {
                cur->sched_reason = SchedReason::ORPHANED;
                Kernel::instance().getScheduler().yieldToSchedulerBlocked(static_cast<Thread*>(cur), now, orphaned_b);
                return SyscallResult(0, 0);
            }

            default:
                return SyscallResult(0, 0);
        }
    }

    return SyscallResult(SYS_ERR_INVALID, 0);
}

SyscallResult dispatch_endpoint_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::ChannelEndpoint) {
        return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
    }
    auto* cur = static_cast<Thread*>(ctx);
    if (!cur) return SyscallResult(SYS_ERR_INVALID, 0);
    return handle_user_ipc_call(cur, resolved, args);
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
        case CapType::CSpaceCap:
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
