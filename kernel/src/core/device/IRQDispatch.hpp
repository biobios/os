#pragma once
#include <cstdint>
#include "hardware/x86_64.hpp"

namespace oz {
class IRQHandler;
class Thread;

namespace irq {
    constexpr bool isValidUserVector(std::uint8_t v) {
        return v > oz::x86_64::APIC_TIMER_VECTOR && v < oz::x86_64::IOMMU_FAULT_VECTOR;
    }

    bool registerHandler(std::uint8_t vector, IRQHandler* handler);
    bool unregisterHandler(std::uint8_t vector, IRQHandler* handler);
    IRQHandler* getHandler(std::uint8_t vector);
    void setUnblockFn(void (*fn)(Thread*));
    void (*getUnblockFn())(Thread*);
}
}
