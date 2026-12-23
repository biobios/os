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
    const auto* notif_cap = notif_slot->as<SendNotificationData>();
    if (!notif_cap || !notif_cap->notification) return {nullptr, {}, SYS_ERR_INVALID};

    const NotifMask cap_mask{notif_cap->mask[0], notif_cap->mask[1]};
    const NotifMask mask = cap_mask.non_zero() ? cap_mask : NotifMask{user_mask_lo, user_mask_hi};
    if (mask.is_zero()) return {nullptr, {}, SYS_ERR_INVALID};
    return {notif_cap->notification.get(), mask, 0};
}

// 同一カーネルオブジェクト判定（スロット同一性、物理アドレス、型別ポインタの一致検証）
bool is_same_kernel_object(const CapSlot* a, const CapSlot* b);

} // namespace oz
