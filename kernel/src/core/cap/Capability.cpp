#include "core/cap/Capability.hpp"
#include "core/cap/CNode.hpp"
#include "core/device/IRQHandler.hpp"
#include "core/device/IommuGroup.hpp"
#include "core/device/PciDevice.hpp"
#include "core/ipc/Endpoint.hpp"
#include "core/ipc/Notification.hpp"
#include "core/mem/IOPageTableObject.hpp"
#include "core/mem/PageTableObject.hpp"
#include "core/mem/RamObject.hpp"
#include "core/sched/SchedNode.hpp"
#include "core/sched/Thread.hpp"
#include <memory>
#include <utility>

namespace oz {

void destroy_dead_object(ObjectHeader* obj) {
    if (!obj) return;
    switch (obj->kind()) {
        case KernelObjectKind::RamObject:
            std::destroy_at(static_cast<RamObject*>(obj));
            break;
        case KernelObjectKind::PageTableObject:
            std::destroy_at(static_cast<PageTableObject*>(obj));
            break;
        case KernelObjectKind::IOPageTableObject:
            std::destroy_at(static_cast<IOPageTableObject*>(obj));
            break;
        case KernelObjectKind::CNode:
            std::destroy_at(static_cast<CNode*>(obj));
            break;
        case KernelObjectKind::Endpoint:
            std::destroy_at(static_cast<Endpoint*>(obj));
            break;
        case KernelObjectKind::Notification:
            std::destroy_at(static_cast<Notification*>(obj));
            break;
        case KernelObjectKind::SchedNode:
            std::destroy_at(static_cast<SchedNode*>(obj));
            break;
        case KernelObjectKind::TCB:
            std::destroy_at(static_cast<Thread*>(obj));
            break;
    }
}

namespace {

template <typename DataT>
inline DataT* slot_data_at(CdtNode* node) {
    return std::launder(reinterpret_cast<DataT*>(
        reinterpret_cast<std::uint8_t*>(node) + 32));
}

inline void clear_cap_slot_node(CdtNode* node) {
    __builtin_memset(reinterpret_cast<std::uint8_t*>(node) + 32, 0, 32);
    detail::CdtAccess::clear_fields(node);
}

// 1. ローカルへ所有権をムーブアウト → 2. スロット上のムーブ済みオブジェクト破棄 & 先行 Null 化
// → 3. ブロックスコープ終了で ~DataT()（解除フック・通知フック・cancel_ipc・release）発火
template <typename DataT>
inline void release_typed_slot_data(CdtNode* node) {
    DataT* src = slot_data_at<DataT>(node);
    if constexpr (__is_trivially_destructible(DataT)) {
        std::destroy_at(src);
        clear_cap_slot_node(node);
    } else {
        DataT temp(std::move(*src));
        std::destroy_at(src);
        clear_cap_slot_node(node);
    }
}

} // namespace

void release_cap_slot_node(CdtNode* node) {
    if (!node) return;
    CapType t = node->type();
    if (t == CapType::Null) return;
    if (node->parent() != nullptr || node->first_child() != nullptr) {
        kernel_panic("release_cap_slot_node: called on linked CDT node");
    }

    switch (t) {
        case CapType::Null:
            return;
        case CapType::Frame:
            release_typed_slot_data<FrameData>(node);
            return;
        case CapType::IOPort:
            release_typed_slot_data<IOPortData>(node);
            return;
        case CapType::DeviceControl:
            release_typed_slot_data<DeviceControlData>(node);
            return;
        case CapType::IommuGroup:
            release_typed_slot_data<IommuGroupData>(node);
            return;
        case CapType::Device:
            release_typed_slot_data<DeviceData>(node);
            return;
        case CapType::IRQHandler:
            release_typed_slot_data<IRQHandlerData>(node);
            return;
        case CapType::Ram:
            release_typed_slot_data<RamData>(node);
            return;
        case CapType::PageTable:
        case CapType::VSpace:
            release_typed_slot_data<PageTableData>(node);
            return;
        case CapType::IOPageTable:
            release_typed_slot_data<IOPageTableData>(node);
            return;
        case CapType::RecvEndpoint:
            release_typed_slot_data<RecvEndpointData>(node);
            return;
        case CapType::SendEndpoint:
            release_typed_slot_data<SendEndpointData>(node);
            return;
        case CapType::RecvNotification:
            release_typed_slot_data<RecvNotificationData>(node);
            return;
        case CapType::SendNotification:
            release_typed_slot_data<SendNotificationData>(node);
            return;
        case CapType::SchedNode:
            release_typed_slot_data<SchedNodeData>(node);
            return;
        case CapType::TCB:
            release_typed_slot_data<TcbData>(node);
            return;
        case CapType::CNode:
            release_typed_slot_data<CNodeData>(node);
            return;
        case CapType::Placeholder:
            release_typed_slot_data<PlaceholderData>(node);
            return;
        case CapType::BoundThreadVSpace:
            release_typed_slot_data<BoundVSpaceData>(node);
            return;
        case CapType::BoundThreadFaultEp:
            release_typed_slot_data<BoundFaultEpData>(node);
            return;
        case CapType::BoundThreadOwnSched:
            release_typed_slot_data<BoundOwnSchedData>(node);
            return;
        case CapType::BoundSchedCallee:
            release_typed_slot_data<BoundCalleeSchedData>(node);
            return;
        case CapType::BoundIommuGroupIoas:
            release_typed_slot_data<BoundIoasData>(node);
            return;
        case CapType::BoundDeviceIrq:
            release_typed_slot_data<BoundDeviceIrqData>(node);
            return;
        case CapType::BoundIrqSched:
            release_typed_slot_data<BoundIrqSchedData>(node);
            return;
        case CapType::PtTableShadow:
        case CapType::PtFrameShadow:
        case CapType::RamRoot:
        case CapType::IoPtShadow:
        case CapType::CdtRoot:
            kernel_panic("release_cap_slot_node: internal CDT node reached CapSlot path");
    }
}

} // namespace oz
