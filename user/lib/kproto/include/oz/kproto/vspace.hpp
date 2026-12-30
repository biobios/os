#pragma once

#include <oz/kproto/common.hpp>
#include <cstdint>

namespace oz::kproto::vspace {

[[nodiscard]] inline Result<void> map_frame(sys::CPtr pt,
                                            std::uint64_t index,
                                            sys::CPtr frame,
                                            std::uint64_t flags,
                                            std::uint64_t page_offset = 0) noexcept {
    return detail::invoke_with_cap_void(pt,
                                        static_cast<std::uint32_t>(PTOp::MapFrame),
                                        frame,
                                        index,
                                        page_offset,
                                        flags);
}

[[nodiscard]] inline Result<void> map_table(sys::CPtr parent_pt,
                                            std::uint64_t index,
                                            sys::CPtr child_pt) noexcept {
    return detail::invoke_with_cap_void(parent_pt,
                                        static_cast<std::uint32_t>(PTOp::MapTable),
                                        child_pt,
                                        index);
}

[[nodiscard]] inline Result<void> unmap(sys::CPtr pt,
                                        std::uint64_t index) noexcept {
    return detail::invoke_void(pt,
                               static_cast<std::uint32_t>(PTOp::Unmap),
                               index);
}

} // namespace oz::kproto::vspace
