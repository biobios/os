#pragma once

#include "core/Capability.hpp"
#include "core/Channel.hpp"

namespace oz {

// 同一カーネルオブジェクト判定（スロット同一性、物理アドレス、KernelObject ポインタの一致検証）
inline bool is_same_kernel_object(const Capability* a, const Capability* b) {
    if (!a || !b || a->is_null() || b->is_null()) return false;
    if (a == b) return true; // 同一スロット
    if (a->type() != b->type()) return false;

    switch (a->type()) {
        case CapType::Frame: {
            auto fa = TypedCap<FrameData>::from(a);
            auto fb = TypedCap<FrameData>::from(b);
            return fa && fb && (fa->phys_base == fb->phys_base) &&
                   (fa->page_count == fb->page_count) &&
                   (fa->frame_flags == fb->frame_flags);
        }
        case CapType::IOPort: {
            auto ia = TypedCap<IOPortData>::from(a);
            auto ib = TypedCap<IOPortData>::from(b);
            return ia && ib && (ia->base_port == ib->base_port) && (ia->port_count == ib->port_count);
        }
        default:
            // KernelObject 参照型（Ram, ObjectSlab, TCB, PageTable, Channel, Notification, CNode 等）
            if (a->has_slot_flag(SLOT_FLAG_HAS_KERNEL_OBJECT)) {
                return a->object() != nullptr && (a->object() == b->object());
            }
            return false;
    }
}

inline bool cap_derive_slot(
    Capability* receiver,
    Capability* arg1_cap,
    Capability* dest_slot,
    CapRights requested_rights,
    std::uint64_t badge = 0,
    bool is_reply = false
) {
    // =========================================================================
    // フェーズ 1: 事前検証（Pre-condition Check）- スロット変更前に全条件を検査
    // =========================================================================

    // 1. 基本ポインタ妥当性検査
    if (!receiver || receiver->is_null()) return false;
    if (!arg1_cap || arg1_cap->is_null()) return false;
    if (!dest_slot || !dest_slot->is_null()) return false;
    if (receiver->type() == CapType::Placeholder || arg1_cap->type() == CapType::Placeholder) {
        return false;
    }

    // 2. Lifecycle 検証: arg1_cap は複製権限（DUPLICATE）を保持しているか
    if (!arg1_cap->rights().has(SlotRights::DUPLICATE)) {
        return false;
    }

    // 5. 基本安全性検証および認可検証
    CapRights final_rights = requested_rights;

    if (is_same_kernel_object(receiver, arg1_cap)) {
        // [パターン B: 同一カーネルオブジェクト間の派生（Authority と Lifecycle の分離）]
        // 要求権限は親 Cap の部分集合でなければならない（単調減少・昇格禁止）
        if (!requested_rights.is_subset_of(arg1_cap->rights())) {
            return false;
        }
        // receiver (Authority): 権限認可元スロット
        // 要求権限は receiver の権限範囲内でなければならない
        if (!requested_rights.is_subset_of(receiver->rights())) {
            return false;
        }
    } else if (receiver->type() == CapType::CNode) {
        // [パターン A: CNode レシーバー]
        // CNode 自身のスロット挿入権限を検証
        if (!receiver->rights().has_object(ObjectRights::CNode::INSERT)) {
            return false;
        }
        // スロット権限および通信権限の単調減少（昇格禁止）を検証
        bool slot_ok = (static_cast<std::uint8_t>(requested_rights.slot) & ~static_cast<std::uint8_t>(arg1_cap->rights().slot)) == 0;
        bool comm_ok = (static_cast<std::uint8_t>(requested_rights.comm) & ~static_cast<std::uint8_t>(arg1_cap->rights().comm)) == 0;
        if (!slot_ok || !comm_ok) {
            return false;
        }
        // CNode は ObjectRights を不透明（Opaque）として扱い、親 Cap の型固有権限をそのまま透過継承する
        final_rights = CapRights(requested_rights.slot, requested_rights.comm, arg1_cap->rights().object);
    } else if (receiver->type() == CapType::SendEndpoint || receiver->type() == CapType::RecvEndpoint) {
        // [パターン C: IPC 委譲派生（カーネル内部呼び出し）]
        if (!requested_rights.is_subset_of(arg1_cap->rights())) {
            return false;
        }
        // エンドポイントおよび委譲対象 Cap の双方に GRANT 権限（Reply 時は GRANT_REPLY も可）が必要
        bool ep_grant_ok = receiver->rights().has(CommRights::GRANT) ||
                           (is_reply && receiver->rights().has(CommRights::GRANT_REPLY));
        bool cap_grant_ok = arg1_cap->rights().has(CommRights::GRANT) ||
                            (is_reply && arg1_cap->rights().has(CommRights::GRANT_REPLY));
        if (!ep_grant_ok || !cap_grant_ok) {
            return false;
        }
    } else {
        return false;
    }

    // 7. バッジ操作事前検証（スロット書き込み前に検証し、途中失敗によるスロット破損を防止）
    if (badge != 0) {
        if (arg1_cap->type() == CapType::SendEndpoint) {
            auto ep = TypedCap<SendEndpointData>::from(arg1_cap);
            if (!ep || ep->badge != 0) return false; // 親がすでにバッジ付きなら新規バッジ付与禁止
        } else if (arg1_cap->type() == CapType::Notification) {
            auto notif = TypedCap<NotificationData>::from(arg1_cap);
            if (!notif || notif->badge != 0) return false;
        } else {
            // バッジ非対応型（Frame, TCB 等）へのバッジ付与要求は不正
            return false;
        }
    }

    // =========================================================================
    // フェーズ 2: スロット実体生成・設定（以降は失敗しないことが保証される）
    // =========================================================================

    // 8. 生データおよび基本フラグの複製
    __builtin_memcpy(dest_slot->data, arg1_cap->data, sizeof(dest_slot->data));
    dest_slot->flags = arg1_cap->flags;
    dest_slot->set_rights(final_rights);

    // 9. TypedCap を用いた型安全なバッジ設定
    if (badge != 0) {
        if (auto ep = TypedCap<SendEndpointData>::from(dest_slot)) {
            ep->badge = badge;
        } else if (auto notif = TypedCap<NotificationData>::from(dest_slot)) {
            notif->badge = badge;
        }
    }

    // 10. KernelObject 参照カウント加算
    if (dest_slot->has_slot_flag(SLOT_FLAG_HAS_KERNEL_OBJECT)) {
        if (KernelObject* obj = dest_slot->object()) {
            obj->add_ref();
        }
    }
    if (dest_slot->type() == CapType::RecvEndpoint) {
        if (auto ep_cap = TypedCap<RecvEndpointData>::from(dest_slot)) {
            if (ep_cap->endpoint) ep_cap->endpoint->on_recv_cap_created();
        }
    } else if (dest_slot->type() == CapType::SendEndpoint) {
        if (auto ep_cap = TypedCap<SendEndpointData>::from(dest_slot)) {
            if (ep_cap->endpoint) ep_cap->endpoint->on_send_cap_created();
        }
    } else if (dest_slot->type() == CapType::IRQHandler) {
        on_irq_handler_cap_created(dest_slot);
    }

    // 11. CDT 派生ツリーへ挿入（親ノードは arg1_cap）
    cdt_insert_child(arg1_cap, dest_slot);

    return true;
}

inline bool cap_copy_slot(Capability* dest_slot, Capability* src_slot, CapRights requested_rights, std::uint64_t badge = 0, bool set_badge_flag = false) {
    if (!src_slot || src_slot->type() == CapType::Placeholder) return false;
    if (requested_rights == CapRights::ALL) {
        requested_rights = src_slot->rights();
    }
    return cap_derive_slot(src_slot, src_slot, dest_slot, requested_rights, set_badge_flag ? badge : 0);
}

inline bool is_descendant_of(const CdtNode* node, const CdtNode* ancestor) {
    if (!node || !ancestor) return false;
    const CdtNode* cur = node;
    while (cur != nullptr) {
        if (cur == ancestor) return true;
        cur = cur->cdt_parent;
    }
    return false;
}

// 事前権限検証済みの IPC 転送用内部派生ヘルパー（receiver チェック不要）
inline bool cap_ipc_derive_slot(Capability* src_slot, Capability* dest_slot) {
    if (!src_slot || src_slot->is_null()) return false;
    if (!dest_slot || !dest_slot->is_null()) return false;
    if (src_slot->type() == CapType::Placeholder) return false;

    __builtin_memcpy(dest_slot->data, src_slot->data, sizeof(dest_slot->data));
    dest_slot->flags = src_slot->flags;
    dest_slot->clear_slot_flag(SLOT_FLAG_IN_REVOKE | SLOT_FLAG_PENDING_DELETE);

    if (dest_slot->has_slot_flag(SLOT_FLAG_HAS_KERNEL_OBJECT)) {
        if (KernelObject* obj = dest_slot->object()) {
            obj->add_ref();
        }
    }
    if (dest_slot->type() == CapType::RecvEndpoint) {
        if (auto ep_cap = TypedCap<RecvEndpointData>::from(dest_slot)) {
            if (ep_cap->endpoint) ep_cap->endpoint->on_recv_cap_created();
        }
    } else if (dest_slot->type() == CapType::SendEndpoint) {
        if (auto ep_cap = TypedCap<SendEndpointData>::from(dest_slot)) {
            if (ep_cap->endpoint) ep_cap->endpoint->on_send_cap_created();
        }
    } else if (dest_slot->type() == CapType::IRQHandler) {
        on_irq_handler_cap_created(dest_slot);
    }

    cdt_insert_child(src_slot, dest_slot);
    return true;
}

inline bool is_valid_channel_pair(ChannelMode m0, ChannelMode m1) {
    if (static_cast<std::uint8_t>(m0) > 2 || static_cast<std::uint8_t>(m1) > 2) return false;
    if (m0 == ChannelMode::RECV_NONBLOCK && m1 == ChannelMode::RECV_NONBLOCK) return false;
    if (m0 == ChannelMode::CALL_NONBLOCK && m1 == ChannelMode::CALL_NONBLOCK) return false;
    return true;
}

} // namespace oz
