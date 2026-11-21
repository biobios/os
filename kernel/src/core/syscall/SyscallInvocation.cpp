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

SyscallResult dispatch_cnode_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || (resolved.slot->type() != CapType::CNode && resolved.slot->type() != CapType::CSpaceCap)) {
        return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
    }
    auto* cnode = (resolved.slot->type() == CapType::CNode) ? reinterpret_cast<CNode*>(resolved.slot->data[0]) : nullptr;
    if (!cnode && resolved.slot->type() == CapType::CNode) return SyscallResult(SYS_ERR_INVALID, 0);

    auto resolve_dest = [&](std::uint64_t cptr) -> ResolvedSlot {
        if (args.receiver_cptr != CPTR_ROOT && args.receiver_cptr != 0) {
            if (resolved.slot->type() == CapType::CSpaceCap) {
                auto* cs_cap = reinterpret_cast<CSpaceCap*>(resolved.slot->data[0]);
                if (cs_cap && cs_cap->getCSpace() && cptr < CSpace::MAX_CAPS) {
                    Capability* slot = cs_cap->getCSpace()->getSlot(static_cast<CapID>(cptr));
                    if (slot) return {nullptr, slot, CapRights::ALL, 0};
                }
            } else if (resolved.slot->type() == CapType::CNode) {
                auto res = resolve_cslot(*resolved.slot, cptr);
                if (res.error == 0 && res.slot) return res;
            }
        }
        return resolve_cslot(ctx, cptr);
    };

    auto resolve_src = [&](std::uint64_t cptr) -> ResolvedSlot {
        if (args.receiver_cptr != CPTR_ROOT && args.receiver_cptr != 0) {
            if (resolved.slot->type() == CapType::CNode) {
                auto res = resolve_cslot(*resolved.slot, cptr);
                if (res.error == 0 && res.slot) return res;
            }
        }
        return resolve_cslot(ctx, cptr);
    };

    auto op = static_cast<CNodeOp>(args.op);
    switch (op) {
        case CNodeOp::Copy: {
            // payload[0] = dest_cptr, payload[1] = src_cptr, payload[2] = rights
            ResolvedSlot res_dest = resolve_dest(args.payload[0]);
            if (res_dest.error != 0) return SyscallResult(res_dest.error, 0);
            if (!res_dest.slot || !res_dest.slot->is_null()) return SyscallResult(SYS_ERR_BUSY, 0);
            if (!has_rights(res_dest.parent_rights, CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);

            auto res_src = resolve_src(args.payload[1]);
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
            ResolvedSlot res_dest = resolve_dest(args.payload[0]);
            if (res_dest.error != 0) return SyscallResult(res_dest.error, 0);
            if (!res_dest.slot || !res_dest.slot->is_null()) return SyscallResult(SYS_ERR_BUSY, 0);
            if (!has_rights(res_dest.parent_rights, CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);

            auto res_src = resolve_src(args.payload[1]);
            if (res_src.error != 0) return SyscallResult(res_src.error, 0);
            if (!res_src.slot || res_src.slot->is_null()) return SyscallResult(SYS_ERR_INVALID, 0);
            if (!res_src.slot->has_rights(CapRights::DUPLICATE)) return SyscallResult(SYS_ERR_PERM, 0);

            CapRights new_rights = static_cast<CapRights>(args.payload[2]);
            std::uint64_t badge = args.payload[3];

            if (badge != 0) {
                if (res_src.slot->type() != CapType::ChannelEndpoint && res_src.slot->type() != CapType::Notification) {
                    return SyscallResult(SYS_ERR_INVALID, 0);
                }
                if (res_src.slot->badge() != 0) {
                    return SyscallResult(SYS_ERR_PERM, 0);
                }
            }

            if (!cap_copy_slot(res_dest.slot, res_src.slot, new_rights, badge, badge != 0)) {
                return SyscallResult(SYS_ERR_INVALID, 0);
            }
            return SyscallResult(0, 0);
        }

        case CNodeOp::Move: {
            // payload[0] = dest_cptr, payload[1] = src_cptr
            ResolvedSlot res_dest = resolve_dest(args.payload[0]);
            if (res_dest.error != 0) return SyscallResult(res_dest.error, 0);
            if (!res_dest.slot || !res_dest.slot->is_null()) return SyscallResult(SYS_ERR_BUSY, 0);
            if (!has_rights(res_dest.parent_rights, CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);

            auto res_src = resolve_src(args.payload[1]);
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
            ResolvedSlot res_dest = resolve_dest(args.payload[0]);
            if (res_dest.error != 0) return SyscallResult(res_dest.error, 0);
            if (!res_dest.slot || !res_dest.slot->is_null()) return SyscallResult(SYS_ERR_BUSY, 0);
            if (!has_rights(res_dest.parent_rights, CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);

            auto res_src = resolve_src(args.payload[1]);
            if (res_src.error != 0) return SyscallResult(res_src.error, 0);
            if (!res_src.slot || res_src.slot->is_null()) return SyscallResult(SYS_ERR_INVALID, 0);
            if (!res_src.slot->has_rights(CapRights::TRANSFER) && !res_src.slot->has_rights(CapRights::WRITE)) {
                return SyscallResult(SYS_ERR_PERM, 0);
            }
            if (!has_rights(res_src.parent_rights, CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);

            std::uint64_t badge = args.payload[2];
            if (badge != 0) {
                if (res_src.slot->type() != CapType::ChannelEndpoint && res_src.slot->type() != CapType::Notification) {
                    return SyscallResult(SYS_ERR_INVALID, 0);
                }
                if (res_src.slot->badge() != 0) {
                    return SyscallResult(SYS_ERR_PERM, 0);
                }
            }

            if (!cdt_move_slot(res_dest.slot, res_src.slot)) return SyscallResult(SYS_ERR_INVALID, 0);
            if (badge != 0) {
                res_dest.slot->set_badge(badge);
            }
            return SyscallResult(0, 0);
        }

        case CNodeOp::Delete: {
            // payload[0] = target_cptr
            auto res = resolve_src(args.payload[0]);
            if (res.error != 0) return SyscallResult(res.error, 0);
            if (!res.slot || res.slot->is_null()) return SyscallResult(SYS_ERR_INVALID, 0);
            if (!has_rights(res.parent_rights, CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);

            cdt_remove_and_reparent(res.slot);
            handleSelfDestructionIfNeeded(static_cast<Thread*>(ctx));
            return SyscallResult(0, 0);
        }

        case CNodeOp::Revoke: {
            // payload[0] = target_cptr
            auto res = resolve_src(args.payload[0]);
            if (res.error != 0) return SyscallResult(res.error, 0);
            if (!res.slot || res.slot->is_null()) return SyscallResult(SYS_ERR_INVALID, 0);
            if (!res.slot->has_rights(CapRights::REVOKE)) return SyscallResult(SYS_ERR_PERM, 0);

            cdt_revoke_subtree(res.slot);
            handleSelfDestructionIfNeeded(static_cast<Thread*>(ctx));
            return SyscallResult(0, 0);
        }

        case CNodeOp::Swap: {
            // payload[0] = cptr_a, payload[1] = cptr_b
            auto res_a = resolve_src(args.payload[0]);
            if (res_a.error != 0) return SyscallResult(res_a.error, 0);
            if (!res_a.slot) return SyscallResult(SYS_ERR_INVALID, 0);
            if (!has_rights(res_a.parent_rights, CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);

            auto res_b = resolve_src(args.payload[1]);
            if (res_b.error != 0) return SyscallResult(res_b.error, 0);
            if (!res_b.slot) return SyscallResult(SYS_ERR_INVALID, 0);
            if (!has_rights(res_b.parent_rights, CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);

            if (!res_a.slot->is_null() && !res_a.slot->has_rights(CapRights::TRANSFER) && !res_a.slot->has_rights(CapRights::WRITE)) {
                return SyscallResult(SYS_ERR_PERM, 0);
            }
            if (!res_b.slot->is_null() && !res_b.slot->has_rights(CapRights::TRANSFER) && !res_b.slot->has_rights(CapRights::WRITE)) {
                return SyscallResult(SYS_ERR_PERM, 0);
            }

            if (!cdt_swap_slots(res_a.slot, res_b.slot)) {
                return SyscallResult(SYS_ERR_INVALID, 0);
            }
            return SyscallResult(0, 0);
        }

        case CNodeOp::SetGuard: {
            if (!cnode) return SyscallResult(SYS_ERR_INVALID, 0);
            // payload[0] = target_cptr, payload[1] = guard_val, payload[2] = guard_size
            auto res = resolve_src(args.payload[0]);
            if (res.error != 0) return SyscallResult(res.error, 0);
            if (!res.slot || res.slot->type() != CapType::CNode) return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
            if (!has_rights(res.parent_rights, CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);
            if (args.payload[2] > 64) return SyscallResult(SYS_ERR_INVALID, 0);

            res.slot->data[1] = args.payload[1];
            res.slot->data[2] = args.payload[2] & 0xFF;
            return SyscallResult(0, 0);
        }

        case CNodeOp::Identify: {
            // payload[0] = target_cptr, payload[1] = user_info_ptr
            auto res = resolve_src(args.payload[0]);
            if (res.error != 0) return SyscallResult(res.error, 0);
            if (!res.slot || res.slot->is_null()) return SyscallResult(SYS_ERR_INVALID, 0);
            if (!is_user_buffer(args.payload[1], sizeof(CapInfo))) return SyscallResult(SYS_ERR_INVALID, 0);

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
                auto* pt = res.slot->pagetable_object();
                if (pt) info.level = pt->level();
                info.size = 4096;
            } else if (res.slot->type() == CapType::UntypedMemory) {
                info.size = res.slot->untyped_size();
            }

            utils::memcpy(reinterpret_cast<void*>(args.payload[1]), &info, sizeof(CapInfo));
            return SyscallResult(0, 0);
        }

        case CNodeOp::Write: {
            // payload[0] = user_str_ptr
            if (!is_user_address(args.payload[0])) return SyscallResult(SYS_ERR_INVALID, 0);
            const char* str = reinterpret_cast<const char*>(args.payload[0]);
            constexpr std::size_t MAX_DEBUG_LEN = 4096;
            for (std::size_t i = 0; i < MAX_DEBUG_LEN; ++i) {
                if (!is_user_address(args.payload[0] + i)) break;
                char c = str[i];
                if (c == '\0') break;
                char buf[2] = {c, '\0'};
                dprint(buf);
            }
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
                if (!target_ctx->root_cslot.is_null()) {
                    cdt_remove_and_reparent(&target_ctx->root_cslot);
                    target_ctx->root_cslot.clear_without_release();
                }
                if (!cap_copy_slot(&target_ctx->root_cslot, root_res.slot, root_res.slot->rights())) {
                    return SyscallResult(SYS_ERR_INVALID, 0);
                }
                target_cs = nullptr;
            } else {
                return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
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

        case TCBOp::BindBaton: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);
            Thread* cur_t = ctx ? static_cast<Thread*>(ctx) : nullptr;
            if (cur_t && cur_t->is_irq_handling()) {
                return SyscallResult(static_cast<std::uint64_t>(SYS_ERR_INVALID_STATE), 0);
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
                if (old_b && (target_thread->state == ThreadState::BlockedOnSend ||
                              target_thread->state == ThreadState::BlockedOnCall ||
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
                return SyscallResult(0, 0);
            }

            auto baton_res = resolve_cslot(ctx, baton_cptr);
            if (baton_res.error != 0) return SyscallResult(baton_res.error, 0);
            if (!baton_res.slot || baton_res.slot->type() != CapType::Baton) return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
            if (!baton_res.slot->has_rights(CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);

            Baton* new_baton = reinterpret_cast<Baton*>(baton_res.slot->data[0]);
            if (!new_baton) return SyscallResult(SYS_ERR_INVALID, 0);
            if (new_baton->is_irq_baton) {
                return SyscallResult(static_cast<std::uint64_t>(SYS_ERR_INVALID), 0);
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
            if (t->state == ThreadState::BlockedOnRecv || t->state == ThreadState::BlockedOnSend ||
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

            return SyscallResult(0, 0);
        }

        case TCBOp::GetId: {
            if (!resolved.slot->has_rights(CapRights::READ)) return SyscallResult(SYS_ERR_PERM, 0);
            std::uintptr_t out_addr = args.payload[0];
            if (!is_user_buffer(out_addr, sizeof(std::uint64_t))) return SyscallResult(SYS_ERR_INVALID, 0);
            if (out_addr % alignof(std::uint64_t) != 0) return SyscallResult(SYS_ERR_INVALID, 0);
            std::uint64_t id = target_ctx->id;
            utils::memcpy(reinterpret_cast<void*>(out_addr), &id, sizeof(std::uint64_t));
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

        case NotifOp::UnbindParent: {
            if (!resolved.slot->has_rights(CapRights::WRITE)) return SyscallResult(SYS_ERR_PERM, 0);
            notif->unbind_parent();
            return SyscallResult(0, 0);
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

            if (type == ObjectType::CNode) {
                if (size_bits == 0 || size_bits > MAX_CNODE_SIZE_BITS) {
                    return SyscallResult(SYS_ERR_INVALID, 0);
                }
            }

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
            std::uint64_t size_or_arg = args.payload[1];
            std::uint64_t dest_packed = args.payload[2];
            std::size_t count = args.payload[3];

            if (count == 0) return SyscallResult(SYS_ERR_INVALID, 0);

            CapID target_cs_id = static_cast<CapID>(dest_packed >> 32);
            CapID start_slot = static_cast<CapID>(dest_packed & 0xFFFFFFFF);

            bool is_cnode_target = false;
            CNode* target_cnode = nullptr;
            CSpace* target_cs = nullptr;

            if (target_cs_id == 0) {
                auto dest_res = resolve_cslot(ctx, dest_packed);
                if (dest_res.error == 0 && dest_res.slot && dest_res.slot->type() == CapType::CNode) {
                    if (!dest_res.slot->has_rights(CapRights::WRITE)) {
                        return SyscallResult(SYS_ERR_PERM, 0);
                    }
                    is_cnode_target = true;
                    target_cnode = reinterpret_cast<CNode*>(dest_res.slot->data[0]);
                }
            }

            if (!is_cnode_target) {
                CSpace* current_cs = ctx ? ctx->cspace : nullptr;
                if (!current_cs) return SyscallResult(SYS_ERR_INVALID, 0);
                target_cs = resolve_target_cspace(current_cs, target_cs_id);
                if (!target_cs) return SyscallResult(SYS_ERR_PERM, 0);

                if (count > CSpace::MAX_CAPS || start_slot == 0 || start_slot >= CSpace::MAX_CAPS) {
                    return SyscallResult(SYS_ERR_INVALID, 0);
                }
                if (count > CSpace::MAX_CAPS - start_slot) return SyscallResult(SYS_ERR_INVALID, 0);

                std::uint32_t end_slot = start_slot + count - 1;
                if (!(end_slot < CAP_RESERVED_SYSTEM_START || start_slot > CAP_RESERVED_SYSTEM_END)) {
                    return SyscallResult(SYS_ERR_INVALID, 0);
                }
                if (!target_cs->is_range_null(start_slot, count)) {
                    return SyscallResult(SYS_ERR_BUSY, 0);
                }
            } else {
                if (!target_cnode) return SyscallResult(SYS_ERR_INVALID, 0);
                if (count > target_cnode->slot_count()) return SyscallResult(SYS_ERR_INVALID, 0);
                for (std::size_t i = 0; i < count; ++i) {
                    Capability* s = target_cnode->getSlot(i);
                    if (!s || !s->is_null()) return SyscallResult(SYS_ERR_BUSY, 0);
                }
            }

            auto get_target_slot = [&](std::size_t i) -> Capability* {
                if (is_cnode_target) return target_cnode->getSlot(i);
                return target_cs->getSlot(start_slot + i);
            };

            if (type != ObjectType::Frame &&
                type != ObjectType::UntypedMemory &&
                type != ObjectType::TCB &&
                type != ObjectType::ChannelEndpoint &&
                type != ObjectType::Notification &&
                type != ObjectType::Baton &&
                type != ObjectType::CSpaceCap &&
                type != ObjectType::CNode) {
                return SyscallResult(SYS_ERR_INVALID, 0);
            }

            if (type == ObjectType::ChannelEndpoint && (count % 2) != 0) {
                return SyscallResult(SYS_ERR_INVALID, 0);
            }
            if (type == ObjectType::UntypedMemory) {
                if (size_or_arg == 0 || (size_or_arg % 4096) != 0) {
                    return SyscallResult(SYS_ERR_INVALID, 0);
                }
            } else if (type == ObjectType::Frame) {
                if (size_or_arg != 0 && size_or_arg != 4096) {
                    return SyscallResult(SYS_ERR_INVALID, 0);
                }
                size_or_arg = 4096;
            } else if (type == ObjectType::CNode) {
                if (size_or_arg == 0 || size_or_arg > MAX_CNODE_SIZE_BITS) {
                    return SyscallResult(SYS_ERR_INVALID, 0);
                }
            }

            if (ut_slot->untyped_is_device()) {
                if (type != ObjectType::Frame && type != ObjectType::UntypedMemory) {
                    return SyscallResult(SYS_ERR_INVALID, 0);
                }
            }

            if (!untyped_can_allocate_bulk(ut_slot, type, size_or_arg, count)) {
                return SyscallResult(SYS_ERR_NO_MEMORY, 0);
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
                    init_kernel_object_slot(s0, end0, CapRights::ALL);
                    init_kernel_object_slot(s1, end1, CapRights::ALL);
                    cdt_insert_child(ut_slot, s0);
                    cdt_insert_child(ut_slot, s1);
                }
            } else if (type == ObjectType::CSpaceCap) {
                for (std::size_t i = 0; i < count; ++i) {
                    std::uintptr_t cs_phys = 0;
                    void* cs_mem = untyped_allocate_bytes(ut_slot, sizeof(CSpace), alignof(CSpace), cs_phys);
                    CSpace* child_cspace = new (cs_mem) CSpace();
                    CSpaceCap* cs_cap_obj = untyped_allocate_object<CSpaceCap>(ut_slot, child_cspace, false, true);
                    Capability* s = get_target_slot(i);
                    init_kernel_object_slot(s, cs_cap_obj, CapRights::ALL);
                    cdt_insert_child(ut_slot, s);
                }
            } else if (type == ObjectType::UntypedMemory) {
                for (std::size_t i = 0; i < count; ++i) {
                    std::uintptr_t sub_phys = 0;
                    untyped_allocate_bytes(ut_slot, size_or_arg, 4096, sub_phys);
                    Capability* s = get_target_slot(i);
                    init_untyped_slot(s, sub_phys, size_or_arg, ut_slot->untyped_is_device());
                    cdt_insert_child(ut_slot, s);
                }
            } else if (type == ObjectType::TCB) {
                for (std::size_t i = 0; i < count; ++i) {
                    TCB* tcb = untyped_retype_tcb(ut_slot);
                    Capability* s = get_target_slot(i);
                    init_kernel_object_slot(s, tcb, CapRights::ALL);
                    cdt_insert_child(ut_slot, s);
                }
            } else if (type == ObjectType::Notification) {
                for (std::size_t i = 0; i < count; ++i) {
                    Notification* notif = untyped_allocate_object<Notification>(ut_slot, true);
                    Capability* s = get_target_slot(i);
                    init_kernel_object_slot(s, notif, CapRights::ALL);
                    cdt_insert_child(ut_slot, s);
                }
            } else if (type == ObjectType::Baton) {
                for (std::size_t i = 0; i < count; ++i) {
                    Baton* baton = untyped_allocate_object<Baton>(ut_slot, true);
                    Capability* s = get_target_slot(i);
                    init_kernel_object_slot(s, baton, CapRights::ALL);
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
            return SyscallResult(0, 0);
        }

        case UntypedOp::CreateChannel: {
            CSpace* current_cs = ctx ? ctx->cspace : nullptr;
            if (!current_cs) return SyscallResult(SYS_ERR_INVALID, 0);

            CapID target_cs0_id = static_cast<CapID>(args.payload[0] >> 32);
            CapID slot0 = static_cast<CapID>(args.payload[0] & 0xFFFFFFFF);
            CapID target_cs1_id = static_cast<CapID>(args.payload[1] >> 32);
            CapID slot1 = static_cast<CapID>(args.payload[1] & 0xFFFFFFFF);
            std::uint64_t modes_raw = args.payload[2];

            if (ut_slot->untyped_is_device()) return SyscallResult(SYS_ERR_INVALID, 0);

            CSpace* cs0 = resolve_target_cspace(current_cs, target_cs0_id);
            if (!cs0) return SyscallResult(SYS_ERR_PERM, 0);
            CSpace* cs1 = resolve_target_cspace(current_cs, target_cs1_id);
            if (!cs1) return SyscallResult(SYS_ERR_PERM, 0);

            if (slot0 == 0 || slot0 >= CSpace::MAX_CAPS || slot1 == 0 || slot1 >= CSpace::MAX_CAPS) {
                return SyscallResult(SYS_ERR_INVALID, 0);
            }
            if (is_reserved_system_slot(slot0) || is_reserved_system_slot(slot1)) {
                return SyscallResult(SYS_ERR_INVALID, 0);
            }
            if (cs0 == cs1 && slot0 == slot1) {
                return SyscallResult(SYS_ERR_INVALID, 0);
            }

            Capability* s0 = cs0->getSlot(slot0);
            Capability* s1 = cs1->getSlot(slot1);
            if (!s0 || !s0->is_null() || !s1 || !s1->is_null()) {
                return SyscallResult(SYS_ERR_BUSY, 0);
            }

            ChannelMode mode0 = static_cast<ChannelMode>(modes_raw & 0xFFFFFFFF);
            ChannelMode mode1 = static_cast<ChannelMode>(modes_raw >> 32);
            if (!is_valid_channel_pair(mode0, mode1)) {
                return SyscallResult(SYS_ERR_INVALID, 0);
            }

            if (!untyped_can_allocate_bulk(ut_slot, ObjectType::ChannelEndpoint, 0, 2)) {
                return SyscallResult(SYS_ERR_NO_MEMORY, 0);
            }

            if (!sys_channel_create(ut_slot, cs0, slot0, cs1, slot1, mode0, mode1)) {
                return SyscallResult(SYS_ERR_INVALID, 0);
            }
            return SyscallResult(0, 0);
        }

        case UntypedOp::CreatePageTable: {
            CSpace* current_cs = ctx ? ctx->cspace : nullptr;
            if (!current_cs) return SyscallResult(SYS_ERR_INVALID, 0);

            std::uint64_t frame_cap_id = args.payload[0];
            std::uint32_t level = static_cast<std::uint32_t>(args.payload[1]);
            CapID target_cs_id = static_cast<CapID>(args.payload[2]);
            CapID target_slot = static_cast<CapID>(args.payload[3]);

            if (level < 1 || level > 4) return SyscallResult(SYS_ERR_INVALID, 0);
            if (target_slot == 0 || target_slot >= CSpace::MAX_CAPS) return SyscallResult(SYS_ERR_INVALID, 0);
            if (is_reserved_system_slot(target_slot)) return SyscallResult(SYS_ERR_INVALID, 0);

            CSpace* target_cs = resolve_target_cspace(current_cs, target_cs_id);
            if (!target_cs) return SyscallResult(SYS_ERR_PERM, 0);

            Capability* target_slot_cap = target_cs->getSlot(target_slot);
            if (!target_slot_cap || !target_slot_cap->is_null()) {
                return SyscallResult(SYS_ERR_BUSY, 0);
            }

            if (ut_slot->untyped_is_device()) return SyscallResult(SYS_ERR_INVALID, 0);

            auto frame_res = resolve_cslot(ctx, frame_cap_id);
            if (frame_res.error != 0) return SyscallResult(frame_res.error, 0);
            Capability* frame_slot = frame_res.slot;
            if (!PageTableObject::validate_backing_frame(frame_slot)) {
                return SyscallResult(SYS_ERR_INVALID, 0);
            }

            std::size_t saved_watermark = ut_slot->untyped_watermark();
            auto* pt_obj = untyped_allocate_object<PageTableObject>(ut_slot, static_cast<std::uint8_t>(level));
            if (!pt_obj) {
                ut_slot->set_untyped_watermark(saved_watermark);
                return SyscallResult(SYS_ERR_NO_MEMORY, 0);
            }

            pt_obj->bind_backing_frame(frame_slot, static_cast<std::uint8_t>(level));
            init_pagetable_object_slot(target_slot_cap, pt_obj, static_cast<std::uint8_t>(level));
            cdt_insert_child(ut_slot, target_slot_cap);
            return SyscallResult(0, 0);
        }

        case UntypedOp::CreateIRQBaton: {
            CSpace* current_cs = ctx ? ctx->cspace : nullptr;
            if (!current_cs) return SyscallResult(SYS_ERR_INVALID, 0);

            std::uint64_t ctrl_cap_id = args.payload[0];
            std::uint64_t budget = args.payload[1];
            CapID target_cs_id = static_cast<CapID>(args.payload[2]);
            CapID target_slot = static_cast<CapID>(args.payload[3]);

            if (target_slot == 0 || target_slot >= CSpace::MAX_CAPS) return SyscallResult(SYS_ERR_INVALID, 0);
            if (is_reserved_system_slot(target_slot)) return SyscallResult(SYS_ERR_INVALID, 0);

            auto ctrl_res = resolve_cslot(ctx, ctrl_cap_id);
            if (ctrl_res.error != 0) return SyscallResult(ctrl_res.error, 0);
            if (!ctrl_res.slot || ctrl_res.slot->type() != CapType::IRQBatonControl) {
                return SyscallResult(SYS_ERR_PERM, 0);
            }

            if (ut_slot->untyped_is_device()) return SyscallResult(SYS_ERR_INVALID, 0);

            CSpace* target_cs = resolve_target_cspace(current_cs, target_cs_id);
            if (!target_cs) return SyscallResult(SYS_ERR_PERM, 0);

            Capability* slot = target_cs->getSlot(target_slot);
            if (!slot || !slot->is_null()) {
                return SyscallResult(SYS_ERR_BUSY, 0);
            }

            if (!untyped_can_allocate_bulk(ut_slot, ObjectType::Baton, sizeof(Baton), 1)) {
                return SyscallResult(SYS_ERR_NO_MEMORY, 0);
            }

            Baton* baton = untyped_allocate_object<Baton>(ut_slot, true);
            if (!baton) return SyscallResult(SYS_ERR_NO_MEMORY, 0);

            baton->is_irq_baton = true;
            baton->remaining = budget;
            baton->quantum = budget;
            baton->state = BatonState::READY;

            init_kernel_object_slot(slot, baton, CapRights::ALL);
            cdt_insert_child(ut_slot, slot);
            return SyscallResult(0, 0);
        }

        case UntypedOp::CreateIRQHandler: {
            CSpace* current_cs = ctx ? ctx->cspace : nullptr;
            if (!current_cs) return SyscallResult(SYS_ERR_INVALID, 0);

            std::uint8_t vector = static_cast<std::uint8_t>(args.payload[0]);
            std::uint64_t ep_or_notif_cap = args.payload[1];
            CapID target_cs_id = static_cast<CapID>(args.payload[2]);
            CapID target_slot = static_cast<CapID>(args.payload[3]);

            if (vector < 0x30 || vector > 0x4F) {
                return SyscallResult(SYS_ERR_INVALID, 0);
            }
            if (oz::irq::getHandler(vector) != nullptr && oz::irq::getHandler(vector)->isRegistered()) {
                return SyscallResult(SYS_ERR_BUSY, 0);
            }

            if (target_slot == 0 || target_slot >= CSpace::MAX_CAPS) return SyscallResult(SYS_ERR_INVALID, 0);
            if (is_reserved_system_slot(target_slot)) return SyscallResult(SYS_ERR_INVALID, 0);

            CSpace* target_cs = resolve_target_cspace(current_cs, target_cs_id);
            if (!target_cs) return SyscallResult(SYS_ERR_PERM, 0);

            Capability* target_slot_cap = target_cs->getSlot(target_slot);
            if (!target_slot_cap || !target_slot_cap->is_null()) {
                return SyscallResult(SYS_ERR_BUSY, 0);
            }

            IRQHandler& handler = oz::g_irq_handlers[vector];
            handler.vector = vector;
            handler.unregisterAndReset();

            if (ep_or_notif_cap != 0 && ep_or_notif_cap != INVALID_CAP_ID) {
                auto target_res = resolve_cslot(ctx, ep_or_notif_cap);
                if (target_res.error == 0 && target_res.slot && !target_res.slot->is_null()) {
                    if (target_res.slot->type() == CapType::ChannelEndpoint) {
                        handler.setNotificationEndpoint(static_cast<ChannelEndpoint*>(target_res.slot->object()));
                    } else if (target_res.slot->type() == CapType::Notification) {
                        handler.setNotification(static_cast<Notification*>(target_res.slot->object()), target_res.slot->badge());
                    }
                }
            }
            handler.registerHandler();

            init_irq_handler_slot(target_slot_cap, vector, &handler);
            cdt_insert_child(ut_slot, target_slot_cap);
            return SyscallResult(0, 0);
        }

        case UntypedOp::Revoke: {
            if (!ut_slot->has_rights(CapRights::REVOKE)) {
                return SyscallResult(SYS_ERR_PERM, 0);
            }
            cdt_revoke_subtree(ut_slot);
            handleSelfDestructionIfNeeded(static_cast<Thread*>(ctx));
            return SyscallResult(0, 0);
        }

        default:
            return SyscallResult(SYS_ERR_INVALID, 0);
    }
}

SyscallResult dispatch_baton_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::Baton) {
        return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
    }
    auto* baton = reinterpret_cast<Baton*>(resolved.slot->data[0]);
    if (!baton) return SyscallResult(SYS_ERR_INVALID, 0);

    auto op = static_cast<BatonOp>(args.op);
    switch (op) {
        case BatonOp::Switch:
            return sys_baton_switch_handler(resolved.slot, args.payload[0]);

        case BatonOp::Inject:
            return sys_baton_inject_handler(resolved.slot, args.payload[0]);

        case BatonOp::SetBudget:
            return sys_baton_set_budget_handler(resolved.slot, args.payload[0]);

        case BatonOp::BindNotif:
            return sys_baton_bind_notification_handler(ctx, resolved.slot, args.payload[0], args.payload[1]);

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

        case IRQOp::Wait: {
            if (!resolved.slot->has_rights(CapRights::ACK_WAIT)) return SyscallResult(SYS_ERR_PERM, 0);
            Thread* current = static_cast<Thread*>(ctx);
            if (!current) return SyscallResult(SYS_ERR_INVALID, 0);

            auto baton_res = resolve_cslot(ctx, args.payload[0]);
            if (baton_res.error != 0) return SyscallResult(baton_res.error, 0);
            if (!baton_res.slot || baton_res.slot->type() != CapType::Baton || !baton_res.slot->has_rights(CapRights::USE)) {
                return SyscallResult(SYS_ERR_INVALID, 0);
            }
            Baton* next_irq_baton = reinterpret_cast<Baton*>(baton_res.slot->data[0]);
            if (!next_irq_baton) return SyscallResult(SYS_ERR_INVALID, 0);

            if (!next_irq_baton->is_irq_baton) {
                return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
            }
            if (next_irq_baton->thread && next_irq_baton->thread != current) {
                return SyscallResult(SYS_ERR_BUSY, 0);
            }
            if (handler.handler_thread && handler.handler_thread != current) {
                return SyscallResult(SYS_ERR_BUSY, 0);
            }

            bool was_handling_irq = false;
            Baton* prev_borrowed = current->borrowed_baton;

            if (prev_borrowed) {
                if (!prev_borrowed->is_irq_baton) {
                    return SyscallResult(SYS_ERR_INVALID_STATE, 0);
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
                    return SyscallResult(0, 0);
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

                    return SyscallResult(0, 0);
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
            bool has_grant_reply = sender_ep_cap && (sender_ep_cap->has_rights(CapRights::GRANT_REPLY) || sender_ep_cap->has_rights(CapRights::GRANT));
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
            if (!is_reply) {
                return SyscallResult(SYS_ERR_BUSY, 0);
            }
            cdt_remove_and_reparent(src_res.slot);
            cap_transferred = false;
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
    cur->ipc_cancelled = false;
    cur->ipc_error = 0;

    auto op = static_cast<EndpointOp>(args.op);
    Capability* sender_ep_slot = resolved.slot;
    ChannelEndpoint* ep = nullptr;
    ChannelEndpoint* peer = nullptr;

    if (sender_ep_slot && sender_ep_slot->type() == CapType::ChannelEndpoint) {
        ep = reinterpret_cast<ChannelEndpoint*>(sender_ep_slot->data[0]);
        if (ep && !ep->is_peer_closed()) {
            peer = ep->get_peer();
        }
    } else if (op == EndpointOp::Reply) {
        // ep_cap == 0 / null slot is valid on Reply
        if (cur->reply_target && cur->reply_target->blocking_ep) {
            ChannelEndpoint* srv_ep = cur->reply_target->blocking_ep->get_peer();
            if (cur->cspace) {
                for (std::size_t i = 0; i < CSpace::MAX_CAPS; ++i) {
                    Capability* s = cur->cspace->getSlot(i);
                    if (s && s->type() == CapType::ChannelEndpoint &&
                        reinterpret_cast<ChannelEndpoint*>(s->data[0]) == srv_ep) {
                        sender_ep_slot = s;
                        break;
                    }
                }
            }
        }
    } else {
        return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
    }

    if (op != EndpointOp::Reply) {
        if (!ep || ep->is_peer_closed() || !peer) {
            return SyscallResult(SYS_ERR_INVALID, 0);
        }
    }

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
    if (sender_ep_slot && !sender_ep_slot->has_rights(CapRights::READ)) {
        is_call = (op != EndpointOp::Send);
    } else {
        is_call = (op == EndpointOp::Call) ||
                  (op != EndpointOp::Send &&
                   op != EndpointOp::ReplyRecv &&
                   op != EndpointOp::Recv &&
                   op != EndpointOp::Reply);
    }

    if (is_call) {
        if (!sender_ep_slot || !sender_ep_slot->has_rights(CapRights::WRITE)) {
            return SyscallResult(SYS_ERR_PERM, 0);
        }
        Baton* baton_to_lend = cur->get_active_baton();
        if (!baton_to_lend) {
            dprint("[KERNEL PANIC] Invariant violation: sys_call invoked without active baton!\n\r");
            while (true) { __asm__ volatile("cli; hlt"); }
        }

        // Fail-Fast Verification: send_cptr16 permissions
        if (send_cptr16 != COMPACT_CPTR_NULL) {
            if (!sender_ep_slot->has_rights(CapRights::GRANT)) {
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

        cur->reply_grant_allowed = sender_ep_slot->has_rights(CapRights::GRANT);
        cur->saved_rax = args.raw_rax;
        cur->saved_rsi = args.raw_rsi;
        cur->ipc_data[0] = args.payload[0];
        cur->ipc_data[1] = args.payload[1];
        cur->ipc_data[2] = args.payload[2];
        cur->ipc_data[3] = args.payload[3];
        cur->ipc_msg_len = msg_len;
        cur->ipc_badge = sender_ep_slot->badge();
        cur->ipc_has_grant = sender_ep_slot->has_rights(CapRights::GRANT);
        cur->blocking_ep = ep;
        cur->ipc_error = 0;

        Thread* receiver = peer->pop_recv_waiter();
        if (receiver) {
            std::uint16_t receiver_recv_cptr16 = get_recv_slot(receiver->saved_rax);
            IpcRegisters out_regs{};
            std::uint64_t out_rsi = 0;
            auto res = perform_hybrid_cap_and_data_transfer(
                cur, receiver, sender_ep_slot, false, send_cptr16, receiver_recv_cptr16,
                args.raw_rsi, in_regs, sender_ep_slot->badge(), out_regs, out_rsi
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
        if (!sender_ep_slot || !sender_ep_slot->has_rights(CapRights::WRITE)) {
            return SyscallResult(SYS_ERR_PERM, 0);
        }
        // Fail-Fast Verification: send_cptr16 permissions
        if (send_cptr16 != COMPACT_CPTR_NULL) {
            if (!sender_ep_slot->has_rights(CapRights::GRANT)) {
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
        cur->ipc_badge = sender_ep_slot->badge();
        cur->ipc_has_grant = sender_ep_slot->has_rights(CapRights::GRANT);
        cur->blocking_ep = ep;
        cur->ipc_error = 0;

        Thread* receiver = peer->pop_recv_waiter();
        if (receiver) {
            std::uint16_t receiver_recv_cptr16 = get_recv_slot(receiver->saved_rax);
            IpcRegisters out_regs{};
            std::uint64_t out_rsi = 0;
            auto res = perform_hybrid_cap_and_data_transfer(
                cur, receiver, sender_ep_slot, false, send_cptr16, receiver_recv_cptr16,
                args.raw_rsi, in_regs, sender_ep_slot->badge(), out_regs, out_rsi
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
                    cur, client, sender_ep_slot, true, send_cptr16, client_recv_cptr16,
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
            if (!sender_ep_slot || !sender_ep_slot->has_rights(CapRights::READ)) {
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
                return SyscallResult(SYS_ERR_WOULDBLOCK, 0);
            }

            default:
                return SyscallResult(0, 0);
        }
    }

    return SyscallResult(SYS_ERR_INVALID, 0);
}

SyscallResult dispatch_ioport_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::IOPort) {
        return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
    }

    auto op = static_cast<IOPortOp>(args.op);
    switch (op) {
        case IOPortOp::Create: {
            if (!resolved.slot->has_rights(CapRights::DERIVE)) return SyscallResult(SYS_ERR_PERM, 0);

            std::uint16_t parent_base = resolved.slot->ioport_base();
            std::uint32_t parent_count = resolved.slot->ioport_count();

            std::uint16_t base_port = static_cast<std::uint16_t>(args.payload[0]);
            std::uint32_t port_count = static_cast<std::uint32_t>(args.payload[1]);
            CapID target_cs_id = static_cast<CapID>(args.payload[2]);
            CapID target_slot = static_cast<CapID>(args.payload[3]);

            std::uint64_t req_end = static_cast<std::uint64_t>(base_port) + static_cast<std::uint64_t>(port_count);
            std::uint64_t parent_end = static_cast<std::uint64_t>(parent_base) + static_cast<std::uint64_t>(parent_count);
            if (port_count == 0 || base_port < parent_base || req_end > parent_end) {
                return SyscallResult(SYS_ERR_INVALID, 0);
            }

            if (target_slot == 0 || target_slot >= CSpace::MAX_CAPS) return SyscallResult(SYS_ERR_INVALID, 0);
            if (is_reserved_system_slot(target_slot)) return SyscallResult(SYS_ERR_INVALID, 0);

            CSpace* current_cs = ctx ? ctx->cspace : nullptr;
            if (!current_cs) return SyscallResult(SYS_ERR_INVALID, 0);

            CSpace* target_cs = resolve_target_cspace(current_cs, target_cs_id);
            if (!target_cs) return SyscallResult(SYS_ERR_PERM, 0);

            Capability* target_slot_cap = target_cs->getSlot(target_slot);
            if (!target_slot_cap || !target_slot_cap->is_null()) {
                return SyscallResult(SYS_ERR_BUSY, 0);
            }

            init_ioport_slot(target_slot_cap, base_port, port_count);
            target_slot_cap->set_rights(resolved.slot->rights());
            cdt_insert_child(resolved.slot, target_slot_cap);
            return SyscallResult(0, 0);
        }

        case IOPortOp::In: {
            if (!resolved.slot->has_rights(CapRights::IN)) return SyscallResult(SYS_ERR_PERM, 0);

            std::uint16_t base_port = resolved.slot->ioport_base();
            std::uint32_t port_count = resolved.slot->ioport_count();
            std::uint16_t port = static_cast<std::uint16_t>(args.payload[0]);
            std::uint64_t size = args.payload[1];

            if (port < base_port || static_cast<std::uint64_t>(port) + size > static_cast<std::uint64_t>(base_port) + static_cast<std::uint64_t>(port_count)) {
                return SyscallResult(SYS_ERR_INVALID, 0);
            }

            if (size == 1) {
                return SyscallResult(static_cast<std::uint64_t>(oz::x86_64::readIO8(port)), 0);
            } else if (size == 2) {
                return SyscallResult(static_cast<std::uint64_t>(oz::x86_64::readIO16(port)), 0);
            } else if (size == 4) {
                return SyscallResult(static_cast<std::uint64_t>(oz::x86_64::readIO32(port)), 0);
            }
            return SyscallResult(SYS_ERR_INVALID, 0);
        }

        case IOPortOp::Out: {
            if (!resolved.slot->has_rights(CapRights::OUT)) return SyscallResult(SYS_ERR_PERM, 0);

            std::uint16_t base_port = resolved.slot->ioport_base();
            std::uint32_t port_count = resolved.slot->ioport_count();
            std::uint16_t port = static_cast<std::uint16_t>(args.payload[0]);
            std::uint64_t value = args.payload[1];
            std::uint64_t size = args.payload[2];

            if (port < base_port || static_cast<std::uint64_t>(port) + size > static_cast<std::uint64_t>(base_port) + static_cast<std::uint64_t>(port_count)) {
                return SyscallResult(SYS_ERR_INVALID, 0);
            }

            if (size == 1) {
                oz::x86_64::writeIO8(port, static_cast<std::uint8_t>(value));
            } else if (size == 2) {
                oz::x86_64::writeIO16(port, static_cast<std::uint16_t>(value));
            } else if (size == 4) {
                oz::x86_64::writeIO32(port, static_cast<std::uint32_t>(value));
            } else {
                return SyscallResult(SYS_ERR_INVALID, 0);
            }
            return SyscallResult(0, 0);
        }

        default:
            return SyscallResult(SYS_ERR_INVALID, 0);
    }
}

SyscallResult dispatch_frame_invocation(ExecutionContext* /*ctx*/, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::Frame) {
        return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
    }
    if (!resolved.slot->has_rights(CapRights::READ)) {
        return SyscallResult(SYS_ERR_PERM, 0);
    }

    auto op = static_cast<FrameOp>(args.op);
    switch (op) {
        case FrameOp::GetPhys:
            return SyscallResult(static_cast<std::uint64_t>(resolved.slot->frame_phys()), 0);
        case FrameOp::GetSize:
            return SyscallResult(static_cast<std::uint64_t>(resolved.slot->frame_size()), 0);
        default:
            return SyscallResult(SYS_ERR_INVALID, 0);
    }
}

SyscallResult dispatch_endpoint_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::ChannelEndpoint) {
        return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
    }

    auto op = static_cast<EndpointOp>(args.op);
    if (op == EndpointOp::BindNotification) {
        if (!resolved.slot->has_rights(CapRights::READ)) return SyscallResult(SYS_ERR_PERM, 0);
        auto* ep = reinterpret_cast<ChannelEndpoint*>(resolved.slot->data[0]);
        if (!ep) return SyscallResult(SYS_ERR_INVALID, 0);
        if (args.payload[0] == INVALID_CAP_ID || args.payload[0] == 0) {
            ep->unbind_notification();
            return SyscallResult(0, 0);
        }
        auto notif_res = resolve_cslot(ctx, args.payload[0]);
        if (notif_res.error != 0) return SyscallResult(notif_res.error, 0);
        if (!notif_res.slot || notif_res.slot->type() != CapType::Notification || !notif_res.slot->has_rights(CapRights::WRITE)) {
            return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
        }
        auto* notif = reinterpret_cast<Notification*>(notif_res.slot->data[0]);
        ep->bind_notification(notif, args.payload[1]);
        return SyscallResult(0, 0);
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

    if (args.receiver_cptr == 0 && static_cast<EndpointOp>(args.op) == EndpointOp::Reply) {
        return handle_user_ipc_call(cur, ResolvedSlot{}, args);
    }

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
        case CapType::IOPort:
            return dispatch_ioport_invocation(cur, resolved, args);
        case CapType::Frame:
            return dispatch_frame_invocation(cur, resolved, args);
        default:
            return SyscallResult(SYS_ERR_INVALID_TYPE, 0);
    }
}

} // namespace oz
