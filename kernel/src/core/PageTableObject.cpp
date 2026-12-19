#include "core/PageTableObject.hpp"
#include <oz/SyscallNumbers.hpp>
#include "core/DeviceManager.hpp"
#include "core/Thread.hpp"
#include "core/Endpoint.hpp"
#include "core/Notification.hpp"
#include "core/IRQHandler.hpp"
#include "core/Kernel.hpp"
#include "hardware/x86_64.hpp"
#include <memory>

namespace oz {

bool g_tlb_flush_pending = false;

void flush_tlb_if_pending() {
    if (g_tlb_flush_pending) {
        x86_64::writeCR3(x86_64::readCR3());
        g_tlb_flush_pending = false;
    }
}

PageTableObject::PageTableObject(std::uintptr_t hw_phys, std::uint8_t level)
    : ObjectHeader(KernelObjectKind::PageTableObject),
      hw_phys_(hw_phys & ~0xFFFULL),
      level_(level) {
    PageTable* hw = std::construct_at(reinterpret_cast<PageTable*>(hw_phys_ + DIRECT_MAP_OFFSET));
    hw->clear();
    if (level_ == 4) {
        PageTable* master = getMasterPML4();
        if (master) {
            for (std::size_t i = 256; i < 512; ++i) {
                (*hw)[i] = (*master)[i];
            }
        }
    }
    std::construct_at(reinterpret_cast<ShadowSlotArray*>(hw_phys_ + DIRECT_MAP_OFFSET + SHADOW_OFFSET));
}

PageTableObject::~PageTableObject() {
    if (level_ == 4) {
        evict_pml4_from_threads_and_cr3();
    }
    std::size_t limit = (level_ == 4) ? 256 : 512;
    CdtNode* shadows = shadow_slots();
    for (std::size_t i = 0; i < limit; ++i) {
        if (shadows[i].is_pt_shadow()) {
            cdt_remove_and_reparent(&shadows[i]);
        }
    }
    hw_table()->clear();
}

void PageTableObject::evict_pml4_from_threads_and_cr3() {
    std::uintptr_t my_phys = phys_addr();
    for_each_registered_thread([my_phys](Thread* t) {
        if (t && t->pml4_phys.get() == my_phys) {
            t->pml4_phys = PhysicalAddressProvider::nullPhysicalAddress<PageTable>();
        }
    });
    if ((x86_64::readCR3() & ~0xFFFULL) == (my_phys & ~0xFFFULL)) {
        Kernel::instance().getKernelSpace().activate();
    }
}

int PageTableObject::map_child_table(std::uint64_t idx, Capability* child_slot) {
    if (!child_slot) return static_cast<int>(SYS_ERR_INVALID);
    auto child = TypedCap<PageTableData>::from(child_slot);
    if (!child) return static_cast<int>(SYS_ERR_INVALID);

    auto* child_pt = child->self_pt;
    if (!child_pt || level_ != child_pt->level() + 1) return static_cast<int>(SYS_ERR_INVALID);
    if (level_ == 4 && idx >= 256) return static_cast<int>(SYS_ERR_INVALID);
    if (idx >= 512) return static_cast<int>(SYS_ERR_INVALID);

    PageTable* hw = hw_table();
    CdtNode* shadow = &shadow_slots()[idx];
    if ((*hw)[idx].isPresent() || shadow->is_pt_shadow()) {
        return static_cast<int>(SYS_ERR_BUSY);
    }

    // Intermediate page table entries stay Present | User | Writable (no NX propagation);
    // effective R/W/X/CacheDisable permissions are enforced solely at L1 leaf frames.
    PageFlags pflags = PageFlags::Present | PageFlags::User | PageFlags::Writable;

    child_pt->add_ref();
    (*hw)[idx].set(child_pt->phys_addr(), pflags);

    shadow->init_internal_node(CapType::PtShadow, static_cast<std::uint16_t>(idx));
    cdt_insert_child(child_slot, shadow);
    shadow->set_shadow_child_pt(child_pt);

    return 0;
}

int PageTableObject::map_frame(std::uint64_t pt_idx, Capability* frame_slot, std::uint64_t page_offset, std::uint64_t req_flags) {
    if (level_ != 1 || pt_idx >= 512 || !frame_slot) return static_cast<int>(SYS_ERR_INVALID);
    if ((req_flags & ~(MapFrameFlags::WRITABLE | MapFrameFlags::EXECUTABLE | MapFrameFlags::NO_CACHE)) != 0) {
        return static_cast<int>(SYS_ERR_INVALID);
    }
    auto frame = TypedCap<FrameData>::from(frame_slot);
    if (!frame) return static_cast<int>(SYS_ERR_INVALID);
    if (!frame.has_right(ObjectRights::Memory::READ)) {
        return static_cast<int>(SYS_ERR_PERM);
    }
    if (page_offset >= frame->page_count) return static_cast<int>(SYS_ERR_INVALID);

    PageTable* hw = hw_table();
    CdtNode* shadow = &shadow_slots()[pt_idx];
    if ((*hw)[pt_idx].isPresent() || shadow->is_pt_shadow()) {
        return static_cast<int>(SYS_ERR_BUSY);
    }

    if ((req_flags & MapFrameFlags::WRITABLE) && !frame.has_right(ObjectRights::Memory::WRITE)) {
        return static_cast<int>(SYS_ERR_PERM);
    }
    if ((req_flags & MapFrameFlags::EXECUTABLE) && !frame.has_right(ObjectRights::Memory::EXECUTE)) {
        return static_cast<int>(SYS_ERR_PERM);
    }
    if ((req_flags & MapFrameFlags::NO_CACHE) && !frame.has_right(ObjectRights::Memory::NOCACHE)) {
        return static_cast<int>(SYS_ERR_PERM);
    }

    PageFlags pflags = PageFlags::Present | PageFlags::User;
    if (req_flags & MapFrameFlags::WRITABLE) {
        pflags = pflags | PageFlags::Writable;
    }
    if (!(req_flags & MapFrameFlags::EXECUTABLE)) {
        pflags = pflags | PageFlags::NoExecute;
    }
    if ((frame->frame_flags & FRAME_FLAG_IS_DEVICE) ||
        !frame.has_right(ObjectRights::Memory::CACHED) ||
        (req_flags & MapFrameFlags::NO_CACHE)) {
        pflags = pflags | PageFlags::CacheDisable;
    }

    std::uintptr_t target_phys = frame->phys_base + page_offset * 4096ULL;
    (*hw)[pt_idx].set(target_phys, pflags);

    shadow->init_internal_node(CapType::PtShadow, static_cast<std::uint16_t>(pt_idx));
    cdt_insert_child(frame_slot, shadow);
    if (frame->owner_device != nullptr) {
        frame->owner_device->add_ref();
        shadow->set_shadow_owner_device(frame->owner_device);
    } else {
        shadow->set_shadow_child_pt(nullptr);
    }

    return 0;
}

int PageTableObject::unmap_entry(std::size_t idx) {
    if (idx >= 512 || (level_ == 4 && idx >= 256)) return static_cast<int>(SYS_ERR_INVALID);
    CdtNode* shadow = &shadow_slots()[idx];
    if (!shadow->is_pt_shadow()) {
        return static_cast<int>(SYS_ERR_INVALID);
    }
    cdt_remove_and_reparent(shadow);
    return 0;
}

void pt_shadow_release(CdtNode* node) {
    if (!node || !node->is_pt_shadow()) return;

    std::size_t idx = node->pt_shadow_index();
    PciDeviceEntry* owner_dev = nullptr;
    PageTableObject* child_pt = nullptr;
    if (node->has_shadow_owner_device()) {
        owner_dev = node->take_shadow_owner_device();
    } else {
        child_pt = node->take_shadow_child_pt();
    }

    if (idx < 512) {
        CdtNode* shadow_base = node - idx;
        auto* hw = std::launder(reinterpret_cast<PageTable*>(
            reinterpret_cast<std::uintptr_t>(shadow_base) - PageTableObject::SHADOW_OFFSET));
        if ((*hw)[idx].isPresent()) {
            (*hw)[idx].clear();
            mark_tlb_flush_pending();
        }
    }

    node->cdt_parent       = nullptr;
    node->cdt_next_sibling = nullptr;
    node->flags            = 0;
    node->set_first_child(nullptr);

    if (owner_dev) {
        owner_dev->release_ref();
    }
    if (child_pt) {
        child_pt->release();
    }
}

} // namespace oz
