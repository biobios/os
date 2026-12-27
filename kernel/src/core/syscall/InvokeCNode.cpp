#include "core/syscall/InvocationHelpers.hpp"
#include "core/mem/IOPageTableObject.hpp"
#include "core/mem/PageTableObject.hpp"
#include "core/mem/RamObject.hpp"
#include "utils/utils.hpp"

namespace oz {

InvocationOutcome dispatch_cnode_invocation(Thread* ctx, PinnedReceiver& receiver, const InvocationArgs& args) {
    if (receiver.type() != CapType::CNode) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    if (args.op == GENERIC_OP_DERIVE) {
        return handle_object_derive(ctx, receiver, args);
    }
    if (auto err = require_no_input_cap(args); err != 0) {
        return InvocationOutcome::tier1Error(err);
    }
    auto cnode_opt = PinnedCapRefOf<CNodeData>::try_from(receiver.pin);
    if (!cnode_opt || !(*cnode_opt)->cnode) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    auto cnode_cap = *cnode_opt;
    auto* cnode = cnode_cap->cnode.get();
    CapSlot* receiver_slot = receiver.cdt_parent_slot();

    auto resolve_dest = [&](std::uint64_t cptr) -> ResolvedSlot {
        return resolve_cslot(receiver_slot, cptr, receiver.parent_rights);
    };

    auto resolve_src = [&](std::uint64_t cptr) -> ResolvedSlot {
        return resolve_cslot(receiver_slot, cptr, receiver.parent_rights);
    };

    auto op = static_cast<CNodeOp>(args.op);
    switch (op) {
        case CNodeOp::Derive: {
            // payload[0] = src_cptr, payload[1] = requested_rights, r13 = dest_cptr
            auto out = resolve_invocation_output_slot(ctx, args, true);
            if (out.tier1_err != 0) {
                return InvocationOutcome::tier1Error(out.tier1_err);
            }
            if (!cnode_cap.has_right(ObjectRights::CNode::INSERT)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            auto res_src = resolve_src(args.payload[0]);
            if (res_src.error != 0) return InvocationOutcome::payloadOnly(IpcPayload(res_src.error));
            auto g_slots = lock_set_ordered(
                "cnode_derive_slots",
                receiver_slot->slot_lock(), res_src.slot->slot_lock(), out.slot->slot_lock());
            if (!out.slot->is_null()) return InvocationOutcome::tier1Error(SYS_ERR_SLOT_OCCUPIED);
            if (res_src.slot->is_null()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            if (res_src.slot->type() == CapType::Placeholder) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));

            CapRights requested_rights{};
            if (!parse_cap_rights_arg(args.payload[1], requested_rights)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }

            SpinlockGuard g_cdt(cdt_lock_for_slot(*res_src.slot), "cnode_derive_cdt");
            if (!res_src.slot->cdt().is_linked()) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            auto derived = res_src.slot->derive_via(*receiver_slot, requested_rights, 0);
            if (!derived) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            *out.slot = std::move(*derived);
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
            if (!res_src.slot) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));

            auto g_slots = lock_set_ordered(
                "cnode_copy_slots",
                res_dest.slot->slot_lock(), res_src.slot->slot_lock());
            if (!res_dest.slot->is_null()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
            if (res_src.slot->is_null()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            if (res_src.slot->type() == CapType::Placeholder) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            if (!res_src.slot->rights().has(SlotRights::DUPLICATE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));

            CapRights new_rights{};
            if (!parse_cap_rights_arg(args.payload[2], new_rights)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            SpinlockGuard g_cdt(cdt_lock_for_slot(*res_src.slot), "cnode_copy_cdt");
            if (!res_src.slot->cdt().is_linked()) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            auto derived = res_src.slot->derive(new_rights, 0, 0);
            if (!derived) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            *res_dest.slot = std::move(*derived);
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case CNodeOp::Mint: {
            // payload[0] = dest_cptr, payload[1] = src_cptr, payload[2] = rights, payload[3] = badge/mask_lo, payload[4] = mask_hi
            ResolvedSlot res_dest = resolve_dest(args.payload[0]);
            if (res_dest.error != 0) return InvocationOutcome::payloadOnly(IpcPayload(res_dest.error));
            if (!res_dest.slot || !res_dest.slot->is_null()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
            if (!res_dest.parent_rights.has_object(ObjectRights::CNode::INSERT)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));

            auto res_src = resolve_src(args.payload[1]);
            if (res_src.error != 0) return InvocationOutcome::payloadOnly(IpcPayload(res_src.error));
            if (!res_src.slot) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));

            auto g_slots = lock_set_ordered(
                "cnode_mint_slots",
                res_dest.slot->slot_lock(), res_src.slot->slot_lock());
            if (!res_dest.slot->is_null()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_BUSY));
            if (res_src.slot->is_null()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            if (res_src.slot->type() == CapType::Placeholder) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            if (!res_src.slot->rights().has(SlotRights::DUPLICATE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));

            CapRights new_rights{};
            if (!parse_cap_rights_arg(args.payload[2], new_rights)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            std::uint64_t badge = args.payload[3];
            std::uint64_t badge_hi = args.payload[4];
            const bool has_badge = (badge != 0 || badge_hi != 0);

            if (has_badge) {
                if (res_src.slot->type() == CapType::SendEndpoint) {
                    if (badge_hi != 0) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    const auto* ep = res_src.slot->as<SendEndpointData>();
                    if (!ep || ep->badge != 0) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                } else if (res_src.slot->type() == CapType::SendNotification) {
                    const auto* notif = res_src.slot->as<SendNotificationData>();
                    if (!notif || notif->mask[0] != 0 || notif->mask[1] != 0) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                    }
                } else {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                }
            }

            SpinlockGuard g_cdt(cdt_lock_for_slot(*res_src.slot), "cnode_mint_cdt");
            if (!res_src.slot->cdt().is_linked()) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            auto derived = res_src.slot->derive(
                new_rights, has_badge ? badge : 0, has_badge ? badge_hi : 0);
            if (!derived) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            *res_dest.slot = std::move(*derived);
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case CNodeOp::Delete: {
            // payload[0] = target_cptr
            auto res = resolve_dest(args.payload[0]);
            if (res.error != 0) return InvocationOutcome::payloadOnly(IpcPayload(res.error));
            if (!res.slot) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            if (!res.parent_rights.has_object(ObjectRights::CNode::REMOVE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));

            DetachedCapSlot detached{};
            {
                SpinlockGuard g_slot(res.slot->slot_lock(), "cnode_delete_slot");
                if (res.slot->is_null()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                SpinlockGuard g_cdt(cdt_lock_for_slot(*res.slot), "cnode_delete_cdt");
                res.slot->detach_into(detached);
            }
            detached.reset();
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case CNodeOp::Revoke: {
            // payload[0] = target_cptr
            auto res = resolve_src(args.payload[0]);
            if (res.error != 0) return InvocationOutcome::payloadOnly(IpcPayload(res.error));
            if (!res.slot) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            RevokeBatch batch{};
            bool first_iter = true;
            while (true) {
                {
                    SpinlockGuard g_slot(res.slot->slot_lock(), "cnode_revoke_slot");
                    if (res.slot->is_null()) {
                        if (first_iter) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                        break;
                    }
                    if (res.slot->type() == CapType::Placeholder) {
                        if (first_iter) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
                        break;
                    }
                    if (first_iter && !res.slot->rights().has(SlotRights::REVOKE)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
                    }
                    first_iter = false;

                    SpinlockGuard g_cdt(cdt_lock_for_slot(*res.slot), "cnode_revoke_cdt");
                    if (detail::cdt_collect_preorder_revoke_batch_locked(
                            const_cast<CdtHeader*>(res.slot->cdt().cdt_header()), batch) == 0) {
                        break;
                    }
                }
                detail::cdt_release_revoke_batch_and_drain(batch);
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case CNodeOp::SetGuard: {
            if (!cnode) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            // payload[0] = target_cptr, payload[1] = guard_val, payload[2] = guard_size
            auto res = resolve_dest(args.payload[0]);
            if (res.error != 0) return InvocationOutcome::payloadOnly(IpcPayload(res.error));
            if (!res.slot) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            if (!res.parent_rights.has_object(ObjectRights::CNode::INSERT | ObjectRights::CNode::REMOVE)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            if (args.payload[2] >= 64) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            std::uint64_t guard_val = args.payload[1];
            std::uint8_t guard_size = static_cast<std::uint8_t>(args.payload[2] & 0xFF);
            if ((guard_size == 0 && guard_val != 0) ||
                (guard_size > 0 && (guard_val >> guard_size) != 0)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }

            SpinlockGuard g_slot(res.slot->slot_lock(), "cnode_setguard_slot");
            if (res.slot->type() != CapType::CNode) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            if (auto* target_cn = res.slot->as<CNodeData>()) {
                target_cn->guard_val  = guard_val;
                target_cn->guard_size = guard_size;
            }
            return InvocationOutcome::payloadOnly(IpcPayload(0));
        }

        case CNodeOp::Identify: {
            // payload[0] = target_cptr -> returns (0, packed_meta, size)
            auto res = resolve_dest(args.payload[0]);
            if (res.error != 0) return InvocationOutcome::payloadOnly(IpcPayload(res.error));
            if (!res.slot) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));

            SpinlockGuard g_slot(res.slot->slot_lock(), "cnode_identify_slot");
            if (res.slot->is_null()) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));

            std::uint8_t  type      = static_cast<std::uint8_t>(res.slot->type());
            std::uint8_t  level     = 0;
            std::uint8_t  is_mapped = 0;
            std::uint32_t rights    = static_cast<std::uint32_t>(res.slot->rights());
            std::uint64_t size      = 0;

            if (res.slot->type() == CapType::Frame) {
                if (const auto* f = res.slot->as<FrameData>()) {
                    size = static_cast<std::uint64_t>(f->page_count) * 4096ULL;
                }
            } else if (res.slot->type() == CapType::PageTable || res.slot->type() == CapType::VSpace) {
                if (const auto* pt = res.slot->as<PageTableData>()) {
                    if (pt->self_pt) level = pt->self_pt->level();
                }
                size = 4096;
            } else if (res.slot->type() == CapType::IOPageTable) {
                if (const auto* iopt = res.slot->as<IOPageTableData>()) {
                    if (iopt->table) level = iopt->table->level();
                }
                size = 4096;
            } else if (res.slot->type() == CapType::Ram) {
                if (const auto* r = res.slot->as<RamData>()) {
                    if (r->ram) size = r->ram->total_bytes();
                }
            } else if (res.slot->type() == CapType::IommuGroup) {
                if (const auto* g = res.slot->as<IommuGroupData>()) {
                    size = g->group_id;
                }
            } else if (res.slot->type() == CapType::Device) {
                if (const auto* d = res.slot->as<DeviceData>()) {
                    size = d->segment_bdf;
                }
            } else if (res.slot->type() == CapType::CpuCore) {
                if (const auto* c = res.slot->as<CpuCoreData>()) {
                    size = c->cpu_id;
                }
            }

            std::uint64_t packed_meta =
                static_cast<std::uint64_t>(type) |
                (static_cast<std::uint64_t>(level) << 8) |
                (static_cast<std::uint64_t>(is_mapped) << 16) |
                (static_cast<std::uint64_t>(rights) << 32);

            return InvocationOutcome::payloadOnly(IpcPayload(0, packed_meta, size));
        }

        case CNodeOp::Write: {
#ifdef OZ_DEBUG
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
#else
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NOT_SUPPORTED));
#endif
        }

        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

} // namespace oz
