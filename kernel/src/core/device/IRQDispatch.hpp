#pragma once
#include <cstdint>
#include "hardware/x86_64.hpp"

namespace oz {
class IRQHandler;
class Thread;

namespace x86_64 {
class FrameManager;
}

namespace irq {
    inline constexpr std::uint8_t USER_IRQ_VECTOR_MIN   = oz::x86_64::APIC_TIMER_VECTOR + 1; // 33
    inline constexpr std::uint8_t USER_IRQ_VECTOR_MAX   = oz::x86_64::VEC_IPI_SYNC - 1;       // 251
    inline constexpr std::size_t  USER_IRQ_VECTOR_COUNT =
        static_cast<std::size_t>(USER_IRQ_VECTOR_MAX) - static_cast<std::size_t>(USER_IRQ_VECTOR_MIN) + 1UZ; // 219

    constexpr bool isValidUserVector(std::uint8_t v) {
        return v >= USER_IRQ_VECTOR_MIN && v <= USER_IRQ_VECTOR_MAX;
    }

    void initPerCpuHandlers(std::uint32_t cpu_count, oz::x86_64::FrameManager& fm);
    std::uint32_t perCpuHandlerCount() noexcept;
    IRQHandler* getPerCpuHandler(std::uint32_t cpu_id, std::uint8_t vector) noexcept;

    bool registerHandler(std::uint32_t cpu_id, std::uint8_t vector, IRQHandler* handler);
    bool unregisterHandler(std::uint32_t cpu_id, std::uint8_t vector, IRQHandler* handler);
    IRQHandler* getHandler(std::uint32_t cpu_id, std::uint8_t vector);

    bool registerHandler(std::uint8_t vector, IRQHandler* handler);
    bool unregisterHandler(std::uint8_t vector, IRQHandler* handler);
    IRQHandler* getHandler(std::uint8_t vector);

    void setUnblockFn(void (*fn)(Thread*));
    void (*getUnblockFn())(Thread*);
}
}
