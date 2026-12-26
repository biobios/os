#include "core/mem/IOPageTableObject.hpp"
#include "core/mem/ShadowedPagingOps.hpp"
#include "core/cap/Capability.hpp"
#include <oz/ErrorCodes.hpp>
#include <oz/SyscallNumbers.hpp>
#include "hardware/IOMMU.hpp"
#include <memory>
#include <utility>

namespace oz {

namespace {

struct IoPtShadowTraits {
    using Body       = IOPageTableObject::Body;
    using HwTable    = IoPageTable;
    using HwFlags    = std::uint64_t;
    using Shadow     = IOPageTableObject::IoShadow;
    using ShadowData = RefPtr<IOPageTableObject>;

    static constexpr CapType     SHADOW_CAP_TYPE = CapType::IoPtShadow;
    static constexpr std::size_t ENTRY_COUNT     = IoPageTable::ENTRY_COUNT;

    static bool is_shadow_present(const Shadow& s) { return s.is_io_pt_shadow(); }
    static bool is_shadow_link(const CdtLink* link) { return link->is_io_pt_shadow(); }
    static void hw_map_entry(HwTable* hw, std::size_t idx, PhysFrame target_phys, HwFlags flags) {
        hw->map_entry(idx, target_phys, flags);
    }
    static void hw_unmap_entry(HwTable* hw, std::size_t idx) {
        hw->unmap_entry(idx);
    }
};

} // namespace

void IoPageTable::map_entry(std::size_t idx, PhysFrame frame, std::uint64_t flags) {
    if (idx >= ENTRY_COUNT) return;
    entries[idx].set(frame, flags);
    iommu::clflush_range(&entries[idx], sizeof(IoPageTableEntry));
    iommu::mark_wbf_pending();
    if (iommu::is_caching_mode()) {
        iommu::mark_iotlb_flush_pending();
    }
}

void IoPageTable::unmap_entry(std::size_t idx) {
    if (idx >= ENTRY_COUNT || !entries[idx].isPresent()) return;
    entries[idx].clear();
    iommu::clflush_range(&entries[idx], sizeof(IoPageTableEntry));
    iommu::mark_wbf_pending();
    iommu::mark_iotlb_flush_pending();
}

void IoPageTable::clear_all() {
    for (std::size_t i = 0; i < ENTRY_COUNT; ++i) {
        entries[i].clear();
    }
    iommu::clflush_range(this, sizeof(IoPageTable));
    iommu::mark_wbf_pending();
}

IOPageTableObject::IOPageTableObject(PhysFrame hw_phys, std::uint8_t level)
    : ObjectHeader(KernelObjectKind::IOPageTableObject),
      hw_phys_(hw_phys),
      bound_group_count_(0),
      domain_id_{},
      level_(level) {
    auto* b = std::construct_at(phys_to_virt<Body>(hw_phys_));
    b->hw.clear_all();
}

IOPageTableObject::~IOPageTableObject() {
    std::destroy_at(body());
}

int IOPageTableObject::map_child_table(std::size_t idx, CapSlot* child_slot) {
    std::size_t valid_idx = 0;
    if (!child_slot || !validate_index(idx, valid_idx)) return SYS_ERR_INVALID;
    const auto* child = child_slot->as<IOPageTableData>();
    if (!child || !child->table) return SYS_ERR_INVALID;

    IOPageTableObject* child_iopt = child->table.get();
    if (level_ != child_iopt->level() + 1) return SYS_ERR_INVALID;

    return ShadowedPagingOps<IoPtShadowTraits>::map_shadow_entry(
        hw_table(), shadow_slots(), valid_idx, child_iopt->phys_addr(),
        IoPageTableEntry::READ | IoPageTableEntry::WRITE, child_slot, child->table);
}

int IOPageTableObject::map_frame(std::size_t idx, CapSlot* frame_slot, std::uint64_t page_offset, std::uint64_t io_map_flags) {
    std::size_t valid_idx = 0;
    if (level_ != 1 || !frame_slot || !validate_index(idx, valid_idx)) return SYS_ERR_INVALID;
    auto frame_opt = CapSlotRefOf<FrameData>::try_from(frame_slot);
    if (!frame_opt) return SYS_ERR_INVALID;
    auto frame = *frame_opt;
    if (page_offset >= frame->page_count) return SYS_ERR_INVALID;

    if (frame->frame_flags & FRAME_FLAG_IS_DEVICE) {
        return SYS_ERR_PERM;
    }

    if ((io_map_flags & ~(IoMapFrameFlags::READ | IoMapFrameFlags::WRITE)) != 0 ||
        (io_map_flags & (IoMapFrameFlags::READ | IoMapFrameFlags::WRITE)) == 0) {
        return SYS_ERR_INVALID;
    }

    if ((io_map_flags & IoMapFrameFlags::READ) &&
        !frame.has_right(ObjectRights::Memory::READ)) {
        return SYS_ERR_PERM;
    }
    if ((io_map_flags & IoMapFrameFlags::WRITE) &&
        !frame.has_right(ObjectRights::Memory::WRITE)) {
        return SYS_ERR_PERM;
    }

    IoPageTable* hw = hw_table();
    IoShadow* slots = shadow_slots();
    if (ShadowedPagingOps<IoPtShadowTraits>::is_occupied(hw, slots, valid_idx)) {
        return SYS_ERR_BUSY;
    }

    std::uint64_t pte_flags = 0;
    if (io_map_flags & IoMapFrameFlags::READ)  pte_flags |= IoPageTableEntry::READ;
    if (io_map_flags & IoMapFrameFlags::WRITE) pte_flags |= IoPageTableEntry::WRITE;

    PhysFrame base_frame{};
    PhysFrame target_phys{};
    if (!PhysFrame::try_from_raw(frame->phys_base, base_frame) ||
        !base_frame.try_next(page_offset, target_phys)) {
        return SYS_ERR_INVALID;
    }

    return ShadowedPagingOps<IoPtShadowTraits>::map_shadow_entry(
        hw, slots, valid_idx, target_phys, pte_flags, frame_slot, RefPtr<IOPageTableObject>{});
}

int IOPageTableObject::unmap_entry(std::size_t idx) {
    std::size_t valid_idx = 0;
    if (!validate_index(idx, valid_idx)) return SYS_ERR_INVALID;
    return ShadowedPagingOps<IoPtShadowTraits>::unmap_shadow_entry(shadow_slots(), valid_idx);
}

bool IOPageTableObject::acquire_domain_id_for_bind() {
    if (bound_group_count_ == 0xFFFFFFFFu) {
        kernel_panic("IOPageTableObject: bound_group_count overflow");
    }
    if (bound_group_count_ == 0) {
        if (iommu::is_enabled()) {
            iommu::UniqueDomainId did = iommu::UniqueDomainId::allocate();
            if (!did) return false;
            domain_id_ = std::move(did);
        } else {
            domain_id_ = iommu::UniqueDomainId::from_unbound_fallback();
        }
    }
    ++bound_group_count_;
    return true;
}

void IOPageTableObject::release_domain_id_for_unbind() {
    if (bound_group_count_ == 0) {
        kernel_panic("IOPageTableObject: bound_group_count underflow");
    }
    --bound_group_count_;
    if (bound_group_count_ == 0) {
        domain_id_.reset();
    }
}

void io_pt_shadow_release(CdtLink* link) {
    ShadowedPagingOps<IoPtShadowTraits>::release_shadow_node(link);
}

} // namespace oz
