#include "core/mem/IOPageTableObject.hpp"
#include "core/mem/RamObject.hpp"
#include "core/mem/ShadowedPagingOps.hpp"
#include "core/cap/Capability.hpp"
#include "core/device/DeviceManager.hpp"
#include <oz/ErrorCodes.hpp>
#include <oz/SyscallNumbers.hpp>
#include "hardware/IOMMU.hpp"
#include <memory>
#include <utility>

namespace oz {

namespace {

ByteSpinlock& cdt_lock_for_io_frame_owner(const FrameOwnerRef& owner) noexcept {
    if (owner.is_ram()) {
        return owner.ram()->children_root_ptr()->cdt_lock();
    }
    if (owner.is_device()) {
        return DeviceManager::instance().device_cdt_lock();
    }
    return boot_frame_cdt_root_ptr()->cdt_lock();
}

struct IoPtShadowTraits {
    using Owner      = IOPageTableObject;
    using HwTable    = IoPageTable;
    using HwFlags    = std::uint64_t;
    using Shadow     = IOPageTableObject::TableShadow;
    using ShadowData = RefPtr<IOPageTableObject>;

    static constexpr CapType     SHADOW_CAP_TYPE = CapType::IoPtShadow;
    static constexpr std::size_t ENTRY_COUNT     = IoPageTable::ENTRY_COUNT;

    static bool is_shadow_present(const Shadow& s) { return s.is_io_pt_shadow(); }
    static bool is_shadow_link(const CdtLink* link) { return link->is_io_pt_shadow(); }
    static Owner* owner_from_shadow_node(Shadow* node, std::size_t idx) {
        return IOPageTableObject::from_table_shadow(node, idx);
    }
    static HwTable* hw_from_owner(Owner* owner) { return owner->hw_table(); }
    static ByteSpinlock& cdt_lock_for_shadow_data(const ShadowData& data) noexcept {
        return data->cdt_lock();
    }
    static void hw_map_entry(HwTable* hw, std::size_t idx, PhysFrame target_phys, HwFlags flags) {
        hw->map_entry(idx, target_phys, flags);
    }
    static bool hw_unmap_entry(HwTable* hw, std::size_t idx) {
        if ((*hw)[idx].isPresent()) {
            hw->unmap_entry(idx);
            return true;
        }
        return false;
    }
    struct UnmapContext {};
    static void prepare_unmap_locked(Owner*, std::size_t, const ShadowData&, UnmapContext&) noexcept {}
    static void after_unmap_unlocked(UnmapContext&) noexcept {}
};

struct IoPtFrameShadowTraits {
    using Owner      = IOPageTableObject;
    using HwTable    = IoPageTable;
    using HwFlags    = std::uint64_t;
    using Shadow     = IOPageTableObject::FrameShadow;
    using ShadowData = FrameOwnerRef;

    static constexpr CapType     SHADOW_CAP_TYPE = CapType::IoPtFrameShadow;
    static constexpr std::size_t ENTRY_COUNT     = IoPageTable::ENTRY_COUNT;

