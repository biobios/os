#include "core/Capability.hpp"
#include "core/BindingTraits.hpp"
#include "core/CapOperations.hpp"
#include "core/RamObject.hpp"
#include "core/PageTableObject.hpp"
#include "core/IOPageTableObject.hpp"
#include "core/CNode.hpp"
#include "core/IRQHandler.hpp"
#include "core/Endpoint.hpp"
#include "core/Notification.hpp"
#include "core/SchedNode.hpp"
#include "core/Thread.hpp"
#include "core/DeviceManager.hpp"
#include <memory>

namespace oz {

namespace {

void assert_adopt_preconditions(Capability* slot, const ObjectHeader* obj) {
    if (!slot || !slot->is_null()) {
        kernel_panic("adopt_new_object_slot: target slot is not null");
    }
    if (!obj || obj->get_ref_count() != 1) {
        kernel_panic("adopt_new_object_slot: expected fresh object with ref_count == 1");
    }
}

void assert_mint_preconditions(Capability* slot, const ObjectHeader* obj) {
    if (!slot || !slot->is_null()) {
        kernel_panic("mint_object_cap_slot: target slot is not null");
    }
    if (!obj) {
        kernel_panic("mint_object_cap_slot: null object");
    }
}

void write_tcb_slot(Capability* slot, CdtNode* cdt_parent, TCB* tcb, CapRights rights, std::uint64_t badge) {
    slot->clear_without_release();
    std::construct_at(reinterpret_cast<TcbData*>(slot->data), TcbData{
        .tcb = tcb,
        .badge = badge,
        .reserved = {0, 0}
    });
    slot->init_header(CapType::TCB, rights);
    if (cdt_parent) cdt_insert_child(cdt_parent, slot);
}

void write_recv_endpoint_slot(Capability* slot, CdtNode* cdt_parent, Endpoint* ep, CapRights rights) {
    slot->clear_without_release();
    std::construct_at(reinterpret_cast<RecvEndpointData*>(slot->data), RecvEndpointData{
        .endpoint = ep,
        .reserved = {0, 0, 0}
    });
    ep->on_recv_cap_created();
    slot->init_header(CapType::RecvEndpoint, rights);
    if (cdt_parent) cdt_insert_child(cdt_parent, slot);
}

void write_send_endpoint_slot(Capability* slot, CdtNode* cdt_parent, Endpoint* ep,
                              CapRights rights, std::uint64_t badge, std::uint64_t mode) {
    slot->clear_without_release();
    std::construct_at(reinterpret_cast<SendEndpointData*>(slot->data), SendEndpointData{
        .endpoint = ep,
        .badge = badge,
        .mode = mode,
        .binding_owner = nullptr
    });
    ep->on_send_cap_created();
    slot->init_header(CapType::SendEndpoint, rights);
    if (cdt_parent) cdt_insert_child(cdt_parent, slot);
}

void write_recv_notification_slot(Capability* slot, CdtNode* cdt_parent, Notification* notif,
                                  CapRights rights) {
    slot->clear_without_release();
    std::construct_at(reinterpret_cast<RecvNotificationData*>(slot->data), RecvNotificationData{
        .notification = notif,
        .reserved = {0, 0, 0}
    });
    notif->on_recv_cap_created();
    slot->init_header(CapType::RecvNotification, rights);
    if (cdt_parent) cdt_insert_child(cdt_parent, slot);
}

void write_send_notification_slot(Capability* slot, CdtNode* cdt_parent, Notification* notif,
                                  CapRights rights, std::uint64_t mask_lo, std::uint64_t mask_hi) {
    slot->clear_without_release();
    std::construct_at(reinterpret_cast<SendNotificationData*>(slot->data), SendNotificationData{
        .notification = notif,
        .mask = {mask_lo, mask_hi},
        .reserved = 0
    });
    slot->init_header(CapType::SendNotification, rights);
    if (cdt_parent) cdt_insert_child(cdt_parent, slot);
}

void write_sched_node_slot(Capability* slot, CdtNode* cdt_parent, SchedNode* sched_node,
                      CapRights rights, std::uint64_t badge) {
    slot->clear_without_release();
    std::construct_at(reinterpret_cast<SchedNodeData*>(slot->data), SchedNodeData{
        .sched_node = sched_node,
        .badge = badge,
        .reserved = 0,
        .binding_owner = nullptr
    });
    slot->init_header(CapType::SchedNode, rights);
    if (cdt_parent) cdt_insert_child(cdt_parent, slot);
}

void write_cnode_slot(Capability* slot, CdtNode* cdt_parent, CNode* cnode,
                      CapRights rights, std::uint64_t guard_val, std::uint8_t guard_size) {
    slot->clear_without_release();
    std::construct_at(reinterpret_cast<CNodeData*>(slot->data), CNodeData{
        .cnode = cnode,
        .guard_val = guard_val,
        .guard_size = guard_size,
        .reserved_pad = {0, 0, 0, 0, 0, 0, 0},
        .reserved = 0
    });
    slot->init_header(CapType::CNode, rights);
    if (cdt_parent) cdt_insert_child(cdt_parent, slot);
}

void write_ram_slot(Capability* slot, CdtNode* cdt_parent, RamObject* ram, CapRights rights) {
    slot->clear_without_release();
    std::construct_at(reinterpret_cast<RamData*>(slot->data), RamData{
        .ram = ram,
        .reserved = {0, 0, 0}
    });
    slot->init_header(CapType::Ram, rights);
    if (cdt_parent) cdt_insert_child(cdt_parent, slot);
}

void write_pagetable_object_slot(Capability* slot, CdtNode* cdt_parent, PageTableObject* pt_obj,
                                 std::uint8_t level, CapRights rights) {
    if (pt_obj->level() != level) {
        kernel_panic("pagetable slot init: level mismatch");
    }
    slot->clear_without_release();
    std::construct_at(reinterpret_cast<PageTableData*>(slot->data), PageTableData{
        .self_pt = pt_obj,
        .reserved = {0, 0},
        .binding_owner = nullptr
    });
    CapType t = (level == 4) ? CapType::VSpace : CapType::PageTable;
    slot->init_header(t, rights);
    if (cdt_parent) cdt_insert_child(cdt_parent, slot);
}

void write_io_pagetable_slot(Capability* slot, CdtNode* cdt_parent, IOPageTableObject* iopt_obj,
                             CapRights rights) {
    slot->clear_without_release();
    std::construct_at(reinterpret_cast<IOPageTableData*>(slot->data), IOPageTableData{
        .table = iopt_obj,
        .reserved = {0, 0},
        .binding_owner = nullptr
    });
    slot->init_header(CapType::IOPageTable, rights);
    if (cdt_parent) cdt_insert_child(cdt_parent, slot);
}

} // namespace

void adopt_new_object_slot(Capability* slot, CdtNode* cdt_parent, TCB* tcb,
                           CapRights rights, std::uint64_t badge) {
    assert_adopt_preconditions(slot, tcb);
    write_tcb_slot(slot, cdt_parent, tcb, rights, badge);
}

void adopt_new_recv_endpoint_slot(Capability* slot, CdtNode* cdt_parent, Endpoint* ep,
                                  CapRights rights) {
    assert_adopt_preconditions(slot, ep);
    write_recv_endpoint_slot(slot, cdt_parent, ep, rights);
}

void adopt_new_recv_notification_slot(Capability* slot, CdtNode* cdt_parent, Notification* notif,
                                      CapRights rights) {
    assert_adopt_preconditions(slot, notif);
    write_recv_notification_slot(slot, cdt_parent, notif, rights);
}

void adopt_new_object_slot(Capability* slot, CdtNode* cdt_parent, SchedNode* sched_node,
                           CapRights rights, std::uint64_t badge) {
    assert_adopt_preconditions(slot, sched_node);
    write_sched_node_slot(slot, cdt_parent, sched_node, rights, badge);
}

void adopt_new_object_slot(Capability* slot, CdtNode* cdt_parent, CNode* cnode,
                           CapRights rights, std::uint64_t guard_val, std::uint8_t guard_size) {
    assert_adopt_preconditions(slot, cnode);
    write_cnode_slot(slot, cdt_parent, cnode, rights, guard_val, guard_size);
}

void adopt_new_object_slot(Capability* slot, CdtNode* cdt_parent, RamObject* ram,
                           CapRights rights) {
    assert_adopt_preconditions(slot, ram);
    write_ram_slot(slot, cdt_parent, ram, rights);
}

void adopt_new_object_slot(Capability* slot, CdtNode* cdt_parent, PageTableObject* pt_obj,
                           std::uint8_t level, CapRights rights) {
    assert_adopt_preconditions(slot, pt_obj);
    write_pagetable_object_slot(slot, cdt_parent, pt_obj, level, rights);
}

void adopt_new_object_slot(Capability* slot, CdtNode* cdt_parent, IOPageTableObject* iopt_obj,
                           CapRights rights) {
    assert_adopt_preconditions(slot, iopt_obj);
    write_io_pagetable_slot(slot, cdt_parent, iopt_obj, rights);
}

void mint_object_cap_slot(Capability* slot, CdtNode* cdt_parent, TCB* tcb,
                          CapRights rights, std::uint64_t badge) {
    assert_mint_preconditions(slot, tcb);
    tcb->add_ref();
    write_tcb_slot(slot, cdt_parent, tcb, rights, badge);
}

void mint_recv_endpoint_slot(Capability* slot, CdtNode* cdt_parent, Endpoint* ep,
                             CapRights rights) {
    assert_mint_preconditions(slot, ep);
    ep->add_ref();
    write_recv_endpoint_slot(slot, cdt_parent, ep, rights);
}

void mint_send_endpoint_slot(Capability* slot, CdtNode* cdt_parent, Endpoint* ep,
                             CapRights rights, std::uint64_t badge, std::uint64_t mode) {
    assert_mint_preconditions(slot, ep);
    ep->add_ref();
    write_send_endpoint_slot(slot, cdt_parent, ep, rights, badge, mode);
}

void mint_recv_notification_slot(Capability* slot, CdtNode* cdt_parent, Notification* notif,
                                 CapRights rights) {
    assert_mint_preconditions(slot, notif);
    notif->add_ref();
    write_recv_notification_slot(slot, cdt_parent, notif, rights);
}

void mint_send_notification_slot(Capability* slot, CdtNode* cdt_parent, Notification* notif,
                                 CapRights rights, std::uint64_t mask_lo, std::uint64_t mask_hi) {
    assert_mint_preconditions(slot, notif);
    notif->add_ref();
    write_send_notification_slot(slot, cdt_parent, notif, rights, mask_lo, mask_hi);
}

void mint_object_cap_slot(Capability* slot, CdtNode* cdt_parent, SchedNode* sched_node,
                          CapRights rights, std::uint64_t badge) {
    assert_mint_preconditions(slot, sched_node);
    sched_node->add_ref();
    write_sched_node_slot(slot, cdt_parent, sched_node, rights, badge);
}

void mint_object_cap_slot(Capability* slot, CdtNode* cdt_parent, CNode* cnode,
                          CapRights rights, std::uint64_t guard_val, std::uint8_t guard_size) {
    assert_mint_preconditions(slot, cnode);
    cnode->add_ref();
    write_cnode_slot(slot, cdt_parent, cnode, rights, guard_val, guard_size);
}

void mint_object_cap_slot(Capability* slot, CdtNode* cdt_parent, RamObject* ram,
                          CapRights rights) {
    assert_mint_preconditions(slot, ram);
    ram->add_ref();
    write_ram_slot(slot, cdt_parent, ram, rights);
}

void mint_object_cap_slot(Capability* slot, CdtNode* cdt_parent, PageTableObject* pt_obj,
                          std::uint8_t level, CapRights rights) {
    assert_mint_preconditions(slot, pt_obj);
    pt_obj->add_ref();
    write_pagetable_object_slot(slot, cdt_parent, pt_obj, level, rights);
}

void mint_object_cap_slot(Capability* slot, CdtNode* cdt_parent, IOPageTableObject* iopt_obj,
                          CapRights rights) {
    assert_mint_preconditions(slot, iopt_obj);
    iopt_obj->add_ref();
    write_io_pagetable_slot(slot, cdt_parent, iopt_obj, rights);
}

void init_frame_slot(Capability* slot, std::uintptr_t phys_base, std::uint32_t page_count,
                     CapRights rights, std::uint32_t frame_flags, PciDeviceEntry* owner_device) {
    if (!slot || !slot->is_null()) {
        kernel_panic("init_frame_slot: target slot is not null");
    }
    slot->clear_without_release();
    std::construct_at(reinterpret_cast<FrameData*>(slot->data), FrameData{
        .phys_base = phys_base,
        .page_count = page_count,
        .frame_flags = frame_flags,
        .owner_device = owner_device,
        .reserved = 0
    });
    if (owner_device) owner_device->add_ref();
    slot->init_header(CapType::Frame, rights);
}

void init_irq_handler_slot(Capability* slot, std::uint8_t vector, IRQHandler* handler) {
    if (!slot || !slot->is_null()) {
        kernel_panic("init_irq_handler_slot: target slot is not null");
    }
    slot->clear_without_release();
    IRQHandler* h = handler ? handler : &g_irq_handlers[vector];
    std::construct_at(reinterpret_cast<IRQHandlerData*>(slot->data), IRQHandlerData{
        .vector = vector,
        .handler = h,
        .reserved = 0,
        .binding_owner = nullptr
    });
    h->on_cap_created();
    slot->init_header(CapType::IRQHandler, CapRights::ALL);
}

void on_irq_handler_cap_created(Capability* slot) {
    if (!slot || slot->type() != CapType::IRQHandler) return;
    if (auto irq = TypedCap<IRQHandlerData>::from(slot)) {
        IRQHandler* h = irq->handler;
        if (!h) {
            if (irq->vector >= 256) return;
            h = &g_irq_handlers[irq->vector];
        }
        h->on_cap_created();
    }
}

static CdtNode       g_revoke_root{};
static ObjectHeader* g_dead_head = nullptr;
static ObjectHeader* g_dead_tail = nullptr;
static bool          g_in_drain  = false;

bool is_in_destruction_drain() {
    return g_in_drain;
}

static void enqueue_dead_object(ObjectHeader* obj) {
    if (!obj) return;
    obj->next_dead_ = nullptr;
    if (g_dead_tail) {
        g_dead_tail->next_dead_ = obj;
    } else {
        g_dead_head = obj;
    }
    g_dead_tail = obj;
}

static ObjectHeader* pop_dead_object() {
    ObjectHeader* obj = g_dead_head;
    if (!obj) return nullptr;
    g_dead_head = obj->next_dead_;
    if (!g_dead_head) {
        g_dead_tail = nullptr;
    }
    obj->next_dead_ = nullptr;
    return obj;
}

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

static void clear_internal_node(CdtNode* node) {
    node->reset_node();
}

static void release_cdt_node_nonrecursive(CdtNode* node) {
    if (!node) return;
    if (node->is_pt_shadow()) {
        pt_shadow_release(node);
        return;
    }
    if (node->is_io_pt_shadow()) {
        io_pt_shadow_release(node);
        return;
    }
    if (node->is_ram_root()) {
        clear_internal_node(node);
        return;
    }
    static_cast<Capability*>(node)->release_and_clear();
}

static void drain_destruction_loop() {
    while (g_revoke_root.first_child() != nullptr || g_dead_head != nullptr) {
        // 優先順位 A: g_revoke_root 配下の葉ノードを 1 つ取り出して解放
        if (CdtNode* curr = g_revoke_root.first_child()) {
            while (curr->first_child() != nullptr) {
                curr = curr->first_child();
            }
            CdtNode* p = curr->parent();
            p->set_first_child(curr->next_sibling());
            curr->set_parent(nullptr);
            curr->set_next_sibling(nullptr);
            release_cdt_node_nonrecursive(curr);
            continue;
        }

        // 優先順位 B: 破棄キューから 1 オブジェクトを取り出してデストラクタ実行
        ObjectHeader* obj = pop_dead_object();
        destroy_dead_object(obj);
    }
}

static void drain_destruction() {
    if (g_in_drain) return;
    g_in_drain = true;
    drain_destruction_loop();
    g_in_drain = false;
}

void release_dead_object(ObjectHeader* obj) {
    if (!obj) return;
    enqueue_dead_object(obj);
    if (!g_in_drain) {
        drain_destruction();
    }
}

void acquire_slot_references(Capability* slot) {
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
        case CapType::PtShadow:
        case CapType::RamRoot:
        case CapType::IoPtShadow:
            kernel_panic("acquire_slot_references: internal CDT node reached Capability path");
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

template <BindingSlotKind K>
void* extract_verified_binding_owner(const Capability* slot) {
    if (!BindingTraits<K>::matches_type(slot->type())) {
        kernel_panic("Capability::release_and_clear: BindingSlotKind/CapType mismatch");
    }
    if constexpr (BindingTraits<K>::has_release_hook) {
        return slot->binding_owner_as<K>();
    }
    return nullptr;
}

void* extract_binding_owner_verified(const Capability* slot, BindingSlotKind kind) {
    switch (kind) {
        case BindingSlotKind::None:
            return nullptr;
        case BindingSlotKind::ThreadVSpace:
            return extract_verified_binding_owner<BindingSlotKind::ThreadVSpace>(slot);
        case BindingSlotKind::ThreadFaultEp:
            return extract_verified_binding_owner<BindingSlotKind::ThreadFaultEp>(slot);
        case BindingSlotKind::ThreadFaultNotif:
            return extract_verified_binding_owner<BindingSlotKind::ThreadFaultNotif>(slot);
        case BindingSlotKind::ThreadOwnSchedNode:
            return extract_verified_binding_owner<BindingSlotKind::ThreadOwnSchedNode>(slot);
        case BindingSlotKind::NotifParent:
            return extract_verified_binding_owner<BindingSlotKind::NotifParent>(slot);
        case BindingSlotKind::EndpointBoundNotif:
            return extract_verified_binding_owner<BindingSlotKind::EndpointBoundNotif>(slot);
        case BindingSlotKind::SchedNodeBoundNotif:
            return extract_verified_binding_owner<BindingSlotKind::SchedNodeBoundNotif>(slot);
        case BindingSlotKind::SchedNodeCallee:
            return extract_verified_binding_owner<BindingSlotKind::SchedNodeCallee>(slot);
        case BindingSlotKind::IrqNotif:
            return extract_verified_binding_owner<BindingSlotKind::IrqNotif>(slot);
        case BindingSlotKind::IommuGroupIoas:
            return extract_verified_binding_owner<BindingSlotKind::IommuGroupIoas>(slot);
        case BindingSlotKind::IommuGroupFaultNotif:
            return extract_verified_binding_owner<BindingSlotKind::IommuGroupFaultNotif>(slot);
        case BindingSlotKind::DeviceIrq:
            return extract_verified_binding_owner<BindingSlotKind::DeviceIrq>(slot);
    }
    kernel_panic("Capability::release_and_clear: invalid BindingSlotKind");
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

void Capability::release_and_clear() {
    CapType t = type();
    if (t == CapType::Null) return;
    if (parent() != nullptr || first_child() != nullptr) {
        kernel_panic("Capability::release_and_clear: called on linked CDT node");
    }

    if (t == CapType::Placeholder) {
        Thread* owner = nullptr;
        if (auto ph = TypedCap<PlaceholderData>::from(this)) {
            owner = ph->owner_thread;
            ph->owner_thread = nullptr;
        }
        // スロットを先に Null 化してからキャンセル処理を行い、再帰・中途半端な残存を防止
        clear_without_release();
        if (owner && owner->state == ThreadState::BlockedOnRecv) {
            owner->cancel_ipc();
        }
        return;
    }

    bool is_binding = is_kernel_binding();
    BindingSlotKind bkind = binding_kind();
    void* bowner = is_binding ? extract_binding_owner_verified(this, bkind) : nullptr;
    void* btarget = nullptr;

    ObjectHeader*    obj_to_release = nullptr;
    Endpoint*        recv_ep_notify    = nullptr;
    Endpoint*        send_ep_notify    = nullptr;
    Notification*    recv_notif_notify = nullptr;
    IRQHandler*      irq_h             = nullptr;
    IommuGroupEntry* iommu_grp_ptr  = nullptr;
    PciDeviceEntry*  pci_dev_ptr    = nullptr;

    switch (t) {
        case CapType::Null:
        case CapType::Placeholder:
            return;
        case CapType::Frame:
            if (auto f = TypedCap<FrameData>::from(this)) {
                pci_dev_ptr = f->owner_device;
            }
            break;
        case CapType::IOPort:
        case CapType::DeviceControl:
            break;
        case CapType::IommuGroup:
            if (auto g = TypedCap<IommuGroupData>::from(this)) {
                iommu_grp_ptr = g->group;
            }
            break;
        case CapType::Device:
            if (auto d = TypedCap<DeviceData>::from(this)) {
                pci_dev_ptr = d->device;
            }
            break;
        case CapType::IRQHandler:
            if (auto irq = TypedCap<IRQHandlerData>::from(this)) {
                irq_h = irq->handler;
                if (!irq_h && irq->vector < 256) {
                    irq_h = &g_irq_handlers[irq->vector];
                }
                if (is_binding) btarget = irq_h;
            }
            break;
        case CapType::Ram:
            if (auto r = TypedCap<RamData>::from(this)) {
                obj_to_release = r->ram;
            }
            break;
        case CapType::PageTable:
        case CapType::VSpace:
            if (auto pt = TypedCap<PageTableData>::from(this)) {
                obj_to_release = pt->self_pt;
                if (is_binding) btarget = pt->self_pt;
            }
            break;
        case CapType::IOPageTable:
            if (auto iopt = TypedCap<IOPageTableData>::from(this)) {
                obj_to_release = iopt->table;
                if (is_binding) btarget = iopt->table;
            }
            break;
        case CapType::RecvEndpoint:
            if (auto recv = TypedCap<RecvEndpointData>::from(this)) {
                recv_ep_notify = recv->endpoint;
                obj_to_release = recv->endpoint;
            }
            break;
        case CapType::SendEndpoint:
            if (auto send = TypedCap<SendEndpointData>::from(this)) {
                send_ep_notify = send->endpoint;
                obj_to_release = send->endpoint;
                if (is_binding) btarget = send->endpoint;
            }
            break;
        case CapType::RecvNotification:
            if (auto n = TypedCap<RecvNotificationData>::from(this)) {
                recv_notif_notify = n->notification;
                obj_to_release = n->notification;
            }
            break;
        case CapType::SendNotification:
            if (auto n = TypedCap<SendNotificationData>::from(this)) {
                obj_to_release = n->notification;
                if (is_binding) btarget = n->notification;
            }
            break;
        case CapType::SchedNode:
            if (auto b = TypedCap<SchedNodeData>::from(this)) {
                obj_to_release = b->sched_node;
                if (is_binding) btarget = b->sched_node;
            }
            break;
        case CapType::TCB:
            if (auto tc = TypedCap<TcbData>::from(this)) {
                obj_to_release = tc->tcb;
            }
            break;
        case CapType::CNode:
            if (auto cn = TypedCap<CNodeData>::from(this)) {
                obj_to_release = cn->cnode;
            }
            break;
        case CapType::PtShadow:
        case CapType::RamRoot:
        case CapType::IoPtShadow:
            kernel_panic("Capability::release_and_clear: internal CDT node reached Capability path");
    }

    // 先行してスロットを Null 化し、コールバック／デストラクタ内の再入 UAF・WAF を防止
    clear_without_release();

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

void cdt_insert_child(CdtNode* parent, CdtNode* child) {
    if (!parent || !child) return;
    if (child->parent() != nullptr) {
        kernel_panic("cdt_insert_child: already linked");
    }
    child->set_parent(parent);
    if (!child->is_shadow_node()) {
        child->set_first_child(nullptr);
    }
    child->set_next_sibling(parent->first_child());
    parent->set_first_child(child);
}

static void unlink_and_reparent_cdt_node(CdtNode* target) {
    CdtNode* parent = target->parent();
    CdtNode* first_child = target->first_child();
    CdtNode* last_child = nullptr;
    for (CdtNode* c = first_child; c != nullptr; ) {
        CdtNode* next = c->next_sibling();
        c->set_parent(parent);
        if (!parent) {
            c->set_next_sibling(nullptr);
        }
        last_child = c;
        c = next;
    }

    if (parent) {
        if (parent->first_child() == target) {
            if (last_child) {
                last_child->set_next_sibling(target->next_sibling());
                parent->set_first_child(first_child);
            } else {
                parent->set_first_child(target->next_sibling());
            }
        } else {
            CdtNode* prev = parent->first_child();
            while (prev && prev->next_sibling() != target) {
                prev = prev->next_sibling();
            }
            if (!prev) {
                kernel_panic("unlink_and_reparent_cdt_node: target not found in parent child list");
            }
            if (last_child) {
                last_child->set_next_sibling(target->next_sibling());
                prev->set_next_sibling(first_child);
            } else {
                prev->set_next_sibling(target->next_sibling());
            }
        }
    }

    target->set_parent(nullptr);
    if (!target->is_shadow_node()) {
        target->set_first_child(nullptr);
    }
    target->set_next_sibling(nullptr);
}

void cdt_remove_and_reparent(CdtNode* target) {
    if (!target || target->is_null_node()) return;

    unlink_and_reparent_cdt_node(target);

    if (g_in_drain) {
        release_cdt_node_nonrecursive(target);
        return;
    }

    g_in_drain = true;
    release_cdt_node_nonrecursive(target);
    drain_destruction_loop();
    g_in_drain = false;
}

void cdt_revoke_subtree(CdtNode* root) {
    if (!root || root->is_null_node()) return;
    cdt_revoke_children(root);
}

void cdt_revoke_children(CdtNode* root) {
    if (!root || !root->first_child()) return;

    // root の直接の子リスト全体を g_revoke_root 配下へ O(直接の子数) で移譲 (splice)
    CdtNode* first = root->first_child();
    CdtNode* last  = nullptr;
    for (CdtNode* c = first; c != nullptr; c = c->next_sibling()) {
        c->set_parent(&g_revoke_root);
        last = c;
    }
    last->set_next_sibling(g_revoke_root.first_child());
    g_revoke_root.set_first_child(first);
    root->set_first_child(nullptr);

    if (!g_in_drain) {
        drain_destruction();
    }
}

} // namespace oz
