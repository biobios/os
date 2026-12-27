#pragma once

#include "utils/LockAnnotations.hpp"
#include "utils/Lockdep.hpp"
#include <atomic>
#include <cstdint>
#include <type_traits>

namespace oz {

[[noreturn]] void kernel_panic(const char* msg);
// Remote IPI polling hook (single-core no-op in Issue 0138; connected in Issue 0141).
void poll_remote_ipis() noexcept;

namespace detail {

inline void assert_interrupts_disabled() noexcept {
#ifdef OZ_DEBUG
    std::uint64_t rflags = 0;
    __asm__ volatile(
        "pushfq\n"
        "popq %0\n"
        : "=r"(rflags) :: "memory"
    );
    if ((rflags & (1ULL << 9)) != 0) {
        kernel_panic("Spinlock: acquired with interrupts enabled (IF=1)");
    }
#endif
}

inline void ttas_acquire(std::atomic<std::uint8_t>& locked) noexcept {
    assert_interrupts_disabled();
    while (true) {
        if (locked.exchange(1, std::impl::memory_order::acquire) == 0) {
            return;
        }
        while (locked.load(std::impl::memory_order::relaxed) != 0) {
            __asm__ volatile("pause");
            poll_remote_ipis();
        }
    }
}

inline void ttas_release(std::atomic<std::uint8_t>& locked) noexcept {
    locked.store(0, std::impl::memory_order::release);
}

} // namespace detail

// 1-byte TTAS spinlock (IF=0 non-preemptive kernel assumption).
// Designed for embedding inside CdtHeader (Rank 1 CapSlot / Rank 6 CdtRoot).
class OZ_CAPABILITY("mutex") ByteSpinlock {
private:
    std::atomic<std::uint8_t> locked_{0};

public:
    constexpr ByteSpinlock() noexcept = default;
    ByteSpinlock(const ByteSpinlock&) = delete;
    ByteSpinlock& operator=(const ByteSpinlock&) = delete;
    ByteSpinlock(ByteSpinlock&&) = delete;
    ByteSpinlock& operator=(ByteSpinlock&&) = delete;
    ~ByteSpinlock() = default;

    void lock([[maybe_unused]] LockRank rank,
              [[maybe_unused]] std::uint8_t sub_rank = 0,
              [[maybe_unused]] const char* name = "byte_spinlock") noexcept OZ_ACQUIRE() {
        OZ_LOCKDEP_ON_ACQUIRE(rank, sub_rank, lock_address(), name);
        detail::ttas_acquire(locked_);
    }

    void unlock() noexcept OZ_RELEASE() {
        OZ_LOCKDEP_ON_RELEASE(lock_address());
        detail::ttas_release(locked_);
    }

    bool is_locked_debug() const noexcept {
        return locked_.load(std::impl::memory_order::relaxed) != 0;
    }

    std::uintptr_t lock_address() const noexcept {
        return reinterpret_cast<std::uintptr_t>(&locked_);
    }

    const ByteSpinlock& operator!() const noexcept { return *this; }
};
static_assert(sizeof(ByteSpinlock) == 1 && alignof(ByteSpinlock) == 1 &&
              __is_standard_layout(ByteSpinlock) && __is_trivially_destructible(ByteSpinlock),
              "ByteSpinlock must be 1 byte, standard-layout, and trivially destructible");

class [[nodiscard]] OZ_SCOPED_CAPABILITY ByteSpinlockGuard {
private:
    ByteSpinlock& lock_;

public:
    ByteSpinlockGuard(ByteSpinlock& lock,
                      LockRank rank,
                      const char* name = "byte_spinlock",
                      std::uint8_t sub_rank = 0) noexcept OZ_ACQUIRE(lock)
        : lock_(lock) {
        lock_.lock(rank, sub_rank, name);
    }

    ~ByteSpinlockGuard() noexcept OZ_RELEASE() {
        lock_.unlock();
    }

