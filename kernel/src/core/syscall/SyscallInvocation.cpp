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

namespace {

struct InputCapResult {
    Capability* slot{nullptr};
    int tier1_err{0};
};

// Validates r12 input Cap according to rax[5:4] (IpcSendCapMode).
// Note: Kernel object invocations do NOT require CommRights::GRANT on r12;
// only SendEndpoint virtual proxies enforce CommRights::GRANT at IPC boundary.
inline InputCapResult resolve_invocation_input_cap(
    ExecutionContext* ctx, const InvocationArgs& args, bool required) {
    if (args.send_cap_mode == IpcSendCapMode::NONE) {
        if (required) {
            return {nullptr, SYS_ERR_INVALID};
        }
        return {nullptr, 0};
    }
    if (args.send_cap_mode != IpcSendCapMode::COPY &&
        args.send_cap_mode != IpcSendCapMode::COPY_EXT) {
        return {nullptr, SYS_ERR_INVALID};
    }
    if (args.send_cptr == CPTR_NULL) {
        return {nullptr, SYS_ERR_INVALID_CPTR};
    }
    ResolvedSlot res = resolve_cslot(ctx, args.send_cptr);
    if (res.error != 0) {
        return {nullptr, res.error};
    }
    if (!res.slot || res.slot->is_null()) {
        return {nullptr, SYS_ERR_INVALID};
    }
    if (res.slot->type() == CapType::Placeholder) {
        return {nullptr, SYS_ERR_INVALID_TYPE};
    }
    return {res.slot, 0};
}

struct OutputSlotResult {
    Capability* slot{nullptr};
    CNode* parent_cnode{nullptr};
    int tier1_err{0};
};

// Pre-validates r13 output CSlot before any object-side side effects.
inline OutputSlotResult resolve_invocation_output_slot(
    ExecutionContext* ctx, const InvocationArgs& args, bool required) {
    if (args.recv_cptr == CPTR_NULL) {
        if (required) {
            return {nullptr, nullptr, SYS_ERR_INVALID_CPTR};
        }
        return {nullptr, nullptr, 0};
    }
    ResolvedSlot res = resolve_cslot(ctx, args.recv_cptr);
    if (res.error != 0) {
        return {nullptr, nullptr, res.error};
    }
    if (!res.parent_rights.has_object(ObjectRights::CNode::INSERT)) {
        return {nullptr, nullptr, SYS_ERR_PERM};
    }
    if (!res.slot) {
        return {nullptr, nullptr, SYS_ERR_INVALID_CPTR};
    }
    if (!res.slot->is_null()) {
        return {nullptr, nullptr, SYS_ERR_SLOT_OCCUPIED};
    }
    return {res.slot, res.parent_cnode, 0};
}

} // namespace

inline InvocationOutcome handle_object_derive(ExecutionContext* ctx, Capability* receiver_slot, const InvocationArgs& args) {
    // CapMode=00: self-derive from receiver_slot; CapMode=10/01: explicit parent in r12
    // payload[0] = requested_rights, payload[1] = badge, recv_cptr (r13) = dest_cptr
    if (!receiver_slot || receiver_slot->is_null()) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }

    auto in = resolve_invocation_input_cap(ctx, args, false);
    if (in.tier1_err != 0) {
        return InvocationOutcome::tier1Error(in.tier1_err);
    }
    auto out = resolve_invocation_output_slot(ctx, args, true);
    if (out.tier1_err != 0) {
        return InvocationOutcome::tier1Error(out.tier1_err);
    }

    Capability* parent_slot = in.slot ? in.slot : receiver_slot;
    CapRights requested_rights = CapRights::from_raw(static_cast<std::uint32_t>(args.payload[0]));
    std::uint64_t badge = args.payload[1];

    if (!cap_derive_slot(receiver_slot, parent_slot, out.slot, requested_rights, badge, false)) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
    return InvocationOutcome::capAttached();
}

