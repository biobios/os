#include "core/mem/PageTableObject.hpp"
#include "core/cap/Capability.hpp"
#include <oz/SyscallNumbers.hpp>
#include "core/sched/CpuLocal.hpp"
#include "core/device/PciDevice.hpp"
#include "core/ipc/Endpoint.hpp"
#include "core/ipc/Notification.hpp"
#include "core/device/IRQHandler.hpp"
#include "core/Kernel.hpp"
#include "hardware/x86_64.hpp"
#include <memory>

namespace oz {

void mark_tlb_flush_pending() {
    get_cpu_local().tlb_flush_pending = true;
}

void flush_tlb_if_pending() {
    CpuLocal& cpu = get_cpu_local();
    if (cpu.tlb_flush_pending) {
        x86_64::writeCR3(x86_64::readCR3());
        cpu.tlb_flush_pending = false;
    }
}

PageTableObject::PageTableObject(PhysFrame hw_phys, std::uint8_t level)
    : ObjectHeader(KernelObjectKind::PageTableObject),
      hw_phys_(hw_phys),
      level_(level) {
    if (level_ == 1) {
        auto* b = std::construct_at(phys_to_virt<FrameBody>(hw_phys_));
        b->hw.clear();
    } else {
        auto* b = std::construct_at(phys_to_virt<TableBody>(hw_phys_));
        b->hw.clear();
        if (level_ == 4) {
            PageTable* master = getMasterPML4();
            if (master) {
                for (std::size_t i = 256; i < 512; ++i) {
                    b->hw[i] = (*master)[i];
                }
            }
        }
    }
}

PageTableObject::~PageTableObject() {
    if (level_ == 4) {
        evict_pml4_from_cr3();
    }
    if (level_ == 1) {
        FrameShadow* shadows = frame_shadow_slots();
        for (std::size_t i = 0; i < 512; ++i) {
            if (shadows[i].is_pt_frame_shadow()) {
                cdt_remove_and_reparent(&shadows[i]);
            }
        }
        frame_body()->hw.clear();
        std::destroy_at(frame_body());
    } else {
        std::size_t limit = (level_ == 4) ? 256 : 512;
        TableShadow* shadows = table_shadow_slots();
        for (std::size_t i = 0; i < limit; ++i) {
            if (shadows[i].is_pt_table_shadow()) {
                cdt_remove_and_reparent(&shadows[i]);
            }
        }
        table_body()->hw.clear();
        std::destroy_at(table_body());
    }
}

void PageTableObject::evict_pml4_from_cr3() {
    if ((x86_64::readCR3() & ~PAGE_MASK) == hw_phys_.raw()) {
        Kernel::instance().getKernelSpace().activate();
    }
}

int PageTableObject::map_child_table(std::uint64_t idx, CapSlotPtr child_slot) {
    if (level_ == 1 || !child_slot) return static_cast<int>(SYS_ERR_INVALID);
    auto child = TypedCap<PageTableData>::from(child_slot);
    if (!child) return static_cast<int>(SYS_ERR_INVALID);

    auto* child_pt = child->self_pt;
    if (!child_pt || level_ != child_pt->level() + 1) return static_cast<int>(SYS_ERR_INVALID);
    if (level_ == 4 && idx >= 256) return static_cast<int>(SYS_ERR_INVALID);
    if (idx >= 512) return static_cast<int>(SYS_ERR_INVALID);

    PageTable* hw = &table_body()->hw;
    TableShadow* shadow = &table_shadow_slots()[idx];
    if ((*hw)[idx].isPresent() || shadow->is_pt_table_shadow()) {
        return static_cast<int>(SYS_ERR_BUSY);
    }

    // Intermediate page table entries stay Present | User | Writable (no NX propagation);
    // effective R/W/X/CacheDisable permissions are enforced solely at L1 leaf frames.
    PageFlags pflags = PageFlags::Present | PageFlags::User | PageFlags::Writable;

    child_pt->add_ref();
    (*hw)[idx].set(child_pt->phys_addr(), pflags);

    shadow->init_leaf(CapType::PtTableShadow, static_cast<std::uint16_t>(idx), child_pt);
    cdt_insert_child(child_slot, shadow);

    return 0;
}

int PageTableObject::map_frame(std::uint64_t pt_idx, CapSlotPtr frame_slot, std::uint64_t page_offset, std::uint64_t req_flags) {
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

    PageTable* hw = &frame_body()->hw;
    FrameShadow* shadow = &frame_shadow_slots()[pt_idx];
    if ((*hw)[pt_idx].isPresent() || shadow->is_pt_frame_shadow()) {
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

    PhysFrame base_frame{};
    PhysFrame target_phys{};
    if (!PhysFrame::try_from_raw(frame->phys_base, base_frame) ||
        !base_frame.try_next(page_offset, target_phys)) {
        return static_cast<int>(SYS_ERR_INVALID);
    }
    (*hw)[pt_idx].set(target_phys, pflags);

    PciDeviceEntry* owner_dev = frame->owner_device;
    if (owner_dev != nullptr) {
        owner_dev->add_ref();
    }
    shadow->init_leaf(CapType::PtFrameShadow, static_cast<std::uint16_t>(pt_idx), owner_dev);
    cdt_insert_child(frame_slot, shadow);

    return 0;
}

int PageTableObject::unmap_entry(std::size_t idx) {
    if (idx >= 512 || (level_ == 4 && idx >= 256)) return static_cast<int>(SYS_ERR_INVALID);
    if (level_ == 1) {
        FrameShadow* shadow = &frame_shadow_slots()[idx];
        if (!shadow->is_pt_frame_shadow()) {
            return static_cast<int>(SYS_ERR_INVALID);
        }
        cdt_remove_and_reparent(shadow);
    } else {
        TableShadow* shadow = &table_shadow_slots()[idx];
        if (!shadow->is_pt_table_shadow()) {
            return static_cast<int>(SYS_ERR_INVALID);
        }
        cdt_remove_and_reparent(shadow);
    }
    return 0;
}

void pt_table_shadow_release(CdtLink* link) {
    if (!link || !link->is_pt_table_shadow()) return;
    auto* node = reinterpret_cast<PageTableObject::TableShadow*>(link);

    std::size_t idx = node->pt_shadow_index();
    PageTableObject* child_pt = node->take_data();

    if (idx < 512) {
        PageTable* hw = PageTableObject::TableBody::hw_from_shadow_node(node, idx);
        if ((*hw)[idx].isPresent()) {
            (*hw)[idx].clear();
            mark_tlb_flush_pending();
        }
    }

    node->reset_leaf();

    if (child_pt) {
        child_pt->release();
    }
}

void pt_frame_shadow_release(CdtLink* link) {
    if (!link || !link->is_pt_frame_shadow()) return;
    auto* node = reinterpret_cast<PageTableObject::FrameShadow*>(link);

    std::size_t idx = node->pt_shadow_index();
    PciDeviceEntry* owner_dev = node->take_data();

    if (idx < 512) {
        PageTable* hw = PageTableObject::FrameBody::hw_from_shadow_node(node, idx);
        if ((*hw)[idx].isPresent()) {
            (*hw)[idx].clear();
            mark_tlb_flush_pending();
        }
    }

    node->reset_leaf();

    if (owner_dev) {
        owner_dev->release_ref();
    }
}

} // namespace oz