    ByteSpinlockGuard(const ByteSpinlockGuard&) = delete;
    ByteSpinlockGuard& operator=(const ByteSpinlockGuard&) = delete;
    ByteSpinlockGuard(ByteSpinlockGuard&&) = delete;
    ByteSpinlockGuard& operator=(ByteSpinlockGuard&&) = delete;
};

class SpinlockGuard;

// Standard TTAS spinlock (IF=0 non-preemptive kernel assumption).
// Zero metadata overhead in release builds (1 byte).
class OZ_CAPABILITY("mutex") Spinlock {
private:
#ifdef OZ_LOCKDEP
    const char*               name_{"spinlock"};
    LockRank                  rank_{LockRank::Rank2_ObjectState};
    std::uint8_t              default_sub_rank_{0};
#endif
    std::atomic<std::uint8_t> locked_{0};

    friend class SpinlockGuard;

public:
    constexpr Spinlock() noexcept = default;
    explicit constexpr Spinlock([[maybe_unused]] LockRank rank,
                                [[maybe_unused]] const char* name = "spinlock",
                                [[maybe_unused]] std::uint8_t default_sub_rank = 0) noexcept
#ifdef OZ_LOCKDEP
        : name_(name), rank_(rank), default_sub_rank_(default_sub_rank)
#endif
    {}

    Spinlock(const Spinlock&) = delete;
    Spinlock& operator=(const Spinlock&) = delete;
    Spinlock(Spinlock&&) = delete;
    Spinlock& operator=(Spinlock&&) = delete;
    ~Spinlock() = default;

    void lock() noexcept OZ_ACQUIRE() {
#ifdef OZ_LOCKDEP
        OZ_LOCKDEP_ON_ACQUIRE(rank_, default_sub_rank_, lock_address(), name_);
#endif
        detail::ttas_acquire(locked_);
    }

    void lock([[maybe_unused]] std::uint8_t sub_rank) noexcept OZ_ACQUIRE() {
#ifdef OZ_LOCKDEP
        OZ_LOCKDEP_ON_ACQUIRE(rank_, sub_rank, lock_address(), name_);
#endif
        detail::ttas_acquire(locked_);
    }

    void unlock() noexcept OZ_RELEASE() {
        OZ_LOCKDEP_ON_RELEASE(lock_address());
        detail::ttas_release(locked_);
    }

    [[nodiscard]] SpinlockGuard acquire() noexcept OZ_NO_THREAD_SAFETY_ANALYSIS;
    [[nodiscard]] SpinlockGuard acquire(std::uint8_t sub_rank) noexcept OZ_NO_THREAD_SAFETY_ANALYSIS;

    bool is_locked_debug() const noexcept {
        return locked_.load(std::impl::memory_order::relaxed) != 0;
    }

    std::uintptr_t lock_address() const noexcept {
        return reinterpret_cast<std::uintptr_t>(&locked_);
    }

    const Spinlock& operator!() const noexcept { return *this; }
};

#ifndef OZ_LOCKDEP
static_assert(sizeof(Spinlock) == 1 && alignof(Spinlock) == 1,
              "Spinlock must be 1 byte when OZ_LOCKDEP is disabled");
#endif

class [[nodiscard]] OZ_SCOPED_CAPABILITY SpinlockGuard {
private:
    Spinlock& lock_;

public:
    explicit SpinlockGuard(Spinlock& lock) noexcept OZ_ACQUIRE(lock)
        : lock_(lock) {
        lock_.lock();
    }

    SpinlockGuard(Spinlock& lock, std::uint8_t sub_rank) noexcept OZ_ACQUIRE(lock)
        : lock_(lock) {
        lock_.lock(sub_rank);
    }

    ~SpinlockGuard() noexcept OZ_RELEASE() {
        lock_.unlock();
    }

