#include "core/Capability.hpp"
#include "core/CapOperations.hpp"
#include "core/RamObject.hpp"
#include "core/PageTableObject.hpp"
#include "core/IOPageTableObject.hpp"
#include "core/CNode.hpp"
#include "core/IRQHandler.hpp"
#include "core/Endpoint.hpp"
#include "core/Notification.hpp"
#include "core/Baton.hpp"
#include "core/Thread.hpp"
#include "core/TCB.hpp"
#include "core/DeviceManager.hpp"

namespace oz {

void init_recv_endpoint_slot(Capability* slot, Endpoint* ep, CapRights rights) {
    slot->clear_without_release();
    oz::construct_at(reinterpret_cast<RecvEndpointData*>(slot->data), RecvEndpointData{
        .endpoint = ep,
        .reserved = {0, 0, 0}
    });
    if (ep) ep->on_recv_cap_created();
    slot->init_header(CapType::RecvEndpoint, rights);
}

void init_send_endpoint_slot(Capability* slot, Endpoint* ep, CapRights rights, std::uint64_t badge, std::uint64_t mode) {
    slot->clear_without_release();
    oz::construct_at(reinterpret_cast<SendEndpointData*>(slot->data), SendEndpointData{
        .endpoint = ep,
        .badge = badge,
        .mode = mode,
        .binding_owner = nullptr
    });
    if (ep) ep->on_send_cap_created();
    slot->init_header(CapType::SendEndpoint, rights);
}

void init_frame_slot(Capability* slot, std::uintptr_t phys_base, std::uint32_t page_count,
                     CapRights rights, std::uint32_t frame_flags, PciDeviceEntry* owner_device) {
    slot->clear_without_release();
    oz::construct_at(reinterpret_cast<FrameData*>(slot->data), FrameData{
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
    slot->clear_without_release();
    IRQHandler* h = handler ? handler : &g_irq_handlers[vector];
    oz::construct_at(reinterpret_cast<IRQHandlerData*>(slot->data), IRQHandlerData{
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

static void destroy_dead_object(ObjectHeader* obj) {
    if (!obj) return;
    switch (obj->kind()) {
        case KernelObjectKind::RamObject:
            oz::destroy_at(static_cast<RamObject*>(obj));
            break;
        case KernelObjectKind::PageTableObject:
            oz::destroy_at(static_cast<PageTableObject*>(obj));
            break;
        case KernelObjectKind::IOPageTableObject:
            oz::destroy_at(static_cast<IOPageTableObject*>(obj));
            break;
        case KernelObjectKind::CNode:
            oz::destroy_at(static_cast<CNode*>(obj));
            break;
        case KernelObjectKind::Endpoint:
            oz::destroy_at(static_cast<Endpoint*>(obj));
            break;
        case KernelObjectKind::Notification:
            oz::destroy_at(static_cast<Notification*>(obj));
            break;
        case KernelObjectKind::Baton:
            oz::destroy_at(static_cast<Baton*>(obj));
            break;
        case KernelObjectKind::TCB:
            oz::destroy_at(static_cast<TCB*>(obj));
            break;
    }
}

static void clear_internal_node(CdtNode* node) {
    node->cdt_parent       = nullptr;
    node->cdt_next_sibling = nullptr;
    node->flags            = 0;
    node->set_first_child(nullptr);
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
            CdtNode* p = curr->cdt_parent;
            p->set_first_child(curr->cdt_next_sibling);
            curr->cdt_parent       = nullptr;
            curr->cdt_next_sibling = nullptr;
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
        case CapType::Notification:
            if (auto c = TypedCap<NotificationData>::from(slot); c && c->notification) {
                c->notification->add_ref();
            }
            break;
        case CapType::Baton:
            if (auto c = TypedCap<BatonData>::from(slot); c && c->baton) {
                c->baton->add_ref();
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

void Capability::release_and_clear() {
    CapType t = type();
    if (t == CapType::Null) return;
    if (cdt_parent != nullptr || first_child() != nullptr) {
        kernel_panic("Capability::release_and_clear: called on linked CDT node");
    }

    if (t == CapType::Placeholder) {
        Thread* owner = nullptr;
        if (auto ph = TypedCap<PlaceholderData>::from(this)) {
            owner = ph->owner_thread;
            ph->owner_thread = nullptr;
            ph->parent_cnode = nullptr;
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
    void* bowner = is_binding ? binding_owner() : nullptr;
    void* btarget = nullptr;

    RamObject* ram_ptr = nullptr;
    PageTableObject* pt_ptr = nullptr;
    IOPageTableObject* iopt_ptr = nullptr;
    CNode* cnode_ptr = nullptr;
    Endpoint* recv_ep = nullptr;
    Endpoint* send_ep = nullptr;
    Notification* notif_ptr = nullptr;
    Baton* baton_ptr = nullptr;
    TCB* tcb_ptr = nullptr;
    IRQHandler* irq_h = nullptr;
    IommuGroupEntry* iommu_grp_ptr = nullptr;
    PciDeviceEntry* pci_dev_ptr = nullptr;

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
                ram_ptr = r->ram;
            }
            break;
        case CapType::PageTable:
        case CapType::VSpace:
            if (auto pt = TypedCap<PageTableData>::from(this)) {
                pt_ptr = pt->self_pt;
                if (is_binding) btarget = pt_ptr;
            }
            break;
        case CapType::IOPageTable:
            if (auto iopt = TypedCap<IOPageTableData>::from(this)) {
                iopt_ptr = iopt->table;
                if (is_binding) btarget = iopt_ptr;
            }
            break;
        case CapType::RecvEndpoint:
            if (auto recv = TypedCap<RecvEndpointData>::from(this)) {
                recv_ep = recv->endpoint;
            }
            break;
        case CapType::SendEndpoint:
            if (auto send = TypedCap<SendEndpointData>::from(this)) {
                send_ep = send->endpoint;
                if (is_binding) btarget = send_ep;
            }
            break;
        case CapType::Notification:
            if (auto n = TypedCap<NotificationData>::from(this)) {
                notif_ptr = n->notification;
                if (is_binding) btarget = notif_ptr;
            }
            break;
        case CapType::Baton:
            if (auto b = TypedCap<BatonData>::from(this)) {
                baton_ptr = b->baton;
                if (is_binding) btarget = baton_ptr;
            }
            break;
        case CapType::TCB:
            if (auto tc = TypedCap<TcbData>::from(this)) {
                tcb_ptr = tc->tcb;
            }
            break;
        case CapType::CNode:
            if (auto cn = TypedCap<CNodeData>::from(this)) {
                cnode_ptr = cn->cnode;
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
        dispatch_binding_cslot_release(bkind, bowner, btarget);
    }
    if (irq_h) {
        irq_h->on_cap_destroyed();
    }
    if (recv_ep) {
        recv_ep->on_recv_cap_destroyed();
        recv_ep->release();
    } else if (send_ep) {
        send_ep->on_send_cap_destroyed();
        send_ep->release();
    } else if (ram_ptr) {
        ram_ptr->release();
    } else if (pt_ptr) {
        pt_ptr->release();
    } else if (iopt_ptr) {
        iopt_ptr->release();
    } else if (notif_ptr) {
        notif_ptr->release();
    } else if (baton_ptr) {
        baton_ptr->release();
    } else if (tcb_ptr) {
        tcb_ptr->release();
    } else if (cnode_ptr) {
        cnode_ptr->release();
    } else if (iommu_grp_ptr) {
        iommu_grp_ptr->release_ref();
    } else if (pci_dev_ptr) {
        pci_dev_ptr->release_ref();
    }
}

void dispatch_binding_cslot_release(BindingSlotKind kind, void* owner, void* target) {
    switch (kind) {
        case BindingSlotKind::NotifParent:
            Notification::on_parent_cslot_released(
                static_cast<Notification*>(owner),
                static_cast<Notification*>(target));
            break;
        case BindingSlotKind::ThreadVSpace:
            Thread::on_vspace_cslot_released(
                static_cast<Thread*>(owner),
                static_cast<PageTableObject*>(target));
            break;
        case BindingSlotKind::ThreadFaultEp:
            Thread::on_fault_ep_cslot_released(
                static_cast<Thread*>(owner),
                static_cast<Endpoint*>(target));
            break;
        case BindingSlotKind::ThreadOwnBaton:
            Thread::on_own_baton_cslot_released(
                static_cast<Thread*>(owner),
                static_cast<Baton*>(target));
            break;
        case BindingSlotKind::IommuGroupIoas:
            IommuGroupEntry::on_ioas_cslot_released(
                static_cast<IommuGroupEntry*>(owner),
                static_cast<IOPageTableObject*>(target));
            break;
        case BindingSlotKind::DeviceIrq:
            PciDeviceEntry::on_irq_cslot_released(
                static_cast<PciDeviceEntry*>(owner),
                static_cast<IRQHandler*>(target));
            break;
        case BindingSlotKind::IommuGroupFaultNotif:
        case BindingSlotKind::EndpointBoundNotif:
        case BindingSlotKind::BatonBoundNotif:
        case BindingSlotKind::IrqNotif:
        case BindingSlotKind::ThreadFaultNotif:
        case BindingSlotKind::ThreadSchedNotif:
        default:
            break;
    }
}

void cdt_insert_child(CdtNode* parent, CdtNode* child) {
    if (!parent || !child) return;
    if (child->cdt_parent != nullptr) {
        kernel_panic("cdt_insert_child: already linked");
    }
    child->cdt_parent       = parent;
    if (!child->is_shadow_node()) {
        child->set_first_child(nullptr);
    }
    child->cdt_next_sibling = parent->first_child();
    parent->set_first_child(child);
}

static void unlink_and_reparent_cdt_node(CdtNode* target) {
    CdtNode* parent = target->cdt_parent;
    CdtNode* first_child = target->first_child();
    CdtNode* last_child = nullptr;
    for (CdtNode* c = first_child; c != nullptr; ) {
        CdtNode* next = c->cdt_next_sibling;
        c->cdt_parent = parent;
        if (!parent) {
            c->cdt_next_sibling = nullptr;
        }
        last_child = c;
        c = next;
    }

    if (parent) {
        if (parent->first_child() == target) {
            if (last_child) {
                last_child->cdt_next_sibling = target->cdt_next_sibling;
                parent->set_first_child(first_child);
            } else {
                parent->set_first_child(target->cdt_next_sibling);
            }
        } else {
            CdtNode* prev = parent->first_child();
            while (prev && prev->cdt_next_sibling != target) {
                prev = prev->cdt_next_sibling;
            }
            if (!prev) {
                kernel_panic("unlink_and_reparent_cdt_node: target not found in parent child list");
            }
            if (last_child) {
                last_child->cdt_next_sibling = target->cdt_next_sibling;
                prev->cdt_next_sibling = first_child;
            } else {
                prev->cdt_next_sibling = target->cdt_next_sibling;
            }
        }
    }

    target->cdt_parent = nullptr;
    if (!target->is_shadow_node()) {
        target->set_first_child(nullptr);
    }
    target->cdt_next_sibling = nullptr;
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
    for (CdtNode* c = first; c != nullptr; c = c->cdt_next_sibling) {
        c->cdt_parent = &g_revoke_root;
        last = c;
    }
    last->cdt_next_sibling = g_revoke_root.first_child();
    g_revoke_root.set_first_child(first);
    root->set_first_child(nullptr);

    if (!g_in_drain) {
        drain_destruction();
    }
}

} // namespace oz
