#pragma once

#include <cstdint>
#include <cstddef>
#include "core/Capability.hpp"
#include "memory/PageTable.hpp"
#include "memory/Address.hpp"

namespace oz {

class PageTableObject : public KernelObject, public PhysicalAddressProvider {
public:
    static constexpr std::uintptr_t BLOCK_SIZE    = 0x8000ULL; // 32KB (8 pages)
    static constexpr std::uintptr_t BLOCK_MASK    = BLOCK_SIZE - 1;
    static constexpr std::uintptr_t HW_OFFSET     = 0x1000ULL; // +4KB
    static constexpr std::uintptr_t SHADOW_OFFSET = 0x4000ULL; // +16KB

private:
    std::uint8_t level_{1};
    [[maybe_unused]] std::uint8_t pad_[7]{0};

public:
    explicit PageTableObject(std::uint8_t level = 1, bool placement_backed = true);
    ~PageTableObject() override;

    std::uint8_t level() const { return level_; }
    bool is_bound() const { return true; }

    PageTable* hw_table() const {
        return reinterpret_cast<PageTable*>(reinterpret_cast<std::uintptr_t>(this) + HW_OFFSET);
    }
    std::uintptr_t phys_addr() const {
        return reinterpret_cast<std::uintptr_t>(this) - DIRECT_MAP_OFFSET + HW_OFFSET;
    }
    CdtNode* shadow_slots() const {
        return reinterpret_cast<CdtNode*>(reinterpret_cast<std::uintptr_t>(this) + SHADOW_OFFSET);
    }

    int map_child_table(std::uint64_t idx, Capability* child_slot);
    int map_frame(std::uint64_t pt_idx, Capability* frame_slot, std::uint64_t page_offset, std::uint64_t req_flags);
    int unmap_entry(std::size_t idx);

    bool resolve_index(std::uint64_t vaddr_or_index, std::size_t& out_index) const {
        std::size_t idx = static_cast<std::size_t>(vaddr_or_index);
        if (vaddr_or_index >= 512) {
            idx = static_cast<std::size_t>((vaddr_or_index >> (12 + (level_ - 1) * 9)) & 0x1FFULL);
        }
        if (idx >= 512 || (level_ == 4 && idx >= 256)) {
            return false;
        }
        out_index = idx;
        return true;
    }

    void evict_pml4_from_threads_and_cr3();

    // VSpace 互換用アクセサ
    PhysicalAddress<PageTable> getPhysicalPML4() const {
        return createPhysicalAddress<PageTable>(phys_addr());
    }
};

static_assert(sizeof(PageTableObject) <= PageTableObject::HW_OFFSET, "PageTableObject header must fit in first 4KB page");
static_assert(PageTableObject::SHADOW_OFFSET + 512 * sizeof(CdtNode) == PageTableObject::BLOCK_SIZE,
              "Shadow slots must occupy +0x4000..+0x7FFF");

using VSpace = PageTableObject;

// TLB 一括フラッシュ機構
extern bool g_tlb_flush_pending;
inline void mark_tlb_flush_pending() { g_tlb_flush_pending = true; }
void flush_tlb_if_pending();

// CDT シャドウスロット解放コールバック
void pt_shadow_release(CdtNode* node);

} // namespace oz