    SpinlockGuard(const SpinlockGuard&) = delete;
    SpinlockGuard& operator=(const SpinlockGuard&) = delete;
    SpinlockGuard(SpinlockGuard&&) = delete;
    SpinlockGuard& operator=(SpinlockGuard&&) = delete;
};

inline SpinlockGuard Spinlock::acquire() noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
    return SpinlockGuard(*this);
}

inline SpinlockGuard Spinlock::acquire(std::uint8_t sub_rank) noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
    return SpinlockGuard(*this, sub_rank);
}

// Acquire two same-rank locks in ascending address order (deduplicating if &a == &b).
template <typename LockT>
class ScopedLockPair;

template <>
class [[nodiscard]] ScopedLockPair<Spinlock> {
private:
    Spinlock* first_{nullptr};
    Spinlock* second_{nullptr};

public:
    ScopedLockPair(Spinlock& a, Spinlock& b) noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
        if (&a == &b) {
            first_ = &a;
            first_->lock();
        } else if (a.lock_address() < b.lock_address()) {
            first_ = &a;
            second_ = &b;
            first_->lock();
            second_->lock();
        } else {
            first_ = &b;
            second_ = &a;
            first_->lock();
            second_->lock();
        }
    }

    ScopedLockPair(Spinlock& a, Spinlock& b, std::uint8_t sub_rank) noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
        if (&a == &b) {
            first_ = &a;
            first_->lock(sub_rank);
        } else if (a.lock_address() < b.lock_address()) {
            first_ = &a;
            second_ = &b;
            first_->lock(sub_rank);
            second_->lock(sub_rank);
        } else {
            first_ = &b;
            second_ = &a;
            first_->lock(sub_rank);
            second_->lock(sub_rank);
        }
    }

    ~ScopedLockPair() noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
        if (second_) {
            second_->unlock();
        }
        if (first_) {
            first_->unlock();
        }
    }

    ScopedLockPair(const ScopedLockPair&) = delete;
    ScopedLockPair& operator=(const ScopedLockPair&) = delete;
    ScopedLockPair(ScopedLockPair&&) = delete;
    ScopedLockPair& operator=(ScopedLockPair&&) = delete;
};

template <>
class [[nodiscard]] ScopedLockPair<ByteSpinlock> {
private:
    ByteSpinlock* first_{nullptr};
    ByteSpinlock* second_{nullptr};

public:
    ScopedLockPair(ByteSpinlock& a,
                   ByteSpinlock& b,
                   LockRank rank,
                   const char* name = "byte_spinlock",
                   std::uint8_t sub_rank = 0) noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
        if (&a == &b) {
            first_ = &a;
            first_->lock(rank, sub_rank, name);
        } else if (a.lock_address() < b.lock_address()) {
            first_ = &a;
            second_ = &b;
            first_->lock(rank, sub_rank, name);
            second_->lock(rank, sub_rank, name);
        } else {
            first_ = &b;
            second_ = &a;
            first_->lock(rank, sub_rank, name);
            second_->lock(rank, sub_rank, name);
        }
    }

    ~ScopedLockPair() noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
        if (second_) {
            second_->unlock();
        }
        if (first_) {
            first_->unlock();
        }
    }

    ScopedLockPair(const ScopedLockPair&) = delete;
    ScopedLockPair& operator=(const ScopedLockPair&) = delete;
    ScopedLockPair(ScopedLockPair&&) = delete;
    ScopedLockPair& operator=(ScopedLockPair&&) = delete;
};

[[nodiscard]] inline ScopedLockPair<Spinlock> lock_two_ordered(Spinlock& a, Spinlock& b) noexcept {
    return ScopedLockPair<Spinlock>(a, b);
}

[[nodiscard]] inline ScopedLockPair<Spinlock> lock_two_ordered(
    Spinlock& a, Spinlock& b, std::uint8_t sub_rank) noexcept {
    return ScopedLockPair<Spinlock>(a, b, sub_rank);
}

