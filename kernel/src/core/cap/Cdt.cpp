#include "core/cap/Cdt.hpp"
#include "core/cap/Capability.hpp"

namespace oz {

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
