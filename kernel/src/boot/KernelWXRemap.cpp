#include "boot/KernelWXRemap.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>

#include "hardware/x86_64.hpp"
#include "memory/Address.hpp"
#include "memory/FrameManager.hpp"
#include "memory/PageTable.hpp"
#include "utils/utils.hpp"

extern "C" {
extern volatile oz::PageTable boot_pd_kernel;
extern char __kernel_virt_start[];
extern char __boot_start[];
extern char __text_end[];
extern char __rodata_start[];
extern char __rodata_end[];
extern char __data_start[];
extern char __kernel_virt_end[];
}

namespace oz {

void remap_kernel_wx(x86_64::FrameManager& fm) {
    const std::uintptr_t kernel_base_virt = kernel_virt_base().raw();
    const std::uintptr_t k_start = reinterpret_cast<std::uintptr_t>(__kernel_virt_start);
    const std::uintptr_t k_end   = (reinterpret_cast<std::uintptr_t>(__kernel_virt_end) + 0xFFFULL) & ~0xFFFULL;
    const std::uintptr_t boot_start   = reinterpret_cast<std::uintptr_t>(__boot_start);
    const std::uintptr_t text_end     = reinterpret_cast<std::uintptr_t>(__text_end);
    const std::uintptr_t rodata_start = reinterpret_cast<std::uintptr_t>(__rodata_start);
    const std::uintptr_t rodata_end   = reinterpret_cast<std::uintptr_t>(__rodata_end);
    const std::uintptr_t data_start   = reinterpret_cast<std::uintptr_t>(__data_start);

    if (k_start < kernel_base_virt || k_end <= k_start) {
        kernel_panic("remap_kernel_wx: invalid kernel virtual range");
    }

    const std::size_t pd_end_excl = ((k_end - kernel_base_virt) + 0x1FFFFFULL) / 0x200000ULL;
    if (pd_end_excl == 0 || pd_end_excl > 512) {
        kernel_panic("remap_kernel_wx: kernel exceeds 1 GiB PD");
    }

    for (std::size_t pd_idx = 0; pd_idx < pd_end_excl; ++pd_idx) {
        PageFrameDescriptor* pt_pfd = fm.allocatePages(1);
        if (!pt_pfd) {
            kernel_panic("remap_kernel_wx: failed to allocate 4 KiB PT");
        }
        PhysFrame pt_phys = fm.getPhysicalAddress(pt_pfd);
        void* pt_virt_raw = phys_to_virt(pt_phys);
        __builtin_memset(pt_virt_raw, 0, 4096);
        PageTable* pt = std::construct_at(reinterpret_cast<PageTable*>(pt_virt_raw));

        for (std::size_t pt_idx = 0; pt_idx < 512; ++pt_idx) {
            std::uintptr_t v = kernel_base_virt + pd_idx * 0x200000ULL + pt_idx * 4096ULL;
            if (v < k_start || v >= k_end) {
                continue;
            }
            PageFlags flags = PageFlags::None;
            if (v >= boot_start && v < text_end) {
                flags = PageFlags::Present; // RX
            } else if (v >= rodata_start && v < rodata_end) {
                flags = PageFlags::Present | PageFlags::NoExecute; // R
            } else if (v >= data_start && v < k_end) {
                flags = PageFlags::Present | PageFlags::Writable | PageFlags::NoExecute; // RW+NX
            } else {
                kernel_panic("remap_kernel_wx: uncategorized kernel page");
            }
            (*pt)[pt_idx].set(PhysFrame::from_checked(kernel_virt_to_phys(VirtAddr::from_raw(v))), flags);
        }

        boot_pd_kernel[pd_idx].set(pt_phys, PageFlags::Present | PageFlags::Writable);
    }

    for (std::size_t pd_idx = pd_end_excl; pd_idx < 512; ++pd_idx) {
        boot_pd_kernel[pd_idx].clear();
    }

    oz::x86_64::writeCR3(oz::x86_64::readCR3());
}

} // namespace oz