[[nodiscard]] inline ScopedLockPair<ByteSpinlock> lock_two_ordered(
    ByteSpinlock& a,
    ByteSpinlock& b,
    LockRank rank,
    const char* name = "byte_spinlock",
    std::uint8_t sub_rank = 0) noexcept {
    return ScopedLockPair<ByteSpinlock>(a, b, rank, name, sub_rank);
}

// Acquire up to MaxN same-rank locks in ascending lock_address() order, skipping nullptr
// and deduplicating identical addresses. Releases in strict reverse LIFO order.
template <typename LockT, std::size_t MaxN = 4>
class [[nodiscard]] ScopedLockSet {
    static_assert(MaxN >= 1, "ScopedLockSet requires MaxN >= 1");

private:
    LockT*      locks_[MaxN]{};
    std::size_t count_{0};

    void sort_and_dedup(std::size_t n) noexcept {
        for (std::size_t i = 1; i < n; ++i) {
            LockT* key = locks_[i];
            const std::uintptr_t key_addr = key->lock_address();
            std::size_t j = i;
            while (j > 0 && locks_[j - 1]->lock_address() > key_addr) {
                locks_[j] = locks_[j - 1];
                --j;
            }
            locks_[j] = key;
        }
        std::size_t unique = 0;
        for (std::size_t i = 0; i < n; ++i) {
            if (unique == 0 || locks_[i]->lock_address() != locks_[unique - 1]->lock_address()) {
                locks_[unique++] = locks_[i];
            }
        }
        count_ = unique;
    }

public:
    ScopedLockSet() noexcept = default;

    template <typename... PtrArgs>
        requires std::is_same_v<LockT, Spinlock> && (sizeof...(PtrArgs) <= MaxN)
    explicit ScopedLockSet(PtrArgs... ptrs) noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
        std::size_t n = 0;
        auto push = [&](Spinlock* p) noexcept {
            if (p != nullptr) {
                locks_[n++] = p;
            }
        };
        (push(ptrs), ...);
        sort_and_dedup(n);
        for (std::size_t i = 0; i < count_; ++i) {
            locks_[i]->lock();
        }
    }

    template <typename... PtrArgs>
        requires std::is_same_v<LockT, Spinlock> && (sizeof...(PtrArgs) <= MaxN)
    explicit ScopedLockSet(std::uint8_t sub_rank, PtrArgs... ptrs) noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
        std::size_t n = 0;
        auto push = [&](Spinlock* p) noexcept {
            if (p != nullptr) {
                locks_[n++] = p;
            }
        };
        (push(ptrs), ...);
        sort_and_dedup(n);
        for (std::size_t i = 0; i < count_; ++i) {
            locks_[i]->lock(sub_rank);
        }
    }

    template <typename... PtrArgs>
        requires std::is_same_v<LockT, ByteSpinlock> && (sizeof...(PtrArgs) <= MaxN)
    explicit ScopedLockSet(LockRank rank,
                           const char* name,
                           std::uint8_t sub_rank,
                           PtrArgs... ptrs) noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
        std::size_t n = 0;
        auto push = [&](ByteSpinlock* p) noexcept {
            if (p != nullptr) {
                locks_[n++] = p;
            }
        };
        (push(ptrs), ...);
        sort_and_dedup(n);
        for (std::size_t i = 0; i < count_; ++i) {
            locks_[i]->lock(rank, sub_rank, name);
        }
    }

    ~ScopedLockSet() noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
        unlock_all();
    }

    void unlock_all() noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
        while (count_ > 0) {
            locks_[--count_]->unlock();
            locks_[count_] = nullptr;
        }
    }

    std::size_t locked_count() const noexcept { return count_; }

    ScopedLockSet(const ScopedLockSet&) = delete;
    ScopedLockSet& operator=(const ScopedLockSet&) = delete;
    ScopedLockSet(ScopedLockSet&&) = delete;
    ScopedLockSet& operator=(ScopedLockSet&&) = delete;
};

} // namespace oz
