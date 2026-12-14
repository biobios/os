#pragma once
#include <cstddef>
#include <cstdint>

#include "memory/Address.hpp"
#include "memory/IFrameManager.hpp"
#include "core/bootStructures.hpp"
#include "memory/paging.hpp"
#include "utils/utils.hpp"

namespace oz {

namespace x86_64 {

class FrameManager : public PhysicalAddressProvider {
public:
    static constexpr std::uint8_t MAX_LEVEL = 18; // 2^18 * 4KB = 1GB
    const std::size_t FRAME_SIZE;

private:
    oz_boot::BootMemoryMap* memmap_{nullptr};
    std::uintptr_t current_phys_{0};
    std::uintptr_t end_phys_{0};
    std::size_t desc_index_{0};
    std::size_t total_page_count_{0};

    // Minimal descriptor pool for early boot allocations only (no gigantic array!)
    static constexpr std::size_t MAX_BOOT_DESCRIPTORS = 128;
    PageFrameDescriptor boot_descriptors_[MAX_BOOT_DESCRIPTORS];
    std::size_t desc_alloc_count_{0};

    struct SavedRegion {
        std::uintptr_t start{0};
        std::size_t    size{0};
    };
    static constexpr std::size_t MAX_SAVED_REGIONS = 32;
    SavedRegion saved_regions_[MAX_SAVED_REGIONS]{};
    std::size_t saved_region_count_{0};
    bool sealed_{false};

    void recordSavedRegion(std::uintptr_t start, std::uintptr_t end) {
        const std::uintptr_t mask = FRAME_SIZE - 1;
        if (start > ~static_cast<std::uintptr_t>(0) - mask) return;
        std::uintptr_t aligned_start = (start + mask) & ~mask;
        std::uintptr_t aligned_end = end & ~mask;
        if (aligned_start < aligned_end) {
            if (saved_region_count_ >= MAX_SAVED_REGIONS) {
                oz::kernel_panic("FrameManager: saved_regions overflow");
            }
            saved_regions_[saved_region_count_++] = {aligned_start, aligned_end - aligned_start};
        }
    }

    bool advanceToNextRegion();

public:
    FrameManager(oz_boot::BootMemoryMap* memmap, std::size_t frame_size);

    PageBlock<> allocateBlock(std::uint8_t level);
    void freeBlock(PageBlock<> block);
    void freeBlock(PageFrameDescriptor* pfd);

    PhysicalAddress<void> getPhysicalAddress(PageBlock<> block) const;
    PhysicalAddress<void> getPhysicalAddress(const PageFrameDescriptor* pfd) const;
    PageFrameDescriptor* getDescriptor(PhysicalAddress<void> phys) const;

    PageFrameDescriptor* allocatePages(std::size_t frame_length);
    void freePages(PageFrameDescriptor* returnedFrame, std::size_t frame_length);

    std::size_t getTotalPageCount() const { return total_page_count_; }
    PageFrameDescriptor* getDescriptorArray() const { return const_cast<PageFrameDescriptor*>(boot_descriptors_); }

    template <typename Callback>
    void forEachRemainingRegion(Callback&& cb) {
        if (sealed_) oz::kernel_panic("FrameManager: already sealed");
        sealed_ = true;

        for (std::size_t i = 0; i < saved_region_count_; ++i) {
            if (saved_regions_[i].size > 0) {
                cb(saved_regions_[i].start, saved_regions_[i].size);
            }
        }
        if (current_phys_ < end_phys_) {
            const std::uintptr_t mask = FRAME_SIZE - 1;
            std::uintptr_t start = (current_phys_ <= ~static_cast<std::uintptr_t>(0) - mask)
                ? ((current_phys_ + mask) & ~mask)
                : end_phys_;
            if (start < end_phys_) {
                cb(start, end_phys_ - start);
            }
        }
        if (!memmap_ || !memmap_->buffer ||
            memmap_->descriptor_size < sizeof(oz_boot::EFI_MEMORY_DESCRIPTOR) ||
            memmap_->map_size > memmap_->buffer_size) {
            return;
        }
        const auto* buf = reinterpret_cast<const std::uint8_t*>(memmap_->buffer);
        std::size_t num_desc = memmap_->map_size / memmap_->descriptor_size;
        for (std::size_t i = desc_index_; i < num_desc; ++i) {
            oz_boot::EFI_MEMORY_DESCRIPTOR desc{};
            __builtin_memcpy(&desc, buf + i * memmap_->descriptor_size, sizeof(desc));
            if (oz_boot::isAvailable(desc.Type)) {
                std::uintptr_t start = desc.PhysicalStart;
                if (desc.NumberOfPages > (~static_cast<std::uintptr_t>(0) - start) / paging::uefi_page_size) {
                    continue;
                }
                std::uintptr_t end = start + desc.NumberOfPages * paging::uefi_page_size;
                if (start == 0) start = paging::uefi_page_size;
                if (start < end) {
                    cb(start, end - start);
                }
            }
        }
    }
};

static_assert(frame_manager<FrameManager>);

}  // namespace x86_64
}  // namespace oz