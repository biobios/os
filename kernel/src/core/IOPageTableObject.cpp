#include "core/IOPageTableObject.hpp"
#include <oz/ErrorCodes.hpp>
#include <oz/SyscallNumbers.hpp>
#include "hardware/IOMMU.hpp"
#include <memory>

namespace oz {

IOPageTableObject::IOPageTableObject(std::uintptr_t hw_phys, std::uint8_t level)
    : ObjectHeader(KernelObjectKind::IOPageTableObject),
      hw_phys_(hw_phys & ~0xFFFULL),
      bound_group_count_(0),
      domain_id_(0),
      level_(level) {
    IoPageTable* hw = std::construct_at(reinterpret_cast<IoPageTable*>(hw_phys_ + DIRECT_MAP_OFFSET));
    hw->clear();
    iommu::clflush_range(hw, sizeof(IoPageTable));
    std::construct_at(reinterpret_cast<ShadowSlotArray*>(hw_phys_ + DIRECT_MAP_OFFSET + SHADOW_OFFSET));
}

IOPageTableObject::~IOPageTableObject() {
    CdtNode* shadows = shadow_slots();
    for (std::size_t i = 0; i < 512; ++i) {
        if (shadows[i].is_io_pt_shadow()) {
            cdt_remove_and_reparent(&shadows[i]);
        }
    }
    IoPageTable* hw = hw_table();
    hw->clear();
    iommu::clflush_range(hw, sizeof(IoPageTable));

    if (domain_id_ != 0) {
        if (iommu::is_enabled()) {
            iommu::defer_free_domain_id(domain_id_);
        }
        domain_id_ = 0;
    }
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
    (*hw)[idx].set(child_iopt->phys_addr(), IoPageTableEntry::READ | IoPageTableEntry::WRITE);
    iommu::clflush_range(&(*hw)[idx], sizeof(IoPageTableEntry));
    if (iommu::is_caching_mode()) {
        iommu::mark_iotlb_flush_pending();
    }
    iommu::mark_wbf_pending();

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
        !frame_slot->rights().has_object(ObjectRights::Memory::READ)) {
        return SYS_ERR_PERM;
    }
    if ((io_map_flags & IoMapFrameFlags::WRITE) &&
        !frame_slot->rights().has_object(ObjectRights::Memory::WRITE)) {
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

    std::uintptr_t target_phys = frame->phys_base + page_offset * 4096ULL;
    (*hw)[idx].set(target_phys, pte_flags);
    iommu::clflush_range(&(*hw)[idx], sizeof(IoPageTableEntry));
    if (iommu::is_caching_mode()) {
        iommu::mark_iotlb_flush_pending();
    }
    iommu::mark_wbf_pending();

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
            std::uint16_t did = iommu::allocate_domain_id();
            if (did == 0) return false;
            domain_id_ = did;
        } else {
            domain_id_ = 1;
        }
    }
    ++bound_group_count_;
    return true;
}

void IOPageTableObject::release_domain_id_for_unbind() {
    if (bound_group_count_ == 0) return;
    --bound_group_count_;
    if (bound_group_count_ == 0 && domain_id_ != 0) {
        if (iommu::is_enabled()) {
            iommu::defer_free_domain_id(domain_id_);
        }
        domain_id_ = 0;
    }
}

void io_pt_shadow_release(CdtNode* node) {
    if (!node || !node->is_io_pt_shadow()) return;

    std::size_t idx = node->pt_shadow_index();
    IOPageTableObject* child = node->take_shadow_child_iopt();

    if (idx < 512) {
        CdtNode* shadow_base = node - idx;
        auto* hw = std::launder(reinterpret_cast<IoPageTable*>(
            reinterpret_cast<std::uintptr_t>(shadow_base) - IOPageTableObject::SHADOW_OFFSET));
        if ((*hw)[idx].isPresent()) {
            (*hw)[idx].clear();
            iommu::clflush_range(&(*hw)[idx], sizeof(IoPageTableEntry));
            iommu::mark_iotlb_flush_pending();
        }
    }

    node->cdt_parent       = nullptr;
    node->cdt_next_sibling = nullptr;
    node->flags            = 0;
    node->set_first_child(nullptr);

    if (child) {
        child->release();
    }
}

} // namespace oz
