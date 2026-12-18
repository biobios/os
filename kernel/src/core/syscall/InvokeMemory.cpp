#include "core/syscall/InvocationHelpers.hpp"
#include "core/PageTableObject.hpp"
#include "core/IOPageTableObject.hpp"
#include "core/RamObject.hpp"
#include "hardware/IOMMU.hpp"

namespace oz {

InvocationOutcome dispatch_pt_invocation(Thread* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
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
            auto in = resolve_invocation_input_cap(ctx, resolved.slot, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!resolved.slot->rights().has_object(ObjectRights::PageTable::MAP)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (in.slot->type() != CapType::Frame) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
            if (!in.slot->rights().has_object(ObjectRights::Memory::READ)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            std::size_t index = 0;
            if (!pt_obj->validate_index(args.payload[0], index)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            std::uint64_t page_offset = args.payload[1];
            std::uint64_t req_flags = args.payload[2];
            int res = pt_obj->map_frame(index, in.slot, page_offset, req_flags);
            return InvocationOutcome::payloadOnly(IpcPayload(res));
        }

        case PTOp::MapTable: {
            auto in = resolve_invocation_input_cap(ctx, resolved.slot, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!resolved.slot->rights().has_object(ObjectRights::PageTable::MAP)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (in.slot->type() != CapType::PageTable && in.slot->type() != CapType::VSpace) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
            if (!in.slot->rights().has_object(ObjectRights::PageTable::MAP)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            std::size_t index = 0;
            if (!pt_obj->validate_index(args.payload[0], index)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            int res = pt_obj->map_child_table(index, in.slot);
            return InvocationOutcome::payloadOnly(IpcPayload(res));
        }

        case PTOp::Unmap: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            if (!resolved.slot->rights().has_object(ObjectRights::PageTable::UNMAP)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            std::size_t index = 0;
            if (!pt_obj->validate_index(args.payload[0], index)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(pt_obj->unmap_entry(index)));
        }

        default:
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

InvocationOutcome dispatch_iopt_invocation(Thread* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
    if (!resolved.slot || resolved.slot->type() != CapType::IOPageTable) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto iopt_cap = TypedCap<IOPageTableData>::from(resolved.slot);
    if (!iopt_cap || !iopt_cap->table) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    auto* iopt_obj = iopt_cap->table;

    auto op = static_cast<IOPTOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE) op = IOPTOp::Derive;
    switch (op) {
        case IOPTOp::Derive:
            return handle_object_derive(ctx, resolved.slot, args);

        case IOPTOp::MapFrame: {
            auto in = resolve_invocation_input_cap(ctx, resolved.slot, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!resolved.slot->rights().has_object(ObjectRights::IOPageTable::MAP)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (in.slot->type() != CapType::Frame) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
            std::size_t index = 0;
            if (!iopt_obj->validate_index(args.payload[0], index)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            std::uint64_t page_offset  = args.payload[1];
            std::uint64_t io_map_flags = args.payload[2];
            int res = iopt_obj->map_frame(index, in.slot, page_offset, io_map_flags);
            return InvocationOutcome::payloadOnly(IpcPayload(res));
        }

        case IOPTOp::MapTable: {
            auto in = resolve_invocation_input_cap(ctx, resolved.slot, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!resolved.slot->rights().has_object(ObjectRights::IOPageTable::MAP)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (in.slot->type() != CapType::IOPageTable) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
            if (!in.slot->rights().has_object(ObjectRights::IOPageTable::MAP)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            std::size_t index = 0;
            if (!iopt_obj->validate_index(args.payload[0], index)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            int res = iopt_obj->map_child_table(index, in.slot);
            return InvocationOutcome::payloadOnly(IpcPayload(res));
        }

        case IOPTOp::Unmap: {
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            if (!resolved.slot->rights().has_object(ObjectRights::IOPageTable::UNMAP)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            std::size_t index = 0;
            if (!iopt_obj->validate_index(args.payload[0], index)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(iopt_obj->unmap_entry(index)));
        }

        default:
            if (args.send_cap_mode != IpcSendCapMode::NONE) return InvocationOutcome::tier1Error(SYS_ERR_INVALID);
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

InvocationOutcome dispatch_ram_invocation(Thread* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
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
            if (args.payload[0] > 0xFFFFFFFFULL) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
            CapType type = to_retype_cap_type(static_cast<std::uint32_t>(args.payload[0]));
            std::uint64_t arg = args.payload[1];

            CapRights parent_r = resolved.slot->rights();
            CapRights child_rights(parent_r.slot, parent_r.comm, CapRights::ALL.object);

            if (type == ObjectType::Frame) {
                std::uint64_t pages = (arg == 0) ? 1 : arg;
                if (pages > 0xFFFFFFFFULL) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                std::uintptr_t phys = 0;
                if (!ram->alloc_back_pages(pages, phys, true)) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
                }
                init_frame_slot(out.slot, phys, static_cast<std::uint32_t>(pages), child_rights, 0);
                cdt_insert_child(ram->children_root_ptr(), out.slot);
                return InvocationOutcome::capAttached();
            } else if (type == ObjectType::PageTable || type == ObjectType::VSpace) {
                if (type == ObjectType::VSpace && arg != 0 && arg != 4) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                }
                std::uint64_t level = (type == ObjectType::VSpace && arg == 0) ? 4 : arg;
                if (level < 1 || level > 4) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                PageTableObject* pt = ram->retype_pagetable(static_cast<std::uint8_t>(level));
                if (!pt) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
                init_pagetable_object_slot(out.slot, pt, static_cast<std::uint8_t>(level), child_rights);
                cdt_insert_child(ram->children_root_ptr(), out.slot);
                return InvocationOutcome::capAttached();
            } else if (type == ObjectType::IOPageTable) {
                std::uint64_t level = (arg == 0) ? iommu::pt_levels() : arg;
                if (level < 1 || level > iommu::pt_levels()) {
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                }
                IOPageTableObject* iopt = ram->retype_io_pagetable(static_cast<std::uint8_t>(level));
                if (!iopt) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
                init_io_pagetable_slot(out.slot, iopt, static_cast<std::uint8_t>(level), child_rights);
                cdt_insert_child(ram->children_root_ptr(), out.slot);
                return InvocationOutcome::capAttached();
            } else if (type == ObjectType::CNode) {
                if (arg == 0 || arg > MAX_CNODE_SIZE_BITS) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                CNode* cnode = ram->retype_cnode(static_cast<std::uint8_t>(arg));
                if (!cnode) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
                init_cnode_slot(out.slot, cnode, child_rights);
                cdt_insert_child(ram->children_root_ptr(), out.slot);
                return InvocationOutcome::capAttached();
            } else if (type == ObjectType::RecvEndpoint) {
                if (arg != 0) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                Endpoint* ep = ram->retype_endpoint();
                if (!ep) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
                init_recv_endpoint_slot(out.slot, ep, child_rights);
                cdt_insert_child(ram->children_root_ptr(), out.slot);
                return InvocationOutcome::capAttached();
            } else if (type == ObjectType::Notification) {
                if (arg != 0) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                Notification* notif = ram->retype_notification();
                if (!notif) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
                init_notification_slot(out.slot, notif, child_rights);
                cdt_insert_child(ram->children_root_ptr(), out.slot);
                return InvocationOutcome::capAttached();
            } else if (type == ObjectType::Baton) {
                if (arg != 0) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                Baton* baton = ram->retype_baton();
                if (!baton) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
                init_baton_slot(out.slot, baton, child_rights);
                cdt_insert_child(ram->children_root_ptr(), out.slot);
                return InvocationOutcome::capAttached();
            } else if (type == ObjectType::TCB) {
                if (arg != 0) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                TCB* tcb = ram->retype_tcb();
                if (!tcb) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
                init_tcb_slot(out.slot, tcb, child_rights);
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
            if (!ram->slice(page_count, out.slot, resolved.slot->rights())) {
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
            return InvocationOutcome::payloadOnly(IpcPayload(
                0, ram->total_bytes(), ram->remaining_bytes(), ram->remaining_pages()));
        }

        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

InvocationOutcome dispatch_frame_invocation(Thread* ctx, const ResolvedSlot& resolved, const InvocationArgs& args) {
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

    if (!resolved.slot->rights().has_object(ObjectRights::Memory::READ) && op != FrameOp::DeriveSubFrame) {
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
            CapRights req_rights{};
            if (!parse_cap_rights_arg(args.payload[2], req_rights)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            if (req_rights.raw() == CapRights::ALL.raw()) {
                req_rights = resolved.slot->rights();
            }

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
                            req_rights, frame->frame_flags, frame->owner_device);
            cdt_insert_child(resolved.slot, out.slot);
            return InvocationOutcome::capAttached();
        }
        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

} // namespace oz
