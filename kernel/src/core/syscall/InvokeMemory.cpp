#include "core/syscall/InvocationHelpers.hpp"
#include "core/PageTableObject.hpp"
#include "core/RamObject.hpp"

namespace oz {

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
            if (!pt_obj->resolve_index(args.payload[0], index)) {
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
            if (!pt_obj->resolve_index(args.payload[0], index)) {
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
            if (!pt_obj->resolve_index(args.payload[0], index)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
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

            CapRights parent_r = resolved.slot->rights();
            CapRights child_rights(parent_r.slot, parent_r.comm, CapRights::ALL.object);

            if (type == ObjectType::Frame) {
                std::uint64_t pages = (arg == 0) ? 1 : arg;
                if (pages > 0xFFFFFFFFULL) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                if (!ram->can_alloc_pages(pages, 1)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
                std::uintptr_t phys = 0;
                ram->alloc_pages(pages, 1, phys, true);
                init_frame_slot(out.slot, phys, static_cast<std::uint32_t>(pages), child_rights, 0);
                cdt_insert_child(ram->children_root_ptr(), out.slot);
                return InvocationOutcome::capAttached();
            } else if (type == ObjectType::PageTable || type == ObjectType::VSpace) {
                std::uint64_t level = (type == ObjectType::VSpace && arg == 0) ? 4 : arg;
                if (level < 1 || level > 4) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                if (!ram->can_alloc_pages(8, 8)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
                PageTableObject* pt = ram->retype_pagetable(static_cast<std::uint8_t>(level));
                if (!pt) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
                init_pagetable_object_slot(out.slot, pt, static_cast<std::uint8_t>(level), child_rights);
                cdt_insert_child(ram->children_root_ptr(), out.slot);
                return InvocationOutcome::capAttached();
            } else if (type == ObjectType::CNode) {
                if (arg == 0 || arg > MAX_CNODE_SIZE_BITS) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                CNode* cnode = ram->retype_cnode(static_cast<std::uint8_t>(arg));
                if (!cnode) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
                init_cnode_slot(out.slot, cnode, child_rights);
                cdt_insert_child(ram->children_root_ptr(), out.slot);
                return InvocationOutcome::capAttached();
            } else if (type == ObjectType::ObjectSlab) {
                std::uint64_t slot_size = (arg == 0) ? 256 : arg;
                if (!ObjectSlab::is_valid_slot_size(slot_size)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                if (!ram->can_alloc_pages(1, 1)) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
                ObjectSlab* slab = ram->retype_slab(static_cast<std::uint16_t>(slot_size));
                if (!slab) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
                init_slab_slot(out.slot, slab, CapRights::for_slab(parent_r.slot, parent_r.comm, ObjectRights::Slab::ALL));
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
            std::int64_t err = slab->create_object(obj_type, out.slot, resolved.slot->rights());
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

} // namespace oz
