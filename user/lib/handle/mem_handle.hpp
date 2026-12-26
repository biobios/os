#pragma once

#include "cap_handle_base.hpp"
#include "detail/invoke_helpers.hpp"
#include <cstdint>

namespace oz {

// ============================================================================
// RamHandle
// ============================================================================

class RamHandle : public CapHandleMixin<RamHandle> {
public:
    using CapHandleMixin<RamHandle>::CapHandleMixin;
    static RamHandle root_ram() { return RamHandle(encode_cptr(CAP_RAM, 12), false); }

    std::int64_t retype(CapType type, std::uint64_t arg, std::uint64_t target_slot_cptr) const {
        return detail::invoke_derive_out(cptr_,
                                         static_cast<std::uint64_t>(RamOp::Retype),
                                         target_slot_cptr,
                                         static_cast<std::uint64_t>(type),
                                         arg);
    }

    Result<CapHandle> retype(CapType type, std::uint64_t arg) {
        if (!is_valid()) return OzError::InvalidCptr;
        return detail::alloc_root_handle<CapHandle>(
            [&](std::uint64_t dest) { return retype(type, arg, dest); });
    }

    std::int64_t slice(std::uint64_t page_count, std::uint64_t target_slot_cptr) const {
        return detail::invoke_derive_out(cptr_,
                                         static_cast<std::uint64_t>(RamOp::Slice),
                                         target_slot_cptr,
                                         page_count);
    }

    Result<RamHandle> slice(std::uint64_t page_count) {
        if (!is_valid()) return OzError::InvalidCptr;
        return detail::alloc_root_handle<RamHandle>(
            [&](std::uint64_t dest) { return slice(page_count, dest); });
    }

    std::int64_t reset_ram() const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(RamOp::Reset));
    }

    Result<CapHandle> retype_cnode(std::uint8_t size_bits) {
        return retype(CapType::CNode, size_bits);
    }
};
static_assert(sizeof(RamHandle) == sizeof(CapHandle), "Derived handle must not add members");

// ============================================================================
// FrameHandle
// ============================================================================

class FrameHandle : public CapHandleMixin<FrameHandle> {
public:
    using CapHandleMixin<FrameHandle>::CapHandleMixin;

    std::int64_t derive_subframe(std::uint64_t offset_pages, std::uint64_t count_pages,
                                 std::uint32_t req_rights, std::uint64_t dest_cptr) const {
        return detail::invoke_derive_out(cptr_,
                                         static_cast<std::uint64_t>(FrameOp::DeriveSubFrame),
                                         dest_cptr,
                                         offset_pages,
                                         count_pages,
                                         req_rights);
    }
};
static_assert(sizeof(FrameHandle) == sizeof(CapHandle), "Derived handle must not add members");

// ============================================================================
// PageTableHandle / PageTable
// ============================================================================

class PageTableHandle : public CapHandleMixin<PageTableHandle> {
public:
    using CapHandleMixin<PageTableHandle>::CapHandleMixin;
    static PageTableHandle self_vspace() { return PageTableHandle(encode_cptr(CAP_SELF_VSPACE, 12), false); }

    std::int64_t map_frame(std::uint64_t index, std::uint64_t frame_cptr, std::uint64_t flags, std::uint64_t page_offset = 0) const {
        if (frame_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
        return detail::invoke_send_cap(cptr_,
                                       static_cast<std::uint64_t>(PTOp::MapFrame),
                                       frame_cptr,
                                       index,
                                       page_offset,
                                       flags);
    }

    std::int64_t map_child(std::uint64_t index, std::uint64_t child_pt_cptr) const {
        if (child_pt_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
        return detail::invoke_send_cap(cptr_,
                                       static_cast<std::uint64_t>(PTOp::MapTable),
                                       child_pt_cptr,
                                       index);
    }

    Result<void> map_frame(std::uint16_t index, const FrameHandle& frame, std::uint64_t flags, std::uint64_t page_offset = 0) {
        if (!is_valid() || !frame.is_valid()) return OzError::InvalidCptr;
        return detail::to_result(map_frame(static_cast<std::uint64_t>(index), frame.cptr(), flags, page_offset));
    }

    Result<void> map_child(std::uint16_t index, const PageTableHandle& child) {
        if (!is_valid() || !child.is_valid()) return OzError::InvalidCptr;
        return detail::to_result(map_child(static_cast<std::uint64_t>(index), child.cptr()));
    }

    std::int64_t unmap(std::uint64_t index) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(PTOp::Unmap), index);
    }
};
static_assert(sizeof(PageTableHandle) == sizeof(CapHandle), "Derived handle must not add members");

using PageTable = PageTableHandle;

// ============================================================================
// IOPageTableHandle / IOPageTable
// ============================================================================

class IOPageTableHandle : public CapHandleMixin<IOPageTableHandle> {
public:
    using CapHandleMixin<IOPageTableHandle>::CapHandleMixin;

    std::int64_t map_frame(std::uint64_t index, std::uint64_t frame_cptr, std::uint64_t io_flags, std::uint64_t page_offset = 0) const {
        if (frame_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
        return detail::invoke_send_cap(cptr_,
                                       static_cast<std::uint64_t>(IOPTOp::MapFrame),
                                       frame_cptr,
                                       index,
                                       page_offset,
                                       io_flags);
    }

    std::int64_t map_child(std::uint64_t index, std::uint64_t child_iopt_cptr) const {
        if (child_iopt_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
        return detail::invoke_send_cap(cptr_,
                                       static_cast<std::uint64_t>(IOPTOp::MapTable),
                                       child_iopt_cptr,
                                       index);
    }

    std::int64_t unmap(std::uint64_t index) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(IOPTOp::Unmap), index);
    }
};
static_assert(sizeof(IOPageTableHandle) == sizeof(CapHandle), "Derived handle must not add members");

using IOPageTable = IOPageTableHandle;

// ============================================================================
// VSpaceHandle
// ============================================================================

class VSpaceHandle : public CapHandleMixin<VSpaceHandle, PageTableHandle> {
public:
    using CapHandleMixin<VSpaceHandle, PageTableHandle>::CapHandleMixin;
    explicit VSpaceHandle(PageTableHandle&& h) noexcept : CapHandleMixin(static_cast<CapHandle&&>(h)) {}
    static VSpaceHandle self_vspace() noexcept { return VSpaceHandle(encode_cptr(CAP_SELF_VSPACE, 12), false); }
};
static_assert(sizeof(VSpaceHandle) == sizeof(CapHandle), "Derived handle must not add members");

} // namespace oz
