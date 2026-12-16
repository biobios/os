#include "memory/FrameManager.hpp"
#include "memory/Address.hpp"
#include "utils/utils.hpp"
#include <bit>
#include <cstring>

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
    pfd->ownerType = PageOwnerType::FRAME_MANAGER;
    pfd->flags = DescriptorFlags::NONE;
    __builtin_memcpy(pfd->ownerData, &alloc_phys, sizeof(alloc_phys));
    return pfd;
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
    pfd->ownerType = PageOwnerType::FRAME_MANAGER;
    pfd->flags = DescriptorFlags::HEAD;
    __builtin_memcpy(pfd->ownerData, &alloc_phys, sizeof(alloc_phys));
    return PageBlock<>{pfd};
}

void FrameManager::freeBlock(PageBlock<> /*block*/) {
    // Zero-policy: Kernel does not free boot memory; memory reclamation is managed via UntypedMemory/user space.
}

void FrameManager::freeBlock(PageFrameDescriptor* /*pfd*/) {
}

void FrameManager::freePages(PageFrameDescriptor* /*returnedFrame*/, std::size_t /*frame_length*/) {
}

PhysicalAddress<void> FrameManager::getPhysicalAddress(PageBlock<> block) const {
    if (!block) return nullPhysicalAddress<void>();
    return getPhysicalAddress(block.getDescriptor());
}

PhysicalAddress<void> FrameManager::getPhysicalAddress(const PageFrameDescriptor* pfd) const {
    if (!pfd) return nullPhysicalAddress<void>();
    std::uintptr_t phys = 0;
    __builtin_memcpy(&phys, pfd->ownerData, sizeof(phys));
    return createPhysicalAddress<void>(phys);
}

PageFrameDescriptor* FrameManager::getDescriptor(PhysicalAddress<void> phys) const {
    for (std::size_t i = 0; i < desc_alloc_count_; ++i) {
        std::uintptr_t stored = 0;
        __builtin_memcpy(&stored, boot_descriptors_[i].ownerData, sizeof(stored));
        if (stored == phys.get()) {
            return const_cast<PageFrameDescriptor*>(&boot_descriptors_[i]);
        }
    }
    return nullptr;
}

} // namespace oz::x86_64