#include "core/cap/Capability.hpp"
#include "core/cap/CNode.hpp"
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

} // namespace oz
