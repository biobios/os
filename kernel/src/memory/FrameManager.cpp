#include "memory/FrameManager.hpp"
#include "memory/Address.hpp"
#include "utils/utils.hpp"
#include <bit>
#include <cstring>
#include <memory>

#ifndef SIZE_MAX
#define SIZE_MAX (~static_cast<std::size_t>(0))
#endif

namespace oz::x86_64 {

bool FrameManager::advanceToNextRegion() {
    if (current_phys_ < end_phys_) {
        recordSavedRegion(current_phys_, end_phys_);
    }
    current_phys_ = 0;
    end_phys_ = 0;

    if (!memmap_ || !memmap_->buffer ||
        memmap_->descriptor_size < sizeof(oz_boot::EFI_MEMORY_DESCRIPTOR) ||
        memmap_->map_size > memmap_->buffer_size) {
        return false;
    }
    const auto* buf = reinterpret_cast<const std::uint8_t*>(memmap_->buffer);
    std::size_t num_desc = memmap_->map_size / memmap_->descriptor_size;
    const std::uintptr_t mask = FRAME_SIZE - 1;

    while (desc_index_ < num_desc) {
        oz_boot::EFI_MEMORY_DESCRIPTOR desc{};
        __builtin_memcpy(&desc, buf + desc_index_ * memmap_->descriptor_size, sizeof(desc));
        desc_index_++;
        if (oz_boot::isAvailable(desc.Type)) {
            std::uintptr_t start = desc.PhysicalStart;
            if (desc.NumberOfPages > (SIZE_MAX - start) / paging::uefi_page_size) {
                continue;
            }
            std::uintptr_t end = start + desc.NumberOfPages * paging::uefi_page_size;
            if (start == 0) start = paging::uefi_page_size; // Reserve page 0
            if (start < end && start <= SIZE_MAX - mask) {
                std::uintptr_t aligned_start = (start + mask) & ~mask;
                if (aligned_start < end) {
                    current_phys_ = aligned_start;
                    end_phys_ = end;
                    return true;
                }
            }
        }
    }
    return false;
}

FrameManager::FrameManager(oz_boot::BootMemoryMap* memmap, std::size_t frame_size)
    : FRAME_SIZE{frame_size}
    , memmap_{memmap}
    , current_phys_{0}
    , end_phys_{0}
    , desc_index_{0}
    , total_page_count_{0}
    , desc_alloc_count_{0}
{
    std::memset(boot_descriptors_, 0, sizeof(boot_descriptors_));
    if (!std::has_single_bit(frame_size)) {
        oz::kernel_panic("FrameManager: frame_size must be a power of 2");
    }
    if (!memmap || !memmap->buffer ||
        memmap->descriptor_size < sizeof(oz_boot::EFI_MEMORY_DESCRIPTOR) ||
        memmap->map_size > memmap->buffer_size) {
        oz::kernel_panic("FrameManager: invalid BootMemoryMap");
    }

    // Calculate total pages for information
    const auto* buf = reinterpret_cast<const std::uint8_t*>(memmap->buffer);
    std::size_t num_desc = memmap->map_size / memmap->descriptor_size;

    for (std::size_t i = 0; i < num_desc; ++i) {
        oz_boot::EFI_MEMORY_DESCRIPTOR desc{};
        __builtin_memcpy(&desc, buf + i * memmap->descriptor_size, sizeof(desc));
        if (!oz_boot::isAvailable(desc.Type)) continue;
        if (desc.NumberOfPages > (SIZE_MAX - desc.PhysicalStart) / paging::uefi_page_size) continue;

        std::uint64_t end_page =
            (desc.PhysicalStart + desc.NumberOfPages * paging::uefi_page_size) / frame_size;
        if (total_page_count_ < end_page) {
            total_page_count_ = end_page;
        }
    }

    advanceToNextRegion();
}

PageFrameDescriptor* FrameManager::allocatePages(std::size_t frame_length) {
    if (sealed_) oz::kernel_panic("FrameManager: allocation after seal");
    if (frame_length == 0 || FRAME_SIZE == 0) return nullptr;
    if (frame_length > SIZE_MAX / FRAME_SIZE) return nullptr;
    if (desc_alloc_count_ >= MAX_BOOT_DESCRIPTORS) return nullptr;

    std::size_t bytes = frame_length * FRAME_SIZE;
    std::uintptr_t alloc_phys = 0;

    while (true) {
        std::uintptr_t mask = FRAME_SIZE - 1;
        std::uintptr_t aligned = (current_phys_ <= SIZE_MAX - mask)
            ? ((current_phys_ + mask) & ~mask)
            : 0;
        if (aligned != 0 && aligned >= current_phys_ && aligned <= end_phys_ && bytes <= end_phys_ - aligned) {
            if (aligned > current_phys_) {
                recordSavedRegion(current_phys_, aligned);
            }
            alloc_phys = aligned;
            current_phys_ = aligned + bytes;
            break;
        }
        if (!advanceToNextRegion()) {
            return nullptr;
        }
    }

    PageFrameDescriptor* pfd = &boot_descriptors_[desc_alloc_count_++];
    pfd->level = 0;
    pfd->ownerType = PageOwnerType::BOOT_BUMP;
    pfd->flags = DescriptorFlags::NONE;
    std::construct_at(reinterpret_cast<BootBumpEntry*>(pfd->ownerData), BootBumpEntry{alloc_phys});
    return pfd;
}

PhysFrame FrameManager::allocateLowPageBelow1MiB() {
    if (sealed_) oz::kernel_panic("FrameManager: allocation after seal");
    if (FRAME_SIZE != 4096 || desc_alloc_count_ >= MAX_BOOT_DESCRIPTORS) {
        return PhysFrame::null();
    }

    constexpr std::uintptr_t kLowMin = 0x1000ULL;
    constexpr std::uintptr_t kLowPref = 0x8000ULL;
    constexpr std::uintptr_t kLowLimit = 0xA0000ULL; // Strictly below EBDA/VGA hole

    auto pick_page_in_range = [&](std::uintptr_t start, std::uintptr_t end, std::uintptr_t& out_page) -> bool {
        if (start < kLowMin) start = kLowMin;
        if (end > kLowLimit) end = kLowLimit;
        std::uintptr_t aligned_start = (start + 0xFFFULL) & ~0xFFFULL;
        std::uintptr_t aligned_end = end & ~0xFFFULL;
        if (aligned_end <= aligned_start || (aligned_end - aligned_start) < 0x1000ULL) {
            return false;
        }
        if (aligned_start <= kLowPref && aligned_end >= kLowPref + 0x1000ULL) {
            out_page = kLowPref;
            return true;
        }
        out_page = aligned_start;
        return true;
    };

    auto record_page = [&](std::uintptr_t alloc_phys) -> PhysFrame {
        PageFrameDescriptor* pfd = &boot_descriptors_[desc_alloc_count_++];
        pfd->level = 0;
        pfd->ownerType = PageOwnerType::BOOT_BUMP;
        pfd->flags = DescriptorFlags::NONE;
        std::construct_at(reinterpret_cast<BootBumpEntry*>(pfd->ownerData), BootBumpEntry{alloc_phys});
        return PhysFrame::from_raw_checked(alloc_phys);
    };

    // 1. Check already-saved regions first.
    for (std::size_t i = 0; i < saved_region_count_; ++i) {
        std::uintptr_t r_start = saved_regions_[i].start;
        std::uintptr_t r_end = r_start + saved_regions_[i].size;
        std::uintptr_t target = 0;
        if (!pick_page_in_range(r_start, r_end, target)) {
            continue;
        }
        std::uintptr_t after = target + 0x1000ULL;
        if (target > r_start && after < r_end) {
            saved_regions_[i].size = target - r_start;
            recordSavedRegion(after, r_end);
        } else if (target > r_start) {
            saved_regions_[i].size = target - r_start;
        } else if (after < r_end) {
            saved_regions_[i].start = after;
            saved_regions_[i].size = r_end - after;
        } else {
            saved_regions_[i].size = 0;
        }
        return record_page(target);
    }

    // 2. Check current active region and scan remaining descriptors below kLowLimit.
    while (true) {
        if (current_phys_ < end_phys_) {
            std::uintptr_t target = 0;
            if (pick_page_in_range(current_phys_, end_phys_, target)) {
                std::uintptr_t after = target + 0x1000ULL;
                if (target > current_phys_) {
                    recordSavedRegion(current_phys_, target);
                }
                current_phys_ = after;
                return record_page(target);
            }
        }
        if (current_phys_ >= kLowLimit) {
            return PhysFrame::null();
        }
        if (!advanceToNextRegion()) {
            return PhysFrame::null();
        }
    }
}

PageBlock<> FrameManager::allocateBlock(std::uint8_t level) {
    if (sealed_) oz::kernel_panic("FrameManager: allocation after seal");
    if (level > MAX_LEVEL || FRAME_SIZE == 0) return PageBlock<>{nullptr};
    if (desc_alloc_count_ >= MAX_BOOT_DESCRIPTORS) return PageBlock<>{nullptr};

    std::size_t num_pages = 1ULL << level;
    if (num_pages > SIZE_MAX / FRAME_SIZE) return PageBlock<>{nullptr};
    std::size_t alignment = num_pages * FRAME_SIZE;
    std::size_t bytes = alignment;
    std::uintptr_t alloc_phys = 0;

    while (true) {
        std::uintptr_t mask = alignment - 1;
        std::uintptr_t aligned = (current_phys_ <= SIZE_MAX - mask)
            ? ((current_phys_ + mask) & ~mask)
            : 0;
        if (aligned != 0 && aligned >= current_phys_ && aligned <= end_phys_ && bytes <= end_phys_ - aligned) {
            if (aligned > current_phys_) {
                recordSavedRegion(current_phys_, aligned);
            }
            alloc_phys = aligned;
            current_phys_ = aligned + bytes;
            break;
        }
        if (!advanceToNextRegion()) {
            return PageBlock<>{nullptr};
        }
    }

    PageFrameDescriptor* pfd = &boot_descriptors_[desc_alloc_count_++];
    pfd->level = level;
    pfd->ownerType = PageOwnerType::BOOT_BUMP;
    pfd->flags = DescriptorFlags::HEAD;
    std::construct_at(reinterpret_cast<BootBumpEntry*>(pfd->ownerData), BootBumpEntry{alloc_phys});
    return PageBlock<>{pfd};
}

PhysFrame FrameManager::getPhysicalAddress(PageBlock<> block) const {
    if (!block) return PhysFrame::null();
    return getPhysicalAddress(block.getDescriptor());
}

PhysFrame FrameManager::getPhysicalAddress(const PageFrameDescriptor* pfd) const {
    if (!pfd || pfd->ownerType != PageOwnerType::BOOT_BUMP) return PhysFrame::null();
    BootBumpEntry entry{};
    __builtin_memcpy(&entry, pfd->ownerData, sizeof(entry));
    return PhysFrame::from_raw_checked(entry.phys_addr);
}

PageFrameDescriptor* FrameManager::getDescriptor(PhysFrame phys) const {
    for (std::size_t i = 0; i < desc_alloc_count_; ++i) {
        if (boot_descriptors_[i].ownerType != PageOwnerType::BOOT_BUMP) continue;
        BootBumpEntry entry{};
        __builtin_memcpy(&entry, boot_descriptors_[i].ownerData, sizeof(entry));
        if (entry.phys_addr == phys.raw()) {
            return const_cast<PageFrameDescriptor*>(&boot_descriptors_[i]);
        }
    }
    return nullptr;
}

} // namespace oz::x86_64