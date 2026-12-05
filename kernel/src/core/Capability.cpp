#include "core/Capability.hpp"
#include "core/PageTableObject.hpp"
#include "core/IRQHandler.hpp"
#include "core/Channel.hpp"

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

void Capability::release_and_clear() {
    if (is_null()) return;

    if (has_slot_flag(SLOT_FLAG_IS_MAPPED)) {
        unmap_capability_slot(this);
    } else if (type() == CapType::Frame && has_slot_flag(SLOT_FLAG_PT_BACKING)) {
        if (auto frame = TypedCap<FrameData>::from(this)) {
            if (frame->parent_pt) {
                frame->parent_pt->detach_backing_frame();
            }
        }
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

void cdt_insert_child(Capability* parent, Capability* child) {
    if (!parent || !child) return;
    child->cdt_parent       = parent;
    child->cdt_next_child   = nullptr;
    child->cdt_next_sibling = parent->cdt_next_child;
    parent->cdt_next_child  = child;
}

bool cdt_move_slot(Capability* dest, Capability* src) {
    if (!dest || !src || dest == src || !dest->is_null() || src->is_null()) {
        return false;
    }

    __builtin_memcpy(dest->data, src->data, sizeof(dest->data));
    dest->flags            = src->flags;
    dest->cdt_parent       = src->cdt_parent;
    dest->cdt_next_child   = src->cdt_next_child;
    dest->cdt_next_sibling = src->cdt_next_sibling;

    if (Capability* parent = dest->cdt_parent) {
        if (parent->cdt_next_child == src) {
            parent->cdt_next_child = dest;
        } else {
            Capability* prev = parent->cdt_next_child;
            while (prev && prev->cdt_next_sibling != src) {
                prev = prev->cdt_next_sibling;
            }
            if (prev) {
                prev->cdt_next_sibling = dest;
            }
        }
    }

    for (Capability* c = dest->cdt_next_child; c != nullptr; c = c->cdt_next_sibling) {
        c->cdt_parent = dest;
    }

    relocate_pagetable_links_on_move(dest, src);

    src->clear_without_release();
    return true;
}

void cdt_remove_and_reparent(Capability* target) {
    if (!target || target->is_null()) return;

    if (target->has_slot_flag(SLOT_FLAG_IN_REVOKE)) {
        target->set_slot_flag(SLOT_FLAG_PENDING_DELETE);
        return;
    }

    if (target->type() == CapType::UntypedMemory && target->cdt_next_child != nullptr) {
        cdt_revoke_subtree(target);
        if (target->is_null()) return;
    }

    Capability* parent = target->cdt_parent;
    Capability* first_child = target->cdt_next_child;
    Capability* last_child = nullptr;
    for (Capability* c = first_child; c != nullptr; c = c->cdt_next_sibling) {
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
            Capability* prev = parent->cdt_next_child;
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
    target->release_and_clear();

    if (parent && parent->type() == CapType::UntypedMemory && parent->cdt_next_child == nullptr) {
        if (auto ut = TypedCap<UntypedData>::from(parent)) {
            ut->watermark = 0;
        }
    }
}

void cdt_revoke_subtree(Capability* root) {
    if (!root || root->is_null()) return;

    root->set_slot_flag(SLOT_FLAG_IN_REVOKE);

    while (Capability* curr = root->cdt_next_child) {
        while (curr->cdt_next_child != nullptr) {
            curr = curr->cdt_next_child;
        }
        Capability* p = curr->cdt_parent;
        p->cdt_next_child = curr->cdt_next_sibling;

        curr->cdt_parent       = nullptr;
        curr->cdt_next_sibling = nullptr;
        if (curr->has_slot_flag(SLOT_FLAG_IN_REVOKE)) {
            curr->set_slot_flag(SLOT_FLAG_PENDING_DELETE);
        } else {
            curr->release_and_clear();
        }
    }

    if (root->type() == CapType::UntypedMemory) {
        if (auto ut = TypedCap<UntypedData>::from(root)) {
            ut->watermark = 0;
        }
    }

    root->clear_slot_flag(SLOT_FLAG_IN_REVOKE);

    if (root->has_slot_flag(SLOT_FLAG_PENDING_DELETE)) {
        root->clear_slot_flag(SLOT_FLAG_PENDING_DELETE);
        cdt_remove_and_reparent(root);
    }
}

void cdt_revoke_children(Capability* root) {
    if (!root) return;

    bool was_in_revoke = root->has_slot_flag(SLOT_FLAG_IN_REVOKE);
    root->set_slot_flag(SLOT_FLAG_IN_REVOKE);

    while (Capability* curr = root->cdt_next_child) {
        while (curr->cdt_next_child != nullptr) {
            curr = curr->cdt_next_child;
        }
        Capability* p = curr->cdt_parent;
        p->cdt_next_child = curr->cdt_next_sibling;

        curr->cdt_parent       = nullptr;
        curr->cdt_next_sibling = nullptr;
        if (curr->has_slot_flag(SLOT_FLAG_IN_REVOKE)) {
            curr->set_slot_flag(SLOT_FLAG_PENDING_DELETE);
        } else {
            curr->release_and_clear();
        }
    }

    if (!was_in_revoke) {
        root->clear_slot_flag(SLOT_FLAG_IN_REVOKE);
    }
}

} // namespace oz
