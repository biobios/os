#include "core/cap/CapOperations.hpp"
#include <memory>

namespace oz {

bool is_same_kernel_object(ConstCapSlotPtr a, ConstCapSlotPtr b) {
    if (!a || !b || a->is_null() || b->is_null()) return false;
    if (a.cdt_node() == b.cdt_node()) return true; // 同一スロット
    if (a->type() != b->type()) return false;

    switch (a->type()) {
        case CapType::Frame: {
            auto fa = TypedCap<FrameData>::from(a);
            auto fb = TypedCap<FrameData>::from(b);
            return fa && fb && (fa->phys_base == fb->phys_base) &&
                   (fa->page_count == fb->page_count) &&
                   (fa->frame_flags == fb->frame_flags) &&
                   (fa->owner_device == fb->owner_device);
        }
        case CapType::IOPort: {
            auto ia = TypedCap<IOPortData>::from(a);
            auto ib = TypedCap<IOPortData>::from(b);
            return ia && ib && (ia->base_port == ib->base_port) && (ia->port_count == ib->port_count);
        }
        case CapType::IRQHandler: {
            auto ia = TypedCap<IRQHandlerData>::from(a);
            auto ib = TypedCap<IRQHandlerData>::from(b);
            return ia && ib && (ia->vector == ib->vector) && (ia->handler == ib->handler);
        }
        case CapType::Ram: {
            auto ra = TypedCap<RamData>::from(a);
            auto rb = TypedCap<RamData>::from(b);
            return ra && rb && ra->ram != nullptr && ra->ram == rb->ram;
        }
        case CapType::PageTable:
        case CapType::VSpace: {
            auto pa = TypedCap<PageTableData>::from(a);
            auto pb = TypedCap<PageTableData>::from(b);
            return pa && pb && pa->self_pt != nullptr && pa->self_pt == pb->self_pt;
        }
        case CapType::IOPageTable: {
            auto ia = TypedCap<IOPageTableData>::from(a);
            auto ib = TypedCap<IOPageTableData>::from(b);
            return ia && ib && ia->table != nullptr && ia->table == ib->table;
        }
        case CapType::RecvEndpoint: {
            auto ea = TypedCap<RecvEndpointData>::from(a);
            auto eb = TypedCap<RecvEndpointData>::from(b);
            return ea && eb && ea->endpoint != nullptr && ea->endpoint == eb->endpoint;
        }
        case CapType::SendEndpoint: {
            auto ea = TypedCap<SendEndpointData>::from(a);
            auto eb = TypedCap<SendEndpointData>::from(b);
            return ea && eb && ea->endpoint != nullptr && ea->endpoint == eb->endpoint;
        }
        case CapType::RecvNotification: {
            auto na = TypedCap<RecvNotificationData>::from(a);
            auto nb = TypedCap<RecvNotificationData>::from(b);
            return na && nb && na->notification != nullptr && na->notification == nb->notification;
        }
        case CapType::SendNotification: {
            auto na = TypedCap<SendNotificationData>::from(a);
            auto nb = TypedCap<SendNotificationData>::from(b);
            return na && nb && na->notification != nullptr && na->notification == nb->notification;
        }
        case CapType::SchedNode: {
            auto ba = TypedCap<SchedNodeData>::from(a);
            auto bb = TypedCap<SchedNodeData>::from(b);
            return ba && bb && ba->sched_node != nullptr && ba->sched_node == bb->sched_node;
        }
        case CapType::TCB: {
            auto ta = TypedCap<TcbData>::from(a);
            auto tb = TypedCap<TcbData>::from(b);
            return ta && tb && ta->tcb != nullptr && ta->tcb == tb->tcb;
        }
        case CapType::CNode: {
            auto ca = TypedCap<CNodeData>::from(a);
            auto cb = TypedCap<CNodeData>::from(b);
            return ca && cb && ca->cnode != nullptr && ca->cnode == cb->cnode;
        }
        case CapType::DeviceControl:
            return true;
        case CapType::IommuGroup: {
            auto ga = TypedCap<IommuGroupData>::from(a);
            auto gb = TypedCap<IommuGroupData>::from(b);
            return ga && gb && ga->group != nullptr && ga->group == gb->group;
        }
        case CapType::Device: {
            auto da = TypedCap<DeviceData>::from(a);
            auto db = TypedCap<DeviceData>::from(b);
            return da && db && da->device != nullptr && da->device == db->device;
        }
        case CapType::Null:
        case CapType::Placeholder:
            return false;
        case CapType::BoundThreadVSpace:
        case CapType::BoundThreadFaultEp:
        case CapType::BoundThreadOwnSched:
        case CapType::BoundSchedCallee:
        case CapType::BoundIommuGroupIoas:
        case CapType::BoundDeviceIrq:
            return false;
        case CapType::PtTableShadow:
        case CapType::PtFrameShadow:
        case CapType::RamRoot:
        case CapType::IoPtShadow:
        case CapType::CdtRoot:
            kernel_panic("is_same_kernel_object: internal CDT node reached CapSlot comparison");
    }
    return false;
}

bool cap_derive_slot(
    CapSlotPtr receiver,
    CapSlotPtr arg1_cap,
    CapSlotPtr dest_slot,
    CapRights requested_rights,
    std::uint64_t badge,
    std::uint64_t badge_hi
) {
    // =========================================================================
    // フェーズ 1: 事前検証（Pre-condition Check）- スロット変更前に全条件を検査
    // =========================================================================

    if (!receiver || receiver->is_null()) return false;
    if (!arg1_cap || arg1_cap->is_null()) return false;
    if (!dest_slot || !dest_slot->is_null()) return false;
    if (receiver->type() == CapType::Placeholder || arg1_cap->type() == CapType::Placeholder) {
        return false;
    }

    if (!arg1_cap->rights().has(SlotRights::DUPLICATE)) {
        return false;
    }

    if (arg1_cap->type() == CapType::SendEndpoint ||
        arg1_cap->type() == CapType::SendNotification) {
        requested_rights.object = 0;
    }
    CapRights final_rights = requested_rights;

    if (is_same_kernel_object(receiver, arg1_cap)) {
        if (!requested_rights.is_subset_of(arg1_cap->rights())) {
            return false;
        }
        if (!requested_rights.is_subset_of(receiver->rights())) {
            return false;
        }
    } else if (receiver->type() == CapType::CNode) {
        auto recv_cnode = TypedCap<CNodeData>::from(receiver);
        if (!recv_cnode || !recv_cnode.has_right(ObjectRights::CNode::INSERT)) {
            return false;
        }
        bool slot_ok = (static_cast<std::uint8_t>(requested_rights.slot) & ~static_cast<std::uint8_t>(arg1_cap->rights().slot)) == 0;
        bool comm_ok = (static_cast<std::uint8_t>(requested_rights.comm) & ~static_cast<std::uint8_t>(arg1_cap->rights().comm)) == 0;
        if (!slot_ok || !comm_ok) {
            return false;
        }
        final_rights = CapRights::from_parts(requested_rights.slot, requested_rights.comm, arg1_cap->rights().object);
    } else {
        return false;
    }

    if (badge != 0 || badge_hi != 0) {
        if (arg1_cap->type() == CapType::SendEndpoint) {
            if (badge_hi != 0) return false;
            auto ep = TypedCap<SendEndpointData>::from(arg1_cap);
            if (!ep || ep->badge != 0) return false;
        } else if (arg1_cap->type() == CapType::SendNotification) {
            auto notif = TypedCap<SendNotificationData>::from(arg1_cap);
            if (!notif || notif->mask[0] != 0 || notif->mask[1] != 0) return false;
        } else {
            return false;
        }
    }

    // =========================================================================
    // フェーズ 2: スロット実体生成・設定（以降は失敗しないことが保証される）
    // =========================================================================

    copy_cap_data(dest_slot, arg1_cap);
    dest_slot->init_header(arg1_cap->type(), final_rights);

    if (badge != 0 || badge_hi != 0) {
        if (auto ep = TypedCap<SendEndpointData>::from(dest_slot)) {
            ep->badge = badge;
        } else if (auto notif = TypedCap<SendNotificationData>::from(dest_slot)) {
            notif->mask[0] = badge;
            notif->mask[1] = badge_hi;
        }
    }

    acquire_slot_references(dest_slot);
    cdt_insert_child(arg1_cap, dest_slot);

    return true;
}

void copy_cap_data(CapSlotPtr dest_slot, ConstCapSlotPtr src_slot) {
    if (!dest_slot || !src_slot) return;
    std::uint8_t* dst = dest_slot.raw_data_bytes();
    switch (src_slot->type()) {
        case CapType::Frame:
            if (auto s = TypedCap<FrameData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<FrameData*>(dst), *s);
            }
            break;
        case CapType::PageTable:
        case CapType::VSpace:
            if (auto s = TypedCap<PageTableData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<PageTableData*>(dst), *s);
            }
            break;
        case CapType::IOPageTable:
            if (auto s = TypedCap<IOPageTableData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<IOPageTableData*>(dst), *s);
            }
            break;
        case CapType::Ram:
            if (auto s = TypedCap<RamData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<RamData*>(dst), *s);
            }
            break;
        case CapType::IOPort:
            if (auto s = TypedCap<IOPortData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<IOPortData*>(dst), *s);
            }
            break;
        case CapType::IRQHandler:
            if (auto s = TypedCap<IRQHandlerData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<IRQHandlerData*>(dst), *s);
            }
            break;
        case CapType::CNode:
            if (auto s = TypedCap<CNodeData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<CNodeData*>(dst), *s);
            }
            break;
        case CapType::TCB:
            if (auto s = TypedCap<TcbData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<TcbData*>(dst), *s);
            }
            break;
        case CapType::RecvEndpoint:
            if (auto s = TypedCap<RecvEndpointData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<RecvEndpointData*>(dst), *s);
            }
            break;
        case CapType::SendEndpoint:
            if (auto s = TypedCap<SendEndpointData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<SendEndpointData*>(dst), *s);
            }
            break;
        case CapType::RecvNotification:
            if (auto s = TypedCap<RecvNotificationData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<RecvNotificationData*>(dst), *s);
            }
            break;
        case CapType::SendNotification:
            if (auto s = TypedCap<SendNotificationData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<SendNotificationData*>(dst), *s);
            }
            break;
        case CapType::SchedNode:
            if (auto s = TypedCap<SchedNodeData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<SchedNodeData*>(dst), *s);
            }
            break;
        case CapType::Placeholder:
            if (auto s = TypedCap<PlaceholderData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<PlaceholderData*>(dst), *s);
            }
            break;
        case CapType::DeviceControl:
            if (auto s = TypedCap<DeviceControlData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<DeviceControlData*>(dst), *s);
            }
            break;
        case CapType::IommuGroup:
            if (auto s = TypedCap<IommuGroupData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<IommuGroupData*>(dst), *s);
            }
            break;
        case CapType::Device:
            if (auto s = TypedCap<DeviceData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<DeviceData*>(dst), *s);
            }
            break;
        case CapType::Null:
            break;
        case CapType::BoundThreadVSpace:
        case CapType::BoundThreadFaultEp:
        case CapType::BoundThreadOwnSched:
        case CapType::BoundSchedCallee:
        case CapType::BoundIommuGroupIoas:
        case CapType::BoundDeviceIrq:
            kernel_panic("copy_cap_data: bound CapType cannot be copied");
        case CapType::PtTableShadow:
        case CapType::PtFrameShadow:
        case CapType::RamRoot:
        case CapType::IoPtShadow:
        case CapType::CdtRoot:
            kernel_panic("copy_cap_data: internal CDT node reached CapSlot copy");
    }
}

bool cap_ipc_derive_slot(CapSlotPtr src_slot, CapSlotPtr dest_slot) {
    if (!src_slot || src_slot->is_null()) return false;
    if (!dest_slot || !dest_slot->is_null()) return false;
    if (src_slot->type() == CapType::Placeholder) return false;

    copy_cap_data(dest_slot, src_slot);
    dest_slot->init_header(src_slot->type(), src_slot->rights());

    acquire_slot_references(dest_slot);
    cdt_insert_child(src_slot, dest_slot);
    return true;
}

} // namespace oz
