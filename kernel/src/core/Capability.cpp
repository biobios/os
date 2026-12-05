#include "core/Capability.hpp"
#include "core/PageTableObject.hpp"
#include "core/IRQHandler.hpp"
#include "core/Channel.hpp"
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
    CapRights default_r = (rights == CapRights::ALL) ? CapRights::ALL : rights;
    slot->flags = static_cast<std::uint8_t>(CapType::RecvEndpoint)
                | (static_cast<std::uint64_t>(SLOT_FLAG_HAS_KERNEL_OBJECT) << 8)
                | (static_cast<std::uint64_t>(default_r.raw()) << 32);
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
    CapRights default_r = (rights == CapRights::ALL) ? CapRights::ALL : rights;
    slot->flags = static_cast<std::uint8_t>(CapType::SendEndpoint)
                | (static_cast<std::uint64_t>(SLOT_FLAG_HAS_KERNEL_OBJECT) << 8)
                | (static_cast<std::uint64_t>(default_r.raw()) << 32);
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
    CapRights r = CapRights::ALL;
    slot->flags = static_cast<std::uint8_t>(CapType::IRQHandler)
                | (static_cast<std::uint64_t>(r.raw()) << 32);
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
    node->cdt_next_child   = nullptr;
    node->cdt_next_sibling = nullptr;
    node->flags            = 0;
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

    if (type() == CapType::IRQHandler) {
        if (auto irq = TypedCap<IRQHandlerData>::from(this)) {
            IRQHandler* h = irq->handler ? irq->handler : &g_irq_handlers[irq->vector];
            h->on_cap_destroyed();
        }
    }

    if (type() == CapType::RecvEndpoint) {
        if (auto recv = TypedCap<RecvEndpointData>::from(this)) {
            if (recv->endpoint) {
                recv->endpoint->on_recv_cap_destroyed();
            }
        }
    } else if (type() == CapType::SendEndpoint) {
        if (auto send = TypedCap<SendEndpointData>::from(this)) {
            if (send->endpoint) {
                send->endpoint->on_send_cap_destroyed();
            }
        }
    }

    if (has_slot_flag(SLOT_FLAG_HAS_KERNEL_OBJECT)) {
        if (KernelObject* obj = object()) {
            obj->release();
        }
    }

    clear_without_release();
}

void cdt_insert_child(CdtNode* parent, CdtNode* child) {
    if (!parent || !child) return;
    child->cdt_parent       = parent;
    child->cdt_next_child   = nullptr;
    child->cdt_next_sibling = parent->cdt_next_child;
    parent->cdt_next_child  = child;
}

void cdt_remove_and_reparent(CdtNode* target) {
    if (!target || target->is_null_node()) return;

    if (target->has_node_flag(SLOT_FLAG_IN_REVOKE)) {
        target->set_node_flag(SLOT_FLAG_PENDING_DELETE);
        return;
    }

    CdtNode* parent = target->cdt_parent;
    CdtNode* first_child = target->cdt_next_child;
    CdtNode* last_child = nullptr;
    for (CdtNode* c = first_child; c != nullptr; c = c->cdt_next_sibling) {
        c->cdt_parent = parent;
        last_child = c;
    }

    if (parent) {
        if (parent->cdt_next_child == target) {
            if (last_child) {
                last_child->cdt_next_sibling = target->cdt_next_sibling;
                parent->cdt_next_child = first_child;
            } else {
                parent->cdt_next_child = target->cdt_next_sibling;
            }
        } else {
            CdtNode* prev = parent->cdt_next_child;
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
    target->cdt_next_child   = nullptr;
    target->cdt_next_sibling = nullptr;
    release_cdt_node(target);
}

void cdt_revoke_subtree(CdtNode* root) {
    if (!root || root->is_null_node()) return;

    root->set_node_flag(SLOT_FLAG_IN_REVOKE);

    while (CdtNode* curr = root->cdt_next_child) {
        while (curr->cdt_next_child != nullptr) {
            curr = curr->cdt_next_child;
        }
        CdtNode* p = curr->cdt_parent;
        p->cdt_next_child = curr->cdt_next_sibling;

        curr->cdt_parent       = nullptr;
        curr->cdt_next_sibling = nullptr;
        if (curr->has_node_flag(SLOT_FLAG_IN_REVOKE)) {
            curr->set_node_flag(SLOT_FLAG_PENDING_DELETE);
        } else {
            release_cdt_node(curr);
        }
    }

    root->clear_node_flag(SLOT_FLAG_IN_REVOKE);

    if (root->has_node_flag(SLOT_FLAG_PENDING_DELETE)) {
        root->clear_node_flag(SLOT_FLAG_PENDING_DELETE);
        cdt_remove_and_reparent(root);
    }
}

void cdt_revoke_children(CdtNode* root) {
    if (!root) return;

    bool was_in_revoke = root->has_node_flag(SLOT_FLAG_IN_REVOKE);
    root->set_node_flag(SLOT_FLAG_IN_REVOKE);

    while (CdtNode* curr = root->cdt_next_child) {
        while (curr->cdt_next_child != nullptr) {
            curr = curr->cdt_next_child;
        }
        CdtNode* p = curr->cdt_parent;
        p->cdt_next_child = curr->cdt_next_sibling;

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
    }
}

} // namespace oz
