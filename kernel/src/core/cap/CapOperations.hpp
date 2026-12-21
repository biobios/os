#pragma once

#include "core/cap/BindingTraits.hpp"
#include <oz/ErrorCodes.hpp>

namespace oz {

struct NotifBindingValidation {
    Notification* notification{nullptr};
    NotifMask     effective_mask{};
    int           error{0};
};

// notif_slot != nullptr 時の共通検証（CapType::SendNotification・有効ポインタ・128-bit mask 解決・mask != 0）
[[nodiscard]] inline NotifBindingValidation validate_notification_binding(
    Capability* notif_slot, std::uint64_t user_mask_lo, std::uint64_t user_mask_hi = 0) {
    if (!notif_slot) return {nullptr, {}, 0};
    if (notif_slot->is_null()) return {nullptr, {}, SYS_ERR_INVALID};
    if (notif_slot->type() != CapType::SendNotification) return {nullptr, {}, SYS_ERR_INVALID_TYPE};
    auto notif_cap = TypedCap<SendNotificationData>::from(notif_slot);
    if (!notif_cap || !notif_cap->notification) return {nullptr, {}, SYS_ERR_INVALID};

    const NotifMask cap_mask{notif_cap->mask[0], notif_cap->mask[1]};
    const NotifMask mask = cap_mask.non_zero() ? cap_mask : NotifMask{user_mask_lo, user_mask_hi};
    if (mask.is_zero()) return {nullptr, {}, SYS_ERR_INVALID};
    return {notif_cap->notification, mask, 0};
}

void acquire_slot_references(Capability* slot);
void copy_cap_data(Capability* dest_slot, const Capability* src_slot);

// 同一カーネルオブジェクト判定（スロット同一性、物理アドレス、型別ポインタの一致検証）
bool is_same_kernel_object(const Capability* a, const Capability* b);

[[nodiscard]] bool cap_derive_slot(
    Capability* receiver,
    Capability* arg1_cap,
    Capability* dest_slot,
    CapRights requested_rights,
    std::uint64_t badge = 0,
    std::uint64_t badge_hi = 0
);

[[nodiscard]] inline bool cap_copy_slot(Capability* dest_slot, Capability* src_slot, CapRights requested_rights, std::uint64_t badge = 0, bool set_badge_flag = false, std::uint64_t badge_hi = 0) {
    if (!src_slot || src_slot->type() == CapType::Placeholder) return false;
    if (requested_rights == CapRights::ALL) {
        requested_rights = src_slot->rights();
    }
    return cap_derive_slot(src_slot, src_slot, dest_slot, requested_rights,
                           set_badge_flag ? badge : 0, set_badge_flag ? badge_hi : 0);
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

// 事前権限検証済みの IPC 転送用内部派生ヘルパー（receiver チェック不要）
[[nodiscard]] bool cap_ipc_derive_slot(Capability* src_slot, Capability* dest_slot);

// 一時ピン留め・退避用のスタック Capability 派生ヘルパ（DUPLICATE 権限不要、BindingSlotKind 非継承）
inline bool cap_derive_temp(Capability* src_slot, Capability* dest_slot) {
    return cap_ipc_derive_slot(src_slot, dest_slot);
}

// 内部バインディング CSlot への CDT 参加バインドヘルパ
// 親 Cap の SlotRights::DUPLICATE は不要。release hook 付き型は末尾 8B (data[24..31]) に所有者ポインタを保持する。
template <BindingSlotKind K>
    requires (requires { BindingTraits<K>::allow_mask_override; } &&
              !BindingTraits<K>::allow_mask_override)
[[nodiscard]] inline bool cap_bind_slot(
    Capability* dest_slot,
    Capability* src_slot,
    typename BindingTraits<K>::Owner* owner
) {
    static_assert(K != BindingSlotKind::None, "BindingSlotKind::None cannot be bound");
    using Traits  = BindingTraits<K>;
    using CapData = typename Traits::CapData;
    static_assert(!Traits::has_release_hook || check_binding_owner_offset<CapData>(),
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
    if constexpr (Traits::has_release_hook) {
        typed->binding_owner = owner;
    }

    acquire_slot_references(dest_slot);
    cdt_insert_child(src_slot, dest_slot);
    return true;
}

// SendNotification 系バインディング専用: 128-bit mask 上書き付きオーバーロード（binding_owner 不保持）
template <BindingSlotKind K>
    requires (requires { BindingTraits<K>::allow_mask_override; } &&
              BindingTraits<K>::allow_mask_override)
[[nodiscard]] inline bool cap_bind_slot(
    Capability* dest_slot,
    Capability* src_slot,
    typename BindingTraits<K>::Owner* owner,
    NotifMask mask_override
) {
    static_assert(K != BindingSlotKind::None, "BindingSlotKind::None cannot be bound");
    using Traits  = BindingTraits<K>;
    using CapData = typename Traits::CapData;
    static_assert(std::is_same_v<CapData, SendNotificationData>,
                  "mask_override is only supported for SendNotificationData bindings");
    static_assert(!Traits::has_release_hook,
                  "SendNotificationData bindings must not require a release hook");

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

    auto typed = TypedCap<SendNotificationData>::from(dest_slot);
    if (!typed) {
        dest_slot->clear_without_release();
        return false;
    }
    if (typed->mask[0] == 0 && typed->mask[1] == 0) {
        typed->mask[0] = mask_override.lo;
        typed->mask[1] = mask_override.hi;
    }

    acquire_slot_references(dest_slot);
    cdt_insert_child(src_slot, dest_slot);
    return true;
}

} // namespace oz
