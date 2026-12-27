#include "core/mem/PageTableObject.hpp"
#include "core/mem/RamObject.hpp"
#include "core/mem/ShadowedPagingOps.hpp"
#include "core/cap/Capability.hpp"
#include <oz/SyscallNumbers.hpp>
#include "core/sched/CpuLocal.hpp"
#include "core/device/DeviceManager.hpp"
#include "core/device/PciDevice.hpp"
#include "core/Kernel.hpp"
#include "arch/x86_64/MmuOps.hpp"
#include <atomic>
#include <memory>

namespace oz {

namespace {

std::atomic<std::uint32_t> g_inflight_frame_shootdowns{0};

ByteSpinlock& cdt_lock_for_frame_owner(const FrameOwnerRef& owner) noexcept {
    if (owner.is_ram()) {
        return owner.ram()->children_root_ptr()->cdt_lock();
    }
    if (owner.is_device()) {
        return DeviceManager::instance().device_cdt_lock();
    }
    return boot_frame_cdt_root_ptr()->cdt_lock();
}

struct CpuTableShadowTraits {
    using Owner      = PageTableObject;
    using HwTable    = PageTable;
    using HwFlags    = PageFlags;
    using Shadow     = PageTableObject::TableShadow;
    using ShadowData = RefPtr<PageTableObject>;

    static constexpr CapType     SHADOW_CAP_TYPE = CapType::PtTableShadow;
    static constexpr std::size_t ENTRY_COUNT     = PageTable::ENTRY_COUNT;

    static bool is_shadow_present(const Shadow& s) { return s.is_pt_table_shadow(); }
    static bool is_shadow_link(const CdtLink* link) { return link->is_pt_table_shadow(); }
    static Owner* owner_from_shadow_node(Shadow* node, std::size_t idx) {
        return PageTableObject::from_table_shadow(node, idx);
    }
    static HwTable* hw_from_owner(Owner* owner) { return owner->hw_table(); }
    static ByteSpinlock& cdt_lock_for_shadow_data(const ShadowData& data) noexcept {
        return data->cdt_lock();
    }
    static void hw_map_entry(HwTable* hw, std::size_t idx, PhysFrame target_phys, HwFlags flags) {
        (*hw)[idx].set(target_phys, flags);
    }
    static bool hw_unmap_entry(HwTable* hw, std::size_t idx) {
        if ((*hw)[idx].isPresent()) {
            (*hw)[idx].clear();
            mark_tlb_flush_pending();
            return true;
        }
        return false;
    }
    static void after_unmap_unlocked() noexcept {
        flush_tlb_if_pending();
    }
};

struct CpuFrameShadowTraits {
    using Owner      = PageTableObject;
    using HwTable    = PageTable;
    using HwFlags    = PageFlags;
    using Shadow     = PageTableObject::FrameShadow;
    using ShadowData = FrameOwnerRef;

    static constexpr CapType     SHADOW_CAP_TYPE = CapType::PtFrameShadow;
    static constexpr std::size_t ENTRY_COUNT     = PageTable::ENTRY_COUNT;

