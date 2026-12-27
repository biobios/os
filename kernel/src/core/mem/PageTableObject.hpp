#pragma once

#include <cstdint>
#include <cstddef>
#include <new>
#include "core/cap/Cdt.hpp"
#include "core/cap/RefPtr.hpp"
#include "memory/PageTable.hpp"
#include "memory/Address.hpp"

namespace oz {

class CapSlot;
struct PciDeviceEntry;

class PageTableObject : public ObjectHeader {
public:
    using TableShadow = CdtLeaf<RefPtr<PageTableObject>>;
    using FrameShadow = CdtLeaf<FrameOwnerRef>;

    static constexpr std::size_t HW_PAGES = 1;

    union ShadowStorage {
        ShadowSlotArray<TableShadow> table_slots;
        ShadowSlotArray<FrameShadow> frame_slots;

        constexpr ShadowStorage() noexcept {}
        ~ShadowStorage() {}
    };

private:
    PhysFrame        hw_phys_{};
    std::uint8_t     level_{1};
    mutable Spinlock state_lock_{LockRank::Rank2_ObjectState, "pt_state", LockSubRank::PageTableL4};
    ShadowStorage    shadow_{};

public:
    explicit PageTableObject(PhysFrame hw_phys, std::uint8_t level = 1);
    ~PageTableObject();

    std::uint8_t level() const { return level_; }
    Spinlock& state_lock() const noexcept { return state_lock_; }

    PageTable* hw_table() const {
        return std::launder(phys_to_virt<PageTable>(hw_phys_));
    }
    PhysFrame phys_addr() const noexcept {
        return hw_phys_;
    }
    TableShadow* table_shadow_slots() noexcept {
        return shadow_.table_slots.slots;
    }
    const TableShadow* table_shadow_slots() const noexcept {
        return shadow_.table_slots.slots;
    }
    FrameShadow* frame_shadow_slots() noexcept {
        return shadow_.frame_slots.slots;
    }
    const FrameShadow* frame_shadow_slots() const noexcept {
        return shadow_.frame_slots.slots;
    }

    static PageTableObject* from_table_shadow(TableShadow* node, std::size_t idx) noexcept;
    static PageTableObject* from_frame_shadow(FrameShadow* node, std::size_t idx) noexcept;

    [[nodiscard]] int map_child_table(std::size_t idx, CapSlot* child_slot);
    [[nodiscard]] int map_frame(std::size_t pt_idx, CapSlot* frame_slot, std::uint64_t page_offset, std::uint64_t req_flags);
    [[nodiscard]] int unmap_entry(std::size_t idx);

    bool validate_index(std::uint64_t idx, std::size_t& out_index) const {
        if (idx >= 512 || (level_ == 4 && idx >= 256)) {
            return false;
        }
        out_index = static_cast<std::size_t>(idx);
        return true;
    }

    void evict_pml4_from_cr3();
};

static_assert(alignof(PageTableObject) >= 8, "PageTableObject must be at least 8-byte aligned");
static_assert(!__is_polymorphic(PageTableObject), "PageTableObject must be non-polymorphic");
static_assert(__is_standard_layout(PageTableObject::TableShadow),
              "PageTableObject::TableShadow must be standard-layout");
static_assert(__is_standard_layout(PageTableObject::FrameShadow),
              "PageTableObject::FrameShadow must be standard-layout");
static_assert(sizeof(PageTableObject::ShadowStorage) == std::size_t{512} * std::size_t{32},
              "ShadowStorage must occupy exactly 16 KiB");

using VSpace = PageTableObject;

// TLB 一括フラッシュ機構（Per-CPU CpuLocal::tlb_flush_pending に保持）
void mark_tlb_flush_pending();
void flush_tlb_if_pending();

// In-flight Frame TLB shootdown completion barrier (for RamObject::reset())
void begin_inflight_frame_shootdown() noexcept;
void end_inflight_frame_shootdown() noexcept;
std::uint32_t inflight_frame_shootdown_count() noexcept;

// CDT シャドウスロット解放コールバック
void pt_table_shadow_release(CdtLink* link);
void pt_frame_shadow_release(CdtLink* link);

} // namespace oz
