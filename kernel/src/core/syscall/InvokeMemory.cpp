#include "core/syscall/InvocationHelpers.hpp"
#include "core/mem/PageTableObject.hpp"
#include "core/mem/IOPageTableObject.hpp"
#include "core/mem/RamObject.hpp"
#include "hardware/IOMMU.hpp"
#include "memory/Address.hpp"

namespace oz {

namespace {

struct CpuPtTraits {
    using ObjectType = PageTableObject;
    using CapData    = PageTableData;
    using OpEnum     = PTOp;

    static constexpr auto MAP_RIGHT   = ObjectRights::PageTable::MAP;
    static constexpr auto UNMAP_RIGHT = ObjectRights::PageTable::UNMAP;

    static constexpr bool is_valid_cap_type(CapType t) {
        return CapTraits<CapData>::matches(t);
    }
    static ObjectType* extract_obj(CapSlotRefOf<CapData> cap) {
        return cap->self_pt.get();
    }
};

struct IoPtTraits {
    using ObjectType = IOPageTableObject;
    using CapData    = IOPageTableData;
    using OpEnum     = IOPTOp;

    static constexpr auto MAP_RIGHT   = ObjectRights::IOPageTable::MAP;
    static constexpr auto UNMAP_RIGHT = ObjectRights::IOPageTable::UNMAP;

    static constexpr bool is_valid_cap_type(CapType t) {
        return CapTraits<CapData>::matches(t);
    }
    static ObjectType* extract_obj(CapSlotRefOf<CapData> cap) {
        return cap->table.get();
    }
};

template <typename Traits>
InvocationOutcome dispatch_table_invocation(
    Thread* ctx, CapSlot& receiver_slot, const InvocationArgs& args) {
    if (!Traits::is_valid_cap_type(receiver_slot.type())) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto cap_opt = CapSlotRefOf<typename Traits::CapData>::try_from(receiver_slot);
    if (!cap_opt) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
    auto cap = *cap_opt;
    typename Traits::ObjectType* obj = Traits::extract_obj(cap);
    if (!obj) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }

