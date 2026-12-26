#include "core/mem/PageTableObject.hpp"
#include "core/mem/ShadowedPagingOps.hpp"
#include "core/cap/Capability.hpp"
#include <oz/SyscallNumbers.hpp>
#include "core/sched/CpuLocal.hpp"
#include "core/device/PciDevice.hpp"
#include "core/Kernel.hpp"
#include "hardware/x86_64.hpp"
#include <memory>

namespace oz {

namespace {

struct CpuTableShadowTraits {
    using Body       = PageTableObject::TableBody;
    using HwTable    = PageTable;
    using HwFlags    = PageFlags;
    using Shadow     = PageTableObject::TableShadow;
    using ShadowData = RefPtr<PageTableObject>;

    static constexpr CapType     SHADOW_CAP_TYPE = CapType::PtTableShadow;
    static constexpr std::size_t ENTRY_COUNT     = PageTable::ENTRY_COUNT;

    static bool is_shadow_present(const Shadow& s) { return s.is_pt_table_shadow(); }
    static bool is_shadow_link(const CdtLink* link) { return link->is_pt_table_shadow(); }
    static void hw_map_entry(HwTable* hw, std::size_t idx, PhysFrame target_phys, HwFlags flags) {
        (*hw)[idx].set(target_phys, flags);
    }
    static void hw_unmap_entry(HwTable* hw, std::size_t idx) {
        if ((*hw)[idx].isPresent()) {
            (*hw)[idx].clear();
            mark_tlb_flush_pending();
        }
    }
};

struct CpuFrameShadowTraits {
    using Body       = PageTableObject::FrameBody;
    using HwTable    = PageTable;
    using HwFlags    = PageFlags;
    using Shadow     = PageTableObject::FrameShadow;
    using ShadowData = RefPtr<PciDeviceEntry>;

    static constexpr CapType     SHADOW_CAP_TYPE = CapType::PtFrameShadow;
    static constexpr std::size_t ENTRY_COUNT     = PageTable::ENTRY_COUNT;

    static bool is_shadow_present(const Shadow& s) { return s.is_pt_frame_shadow(); }
    static bool is_shadow_link(const CdtLink* link) { return link->is_pt_frame_shadow(); }
    static void hw_map_entry(HwTable* hw, std::size_t idx, PhysFrame target_phys, HwFlags flags) {
        (*hw)[idx].set(target_phys, flags);
    }
    static void hw_unmap_entry(HwTable* hw, std::size_t idx) {
        if ((*hw)[idx].isPresent()) {
            (*hw)[idx].clear();
            mark_tlb_flush_pending();
        }
    }
};

} // namespace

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
        PageTable& hw = table_body()->hw;
        for (std::size_t i = 256; i < 512; ++i) {
            hw[i].clear();
        }
    }
    if (level_ == 1) {
        std::destroy_at(frame_body());
    } else {
        std::destroy_at(table_body());
    }
}

void PageTableObject::evict_pml4_from_cr3() {
    if ((x86_64::readCR3() & ~PAGE_MASK) == hw_phys_.raw()) {
        Kernel::instance().getKernelSpace().activate();
    }
}

int PageTableObject::map_child_table(std::size_t idx, CapSlot* child_slot) {
    if (level_ == 1 || !child_slot) return SYS_ERR_INVALID;
    const auto* child = child_slot->as<PageTableData>();
    if (!child) return SYS_ERR_INVALID;

    auto* child_pt = child->self_pt.get();
    if (!child_pt || level_ != child_pt->level() + 1) return SYS_ERR_INVALID;

    std::size_t valid_idx = 0;
    if (!validate_index(idx, valid_idx)) return SYS_ERR_INVALID;

    // Intermediate page table entries stay Present | User | Writable (no NX propagation);
    // effective R/W/X/CacheDisable permissions are enforced solely at L1 leaf frames.
    PageFlags pflags = PageFlags::Present | PageFlags::User | PageFlags::Writable;

    return ShadowedPagingOps<CpuTableShadowTraits>::map_shadow_entry(
        &table_body()->hw, table_shadow_slots(), valid_idx,
        child_pt->phys_addr(), pflags, child_slot, child->self_pt);
}

int PageTableObject::map_frame(std::size_t pt_idx, CapSlot* frame_slot, std::uint64_t page_offset, std::uint64_t req_flags) {
    std::size_t valid_idx = 0;
    if (level_ != 1 || !frame_slot || !validate_index(pt_idx, valid_idx)) return SYS_ERR_INVALID;
    if ((req_flags & ~(MapFrameFlags::WRITABLE | MapFrameFlags::EXECUTABLE | MapFrameFlags::NO_CACHE)) != 0) {
        return SYS_ERR_INVALID;
    }
    auto frame_opt = CapSlotRefOf<FrameData>::try_from(frame_slot);
    if (!frame_opt) return SYS_ERR_INVALID;
    auto frame = *frame_opt;
    if (!frame.has_right(ObjectRights::Memory::READ)) {
        return SYS_ERR_PERM;
    }
    if (page_offset >= frame->page_count) return SYS_ERR_INVALID;

    PageTable* hw = &frame_body()->hw;
    FrameShadow* slots = frame_shadow_slots();
    if (ShadowedPagingOps<CpuFrameShadowTraits>::is_occupied(hw, slots, valid_idx)) {
        return SYS_ERR_BUSY;
    }

    if ((req_flags & MapFrameFlags::WRITABLE) && !frame.has_right(ObjectRights::Memory::WRITE)) {
        return SYS_ERR_PERM;
    }
    if ((req_flags & MapFrameFlags::EXECUTABLE) && !frame.has_right(ObjectRights::Memory::EXECUTE)) {
        return SYS_ERR_PERM;
    }
    if ((req_flags & MapFrameFlags::NO_CACHE) && !frame.has_right(ObjectRights::Memory::NOCACHE)) {
        return SYS_ERR_PERM;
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
        return SYS_ERR_INVALID;
    }

    return ShadowedPagingOps<CpuFrameShadowTraits>::map_shadow_entry(
        hw, slots, valid_idx, target_phys, pflags, frame_slot, frame->owner_device);
}

int PageTableObject::unmap_entry(std::size_t idx) {
    std::size_t valid_idx = 0;
    if (!validate_index(idx, valid_idx)) return SYS_ERR_INVALID;
    if (level_ == 1) {
        return ShadowedPagingOps<CpuFrameShadowTraits>::unmap_shadow_entry(
            frame_shadow_slots(), valid_idx);
    }
    return ShadowedPagingOps<CpuTableShadowTraits>::unmap_shadow_entry(
        table_shadow_slots(), valid_idx);
}

void pt_table_shadow_release(CdtLink* link) {
    ShadowedPagingOps<CpuTableShadowTraits>::release_shadow_node(link);
}

void pt_frame_shadow_release(CdtLink* link) {
    ShadowedPagingOps<CpuFrameShadowTraits>::release_shadow_node(link);
}

} // namespace oz
