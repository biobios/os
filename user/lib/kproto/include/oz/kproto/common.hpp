#pragma once

#include <oz/CapabilityTypes.hpp>
#include <oz/Result.hpp>
#include <oz/SyscallNumbers.hpp>
#include <oz/sys/sys.hpp>
#include <cstdint>

namespace oz::kproto::detail {

[[nodiscard]] inline Result<sys::Reply> invoke(sys::CPtr target,
                                               std::uint32_t op,
                                               std::uint64_t a0 = 0,
                                               std::uint64_t a1 = 0,
                                               std::uint64_t a2 = 0,
                                               std::uint64_t a3 = 0,
                                               std::uint64_t a4 = 0,
                                               sys::CPtr recv_slot = sys::CPTR_NULL) noexcept {
    const sys::Message msg{
        .data     = {static_cast<std::uint64_t>(op), a0, a1, a2, a3, a4},
        .send_cap = sys::CPTR_NULL,
        .cap_mode = IpcSendCapMode::NONE,
    };
    auto res = sys::call(target, msg, recv_slot);
    if (!res.is_ok()) {
        return res.error();
    }
    const auto status = static_cast<std::int64_t>(res.value().data[0]);
    if (status < 0) {
        return to_oz_error(status);
    }
    return res.value();
}

[[nodiscard]] inline Result<void> invoke_void(sys::CPtr target,
                                              std::uint32_t op,
                                              std::uint64_t a0 = 0,
                                              std::uint64_t a1 = 0,
                                              std::uint64_t a2 = 0,
                                              std::uint64_t a3 = 0,
                                              std::uint64_t a4 = 0,
                                              sys::CPtr recv_slot = sys::CPTR_NULL) noexcept {
    auto res = invoke(target, op, a0, a1, a2, a3, a4, recv_slot);
    if (!res.is_ok()) {
        return res.error();
    }
    return {};
}

[[nodiscard]] inline Result<sys::Reply> invoke_with_cap(
    sys::CPtr target,
    std::uint32_t op,
    sys::CPtr input_cap,
    std::uint64_t a0 = 0,
    std::uint64_t a1 = 0,
    std::uint64_t a2 = 0,
    std::uint64_t a3 = 0,
    sys::CPtr recv_slot = sys::CPTR_NULL,
    IpcSendCapMode mode = IpcSendCapMode::COPY) noexcept {
    const sys::Message msg{
        .data     = {static_cast<std::uint64_t>(op), a0, a1, a2, a3, 0},
        .send_cap = input_cap,
        .cap_mode = mode,
    };
    auto res = sys::call(target, msg, recv_slot);
    if (!res.is_ok()) {
        return res.error();
    }
    const auto status = static_cast<std::int64_t>(res.value().data[0]);
    if (status < 0) {
        return to_oz_error(status);
    }
    return res.value();
}

[[nodiscard]] inline Result<void> invoke_with_cap_void(
    sys::CPtr target,
    std::uint32_t op,
    sys::CPtr input_cap,
    std::uint64_t a0 = 0,
    std::uint64_t a1 = 0,
    std::uint64_t a2 = 0,
    std::uint64_t a3 = 0,
    sys::CPtr recv_slot = sys::CPTR_NULL,
    IpcSendCapMode mode = IpcSendCapMode::COPY) noexcept {
    auto res = invoke_with_cap(target, op, input_cap, a0, a1, a2, a3, recv_slot, mode);
    if (!res.is_ok()) {
        return res.error();
    }
    return {};
}

[[nodiscard]] inline Result<void> invoke_optional_cap_void(
    sys::CPtr target,
    std::uint32_t op,
    sys::CPtr optional_cap,
    std::uint64_t a0 = 0,
    std::uint64_t a1 = 0,
    std::uint64_t a2 = 0,
    std::uint64_t a3 = 0) noexcept {
    if (optional_cap.is_null()) {
        return invoke_void(target, op, a0, a1, a2, a3);
    }
    return invoke_with_cap_void(target, op, optional_cap, a0, a1, a2, a3,
                                sys::CPTR_NULL, IpcSendCapMode::COPY);
}

} // namespace oz::kproto::detail

namespace oz::kproto {

[[nodiscard]] inline Result<void> derive(sys::CPtr receiver,
                                         sys::CPtr dest,
                                         CapRights requested_rights,
                                         std::uint64_t badge = 0,
                                         std::uint64_t badge_hi = 0,
                                         sys::CPtr parent_cap = sys::CPTR_NULL) noexcept {
    if (parent_cap.is_null()) {
        return detail::invoke_void(receiver,
                                   GENERIC_OP_DERIVE,
                                   requested_rights.raw(),
                                   badge,
                                   badge_hi,
                                   0,
                                   0,
                                   dest);
    }
    return detail::invoke_with_cap_void(receiver,
                                        GENERIC_OP_DERIVE,
                                        parent_cap,
                                        requested_rights.raw(),
                                        badge,
                                        badge_hi,
                                        0,
                                        dest,
                                        IpcSendCapMode::COPY);
}

} // namespace oz::kproto
