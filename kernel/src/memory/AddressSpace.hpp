#pragma once

#include "hardware/x86_64.hpp"
#include "memory/Address.hpp"
#include "memory/PageTable.hpp"

namespace oz {

struct KernelAddressSpace {
    PageTable*                 pml4_virt;
    PhysicalAddress<PageTable> pml4_phys;

    constexpr KernelAddressSpace(PageTable* virt, PhysicalAddress<PageTable> phys)
        : pml4_virt(virt), pml4_phys(phys) {}

    void activate() const {
        x86_64::setPageMap(reinterpret_cast<const void*>(pml4_phys.get()));
    }
    PageTable*                 getVirtualPML4() const { return pml4_virt; }
    PhysicalAddress<PageTable> getPhysicalPML4() const { return pml4_phys; }
};

}  // namespace oz
