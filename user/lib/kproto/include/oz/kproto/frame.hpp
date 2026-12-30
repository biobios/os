#pragma once

#include <oz/CapabilityTypes.hpp>
#include <oz/kproto/common.hpp>
#include <cstdint>

namespace oz::kproto::frame {

[[nodiscard]] inline Result<std::uint64_t> get_phys(sys::CPtr frame) noexcept {
    auto res = detail::invoke(frame, static_cast<std::uint32_t>(FrameOp::GetPhys));
    if (!res.is_ok()) {
        return res.error();
    }
    return res.value().data[1];
}

[[nodiscard]] inline Result<std::uint64_t> get_size(sys::CPtr frame) noexcept {
    auto res = detail::invoke(frame, static_cast<std::uint32_t>(FrameOp::GetSize));
    if (!res.is_ok()) {
        return res.error();
    }
    return res.value().data[1];
}

[[nodiscard]] inline Result<void> derive_subframe(
    sys::CPtr frame,
    sys::CPtr dest,
    std::uint64_t offset_pages,
    std::uint64_t count_pages,
    CapRights requested_rights = CapRights::ALL) noexcept {
    return detail::invoke_void(frame,
                               static_cast<std::uint32_t>(FrameOp::DeriveSubFrame),
                               offset_pages,
                               count_pages,
                               requested_rights.raw(),
                               0,
                               0,
                               dest);
}

} // namespace oz::kproto::frame
