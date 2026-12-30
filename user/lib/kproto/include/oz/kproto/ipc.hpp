#pragma once

#include <oz/CapabilityTypes.hpp>
#include <oz/IPCProtocol.hpp>
#include <oz/kproto/common.hpp>
#include <cstdint>

namespace oz::kproto::ipc {

[[nodiscard]] inline Result<void> create_send_endpoint(
    sys::CPtr recv_ep,
    sys::CPtr dest,
    CapRights requested_rights = CapRights::for_endpoint(SlotRights::ALL, CommRights::ALL),
    std::uint64_t badge = 0,
    ChannelMode mode = ChannelMode::BLOCKING) noexcept {
    return detail::invoke_void(recv_ep,
                               static_cast<std::uint32_t>(RecvEndpointOp::CreateSendEndpoint),
                               requested_rights.raw(),
                               badge,
                               static_cast<std::uint64_t>(mode),
                               0,
                               0,
                               dest);
}

[[nodiscard]] inline Result<void> derive_send_endpoint(
    sys::CPtr recv_ep,
    sys::CPtr parent_send_ep,
    sys::CPtr dest,
    CapRights requested_rights = CapRights::for_endpoint(SlotRights::ALL, CommRights::ALL),
    std::uint64_t badge = 0) noexcept {
    return detail::invoke_with_cap_void(
        recv_ep,
        static_cast<std::uint32_t>(RecvEndpointOp::DeriveSendEndpoint),
        parent_send_ep,
        requested_rights.raw(),
        badge,
        0,
        0,
        dest,
        IpcSendCapMode::COPY);
}

[[nodiscard]] inline Result<void> bind_notification(sys::CPtr recv_ep,
                                                    sys::CPtr send_notif,
                                                    std::uint64_t mask_lo = 0,
                                                    std::uint64_t mask_hi = 0) noexcept {
    return detail::invoke_with_cap_void(
        recv_ep,
        static_cast<std::uint32_t>(RecvEndpointOp::BindNotification),
        send_notif,
        mask_lo,
        mask_hi);
}

[[nodiscard]] inline Result<void> unbind_notification(sys::CPtr recv_ep) noexcept {
    return detail::invoke_void(recv_ep,
                               static_cast<std::uint32_t>(RecvEndpointOp::UnbindNotification));
}

} // namespace oz::kproto::ipc
