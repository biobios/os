#pragma once

#include <oz/CapabilityTypes.hpp>
#include <oz/kproto/common.hpp>
#include <cstdint>

namespace oz::kproto::ram {

struct RamInfo {
    std::uint64_t total_bytes{0};
    std::uint64_t remaining_bytes{0};
    std::uint64_t remaining_pages{0};
};

[[nodiscard]] inline Result<void> retype(sys::CPtr ram,
                                         CapType target_type,
                                         std::uint64_t arg,
                                         sys::CPtr dest) noexcept {
    return detail::invoke_void(ram,
                               static_cast<std::uint32_t>(RamOp::Retype),
                               static_cast<std::uint64_t>(target_type),
                               arg,
                               0,
                               0,
                               0,
                               dest);
}

[[nodiscard]] inline Result<void> slice(sys::CPtr ram,
                                        sys::CPtr dest,
                                        std::uint64_t page_count = 0) noexcept {
    return detail::invoke_void(ram,
                               static_cast<std::uint32_t>(RamOp::Slice),
                               page_count,
                               0,
                               0,
                               0,
                               0,
                               dest);
}

[[nodiscard]] inline Result<void> reset(sys::CPtr ram) noexcept {
    return detail::invoke_void(ram, static_cast<std::uint32_t>(RamOp::Reset));
}

[[nodiscard]] inline Result<RamInfo> get_info(sys::CPtr ram) noexcept {
    auto res = detail::invoke(ram, static_cast<std::uint32_t>(RamOp::GetInfo));
    if (!res.is_ok()) {
        return res.error();
    }
    const auto& r = res.value();
    return RamInfo{
        .total_bytes     = r.data[1],
        .remaining_bytes = r.data[2],
        .remaining_pages = r.data[3],
    };
}

} // namespace oz::kproto::ram
