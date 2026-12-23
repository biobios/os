#pragma once

#include "core/cap/Capability.hpp"
#include <oz/ErrorCodes.hpp>

namespace oz {

struct NotifBindingValidation {
    Notification* notification{nullptr};
    NotifMask     effective_mask{};
    int           error{0};
};

// notif_slot != nullptr 時の共通検証（CapType::SendNotification・有効ポインタ・128-bit mask 解決・mask != 0）
[[nodiscard]] inline NotifBindingValidation validate_notification_binding(
    const CapSlot* notif_slot, std::uint64_t user_mask_lo, std::uint64_t user_mask_hi = 0) {
    if (!notif_slot) return {nullptr, {}, 0};
    if (notif_slot->is_null()) return {nullptr, {}, SYS_ERR_INVALID};
    if (notif_slot->type() != CapType::SendNotification) return {nullptr, {}, SYS_ERR_INVALID_TYPE};
    auto notif_cap = TypedCap<const SendNotificationData>::from(notif_slot);
    if (!notif_cap || !notif_cap->notification) return {nullptr, {}, SYS_ERR_INVALID};

    const NotifMask cap_mask{notif_cap->mask[0], notif_cap->mask[1]};
    const NotifMask mask = cap_mask.non_zero() ? cap_mask : NotifMask{user_mask_lo, user_mask_hi};
    if (mask.is_zero()) return {nullptr, {}, SYS_ERR_INVALID};
    return {notif_cap->notification.get(), mask, 0};
}

// 同一カーネルオブジェクト判定（スロット同一性、物理アドレス、型別ポインタの一致検証）
bool is_same_kernel_object(const CapSlot* a, const CapSlot* b);

[[nodiscard]] bool cap_derive_slot(
    CapSlot* receiver,
    CapSlot* arg1_cap,
    CapSlot* dest_slot,
    CapRights requested_rights,
    std::uint64_t badge = 0,
    std::uint64_t badge_hi = 0
);

[[nodiscard]] inline bool cap_copy_slot(CapSlot* dest_slot, CapSlot* src_slot, CapRights requested_rights,
                                        std::uint64_t badge = 0, bool set_badge_flag = false, std::uint64_t badge_hi = 0) {
    if (!src_slot || src_slot->type() == CapType::Placeholder) return false;
    if (requested_rights == CapRights::ALL) {
        requested_rights = src_slot->rights();
    }
    return cap_derive_slot(src_slot, src_slot, dest_slot, requested_rights,
                           set_badge_flag ? badge : 0, set_badge_flag ? badge_hi : 0);
}

template <typename DataType>
[[nodiscard]] inline bool cap_copy_slot(CapSlotOf<DataType>* dest_slot, CapSlot* src_slot, CapRights requested_rights,
                                        std::uint64_t badge = 0, bool set_badge_flag = false, std::uint64_t badge_hi = 0) {
    if (!dest_slot || !src_slot || src_slot->is_null()) return false;
    if (!CapTraits<DataType>::matches(src_slot->type())) return false;
    return cap_copy_slot(&dest_slot->slot(), src_slot, requested_rights, badge, set_badge_flag, badge_hi);
}

// 事前権限検証済みの IPC 転送用内部派生ヘルパー（receiver チェック不要）
[[nodiscard]] bool cap_ipc_derive_slot(CapSlot* src_slot, CapSlot* dest_slot);

// 一時ピン留め・退避用のスタック CapSlot 派生ヘルパ（DUPLICATE 権限不要）
inline bool cap_derive_temp(CapSlot* src_slot, CapSlot* dest_slot) {
    return cap_ipc_derive_slot(src_slot, dest_slot);
}

// --- 内部バインディング CSlot への CDT 参加バインドヘルパ（型付きオーバーロード） ---

[[nodiscard]] inline bool cap_bind_slot(
    BoundVSpaceSlot* dest_slot, CapSlot* src_slot, Thread* owner) {
    if (!dest_slot || !dest_slot->is_null() || !src_slot || src_slot->is_null() || !owner) {
        return false;
    }
    auto src_typed = TypedCap<const PageTableData>::from(src_slot);
    if (!src_typed) return false;
    *dest_slot = src_slot->create_child_of<BoundVSpaceData>(CapRights::NONE, src_typed->self_pt, owner);
    return true;
}

[[nodiscard]] inline bool cap_bind_slot(
    BoundFaultEpSlot* dest_slot, CapSlot* src_slot, Thread* owner) {
    if (!dest_slot || !dest_slot->is_null() || !src_slot || src_slot->is_null() || !owner) {
        return false;
    }
    auto src_typed = TypedCap<const SendEndpointData>::from(src_slot);
    if (!src_typed) return false;
    *dest_slot = src_slot->create_child_of<BoundFaultEpData>(
        CapRights::NONE, src_typed->endpoint, src_typed->badge, src_typed->mode, owner);
    return true;
}

[[nodiscard]] inline bool cap_bind_slot(
    BoundOwnSchedSlot* dest_slot, CapSlot* src_slot, Thread* owner) {
    if (!dest_slot || !dest_slot->is_null() || !src_slot || src_slot->is_null() || !owner) {
        return false;
    }
    auto src_typed = TypedCap<const SchedNodeData>::from(src_slot);
    if (!src_typed) return false;
    *dest_slot = src_slot->create_child_of<BoundOwnSchedData>(
        CapRights::NONE, src_typed->sched_node, src_typed->badge, owner);
    return true;
}

[[nodiscard]] inline bool cap_bind_slot(
    BoundCalleeSchedSlot* dest_slot, CapSlot* src_slot, SchedNode* owner) {
    if (!dest_slot || !dest_slot->is_null() || !src_slot || src_slot->is_null() || !owner) {
        return false;
    }
    auto src_typed = TypedCap<const SchedNodeData>::from(src_slot);
    if (!src_typed) return false;
    *dest_slot = src_slot->create_child_of<BoundCalleeSchedData>(
        CapRights::NONE, src_typed->sched_node, src_typed->badge, owner);
    return true;
}

[[nodiscard]] inline bool cap_bind_slot(
    BoundIrqSchedSlot* dest_slot, CapSlot* src_slot, IRQHandler* owner) {
    if (!dest_slot || !dest_slot->is_null() || !src_slot || src_slot->is_null() || !owner) {
        return false;
    }
    auto src_typed = TypedCap<const SchedNodeData>::from(src_slot);
    if (!src_typed) return false;
    *dest_slot = src_slot->create_child_of<BoundIrqSchedData>(
        CapRights::NONE, src_typed->sched_node, src_typed->badge, owner);
    return true;
}

[[nodiscard]] inline bool cap_bind_slot(
    BoundIoasSlot* dest_slot, CapSlot* src_slot, IommuGroupEntry* owner) {
    if (!dest_slot || !dest_slot->is_null() || !src_slot || src_slot->is_null() || !owner) {
        return false;
    }
    auto src_typed = TypedCap<const IOPageTableData>::from(src_slot);
    if (!src_typed) return false;
    *dest_slot = src_slot->create_child_of<BoundIoasData>(CapRights::NONE, src_typed->table, owner);
    return true;
}

[[nodiscard]] inline bool cap_bind_slot(
    BoundDeviceIrqSlot* dest_slot, CapSlot* src_slot, PciDeviceEntry* owner) {
    if (!dest_slot || !dest_slot->is_null() || !src_slot || src_slot->is_null() || !owner) {
        return false;
    }
    auto src_typed = TypedCap<const IRQHandlerData>::from(src_slot);
    if (!src_typed) return false;
    *dest_slot = src_slot->create_child_of<BoundDeviceIrqData>(
        CapRights::NONE, src_typed->vector, src_typed->handler, owner);
    return true;
}

// SendNotification 系バインディング専用: 128-bit mask 上書き付きオーバーロード
[[nodiscard]] inline bool cap_bind_slot(
    SendNotifSlot* dest_slot, CapSlot* src_slot, NotifMask mask_override) {
    if (!dest_slot || !dest_slot->is_null() || !src_slot || src_slot->is_null()) {
        return false;
    }
    auto src_typed = TypedCap<const SendNotificationData>::from(src_slot);
    if (!src_typed) return false;
    std::uint64_t lo = src_typed->mask[0];
    std::uint64_t hi = src_typed->mask[1];
    if (lo == 0 && hi == 0) {
        lo = mask_override.lo;
        hi = mask_override.hi;
    }
    *dest_slot = src_slot->create_child_of<SendNotificationData>(CapRights::NONE, src_typed->notification, lo, hi);
    return true;
}

} // namespace oz
