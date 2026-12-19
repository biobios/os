#pragma once

#include "core/Capability.hpp"
#include "core/Endpoint.hpp"
#include <oz/ErrorCodes.hpp>
#include <memory>

namespace oz {

struct NotifBindingValidation {
    Notification* notification{nullptr};
    std::uint64_t effective_badge{0};
    int           error{0};
};

// notif_slot != nullptr 時の共通検証（型・WRITE 権限・有効ポインタ・badge 解決・badge != 0）
[[nodiscard]] inline NotifBindingValidation validate_notification_binding(
    Capability* notif_slot, std::uint64_t user_badge, bool require_one_hot = false) {
    if (!notif_slot) return {nullptr, 0, 0};
    if (notif_slot->is_null()) return {nullptr, 0, SYS_ERR_INVALID};
    if (notif_slot->type() != CapType::Notification) return {nullptr, 0, SYS_ERR_INVALID_TYPE};
    if (!notif_slot->rights().has_object(ObjectRights::Notification::WRITE)) {
        return {nullptr, 0, SYS_ERR_PERM};
    }
    auto notif_cap = TypedCap<NotificationData>::from(notif_slot);
    if (!notif_cap || !notif_cap->notification) return {nullptr, 0, SYS_ERR_INVALID};

    std::uint64_t badge = (notif_cap->badge != 0) ? notif_cap->badge : user_badge;
    if (badge == 0) return {nullptr, 0, SYS_ERR_INVALID};
    if (require_one_hot && (badge & (badge - 1)) != 0) return {nullptr, 0, SYS_ERR_INVALID};
    return {notif_cap->notification, badge, 0};
}

void acquire_slot_references(Capability* slot);
inline void copy_cap_data(Capability* dest_slot, const Capability* src_slot);

// 同一カーネルオブジェクト判定（スロット同一性、物理アドレス、型別ポインタの一致検証）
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
                   (fa->frame_flags == fb->frame_flags) &&
                   (fa->owner_device == fb->owner_device);
        }
        case CapType::IOPort: {
            auto ia = TypedCap<IOPortData>::from(a);
            auto ib = TypedCap<IOPortData>::from(b);
            return ia && ib && (ia->base_port == ib->base_port) && (ia->port_count == ib->port_count);
        }
        case CapType::IRQHandler: {
            auto ia = TypedCap<IRQHandlerData>::from(a);
            auto ib = TypedCap<IRQHandlerData>::from(b);
            return ia && ib && (ia->vector == ib->vector) && (ia->handler == ib->handler);
        }
        case CapType::Ram: {
            auto ra = TypedCap<RamData>::from(a);
            auto rb = TypedCap<RamData>::from(b);
            return ra && rb && ra->ram != nullptr && ra->ram == rb->ram;
        }
        case CapType::PageTable:
        case CapType::VSpace: {
            auto pa = TypedCap<PageTableData>::from(a);
            auto pb = TypedCap<PageTableData>::from(b);
            return pa && pb && pa->self_pt != nullptr && pa->self_pt == pb->self_pt;
        }
        case CapType::IOPageTable: {
            auto ia = TypedCap<IOPageTableData>::from(a);
            auto ib = TypedCap<IOPageTableData>::from(b);
            return ia && ib && ia->table != nullptr && ia->table == ib->table;
        }
        case CapType::RecvEndpoint: {
            auto ea = TypedCap<RecvEndpointData>::from(a);
            auto eb = TypedCap<RecvEndpointData>::from(b);
            return ea && eb && ea->endpoint != nullptr && ea->endpoint == eb->endpoint;
        }
        case CapType::SendEndpoint: {
            auto ea = TypedCap<SendEndpointData>::from(a);
            auto eb = TypedCap<SendEndpointData>::from(b);
            return ea && eb && ea->endpoint != nullptr && ea->endpoint == eb->endpoint;
        }
        case CapType::Notification: {
            auto na = TypedCap<NotificationData>::from(a);
            auto nb = TypedCap<NotificationData>::from(b);
            return na && nb && na->notification != nullptr && na->notification == nb->notification;
        }
        case CapType::Baton: {
            auto ba = TypedCap<BatonData>::from(a);
            auto bb = TypedCap<BatonData>::from(b);
            return ba && bb && ba->baton != nullptr && ba->baton == bb->baton;
        }
        case CapType::TCB: {
            auto ta = TypedCap<TcbData>::from(a);
            auto tb = TypedCap<TcbData>::from(b);
            return ta && tb && ta->tcb != nullptr && ta->tcb == tb->tcb;
        }
        case CapType::CNode: {
            auto ca = TypedCap<CNodeData>::from(a);
            auto cb = TypedCap<CNodeData>::from(b);
            return ca && cb && ca->cnode != nullptr && ca->cnode == cb->cnode;
        }
        case CapType::DeviceControl:
            return true;
        case CapType::IommuGroup: {
            auto ga = TypedCap<IommuGroupData>::from(a);
            auto gb = TypedCap<IommuGroupData>::from(b);
            return ga && gb && ga->group != nullptr && ga->group == gb->group;
        }
        case CapType::Device: {
            auto da = TypedCap<DeviceData>::from(a);
            auto db = TypedCap<DeviceData>::from(b);
            return da && db && da->device != nullptr && da->device == db->device;
        }
        case CapType::Null:
        case CapType::Placeholder:
            return false;
        case CapType::PtShadow:
        case CapType::RamRoot:
        case CapType::IoPtShadow:
            kernel_panic("is_same_kernel_object: internal CDT node reached Capability comparison");
    }
    return false;
}

