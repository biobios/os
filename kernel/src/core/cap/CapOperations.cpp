#include "core/cap/CapOperations.hpp"

namespace oz {

bool is_same_kernel_object(const CapSlot* a, const CapSlot* b) {
    if (!a || !b || a->is_null() || b->is_null()) return false;
    if (a == b) return true; // 同一スロット
    if (a->type() != b->type()) return false;

    switch (a->type()) {
        case CapType::Frame: {
            const auto* fa = a->as<FrameData>();
            const auto* fb = b->as<FrameData>();
            return fa && fb && (fa->phys_base == fb->phys_base) &&
                   (fa->page_count == fb->page_count) &&
                   (fa->frame_flags == fb->frame_flags) &&
                   (fa->owner_device == fb->owner_device);
        }
        case CapType::IOPort: {
            const auto* ia = a->as<IOPortData>();
            const auto* ib = b->as<IOPortData>();
            return ia && ib && (ia->base_port == ib->base_port) && (ia->port_count == ib->port_count);
        }
        case CapType::IRQHandler: {
            const auto* ia = a->as<IRQHandlerData>();
            const auto* ib = b->as<IRQHandlerData>();
            return ia && ib && (ia->vector == ib->vector) && (ia->handler == ib->handler);
        }
        case CapType::Ram: {
            const auto* ra = a->as<RamData>();
            const auto* rb = b->as<RamData>();
            return ra && rb && ra->ram != nullptr && ra->ram == rb->ram;
        }
        case CapType::PageTable:
        case CapType::VSpace: {
            const auto* pa = a->as<PageTableData>();
            const auto* pb = b->as<PageTableData>();
            return pa && pb && pa->self_pt != nullptr && pa->self_pt == pb->self_pt;
        }
        case CapType::IOPageTable: {
            const auto* ia = a->as<IOPageTableData>();
            const auto* ib = b->as<IOPageTableData>();
            return ia && ib && ia->table != nullptr && ia->table == ib->table;
        }
        case CapType::RecvEndpoint: {
            const auto* ea = a->as<RecvEndpointData>();
            const auto* eb = b->as<RecvEndpointData>();
            return ea && eb && ea->endpoint != nullptr && ea->endpoint == eb->endpoint;
        }
        case CapType::SendEndpoint: {
            const auto* ea = a->as<SendEndpointData>();
            const auto* eb = b->as<SendEndpointData>();
            return ea && eb && ea->endpoint != nullptr && ea->endpoint == eb->endpoint;
        }
        case CapType::RecvNotification: {
            const auto* na = a->as<RecvNotificationData>();
            const auto* nb = b->as<RecvNotificationData>();
            return na && nb && na->notification != nullptr && na->notification == nb->notification;
        }
        case CapType::SendNotification: {
            const auto* na = a->as<SendNotificationData>();
            const auto* nb = b->as<SendNotificationData>();
            return na && nb && na->notification != nullptr && na->notification == nb->notification;
        }
        case CapType::SchedNode: {
            const auto* ba = a->as<SchedNodeData>();
            const auto* bb = b->as<SchedNodeData>();
            return ba && bb && ba->sched_node != nullptr && ba->sched_node == bb->sched_node;
        }
        case CapType::TCB: {
            const auto* ta = a->as<TcbData>();
            const auto* tb = b->as<TcbData>();
            return ta && tb && ta->tcb != nullptr && ta->tcb == tb->tcb;
        }
        case CapType::CNode: {
            const auto* ca = a->as<CNodeData>();
            const auto* cb = b->as<CNodeData>();
            return ca && cb && ca->cnode != nullptr && ca->cnode == cb->cnode;
        }
        case CapType::DeviceControl:
            return true;
        case CapType::IommuGroup: {
            const auto* ga = a->as<IommuGroupData>();
            const auto* gb = b->as<IommuGroupData>();
            return ga && gb && ga->group != nullptr && ga->group == gb->group;
        }
        case CapType::Device: {
            const auto* da = a->as<DeviceData>();
            const auto* db = b->as<DeviceData>();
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
    if (!receiver || !arg1_cap || !dest_slot || !dest_slot->is_null()) return false;
    auto derived = arg1_cap->derive_via(*receiver, requested_rights, badge, badge_hi);
    if (!derived) return false;
    *dest_slot = std::move(*derived);
    return true;
}

bool cap_ipc_derive_slot(CapSlot* src_slot, CapSlot* dest_slot) {
    if (!src_slot || !dest_slot || !dest_slot->is_null()) return false;
    auto derived = src_slot->derive_unchecked();
    if (!derived) return false;
    *dest_slot = std::move(*derived);
    return true;
}

} // namespace oz
