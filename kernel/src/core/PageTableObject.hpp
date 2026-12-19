#pragma once

#include <cstdint>
#include <cstddef>
#include <new>
#include "core/Capability.hpp"
#include "memory/PageTable.hpp"
#include "memory/Address.hpp"

namespace oz {

class PageTableObject : public ObjectHeader {
public:
    using Body = ShadowedTableBody<PageTable>;
    static constexpr std::size_t    BODY_PAGES    = Body::BODY_PAGES;
    static constexpr std::uintptr_t BODY_SIZE     = Body::BODY_SIZE;
    static constexpr std::uintptr_t SHADOW_OFFSET = Body::SHADOW_OFFSET;

private:
    std::uintptr_t hw_phys_{0};
    std::uint8_t   level_{1};
    [[maybe_unused]] std::uint8_t pad_[7]{0};

public:
    explicit PageTableObject(std::uintptr_t hw_phys = 0, std::uint8_t level = 1);
    ~PageTableObject();

    void release() {
        if (release_ref()) {
            release_dead_object(this);
        }
    }

    std::uint8_t level() const { return level_; }
    bool is_bound() const { return true; }

    Body* body() const {
        return std::launder(reinterpret_cast<Body*>(hw_phys_ + DIRECT_MAP_OFFSET));
    }
    PageTable* hw_table() const {
        return &body()->hw;
    }
    std::uintptr_t phys_addr() const {
        return hw_phys_;
    }
    CdtNode* shadow_slots() const {
        return body()->shadow.slots;
    }

    int map_child_table(std::uint64_t idx, Capability* child_slot);
    int map_frame(std::uint64_t pt_idx, Capability* frame_slot, std::uint64_t page_offset, std::uint64_t req_flags);
    int unmap_entry(std::size_t idx);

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
static_assert(__is_standard_layout(ShadowedTableBody<PageTable>),
              "ShadowedTableBody<PageTable> must be standard-layout");
static_assert(sizeof(ShadowedTableBody<PageTable>) == PageTableObject::BODY_SIZE,
              "ShadowedTableBody<PageTable> size mismatch");
static_assert(__builtin_offsetof(ShadowedTableBody<PageTable>, hw) == 0,
              "ShadowedTableBody<PageTable>::hw must be at offset 0");
static_assert(__builtin_offsetof(ShadowedTableBody<PageTable>, shadow) == PageTableObject::SHADOW_OFFSET,
              "ShadowedTableBody<PageTable>::shadow must be at SHADOW_OFFSET");
static_assert(PageTableObject::SHADOW_OFFSET + 512 * sizeof(CdtNode) == PageTableObject::BODY_SIZE,
              "Shadow slots must occupy +0x1000..+0x4FFF");

using VSpace = PageTableObject;

// TLB 一括フラッシュ機構
extern bool g_tlb_flush_pending;
inline void mark_tlb_flush_pending() { g_tlb_flush_pending = true; }
void flush_tlb_if_pending();

// CDT シャドウスロット解放コールバック
void pt_shadow_release(CdtNode* node);

} // namespace oz
