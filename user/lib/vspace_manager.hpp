#pragma once

#include <oz/Result.hpp>
#include <oz/SyscallNumbers.hpp>
#include "syscall.hpp"
#include "cap_handle.hpp"
#include <cstdint>

namespace oz {

constexpr std::uint64_t PTE_USER_RW = 0x01;

class VSpaceManager {
public:
    static Result<void> map_frame(
        std::uint64_t vaddr,
        const FrameHandle& frame,
        std::uint64_t flags = PTE_USER_RW,
        UntypedHandle* pt_allocator = nullptr) {

        if (!frame.is_valid()) return OzError::InvalidCptr;

        std::uint32_t ut_cap = (pt_allocator && pt_allocator->is_valid())
                                ? static_cast<std::uint32_t>(pt_allocator->cap())
                                : CAP_UNTYPED;

        std::uint32_t pt_cap = sys_ensure_intermediate_pt(CAP_SELF_VSPACE, ut_cap, vaddr, 1);
        if (pt_cap == static_cast<std::uint32_t>(-1)) {
            return OzError::OutOfMemory;
        }

        std::uint16_t pt_idx = static_cast<std::uint16_t>((vaddr >> 12) & 0x1FFULL);
        int res = sys_pagetable_map_frame(pt_cap, pt_idx, static_cast<std::uint32_t>(frame.cap()), flags);
        return (res == 0) ? Result<void>() : OzError::SystemError;
    }

    static Result<void> unmap_frame(const FrameHandle& frame) {
        if (!frame.is_valid()) return OzError::InvalidCptr;
        int res = sys_cap_unmap(static_cast<std::uint32_t>(frame.cap()));
        return (res == 0) ? Result<void>() : OzError::SystemError;
    }

    static Result<std::uint64_t> ensure_intermediate_pt(
        std::uint32_t vspace,
        UntypedHandle* untyped,
        std::uint64_t vaddr,
        std::uint8_t target_level) {
        std::uint32_t ut_cap = (untyped && untyped->is_valid())
                                ? static_cast<std::uint32_t>(untyped->cap())
                                : CAP_UNTYPED;
        std::uint32_t pt = sys_ensure_intermediate_pt(vspace, ut_cap, vaddr, target_level);
        if (pt == static_cast<std::uint32_t>(-1)) {
            return OzError::OutOfMemory;
        }
        return encode_cptr(pt, 12);
    }
};

} // namespace oz
