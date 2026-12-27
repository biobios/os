#pragma once

#include <cstdint>

#include "hardware/x86_64.hpp"
#include "memory/Address.hpp"

namespace oz::arch {

inline bool is_address_space_active(PhysFrame pml4) {
    return (oz::x86_64::readCR3() & ~PAGE_MASK) == pml4.raw();
}

inline void flush_current_tlb() {
    oz::x86_64::writeCR3(oz::x86_64::readCR3());
}

inline void invalidate_tlb_page(std::uintptr_t va) noexcept {
    __asm__ volatile("invlpg (%0)" :: "r"(va) : "memory");
}

inline bool switch_address_space(std::uint64_t target_cr3) {
    std::uint64_t current_cr3 = oz::x86_64::readCR3() & ~PAGE_MASK;
    if (current_cr3 != target_cr3) {
        oz::x86_64::writeCR3(target_cr3);
        return true;
    }
    return false;
}

} // namespace oz::arch
