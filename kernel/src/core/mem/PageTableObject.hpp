#pragma once

#include <cstdint>
#include <cstddef>
#include <new>
#include "core/cap/Cdt.hpp"
#include "core/cap/RefPtr.hpp"
#include "memory/PageTable.hpp"
#include "memory/Address.hpp"

namespace oz {

class CapSlotPtr;
struct PciDeviceEntry;

class PageTableObject : public ObjectHeader {
public:
    using TableShadow = CdtLeaf<RefPtr<PageTableObject>>;
    using FrameShadow = CdtLeaf<RefPtr<PciDeviceEntry>>;
    using TableBody   = ShadowedTableBody<PageTable, TableShadow>;
    using FrameBody   = ShadowedTableBody<PageTable, FrameShadow>;

    static constexpr std::size_t    BODY_PAGES    = TableBody::BODY_PAGES;
    static constexpr std::uintptr_t BODY_SIZE     = TableBody::BODY_SIZE;
    static constexpr std::uintptr_t SHADOW_OFFSET = TableBody::SHADOW_OFFSET;

private:
    PhysFrame    hw_phys_{};
    std::uint8_t level_{1};
    [[maybe_unused]] std::uint8_t pad_[7]{0};

public:
    explicit PageTableObject(PhysFrame hw_phys, std::uint8_t level = 1);
    ~PageTableObject();

    std::uint8_t level() const { return level_; }

    TableBody* table_body() const {
        return std::launder(phys_to_virt<TableBody>(hw_phys_));
    }
    FrameBody* frame_body() const {
        return std::launder(phys_to_virt<FrameBody>(hw_phys_));
    }
    PageTable* hw_table() const {
        return (level_ == 1) ? &frame_body()->hw : &table_body()->hw;
    }
    PhysFrame phys_addr() const noexcept {
        return hw_phys_;
    }
    TableShadow* table_shadow_slots() const {
        return table_body()->shadow.slots;
    }
    FrameShadow* frame_shadow_slots() const {
        return frame_body()->shadow.slots;
    }

    [[nodiscard]] int map_child_table(std::uint64_t idx, CapSlotPtr child_slot);
    [[nodiscard]] int map_frame(std::uint64_t pt_idx, CapSlotPtr frame_slot, std::uint64_t page_offset, std::uint64_t req_flags);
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

static_assert(sizeof(PageTableObject) == 32, "PageTableObject header must be 32 bytes");
static_assert(alignof(PageTableObject) >= 8, "PageTableObject must be at least 8-byte aligned");
static_assert(!__is_polymorphic(PageTableObject), "PageTableObject must be non-polymorphic");
static_assert(__is_standard_layout(PageTableObject::TableBody),
              "PageTableObject::TableBody must be standard-layout");
static_assert(__is_standard_layout(PageTableObject::FrameBody),
              "PageTableObject::FrameBody must be standard-layout");
static_assert(sizeof(PageTableObject::TableBody) == PageTableObject::BODY_SIZE &&
              sizeof(PageTableObject::FrameBody) == PageTableObject::BODY_SIZE,
              "PageTableObject body size mismatch");
static_assert(PageTableObject::TableBody::BODY_PAGES == PageTableObject::FrameBody::BODY_PAGES,
              "TableBody and FrameBody page counts must match");
static_assert(__builtin_offsetof(PageTableObject::TableBody, hw) == 0 &&
              __builtin_offsetof(PageTableObject::FrameBody, hw) == 0,
              "PageTableObject body hw must be at offset 0");
static_assert(__builtin_offsetof(PageTableObject::TableBody, shadow) == PageTableObject::SHADOW_OFFSET &&
              __builtin_offsetof(PageTableObject::FrameBody, shadow) == PageTableObject::SHADOW_OFFSET,
              "PageTableObject body shadow must be at SHADOW_OFFSET");
static_assert(PageTableObject::SHADOW_OFFSET + 512 * sizeof(PageTableObject::TableShadow) == PageTableObject::BODY_SIZE &&
              PageTableObject::SHADOW_OFFSET + 512 * sizeof(PageTableObject::FrameShadow) == PageTableObject::BODY_SIZE,
              "Shadow slots must occupy +0x1000..+0x4FFF");

using VSpace = PageTableObject;

// TLB 一括フラッシュ機構（Per-CPU CpuLocal::tlb_flush_pending に保持）
void mark_tlb_flush_pending();
void flush_tlb_if_pending();

// CDT シャドウスロット解放コールバック
void pt_table_shadow_release(CdtLink* link);
void pt_frame_shadow_release(CdtLink* link);

} // namespace oz
