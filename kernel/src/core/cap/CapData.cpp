#include "core/cap/CapData.hpp"
#include "core/cap/Capability.hpp"
#include "core/cap/CNode.hpp"
#include "core/device/IRQHandler.hpp"
#include "core/device/IoApic.hpp"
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

namespace oz {

// --- RefTraits<T> 特殊化定義 ---

void RefTraits<PageTableObject>::add_ref(PageTableObject* ptr)     { ptr->add_ref(); }
void RefTraits<PageTableObject>::release(PageTableObject* ptr)     { ptr->release(); }

void RefTraits<IOPageTableObject>::add_ref(IOPageTableObject* ptr) { ptr->add_ref(); }
void RefTraits<IOPageTableObject>::release(IOPageTableObject* ptr) { ptr->release(); }

void RefTraits<RamObject>::add_ref(RamObject* ptr)                 { ptr->add_ref(); }
void RefTraits<RamObject>::release(RamObject* ptr)                 { ptr->release(); }

void RefTraits<CNode>::add_ref(CNode* ptr)                         { ptr->add_ref(); }
void RefTraits<CNode>::release(CNode* ptr)                         { ptr->release(); }

void RefTraits<Endpoint>::add_ref(Endpoint* ptr)                   { ptr->add_ref(); }
void RefTraits<Endpoint>::release(Endpoint* ptr)                   { ptr->release(); }

void RefTraits<Notification>::add_ref(Notification* ptr)           { ptr->add_ref(); }
void RefTraits<Notification>::release(Notification* ptr)           { ptr->release(); }

void RefTraits<SchedNode>::add_ref(SchedNode* ptr)                 { ptr->add_ref(); }
void RefTraits<SchedNode>::release(SchedNode* ptr)                 { ptr->release(); }

void RefTraits<Thread>::add_ref(Thread* ptr)                       { ptr->add_ref(); }
void RefTraits<Thread>::release(Thread* ptr)                       { ptr->release(); }

void RefTraits<IommuGroupEntry>::add_ref(IommuGroupEntry* ptr)     { ptr->add_ref(); }
void RefTraits<IommuGroupEntry>::release(IommuGroupEntry* ptr)     { ptr->release(); }

void RefTraits<PciDeviceEntry>::add_ref(PciDeviceEntry* ptr)       { ptr->add_ref(); }
void RefTraits<PciDeviceEntry>::release(PciDeviceEntry* ptr)       { ptr->release(); }

// --- 通常 *Data コンストラクタ / フック ---

IRQHandlerData::IRQHandlerData(std::uint64_t vec, IRQHandler* h) noexcept
    : vector(vec),
      handler(h ? h : oz::irq::getPerCpuHandler(0, static_cast<std::uint8_t>(vec))) {}

PlaceholderData::~PlaceholderData() {
    if (owner_thread && owner_thread->state == ThreadState::BlockedOnRecv) {
        owner_thread->cancel_ipc();
    }
}

// --- *Data 側バインドファクトリ ---

CapSlotOf<BoundVSpaceData> PageTableData::create_bound_vspace(
    CapSlotRefOf<PageTableData>& self, Thread* owner) {
    if (!owner) {
        kernel_panic("PageTableData::create_bound_vspace: null owner");
    }
    return self.slot().create_child_of<BoundVSpaceData>(
        CapRights::NONE, self->self_pt, owner);
}

CapSlotOf<BoundIoasData> IOPageTableData::create_bound_ioas(
    CapSlotRefOf<IOPageTableData>& self, IommuGroupEntry* owner) {
    if (!owner) {
        kernel_panic("IOPageTableData::create_bound_ioas: null owner");
    }
    return self.slot().create_child_of<BoundIoasData>(
        CapRights::NONE, self->table, owner);
}

CapSlotOf<SendNotificationData> SendNotificationData::create_bound_notif(
    CapSlotRefOf<SendNotificationData>& self, NotifMask default_mask) {
    std::uint64_t lo = self->mask[0];
    std::uint64_t hi = self->mask[1];
    if (lo == 0 && hi == 0) {
        lo = default_mask.lo;
        hi = default_mask.hi;
    }
    return self.slot().create_child_of<SendNotificationData>(
        CapRights::NONE, self->notification, lo, hi);
}

CapSlotOf<BoundSchedTcbData> TcbData::create_bound_sched_tcb(
    CapSlotRefOf<TcbData>& self, SchedNode* owner) {
    if (!owner) {
        kernel_panic("TcbData::create_bound_sched_tcb: null owner");
    }
    return self.slot().create_child_of<BoundSchedTcbData>(
        CapRights::NONE, self->tcb, owner);
}

CapSlotOf<BoundOwnSchedData> SchedNodeData::create_bound_own_sched(
    CapSlotRefOf<SchedNodeData>& self, Thread* owner) {
    if (!owner) {
        kernel_panic("SchedNodeData::create_bound_own_sched: null owner");
    }
    return self.slot().create_child_of<BoundOwnSchedData>(
        CapRights::NONE, self->sched_node, self->badge, owner);
}

CapSlotOf<BoundCalleeSchedData> SchedNodeData::create_bound_callee_sched(
    CapSlotRefOf<SchedNodeData>& self, SchedNode* owner) {
    if (!owner) {
        kernel_panic("SchedNodeData::create_bound_callee_sched: null owner");
    }
    return self.slot().create_child_of<BoundCalleeSchedData>(
        CapRights::NONE, self->sched_node, self->badge, owner);
}

CapSlotOf<BoundCallerSchedData> SchedNodeData::create_bound_caller_sched(
    CapSlotRefOf<SchedNodeData>& self, SchedNode* owner) {
    if (!owner) {
        kernel_panic("SchedNodeData::create_bound_caller_sched: null owner");
    }
    return self.slot().create_child_of<BoundCallerSchedData>(
        CapRights::NONE, self->sched_node, self->badge, owner);
}

CapSlotOf<BoundIrqSchedData> SchedNodeData::create_bound_irq_sched(
    CapSlotRefOf<SchedNodeData>& self, IRQHandler* owner) {
    if (!owner) {
        kernel_panic("SchedNodeData::create_bound_irq_sched: null owner");
    }
    return self.slot().create_child_of<BoundIrqSchedData>(
        CapRights::NONE, self->sched_node, self->badge, owner);
}

CapSlotOf<BoundCpuBaseSchedData> SchedNodeData::create_bound_cpu_base_sched(
    CapSlotRefOf<SchedNodeData>& self, std::uint32_t cpu_id, CpuLocal* owner) {
    if (!owner) {
        kernel_panic("SchedNodeData::create_bound_cpu_base_sched: null owner");
    }
    return self.slot().create_child_of<BoundCpuBaseSchedData>(
        CapRights::NONE, self->sched_node, cpu_id, owner);
}

CapSlotOf<BoundFaultEpData> SendEndpointData::create_bound_fault_ep(
    CapSlotRefOf<SendEndpointData>& self, Thread* owner) {
    if (!owner) {
        kernel_panic("SendEndpointData::create_bound_fault_ep: null owner");
    }
    return self.slot().create_child_of<BoundFaultEpData>(
        CapRights::NONE, self->endpoint, self->badge, self->mode, owner);
}

CapSlotOf<BoundSendWaiterData> SendEndpointData::create_bound_send_waiter(
    CapSlotRefOf<SendEndpointData>& self, Thread* owner) {
    if (!owner) {
        kernel_panic("SendEndpointData::create_bound_send_waiter: null owner");
    }
    return self.slot().create_child_of<BoundSendWaiterData>(
        CapRights::NONE, self->endpoint, owner);
}

CapSlotOf<BoundRecvWaiterData> RecvEndpointData::create_bound_recv_waiter(
    CapSlotRefOf<RecvEndpointData>& self, Thread* owner) {
    if (!owner) {
        kernel_panic("RecvEndpointData::create_bound_recv_waiter: null owner");
    }
    return self.slot().create_child_of<BoundRecvWaiterData>(
        CapRights::NONE, self->endpoint, owner);
}

CapSlotOf<BoundNotifWaiterData> RecvNotificationData::create_bound_notif_waiter(
    CapSlotRefOf<RecvNotificationData>& self, Thread* owner) {
    if (!owner) {
        kernel_panic("RecvNotificationData::create_bound_notif_waiter: null owner");
    }
    return self.slot().create_child_of<BoundNotifWaiterData>(
        CapRights::NONE, self->notification, owner);
}

CapSlotOf<BoundDeviceIrqData> IRQHandlerData::create_bound_device_irq(
    CapSlotRefOf<IRQHandlerData>& self, PciDeviceEntry* owner) {
    if (!owner) {
        kernel_panic("IRQHandlerData::create_bound_device_irq: null owner");
    }
    return self.slot().create_child_of<BoundDeviceIrqData>(
        CapRights::NONE, self->vector, self->handler, owner);
}

CapSlotOf<BoundLegacyIrqData> IRQHandlerData::create_bound_legacy_irq(
    CapSlotRefOf<IRQHandlerData>& self, std::uint32_t gsi, IoApicGsiEntry* owner) {
    if (!owner) {
        kernel_panic("IRQHandlerData::create_bound_legacy_irq: null owner");
    }
    return self.slot().create_child_of<BoundLegacyIrqData>(
        CapRights::NONE, self->vector, self->handler, gsi, owner);
}

// --- フック付きバインディング専用 Bound*Data ---
// デストラクタ本体 → メンバ ~RefPtr() の順で「解除フック → 通知フック → release()」が自動保証される

BoundVSpaceData::~BoundVSpaceData() {
    if (owner && self_pt) {
        Thread::on_vspace_cslot_released(owner, self_pt.get());
    }
}

BoundFaultEpData::~BoundFaultEpData() {
    if (owner) {
        Thread::on_fault_ep_cslot_released(owner, endpoint.get());
    }
}

BoundOwnSchedData::~BoundOwnSchedData() {
    if (owner && sched_node) {
        Thread::on_own_sched_cslot_released(owner, sched_node.get());
    }
}

BoundCalleeSchedData::~BoundCalleeSchedData() {
    if (owner && sched_node) {
        SchedNode::on_callee_cslot_released(owner, sched_node.get());
    }
}

BoundCallerSchedData::~BoundCallerSchedData() {
    if (owner && sched_node) {
        SchedNode::on_caller_cslot_released(owner, sched_node.get());
    }
}

BoundSchedTcbData::~BoundSchedTcbData() {
    if (owner && thread) {
        SchedNode::on_tcb_cslot_released(owner, thread.get());
    }
}

BoundIrqSchedData::~BoundIrqSchedData() {
    if (owner && sched_node) {
        IRQHandler::on_sched_cslot_released(owner, sched_node.get());
    }
}

BoundIoasData::~BoundIoasData() {
    if (owner) {
        IommuGroupEntry::on_ioas_cslot_released(owner, table.get());
    }
}

BoundDeviceIrqData::BoundDeviceIrqData(std::uint64_t vec, IRQHandler* h, PciDeviceEntry* own) noexcept
    : vector(vec),
      handler(h ? h : oz::irq::getPerCpuHandler(0, static_cast<std::uint8_t>(vec))),
      owner(own) {}

BoundDeviceIrqData::~BoundDeviceIrqData() {
    if (owner) {
        PciDeviceEntry::on_irq_cslot_released(owner, handler);
    }
}

BoundCpuBaseSchedData::~BoundCpuBaseSchedData() {
    if (owner && sched_node) {
        CpuLocal::on_base_sched_cslot_released(owner, sched_node.get());
    }
}

BoundLegacyIrqData::BoundLegacyIrqData(std::uint64_t vec, IRQHandler* h, std::uint32_t g, IoApicGsiEntry* own) noexcept
    : vector(vec),
      handler(h),
      gsi(g),
      owner(own) {}

BoundLegacyIrqData::~BoundLegacyIrqData() {
    if (owner) {
        IoApicGsiEntry::on_irq_cslot_released(owner, handler);
    }
}

BoundSendWaiterData::~BoundSendWaiterData() {
    if (owner && endpoint &&
        owner->state == ThreadState::BlockedOnCall &&
        owner->blocking_ep == endpoint.get() &&
        !owner->is_in_fault_ipc()) {
        owner->cancel_ipc();
    }
}

BoundRecvWaiterData::~BoundRecvWaiterData() {
    if (owner && endpoint &&
        owner->state == ThreadState::BlockedOnRecv &&
        owner->blocking_ep == endpoint.get()) {
        owner->cancel_ipc();
    }
}

BoundNotifWaiterData::~BoundNotifWaiterData() {
    if (owner && notification &&
        owner->state == ThreadState::BlockedOnNotif &&
        owner->blocking_notif == notification.get()) {
        owner->cancel_ipc();
    }
}

} // namespace oz
