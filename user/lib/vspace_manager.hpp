#pragma once

#include <oz/Result.hpp>
#include <oz/SyscallNumbers.hpp>
#include "syscall.hpp"
#include "cap_handle.hpp"
#include <cstdint>

namespace oz {

constexpr std::uint64_t PTE_USER_RW = MapFrameFlags::WRITABLE;

class VSpaceManager {
public:
    static Result<void> map_frame(
        std::uint64_t vaddr,
        const FrameHandle& frame,
        std::uint64_t flags = PTE_USER_RW,
        RamHandle* pt_allocator = nullptr) {

        if (!frame.is_valid()) return OzError::InvalidCptr;

        std::uint64_t ram_cptr = (pt_allocator && pt_allocator->is_valid())
                                 ? pt_allocator->cptr()
                                 : encode_cptr(CAP_RAM, 12);

        std::uint32_t pt_cap = sys_ensure_intermediate_pt_cptr(CAP_SELF_VSPACE, ram_cptr, vaddr, 1);
        if (pt_cap == static_cast<std::uint32_t>(-1)) {
            return OzError::OutOfMemory;
        }

        std::uint16_t pt_idx = static_cast<std::uint16_t>((vaddr >> 12) & 0x1FFULL);
        int res = sys_pagetable_map_frame(pt_cap, pt_idx, frame.cptr(), flags, 0);
        return (res == 0) ? Result<void>() : OzError::SystemError;
    }

    static Result<void> unmap_frame(std::uint64_t vaddr) {
        int res = sys_vspace_unmap(CAP_SELF_VSPACE, vaddr);
        return (res == 0) ? Result<void>() : OzError::SystemError;
    }

    static Result<std::uint64_t> ensure_intermediate_pt(
        std::uint32_t vspace,
        RamHandle* ram,
        std::uint64_t vaddr,
        std::uint8_t target_level) {
        std::uint64_t ram_cptr = (ram && ram->is_valid())
                                 ? ram->cptr()
                                 : encode_cptr(CAP_RAM, 12);
        std::uint32_t pt = sys_ensure_intermediate_pt_cptr(vspace, ram_cptr, vaddr, target_level);
        if (pt == static_cast<std::uint32_t>(-1)) {
            return OzError::OutOfMemory;
        }
        return encode_cptr(pt, 12);
    }
};

} // namespace oz
