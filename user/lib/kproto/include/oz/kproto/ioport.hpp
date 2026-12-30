#pragma once

#include <oz/kproto/common.hpp>
#include <cstdint>

namespace oz::kproto::ioport {

[[nodiscard]] inline Result<void> create(sys::CPtr parent_ioport,
                                         std::uint16_t base_port,
                                         std::uint32_t port_count,
                                         sys::CPtr dest) noexcept {
    return detail::invoke_void(parent_ioport,
                               static_cast<std::uint32_t>(IOPortOp::Create),
                               static_cast<std::uint64_t>(base_port),
                               static_cast<std::uint64_t>(port_count),
                               0,
                               0,
                               0,
                               dest);
}

[[nodiscard]] inline Result<std::uint32_t> in(sys::CPtr ioport,
                                              std::uint16_t port,
                                              std::uint8_t width) noexcept {
    auto res = detail::invoke(ioport,
                              static_cast<std::uint32_t>(IOPortOp::In),
                              static_cast<std::uint64_t>(port),
                              static_cast<std::uint64_t>(width));
    if (!res.is_ok()) {
        return res.error();
    }
    return static_cast<std::uint32_t>(res.value().data[1]);
}

[[nodiscard]] inline Result<void> out(sys::CPtr ioport,
                                      std::uint16_t port,
                                      std::uint8_t width,
                                      std::uint32_t value) noexcept {
    return detail::invoke_void(ioport,
                               static_cast<std::uint32_t>(IOPortOp::Out),
                               static_cast<std::uint64_t>(port),
                               static_cast<std::uint64_t>(width),
                               static_cast<std::uint64_t>(value));
}

} // namespace oz::kproto::ioport