[[nodiscard]] inline bool cap_derive_slot(
    Capability* receiver,
    Capability* arg1_cap,
    Capability* dest_slot,
    CapRights requested_rights,
    std::uint64_t badge = 0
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
    if (arg1_cap->type() == CapType::SendEndpoint) {
        requested_rights.object = 0;
    }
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
        auto recv_cnode = TypedCap<CNodeData>::from(receiver);
        if (!recv_cnode || !recv_cnode.has_right(ObjectRights::CNode::INSERT)) {
            return false;
        }
        // スロット権限および通信権限の単調減少（昇格禁止）を検証
        bool slot_ok = (static_cast<std::uint8_t>(requested_rights.slot) & ~static_cast<std::uint8_t>(arg1_cap->rights().slot)) == 0;
        bool comm_ok = (static_cast<std::uint8_t>(requested_rights.comm) & ~static_cast<std::uint8_t>(arg1_cap->rights().comm)) == 0;
        if (!slot_ok || !comm_ok) {
            return false;
        }
        // CNode は ObjectRights を不透明（Opaque）として扱い、親 Cap の型固有権限をそのまま透過継承する
        final_rights = CapRights::from_parts(requested_rights.slot, requested_rights.comm, arg1_cap->rights().object);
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

    // 8. 型安全データ構築および基本ヘッダの複製（内部フラグやバインディング種別は引き継がない）
    copy_cap_data(dest_slot, arg1_cap);
    dest_slot->init_header(arg1_cap->type(), final_rights);

    // 9. TypedCap を用いた型安全なバッジ設定
    if (badge != 0) {
        if (auto ep = TypedCap<SendEndpointData>::from(dest_slot)) {
            ep->badge = badge;
        } else if (auto notif = TypedCap<NotificationData>::from(dest_slot)) {
            notif->badge = badge;
        }
    }

    // 10. カーネルオブジェクト参照カウント加算
    acquire_slot_references(dest_slot);

    // 11. CDT 派生ツリーへ挿入（親ノードは arg1_cap）
    cdt_insert_child(arg1_cap, dest_slot);

    return true;
}

[[nodiscard]] inline bool cap_copy_slot(Capability* dest_slot, Capability* src_slot, CapRights requested_rights, std::uint64_t badge = 0, bool set_badge_flag = false) {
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
        cur = cur->parent();
    }
    return false;
}

inline void copy_cap_data(Capability* dest_slot, const Capability* src_slot) {
    if (!dest_slot || !src_slot) return;
    switch (src_slot->type()) {
        case CapType::Frame:
            if (auto s = TypedCap<FrameData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<FrameData*>(dest_slot->data), *s);
            }
            break;
        case CapType::PageTable:
        case CapType::VSpace:
            if (auto s = TypedCap<PageTableData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<PageTableData*>(dest_slot->data), *s);
            }
            break;
        case CapType::IOPageTable:
            if (auto s = TypedCap<IOPageTableData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<IOPageTableData*>(dest_slot->data), *s);
            }
            break;
        case CapType::Ram:
            if (auto s = TypedCap<RamData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<RamData*>(dest_slot->data), *s);
            }
            break;
        case CapType::IOPort:
            if (auto s = TypedCap<IOPortData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<IOPortData*>(dest_slot->data), *s);
            }
            break;
        case CapType::IRQHandler:
            if (auto s = TypedCap<IRQHandlerData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<IRQHandlerData*>(dest_slot->data), *s);
            }
            break;
        case CapType::CNode:
            if (auto s = TypedCap<CNodeData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<CNodeData*>(dest_slot->data), *s);
            }
            break;
        case CapType::TCB:
            if (auto s = TypedCap<TcbData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<TcbData*>(dest_slot->data), *s);
            }
            break;
        case CapType::RecvEndpoint:
            if (auto s = TypedCap<RecvEndpointData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<RecvEndpointData*>(dest_slot->data), *s);
            }
            break;
        case CapType::SendEndpoint:
            if (auto s = TypedCap<SendEndpointData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<SendEndpointData*>(dest_slot->data), *s);
            }
            break;
        case CapType::Notification:
            if (auto s = TypedCap<NotificationData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<NotificationData*>(dest_slot->data), *s);
            }
            break;
        case CapType::Baton:
            if (auto s = TypedCap<BatonData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<BatonData*>(dest_slot->data), *s);
            }
            break;
        case CapType::Placeholder:
            if (auto s = TypedCap<PlaceholderData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<PlaceholderData*>(dest_slot->data), *s);
            }
            break;
        case CapType::DeviceControl:
            if (auto s = TypedCap<DeviceControlData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<DeviceControlData*>(dest_slot->data), *s);
            }
            break;
        case CapType::IommuGroup:
            if (auto s = TypedCap<IommuGroupData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<IommuGroupData*>(dest_slot->data), *s);
            }
            break;
        case CapType::Device:
            if (auto s = TypedCap<DeviceData>::from(src_slot)) {
                std::construct_at(reinterpret_cast<DeviceData*>(dest_slot->data), *s);
            }
            break;
        case CapType::Null:
            break;
        case CapType::PtShadow:
        case CapType::RamRoot:
        case CapType::IoPtShadow:
            kernel_panic("copy_cap_data: internal CDT node reached Capability copy");
    }
}

