#include "core/cap/Capability.hpp"
#include "core/cap/CapOperations.hpp"
#include "core/cap/CNode.hpp"
#include "core/device/DeviceManager.hpp"
#include "core/device/IRQHandler.hpp"
#include "core/device/IommuGroup.hpp"
#include "core/device/PciDevice.hpp"
#include "core/ipc/Endpoint.hpp"
#include "core/ipc/Notification.hpp"
#include "core/mem/IOPageTableObject.hpp"
#include "core/mem/PageTableObject.hpp"
#include "core/mem/RamObject.hpp"
#include "core/sched/CpuLocal.hpp"
#include "core/sched/SchedNode.hpp"
#include "core/sched/Thread.hpp"
#include <memory>
#include <utility>

namespace oz {

namespace {

CdtRoot g_ioport_cdt_root{};
CdtRoot g_boot_frame_cdt_root{};

} // namespace

CdtRoot* ioport_cdt_root_ptr() noexcept {
    return &g_ioport_cdt_root;
}

CdtRoot* boot_frame_cdt_root_ptr() noexcept {
    return &g_boot_frame_cdt_root;
}

CdtRoot* cdt_root_for_slot(const CapSlot& slot) noexcept {
    switch (slot.type()) {
        case CapType::Null:
            return nullptr;
        case CapType::Frame:
            if (const auto* f = slot.as<FrameData>()) {
                if (f->owner_ram) return f->owner_ram->children_root_ptr();
                if (f->owner_device) return DeviceManager::instance().device_cdt_root_ptr();
            }
            return &g_boot_frame_cdt_root;
        case CapType::PageTable:
        case CapType::VSpace:
            if (const auto* pt = slot.as<PageTableData>(); pt && pt->self_pt) {
                return pt->self_pt->cdt_root_ptr();
            }
            return nullptr;
        case CapType::IOPageTable:
            if (const auto* iopt = slot.as<IOPageTableData>(); iopt && iopt->table) {
                return iopt->table->cdt_root_ptr();
            }
            return nullptr;
        case CapType::Ram:
            if (const auto* r = slot.as<RamData>(); r && r->ram) {
                return r->ram->cdt_root_ptr();
            }
            return nullptr;
        case CapType::CNode:
            if (const auto* cn = slot.as<CNodeData>(); cn && cn->cnode) {
                return cn->cnode->cdt_root_ptr();
            }
            return nullptr;
        case CapType::TCB:
            if (const auto* t = slot.as<TcbData>(); t && t->tcb) {
                return t->tcb->cdt_root_ptr();
            }
            return nullptr;
        case CapType::RecvEndpoint:
            if (const auto* ep = slot.as<RecvEndpointData>(); ep && ep->endpoint) {
                return ep->endpoint->cdt_root_ptr();
            }
            return nullptr;
        case CapType::SendEndpoint:
            if (const auto* ep = slot.as<SendEndpointData>(); ep && ep->endpoint) {
                return ep->endpoint->cdt_root_ptr();
            }
            return nullptr;
        case CapType::RecvNotification:
            if (const auto* n = slot.as<RecvNotificationData>(); n && n->notification) {
                return n->notification->cdt_root_ptr();
            }
            return nullptr;
        case CapType::SendNotification:
            if (const auto* n = slot.as<SendNotificationData>(); n && n->notification) {
                return n->notification->cdt_root_ptr();
            }
            return nullptr;
        case CapType::SchedNode:
            if (const auto* s = slot.as<SchedNodeData>(); s && s->sched_node) {
                return s->sched_node->cdt_root_ptr();
            }
            return nullptr;
        case CapType::IRQHandler:
            if (const auto* ih = slot.as<IRQHandlerData>(); ih && ih->handler) {
                return ih->handler->cdt_root_ptr();
            }
            return nullptr;
        case CapType::IOPort:
            return &g_ioport_cdt_root;
        case CapType::DeviceControl:
        case CapType::IommuGroup:
        case CapType::Device:
            return DeviceManager::instance().device_cdt_root_ptr();
        case CapType::Placeholder:
            if (const auto* ph = slot.as<PlaceholderData>(); ph && ph->owner_thread) {
                return &ph->owner_thread->recv_placeholder_root;
            }
            return nullptr;
        case CapType::BoundThreadVSpace:
            if (const auto* b = slot.as<BoundVSpaceData>(); b && b->self_pt) {
                return b->self_pt->cdt_root_ptr();
            }
            return nullptr;
        case CapType::BoundThreadFaultEp:
            if (const auto* b = slot.as<BoundFaultEpData>(); b && b->endpoint) {
                return b->endpoint->cdt_root_ptr();
            }
            return nullptr;
        case CapType::BoundThreadOwnSched:
            if (const auto* b = slot.as<BoundOwnSchedData>(); b && b->sched_node) {
                return b->sched_node->cdt_root_ptr();
            }
            return nullptr;
        case CapType::BoundSchedCallee:
            if (const auto* b = slot.as<BoundCalleeSchedData>(); b && b->sched_node) {
                return b->sched_node->cdt_root_ptr();
            }
            return nullptr;
        case CapType::BoundSchedCaller:
            if (const auto* b = slot.as<BoundCallerSchedData>(); b && b->sched_node) {
                return b->sched_node->cdt_root_ptr();
            }
            return nullptr;
        case CapType::BoundSchedTcb:
            if (const auto* b = slot.as<BoundSchedTcbData>(); b && b->thread) {
                return b->thread->cdt_root_ptr();
            }
            return nullptr;
        case CapType::BoundIrqSched:
            if (const auto* b = slot.as<BoundIrqSchedData>(); b && b->sched_node) {
                return b->sched_node->cdt_root_ptr();
            }
            return nullptr;
        case CapType::BoundIommuGroupIoas:
            if (const auto* b = slot.as<BoundIoasData>(); b && b->table) {
                return b->table->cdt_root_ptr();
            }
            return nullptr;
        case CapType::BoundDeviceIrq:
            if (const auto* b = slot.as<BoundDeviceIrqData>(); b && b->handler) {
                return b->handler->cdt_root_ptr();
            }
            return nullptr;
        case CapType::BoundSendWaiter:
            if (const auto* b = slot.as<BoundSendWaiterData>(); b && b->endpoint) {
                return b->endpoint->cdt_root_ptr();
            }
            return nullptr;
        case CapType::BoundRecvWaiter:
            if (const auto* b = slot.as<BoundRecvWaiterData>(); b && b->endpoint) {
                return b->endpoint->cdt_root_ptr();
            }
            return nullptr;
        case CapType::BoundNotifWaiter:
            if (const auto* b = slot.as<BoundNotifWaiterData>(); b && b->notification) {
                return b->notification->cdt_root_ptr();
            }
            return nullptr;
        case CapType::PtTableShadow:
        case CapType::PtFrameShadow:
        case CapType::RamRoot:
        case CapType::IoPtShadow:
        case CapType::CdtRoot:
        case CapType::RamMember:
        case CapType::IoPtFrameShadow:
            kernel_panic("cdt_root_for_slot: internal CDT node reached CapSlot lookup");
    }
    return nullptr;
}

ByteSpinlock& cdt_lock_for_slot(const CapSlot& slot) noexcept {
    CdtRoot* root = cdt_root_for_slot(slot);
    if (!root) {
        kernel_panic("cdt_lock_for_slot: null CdtRoot");
    }
    return root->cdt_lock();
}

void ram_member_link_release(CdtLink* link) {
    if (!link || !link->is_ram_member()) return;
    ObjectHeader* obj = ObjectHeader::from_ram_member_link(link);
    detail::cdt_clear_link_fields(link);
    if (!obj || !obj->try_add_ref()) {
        return;
    }
    {
        ByteSpinlockGuard g_cdt(obj->cdt_lock(), LockRank::Rank6_Cdt, "obj_cdt");
        detail::cdt_splice_children_to_revoke_root(obj->cdt_root_ptr()->cdt_header());
    }
    if (obj->kind() == KernelObjectKind::RamObject) {
        auto* child_ram = static_cast<RamObject*>(obj);
        ByteSpinlockGuard g_children(child_ram->children_root_ptr()->cdt_lock(), LockRank::Rank6_Cdt, "ram_children_cdt");
        detail::cdt_splice_children_to_revoke_root(child_ram->children_root_ptr()->cdt_header());
    }
    obj->release();
}

void destroy_dead_object(ObjectHeader* obj) {
    if (!obj) return;
    RamObject* owner_ram = obj->owner_ram();
    if (owner_ram) {
        CdtLink* mlink = obj->ram_member_link();
        if (mlink->is_linked() || !mlink->is_null_node()) {
            ByteSpinlockGuard g_children(owner_ram->children_root_ptr()->cdt_lock(), LockRank::Rank6_Cdt, "ram_children_cdt");
            detail::cdt_unlink_only(mlink);
            detail::cdt_clear_link_fields(mlink);
        }
    }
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
    if (owner_ram) {
        owner_ram->on_child_destroyed();
        owner_ram->release();
    }
}

namespace {

template <typename DataT>
inline DataT* slot_data_at(CdtNode* node) {
    return std::launder(reinterpret_cast<DataT*>(
        reinterpret_cast<std::byte*>(node) + 32));
}

inline void clear_cap_slot_node(CdtNode* node) {
    __builtin_memset(reinterpret_cast<std::byte*>(node) + 32, 0, 32);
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

template <typename DataT>
inline void move_typed_slot_data(std::byte* dst, std::byte* src) noexcept {
    DataT* src_obj = std::launder(reinterpret_cast<DataT*>(src));
    std::construct_at(reinterpret_cast<DataT*>(dst), std::move(*src_obj));
    std::destroy_at(src_obj);
    __builtin_memset(src, 0, 32);
}

void move_slot_data(CapType type, std::byte* dst, std::byte* src) noexcept {
    switch (type) {
        case CapType::Null:
            return;
        case CapType::Frame:
            move_typed_slot_data<FrameData>(dst, src);
            return;
        case CapType::IOPort:
            move_typed_slot_data<IOPortData>(dst, src);
            return;
        case CapType::DeviceControl:
            move_typed_slot_data<DeviceControlData>(dst, src);
            return;
        case CapType::IommuGroup:
            move_typed_slot_data<IommuGroupData>(dst, src);
            return;
        case CapType::Device:
            move_typed_slot_data<DeviceData>(dst, src);
            return;
        case CapType::IRQHandler:
            move_typed_slot_data<IRQHandlerData>(dst, src);
            return;
        case CapType::Ram:
            move_typed_slot_data<RamData>(dst, src);
            return;
        case CapType::PageTable:
        case CapType::VSpace:
            move_typed_slot_data<PageTableData>(dst, src);
            return;
        case CapType::IOPageTable:
            move_typed_slot_data<IOPageTableData>(dst, src);
            return;
        case CapType::RecvEndpoint:
            move_typed_slot_data<RecvEndpointData>(dst, src);
            return;
        case CapType::SendEndpoint:
            move_typed_slot_data<SendEndpointData>(dst, src);
            return;
        case CapType::RecvNotification:
            move_typed_slot_data<RecvNotificationData>(dst, src);
            return;
        case CapType::SendNotification:
            move_typed_slot_data<SendNotificationData>(dst, src);
            return;
        case CapType::SchedNode:
            move_typed_slot_data<SchedNodeData>(dst, src);
            return;
        case CapType::TCB:
            move_typed_slot_data<TcbData>(dst, src);
            return;
        case CapType::CNode:
            move_typed_slot_data<CNodeData>(dst, src);
            return;
        case CapType::Placeholder:
            move_typed_slot_data<PlaceholderData>(dst, src);
            return;
        case CapType::BoundThreadVSpace:
            move_typed_slot_data<BoundVSpaceData>(dst, src);
            return;
        case CapType::BoundThreadFaultEp:
            move_typed_slot_data<BoundFaultEpData>(dst, src);
            return;
        case CapType::BoundThreadOwnSched:
            move_typed_slot_data<BoundOwnSchedData>(dst, src);
            return;
        case CapType::BoundSchedCallee:
            move_typed_slot_data<BoundCalleeSchedData>(dst, src);
            return;
        case CapType::BoundSchedCaller:
            move_typed_slot_data<BoundCallerSchedData>(dst, src);
            return;
        case CapType::BoundSchedTcb:
            move_typed_slot_data<BoundSchedTcbData>(dst, src);
            return;
        case CapType::BoundIommuGroupIoas:
            move_typed_slot_data<BoundIoasData>(dst, src);
            return;
        case CapType::BoundDeviceIrq:
            move_typed_slot_data<BoundDeviceIrqData>(dst, src);
            return;
        case CapType::BoundIrqSched:
            move_typed_slot_data<BoundIrqSchedData>(dst, src);
            return;
        case CapType::BoundSendWaiter:
            move_typed_slot_data<BoundSendWaiterData>(dst, src);
            return;
        case CapType::BoundRecvWaiter:
            move_typed_slot_data<BoundRecvWaiterData>(dst, src);
            return;
        case CapType::BoundNotifWaiter:
            move_typed_slot_data<BoundNotifWaiterData>(dst, src);
            return;
        case CapType::PtTableShadow:
        case CapType::PtFrameShadow:
        case CapType::RamRoot:
        case CapType::IoPtShadow:
        case CapType::CdtRoot:
        case CapType::RamMember:
        case CapType::IoPtFrameShadow:
            kernel_panic("move_slot_data: internal CDT node reached CapSlot move");
    }
}

template <typename DataT>
inline bool copy_typed_pinned_data(std::byte* dst, const CapSlot& src) noexcept {
    const DataT* src_obj = src.as<DataT>();
    if (!src_obj) return false;
    std::construct_at(reinterpret_cast<DataT*>(dst), *src_obj);
    return true;
}

template <typename DataT>
inline void destroy_typed_pinned_data(std::byte* raw) noexcept {
    DataT* obj = std::launder(reinterpret_cast<DataT*>(raw));
    std::destroy_at(obj);
    __builtin_memset(raw, 0, 32);
}

bool copy_pinned_data(CapType type, std::byte* dst, const CapSlot& src) noexcept {
    switch (type) {
        case CapType::Frame:            return copy_typed_pinned_data<FrameData>(dst, src);
        case CapType::PageTable:
        case CapType::VSpace:           return copy_typed_pinned_data<PageTableData>(dst, src);
        case CapType::IOPageTable:      return copy_typed_pinned_data<IOPageTableData>(dst, src);
        case CapType::Ram:              return copy_typed_pinned_data<RamData>(dst, src);
        case CapType::IOPort:           return copy_typed_pinned_data<IOPortData>(dst, src);
        case CapType::IRQHandler:       return copy_typed_pinned_data<IRQHandlerData>(dst, src);
        case CapType::CNode:            return copy_typed_pinned_data<CNodeData>(dst, src);
        case CapType::TCB:              return copy_typed_pinned_data<TcbData>(dst, src);
        case CapType::RecvEndpoint:     return copy_typed_pinned_data<RecvEndpointData>(dst, src);
        case CapType::SendEndpoint:     return copy_typed_pinned_data<SendEndpointData>(dst, src);
        case CapType::RecvNotification: return copy_typed_pinned_data<RecvNotificationData>(dst, src);
        case CapType::SendNotification: return copy_typed_pinned_data<SendNotificationData>(dst, src);
        case CapType::SchedNode:        return copy_typed_pinned_data<SchedNodeData>(dst, src);
        case CapType::DeviceControl:    return copy_typed_pinned_data<DeviceControlData>(dst, src);
        case CapType::IommuGroup:       return copy_typed_pinned_data<IommuGroupData>(dst, src);
        case CapType::Device:           return copy_typed_pinned_data<DeviceData>(dst, src);
        case CapType::Null:
        case CapType::Placeholder:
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
        case CapType::PtFrameShadow:
        case CapType::RamRoot:
        case CapType::IoPtShadow:
        case CapType::CdtRoot:
        case CapType::RamMember:
        case CapType::IoPtFrameShadow:
            return false;
    }
    return false;
}

void destroy_moved_slot_data(CapType type, std::byte* raw) noexcept {
    switch (type) {
        case CapType::Null:
            return;
        case CapType::Frame:               destroy_typed_pinned_data<FrameData>(raw); return;
        case CapType::PageTable:
        case CapType::VSpace:              destroy_typed_pinned_data<PageTableData>(raw); return;
        case CapType::IOPageTable:         destroy_typed_pinned_data<IOPageTableData>(raw); return;
        case CapType::Ram:                 destroy_typed_pinned_data<RamData>(raw); return;
        case CapType::IOPort:              destroy_typed_pinned_data<IOPortData>(raw); return;
        case CapType::IRQHandler:          destroy_typed_pinned_data<IRQHandlerData>(raw); return;
        case CapType::CNode:               destroy_typed_pinned_data<CNodeData>(raw); return;
        case CapType::TCB:                 destroy_typed_pinned_data<TcbData>(raw); return;
        case CapType::RecvEndpoint:        destroy_typed_pinned_data<RecvEndpointData>(raw); return;
        case CapType::SendEndpoint:        destroy_typed_pinned_data<SendEndpointData>(raw); return;
        case CapType::RecvNotification:    destroy_typed_pinned_data<RecvNotificationData>(raw); return;
        case CapType::SendNotification:    destroy_typed_pinned_data<SendNotificationData>(raw); return;
        case CapType::SchedNode:           destroy_typed_pinned_data<SchedNodeData>(raw); return;
        case CapType::DeviceControl:       destroy_typed_pinned_data<DeviceControlData>(raw); return;
        case CapType::IommuGroup:          destroy_typed_pinned_data<IommuGroupData>(raw); return;
        case CapType::Device:              destroy_typed_pinned_data<DeviceData>(raw); return;
        case CapType::Placeholder:         destroy_typed_pinned_data<PlaceholderData>(raw); return;
        case CapType::BoundThreadVSpace:   destroy_typed_pinned_data<BoundVSpaceData>(raw); return;
        case CapType::BoundThreadFaultEp:  destroy_typed_pinned_data<BoundFaultEpData>(raw); return;
        case CapType::BoundThreadOwnSched: destroy_typed_pinned_data<BoundOwnSchedData>(raw); return;
        case CapType::BoundSchedCallee:    destroy_typed_pinned_data<BoundCalleeSchedData>(raw); return;
        case CapType::BoundSchedCaller:    destroy_typed_pinned_data<BoundCallerSchedData>(raw); return;
        case CapType::BoundSchedTcb:       destroy_typed_pinned_data<BoundSchedTcbData>(raw); return;
        case CapType::BoundIommuGroupIoas: destroy_typed_pinned_data<BoundIoasData>(raw); return;
        case CapType::BoundDeviceIrq:      destroy_typed_pinned_data<BoundDeviceIrqData>(raw); return;
        case CapType::BoundIrqSched:       destroy_typed_pinned_data<BoundIrqSchedData>(raw); return;
        case CapType::BoundSendWaiter:     destroy_typed_pinned_data<BoundSendWaiterData>(raw); return;
        case CapType::BoundRecvWaiter:     destroy_typed_pinned_data<BoundRecvWaiterData>(raw); return;
        case CapType::BoundNotifWaiter:    destroy_typed_pinned_data<BoundNotifWaiterData>(raw); return;
        case CapType::PtTableShadow:
        case CapType::PtFrameShadow:
        case CapType::RamRoot:
        case CapType::IoPtShadow:
        case CapType::CdtRoot:
        case CapType::RamMember:
        case CapType::IoPtFrameShadow:
            kernel_panic("destroy_moved_slot_data: internal CDT node in DetachedCapSlot");
    }
}

void destroy_moved_pinned_data(CapType type, std::byte* raw) noexcept {
    switch (type) {
        case CapType::Frame:            destroy_typed_pinned_data<FrameData>(raw); return;
        case CapType::PageTable:
        case CapType::VSpace:           destroy_typed_pinned_data<PageTableData>(raw); return;
        case CapType::IOPageTable:      destroy_typed_pinned_data<IOPageTableData>(raw); return;
        case CapType::Ram:              destroy_typed_pinned_data<RamData>(raw); return;
        case CapType::IOPort:           destroy_typed_pinned_data<IOPortData>(raw); return;
        case CapType::IRQHandler:       destroy_typed_pinned_data<IRQHandlerData>(raw); return;
        case CapType::CNode:            destroy_typed_pinned_data<CNodeData>(raw); return;
        case CapType::TCB:              destroy_typed_pinned_data<TcbData>(raw); return;
        case CapType::RecvEndpoint:     destroy_typed_pinned_data<RecvEndpointData>(raw); return;
        case CapType::SendEndpoint:     destroy_typed_pinned_data<SendEndpointData>(raw); return;
        case CapType::RecvNotification: destroy_typed_pinned_data<RecvNotificationData>(raw); return;
        case CapType::SendNotification: destroy_typed_pinned_data<SendNotificationData>(raw); return;
        case CapType::SchedNode:        destroy_typed_pinned_data<SchedNodeData>(raw); return;
        case CapType::DeviceControl:    destroy_typed_pinned_data<DeviceControlData>(raw); return;
        case CapType::IommuGroup:       destroy_typed_pinned_data<IommuGroupData>(raw); return;
        case CapType::Device:           destroy_typed_pinned_data<DeviceData>(raw); return;
        case CapType::Null:
            return;
        case CapType::Placeholder:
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
        case CapType::PtFrameShadow:
        case CapType::RamRoot:
        case CapType::IoPtShadow:
        case CapType::CdtRoot:
        case CapType::RamMember:
        case CapType::IoPtFrameShadow:
            kernel_panic("destroy_moved_pinned_data: non-user CapType in PinnedCap");
    }
}

std::optional<CapSlot> make_optional_slot(CapSlot&& slot) {
    std::optional<CapSlot> out;
    out = std::move(slot);
    return out;
}

std::optional<CapSlot> clone_slot_as_child(
    CapSlot& src_slot, CapRights rights, std::uint64_t badge = 0, std::uint64_t badge_hi = 0) {
    const CapType t = src_slot.type();
    switch (t) {
        case CapType::Frame:
            if (const auto* s = src_slot.as<FrameData>()) {
                return make_optional_slot(src_slot.create_child<FrameData>(rights, *s));
            }
            return std::nullopt;
        case CapType::PageTable:
        case CapType::VSpace:
            if (const auto* s = src_slot.as<PageTableData>()) {
                return make_optional_slot(src_slot.create_child<PageTableData>(t, rights, *s));
            }
            return std::nullopt;
        case CapType::IOPageTable:
            if (const auto* s = src_slot.as<IOPageTableData>()) {
                return make_optional_slot(src_slot.create_child<IOPageTableData>(rights, *s));
            }
            return std::nullopt;
        case CapType::Ram:
            if (const auto* s = src_slot.as<RamData>()) {
                return make_optional_slot(src_slot.create_child<RamData>(rights, *s));
            }
            return std::nullopt;
        case CapType::IOPort:
            if (const auto* s = src_slot.as<IOPortData>()) {
                return make_optional_slot(src_slot.create_child<IOPortData>(rights, *s));
            }
            return std::nullopt;
        case CapType::IRQHandler:
            if (const auto* s = src_slot.as<IRQHandlerData>()) {
                return make_optional_slot(src_slot.create_child<IRQHandlerData>(rights, *s));
            }
            return std::nullopt;
        case CapType::CNode:
            if (const auto* s = src_slot.as<CNodeData>()) {
                return make_optional_slot(src_slot.create_child<CNodeData>(rights, *s));
            }
            return std::nullopt;
        case CapType::TCB:
            if (const auto* s = src_slot.as<TcbData>()) {
                return make_optional_slot(src_slot.create_child<TcbData>(rights, *s));
            }
            return std::nullopt;
        case CapType::RecvEndpoint:
            if (const auto* s = src_slot.as<RecvEndpointData>()) {
                return make_optional_slot(src_slot.create_child<RecvEndpointData>(rights, *s));
            }
            return std::nullopt;
        case CapType::SendEndpoint:
            if (const auto* s = src_slot.as<SendEndpointData>()) {
                const std::uint64_t final_badge = (badge != 0) ? badge : s->badge;
                return make_optional_slot(src_slot.create_child<SendEndpointData>(rights, s->endpoint, final_badge, s->mode));
            }
            return std::nullopt;
        case CapType::RecvNotification:
            if (const auto* s = src_slot.as<RecvNotificationData>()) {
                return make_optional_slot(src_slot.create_child<RecvNotificationData>(rights, *s));
            }
            return std::nullopt;
        case CapType::SendNotification:
            if (const auto* s = src_slot.as<SendNotificationData>()) {
                const bool override_mask = (badge != 0 || badge_hi != 0);
                const std::uint64_t lo = override_mask ? badge : s->mask[0];
                const std::uint64_t hi = override_mask ? badge_hi : s->mask[1];
                return make_optional_slot(src_slot.create_child<SendNotificationData>(rights, s->notification, lo, hi));
            }
            return std::nullopt;
        case CapType::SchedNode:
            if (const auto* s = src_slot.as<SchedNodeData>()) {
                return make_optional_slot(src_slot.create_child<SchedNodeData>(rights, *s));
            }
            return std::nullopt;
        case CapType::DeviceControl:
            if (const auto* s = src_slot.as<DeviceControlData>()) {
                return make_optional_slot(src_slot.create_child<DeviceControlData>(rights, *s));
            }
            return std::nullopt;
        case CapType::IommuGroup:
            if (const auto* s = src_slot.as<IommuGroupData>()) {
                return make_optional_slot(src_slot.create_child<IommuGroupData>(rights, *s));
            }
            return std::nullopt;
        case CapType::Device:
            if (const auto* s = src_slot.as<DeviceData>()) {
                return make_optional_slot(src_slot.create_child<DeviceData>(rights, *s));
            }
            return std::nullopt;
        case CapType::Placeholder:
            kernel_panic("clone_slot_as_child: Placeholder cannot be cloned");
        case CapType::Null:
            return std::nullopt;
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
            kernel_panic("clone_slot_as_child: bound CapType cannot be copied");
        case CapType::PtTableShadow:
        case CapType::PtFrameShadow:
        case CapType::RamRoot:
        case CapType::IoPtShadow:
        case CapType::CdtRoot:
        case CapType::RamMember:
        case CapType::IoPtFrameShadow:
            kernel_panic("clone_slot_as_child: internal CDT node reached CapSlot copy");
    }
    return std::nullopt;
}

} // namespace

CapSlot::CapSlot(CapSlot&& other) noexcept {
    CapType t = other.type();
    if (t != CapType::Null) {
        move_slot_data(t, data_, other.data_);
        cdt_ = std::move(other.cdt_);
    }
}

CapSlot& CapSlot::operator=(CapSlot&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    reset();
    CapType t = other.type();
    if (t != CapType::Null) {
        move_slot_data(t, data_, other.data_);
        cdt_ = std::move(other.cdt_);
    }
    return *this;
}

std::optional<CapSlot> CapSlot::derive(
    CapRights requested_rights, std::uint64_t badge, std::uint64_t badge_hi) {
    if (is_null()) return std::nullopt;
    if (requested_rights == CapRights::ALL) {
        requested_rights = rights();
    }
    return derive_via(*this, requested_rights, badge, badge_hi);
}

std::optional<CapSlot> CapSlot::derive_via(
    const CapSlot& receiver,
    CapRights requested_rights,
    std::uint64_t badge,
    std::uint64_t badge_hi) {
    if (receiver.is_null() || is_null()) return std::nullopt;
    if (receiver.type() == CapType::Placeholder || type() == CapType::Placeholder ||
        is_bound_cap_type(receiver.type()) || is_bound_cap_type(type())) {
        return std::nullopt;
    }

    if (!rights().has(SlotRights::DUPLICATE)) {
        return std::nullopt;
    }

    if (type() == CapType::SendEndpoint || type() == CapType::SendNotification) {
        requested_rights.object = 0;
    }
    CapRights final_rights = requested_rights;

    if (is_same_kernel_object(&receiver, this)) {
        if (!requested_rights.is_subset_of(rights())) {
            return std::nullopt;
        }
        if (!requested_rights.is_subset_of(receiver.rights())) {
            return std::nullopt;
        }
    } else if (receiver.type() == CapType::CNode) {
        auto recv_cnode = CapSlotRefOf<const CNodeData>::try_from(receiver);
        if (!recv_cnode || !(*recv_cnode).has_right(ObjectRights::CNode::INSERT)) {
            return std::nullopt;
        }
        bool slot_ok = (static_cast<std::uint8_t>(requested_rights.slot) & ~static_cast<std::uint8_t>(rights().slot)) == 0;
        bool comm_ok = (static_cast<std::uint8_t>(requested_rights.comm) & ~static_cast<std::uint8_t>(rights().comm)) == 0;
        if (!slot_ok || !comm_ok) {
            return std::nullopt;
        }
        final_rights = CapRights::from_parts(requested_rights.slot, requested_rights.comm, rights().object);
    } else {
        return std::nullopt;
    }

    if (badge != 0 || badge_hi != 0) {
        if (type() == CapType::SendEndpoint) {
            if (badge_hi != 0) return std::nullopt;
            const auto* ep = as<SendEndpointData>();
            if (!ep || ep->badge != 0) return std::nullopt;
        } else if (type() == CapType::SendNotification) {
            const auto* notif = as<SendNotificationData>();
            if (!notif || notif->mask[0] != 0 || notif->mask[1] != 0) return std::nullopt;
        } else {
            return std::nullopt;
        }
    }

    return clone_slot_as_child(*this, final_rights, badge, badge_hi);
}

std::optional<CapSlot> CapSlot::derive_unchecked() {
    if (is_null()) return std::nullopt;
    if (type() == CapType::Placeholder || is_bound_cap_type(type())) {
        return std::nullopt;
    }
    return clone_slot_as_child(*this, rights());
}

PinnedCap::PinnedCap(PinnedCap&& other) noexcept {
    const CapType t = other.type_;
    if (t != CapType::Null) {
        move_slot_data(t, data_, other.data_);
        type_ = t;
        rights_ = other.rights_;
        other.type_ = CapType::Null;
        other.rights_ = CapRights::NONE;
    }
}

PinnedCap& PinnedCap::operator=(PinnedCap&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    reset();
    const CapType t = other.type_;
    if (t != CapType::Null) {
        move_slot_data(t, data_, other.data_);
        type_ = t;
        rights_ = other.rights_;
        other.type_ = CapType::Null;
        other.rights_ = CapRights::NONE;
    }
    return *this;
}

std::optional<PinnedCap> PinnedCap::try_from(const CapSlot& slot) noexcept {
    const CapType t = slot.type();
    if (t == CapType::Null || t == CapType::Placeholder || is_bound_cap_type(t)) {
        return std::nullopt;
    }
    PinnedCap pin{};
    if (!copy_pinned_data(t, pin.data_, slot)) {
        return std::nullopt;
    }
    pin.type_ = t;
    pin.rights_ = slot.rights();
    std::optional<PinnedCap> out;
    out = std::move(pin);
    return out;
}

void PinnedCap::reset() noexcept {
    const CapType t = type_;
    if (t == CapType::Null) {
        return;
    }
    alignas(8) std::byte tmp[32]{};
    move_slot_data(t, tmp, data_);
    type_ = CapType::Null;
    rights_ = CapRights::NONE;
    destroy_moved_pinned_data(t, tmp);
}

void CapSlot::detach_into(DetachedCapSlot& out) noexcept {
    if (!out.is_null()) {
        kernel_panic("CapSlot::detach_into: destination DetachedCapSlot is not empty");
    }
    const CapType t = type();
    if (t == CapType::Null) {
        return;
    }
    detail::cdt_unlink_only(cdt_.cdt_link());
    move_slot_data(t, out.data_, data_);
    out.type_ = t;
    detail::CdtAccess::clear_fields(const_cast<CdtNode*>(&cdt_));
}

DetachedCapSlot::DetachedCapSlot(DetachedCapSlot&& other) noexcept {
    const CapType t = other.type_;
    if (t != CapType::Null) {
        move_slot_data(t, data_, other.data_);
        type_ = t;
        other.type_ = CapType::Null;
    }
}

DetachedCapSlot& DetachedCapSlot::operator=(DetachedCapSlot&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    reset();
    const CapType t = other.type_;
    if (t != CapType::Null) {
        move_slot_data(t, data_, other.data_);
        type_ = t;
        other.type_ = CapType::Null;
    }
    return *this;
}

void DetachedCapSlot::reset() noexcept {
    const CapType t = type_;
    if (t == CapType::Null) {
        return;
    }
    ASSERT_NO_LOCKS_HELD();
    alignas(8) std::byte tmp[32]{};
    move_slot_data(t, tmp, data_);
    type_ = CapType::Null;
    destroy_moved_slot_data(t, tmp);
}

void release_cap_slot_node(CdtNode* node) {
    if (!node) return;
    CapType t = node->type();
    if (t == CapType::Null) return;
    if (node->is_linked() || node->first_child() != nullptr) {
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
        case CapType::BoundSchedCaller:
            release_typed_slot_data<BoundCallerSchedData>(node);
            return;
        case CapType::BoundSchedTcb:
            release_typed_slot_data<BoundSchedTcbData>(node);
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
        case CapType::BoundSendWaiter:
            release_typed_slot_data<BoundSendWaiterData>(node);
            return;
        case CapType::BoundRecvWaiter:
            release_typed_slot_data<BoundRecvWaiterData>(node);
            return;
        case CapType::BoundNotifWaiter:
            release_typed_slot_data<BoundNotifWaiterData>(node);
            return;
        case CapType::PtTableShadow:
        case CapType::PtFrameShadow:
        case CapType::RamRoot:
        case CapType::IoPtShadow:
        case CapType::CdtRoot:
        case CapType::RamMember:
        case CapType::IoPtFrameShadow:
            kernel_panic("release_cap_slot_node: internal CDT node reached CapSlot path");
    }
}

} // namespace oz