    static bool is_shadow_present(const Shadow& s) { return s.is_pt_frame_shadow(); }
    static bool is_shadow_link(const CdtLink* link) { return link->is_pt_frame_shadow(); }
    static Owner* owner_from_shadow_node(Shadow* node, std::size_t idx) {
        return PageTableObject::from_frame_shadow(node, idx);
    }
    static HwTable* hw_from_owner(Owner* owner) { return owner->hw_table(); }
    static ByteSpinlock& cdt_lock_for_shadow_data(const ShadowData& data) noexcept {
        return cdt_lock_for_frame_owner(data);
    }
    static void hw_map_entry(HwTable* hw, std::size_t idx, PhysFrame target_phys, HwFlags flags) {
        (*hw)[idx].set(target_phys, flags);
    }
    static bool hw_unmap_entry(HwTable* hw, std::size_t idx) {
        if ((*hw)[idx].isPresent()) {
            begin_inflight_frame_shootdown();
            (*hw)[idx].clear();
            mark_tlb_flush_pending();
            return true;
        }
        return false;
    }
    static void after_unmap_unlocked() noexcept {
        flush_tlb_if_pending();
        end_inflight_frame_shootdown();
    }
};

} // namespace

void begin_inflight_frame_shootdown() noexcept {
    std::uint32_t prev = g_inflight_frame_shootdowns.fetch_add(1, std::impl::memory_order::acq_rel);
    if (prev == 0xFFFFFFFFu) {
        kernel_panic("g_inflight_frame_shootdowns overflow");
    }
}

void end_inflight_frame_shootdown() noexcept {
    std::uint32_t prev = g_inflight_frame_shootdowns.fetch_sub(1, std::impl::memory_order::release);
    if (prev == 0) {
        kernel_panic("g_inflight_frame_shootdowns underflow");
    }
}

std::uint32_t inflight_frame_shootdown_count() noexcept {
    return g_inflight_frame_shootdowns.load(std::impl::memory_order::acquire);
}

PageTableObject* PageTableObject::from_table_shadow(TableShadow* node, std::size_t idx) noexcept {
    TableShadow* base = node - idx;
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
    constexpr std::size_t off = __builtin_offsetof(PageTableObject, shadow_);
#pragma GCC diagnostic pop
    return std::launder(reinterpret_cast<PageTableObject*>(
        reinterpret_cast<std::uintptr_t>(base) - off));
}

PageTableObject* PageTableObject::from_frame_shadow(FrameShadow* node, std::size_t idx) noexcept {
    FrameShadow* base = node - idx;
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
    constexpr std::size_t off = __builtin_offsetof(PageTableObject, shadow_);
#pragma GCC diagnostic pop
    return std::launder(reinterpret_cast<PageTableObject*>(
        reinterpret_cast<std::uintptr_t>(base) - off));
}

void mark_tlb_flush_pending() {
    get_cpu_local().tlb_flush_pending = true;
}

void flush_tlb_if_pending() {
    CpuLocal& cpu = get_cpu_local();
    if (cpu.tlb_flush_pending) {
        arch::flush_current_tlb();
        cpu.tlb_flush_pending = false;
    }
}

PageTableObject::PageTableObject(PhysFrame hw_phys, std::uint8_t level)
    : ObjectHeader(KernelObjectKind::PageTableObject),
      hw_phys_(hw_phys),
      level_(level),
      state_lock_(LockRank::Rank2_ObjectState, "pt_state",
                  static_cast<std::uint8_t>(LockSubRank::PageTableL4 + (level <= 4 ? (4 - level) : 0))) {
    PageTable* hw = std::construct_at(phys_to_virt<PageTable>(hw_phys_));
    hw->clear();
    if (level_ == 1) {
        std::construct_at(&shadow_.frame_slots);
    } else {
        std::construct_at(&shadow_.table_slots);
        if (level_ == 4) {
            PageTable* master = getMasterPML4();
            if (master) {
                for (std::size_t i = 256; i < 512; ++i) {
                    (*hw)[i] = (*master)[i];
                }
            }
        }
    }
}

PageTableObject::~PageTableObject() {
    if (level_ == 4) {
        evict_pml4_from_cr3();
        PageTable* hw = hw_table();
        for (std::size_t i = 256; i < 512; ++i) {
            (*hw)[i].clear();
        }
    }
    if (level_ == 1) {
        std::destroy_at(&shadow_.frame_slots);
    } else {
        std::destroy_at(&shadow_.table_slots);
    }
    std::destroy_at(hw_table());
}

void PageTableObject::evict_pml4_from_cr3() {
    if (arch::is_address_space_active(hw_phys_)) {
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

    SpinlockGuard g_pt(state_lock_);
    return ShadowedPagingOps<CpuTableShadowTraits>::map_shadow_entry_locked(
        hw_table(), table_shadow_slots(), valid_idx,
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

    PageTable* hw = hw_table();
    FrameShadow* slots = frame_shadow_slots();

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

    FrameOwnerRef owner_ref = frame->owner_device
        ? FrameOwnerRef(frame->owner_device)
        : (frame->owner_ram ? FrameOwnerRef(frame->owner_ram) : FrameOwnerRef{});

    SpinlockGuard g_pt(state_lock_);
    return ShadowedPagingOps<CpuFrameShadowTraits>::map_shadow_entry_locked(
        hw, slots, valid_idx, target_phys, pflags, frame_slot, std::move(owner_ref));
}

int PageTableObject::unmap_entry(std::size_t idx) {
    std::size_t valid_idx = 0;
    if (!validate_index(idx, valid_idx)) return SYS_ERR_INVALID;
    if (level_ == 1) {
        return ShadowedPagingOps<CpuFrameShadowTraits>::unmap_shadow_entry(
            this, frame_shadow_slots(), valid_idx);
    }
    return ShadowedPagingOps<CpuTableShadowTraits>::unmap_shadow_entry(
        this, table_shadow_slots(), valid_idx);
}

void pt_table_shadow_release(CdtLink* link) {
    ShadowedPagingOps<CpuTableShadowTraits>::release_shadow_node(link);
}

void pt_frame_shadow_release(CdtLink* link) {
    ShadowedPagingOps<CpuFrameShadowTraits>::release_shadow_node(link);
}

} // namespace oz
