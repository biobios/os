#include "core/cap/CapData.hpp"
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
void RefTraits<IommuGroupEntry>::release(IommuGroupEntry* ptr)     { ptr->release_ref(); }

void RefTraits<PciDeviceEntry>::add_ref(PciDeviceEntry* ptr)       { ptr->add_ref(); }
void RefTraits<PciDeviceEntry>::release(PciDeviceEntry* ptr)       { ptr->release_ref(); }

// --- 固有ライフサイクルフックを持つ通常 *Data ---

RecvEndpointData::RecvEndpointData(RefPtr<Endpoint> ep) noexcept
    : endpoint(std::move(ep)) {
    if (endpoint) {
        endpoint->on_recv_cap_created();
    }
}

RecvEndpointData::RecvEndpointData(const RecvEndpointData& other) noexcept
    : endpoint(other.endpoint) {
    if (endpoint) {
        endpoint->on_recv_cap_created();
    }
}

RecvEndpointData::~RecvEndpointData() {
    if (endpoint) {
        endpoint->on_recv_cap_destroyed();
    }
}

SendEndpointData::SendEndpointData(RefPtr<Endpoint> ep,
                                   std::uint64_t b, std::uint64_t m) noexcept
    : endpoint(std::move(ep)), badge(b), mode(m) {
    if (endpoint) {
        endpoint->on_send_cap_created();
    }
}

SendEndpointData::SendEndpointData(const SendEndpointData& other) noexcept
    : endpoint(other.endpoint), badge(other.badge), mode(other.mode) {
    if (endpoint) {
        endpoint->on_send_cap_created();
    }
}

SendEndpointData::~SendEndpointData() {
    if (endpoint) {
        endpoint->on_send_cap_destroyed();
    }
}

RecvNotificationData::RecvNotificationData(RefPtr<Notification> n) noexcept
    : notification(std::move(n)) {
    if (notification) {
        notification->on_recv_cap_created();
    }
}

RecvNotificationData::RecvNotificationData(const RecvNotificationData& other) noexcept
    : notification(other.notification) {
    if (notification) {
        notification->on_recv_cap_created();
    }
}

RecvNotificationData::~RecvNotificationData() {
    if (notification) {
        notification->on_recv_cap_destroyed();
    }
}

IRQHandlerData::IRQHandlerData(std::uint64_t vec, IRQHandler* h) noexcept
    : vector(vec),
      handler(h ? h : (vec < 256 ? &g_irq_handlers[vec] : nullptr)) {
    if (handler) {
        handler->on_cap_created();
    }
}

IRQHandlerData::IRQHandlerData(const IRQHandlerData& other) noexcept
    : vector(other.vector), handler(other.handler) {
    if (handler) {
        handler->on_cap_created();
    }
}

IRQHandlerData::~IRQHandlerData() {
    // ムーブ元 (handler == nullptr) での誤発火を防ぐため g_irq_handlers[vector] へのフォールバックは行わない
    if (handler) {
        handler->on_cap_destroyed();
    }
}

PlaceholderData::~PlaceholderData() {
    if (owner_thread && owner_thread->state == ThreadState::BlockedOnRecv) {
        owner_thread->cancel_ipc();
    }
}

// --- フック付きバインディング専用 Bound*Data ---
// デストラクタ本体 → メンバ ~RefPtr() の順で「解除フック → 通知フック → release()」が自動保証される

BoundVSpaceData::~BoundVSpaceData() {
    if (owner && self_pt) {
        Thread::on_vspace_cslot_released(owner, self_pt.get());
    }
}

BoundFaultEpData::BoundFaultEpData(RefPtr<Endpoint> ep, std::uint64_t b, std::uint64_t m, Thread* own) noexcept
    : endpoint(std::move(ep)), badge(b), mode(m), owner(own) {
    if (endpoint) {
        endpoint->on_send_cap_created();
    }
}

BoundFaultEpData::~BoundFaultEpData() {
    if (owner) {
        Thread::on_fault_ep_cslot_released(owner, endpoint.get());
    }
    if (endpoint) {
        endpoint->on_send_cap_destroyed();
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
      handler(h ? h : (vec < 256 ? &g_irq_handlers[vec] : nullptr)),
      owner(own) {
    if (handler) {
        handler->on_cap_created();
    }
}

BoundDeviceIrqData::~BoundDeviceIrqData() {
    if (owner) {
        PciDeviceEntry::on_irq_cslot_released(owner, handler);
    }
    if (handler) {
        handler->on_cap_destroyed();
    }
}

} // namespace oz
