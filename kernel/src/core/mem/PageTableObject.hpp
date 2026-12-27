#pragma once

#include <atomic>
#include <cstdint>
#include <cstddef>
#include <new>
#include "core/cap/Cdt.hpp"
#include "core/cap/RefPtr.hpp"
#include "core/sched/CpuLocal.hpp"
#include "memory/PageTable.hpp"
#include "memory/Address.hpp"

namespace oz {

class CapSlot;
struct PciDeviceEntry;

struct TlbShootdownHint {
    RefPtr<PageTableObject> owner_pt{};
    RefPtr<PageTableObject> parent_pt{};
    std::uint16_t           entry_idx{0};
    std::uint16_t           parent_idx{0};
    std::uint8_t            owner_level{0};
    bool                    detached{false};
    bool                    shared{false};
    [[maybe_unused]] std::uint8_t pad0_{0};
};

struct TlbShootdownStats {
    IpiKind       last_kind{IpiKind::None};
    std::uint8_t  last_l4_count{0};
    [[maybe_unused]] std::uint8_t pad0_[6]{0};
    PhysFrame     last_pml4{};
    std::uintptr_t last_va{0};
    std::uint64_t last_target_cpus{0};
    std::uint64_t fast_path_count{0};
    std::uint64_t shared_fallback_count{0};
    std::uint64_t skipped_inactive_count{0};
    std::uint64_t inv_page_count{0};
    std::uint64_t flush_context_count{0};
    std::uint64_t flush_all_count{0};
};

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
    PhysFrame                  hw_phys_{};             // 8B
    std::atomic<std::uint64_t> active_cpus_{0};        // 8B: L4 VSpace active CPU bitmask
    PageTableObject*           parent_pt_{nullptr};    // 8B: L1..L3 single-parent cache (guarded by state_lock_)
    std::uint32_t              map_count_{0};          // 4B: L1..L3 parent mapping count (guarded by state_lock_)
    std::uint16_t              parent_idx_{0};         // 2B: L1..L3 index in parent_pt_ (guarded by state_lock_)
    std::uint8_t               level_{1};              // 1B
    mutable Spinlock           state_lock_{LockRank::Rank2_ObjectState, "pt_state", LockSubRank::PageTableL4};
    ShadowStorage              shadow_{};

public:
    explicit PageTableObject(PhysFrame hw_phys, std::uint8_t level = 1);
    ~PageTableObject();

    std::uint8_t level() const { return level_; }
    Spinlock& state_lock() const noexcept { return state_lock_; }

    // L4 VSpace active CPU tracking
    std::uint64_t active_cpus() const noexcept {
        return active_cpus_.load(std::impl::memory_order::acquire);
    }
    void mark_cpu_active(std::uint32_t cpu_id) noexcept {
        if (cpu_id < oz::x86_64::MAX_CPUS) {
            active_cpus_.fetch_or(1ULL << cpu_id, std::impl::memory_order::seq_cst);
        }
    }
    void clear_cpu_active(std::uint32_t cpu_id) noexcept {
        if (cpu_id < oz::x86_64::MAX_CPUS) {
            active_cpus_.fetch_and(~(1ULL << cpu_id), std::impl::memory_order::acq_rel);
        }
    }

    // L1..L3 single-parent cache maintenance (caller holds child state_lock_)
    void on_mapped_into_parent_locked(PageTableObject* parent, std::uint16_t idx) noexcept;
    void on_unmapped_from_parent_locked(PageTableObject* parent, std::uint16_t idx) noexcept;
    void capture_shootdown_hint_locked(std::size_t idx, TlbShootdownHint& out) noexcept;

    // Debug/test inspection helpers
    PageTableObject* parent_pt_debug() const noexcept {
        SpinlockGuard g(state_lock_);
        return parent_pt_;
    }
    std::uint16_t parent_idx_debug() const noexcept {
        SpinlockGuard g(state_lock_);
        return parent_idx_;
    }
    std::uint32_t map_count_debug() const noexcept {
        SpinlockGuard g(state_lock_);
        return map_count_;
    }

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

// Hybrid TLB shootdown telemetry (for unit tests / diagnostics)
TlbShootdownStats get_tlb_shootdown_stats() noexcept;
void reset_tlb_shootdown_stats() noexcept;

// In-flight Frame TLB shootdown completion barrier (for RamObject::reset())
void begin_inflight_frame_shootdown() noexcept;
void end_inflight_frame_shootdown() noexcept;
std::uint32_t inflight_frame_shootdown_count() noexcept;

// CDT シャドウスロット解放コールバック
void pt_table_shadow_release(CdtLink* link);
void pt_frame_shadow_release(CdtLink* link);

} // namespace oz
