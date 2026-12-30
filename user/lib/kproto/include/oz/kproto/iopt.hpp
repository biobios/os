#pragma once

#include <oz/kproto/common.hpp>
#include <cstdint>

namespace oz::kproto::iopt {

[[nodiscard]] inline Result<void> map_frame(sys::CPtr iopt,
                                            std::uint64_t index,
                                            sys::CPtr frame,
                                            std::uint64_t io_flags,
                                            std::uint64_t page_offset = 0) noexcept {
    return detail::invoke_with_cap_void(iopt,
                                        static_cast<std::uint32_t>(IOPTOp::MapFrame),
                                        frame,
                                        index,
                                        page_offset,
                                        io_flags);
}

[[nodiscard]] inline Result<void> map_table(sys::CPtr parent_iopt,
                                            std::uint64_t index,
                                            sys::CPtr child_iopt) noexcept {
    return detail::invoke_with_cap_void(parent_iopt,
                                        static_cast<std::uint32_t>(IOPTOp::MapTable),
                                        child_iopt,
                                        index);
}

[[nodiscard]] inline Result<void> unmap(sys::CPtr iopt,
                                        std::uint64_t index) noexcept {
    return detail::invoke_void(iopt,
                               static_cast<std::uint32_t>(IOPTOp::Unmap),
                               index);
}

} // namespace oz::kproto::iopt