    auto op = static_cast<typename Traits::OpEnum>(args.op);
    if (args.op == GENERIC_OP_DERIVE || op == Traits::OpEnum::Derive) {
        return handle_object_derive(ctx, receiver_slot, args);
    }
    if (auto err = require_no_input_cap_unless_accepted(op, args); err != 0) {
        return InvocationOutcome::tier1Error(err);
    }
    switch (op) {
        case Traits::OpEnum::MapFrame: {
            auto in = resolve_invocation_input_cap(ctx, receiver_slot, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!cap.has_right(Traits::MAP_RIGHT)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (!in.slot.as<FrameData>()) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
            std::size_t index = 0;
            if (!obj->validate_index(args.payload[0], index)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            int res = obj->map_frame(index, &in.slot, args.payload[1], args.payload[2]);
            return InvocationOutcome::payloadOnly(IpcPayload(res));
        }

        case Traits::OpEnum::MapTable: {
            auto in = resolve_invocation_input_cap(ctx, receiver_slot, args, true);
            if (in.tier1_err != 0) return InvocationOutcome::tier1Error(in.tier1_err);

            if (!cap.has_right(Traits::MAP_RIGHT)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            auto child_opt = CapSlotRefOf<typename Traits::CapData>::try_from(in.slot);
            if (!child_opt) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
            if (!(*child_opt).has_right(Traits::MAP_RIGHT)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            std::size_t index = 0;
            if (!obj->validate_index(args.payload[0], index)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            int res = obj->map_child_table(index, &in.slot);
            return InvocationOutcome::payloadOnly(IpcPayload(res));
        }

        case Traits::OpEnum::Unmap: {
            if (!cap.has_right(Traits::UNMAP_RIGHT)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            std::size_t index = 0;
            if (!obj->validate_index(args.payload[0], index)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(obj->unmap_entry(index)));
        }

        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

}  // namespace

InvocationOutcome dispatch_pt_invocation(Thread* ctx, CapSlot& receiver_slot, const InvocationArgs& args) {
    return dispatch_table_invocation<CpuPtTraits>(ctx, receiver_slot, args);
}

InvocationOutcome dispatch_iopt_invocation(Thread* ctx, CapSlot& receiver_slot, const InvocationArgs& args) {
    return dispatch_table_invocation<IoPtTraits>(ctx, receiver_slot, args);
}

InvocationOutcome dispatch_ram_invocation(Thread* ctx, CapSlot& receiver_slot, const InvocationArgs& args) {
    if (receiver_slot.type() != CapType::Ram) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }
    auto ram_opt = CapSlotRefOf<RamData>::try_from(receiver_slot);
    if (!ram_opt || !(*ram_opt)->ram) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    auto ram_cap = *ram_opt;
    RamObject* ram = ram_cap->ram.get();

    auto op = static_cast<RamOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE || op == RamOp::Derive) {
        return handle_object_derive(ctx, receiver_slot, args);
    }

    if (auto err = require_no_input_cap(args); err != 0) {
        return InvocationOutcome::tier1Error(err);
    }

    switch (op) {
        case RamOp::Retype: {
            auto out = resolve_invocation_output_slot(ctx, args, true);
            if (out.tier1_err != 0) return InvocationOutcome::tier1Error(out.tier1_err);

            if (!ram_cap.has_right(ObjectRights::Ram::RETYPE)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            if (args.payload[0] > 0xFFFFFFFFULL) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
            CapType type = to_retype_cap_type(static_cast<std::uint32_t>(args.payload[0]));
            std::uint64_t arg = args.payload[1];

            CapRights parent_r = receiver_slot.rights();
            CapRights child_rights = CapRights::from_parts(parent_r.slot, parent_r.comm, CapRights::ALL.object);

            switch (type) {
                case CapType::Frame: {
                    std::uint64_t pages = (arg == 0) ? 1 : arg;
                    if (pages > 0xFFFFFFFFULL) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    PhysFrame phys{};
                    if (!ram->alloc_back_pages(pages, phys, true)) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
                    }
                    *out.slot = CapSlot::create<FrameData>(
                        ram->children_root_ptr(), child_rights,
                        phys.raw(), static_cast<std::uint32_t>(pages), 0u);
                    return InvocationOutcome::capAttached();
                }
                case CapType::PageTable:
                case CapType::VSpace: {
                    if (type == CapType::VSpace && arg != 0 && arg != 4) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    }
                    std::uint64_t level = (type == CapType::VSpace && arg == 0) ? 4 : arg;
                    if (level < 1 || level > 4) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    RefPtr<PageTableObject> pt = ram->retype_pagetable(static_cast<std::uint8_t>(level));
                    if (!pt) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
                    const CapType pt_type = (level == 4) ? CapType::VSpace : CapType::PageTable;
                    *out.slot = CapSlot::create<PageTableData>(
                        ram->children_root_ptr(), pt_type, child_rights, std::move(pt));
                    return InvocationOutcome::capAttached();
                }
                case CapType::IOPageTable: {
                    std::uint64_t level = (arg == 0) ? iommu::pt_levels() : arg;
                    if (level < 1 || level > iommu::pt_levels()) {
                        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    }
                    RefPtr<IOPageTableObject> iopt = ram->retype_io_pagetable(static_cast<std::uint8_t>(level));
                    if (!iopt) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
                    *out.slot = CapSlot::create<IOPageTableData>(
                        ram->children_root_ptr(), child_rights, std::move(iopt));
                    return InvocationOutcome::capAttached();
                }
                case CapType::CNode: {
                    if (arg == 0 || arg > MAX_CNODE_SIZE_BITS) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    RefPtr<CNode> cnode = ram->retype_cnode(static_cast<std::uint8_t>(arg));
                    if (!cnode) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
                    *out.slot = CapSlot::create<CNodeData>(
                        ram->children_root_ptr(), child_rights, std::move(cnode));
                    return InvocationOutcome::capAttached();
                }
                case CapType::RecvEndpoint: {
                    if (arg != 0) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    RefPtr<Endpoint> ep = ram->retype_endpoint();
                    if (!ep) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
                    *out.slot = CapSlot::create<RecvEndpointData>(
                        ram->children_root_ptr(), child_rights, std::move(ep));
                    return InvocationOutcome::capAttached();
                }
                case CapType::RecvNotification: {
                    if (arg != 0) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    RefPtr<Notification> notif = ram->retype_notification();
                    if (!notif) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
                    *out.slot = CapSlot::create<RecvNotificationData>(
                        ram->children_root_ptr(), child_rights, std::move(notif));
                    return InvocationOutcome::capAttached();
                }
                case CapType::SchedNode: {
                    if (arg != 0) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    RefPtr<SchedNode> sched_node = ram->retype_sched_node();
                    if (!sched_node) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
                    *out.slot = CapSlot::create<SchedNodeData>(
                        ram->children_root_ptr(), child_rights, std::move(sched_node));
                    return InvocationOutcome::capAttached();
                }
                case CapType::TCB: {
                    if (arg != 0) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
                    RefPtr<Thread> tcb = ram->retype_tcb();
                    if (!tcb) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
                    *out.slot = CapSlot::create<TcbData>(
                        ram->children_root_ptr(), child_rights, std::move(tcb));
                    return InvocationOutcome::capAttached();
                }
                case CapType::Null:
                case CapType::Ram:
                case CapType::IOPort:
                case CapType::IRQHandler:
                case CapType::SendEndpoint:
                case CapType::Placeholder:
                case CapType::DeviceControl:
                case CapType::IommuGroup:
                case CapType::Device:
                case CapType::SendNotification:
                case CapType::BoundThreadVSpace:
                case CapType::BoundThreadFaultEp:
                case CapType::BoundThreadOwnSched:
                case CapType::BoundSchedCallee:
                case CapType::BoundSchedCaller:
                case CapType::BoundSchedTcb:
                case CapType::BoundIommuGroupIoas:
                case CapType::BoundDeviceIrq:
                case CapType::BoundIrqSched:
                case CapType::BoundSendWaiter:
                case CapType::BoundRecvWaiter:
                case CapType::BoundNotifWaiter:
                case CapType::PtTableShadow:
                case CapType::RamRoot:
                case CapType::IoPtShadow:
                case CapType::PtFrameShadow:
                case CapType::CdtRoot:
                    return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
            }
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
        }

        case RamOp::Slice: {
            auto out = resolve_invocation_output_slot(ctx, args, true);
            if (out.tier1_err != 0) return InvocationOutcome::tier1Error(out.tier1_err);

            if (!ram_cap.has_right(ObjectRights::Ram::SLICE)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            std::uint64_t page_count = args.payload[0];
            RefPtr<RamObject> child = ram->slice(page_count);
            if (!child) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_NO_MEMORY));
            }
            *out.slot = CapSlot::create<RamData>(
                ram->children_root_ptr(), receiver_slot.rights(), std::move(child));
            return InvocationOutcome::capAttached();
        }

        case RamOp::Reset: {
            if (!ram_cap.has_right(ObjectRights::Ram::RESET)) {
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

InvocationOutcome dispatch_frame_invocation(Thread* ctx, CapSlot& receiver_slot, const InvocationArgs& args) {
    if (receiver_slot.type() != CapType::Frame) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID_TYPE));
    }

    auto op = static_cast<FrameOp>(args.op);
    if (args.op == GENERIC_OP_DERIVE || op == FrameOp::Derive) {
        return handle_object_derive(ctx, receiver_slot, args);
    }

    if (auto err = require_no_input_cap(args); err != 0) {
        return InvocationOutcome::tier1Error(err);
    }

    auto frame_opt = CapSlotRefOf<FrameData>::try_from(receiver_slot);
    if (!frame_opt) return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    auto frame = *frame_opt;
    if (!frame.has_right(ObjectRights::Memory::READ) && op != FrameOp::DeriveSubFrame) {
        return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
    }

    switch (op) {
        case FrameOp::GetPhys:
            return InvocationOutcome::payloadOnly(IpcPayload(0, static_cast<std::uint64_t>(frame->phys_base)));
        case FrameOp::GetSize:
            return InvocationOutcome::payloadOnly(IpcPayload(0, static_cast<std::uint64_t>(frame->page_count) * 4096ULL));
        case FrameOp::DeriveSubFrame: {
            auto out = resolve_invocation_output_slot(ctx, args, true);
            if (out.tier1_err != 0) return InvocationOutcome::tier1Error(out.tier1_err);

            if (!frame.has_slot_right(SlotRights::DUPLICATE) ||
                !frame.has_right(ObjectRights::Memory::SUB_FRAME)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }
            std::uint64_t offset_pages = args.payload[0];
            std::uint64_t count_pages  = args.payload[1];
            CapRights req_rights{};
            if (!parse_cap_rights_arg(args.payload[2], req_rights)) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            if (req_rights.raw() == CapRights::ALL.raw()) {
                req_rights = receiver_slot.rights();
            }

            if (count_pages == 0 || offset_pages >= frame->page_count ||
                count_pages > frame->page_count - offset_pages ||
                count_pages > 0xFFFFFFFFULL) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
            }
            if (!req_rights.is_subset_of(receiver_slot.rights())) {
                return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_PERM));
            }

            std::uintptr_t sub_phys = frame->phys_base + offset_pages * 4096ULL;
            *out.slot = receiver_slot.create_child<FrameData>(
                req_rights, sub_phys,
                static_cast<std::uint32_t>(count_pages), frame->frame_flags, frame->owner_device);
            return InvocationOutcome::capAttached();
        }
        default:
            return InvocationOutcome::payloadOnly(IpcPayload(SYS_ERR_INVALID));
    }
}

} // namespace oz
