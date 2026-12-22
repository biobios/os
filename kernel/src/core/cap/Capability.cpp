#include "core/cap/Capability.hpp"
#include "core/cap/BindingTraits.hpp"
#include "core/cap/CapOperations.hpp"
#include "core/cap/CNode.hpp"
#include "core/device/IommuGroup.hpp"
#include "core/device/PciDevice.hpp"
#include "core/ipc/Endpoint.hpp"
#include "core/mem/IOPageTableObject.hpp"
#include "core/device/IRQHandler.hpp"
#include "core/ipc/Notification.hpp"
#include "core/mem/PageTableObject.hpp"
#include "core/mem/RamObject.hpp"
#include "core/sched/SchedNode.hpp"
#include "core/sched/Thread.hpp"
#include <memory>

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

void acquire_slot_references(CapSlotPtr slot) {
    if (!slot) return;
    switch (slot->type()) {
        case CapType::Frame:
            if (auto f = TypedCap<FrameData>::from(slot); f && f->owner_device) {
                f->owner_device->add_ref();
            }
            break;
        case CapType::Null:
        case CapType::IOPort:
        case CapType::Placeholder:
        case CapType::DeviceControl:
            break;
        case CapType::IommuGroup:
            if (auto g = TypedCap<IommuGroupData>::from(slot); g && g->group) {
                g->group->add_ref();
            }
            break;
        case CapType::Device:
            if (auto d = TypedCap<DeviceData>::from(slot); d && d->device) {
                d->device->add_ref();
            }
            break;
        case CapType::IRQHandler:
            on_irq_handler_cap_created(slot);
            break;
        case CapType::Ram:
            if (auto c = TypedCap<RamData>::from(slot); c && c->ram) {
                c->ram->add_ref();
            }
            break;
        case CapType::PageTable:
        case CapType::VSpace:
            if (auto c = TypedCap<PageTableData>::from(slot); c && c->self_pt) {
                c->self_pt->add_ref();
            }
            break;
        case CapType::IOPageTable:
            if (auto c = TypedCap<IOPageTableData>::from(slot); c && c->table) {
                c->table->add_ref();
            }
            break;
        case CapType::RecvEndpoint:
            if (auto c = TypedCap<RecvEndpointData>::from(slot); c && c->endpoint) {
                c->endpoint->add_ref();
                c->endpoint->on_recv_cap_created();
            }
            break;
        case CapType::SendEndpoint:
            if (auto c = TypedCap<SendEndpointData>::from(slot); c && c->endpoint) {
                c->endpoint->add_ref();
                c->endpoint->on_send_cap_created();
            }
            break;
        case CapType::RecvNotification:
            if (auto c = TypedCap<RecvNotificationData>::from(slot); c && c->notification) {
                c->notification->add_ref();
                c->notification->on_recv_cap_created();
            }
            break;
        case CapType::SendNotification:
            if (auto c = TypedCap<SendNotificationData>::from(slot); c && c->notification) {
                c->notification->add_ref();
            }
            break;
        case CapType::SchedNode:
            if (auto c = TypedCap<SchedNodeData>::from(slot); c && c->sched_node) {
                c->sched_node->add_ref();
            }
            break;
        case CapType::TCB:
            if (auto c = TypedCap<TcbData>::from(slot); c && c->tcb) {
                c->tcb->add_ref();
            }
            break;
        case CapType::CNode:
            if (auto c = TypedCap<CNodeData>::from(slot); c && c->cnode) {
                c->cnode->add_ref();
            }
            break;
        case CapType::BoundThreadVSpace:
        case CapType::BoundThreadFaultEp:
        case CapType::BoundThreadOwnSched:
        case CapType::BoundSchedCallee:
        case CapType::BoundIommuGroupIoas:
        case CapType::BoundDeviceIrq:
        case CapType::PtTableShadow:
        case CapType::PtFrameShadow:
        case CapType::RamRoot:
        case CapType::IoPtShadow:
        case CapType::CdtRoot:
            kernel_panic("acquire_slot_references: internal CDT node reached CapSlot path");
    }
}

