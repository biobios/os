#include "core/cap/CapOperations.hpp"

namespace oz {

namespace {

bool is_bound_cap_type(CapType t) {
    switch (t) {
        case CapType::BoundThreadVSpace:
        case CapType::BoundThreadFaultEp:
        case CapType::BoundThreadOwnSched:
        case CapType::BoundSchedCallee:
        case CapType::BoundIommuGroupIoas:
        case CapType::BoundDeviceIrq:
        case CapType::BoundIrqSched:
            return true;
        case CapType::Null:
        case CapType::Ram:
        case CapType::IOPort:
        case CapType::IRQHandler:
        case CapType::Frame:
        case CapType::PageTable:
        case CapType::RecvEndpoint:
        case CapType::SendEndpoint:
        case CapType::RecvNotification:
        case CapType::SchedNode:
        case CapType::TCB:
        case CapType::VSpace:
        case CapType::CNode:
        case CapType::Placeholder:
        case CapType::IOPageTable:
        case CapType::DeviceControl:
        case CapType::IommuGroup:
        case CapType::Device:
        case CapType::SendNotification:
        case CapType::PtTableShadow:
        case CapType::RamRoot:
        case CapType::IoPtShadow:
        case CapType::PtFrameShadow:
        case CapType::CdtRoot:
            return false;
    }
    return false;
}

void emplace_cloned_slot(CapSlot* dest_slot, CapSlot* src_slot, CapRights rights,
                         std::uint64_t badge = 0, std::uint64_t badge_hi = 0) {
    if (!dest_slot || !src_slot) return;
    const CapType t = src_slot->type();
    switch (t) {
        case CapType::Frame:
            if (auto s = TypedCap<const FrameData>::from(src_slot)) {
                *dest_slot = src_slot->create_child<FrameData>(rights, *s);
            }
            break;
        case CapType::PageTable:
        case CapType::VSpace:
            if (auto s = TypedCap<const PageTableData>::from(src_slot)) {
                *dest_slot = src_slot->create_child<PageTableData>(t, rights, *s);
            }
            break;
        case CapType::IOPageTable:
            if (auto s = TypedCap<const IOPageTableData>::from(src_slot)) {
                *dest_slot = src_slot->create_child<IOPageTableData>(rights, *s);
            }
            break;
        case CapType::Ram:
            if (auto s = TypedCap<const RamData>::from(src_slot)) {
                *dest_slot = src_slot->create_child<RamData>(rights, *s);
            }
            break;
        case CapType::IOPort:
            if (auto s = TypedCap<const IOPortData>::from(src_slot)) {
                *dest_slot = src_slot->create_child<IOPortData>(rights, *s);
            }
            break;
        case CapType::IRQHandler:
            if (auto s = TypedCap<const IRQHandlerData>::from(src_slot)) {
                *dest_slot = src_slot->create_child<IRQHandlerData>(rights, *s);
            }
            break;
        case CapType::CNode:
            if (auto s = TypedCap<const CNodeData>::from(src_slot)) {
                *dest_slot = src_slot->create_child<CNodeData>(rights, *s);
            }
            break;
        case CapType::TCB:
            if (auto s = TypedCap<const TcbData>::from(src_slot)) {
                *dest_slot = src_slot->create_child<TcbData>(rights, *s);
            }
            break;
        case CapType::RecvEndpoint:
            if (auto s = TypedCap<const RecvEndpointData>::from(src_slot)) {
                *dest_slot = src_slot->create_child<RecvEndpointData>(rights, *s);
            }
            break;
        case CapType::SendEndpoint:
            if (auto s = TypedCap<const SendEndpointData>::from(src_slot)) {
                const std::uint64_t final_badge = (badge != 0) ? badge : s->badge;
                *dest_slot = src_slot->create_child<SendEndpointData>(rights, s->endpoint, final_badge, s->mode);
            }
            break;
        case CapType::RecvNotification:
            if (auto s = TypedCap<const RecvNotificationData>::from(src_slot)) {
                *dest_slot = src_slot->create_child<RecvNotificationData>(rights, *s);
            }
            break;
        case CapType::SendNotification:
            if (auto s = TypedCap<const SendNotificationData>::from(src_slot)) {
                const bool override_mask = (badge != 0 || badge_hi != 0);
                const std::uint64_t lo = override_mask ? badge : s->mask[0];
                const std::uint64_t hi = override_mask ? badge_hi : s->mask[1];
                *dest_slot = src_slot->create_child<SendNotificationData>(rights, s->notification, lo, hi);
            }
            break;
        case CapType::SchedNode:
            if (auto s = TypedCap<const SchedNodeData>::from(src_slot)) {
                *dest_slot = src_slot->create_child<SchedNodeData>(rights, *s);
            }
            break;
        case CapType::DeviceControl:
            if (auto s = TypedCap<const DeviceControlData>::from(src_slot)) {
                *dest_slot = src_slot->create_child<DeviceControlData>(rights, *s);
            }
            break;
        case CapType::IommuGroup:
            if (auto s = TypedCap<const IommuGroupData>::from(src_slot)) {
                *dest_slot = src_slot->create_child<IommuGroupData>(rights, *s);
            }
            break;
        case CapType::Device:
            if (auto s = TypedCap<const DeviceData>::from(src_slot)) {
                *dest_slot = src_slot->create_child<DeviceData>(rights, *s);
            }
            break;
        case CapType::Placeholder:
            kernel_panic("emplace_cloned_slot: Placeholder cannot be cloned");
        case CapType::Null:
            break;
        case CapType::BoundThreadVSpace:
        case CapType::BoundThreadFaultEp:
        case CapType::BoundThreadOwnSched:
        case CapType::BoundSchedCallee:
        case CapType::BoundIommuGroupIoas:
        case CapType::BoundDeviceIrq:
        case CapType::BoundIrqSched:
            kernel_panic("emplace_cloned_slot: bound CapType cannot be copied");
        case CapType::PtTableShadow:
        case CapType::PtFrameShadow:
        case CapType::RamRoot:
        case CapType::IoPtShadow:
        case CapType::CdtRoot:
            kernel_panic("emplace_cloned_slot: internal CDT node reached CapSlot copy");
    }
}

} // namespace

bool is_same_kernel_object(const CapSlot* a, const CapSlot* b) {
    if (!a || !b || a->is_null() || b->is_null()) return false;
    if (a == b) return true; // 同一スロット
    if (a->type() != b->type()) return false;

    switch (a->type()) {
        case CapType::Frame: {
            auto fa = TypedCap<const FrameData>::from(a);
            auto fb = TypedCap<const FrameData>::from(b);
            return fa && fb && (fa->phys_base == fb->phys_base) &&
                   (fa->page_count == fb->page_count) &&
                   (fa->frame_flags == fb->frame_flags) &&
                   (fa->owner_device == fb->owner_device);
        }
        case CapType::IOPort: {
            auto ia = TypedCap<const IOPortData>::from(a);
            auto ib = TypedCap<const IOPortData>::from(b);
            return ia && ib && (ia->base_port == ib->base_port) && (ia->port_count == ib->port_count);
        }
        case CapType::IRQHandler: {
            auto ia = TypedCap<const IRQHandlerData>::from(a);
            auto ib = TypedCap<const IRQHandlerData>::from(b);
            return ia && ib && (ia->vector == ib->vector) && (ia->handler == ib->handler);
        }
        case CapType::Ram: {
            auto ra = TypedCap<const RamData>::from(a);
            auto rb = TypedCap<const RamData>::from(b);
            return ra && rb && ra->ram != nullptr && ra->ram == rb->ram;
        }
        case CapType::PageTable:
        case CapType::VSpace: {
            auto pa = TypedCap<const PageTableData>::from(a);
            auto pb = TypedCap<const PageTableData>::from(b);
            return pa && pb && pa->self_pt != nullptr && pa->self_pt == pb->self_pt;
        }
        case CapType::IOPageTable: {
            auto ia = TypedCap<const IOPageTableData>::from(a);
            auto ib = TypedCap<const IOPageTableData>::from(b);
            return ia && ib && ia->table != nullptr && ia->table == ib->table;
        }
        case CapType::RecvEndpoint: {
            auto ea = TypedCap<const RecvEndpointData>::from(a);
            auto eb = TypedCap<const RecvEndpointData>::from(b);
            return ea && eb && ea->endpoint != nullptr && ea->endpoint == eb->endpoint;
        }
        case CapType::SendEndpoint: {
            auto ea = TypedCap<const SendEndpointData>::from(a);
            auto eb = TypedCap<const SendEndpointData>::from(b);
            return ea && eb && ea->endpoint != nullptr && ea->endpoint == eb->endpoint;
        }
        case CapType::RecvNotification: {
            auto na = TypedCap<const RecvNotificationData>::from(a);
            auto nb = TypedCap<const RecvNotificationData>::from(b);
            return na && nb && na->notification != nullptr && na->notification == nb->notification;
        }
        case CapType::SendNotification: {
            auto na = TypedCap<const SendNotificationData>::from(a);
            auto nb = TypedCap<const SendNotificationData>::from(b);
            return na && nb && na->notification != nullptr && na->notification == nb->notification;
        }
        case CapType::SchedNode: {
            auto ba = TypedCap<const SchedNodeData>::from(a);
            auto bb = TypedCap<const SchedNodeData>::from(b);
            return ba && bb && ba->sched_node != nullptr && ba->sched_node == bb->sched_node;
        }
        case CapType::TCB: {
            auto ta = TypedCap<const TcbData>::from(a);
            auto tb = TypedCap<const TcbData>::from(b);
            return ta && tb && ta->tcb != nullptr && ta->tcb == tb->tcb;
        }
        case CapType::CNode: {
            auto ca = TypedCap<const CNodeData>::from(a);
            auto cb = TypedCap<const CNodeData>::from(b);
            return ca && cb && ca->cnode != nullptr && ca->cnode == cb->cnode;
        }
        case CapType::DeviceControl:
            return true;
        case CapType::IommuGroup: {
            auto ga = TypedCap<const IommuGroupData>::from(a);
            auto gb = TypedCap<const IommuGroupData>::from(b);
            return ga && gb && ga->group != nullptr && ga->group == gb->group;
        }
        case CapType::Device: {
            auto da = TypedCap<const DeviceData>::from(a);
            auto db = TypedCap<const DeviceData>::from(b);
            return da && db && da->device != nullptr && da->device == db->device;
        }
        case CapType::Null:
        case CapType::Placeholder:
        case CapType::BoundThreadVSpace:
        case CapType::BoundThreadFaultEp:
        case CapType::BoundThreadOwnSched:
        case CapType::BoundSchedCallee:
        case CapType::BoundIommuGroupIoas:
        case CapType::BoundDeviceIrq:
        case CapType::BoundIrqSched:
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
    CapSlot* receiver,
    CapSlot* arg1_cap,
    CapSlot* dest_slot,
    CapRights requested_rights,
    std::uint64_t badge,
    std::uint64_t badge_hi
) {
    // フェーズ 1: 事前検証（Pre-condition Check）
    if (!receiver || receiver->is_null()) return false;
    if (!arg1_cap || arg1_cap->is_null()) return false;
    if (!dest_slot || !dest_slot->is_null()) return false;
    if (receiver->type() == CapType::Placeholder || arg1_cap->type() == CapType::Placeholder ||
        is_bound_cap_type(receiver->type()) || is_bound_cap_type(arg1_cap->type())) {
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

    // フェーズ 2: スロット実体生成・設定（RAII コピー構築 + CDT 接続）
    emplace_cloned_slot(dest_slot, arg1_cap, final_rights, badge, badge_hi);
    return true;
}

bool cap_ipc_derive_slot(CapSlot* src_slot, CapSlot* dest_slot) {
    if (!src_slot || src_slot->is_null()) return false;
    if (!dest_slot || !dest_slot->is_null()) return false;
    if (src_slot->type() == CapType::Placeholder || is_bound_cap_type(src_slot->type())) {
        return false;
    }

    emplace_cloned_slot(dest_slot, src_slot, src_slot->rights());
    return true;
}

} // namespace oz