    static bool is_shadow_present(const Shadow& s) { return s.is_io_pt_frame_shadow(); }
    static bool is_shadow_link(const CdtLink* link) { return link->is_io_pt_frame_shadow(); }
    static Owner* owner_from_shadow_node(Shadow* node, std::size_t idx) {
        return IOPageTableObject::from_frame_shadow(node, idx);
    }
    static HwTable* hw_from_owner(Owner* owner) { return owner->hw_table(); }
    static ByteSpinlock& cdt_lock_for_shadow_data(const ShadowData& data) noexcept {
        return cdt_lock_for_io_frame_owner(data);
    }
    static void hw_map_entry(HwTable* hw, std::size_t idx, PhysFrame target_phys, HwFlags flags) {
        hw->map_entry(idx, target_phys, flags);
    }
    static bool hw_unmap_entry(HwTable* hw, std::size_t idx) {
        if ((*hw)[idx].isPresent()) {
            hw->unmap_entry(idx);
            return true;
        }
        return false;
    }
    struct UnmapContext {};
    static void prepare_unmap_locked(Owner*, std::size_t, const ShadowData&, UnmapContext&) noexcept {}
    static void after_unmap_unlocked(UnmapContext&) noexcept {}
};

} // namespace

IOPageTableObject* IOPageTableObject::from_table_shadow(TableShadow* node, std::size_t idx) noexcept {
    TableShadow* base = node - idx;
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
    constexpr std::size_t off = __builtin_offsetof(IOPageTableObject, shadow_);
#pragma GCC diagnostic pop
    return std::launder(reinterpret_cast<IOPageTableObject*>(
        reinterpret_cast<std::uintptr_t>(base) - off));
}

IOPageTableObject* IOPageTableObject::from_frame_shadow(FrameShadow* node, std::size_t idx) noexcept {
    FrameShadow* base = node - idx;
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
    constexpr std::size_t off = __builtin_offsetof(IOPageTableObject, shadow_);
#pragma GCC diagnostic pop
    return std::launder(reinterpret_cast<IOPageTableObject*>(
        reinterpret_cast<std::uintptr_t>(base) - off));
}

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
      level_(level),
      state_lock_(LockRank::Rank2_ObjectState, "iopt_state",
                  static_cast<std::uint8_t>(LockSubRank::IOPtBase +
                      (level <= iommu::pt_levels() ? (iommu::pt_levels() - level) : 0))) {
    IoPageTable* hw = std::construct_at(phys_to_virt<IoPageTable>(hw_phys_));
    hw->clear_all();
    if (level_ == 1) {
        std::construct_at(&shadow_.frame_slots);
    } else {
        std::construct_at(&shadow_.table_slots);
    }
}

IOPageTableObject::~IOPageTableObject() {
    if (level_ == 1) {
        std::destroy_at(&shadow_.frame_slots);
    } else {
        std::destroy_at(&shadow_.table_slots);
    }
    std::destroy_at(hw_table());
}

int IOPageTableObject::map_child_table(std::size_t idx, CapSlot* child_slot) {
    std::size_t valid_idx = 0;
    if (!child_slot || !validate_index(idx, valid_idx)) return SYS_ERR_INVALID;
    const auto* child = child_slot->as<IOPageTableData>();
    if (!child || !child->table) return SYS_ERR_INVALID;

    IOPageTableObject* child_iopt = child->table.get();
    if (level_ != child_iopt->level() + 1) return SYS_ERR_INVALID;

    SpinlockGuard g_iopt(state_lock_);
    return ShadowedPagingOps<IoPtShadowTraits>::map_shadow_entry_locked(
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
    FrameShadow* slots = frame_shadow_slots();

    std::uint64_t pte_flags = 0;
    if (io_map_flags & IoMapFrameFlags::READ)  pte_flags |= IoPageTableEntry::READ;
    if (io_map_flags & IoMapFrameFlags::WRITE) pte_flags |= IoPageTableEntry::WRITE;

    PhysFrame base_frame{};
    PhysFrame target_phys{};
    if (!PhysFrame::try_from_raw(frame->phys_base, base_frame) ||
        !base_frame.try_next(page_offset, target_phys)) {
        return SYS_ERR_INVALID;
    }

    FrameOwnerRef owner_ref = frame->owner_ram ? FrameOwnerRef(frame->owner_ram) : FrameOwnerRef{};
    SpinlockGuard g_iopt(state_lock_);
    return ShadowedPagingOps<IoPtFrameShadowTraits>::map_shadow_entry_locked(
        hw, slots, valid_idx, target_phys, pte_flags, frame_slot, std::move(owner_ref));
}

int IOPageTableObject::unmap_entry(std::size_t idx) {
    std::size_t valid_idx = 0;
    if (!validate_index(idx, valid_idx)) return SYS_ERR_INVALID;
    if (level_ == 1) {
        return ShadowedPagingOps<IoPtFrameShadowTraits>::unmap_shadow_entry(
            this, frame_shadow_slots(), valid_idx);
    }
    return ShadowedPagingOps<IoPtShadowTraits>::unmap_shadow_entry(
        this, table_shadow_slots(), valid_idx);
}

bool IOPageTableObject::acquire_domain_id_for_bind() {
    SpinlockGuard g(state_lock_);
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
    SpinlockGuard g(state_lock_);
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

void io_pt_frame_shadow_release(CdtLink* link) {
    ShadowedPagingOps<IoPtFrameShadowTraits>::release_shadow_node(link);
}

} // namespace oz