void BindingTraits<BindingSlotKind::ThreadVSpace>::on_release(Thread* owner, PageTableObject* target) {
    Thread::on_vspace_cslot_released(owner, target);
}
void BindingTraits<BindingSlotKind::ThreadFaultEp>::on_release(Thread* owner, Endpoint* target) {
    Thread::on_fault_ep_cslot_released(owner, target);
}
void BindingTraits<BindingSlotKind::ThreadOwnSchedNode>::on_release(Thread* owner, SchedNode* target) {
    Thread::on_own_sched_cslot_released(owner, target);
}
void BindingTraits<BindingSlotKind::SchedNodeCallee>::on_release(SchedNode* owner, SchedNode* target) {
    SchedNode::on_callee_cslot_released(owner, target);
}
void BindingTraits<BindingSlotKind::IommuGroupIoas>::on_release(IommuGroupEntry* owner, IOPageTableObject* target) {
    IommuGroupEntry::on_ioas_cslot_released(owner, target);
}
void BindingTraits<BindingSlotKind::DeviceIrq>::on_release(PciDeviceEntry* owner, IRQHandler* target) {
    PciDeviceEntry::on_irq_cslot_released(owner, target);
}

namespace {

template <typename DataT>
inline DataT* slot_data_at(CdtNode* node) {
    return std::launder(reinterpret_cast<DataT*>(
        reinterpret_cast<std::uint8_t*>(node) + 32));
}

template <typename DataT>
inline const DataT* slot_data_at(const CdtNode* node) {
    return std::launder(reinterpret_cast<const DataT*>(
        reinterpret_cast<const std::uint8_t*>(node) + 32));
}

inline void clear_cap_slot_node(CdtNode* node) {
    __builtin_memset(reinterpret_cast<std::uint8_t*>(node) + 32, 0, 32);
    node->reset_node();
}

template <BindingSlotKind K>
void* extract_verified_binding_owner(const CdtNode* node) {
    if (!BindingTraits<K>::matches_type(node->type())) {
        kernel_panic("release_cap_slot_node: BindingSlotKind/CapType mismatch");
    }
    if constexpr (BindingTraits<K>::has_release_hook) {
        return slot_data_at<typename BindingTraits<K>::CapData>(node)->binding_owner;
    }
    return nullptr;
}

void* extract_binding_owner_verified(const CdtNode* node, BindingSlotKind kind) {
    switch (kind) {
        case BindingSlotKind::None:
            return nullptr;
        case BindingSlotKind::ThreadVSpace:
            return extract_verified_binding_owner<BindingSlotKind::ThreadVSpace>(node);
        case BindingSlotKind::ThreadFaultEp:
            return extract_verified_binding_owner<BindingSlotKind::ThreadFaultEp>(node);
        case BindingSlotKind::ThreadFaultNotif:
            return extract_verified_binding_owner<BindingSlotKind::ThreadFaultNotif>(node);
        case BindingSlotKind::ThreadOwnSchedNode:
            return extract_verified_binding_owner<BindingSlotKind::ThreadOwnSchedNode>(node);
        case BindingSlotKind::NotifParent:
            return extract_verified_binding_owner<BindingSlotKind::NotifParent>(node);
        case BindingSlotKind::EndpointBoundNotif:
            return extract_verified_binding_owner<BindingSlotKind::EndpointBoundNotif>(node);
        case BindingSlotKind::SchedNodeBoundNotif:
            return extract_verified_binding_owner<BindingSlotKind::SchedNodeBoundNotif>(node);
        case BindingSlotKind::SchedNodeCallee:
            return extract_verified_binding_owner<BindingSlotKind::SchedNodeCallee>(node);
        case BindingSlotKind::IrqNotif:
            return extract_verified_binding_owner<BindingSlotKind::IrqNotif>(node);
        case BindingSlotKind::IommuGroupIoas:
            return extract_verified_binding_owner<BindingSlotKind::IommuGroupIoas>(node);
        case BindingSlotKind::IommuGroupFaultNotif:
            return extract_verified_binding_owner<BindingSlotKind::IommuGroupFaultNotif>(node);
        case BindingSlotKind::DeviceIrq:
            return extract_verified_binding_owner<BindingSlotKind::DeviceIrq>(node);
    }
    kernel_panic("release_cap_slot_node: invalid BindingSlotKind");
}

template <BindingSlotKind K>
void dispatch_typed_binding_release([[maybe_unused]] void* raw_owner, [[maybe_unused]] void* raw_target) {
    using Traits = BindingTraits<K>;
    if constexpr (Traits::has_release_hook) {
        Traits::on_release(
            static_cast<typename Traits::Owner*>(raw_owner),
            static_cast<typename Traits::Target*>(raw_target));
    }
}

void dispatch_binding_cslot_release_internal(BindingSlotKind kind, void* owner, void* target) {
    switch (kind) {
        case BindingSlotKind::None:
            break;
        case BindingSlotKind::ThreadVSpace:
            dispatch_typed_binding_release<BindingSlotKind::ThreadVSpace>(owner, target);
            break;
        case BindingSlotKind::ThreadFaultEp:
            dispatch_typed_binding_release<BindingSlotKind::ThreadFaultEp>(owner, target);
            break;
        case BindingSlotKind::ThreadFaultNotif:
            dispatch_typed_binding_release<BindingSlotKind::ThreadFaultNotif>(owner, target);
            break;
        case BindingSlotKind::ThreadOwnSchedNode:
            dispatch_typed_binding_release<BindingSlotKind::ThreadOwnSchedNode>(owner, target);
            break;
        case BindingSlotKind::NotifParent:
            dispatch_typed_binding_release<BindingSlotKind::NotifParent>(owner, target);
            break;
        case BindingSlotKind::EndpointBoundNotif:
            dispatch_typed_binding_release<BindingSlotKind::EndpointBoundNotif>(owner, target);
            break;
        case BindingSlotKind::SchedNodeBoundNotif:
            dispatch_typed_binding_release<BindingSlotKind::SchedNodeBoundNotif>(owner, target);
            break;
        case BindingSlotKind::SchedNodeCallee:
            dispatch_typed_binding_release<BindingSlotKind::SchedNodeCallee>(owner, target);
            break;
        case BindingSlotKind::IrqNotif:
            dispatch_typed_binding_release<BindingSlotKind::IrqNotif>(owner, target);
            break;
        case BindingSlotKind::IommuGroupIoas:
            dispatch_typed_binding_release<BindingSlotKind::IommuGroupIoas>(owner, target);
            break;
        case BindingSlotKind::IommuGroupFaultNotif:
            dispatch_typed_binding_release<BindingSlotKind::IommuGroupFaultNotif>(owner, target);
            break;
        case BindingSlotKind::DeviceIrq:
            dispatch_typed_binding_release<BindingSlotKind::DeviceIrq>(owner, target);
            break;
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

    if (t == CapType::Placeholder) {
        auto* ph = slot_data_at<PlaceholderData>(node);
        Thread* owner = ph->owner_thread;
        ph->owner_thread = nullptr;
        // スロットを先に Null 化してからキャンセル処理を行い、再帰・中途半端な残存を防止
        clear_cap_slot_node(node);
        if (owner && owner->state == ThreadState::BlockedOnRecv) {
            owner->cancel_ipc();
        }
        return;
    }

    bool is_binding = node->is_kernel_binding();
    BindingSlotKind bkind = node->binding_kind();
    void* bowner = is_binding ? extract_binding_owner_verified(node, bkind) : nullptr;
    void* btarget = nullptr;

    ObjectHeader*    obj_to_release    = nullptr;
    Endpoint*        recv_ep_notify    = nullptr;
    Endpoint*        send_ep_notify    = nullptr;
    Notification*    recv_notif_notify = nullptr;
    IRQHandler*      irq_h             = nullptr;
    IommuGroupEntry* iommu_grp_ptr     = nullptr;
    PciDeviceEntry*  pci_dev_ptr       = nullptr;

    switch (t) {
        case CapType::Null:
        case CapType::Placeholder:
            return;
        case CapType::Frame:
            pci_dev_ptr = slot_data_at<FrameData>(node)->owner_device;
            break;
        case CapType::IOPort:
        case CapType::DeviceControl:
            break;
        case CapType::IommuGroup:
            iommu_grp_ptr = slot_data_at<IommuGroupData>(node)->group;
            break;
        case CapType::Device:
            pci_dev_ptr = slot_data_at<DeviceData>(node)->device;
            break;
        case CapType::IRQHandler: {
            const auto* irq = slot_data_at<IRQHandlerData>(node);
            irq_h = irq->handler;
            if (!irq_h && irq->vector < 256) {
                irq_h = &g_irq_handlers[irq->vector];
            }
            if (is_binding) btarget = irq_h;
            break;
        }
        case CapType::Ram:
            obj_to_release = slot_data_at<RamData>(node)->ram;
            break;
        case CapType::PageTable:
        case CapType::VSpace: {
            const auto* pt = slot_data_at<PageTableData>(node);
            obj_to_release = pt->self_pt;
            if (is_binding) btarget = pt->self_pt;
            break;
        }
        case CapType::IOPageTable: {
            const auto* iopt = slot_data_at<IOPageTableData>(node);
            obj_to_release = iopt->table;
            if (is_binding) btarget = iopt->table;
            break;
        }
        case CapType::RecvEndpoint: {
            const auto* recv = slot_data_at<RecvEndpointData>(node);
            recv_ep_notify = recv->endpoint;
            obj_to_release = recv->endpoint;
            break;
        }
        case CapType::SendEndpoint: {
            const auto* send = slot_data_at<SendEndpointData>(node);
            send_ep_notify = send->endpoint;
            obj_to_release = send->endpoint;
            if (is_binding) btarget = send->endpoint;
            break;
        }
        case CapType::RecvNotification: {
            const auto* n = slot_data_at<RecvNotificationData>(node);
            recv_notif_notify = n->notification;
            obj_to_release = n->notification;
            break;
        }
        case CapType::SendNotification: {
            const auto* n = slot_data_at<SendNotificationData>(node);
            obj_to_release = n->notification;
            if (is_binding) btarget = n->notification;
            break;
        }
        case CapType::SchedNode: {
            const auto* b = slot_data_at<SchedNodeData>(node);
            obj_to_release = b->sched_node;
            if (is_binding) btarget = b->sched_node;
            break;
        }
        case CapType::TCB:
            obj_to_release = slot_data_at<TcbData>(node)->tcb;
            break;
        case CapType::CNode:
            obj_to_release = slot_data_at<CNodeData>(node)->cnode;
            break;
        case CapType::BoundThreadVSpace:
        case CapType::BoundThreadFaultEp:
        case CapType::BoundThreadOwnSched:
        case CapType::BoundSchedCallee:
        case CapType::BoundIommuGroupIoas:
        case CapType::BoundDeviceIrq:
        case CapType::PtTableShadow:
        case CapType::PtFrameShadow:
        case CapType::RamRoot:
        case CapType::IoPtShadow:
        case CapType::CdtRoot:
            kernel_panic("release_cap_slot_node: internal CDT node reached CapSlot path");
    }

    // 先行してスロットを Null 化し、コールバック／デストラクタ内の再入 UAF・WAF を防止
    clear_cap_slot_node(node);

    if (is_binding && bowner) {
        dispatch_binding_cslot_release_internal(bkind, bowner, btarget);
    }
    if (irq_h) {
        irq_h->on_cap_destroyed();
    }
    if (recv_ep_notify) {
        recv_ep_notify->on_recv_cap_destroyed();
    } else if (send_ep_notify) {
        send_ep_notify->on_send_cap_destroyed();
    }
    if (recv_notif_notify) {
        recv_notif_notify->on_recv_cap_destroyed();
    }

    if (obj_to_release) {
        obj_to_release->release();
    } else if (iommu_grp_ptr) {
        iommu_grp_ptr->release_ref();
    } else if (pci_dev_ptr) {
        pci_dev_ptr->release_ref();
    }
}

} // namespace oz
