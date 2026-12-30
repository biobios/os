#pragma once

#include <oz/CapabilityTypes.hpp>
#include <oz/kproto/common.hpp>
#include <cstdint>

namespace oz::kproto::notif {

[[nodiscard]] inline Result<NotifMask> wait(sys::CPtr recv_notif) noexcept {
    auto res = detail::invoke(recv_notif,
                              static_cast<std::uint32_t>(RecvNotificationOp::Wait));
    if (!res.is_ok()) {
        return res.error();
    }
    const auto& r = res.value();
    return NotifMask{.lo = r.data[1], .hi = r.data[2]};
}

[[nodiscard]] inline Result<NotifMask> poll(sys::CPtr recv_notif) noexcept {
    auto res = detail::invoke(recv_notif,
                              static_cast<std::uint32_t>(RecvNotificationOp::Poll));
    if (!res.is_ok()) {
        return res.error();
    }
    const auto& r = res.value();
    return NotifMask{.lo = r.data[1], .hi = r.data[2]};
}

[[nodiscard]] inline Result<void> signal(sys::CPtr send_notif,
                                         std::uint64_t mask_lo = 0,
                                         std::uint64_t mask_hi = 0) noexcept {
    return detail::invoke_void(send_notif,
                               static_cast<std::uint32_t>(SendNotificationOp::Signal),
                               mask_lo,
                               mask_hi);
}

[[nodiscard]] inline Result<void> signal(sys::CPtr send_notif,
                                         NotifMask mask) noexcept {
    return signal(send_notif, mask.lo, mask.hi);
}

[[nodiscard]] inline Result<void> create_send_notification(
    sys::CPtr recv_notif,
    sys::CPtr dest,
    CapRights requested_rights = CapRights::for_send_notification(SlotRights::ALL, CommRights::ALL),
    std::uint64_t mask_lo = 0,
    std::uint64_t mask_hi = 0) noexcept {
    return detail::invoke_void(
        recv_notif,
        static_cast<std::uint32_t>(RecvNotificationOp::CreateSendNotification),
        requested_rights.raw(),
        mask_lo,
        mask_hi,
        0,
        0,
        dest);
}

[[nodiscard]] inline Result<void> derive_send_notification(
    sys::CPtr recv_notif,
    sys::CPtr parent_send_notif,
    sys::CPtr dest,
    CapRights requested_rights = CapRights::for_send_notification(SlotRights::ALL, CommRights::ALL),
    std::uint64_t mask_lo = 0,
    std::uint64_t mask_hi = 0) noexcept {
    return detail::invoke_with_cap_void(
        recv_notif,
        static_cast<std::uint32_t>(RecvNotificationOp::DeriveSendNotification),
        parent_send_notif,
        requested_rights.raw(),
        mask_lo,
        mask_hi,
        0,
        dest,
        IpcSendCapMode::COPY);
}

[[nodiscard]] inline Result<void> bind_parent(sys::CPtr child_recv_notif,
                                              sys::CPtr parent_send_notif,
                                              std::uint64_t mask_lo = 0,
                                              std::uint64_t mask_hi = 0) noexcept {
    return detail::invoke_with_cap_void(
        child_recv_notif,
        static_cast<std::uint32_t>(RecvNotificationOp::BindParent),
        parent_send_notif,
        mask_lo,
        mask_hi);
}

[[nodiscard]] inline Result<void> unbind_parent(sys::CPtr child_recv_notif) noexcept {
    return detail::invoke_void(child_recv_notif,
                               static_cast<std::uint32_t>(RecvNotificationOp::UnbindParent));
}

} // namespace oz::kproto::notif
