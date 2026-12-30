#pragma once

#include <oz/CapabilityTypes.hpp>
#include <oz/kproto/common.hpp>
#include <cstddef>
#include <cstdint>

namespace oz::kproto::cnode {

[[nodiscard]] inline Result<void> copy(sys::CPtr cnode,
                                       sys::CPtr dest,
                                       sys::CPtr src,
                                       CapRights new_rights) noexcept {
    return detail::invoke_void(cnode,
                               static_cast<std::uint32_t>(CNodeOp::Copy),
                               dest.raw,
                               src.raw,
                               new_rights.raw());
}

[[nodiscard]] inline Result<void> mint(sys::CPtr cnode,
                                       sys::CPtr dest,
                                       sys::CPtr src,
                                       CapRights new_rights,
                                       std::uint64_t badge_or_mask_lo = 0,
                                       std::uint64_t mask_hi = 0) noexcept {
    return detail::invoke_void(cnode,
                               static_cast<std::uint32_t>(CNodeOp::Mint),
                               dest.raw,
                               src.raw,
                               new_rights.raw(),
                               badge_or_mask_lo,
                               mask_hi);
}

[[nodiscard]] inline Result<void> delete_slot(sys::CPtr cnode,
                                              sys::CPtr target) noexcept {
    return detail::invoke_void(cnode,
                               static_cast<std::uint32_t>(CNodeOp::Delete),
                               target.raw);
}

[[nodiscard]] inline Result<void> revoke(sys::CPtr cnode,
                                         sys::CPtr target) noexcept {
    return detail::invoke_void(cnode,
                               static_cast<std::uint32_t>(CNodeOp::Revoke),
                               target.raw);
}

[[nodiscard]] inline Result<void> set_guard(sys::CPtr cnode,
                                            sys::CPtr target,
                                            std::uint64_t guard_val,
                                            std::uint8_t guard_size) noexcept {
    return detail::invoke_void(cnode,
                               static_cast<std::uint32_t>(CNodeOp::SetGuard),
                               target.raw,
                               guard_val,
                               static_cast<std::uint64_t>(guard_size));
}

[[nodiscard]] inline Result<CapInfo> identify(sys::CPtr cnode,
                                              sys::CPtr target) noexcept {
    auto res = detail::invoke(cnode,
                              static_cast<std::uint32_t>(CNodeOp::Identify),
                              target.raw);
    if (!res.is_ok()) {
        return res.error();
    }
    const auto& r = res.value();
    return CapInfo{
        .type      = static_cast<std::uint8_t>(r.data[1] & 0xFFULL),
        .level     = static_cast<std::uint8_t>((r.data[1] >> 8) & 0xFFULL),
        .is_mapped = static_cast<std::uint8_t>((r.data[1] >> 16) & 0xFFULL),
        .padding   = 0,
        .rights    = static_cast<std::uint32_t>((r.data[1] >> 32) & 0xFFFFFFFFULL),
        .size      = r.data[2],
    };
}

[[nodiscard]] inline Result<void> derive(sys::CPtr cnode,
                                         sys::CPtr src,
                                         sys::CPtr dest,
                                         CapRights requested_rights) noexcept {
    return detail::invoke_void(cnode,
                               static_cast<std::uint32_t>(CNodeOp::Derive),
                               src.raw,
                               requested_rights.raw(),
                               0,
                               0,
                               0,
                               dest);
}

[[nodiscard]] Result<void> write(sys::CPtr cnode,
                                 const char* buf,
                                 std::size_t len) noexcept;

[[nodiscard]] inline Result<void> write_str(sys::CPtr cnode,
                                            const char* str) noexcept {
    if (!str) {
        return write(cnode, nullptr, 0);
    }
    std::size_t len = 0;
    while (str[len] != '\0') {
        ++len;
    }
    return write(cnode, str, len);
}

} // namespace oz::kproto::cnode
