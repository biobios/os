#pragma once

#include "hardware/x86_64.hpp"
#include "memory/Address.hpp"
#include "memory/PageTable.hpp"

namespace oz {

struct KernelAddressSpace {
    PageTable* pml4_virt;
    PhysFrame  pml4_phys;

    constexpr KernelAddressSpace(PageTable* virt, PhysFrame phys) noexcept
        : pml4_virt(virt), pml4_phys(phys) {}

    void activate() const {
        x86_64::setPageMap(reinterpret_cast<const void*>(pml4_phys.raw()));
    }
    PageTable* getVirtualPML4() const noexcept { return pml4_virt; }
    PhysFrame  getPhysicalPML4() const noexcept { return pml4_phys; }
};

}  // namespace oz
