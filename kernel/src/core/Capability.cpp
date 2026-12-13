#include "core/Capability.hpp"
#include "core/CapOperations.hpp"
#include "core/RamObject.hpp"
#include "core/PageTableObject.hpp"
#include "core/CNode.hpp"
#include "core/IRQHandler.hpp"
#include "core/Endpoint.hpp"
#include "core/Notification.hpp"
#include "core/Baton.hpp"
#include "core/Thread.hpp"
#include "core/TCB.hpp"

namespace oz {

void init_recv_endpoint_slot(Capability* slot, Endpoint* ep, CapRights rights) {
    slot->clear_without_release();
    auto cap = TypedCap<RecvEndpointData>(slot);
    *cap = RecvEndpointData{
        .endpoint = ep,
        .reserved = {0, 0, 0}
    };
    if (ep) ep->on_recv_cap_created();
    slot->init_header(CapType::RecvEndpoint, rights);
}

void init_send_endpoint_slot(Capability* slot, Endpoint* ep, CapRights rights, std::uint64_t badge, std::uint64_t mode) {
    slot->clear_without_release();
    auto cap = TypedCap<SendEndpointData>(slot);
    *cap = SendEndpointData{
        .endpoint = ep,
        .badge = badge,
        .mode = mode,
        .reserved = 0
    };
    if (ep) ep->on_send_cap_created();
    slot->init_header(CapType::SendEndpoint, rights);
}

void init_irq_handler_slot(Capability* slot, std::uint8_t vector, IRQHandler* handler) {
    slot->clear_without_release();
    IRQHandler* h = handler ? handler : &g_irq_handlers[vector];
    auto cap = TypedCap<IRQHandlerData>(slot);
    *cap = IRQHandlerData{
        .vector = vector,
        .handler = h,
        .reserved = {0, 0}
    };
    h->on_cap_created();
    slot->init_header(CapType::IRQHandler, CapRights::ALL);
}

void on_irq_handler_cap_created(Capability* slot) {
    if (!slot || slot->type() != CapType::IRQHandler) return;
    if (auto irq = TypedCap<IRQHandlerData>::from(slot)) {
        IRQHandler* h = irq->handler ? irq->handler : &g_irq_handlers[irq->vector];
        h->on_cap_created();
    }
}

static void clear_internal_node(CdtNode* node) {
    node->cdt_parent       = nullptr;
    node->cdt_next_sibling = nullptr;
    node->flags            = 0;
    node->set_first_child(nullptr);
}

static void release_cdt_node(CdtNode* node) {
    if (!node) return;
    if (node->is_pt_shadow()) {
        pt_shadow_release(node);
        return;
    }
    if (node->is_ram_root()) {
        clear_internal_node(node);
        return;
    }
    static_cast<Capability*>(node)->release_and_clear();
}

void acquire_slot_references(Capability* slot) {
    if (!slot) return;
    switch (slot->type()) {
        case CapType::Null:
        case CapType::IOPort:
        case CapType::Frame:
        case CapType::Placeholder:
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
            kernel_panic("acquire_slot_references: internal CDT node reached Capability path");
    }
}

void Capability::release_and_clear() {
    CapType t = type();
    if (t == CapType::Null) return;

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
    CNode* cnode_ptr = nullptr;
    Endpoint* recv_ep = nullptr;
    Endpoint* send_ep = nullptr;
    Notification* notif_ptr = nullptr;
    Baton* baton_ptr = nullptr;
    TCB* tcb_ptr = nullptr;
    IRQHandler* irq_h = nullptr;

    switch (t) {
        case CapType::Null:
        case CapType::Placeholder:
            return;
        case CapType::IOPort:
        case CapType::Frame:
            break;
        case CapType::IRQHandler:
            if (auto irq = TypedCap<IRQHandlerData>::from(this)) {
                irq_h = irq->handler ? irq->handler : &g_irq_handlers[irq->vector];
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
    } else if (notif_ptr) {
        notif_ptr->release();
    } else if (baton_ptr) {
        baton_ptr->release();
    } else if (tcb_ptr) {
        tcb_ptr->release();
    } else if (cnode_ptr) {
        cnode_ptr->release();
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
    child->cdt_parent       = parent;
    if (!child->is_pt_shadow()) {
        child->set_first_child(nullptr);
    }
    child->cdt_next_sibling = parent->first_child();
    parent->set_first_child(child);
}

void cdt_remove_and_reparent(CdtNode* target) {
    if (!target || target->is_null_node()) return;

    if (target->has_node_flag(SLOT_FLAG_IN_REVOKE)) {
        target->set_node_flag(SLOT_FLAG_PENDING_DELETE);
        return;
    }

    CdtNode* parent = target->cdt_parent;
    CdtNode* first_child = target->first_child();
    CdtNode* last_child = nullptr;
    for (CdtNode* c = first_child; c != nullptr; c = c->cdt_next_sibling) {
        c->cdt_parent = parent;
        last_child = c;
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
            if (prev) {
                if (last_child) {
                    last_child->cdt_next_sibling = target->cdt_next_sibling;
                    prev->cdt_next_sibling = first_child;
                } else {
                    prev->cdt_next_sibling = target->cdt_next_sibling;
                }
            }
        }
    }

    target->cdt_parent       = nullptr;
    if (!target->is_pt_shadow()) {
        target->set_first_child(nullptr);
    }
    target->cdt_next_sibling = nullptr;
    release_cdt_node(target);
}

void cdt_revoke_subtree(CdtNode* root) {
    if (!root || root->is_null_node()) return;
    cdt_revoke_children(root);
}

void cdt_revoke_children(CdtNode* root) {
    if (!root) return;

    bool was_in_revoke = root->has_node_flag(SLOT_FLAG_IN_REVOKE);
    root->set_node_flag(SLOT_FLAG_IN_REVOKE);

    while (CdtNode* curr = root->first_child()) {
        while (curr->first_child() != nullptr) {
            curr = curr->first_child();
        }
        CdtNode* p = curr->cdt_parent;
        p->set_first_child(curr->cdt_next_sibling);

        curr->cdt_parent       = nullptr;
        curr->cdt_next_sibling = nullptr;
        if (curr->has_node_flag(SLOT_FLAG_IN_REVOKE)) {
            curr->set_node_flag(SLOT_FLAG_PENDING_DELETE);
        } else {
            release_cdt_node(curr);
        }
    }

    if (!was_in_revoke) {
        root->clear_node_flag(SLOT_FLAG_IN_REVOKE);
        if (root->has_node_flag(SLOT_FLAG_PENDING_DELETE)) {
            root->clear_node_flag(SLOT_FLAG_PENDING_DELETE);
            cdt_remove_and_reparent(root);
        }
    }
}

} // namespace oz
