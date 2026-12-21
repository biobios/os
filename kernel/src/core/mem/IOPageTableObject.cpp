#include "core/mem/IOPageTableObject.hpp"
#include "core/cap/Capability.hpp"
#include <oz/ErrorCodes.hpp>
#include <oz/SyscallNumbers.hpp>
#include "hardware/IOMMU.hpp"
#include <memory>
#include <utility>

namespace oz {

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
    CdtNode* shadows = shadow_slots();
    for (std::size_t i = 0; i < 512; ++i) {
        if (shadows[i].is_io_pt_shadow()) {
            cdt_remove_and_reparent(&shadows[i]);
        }
    }
    hw_table()->clear_all();
}

int IOPageTableObject::map_child_table(std::size_t idx, Capability* child_slot) {
    if (!child_slot || idx >= 512) return SYS_ERR_INVALID;
    auto child = TypedCap<IOPageTableData>::from(child_slot);
    if (!child || !child->table) return SYS_ERR_INVALID;

    IOPageTableObject* child_iopt = child->table;
    if (level_ != child_iopt->level() + 1) return SYS_ERR_INVALID;

    IoPageTable* hw = hw_table();
    CdtNode* shadow = &shadow_slots()[idx];
    if ((*hw)[idx].isPresent() || shadow->is_io_pt_shadow()) {
        return SYS_ERR_BUSY;
    }

    child_iopt->add_ref();
    hw->map_entry(idx, child_iopt->phys_addr(), IoPageTableEntry::READ | IoPageTableEntry::WRITE);

    shadow->init_internal_node(CapType::IoPtShadow, static_cast<std::uint16_t>(idx));
    cdt_insert_child(child_slot, shadow);
    shadow->set_shadow_child_iopt(child_iopt);
    return 0;
}

int IOPageTableObject::map_frame(std::size_t idx, Capability* frame_slot, std::uint64_t page_offset, std::uint64_t io_map_flags) {
    if (level_ != 1 || idx >= 512 || !frame_slot) return SYS_ERR_INVALID;
    auto frame = TypedCap<FrameData>::from(frame_slot);
    if (!frame) return SYS_ERR_INVALID;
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
    CdtNode* shadow = &shadow_slots()[idx];
    if ((*hw)[idx].isPresent() || shadow->is_io_pt_shadow()) {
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
    hw->map_entry(idx, target_phys, pte_flags);

    shadow->init_internal_node(CapType::IoPtShadow, static_cast<std::uint16_t>(idx));
    cdt_insert_child(frame_slot, shadow);
    shadow->set_shadow_child_iopt(nullptr);
    return 0;
}

int IOPageTableObject::unmap_entry(std::size_t idx) {
    if (idx >= 512) return SYS_ERR_INVALID;
    CdtNode* shadow = &shadow_slots()[idx];
    if (!shadow->is_io_pt_shadow()) {
        return SYS_ERR_INVALID;
    }
    cdt_remove_and_reparent(shadow);
    return 0;
}

bool IOPageTableObject::acquire_domain_id_for_bind() {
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
    if (bound_group_count_ == 0) return;
    --bound_group_count_;
    if (bound_group_count_ == 0) {
        domain_id_.reset();
    }
}

void io_pt_shadow_release(CdtNode* node) {
    if (!node || !node->is_io_pt_shadow()) return;

    std::size_t idx = node->pt_shadow_index();
    IOPageTableObject* child = node->take_shadow_child_iopt();

    if (idx < 512) {
        IoPageTable* hw = ShadowedTableBody<IoPageTable>::hw_from_shadow_node(node, idx);
        hw->unmap_entry(idx);
    }

    node->reset_node();

    if (child) {
        child->release();
    }
}

} // namespace oz