// 事前権限検証済みの IPC 転送用内部派生ヘルパー（receiver チェック不要）
[[nodiscard]] inline bool cap_ipc_derive_slot(Capability* src_slot, Capability* dest_slot) {
    if (!src_slot || src_slot->is_null()) return false;
    if (!dest_slot || !dest_slot->is_null()) return false;
    if (src_slot->type() == CapType::Placeholder) return false;

    copy_cap_data(dest_slot, src_slot);
    dest_slot->init_header(src_slot->type(), src_slot->rights());

    acquire_slot_references(dest_slot);

    cdt_insert_child(src_slot, dest_slot);
    return true;
}

// 一時ピン留め・退避用のスタック Capability 派生ヘルパ（DUPLICATE 権限不要、BindingSlotKind 非継承）
inline bool cap_derive_temp(Capability* src_slot, Capability* dest_slot) {
    return cap_ipc_derive_slot(src_slot, dest_slot);
}

// 内部バインディング CSlot への CDT 参加バインドヘルパ
// 親 Cap の SlotRights::DUPLICATE は不要。末尾 8B (data[24..31]) に所有者ポインタを保持する。
template <BindingSlotKind K>
[[nodiscard]] inline bool cap_bind_slot(
    Capability* dest_slot,
    Capability* src_slot,
    typename BindingTraits<K>::Owner* owner
) {
    static_assert(K != BindingSlotKind::None, "BindingSlotKind::None cannot be bound");
    using Traits  = BindingTraits<K>;
    using CapData = typename Traits::CapData;
    static_assert(__builtin_offsetof(CapData, binding_owner) == 24,
                  "CapData::binding_owner must reside at byte offset 24");

    if (!dest_slot || !dest_slot->is_null() || !src_slot || src_slot->is_null() || !owner) {
        return false;
    }
    const CapType target_type = src_slot->type();
    if (!Traits::matches_type(target_type)) {
        return false;
    }

    copy_cap_data(dest_slot, src_slot);
    dest_slot->init_header(target_type, CapRights::NONE);
    dest_slot->set_binding_kind(K);

    auto typed = TypedCap<CapData>::from(dest_slot);
    if (!typed) {
        dest_slot->clear_without_release();
        return false;
    }
    typed->binding_owner = owner;

    acquire_slot_references(dest_slot);
    cdt_insert_child(src_slot, dest_slot);
    return true;
}

// Notification 系バインディング専用: badge 上書き付きオーバーロード
template <BindingSlotKind K>
    requires (requires { BindingTraits<K>::allow_badge_override; } &&
              BindingTraits<K>::allow_badge_override)
[[nodiscard]] inline bool cap_bind_slot(
    Capability* dest_slot,
    Capability* src_slot,
    typename BindingTraits<K>::Owner* owner,
    std::uint64_t badge_override
) {
    static_assert(K != BindingSlotKind::None, "BindingSlotKind::None cannot be bound");
    using Traits  = BindingTraits<K>;
    using CapData = typename Traits::CapData;
    static_assert(std::is_same_v<CapData, NotificationData>,
                  "badge_override is only supported for NotificationData bindings");
    static_assert(__builtin_offsetof(CapData, binding_owner) == 24,
                  "CapData::binding_owner must reside at byte offset 24");

    if (!dest_slot || !dest_slot->is_null() || !src_slot || src_slot->is_null() || !owner) {
        return false;
    }
    const CapType target_type = src_slot->type();
    if (!Traits::matches_type(target_type)) {
        return false;
    }

    copy_cap_data(dest_slot, src_slot);
    dest_slot->init_header(target_type, CapRights::NONE);
    dest_slot->set_binding_kind(K);

    auto typed = TypedCap<NotificationData>::from(dest_slot);
    if (!typed) {
        dest_slot->clear_without_release();
        return false;
    }
    if (typed->badge == 0) {
        typed->badge = badge_override;
    }
    typed->binding_owner = owner;

    acquire_slot_references(dest_slot);
    cdt_insert_child(src_slot, dest_slot);
    return true;
}

} // namespace oz
