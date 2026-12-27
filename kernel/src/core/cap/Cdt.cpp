#include "core/cap/Cdt.hpp"
#include "core/sched/CpuLocal.hpp"
#include "utils/Lockdep.hpp"

namespace oz {

// SMP classification (runtime-mutable, single-core BSP in Issue 0125):
// - g_revoke_root: move to per-CPU + pre-order revoke (Issue 0139).
// - dead_head / dead_tail / in_drain: migrated to CpuLocal::drain (Issue 0138).
static CdtRoot g_revoke_root{};

bool is_in_destruction_drain() {
    return get_cpu_local().drain.in_drain;
}

namespace {

inline CdtLink* first_child_of(CdtHeader* parent) {
    return parent->is_cdt_root()
        ? reinterpret_cast<CdtRoot*>(parent)->child_
        : reinterpret_cast<CdtNode*>(parent)->child_;
}

inline void set_first_child_of(CdtHeader* parent, CdtLink* child) {
    if (parent->is_cdt_root()) {
        reinterpret_cast<CdtRoot*>(parent)->child_ = child;
    } else {
        reinterpret_cast<CdtNode*>(parent)->child_ = child;
    }
}

void validate_node_factory_type(CapType t) {
    if (t == CapType::Null || t == CapType::CdtRoot ||
        t == CapType::PtTableShadow || t == CapType::PtFrameShadow || t == CapType::IoPtShadow) {
        kernel_panic("CdtNode: invalid CapType for node factory");
    }
}

void enqueue_dead_object(ObjectHeader* obj) {
    if (!obj) return;
    PerCpuDrainState& drain = get_cpu_local().drain;
    obj->next_dead_ = nullptr;
    if (drain.dead_tail) {
        drain.dead_tail->next_dead_ = obj;
    } else {
        drain.dead_head = obj;
    }
    drain.dead_tail = obj;
}

ObjectHeader* pop_dead_object() {
    PerCpuDrainState& drain = get_cpu_local().drain;
    ObjectHeader* obj = drain.dead_head;
    if (!obj) return nullptr;
    drain.dead_head = obj->next_dead_;
    if (!drain.dead_head) {
        drain.dead_tail = nullptr;
    }
    obj->next_dead_ = nullptr;
    return obj;
}

void release_cdt_node_nonrecursive(CdtLink* node) {
    if (!node) return;
    switch (node->type()) {
        case CapType::PtTableShadow:
            pt_table_shadow_release(node);
            return;
        case CapType::PtFrameShadow:
            pt_frame_shadow_release(node);
            return;
        case CapType::IoPtShadow:
            io_pt_shadow_release(node);
            return;
        case CapType::RamRoot:
            detail::CdtAccess::clear_fields(reinterpret_cast<CdtNode*>(node));
            return;
        case CapType::CdtRoot:
            kernel_panic("release_cdt_node_nonrecursive: CdtRoot cannot be released");
        case CapType::Null:
            return;
        case CapType::Ram:
        case CapType::IOPort:
        case CapType::IRQHandler:
        case CapType::Frame:
        case CapType::PageTable:
        case CapType::RecvEndpoint:
        case CapType::SendEndpoint:
        case CapType::RecvNotification:
        case CapType::SchedNode:
        case CapType::TCB:
        case CapType::VSpace:
        case CapType::CNode:
        case CapType::Placeholder:
        case CapType::IOPageTable:
        case CapType::DeviceControl:
        case CapType::IommuGroup:
        case CapType::Device:
        case CapType::SendNotification:
        case CapType::BoundThreadVSpace:
        case CapType::BoundThreadFaultEp:
        case CapType::BoundThreadOwnSched:
        case CapType::BoundSchedCallee:
        case CapType::BoundSchedCaller:
        case CapType::BoundSchedTcb:
        case CapType::BoundIommuGroupIoas:
        case CapType::BoundDeviceIrq:
        case CapType::BoundIrqSched:
        case CapType::BoundSendWaiter:
        case CapType::BoundRecvWaiter:
        case CapType::BoundNotifWaiter:
            release_cap_slot_node(reinterpret_cast<CdtNode*>(node));
            return;
    }
}

void drain_destruction_loop() {
    PerCpuDrainState& drain = get_cpu_local().drain;
    while (g_revoke_root.first_child() != nullptr || drain.dead_head != nullptr) {
        // 優先順位 A: g_revoke_root 配下の葉ノードを 1 つ取り出して解放
        if (CdtLink* curr = g_revoke_root.first_child()) {
            while (!curr->is_shadow_node()) {
                auto* node = reinterpret_cast<CdtNode*>(curr);
                if (node->first_child() == nullptr) {
                    break;
                }
                curr = node->first_child();
            }
            CdtHeader* p = curr->prev_as_parent();
            if (!p) {
                kernel_panic("drain_destruction_loop: expected parent link on head node");
            }
            CdtLink* next = curr->next_sibling();
            set_first_child_of(p, next);
            if (next) {
                next->set_prev_parent(p);
            }
            curr->clear_prev();
            curr->set_next_sibling(nullptr);
            release_cdt_node_nonrecursive(curr);
            continue;
        }

        // 優先順位 B: 破棄キューから 1 オブジェクトを取り出してデストラクタ実行
        ObjectHeader* obj = pop_dead_object();
        destroy_dead_object(obj);
    }
}

void drain_destruction() {
    PerCpuDrainState& drain = get_cpu_local().drain;
    if (drain.in_drain) return;
    ASSERT_NO_LOCKS_HELD();
    drain.in_drain = true;
    drain_destruction_loop();
    drain.in_drain = false;
}

void unlink_and_reparent_cdt_node(CdtLink* target) {
    CdtLink* first_child = target->is_shadow_node()
        ? nullptr
        : reinterpret_cast<CdtNode*>(target)->first_child();
    CdtLink* next = target->next_sibling();

    if (!target->is_linked()) {
        for (CdtLink* c = first_child; c != nullptr; ) {
            CdtLink* c_next = c->next_sibling();
            c->clear_prev();
            c->set_next_sibling(nullptr);
            c = c_next;
        }
    } else if (first_child == nullptr) {
        // O(1) leaf unlink
        if (target->prev_is_parent()) {
            CdtHeader* p = target->prev_as_parent();
            if (!p || first_child_of(p) != target) {
                kernel_panic("unlink_and_reparent_cdt_node: target is not parent's first child");
            }
            set_first_child_of(p, next);
        } else {
            CdtLink* prev = target->prev_as_sibling();
            if (!prev || prev->next_sibling() != target) {
                kernel_panic("unlink_and_reparent_cdt_node: broken prev sibling link");
            }
            prev->set_next_sibling(next);
        }
        if (next) {
            next->set_raw_prev_tagged(target->raw_prev_tagged());
        }
    } else {
        // Linked interior node: promote child list into target's position
        if (target->prev_is_parent()) {
            CdtHeader* p = target->prev_as_parent();
            if (!p || first_child_of(p) != target) {
                kernel_panic("unlink_and_reparent_cdt_node: target is not parent's first child");
            }
            set_first_child_of(p, first_child);
        } else {
            CdtLink* prev = target->prev_as_sibling();
            if (!prev || prev->next_sibling() != target) {
                kernel_panic("unlink_and_reparent_cdt_node: broken prev sibling link");
            }
            prev->set_next_sibling(first_child);
        }
        first_child->set_raw_prev_tagged(target->raw_prev_tagged());

        CdtLink* last_child = first_child;
        while (last_child->next_sibling() != nullptr) {
            last_child = last_child->next_sibling();
        }
        last_child->set_next_sibling(next);
        if (next) {
            next->set_prev_sibling(last_child);
        }
    }

    target->clear_prev();
    if (!target->is_shadow_node()) {
        reinterpret_cast<CdtNode*>(target)->set_first_child(nullptr);
    }
    target->set_next_sibling(nullptr);
}

} // namespace

namespace detail {

void cdt_insert_child(CdtHeader* parent, CdtLink* child) {
    if (!parent || !child) {
        kernel_panic("cdt_insert_child: null parent or child");
    }
    if (parent->is_null_node()) {
        kernel_panic("cdt_insert_child: parent is null node");
    }
    if (child->is_null_node()) {
        kernel_panic("cdt_insert_child: child is null node");
    }
    if (child->is_linked()) {
        kernel_panic("cdt_insert_child: already linked");
    }
    CdtLink* old_first = first_child_of(parent);
    child->set_prev_parent(parent);
    if (!child->is_shadow_node()) {
        reinterpret_cast<CdtNode*>(child)->set_first_child(nullptr);
    }
    child->set_next_sibling(old_first);
    if (old_first) {
        old_first->set_prev_sibling(child);
    }
    set_first_child_of(parent, child);
}

void cdt_remove_and_reparent(CdtLink* target) {
    if (!target) return;
    if (target->is_null_node()) {
        if (target->is_linked()) {
            kernel_panic("cdt_remove_and_reparent: null node is still linked");
        }
        return;
    }

    unlink_and_reparent_cdt_node(target);

    PerCpuDrainState& drain = get_cpu_local().drain;
    if (drain.in_drain) {
        release_cdt_node_nonrecursive(target);
        return;
    }

    ASSERT_NO_LOCKS_HELD();
    drain.in_drain = true;
    release_cdt_node_nonrecursive(target);
    drain_destruction_loop();
    drain.in_drain = false;
}

void cdt_revoke_children(CdtHeader* root) {
    if (!root) return;
    CdtLink* first = first_child_of(root);
    if (!first) return;

    // root の直接の子リスト全体を g_revoke_root 配下へ移譲 (splice)
    CdtLink* old_head = g_revoke_root.first_child();
    first->set_prev_parent(g_revoke_root.cdt_header());
    if (old_head != nullptr) {
        CdtLink* last = first;
        while (last->next_sibling() != nullptr) {
            last = last->next_sibling();
        }
        last->set_next_sibling(old_head);
        old_head->set_prev_sibling(last);
    }
    g_revoke_root.set_first_child(first);
    set_first_child_of(root, nullptr);

    if (!get_cpu_local().drain.in_drain) {
        drain_destruction();
    }
}

} // namespace detail

void release_dead_object(ObjectHeader* obj) {
    if (!obj) return;
    enqueue_dead_object(obj);
    if (!get_cpu_local().drain.in_drain) {
        drain_destruction();
    }
}

void CdtLink::move_link_from(CdtLink& other) noexcept {
    if (this == &other) return;
    if (other.is_null_node() && !other.is_linked()) {
        clear_fields();
        return;
    }
    if (other.prev_is_parent()) {
        CdtHeader* p = other.prev_as_parent();
        if (!p || first_child_of(p) != &other) {
            kernel_panic("CdtLink::move_link_from: source is not parent's first child");
        }
        set_first_child_of(p, this);
    } else if (other.prev_is_sibling()) {
        CdtLink* prev = other.prev_as_sibling();
        if (!prev || prev->next_sibling() != &other) {
            kernel_panic("CdtLink::move_link_from: broken prev sibling link");
        }
        prev->set_next_sibling(this);
    }
    if (CdtLink* next = other.next_sibling_) {
        if (!next->prev_is_sibling() || next->prev_as_sibling() != &other) {
            kernel_panic("CdtLink::move_link_from: broken next sibling prev link");
        }
        next->set_prev_sibling(this);
    }
    header_.copy_metadata_from(other.header_);
    prev_tagged_ = other.prev_tagged_;
    next_sibling_ = other.next_sibling_;
    other.clear_fields();
}

CdtNode::CdtNode(CdtNode&& other) noexcept {
    move_node_from(other);
}

CdtNode& CdtNode::operator=(CdtNode&& other) noexcept {
    if (this == &other) return *this;
    if (!is_null_node() || is_linked()) {
        reset();
    }
    move_node_from(other);
    return *this;
}

void CdtNode::move_node_from(CdtNode& other) noexcept {
    if (other.is_null_node() && !other.is_linked() && other.child_ == nullptr) {
        clear_fields();
        return;
    }
    CdtHeader* old_hdr = other.cdt_header();
    link_.move_link_from(other.link_);
    child_ = other.child_;
    other.child_ = nullptr;
    if (child_) {
        if (!child_->prev_is_parent() || child_->prev_as_parent() != old_hdr) {
            kernel_panic("CdtNode::move_node_from: broken first child parent link");
        }
        child_->set_prev_parent(cdt_header());
    }
}

CdtNode CdtNode::create_rootless(CapType node_type, std::uint16_t aux_val) {
    return create_rootless(node_type, CapRights::NONE, aux_val);
}

CdtNode CdtNode::create_rootless(CapType node_type, CapRights rights, std::uint16_t aux_val) {
    validate_node_factory_type(node_type);
    CdtNode node{};
    node.link_.set_metadata(node_type, rights, aux_val);
    return node;
}

CdtNode CdtRoot::create_child_node(CapType node_type, std::uint16_t aux_val) {
    return create_child_node(node_type, CapRights::NONE, aux_val);
}

CdtNode CdtRoot::create_child_node(CapType node_type, CapRights rights, std::uint16_t aux_val) {
    validate_node_factory_type(node_type);
    CdtNode node{};
    node.link_.set_metadata(node_type, rights, aux_val);
    detail::cdt_insert_child(cdt_header(), node.cdt_link());
    return node;
}

void CdtRoot::revoke_children() {
    detail::cdt_revoke_children(cdt_header());
}

CdtNode CdtNode::create_child_node(CapType node_type, std::uint16_t aux_val) {
    return create_child_node(node_type, CapRights::NONE, aux_val);
}

CdtNode CdtNode::create_child_node(CapType node_type, CapRights rights, std::uint16_t aux_val) {
    validate_node_factory_type(node_type);
    CdtNode node{};
    node.link_.set_metadata(node_type, rights, aux_val);
    detail::cdt_insert_child(cdt_header(), node.cdt_link());
    return node;
}

void CdtNode::reset() {
    detail::cdt_remove_and_reparent(&link_);
}

void CdtNode::revoke_children() {
    if (is_null_node()) return;
    detail::cdt_revoke_children(cdt_header());
}

CdtNode CdtParentPtr::create_child_node(CapType node_type, std::uint16_t aux_val) const {
    return create_child_node(node_type, CapRights::NONE, aux_val);
}

CdtNode CdtParentPtr::create_child_node(CapType node_type, CapRights rights, std::uint16_t aux_val) const {
    if (!header) {
        kernel_panic("CdtParentPtr::create_child_node: null parent");
    }
    if (header->is_cdt_root()) {
        return reinterpret_cast<CdtRoot*>(header)->create_child_node(node_type, rights, aux_val);
    }
    return reinterpret_cast<CdtNode*>(header)->create_child_node(node_type, rights, aux_val);
}

} // namespace oz
