#pragma once
#include <atomic>
#include <cstdint>

namespace oz {

class Spinlock;

class [[nodiscard]] SpinlockGuard {
private:
    Spinlock& lock_;
    std::uint64_t saved_rflags_;

    friend class Spinlock;
    explicit SpinlockGuard(Spinlock& lock);

public:
    ~SpinlockGuard();

    SpinlockGuard(const SpinlockGuard&) = delete;
    SpinlockGuard& operator=(const SpinlockGuard&) = delete;
    SpinlockGuard(SpinlockGuard&&) = delete;
    SpinlockGuard& operator=(SpinlockGuard&&) = delete;
};

class Spinlock {
private:
    std::atomic_flag flag_{};

    friend class SpinlockGuard;

    std::uint64_t lock() {
        std::uint64_t rflags;
        // Save RFLAGS and disable interrupts
        __asm__ volatile(
            "pushfq\n"
            "popq %0\n"
            "cli\n"
            : "=r"(rflags) :: "memory"
        );

        while (flag_.test_and_set(std::impl::memory_order::acquire)) {
            __asm__ volatile("pause");
        }

        return rflags;
    }

    void unlock(std::uint64_t rflags) {
        flag_.clear(std::impl::memory_order::release);

        // Restore RFLAGS (this will re-enable interrupts if they were enabled before acquire())
        __asm__ volatile(
            "pushq %0\n"
            "popfq\n"
            :: "r"(rflags) : "memory", "cc"
        );
    }

public:
    [[nodiscard]] SpinlockGuard acquire() {
        return SpinlockGuard(*this);
    }
};

inline SpinlockGuard::SpinlockGuard(Spinlock& lock)
    : lock_(lock), saved_rflags_(lock.lock()) {}

inline SpinlockGuard::~SpinlockGuard() {
    lock_.unlock(saved_rflags_);
}

} // namespace oz