InvocationOutcome dispatch_cnode_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (args.send_cap_mode != IpcSendCapMode::NONE) {
        return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
    }
    if (!resolved.slot || resolved.slot->type() != CapType::CNode) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto cnode_cap = TypedCap<CNodeData>::from(resolved.slot);
    if (!cnode_cap || !cnode_cap->cnode) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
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
            // payload[0] = src_cptr, payload[1] = requested_rights, r13 = dest_cptr
            auto out = resolve_invocation_output_slot(ctx, args, true);
            if (out.tier1_err != 0) {
                return InvocationOutcome::tier1Error(out.tier1_err);
            }
            if (!resolved.slot->rights().has_object(ObjectRights::CNode::INSERT)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            auto res_src = resolve_src(args.payload[0]);
            if (res_src.error != 0) return InvocationOutcome::payloadOnly(IpcPayload(res_src.error));
            if (!res_src.slot || res_src.slot->is_null()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            if (res_src.slot->type() == CapType::Placeholder) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));

            CapRights requested_rights = CapRights::from_raw(static_cast<std::uint32_t>(args.payload[1]));

            if (!cap_derive_slot(resolved.slot, res_src.slot, out.slot, requested_rights, 0, false)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            return InvocationOutcome::capAttached();
        }

        case CNodeOp::Copy: {
            // payload[0] = dest_cptr, payload[1] = src_cptr, payload[2] = rights
            ResolvedSlot res_dest = resolve_dest(args.payload[0]);
            if (res_dest.error != 0) return InvocationOutcome::payloadOnly(IpcPayload(res_dest.error));
            if (!res_dest.slot || !res_dest.slot->is_null()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
            if (!res_dest.parent_rights.has_object(ObjectRights::CNode::INSERT)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));

            auto res_src = resolve_src(args.payload[1]);
            if (res_src.error != 0) return InvocationOutcome::payloadOnly(IpcPayload(res_src.error));
            if (!res_src.slot || res_src.slot->is_null()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            if (res_src.slot->type() == CapType::Placeholder) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            if (!res_src.slot->has_rights(CapRights::DUPLICATE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));

            CapRights new_rights = static_cast<CapRights>(args.payload[2]);
            if (!cap_copy_slot(res_dest.slot, res_src.slot, new_rights, 0, false)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case CNodeOp::Mint: {
            // payload[0] = dest_cptr, payload[1] = src_cptr, payload[2] = rights, payload[3] = badge
            ResolvedSlot res_dest = resolve_dest(args.payload[0]);
            if (res_dest.error != 0) return InvocationOutcome::payloadOnly(IpcPayload(res_dest.error));
            if (!res_dest.slot || !res_dest.slot->is_null()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
            if (!res_dest.parent_rights.has_object(ObjectRights::CNode::INSERT)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));

            auto res_src = resolve_src(args.payload[1]);
            if (res_src.error != 0) return InvocationOutcome::payloadOnly(IpcPayload(res_src.error));
            if (!res_src.slot || res_src.slot->is_null()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            if (res_src.slot->type() == CapType::Placeholder) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            if (!res_src.slot->has_rights(CapRights::DUPLICATE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));

            CapRights new_rights = static_cast<CapRights>(args.payload[2]);
            std::uint64_t badge = args.payload[3];

            if (badge != 0) {
                if (res_src.slot->type() == CapType::SendEndpoint) {
                    auto ep = TypedCap<SendEndpointData>::from(res_src.slot);
                    if (!ep || ep->badge != 0) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                } else if (res_src.slot->type() == CapType::Notification) {
                    auto notif = TypedCap<NotificationData>::from(res_src.slot);
                    if (!notif || notif->badge != 0) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                } else {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                }
            }

            if (!cap_copy_slot(res_dest.slot, res_src.slot, new_rights, badge, badge != 0)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case CNodeOp::Delete: {
            // payload[0] = target_cptr
            auto res = resolve_dest(args.payload[0]);
            if (res.error != 0) return InvocationOutcome::payloadOnly(IpcPayload(res.error));
            if (!res.slot || res.slot->is_null()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            if (!res.parent_rights.has_object(ObjectRights::CNode::REMOVE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));

            cdt_remove_and_reparent(res.slot);
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case CNodeOp::Revoke: {
            // payload[0] = target_cptr
            auto res = resolve_src(args.payload[0]);
            if (res.error != 0) return InvocationOutcome::payloadOnly(IpcPayload(res.error));
            if (!res.slot || res.slot->is_null()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            if (res.slot->type() == CapType::Placeholder) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            if (!res.slot->has_rights(CapRights::REVOKE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));

            cdt_revoke_subtree(res.slot);
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case CNodeOp::SetGuard: {
            if (!cnode) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            // payload[0] = target_cptr, payload[1] = guard_val, payload[2] = guard_size
            auto res = resolve_dest(args.payload[0]);
            if (res.error != 0) return InvocationOutcome::payloadOnly(IpcPayload(res.error));
            if (!res.slot || res.slot->type() != CapType::CNode) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            if (!res.parent_rights.has_object(ObjectRights::CNode::INSERT | ObjectRights::CNode::REMOVE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            if (args.payload[2] > 64) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));

            if (auto target_cn = TypedCap<CNodeData>::from(res.slot)) {
                target_cn->guard_val  = args.payload[1];
                target_cn->guard_size = static_cast<std::uint8_t>(args.payload[2] & 0xFF);
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case CNodeOp::Identify: {
            // payload[0] = target_cptr -> returns (0, packed_meta, size)
            auto res = resolve_dest(args.payload[0]);
            if (res.error != 0) return InvocationOutcome::payloadOnly(IpcPayload(res.error));
            if (!res.slot || res.slot->is_null()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));

            std::uint8_t  type      = static_cast<std::uint8_t>(res.slot->type());
            std::uint8_t  level     = 0;
            std::uint8_t  is_mapped = 0;
            std::uint32_t rights    = static_cast<std::uint32_t>(res.slot->rights());
            std::uint64_t size      = 0;

            if (res.slot->type() == CapType::Frame) {
                if (auto f = TypedCap<FrameData>::from(res.slot)) {
                    size = static_cast<std::uint64_t>(f->page_count) * 4096ULL;
                }
            } else if (res.slot->type() == CapType::PageTable || res.slot->type() == CapType::VSpace) {
                if (auto pt = TypedCap<PageTableData>::from(res.slot)) {
                    if (pt->self_pt) level = pt->self_pt->level();
                }
                size = 4096;
            } else if (res.slot->type() == CapType::Ram) {
                if (auto r = TypedCap<RamData>::from(res.slot)) {
                    if (r->ram) size = r->ram->page_count() * 4096ULL;
                }
            } else if (res.slot->type() == CapType::ObjectSlab) {
                size = 4096;
            }

            std::uint64_t packed_meta =
                static_cast<std::uint64_t>(type) |
                (static_cast<std::uint64_t>(level) << 8) |
                (static_cast<std::uint64_t>(is_mapped) << 16) |
                (static_cast<std::uint64_t>(rights) << 32);

            return InvocationOutcome::payloadOnly(IpcPayload(0, packed_meta, size));
        }

        case CNodeOp::Write: {
            // payload[0] = len (0..32), payload[1..4] = bytes[0..31] (r10, r8, r9, r12)
            std::uint64_t len = args.payload[0];
            if (len > 32) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            if (len == 0) {
                return InvocationOutcome::payloadOnly(IpcPayload(0));
            }
            const std::uint64_t words[4] = {
                args.payload[1], args.payload[2], args.payload[3], args.payload[4]
            };
            char buf[33];
            std::size_t out_idx = 0;
            for (std::uint64_t i = 0; i < len; ++i) {
                char c = static_cast<char>((words[i / 8] >> ((i % 8) * 8)) & 0xFFULL);
                if (c != '\0') {
                    buf[out_idx++] = c;
                }
            }
            if (out_idx > 0) {
                buf[out_idx] = '\0';
                dprint(buf);
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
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
        case TCBOp::SetCSpace: {
            auto in = resolve_invocation_input_cap(ctx, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!resolved.slot->has_rights(CapRights::WRITE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            if (in.slot->type() != CapType::CNode) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
            if (!in.slot->can_duplicate()) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            std::int64_t guard_err = validate_tcb_reconfig_guards(target_ctx);
            if (guard_err != 0) {
                return InvocationOutcome::payloadOnly(IpcPayload(guard_err));
            }
            if (!target_ctx->root_cslot.is_null()) {
                cdt_remove_and_reparent(&target_ctx->root_cslot);
                target_ctx->root_cslot.clear_without_release();
            }
            if (!cap_copy_slot(&target_ctx->root_cslot, in.slot, in.slot->rights())) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::SetVSpace: {
            auto in = resolve_invocation_input_cap(ctx, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!resolved.slot->has_rights(CapRights::WRITE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            if (in.slot->type() != CapType::VSpace && in.slot->type() != CapType::PageTable) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
            auto pt_cap = TypedCap<PageTableData>::from(in.slot);
            if (!pt_cap || !pt_cap->self_pt || !pt_cap->self_pt->is_bound() || pt_cap->self_pt->level() != 4) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            std::int64_t guard_err = validate_tcb_reconfig_guards(target_ctx);
            if (guard_err != 0) {
                return InvocationOutcome::payloadOnly(IpcPayload(guard_err));
            }
            auto* target_vspace = static_cast<VSpace*>(pt_cap->self_pt);
            target_thread->pml4_phys = target_vspace->getPhysicalPML4();
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::SetContext: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) {
                return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            }
            if (!resolved.slot->has_rights(CapRights::WRITE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            std::int64_t guard_err = validate_tcb_reconfig_guards(target_ctx);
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

            BatonNotifyTx tx(target_ctx->get_active_baton());
            target_thread->trap_frame = TrapFrame{};
            target_thread->trap_frame.rip = rip;
            target_thread->trap_frame.cs = USER_CS_SELECTOR;
            target_thread->trap_frame.rflags = USER_RFLAGS_FIXED;
            target_thread->trap_frame.rsp = user_rsp;
            target_thread->trap_frame.ss = USER_DS_SELECTOR;
            target_thread->trap_frame.trap_num = TRAP_NUM_SYSCALL;
            target_thread->user_fs_base = 0;
            target_thread->user_gs_base = 0;
            target_thread->pending_fault_vector = 0;
            target_thread->state = ThreadState::Runnable;
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::Derive:
            return handle_object_derive(ctx, resolved.slot, args);

        case TCBOp::SetFaultEp: {
            auto in = resolve_invocation_input_cap(ctx, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!resolved.slot->has_rights(CapRights::WRITE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            if (!in.slot) {
                target_tcb->setFaultEndpoint(nullptr);
                target_thread->fault_badge = 0;
                return InvocationOutcome::payloadOnly(IpcPayload(0));
            }
            if (in.slot->type() != CapType::SendEndpoint && in.slot->type() != CapType::RecvEndpoint) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
            if (auto ep_cap = TypedCap<SendEndpointData>::from(in.slot)) {
                target_tcb->setFaultEndpoint(ep_cap->endpoint);
                target_thread->fault_badge = ep_cap->badge;
            } else if (auto recv_cap = TypedCap<RecvEndpointData>::from(in.slot)) {
                target_tcb->setFaultEndpoint(recv_cap->endpoint);
                target_thread->fault_badge = 0;
            } else {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::BindSchedNotif: {
            auto in = resolve_invocation_input_cap(ctx, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!resolved.slot->has_rights(CapRights::WRITE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            if (!in.slot) {
                target_thread->sched_notif = nullptr;
                target_thread->sched_badge = 0;
                return InvocationOutcome::payloadOnly(IpcPayload(0));
            }
            if (in.slot->type() != CapType::Notification) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            auto notif_cap = TypedCap<NotificationData>::from(in.slot);
            if (!notif_cap || !notif_cap->notification) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            target_thread->sched_notif = notif_cap->notification;
            target_thread->sched_badge = args.payload[0];
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::SetChannelMode: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::BindChannelNotif: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
        }

        case TCBOp::CancelIPC: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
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
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            if (!resolved.slot->has_rights(CapRights::READ)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            return InvocationOutcome::payloadOnly(IpcPayload(0, target_ctx->total_cpu_cycles));
        }

        case TCBOp::BindBaton: {
            auto in = resolve_invocation_input_cap(ctx, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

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
            if (!in.slot) {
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

            if (in.slot->type() != CapType::Baton) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            if (!in.slot->has_rights(CapRights::WRITE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));

            auto baton_cap = TypedCap<BatonData>::from(in.slot);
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
                set_invocation_result(cur_t, IpcPayload(0), false, true);
                return InvocationOutcome::dispatch(attach_target, DispatchMode::Normal);
            }

            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case TCBOp::GetId: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            if (!resolved.slot->has_rights(CapRights::READ)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            return InvocationOutcome::payloadOnly(IpcPayload(0, target_ctx->id));
        }

        default:
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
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
            return handle_object_derive(ctx, resolved.slot, args);

        case NotifOp::Signal: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            if (!resolved.slot->has_rights(CapRights::WRITE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            notif->signal(args.payload[0]);
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case NotifOp::Wait: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            if (!resolved.slot->has_rights(CapRights::READ)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));

            Thread* current = static_cast<Thread*>(ctx);
            if (notif->has_signals()) {
                std::uint64_t badge = notif->get_and_clear_value();
                return InvocationOutcome::payloadOnly(IpcPayload(0, badge));
            }

            current->state = ThreadState::Blocked;
            notif->add_waiter(current);
            if (current->is_irq_handling()) {
                return InvocationOutcome::dispatch(
                    Kernel::instance().getScheduler().demoteIrqOnBlockOrExit(current->get_active_baton(), false));
            }
            std::uint64_t now = oz::x86_64::rdtsc();
            Thread* next = Kernel::instance().getScheduler().popBatonAndReturnToCaller(
                current, current->get_active_baton(), SchedReason::BLOCKED, now);
            return InvocationOutcome::dispatch(next, DispatchMode::Normal);
        }

        case NotifOp::Poll: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            if (!resolved.slot->has_rights(CapRights::READ)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            if (!notif->has_signals()) {
                return InvocationOutcome::payloadOnly(IpcPayload(static_cast<std::uint64_t>(SYS_ERR_WOULDBLOCK)));
            }
            std::uint64_t badge = notif->get_and_clear_value();
            return InvocationOutcome::payloadOnly(IpcPayload(0, badge));
        }

        case NotifOp::BindParent: {
            auto in = resolve_invocation_input_cap(ctx, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!resolved.slot->has_rights(CapRights::WRITE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            if (in.slot->type() != CapType::Notification) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
            auto parent_notif_cap = TypedCap<NotificationData>::from(in.slot);
            if (!parent_notif_cap || !parent_notif_cap->notification) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            auto* parent_notif = parent_notif_cap->notification;
            int res = notif->bind_parent(parent_notif, args.payload[0]);
            return InvocationOutcome::payloadOnly(IpcPayload(res));
        }

        case NotifOp::UnbindParent: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            if (!resolved.slot->has_rights(CapRights::WRITE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            notif->unbind_parent();
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        default:
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

InvocationOutcome dispatch_pt_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || (resolved.slot->type() != CapType::PageTable && resolved.slot->type() != CapType::VSpace)) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto pt_cap = TypedCap<PageTableData>::from(resolved.slot);
    if (!pt_cap || !pt_cap->self_pt) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    auto* pt_obj = pt_cap->self_pt;

    auto op = static_cast<PTOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE) op = PTOp::Derive;
    switch (op) {
        case PTOp::Derive:
            return handle_object_derive(ctx, resolved.slot, args);

        case PTOp::MapFrame: {
            auto in = resolve_invocation_input_cap(ctx, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!resolved.slot->has_rights(CapRights::WRITE)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (in.slot->type() != CapType::Frame || !in.slot->has_rights(CapRights::READ)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            std::uint64_t vaddr_or_index = args.payload[0];
            std::size_t index = vaddr_or_index;
            if (vaddr_or_index >= 512) {
                index = (vaddr_or_index >> (12 + (pt_obj->level() - 1) * 9)) & 0x1FF;
            }
            if (index >= 512 || (pt_obj->level() == 4 && index >= 256)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            std::uint64_t page_offset = args.payload[1];
            std::uint64_t req_flags = args.payload[2];
            int res = pt_obj->map_frame(index, in.slot, page_offset, req_flags);
            return InvocationOutcome::payloadOnly(IpcPayload(res));
        }

        case PTOp::MapTable: {
            auto in = resolve_invocation_input_cap(ctx, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!resolved.slot->has_rights(CapRights::WRITE)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (in.slot->type() != CapType::PageTable && in.slot->type() != CapType::VSpace) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
            std::uint64_t vaddr_or_index = args.payload[0];
            std::size_t index = vaddr_or_index;
            if (vaddr_or_index >= 512) {
                index = (vaddr_or_index >> (12 + (pt_obj->level() - 1) * 9)) & 0x1FF;
            }
            if (index >= 512 || (pt_obj->level() == 4 && index >= 256)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            int res = pt_obj->map_child_table(index, in.slot);
            return InvocationOutcome::payloadOnly(IpcPayload(res));
        }

        case PTOp::Unmap: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            if (!resolved.slot->has_rights(CapRights::WRITE)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            std::uint64_t vaddr_or_index = args.payload[0];
            std::size_t index = vaddr_or_index;
            if (vaddr_or_index >= 512) {
                index = (vaddr_or_index >> (12 + (pt_obj->level() - 1) * 9)) & 0x1FF;
            }
            return InvocationOutcome::payloadOnly(IpcPayload(pt_obj->unmap_entry(index)));
        }

        default:
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

InvocationOutcome dispatch_ram_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::Ram) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto ram_cap = TypedCap<RamData>::from(resolved.slot);
    if (!ram_cap || !ram_cap->ram) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    RamObject* ram = ram_cap->ram;

    auto op = static_cast<RamOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE || op == RamOp::Derive) {
        return handle_object_derive(ctx, resolved.slot, args);
    }

    if (args.send_cap_mode != IpcSendCapMode::NONE) {
        return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
    }

    switch (op) {
        case RamOp::Retype: {
            auto out = resolve_invocation_output_slot(ctx, args, true);
            if (out.tier1_err != 0) return InvocationOutcome::tier1Error(out.tier1_err);

            if (!resolved.slot->rights().has_object(ObjectRights::Ram::RETYPE)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            auto type = static_cast<ObjectType>(args.payload[0]);
            std::uint64_t arg = args.payload[1];

            if (type == ObjectType::Frame) {
                std::uint64_t pages = (arg == 0) ? 1 : arg;
                if (pages > 0xFFFFFFFFULL) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                if (!ram->can_alloc_pages(pages, 1)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
                std::uintptr_t phys = 0;
                ram->alloc_pages(pages, 1, phys, true);
                init_frame_slot(out.slot, phys, static_cast<std::uint32_t>(pages), CapRights::ALL, 0);
                cdt_insert_child(ram->children_root_ptr(), out.slot);
                return InvocationOutcome::capAttached();
            } else if (type == ObjectType::PageTable || type == ObjectType::VSpace) {
                std::uint64_t level = (type == ObjectType::VSpace && arg == 0) ? 4 : arg;
                if (level < 1 || level > 4) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                if (!ram->can_alloc_pages(8, 8)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
                PageTableObject* pt = ram->retype_pagetable(static_cast<std::uint8_t>(level));
                if (!pt) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
                init_pagetable_object_slot(out.slot, pt, static_cast<std::uint8_t>(level), CapRights::ALL);
                cdt_insert_child(ram->children_root_ptr(), out.slot);
                return InvocationOutcome::capAttached();
            } else if (type == ObjectType::CNode) {
                if (arg == 0 || arg > MAX_CNODE_SIZE_BITS) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                CNode* cnode = ram->retype_cnode(static_cast<std::uint8_t>(arg));
                if (!cnode) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
                init_cnode_slot(out.slot, cnode, CapRights::ALL);
                cdt_insert_child(ram->children_root_ptr(), out.slot);
                return InvocationOutcome::capAttached();
            } else if (type == ObjectType::ObjectSlab) {
                std::uint64_t slot_size = (arg == 0) ? 256 : arg;
                if (!ObjectSlab::is_valid_slot_size(slot_size)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                if (!ram->can_alloc_pages(1, 1)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
                ObjectSlab* slab = ram->retype_slab(static_cast<std::uint16_t>(slot_size));
                if (!slab) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
                init_slab_slot(out.slot, slab);
                cdt_insert_child(ram->children_root_ptr(), slab->children_root_ptr());
                cdt_insert_child(ram->children_root_ptr(), out.slot);
                return InvocationOutcome::capAttached();
            }
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
        }

        case RamOp::Slice: {
            auto out = resolve_invocation_output_slot(ctx, args, true);
            if (out.tier1_err != 0) return InvocationOutcome::tier1Error(out.tier1_err);

            if (!resolved.slot->rights().has_object(ObjectRights::Ram::SLICE)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            std::uint64_t page_count = args.payload[0];
            if (!ram->slice(page_count, out.slot)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
            }
            return InvocationOutcome::capAttached();
        }

        case RamOp::Reset: {
            if (!resolved.slot->rights().has_object(ObjectRights::Ram::RESET)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            ram->reset();
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case RamOp::GetInfo: {
            return InvocationOutcome::payloadOnly(IpcPayload(0, ram->page_count(), ram->remaining_pages()));
        }

        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

InvocationOutcome dispatch_slab_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::ObjectSlab) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto slab_cap = TypedCap<SlabData>::from(resolved.slot);
    if (!slab_cap || !slab_cap->slab) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    ObjectSlab* slab = slab_cap->slab;

    auto op = static_cast<SlabOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE || op == SlabOp::Derive) {
        return handle_object_derive(ctx, resolved.slot, args);
    }

    if (args.send_cap_mode != IpcSendCapMode::NONE) {
        return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
    }

    switch (op) {
        case SlabOp::Create: {
            auto out = resolve_invocation_output_slot(ctx, args, true);
            if (out.tier1_err != 0) return InvocationOutcome::tier1Error(out.tier1_err);

            if (!resolved.slot->rights().has_object(ObjectRights::Slab::CREATE)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            CapType obj_type = to_cap_type(static_cast<std::uint32_t>(args.payload[0]));
            std::int64_t err = slab->create_object(obj_type, out.slot);
            if (err != 0) {
                return InvocationOutcome::payloadOnly(IpcPayload(err));
            }
            return InvocationOutcome::capAttached();
        }

        case SlabOp::Reset: {
            if (!resolved.slot->rights().has_object(ObjectRights::Slab::RESET)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            slab->reset();
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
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
            return handle_object_derive(ctx, resolved.slot, args);

        case BatonOp::Switch:
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            return InvocationOutcome::dispatch(sys_baton_switch_handler(static_cast<Thread*>(ctx), resolved.slot, args.payload[0]));

        case BatonOp::Inject:
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            return InvocationOutcome::payloadOnly(sys_baton_inject_handler(resolved.slot, args.payload[0]));

        case BatonOp::BindNotif: {
            auto in = resolve_invocation_input_cap(ctx, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);
            return InvocationOutcome::payloadOnly(
                sys_baton_bind_notification_handler(resolved.slot, in.slot, args.payload[0]));
        }

        default:
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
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
            return handle_object_derive(ctx, resolved.slot, args);

        case IRQOp::SetNotification: {
            auto in = resolve_invocation_input_cap(ctx, args, false);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!resolved.slot->has_rights(CapRights::BIND)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            Notification* notif = nullptr;
            std::uint64_t badge = args.payload[0];
            if (in.slot != nullptr) {
                if (in.slot->type() != CapType::Notification) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
                }
                if (!in.slot->has_rights(CapRights::WRITE)) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                }
                if (auto notif_cap = TypedCap<NotificationData>::from(in.slot)) {
                    notif = notif_cap->notification;
                    if (notif_cap->badge != 0) {
                        badge = notif_cap->badge;
                    }
                }
            }
            handler.setNotification(notif, badge);
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case IRQOp::ConfigureBudget: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            auto out = resolve_invocation_output_slot(ctx, args, false);
            if (out.tier1_err != 0) return InvocationOutcome::tier1Error(out.tier1_err);

            if (!resolved.slot->has_rights(CapRights::WRITE)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            std::uint64_t budget_us = args.payload[0];

            bool irq_active = (g_current_irq_baton == &handler.virtual_baton ||
                               handler.virtual_baton.state == BatonState::RUNNING);
            if (irq_active) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
            }

            if (budget_us == 0) {
                handler.virtual_baton.remaining = 0;
                handler.virtual_baton.quantum = 0;
                handler.virtual_baton.lazy_delta = 0;
                handler.mask();
                handler.clearPending();
                cdt_revoke_children(&handler.ep_cap_root);
                return InvocationOutcome::payloadOnly(IpcPayload(0));
            }

            bool created_ep = false;
            if (handler.ep_cap_root.cdt_next_child == nullptr) {
                if (out.slot == nullptr) {
                    return InvocationOutcome::tier1Error(SYS_ERR_INVALID_CPTR);
                }

                handler.irq_endpoint.add_ref();
                CapRights ep_rights = CapRights::for_recv_endpoint(
                    SlotRights::ALL,
                    CommRights::ALL,
                    ObjectRights::RecvEndpoint::RECV | ObjectRights::RecvEndpoint::BIND_NOTIF
                );
                init_recv_endpoint_slot(out.slot, &handler.irq_endpoint, ep_rights);
                cdt_insert_child(&handler.ep_cap_root, out.slot);
                created_ep = true;

                handler.virtual_baton.quantum = budget_us;
                handler.virtual_baton.remaining = budget_us;
                handler.virtual_baton.lazy_delta = 0;
                handler.registerHandler();
                if (handler.inflight_handler == nullptr) {
                    handler.unmask();
                }
            } else {
                if (out.slot != nullptr) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
                }
                handler.virtual_baton.quantum = budget_us;
                handler.virtual_baton.remaining = budget_us;
                handler.virtual_baton.lazy_delta = 0;
            }

            if (handler.hasPending() && handler.inflight_handler == nullptr &&
                handler.irq_endpoint.has_recv_waiters()) {
                handler.clearPending();
                handler.unmask();
                oz::x86_64::sendLAPICIPI(handler.vector);
            }

            return created_ep ? InvocationOutcome::capAttached() : InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case IRQOp::Trigger: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            if (!resolved.slot->has_rights(CapRights::WRITE)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            oz::x86_64::sendLAPICIPI(handler.vector);
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        default:
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

// ===========================================================================
// Hybrid Capability Transfer & Zero-Copy IPC Helpers (9-Register 64-bit ABI)
// ===========================================================================

struct RecvSlotValidation {
    Capability* slot{nullptr};
    CNode*      parent_cnode{nullptr};
    int         error{0};
};

inline RecvSlotValidation validate_recv_slot(Thread* t, std::uint64_t recv_cptr) {
    if (recv_cptr == CPTR_NULL) {
        return {nullptr, nullptr, 0};
    }
    ResolvedSlot res = resolve_cslot(t, recv_cptr);
    if (res.error != 0) {
        return {nullptr, nullptr, res.error};
    }
    if (!res.parent_rights.has_object(ObjectRights::CNode::INSERT)) {
        return {nullptr, nullptr, SYS_ERR_PERM};
    }
    if (!res.slot) {
        return {nullptr, nullptr, SYS_ERR_INVALID_CPTR};
    }
    if (!res.slot->is_null()) {
        return {nullptr, nullptr, SYS_ERR_SLOT_OCCUPIED};
    }
    return {res.slot, res.parent_cnode, 0};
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
    IpcSendCapMode cap_mode = get_ipc_cap_mode(raw_rax);
    std::uint64_t send_cptr = (cap_mode != IpcSendCapMode::NONE) ? tf->r12 : CPTR_NULL;
    std::uint64_t recv_cptr = tf->r13;
    IpcPayload in_payload{
        tf->rsi, tf->rdx, tf->r10, tf->r8, tf->r9,
        (cap_mode == IpcSendCapMode::NONE) ? tf->r12 : 0ULL
    };
    bool nonblock = is_nonblock(raw_rax);

    std::uint64_t now = oz::x86_64::rdtsc();
    bool phase1_relinquished = false;
    bool phase1_was_irq = false;
    SavedInterruptFrame phase1_irq_sf{};
    Thread* phase1_next = nullptr;

    // Phase 1: Reply Phase (ReplyRecv or Reply)
    if (sys_type == Syscall::ReplyRecv || sys_type == Syscall::Reply) {
        CallNode* prev_node = cur->call_prev;
        Thread* client = as_thread(prev_node);
        Baton* b_baton = (prev_node != nullptr) ? get_call_chain_baton(cur) : nullptr;

        if (prev_node == nullptr) {
            if (sys_type == Syscall::Reply) {
                set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID));
                return {cur, DispatchMode::Normal};
            }
            if (cap_mode != IpcSendCapMode::NONE) {
                set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID));
                return {cur, DispatchMode::Normal};
            }
        }

        if (prev_node != nullptr && prev_node->is_virtual_irq) {
            if (cap_mode != IpcSendCapMode::NONE) {
                set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_PERM));
                return {cur, DispatchMode::Normal};
            }
            IRQHandler* irq = b_baton ? b_baton->bound_irq_handler : nullptr;
            if (b_baton) {
                std::uint32_t cur_ticks = oz::x86_64::getLAPICCurrentCount();
                std::uint32_t init_ticks = b_baton->saved_frame.lapic_initial_ticks;
                std::uint64_t ticks_per_us = oz::x86_64::getLAPICTicksPerUs();
                if (ticks_per_us == 0) ticks_per_us = 1;
                std::uint64_t elapsed_us = (init_ticks >= cur_ticks)
                    ? ((init_ticks - cur_ticks) / ticks_per_us)
                    : b_baton->remaining;
                if (b_baton->remaining > elapsed_us) {
                    b_baton->remaining -= elapsed_us;
                } else {
                    b_baton->remaining = 0;
                }
            }

            prev_node->call_next = nullptr;
            prev_node->call_root = nullptr;
            cur->call_prev = nullptr;
            cur->call_root = nullptr;
            if (b_baton) {
                b_baton->thread = nullptr;
                b_baton->state = BatonState::IDLE;
                if (g_current_irq_baton == b_baton) {
                    g_current_irq_baton = b_baton->prev_nested_irq_baton;
                    b_baton->prev_nested_irq_baton = nullptr;
                } else {
                    Baton* prev_b = g_current_irq_baton;
                    while (prev_b && prev_b->prev_nested_irq_baton != b_baton) {
                        prev_b = prev_b->prev_nested_irq_baton;
                    }
                    if (prev_b) {
                        prev_b->prev_nested_irq_baton = b_baton->prev_nested_irq_baton;
                    }
                    b_baton->prev_nested_irq_baton = nullptr;
                }
                phase1_irq_sf = b_baton->saved_frame;
                b_baton->saved_frame.clear();
            }

            if (irq && irq->inflight_handler == cur) {
                irq->inflight_handler = nullptr;
            }
            if (irq && b_baton && b_baton->remaining == 0) {
                irq->mask();
                cdt_revoke_children(&irq->ep_cap_root);
                irq->notifyBudgetExhausted();
            } else if (irq) {
                irq->unmask();
            }

            phase1_relinquished = true;
            phase1_was_irq = true;
            if (sys_type == Syscall::Reply) {
                set_ipc_status_only(cur, 0);
                commit_own_if_alive();
                return sched.resumeInterruptedContext(phase1_irq_sf, now);
            }
        } else if (prev_node != nullptr && client != nullptr) {
            if (client->pending_fault_vector != 0) {
                consume_or_release_recv_placeholder(client);
                cleanup_ipc_send_slot(client);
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
                consume_or_release_recv_placeholder(client);
                cleanup_ipc_send_slot(client);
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
                // Step 1: Pre-validation (no side effects)
                Capability* src_slot = nullptr;
                bool is_copy_delete = (cap_mode == IpcSendCapMode::COPY_DELETE);
                if (cap_mode != IpcSendCapMode::NONE) {
                    if (send_cptr == CPTR_NULL) {
                        set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID_CPTR));
                        return {cur, DispatchMode::Normal};
                    }
                    if (!client->reply_grant_allowed) {
                        set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_PERM));
                        return {cur, DispatchMode::Normal};
                    }
                    ResolvedSlot src_res = resolve_cslot(cur, send_cptr);
                    if (src_res.error != 0 || !src_res.slot || src_res.slot->is_null()) {
                        set_ipc_status_only(cur, static_cast<std::uint64_t>(
                            src_res.error != 0 ? src_res.error : SYS_ERR_INVALID));
                        return {cur, DispatchMode::Normal};
                    }
                    if (src_res.slot->type() == CapType::Placeholder) {
                        set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID_TYPE));
                        return {cur, DispatchMode::Normal};
                    }
                    if (is_copy_delete) {
                        if (!src_res.parent_rights.has_object(ObjectRights::CNode::REMOVE)) {
                            set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_PERM));
                            return {cur, DispatchMode::Normal};
                        }
                    } else if (send_cptr == CPTR_ROOT) {
                        set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_PERM));
                        return {cur, DispatchMode::Normal};
                    }
                    if (!src_res.slot->can_duplicate() ||
                        (!src_res.slot->has_rights(CapRights::GRANT) &&
                         !src_res.slot->has_rights(CapRights::GRANT_REPLY))) {
                        set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_PERM));
                        return {cur, DispatchMode::Normal};
                    }
                    src_slot = src_res.slot;
                }

                // Step 2: Self-return check, parent CNode pinning & direct derivation
                bool client_autorevoke = (client->ipc_send_flags & IPC_SEND_FLAG_AUTOREVOKE) != 0 &&
                                         !client->ipc_send_slot.is_null();
                bool client_has_send_cap = client->ipc_has_send_cap || !client->ipc_send_slot.is_null();
                bool cap_transferred = false;
                CNode* pinned_parent_cnode = nullptr;
                Capability* client_recv_slot = nullptr;

                if (cap_mode != IpcSendCapMode::NONE) {
                    if (client_autorevoke && is_descendant_of(src_slot, &client->ipc_send_slot)) {
                        consume_or_release_recv_placeholder(client);
                        cap_transferred = false;
                    } else if (CdtNode* ph_node = client->recv_placeholder_root.cdt_next_child) {
                        if (auto ph_data = TypedCap<PlaceholderData>::from(static_cast<Capability*>(ph_node))) {
                            if (client_has_send_cap && ph_data->parent_cnode) {
                                pinned_parent_cnode = ph_data->parent_cnode;
                                pinned_parent_cnode->add_ref();
                            }
                        }
                        client_recv_slot = consume_or_release_recv_placeholder(client);
                        if (client_recv_slot && client_recv_slot->is_null() &&
                            cap_ipc_derive_slot(src_slot, client_recv_slot)) {
                            cap_transferred = true;
                        }
                    }
                } else {
                    consume_or_release_recv_placeholder(client);
                }

                // Step 3: Commit client TrapFrame & return Baton
                IpcPayload out_payload = in_payload;
                if (cap_mode != IpcSendCapMode::NONE) {
                    out_payload.data[5] = 0; // Anti-leak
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

                // Step 4: CopyDelete BEFORE cleanup_ipc_send_slot
                if (is_copy_delete && src_slot) {
                    cdt_remove_and_reparent(src_slot);
                }

                // Step 5: Uniform cleanup_ipc_send_slot with UAF guard + ATTACH_CAP fixup + unpin
                auto is_call_baton_active = [&]() {
                    return b_baton != nullptr && (sched.running_baton == b_baton || g_current_irq_baton == b_baton);
                };
                if (is_call_baton_active()) {
                    cleanup_ipc_send_slot(client);
                    if (client_autorevoke && cap_transferred && is_call_baton_active() &&
                        client_recv_slot && client_recv_slot->is_null()) {
                        set_ipc_status_only(client, 0);
                    }
                }
                if (pinned_parent_cnode) {
                    pinned_parent_cnode->release();
                    pinned_parent_cnode = nullptr;
                }

                // Step 6: Continuation-Passing self/client destruction & VSpace eviction exit
                if (is_copy_delete || client_has_send_cap) {
                    DispatchDecision pending_dec = sched.takePendingDestructionDecision();
                    if (!is_call_baton_active()) {
                        Thread* cand = pending_dec.next;
                        if (cand && !cand->is_dead() && cand->state == ThreadState::Runnable &&
                            cand->pml4_phys.get() != 0 && cand->pending_fault_vector == 0 &&
                            (pending_dec.mode != DispatchMode::Normal ||
                             (!cand->is_irq_handling() && sched.running_baton == cand->get_active_baton()) ||
                             cand->is_irq_handling())) {
                            phase1_next = cand;
                        } else if (Baton* rb = sched.running_baton) {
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
                        if (b_baton && b_baton->is_irq_baton) {
                            return sched.demoteIrqOnBlockOrExit(b_baton, false);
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
    bool reply_done = (sys_type == Syscall::ReplyRecv && phase1_relinquished);
    auto return_phase2_error = [&](std::int64_t err) -> DispatchDecision {
        cur->ipc_reply_completed = false;
        std::int64_t out_err = reply_done
            ? static_cast<std::int64_t>(make_recv_phase_error(static_cast<int>(err)))
            : err;
        set_ipc_status_only(cur, static_cast<std::uint64_t>(out_err));
        if (phase1_was_irq) {
            commit_own_if_alive();
            return sched.resumeInterruptedContext(phase1_irq_sf, oz::x86_64::rdtsc());
        }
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
    if (!ep_res.slot->rights().has_object(ObjectRights::RecvEndpoint::RECV)) {
        return return_phase2_error(SYS_ERR_PERM);
    }
    auto ep_cap = TypedCap<RecvEndpointData>::from(ep_res.slot);
    if (!ep_cap || !ep_cap->endpoint) {
        return return_phase2_error(SYS_ERR_INVALID);
    }
    ep = ep_cap->endpoint;

    RecvSlotValidation recv_val = validate_recv_slot(cur, recv_cptr);
    if (recv_val.error != 0) {
        return return_phase2_error(recv_val.error);
    }

    if (IRQHandler* irq = ep->owner_irq_handler()) {
        if (irq->inflight_handler == cur) {
            irq->inflight_handler = nullptr;
            if (irq->virtual_baton.remaining > 0) {
                irq->unmask();
            }
        }
        if (!phase1_was_irq && irq->hasPending() &&
            irq->inflight_handler == nullptr && irq->virtual_baton.remaining > 0) {
            irq->clearPending();
            irq->mask();
            irq->inflight_handler = cur;
            set_ipc_message_result(cur, 0, irq->vector, IpcPayload(irq->vector));
            if (phase1_relinquished) {
                commit_own_if_alive();
                return {phase1_next, DispatchMode::Normal};
            }
            return {cur, DispatchMode::Normal};
        }
    }

    while (Thread* sender = ep->pop_send_waiter()) {
        sender->blocking_ep = nullptr;

        bool is_fault_sender = (sender->trap_frame.trap_num != TRAP_NUM_SYSCALL);
        if (!is_fault_sender && sender->ipc_has_send_cap && sender->ipc_send_slot.is_null()) {
            consume_or_release_recv_placeholder(sender);
            sender->ipc_has_send_cap = false;
            sender->ipc_send_flags = 0;
            set_ipc_status_only(sender, static_cast<std::uint64_t>(SYS_ERR_CANCELLED));
            unblock_thread(sender);
            continue;
        }

        bool cap_transferred = false;
        if (!is_fault_sender && sender->ipc_has_send_cap) {
            if (recv_val.slot != nullptr && recv_val.slot->is_null()) {
                cap_transferred = cap_ipc_derive_slot(&sender->ipc_send_slot, recv_val.slot);
            }
        }

        std::uint64_t sender_badge = is_fault_sender ? sender->fault_badge : sender->ipc_badge;
        IpcPayload s_out_payload = is_fault_sender
            ? IpcPayload(0, sender->fault_addr, sender->trap_frame.error_code, sender->trap_frame.rip, sender->trap_frame.rsp, 0)
            : IpcPayload(sender->trap_frame.rsi, sender->trap_frame.rdx, sender->trap_frame.r10,
                         sender->trap_frame.r8, sender->trap_frame.r9,
                         sender->ipc_has_send_cap ? 0ULL : sender->trap_frame.r12);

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

        if (phase1_was_irq) {
            commit_own_if_alive();
            return sched.resumeInterruptedContext(phase1_irq_sf, oz::x86_64::rdtsc());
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

    if (recv_val.slot) {
        place_recv_placeholder(cur, recv_val.slot, recv_val.parent_cnode);
    }

    cur->ipc_reply_completed = reply_done;
    cur->state = ThreadState::BlockedOnRecv;
    cur->blocking_ep = ep;
    ep->add_recv_waiter(cur);
    if (phase1_was_irq) {
        if (IRQHandler* irq = ep->owner_irq_handler()) {
            if (irq->hasPending() && irq->inflight_handler == nullptr &&
                irq->virtual_baton.remaining > 0) {
                irq->clearPending();
                irq->unmask();
                oz::x86_64::sendLAPICIPI(irq->vector);
            }
        }
        commit_own_if_alive();
        return sched.resumeInterruptedContext(phase1_irq_sf, oz::x86_64::rdtsc());
    }
    if (phase1_relinquished) {
        commit_own_if_alive();
        return {phase1_next, DispatchMode::Normal};
    }
    if (cur->is_irq_handling()) {
        return sched.demoteIrqOnBlockOrExit(cur->get_active_baton(), false);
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

InvocationOutcome dispatch_ioport_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::IOPort) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto io_cap = TypedCap<IOPortData>::from(resolved.slot);
    if (!io_cap) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));

    std::uint16_t base_port = io_cap->base_port;
    std::uint32_t port_count = io_cap->port_count;

    auto op = static_cast<IOPortOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE || op == IOPortOp::Derive) {
        return handle_object_derive(ctx, resolved.slot, args);
    }
    if (args.send_cap_mode != IpcSendCapMode::NONE) {
        return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
    }
    switch (op) {
        case IOPortOp::Create: {
            auto out = resolve_invocation_output_slot(ctx, args, true);
            if (out.tier1_err != 0) return InvocationOutcome::tier1Error(out.tier1_err);

            if (!resolved.slot->rights().has(SlotRights::REVOKE) && !resolved.slot->rights().has(SlotRights::DUPLICATE)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }

            std::uint16_t parent_base = base_port;
            std::uint32_t parent_count = port_count;

            std::uint16_t new_base_port = static_cast<std::uint16_t>(args.payload[0]);
            std::uint32_t new_port_count = static_cast<std::uint32_t>(args.payload[1]);

            std::uint64_t req_end = static_cast<std::uint64_t>(new_base_port) + static_cast<std::uint64_t>(new_port_count);
            std::uint64_t parent_end = static_cast<std::uint64_t>(parent_base) + static_cast<std::uint64_t>(parent_count);
            if (new_port_count == 0 || new_base_port < parent_base || req_end > parent_end) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }

            init_ioport_slot(out.slot, new_base_port, new_port_count);
            out.slot->set_rights(resolved.slot->rights());
            cdt_insert_child(resolved.slot, out.slot);
            return InvocationOutcome::capAttached();
        }

        case IOPortOp::In: {
            if (!resolved.slot->has_rights(CapRights::IN)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));

            std::uint16_t port = static_cast<std::uint16_t>(args.payload[0]);
            std::uint64_t size = args.payload[1];

            if (port < base_port || static_cast<std::uint64_t>(port) + size > static_cast<std::uint64_t>(base_port) + static_cast<std::uint64_t>(port_count)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }

            if (size == 1) {
                return InvocationOutcome::payloadOnly(IpcPayload(0, static_cast<std::uint64_t>(oz::x86_64::readIO8(port))));
            } else if (size == 2) {
                return InvocationOutcome::payloadOnly(IpcPayload(0, static_cast<std::uint64_t>(oz::x86_64::readIO16(port))));
            } else if (size == 4) {
                return InvocationOutcome::payloadOnly(IpcPayload(0, static_cast<std::uint64_t>(oz::x86_64::readIO32(port))));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
        }

        case IOPortOp::Out: {
            if (!resolved.slot->has_rights(CapRights::OUT)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));

            std::uint16_t port = static_cast<std::uint16_t>(args.payload[0]);
            std::uint64_t size = args.payload[1];
            std::uint64_t value = args.payload[2];

            if (port < base_port || static_cast<std::uint64_t>(port) + size > static_cast<std::uint64_t>(base_port) + static_cast<std::uint64_t>(port_count)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }

            if (size == 1) {
                oz::x86_64::writeIO8(port, static_cast<std::uint8_t>(value));
            } else if (size == 2) {
                oz::x86_64::writeIO16(port, static_cast<std::uint16_t>(value));
            } else if (size == 4) {
                oz::x86_64::writeIO32(port, static_cast<std::uint32_t>(value));
            } else {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

InvocationOutcome dispatch_frame_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::Frame) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }

    auto op = static_cast<FrameOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE || op == FrameOp::Derive) {
        return handle_object_derive(ctx, resolved.slot, args);
    }

    if (args.send_cap_mode != IpcSendCapMode::NONE) {
        return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
    }

    if (!resolved.slot->has_rights(CapRights::READ) && op != FrameOp::DeriveSubFrame) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
    }
    auto frame = TypedCap<FrameData>::from(resolved.slot);
    if (!frame) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));

    switch (op) {
        case FrameOp::GetPhys:
            return InvocationOutcome::payloadOnly(IpcPayload(0, static_cast<std::uint64_t>(frame->phys_base)));
        case FrameOp::GetSize:
            return InvocationOutcome::payloadOnly(IpcPayload(0, static_cast<std::uint64_t>(frame->page_count) * 4096ULL));
        case FrameOp::DeriveSubFrame: {
            auto out = resolve_invocation_output_slot(ctx, args, true);
            if (out.tier1_err != 0) return InvocationOutcome::tier1Error(out.tier1_err);

            if (!resolved.slot->rights().has(SlotRights::DUPLICATE) ||
                !resolved.slot->rights().has_object(ObjectRights::Memory::SUB_FRAME)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            std::uint64_t offset_pages = args.payload[0];
            std::uint64_t count_pages  = args.payload[1];
            CapRights req_rights = (args.payload[2] == static_cast<std::uint64_t>(CapRights::ALL.raw()) ||
                                    args.payload[2] == ~0ULL)
                ? resolved.slot->rights()
                : CapRights::from_raw(static_cast<std::uint32_t>(args.payload[2]));

            if (count_pages == 0 || offset_pages >= frame->page_count ||
                count_pages > frame->page_count - offset_pages ||
                count_pages > 0xFFFFFFFFULL) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            if (!req_rights.is_subset_of(resolved.slot->rights())) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }

            std::uintptr_t sub_phys = frame->phys_base + offset_pages * 4096ULL;
            init_frame_slot(out.slot, sub_phys, static_cast<std::uint32_t>(count_pages),
                            req_rights, frame->frame_flags);
            cdt_insert_child(resolved.slot, out.slot);
            return InvocationOutcome::capAttached();
        }
        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

InvocationOutcome dispatch_recv_endpoint_invocation(ExecutionContext* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::RecvEndpoint) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto recv_cap = TypedCap<RecvEndpointData>::from(resolved.slot);
    if (!recv_cap || !recv_cap->endpoint) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
    Endpoint* ep = recv_cap->endpoint;

    if (args.op == GENERIC_OP_DERIVE) {
        return handle_object_derive(ctx, resolved.slot, args);
    }

    auto op = static_cast<RecvEndpointOp>(args.op);
    switch (op) {
        case RecvEndpointOp::CreateSendEndpoint: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            auto out = resolve_invocation_output_slot(ctx, args, true);
            if (out.tier1_err != 0) return InvocationOutcome::tier1Error(out.tier1_err);

            if (!resolved.slot->rights().has_object(ObjectRights::RecvEndpoint::CREATE_SEND) ||
                !resolved.slot->rights().has(SlotRights::DUPLICATE)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }

            CapRights req_rights = CapRights::from_raw(static_cast<std::uint32_t>(args.payload[0]));
            if (!req_rights.is_subset_of(resolved.slot->rights())) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            std::uint64_t badge = args.payload[1];
            std::uint64_t mode = args.payload[2];

            init_send_endpoint_slot(out.slot, ep, req_rights, badge, mode);
            ep->add_ref();

            cdt_insert_child(resolved.slot, out.slot);
            return InvocationOutcome::capAttached();
        }

        case RecvEndpointOp::DeriveSendEndpoint: {
            auto in = resolve_invocation_input_cap(ctx, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);
            auto out = resolve_invocation_output_slot(ctx, args, true);
            if (out.tier1_err != 0) return InvocationOutcome::tier1Error(out.tier1_err);

            if (!resolved.slot->rights().has_object(ObjectRights::RecvEndpoint::CREATE_SEND)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (in.slot->type() != CapType::SendEndpoint) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            if (!in.slot->rights().has(SlotRights::DUPLICATE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));

            auto parent_send = TypedCap<SendEndpointData>::from(in.slot);
            if (!parent_send || parent_send->endpoint != ep) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }

            CapRights req_rights = CapRights::from_raw(static_cast<std::uint32_t>(args.payload[0]));
            if (!req_rights.is_subset_of(in.slot->rights())) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }

            std::uint64_t badge = args.payload[1];
            std::uint64_t mode = parent_send->mode;
            init_send_endpoint_slot(out.slot, ep, req_rights, badge, mode);
            ep->add_ref();

            cdt_insert_child(in.slot, out.slot);
            return InvocationOutcome::capAttached();
        }

        case RecvEndpointOp::BindNotification: {
            auto in = resolve_invocation_input_cap(ctx, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!resolved.slot->rights().has_object(ObjectRights::RecvEndpoint::BIND_NOTIF)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (in.slot->type() != CapType::Notification) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
            if (!in.slot->has_rights(CapRights::WRITE)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            auto notif_data = TypedCap<NotificationData>::from(in.slot);
            if (!notif_data || !notif_data->notification) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            std::uint64_t badge = args.payload[0];
            ep->bind_notification(notif_data->notification, badge);
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case RecvEndpointOp::UnbindNotification: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            if (!resolved.slot->rights().has_object(ObjectRights::RecvEndpoint::BIND_NOTIF)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            ep->unbind_notification();
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        default:
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

InvocationOutcome dispatch_kernel_invocation(Thread* cur, const ResolvedSlot& resolved, const InvocationArgs& args) {
    switch (resolved.slot->type()) {
        case CapType::RecvEndpoint:
            return dispatch_recv_endpoint_invocation(cur, resolved, args);
        case CapType::CNode:
            return dispatch_cnode_invocation(cur, resolved, args);
        case CapType::TCB:
            return dispatch_tcb_invocation(cur, resolved, args);
        case CapType::Notification:
            return dispatch_notif_invocation(cur, resolved, args);
        case CapType::PageTable:
        case CapType::VSpace:
            return dispatch_pt_invocation(cur, resolved, args);
        case CapType::Ram:
            return dispatch_ram_invocation(cur, resolved, args);
        case CapType::ObjectSlab:
            return dispatch_slab_invocation(cur, resolved, args);
        case CapType::Baton:
            return dispatch_baton_invocation(cur, resolved, args);
        case CapType::IRQHandler:
            return dispatch_irq_invocation(cur, resolved, args);
        case CapType::IOPort:
            return dispatch_ioport_invocation(cur, resolved, args);
        case CapType::Frame:
            return dispatch_frame_invocation(cur, resolved, args);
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
    std::uint64_t r12 = tf->r12;
    std::uint64_t recv_cptr = tf->r13;
    std::uint64_t raw_rax = tf->rax;
    IpcSendCapMode cap_mode = get_ipc_cap_mode(raw_rax);
    std::uint64_t send_cptr = (cap_mode != IpcSendCapMode::NONE) ? r12 : CPTR_NULL;

    ResolvedSlot resolved = resolve_cslot(cur, rdi);
    if (resolved.error != 0) {
        set_ipc_status_only(cur, static_cast<std::uint64_t>(resolved.error));
        return {cur, DispatchMode::Normal};
    }
    if (!resolved.slot || resolved.slot->is_null()) {
        set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID_CPTR));
        return {cur, DispatchMode::Normal};
    }
    if (resolved.slot->type() == CapType::Placeholder) {
        set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID_TYPE));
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
        Capability* send_src_slot = nullptr;

        if (cap_mode != IpcSendCapMode::NONE) {
            if (!sender_ep_slot->has_rights(CapRights::GRANT)) {
                set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_PERM));
                return {cur, DispatchMode::Normal};
            }
            if (send_cptr == CPTR_NULL) {
                set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID_CPTR));
                return {cur, DispatchMode::Normal};
            }
            if (send_cptr == CPTR_ROOT) {
                set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_PERM));
                return {cur, DispatchMode::Normal};
            }
            ResolvedSlot src_res = resolve_cslot(cur, send_cptr);
            if (src_res.error != 0 || !src_res.slot || src_res.slot->is_null()) {
                set_ipc_status_only(cur, static_cast<std::uint64_t>(src_res.error != 0 ? src_res.error : SYS_ERR_INVALID));
                return {cur, DispatchMode::Normal};
            }
            if (src_res.slot->type() == CapType::Placeholder) {
                set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_INVALID_TYPE));
                return {cur, DispatchMode::Normal};
            }
            if (!src_res.slot->can_duplicate() || !src_res.slot->has_rights(CapRights::GRANT)) {
                set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_PERM));
                return {cur, DispatchMode::Normal};
            }
            send_src_slot = src_res.slot;
        }

        Thread* receiver = ep->pop_recv_waiter();
        while (receiver && (receiver->is_dead() || receiver->pml4_phys.get() == 0)) {
            receiver->blocking_ep = nullptr;
            consume_or_release_recv_placeholder(receiver);
            receiver = ep->pop_recv_waiter();
        }

        bool nonblock = is_nonblock(raw_rax) || (ep_cap->mode == static_cast<std::uint64_t>(ChannelMode::CALL_NONBLOCK));
        if (nonblock && !receiver) {
            set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_WOULDBLOCK));
            return {cur, DispatchMode::Normal};
        }

        RecvSlotValidation recv_val = validate_recv_slot(cur, recv_cptr);
        if (recv_val.error != 0) {
            if (receiver) {
                receiver->blocking_ep = ep;
                ep->push_front_recv_waiter(receiver);
            }
            set_ipc_status_only(cur, static_cast<std::uint64_t>(recv_val.error));
            return {cur, DispatchMode::Normal};
        }

        cur->ipc_has_send_cap = false;
        cur->ipc_send_flags = 0;
        if (cap_mode != IpcSendCapMode::NONE) {
            if (!cap_ipc_derive_slot(send_src_slot, &cur->ipc_send_slot)) {
                if (receiver) {
                    receiver->blocking_ep = ep;
                    ep->push_front_recv_waiter(receiver);
                }
                set_ipc_status_only(cur, static_cast<std::uint64_t>(SYS_ERR_PERM));
                return {cur, DispatchMode::Normal};
            }
            cur->ipc_has_send_cap = true;
            cur->ipc_send_flags = (cap_mode == IpcSendCapMode::COPY_REVOKE) ? IPC_SEND_FLAG_AUTOREVOKE : 0;
        }

        std::uint64_t sender_badge = ep_cap->badge;
        cur->reply_grant_allowed = sender_ep_slot->rights().has(CommRights::GRANT) ||
                                   sender_ep_slot->rights().has(CommRights::GRANT_REPLY);
        cur->ipc_badge = sender_badge;
        cur->ipc_has_grant = sender_ep_slot->has_rights(CapRights::GRANT);

        if (recv_val.slot) {
            place_recv_placeholder(cur, recv_val.slot, recv_val.parent_cnode);
        }

        if (receiver) {
            receiver->blocking_ep = nullptr;
            Capability* server_recv_slot = consume_or_release_recv_placeholder(receiver);
            bool cap_transferred = false;
            if (cur->ipc_has_send_cap && server_recv_slot != nullptr && server_recv_slot->is_null()) {
                cap_transferred = cap_ipc_derive_slot(&cur->ipc_send_slot, server_recv_slot);
            }
            IpcPayload out_payload{rsi, rdx, r10, r8, r9, (cap_mode == IpcSendCapMode::NONE) ? r12 : 0ULL};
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

        if (cur->is_irq_handling()) {
            return Kernel::instance().getScheduler().demoteIrqOnBlockOrExit(baton_to_lend, false);
        }

        std::uint64_t now = oz::x86_64::rdtsc();
        Thread* next = Kernel::instance().getScheduler().popBatonAndReturnToCaller(
            cur, baton_to_lend, SchedReason::BLOCKED, now);
        return {next, DispatchMode::Normal};
    }

    // Kernel Object Invocation
    InvocationArgs args = make_invocation_args(rdi, rsi, rdx, r10, r8, r9, r12, recv_cptr, raw_rax);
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
    if (outcome.tier1_error) {
        set_ipc_status_only(cur, outcome.payload.data[0]);
    } else {
        set_invocation_result(cur, outcome.payload, outcome.cap_attached, cap_mode != IpcSendCapMode::NONE);
    }

    // 3. Check self VSpace eviction
    if (cur->pml4_phys.get() == 0) {
        consume_or_release_recv_placeholder(cur);
        cleanup_ipc_send_slot(cur);
        cur->state = ThreadState::Unconfigured;
        std::uint64_t now = oz::x86_64::rdtsc();
        if (cur->call_prev != nullptr || cur->call_next != nullptr) {
            if (teardown_call_chain_on_death(cur, true)) {
                return resolve_safe_fallback(sched.takePendingDestructionDecision());
            }
        }
        if (cur->is_irq_handling()) {
            return sched.perform_irq_timeout_unwind(cur->get_active_baton());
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
