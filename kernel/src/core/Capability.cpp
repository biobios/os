#include "core/Capability.hpp"
#include "core/PageTableObject.hpp"
#include "core/IRQHandler.hpp"
#include "core/Endpoint.hpp"
#include "core/Notification.hpp"
#include "core/Baton.hpp"
#include "core/Thread.hpp"

namespace oz {

void init_recv_endpoint_slot(Capability* slot, Endpoint* ep, CapRights rights) {
    slot->clear_without_release();
    auto cap = TypedCap<RecvEndpointData>(slot);
    *cap = RecvEndpointData{
        .endpoint = ep,
        .reserved = {0, 0, 0}
    };
    if (ep) ep->on_recv_cap_created();
    slot->init_header(CapType::RecvEndpoint, SLOT_FLAG_HAS_KERNEL_OBJECT, rights);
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
    slot->init_header(CapType::SendEndpoint, SLOT_FLAG_HAS_KERNEL_OBJECT, rights);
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
    slot->init_header(CapType::IRQHandler, 0, CapRights::ALL);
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
    if (node->is_ram_root() || node->is_slab_root()) {
        clear_internal_node(node);
        return;
    }
    static_cast<Capability*>(node)->release_and_clear();
}

void Capability::release_and_clear() {
    if (is_null()) return;

    if (type() == CapType::Placeholder) {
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

    IRQHandler* irq_h = nullptr;
    if (type() == CapType::IRQHandler) {
        if (auto irq = TypedCap<IRQHandlerData>::from(this)) {
            irq_h = irq->handler ? irq->handler : &g_irq_handlers[irq->vector];
        }
    }

    Endpoint* recv_ep = nullptr;
    Endpoint* send_ep = nullptr;
    if (type() == CapType::RecvEndpoint) {
        if (auto recv = TypedCap<RecvEndpointData>::from(this)) {
            recv_ep = recv->endpoint;
        }
    } else if (type() == CapType::SendEndpoint) {
        if (auto send = TypedCap<SendEndpointData>::from(this)) {
            send_ep = send->endpoint;
        }
    }

    KernelObject* obj = has_slot_flag(SLOT_FLAG_HAS_KERNEL_OBJECT) ? object() : nullptr;

    bool is_binding = has_slot_flag(SLOT_FLAG_KERNEL_BINDING);
    BindingSlotKind bkind = is_binding ? binding_kind() : BindingSlotKind::None;
    void* bowner = is_binding ? binding_owner() : nullptr;
    void* btarget = nullptr;
    if (is_binding) {
        if (type() == CapType::PageTable || type() == CapType::VSpace) {
            if (auto pt = TypedCap<PageTableData>::from(this)) btarget = pt->self_pt;
        } else if (type() == CapType::SendEndpoint) {
            if (auto se = TypedCap<SendEndpointData>::from(this)) btarget = se->endpoint;
        } else if (type() == CapType::Notification) {
            if (auto n = TypedCap<NotificationData>::from(this)) btarget = n->notification;
        } else if (type() == CapType::Baton) {
            if (auto b = TypedCap<BatonData>::from(this)) btarget = b->baton;
        }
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
    } else if (send_ep) {
        send_ep->on_send_cap_destroyed();
    }
    if (obj) {
        obj->release();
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
