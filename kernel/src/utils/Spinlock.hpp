#pragma once

#include "utils/LockAnnotations.hpp"
#include "utils/Lockdep.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace oz {

[[noreturn]] void kernel_panic(const char* msg);
// Remote IPI polling hook (connected to CpuLocal::pending_ipi_senders in Issue 0141).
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

// Untyped 1-byte TTAS spinlock embedded inside CdtHeader (shared by CapSlot and CdtRoot).
// Always acquired through a typed ByteSpinlockRef<LockClass> returned by accessors.
class OZ_CAPABILITY("mutex") RawByteSpinlock {
private:
    std::atomic<std::uint8_t> locked_{0};

public:
    constexpr RawByteSpinlock() noexcept = default;
    RawByteSpinlock(const RawByteSpinlock&) = delete;
    RawByteSpinlock& operator=(const RawByteSpinlock&) = delete;
    RawByteSpinlock(RawByteSpinlock&&) = delete;
    RawByteSpinlock& operator=(RawByteSpinlock&&) = delete;
    ~RawByteSpinlock() = default;

    void lock([[maybe_unused]] LockClass cls,
              [[maybe_unused]] std::uint8_t sub_rank = 0,
              [[maybe_unused]] const char* name = "byte_spinlock") noexcept OZ_ACQUIRE() {
        OZ_LOCKDEP_ON_ACQUIRE(cls, sub_rank, lock_address(), name);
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

    const RawByteSpinlock& operator!() const noexcept { return *this; }
};
static_assert(sizeof(RawByteSpinlock) == 1 && alignof(RawByteSpinlock) == 1 &&
              __is_standard_layout(RawByteSpinlock) && __is_trivially_destructible(RawByteSpinlock),
              "RawByteSpinlock must be 1 byte, standard-layout, and trivially destructible");

// Lightweight nullable non-owning typed handle for RawByteSpinlock.
template <LockClass Cls>
class ByteSpinlockRef {
private:
    RawByteSpinlock* ptr_{nullptr};

public:
    static constexpr LockClass lock_class = Cls;

    constexpr ByteSpinlockRef() noexcept = default;
    constexpr ByteSpinlockRef(std::nullptr_t) noexcept : ptr_(nullptr) {}
    explicit constexpr ByteSpinlockRef(RawByteSpinlock& raw) noexcept : ptr_(&raw) {}
    explicit constexpr ByteSpinlockRef(RawByteSpinlock* raw) noexcept : ptr_(raw) {}

    explicit constexpr operator bool() const noexcept { return ptr_ != nullptr; }
    constexpr RawByteSpinlock* raw_ptr() const noexcept { return ptr_; }

    bool is_locked_debug() const noexcept {
        return ptr_ != nullptr && ptr_->is_locked_debug();
    }

    std::uintptr_t lock_address() const noexcept {
        return ptr_ != nullptr ? ptr_->lock_address() : 0;
    }

    void lock(const char* name = "byte_spinlock",
              std::uint8_t sub_rank = 0) const noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
        if (ptr_ != nullptr) {
            ptr_->lock(Cls, sub_rank, name);
        }
    }

    void unlock() const noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
        if (ptr_ != nullptr) {
            ptr_->unlock();
        }
    }

    friend constexpr bool operator==(ByteSpinlockRef a, ByteSpinlockRef b) noexcept = default;
};

template <typename LockT>
class SpinlockGuard;

// Typed TTAS spinlock (IF=0 non-preemptive kernel assumption).
// Zero metadata overhead in release builds (1 byte).
template <LockClass Cls>
class OZ_CAPABILITY("mutex") Spinlock {
private:
#ifdef OZ_LOCKDEP
    const char*               name_{"spinlock"};
    std::uint8_t              default_sub_rank_{0};
#endif
    std::atomic<std::uint8_t> locked_{0};

public:
    static constexpr LockClass lock_class = Cls;

    constexpr Spinlock() noexcept = default;
    explicit constexpr Spinlock([[maybe_unused]] const char* name,
                                [[maybe_unused]] std::uint8_t default_sub_rank = 0) noexcept
#ifdef OZ_LOCKDEP
        : name_(name), default_sub_rank_(default_sub_rank)
#endif
    {}

    Spinlock(const Spinlock&) = delete;
    Spinlock& operator=(const Spinlock&) = delete;
    Spinlock(Spinlock&&) = delete;
    Spinlock& operator=(Spinlock&&) = delete;
    ~Spinlock() = default;

    void lock() noexcept OZ_ACQUIRE() {
#ifdef OZ_LOCKDEP
        OZ_LOCKDEP_ON_ACQUIRE(Cls, default_sub_rank_, lock_address(), name_);
#endif
        detail::ttas_acquire(locked_);
    }

    void lock([[maybe_unused]] std::uint8_t sub_rank) noexcept OZ_ACQUIRE() {
#ifdef OZ_LOCKDEP
        OZ_LOCKDEP_ON_ACQUIRE(Cls, sub_rank, lock_address(), name_);
#endif
        detail::ttas_acquire(locked_);
    }

    void unlock() noexcept OZ_RELEASE() {
        OZ_LOCKDEP_ON_RELEASE(lock_address());
        detail::ttas_release(locked_);
    }

    [[nodiscard]] SpinlockGuard<Spinlock<Cls>> acquire() noexcept OZ_NO_THREAD_SAFETY_ANALYSIS;
    [[nodiscard]] SpinlockGuard<Spinlock<Cls>> acquire(std::uint8_t sub_rank) noexcept OZ_NO_THREAD_SAFETY_ANALYSIS;

    bool is_locked_debug() const noexcept {
        return locked_.load(std::impl::memory_order::relaxed) != 0;
    }

    std::uintptr_t lock_address() const noexcept {
        return reinterpret_cast<std::uintptr_t>(&locked_);
    }

    const Spinlock& operator!() const noexcept { return *this; }
};

#ifndef OZ_LOCKDEP
static_assert(sizeof(Spinlock<LockClass::ExecLock>) == 1 &&
              alignof(Spinlock<LockClass::ExecLock>) == 1,
              "Spinlock<Cls> must be 1 byte when OZ_LOCKDEP is disabled");
#endif

template <LockClass Cls>
class [[nodiscard]] OZ_SCOPED_CAPABILITY SpinlockGuard<Spinlock<Cls>> {
private:
    Spinlock<Cls>& lock_;

public:
    explicit SpinlockGuard(Spinlock<Cls>& lock) noexcept OZ_ACQUIRE(lock)
        : lock_(lock) {
        lock_.lock();
    }

    SpinlockGuard(Spinlock<Cls>& lock, std::uint8_t sub_rank) noexcept OZ_ACQUIRE(lock)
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

template <LockClass Cls>
class [[nodiscard]] SpinlockGuard<ByteSpinlockRef<Cls>> {
private:
    ByteSpinlockRef<Cls> lock_{};

public:
    explicit SpinlockGuard(ByteSpinlockRef<Cls> lock,
                           const char* name = "byte_spinlock",
                           std::uint8_t sub_rank = 0) noexcept OZ_NO_THREAD_SAFETY_ANALYSIS
        : lock_(lock) {
        lock_.lock(name, sub_rank);
    }

    ~SpinlockGuard() noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
        lock_.unlock();
    }

    SpinlockGuard(const SpinlockGuard&) = delete;
    SpinlockGuard& operator=(const SpinlockGuard&) = delete;
    SpinlockGuard(SpinlockGuard&&) = delete;
    SpinlockGuard& operator=(SpinlockGuard&&) = delete;
};

// Explicit CTAD deduction guides (C++23 does not synthesize guides from partial specializations).
template <LockClass Cls>
SpinlockGuard(Spinlock<Cls>&) -> SpinlockGuard<Spinlock<Cls>>;
template <LockClass Cls>
SpinlockGuard(Spinlock<Cls>&, std::uint8_t) -> SpinlockGuard<Spinlock<Cls>>;
template <LockClass Cls>
SpinlockGuard(ByteSpinlockRef<Cls>, const char* = "byte_spinlock", std::uint8_t = 0)
    -> SpinlockGuard<ByteSpinlockRef<Cls>>;

template <LockClass Cls>
inline SpinlockGuard<Spinlock<Cls>> Spinlock<Cls>::acquire() noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
    return SpinlockGuard<Spinlock<Cls>>(*this);
}

template <LockClass Cls>
inline SpinlockGuard<Spinlock<Cls>> Spinlock<Cls>::acquire(std::uint8_t sub_rank) noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
    return SpinlockGuard<Spinlock<Cls>>(*this, sub_rank);
}

// Acquire two same-class locks in ascending address order (deduplicating if same address).
template <typename LockT>
class ScopedLockPair;

template <LockClass Cls>
class [[nodiscard]] ScopedLockPair<Spinlock<Cls>> {
    static_assert(lockdep::kAllowsSameClassNesting[static_cast<std::uint8_t>(Cls)],
                  "LockClass forbids nested same-class acquisition");

private:
    Spinlock<Cls>* first_{nullptr};
    Spinlock<Cls>* second_{nullptr};

public:
    ScopedLockPair(Spinlock<Cls>& a, Spinlock<Cls>& b) noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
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

    ScopedLockPair(Spinlock<Cls>& a, Spinlock<Cls>& b, std::uint8_t sub_rank) noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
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

template <LockClass Cls>
class [[nodiscard]] ScopedLockPair<ByteSpinlockRef<Cls>> {
    static_assert(lockdep::kAllowsSameClassNesting[static_cast<std::uint8_t>(Cls)],
                  "LockClass forbids nested same-class acquisition");

private:
    ByteSpinlockRef<Cls> first_{};
    ByteSpinlockRef<Cls> second_{};

public:
    ScopedLockPair(ByteSpinlockRef<Cls> a,
                   ByteSpinlockRef<Cls> b,
                   const char* name = "byte_spinlock",
                   std::uint8_t sub_rank = 0) noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
        if (!a && !b) {
            return;
        }
        if (!a) {
            first_ = b;
            first_.lock(name, sub_rank);
        } else if (!b || a.lock_address() == b.lock_address()) {
            first_ = a;
            first_.lock(name, sub_rank);
        } else if (a.lock_address() < b.lock_address()) {
            first_ = a;
            second_ = b;
            first_.lock(name, sub_rank);
            second_.lock(name, sub_rank);
        } else {
            first_ = b;
            second_ = a;
            first_.lock(name, sub_rank);
            second_.lock(name, sub_rank);
        }
    }

    ~ScopedLockPair() noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
        if (second_) {
            second_.unlock();
        }
        if (first_) {
            first_.unlock();
        }
    }

    ScopedLockPair(const ScopedLockPair&) = delete;
    ScopedLockPair& operator=(const ScopedLockPair&) = delete;
    ScopedLockPair(ScopedLockPair&&) = delete;
    ScopedLockPair& operator=(ScopedLockPair&&) = delete;
};

template <LockClass Cls>
    requires (lockdep::kAllowsSameClassNesting[static_cast<std::uint8_t>(Cls)])
[[nodiscard]] inline ScopedLockPair<Spinlock<Cls>> lock_two_ordered(
    Spinlock<Cls>& a, Spinlock<Cls>& b) noexcept {
    return ScopedLockPair<Spinlock<Cls>>(a, b);
}

template <LockClass Cls>
    requires (lockdep::kAllowsSameClassNesting[static_cast<std::uint8_t>(Cls)])
[[nodiscard]] inline ScopedLockPair<Spinlock<Cls>> lock_two_ordered(
    Spinlock<Cls>& a, Spinlock<Cls>& b, std::uint8_t sub_rank) noexcept {
    return ScopedLockPair<Spinlock<Cls>>(a, b, sub_rank);
}

template <LockClass Cls>
    requires (lockdep::kAllowsSameClassNesting[static_cast<std::uint8_t>(Cls)])
[[nodiscard]] inline ScopedLockPair<ByteSpinlockRef<Cls>> lock_two_ordered(
    ByteSpinlockRef<Cls> a,
    ByteSpinlockRef<Cls> b,
    const char* name = "byte_spinlock",
    std::uint8_t sub_rank = 0) noexcept {
    return ScopedLockPair<ByteSpinlockRef<Cls>>(a, b, name, sub_rank);
}

// Acquire up to MaxN same-class locks in ascending lock_address() order, skipping empty/nullptr
// handles and deduplicating identical addresses. Releases in strict reverse LIFO order.
template <typename LockT, std::size_t MaxN = 4>
class ScopedLockSet;

template <LockClass Cls, std::size_t MaxN>
class [[nodiscard]] ScopedLockSet<Spinlock<Cls>, MaxN> {
    static_assert(MaxN >= 1, "ScopedLockSet requires MaxN >= 1");
    static_assert(lockdep::kAllowsSameClassNesting[static_cast<std::uint8_t>(Cls)],
                  "LockClass forbids nested same-class acquisition");

private:
    Spinlock<Cls>* locks_[MaxN]{};
    std::size_t    count_{0};

    void sort_and_dedup(std::size_t n) noexcept {
        for (std::size_t i = 1; i < n; ++i) {
            Spinlock<Cls>* key = locks_[i];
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
        requires (sizeof...(PtrArgs) >= 1 && sizeof...(PtrArgs) <= MaxN &&
                  ((std::is_same_v<std::decay_t<PtrArgs>, Spinlock<Cls>*> ||
                    std::is_same_v<std::decay_t<PtrArgs>, std::nullptr_t>) && ...))
    explicit ScopedLockSet(PtrArgs... ptrs) noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
        std::size_t n = 0;
        auto push = [&](Spinlock<Cls>* p) noexcept {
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
        requires (sizeof...(PtrArgs) <= MaxN &&
                  ((std::is_same_v<std::decay_t<PtrArgs>, Spinlock<Cls>*> ||
                    std::is_same_v<std::decay_t<PtrArgs>, std::nullptr_t>) && ...))
    explicit ScopedLockSet(std::uint8_t sub_rank, PtrArgs... ptrs) noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
        std::size_t n = 0;
        auto push = [&](Spinlock<Cls>* p) noexcept {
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

template <LockClass Cls, std::size_t MaxN>
class [[nodiscard]] ScopedLockSet<ByteSpinlockRef<Cls>, MaxN> {
    static_assert(MaxN >= 1, "ScopedLockSet requires MaxN >= 1");
    static_assert(lockdep::kAllowsSameClassNesting[static_cast<std::uint8_t>(Cls)],
                  "LockClass forbids nested same-class acquisition");

private:
    ByteSpinlockRef<Cls> locks_[MaxN]{};
    std::size_t          count_{0};

    void sort_and_dedup(std::size_t n) noexcept {
        for (std::size_t i = 1; i < n; ++i) {
            ByteSpinlockRef<Cls> key = locks_[i];
            const std::uintptr_t key_addr = key.lock_address();
            std::size_t j = i;
            while (j > 0 && locks_[j - 1].lock_address() > key_addr) {
                locks_[j] = locks_[j - 1];
                --j;
            }
            locks_[j] = key;
        }
        std::size_t unique = 0;
        for (std::size_t i = 0; i < n; ++i) {
            if (unique == 0 || locks_[i].lock_address() != locks_[unique - 1].lock_address()) {
                locks_[unique++] = locks_[i];
            }
        }
        count_ = unique;
    }

public:
    ScopedLockSet() noexcept = default;

    template <typename... RefArgs>
        requires (sizeof...(RefArgs) <= MaxN &&
                  ((std::is_same_v<std::decay_t<RefArgs>, ByteSpinlockRef<Cls>> ||
                    std::is_same_v<std::decay_t<RefArgs>, std::nullptr_t>) && ...))
    explicit ScopedLockSet(const char* name, std::uint8_t sub_rank, RefArgs... refs) noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
        std::size_t n = 0;
        auto push = [&](ByteSpinlockRef<Cls> r) noexcept {
            if (r) {
                locks_[n++] = r;
            }
        };
        (push(refs), ...);
        sort_and_dedup(n);
        for (std::size_t i = 0; i < count_; ++i) {
            locks_[i].lock(name, sub_rank);
        }
    }

    template <typename... RefArgs>
        requires (sizeof...(RefArgs) <= MaxN &&
                  ((std::is_same_v<std::decay_t<RefArgs>, ByteSpinlockRef<Cls>> ||
                    std::is_same_v<std::decay_t<RefArgs>, std::nullptr_t>) && ...))
    explicit ScopedLockSet(const char* name, RefArgs... refs) noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
        std::size_t n = 0;
        auto push = [&](ByteSpinlockRef<Cls> r) noexcept {
            if (r) {
                locks_[n++] = r;
            }
        };
        (push(refs), ...);
        sort_and_dedup(n);
        for (std::size_t i = 0; i < count_; ++i) {
            locks_[i].lock(name, 0);
        }
    }

    ~ScopedLockSet() noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
        unlock_all();
    }

    void unlock_all() noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
        while (count_ > 0) {
            locks_[--count_].unlock();
            locks_[count_] = {};
        }
    }

    std::size_t locked_count() const noexcept { return count_; }

    ScopedLockSet(const ScopedLockSet&) = delete;
    ScopedLockSet& operator=(const ScopedLockSet&) = delete;
    ScopedLockSet(ScopedLockSet&&) = delete;
    ScopedLockSet& operator=(ScopedLockSet&&) = delete;
};

template <LockClass Cls, typename... Rest>
    requires (lockdep::kAllowsSameClassNesting[static_cast<std::uint8_t>(Cls)] &&
              ((std::is_same_v<std::decay_t<Rest>, ByteSpinlockRef<Cls>> ||
                std::is_same_v<std::decay_t<Rest>, std::nullptr_t>) && ...))
[[nodiscard]] inline ScopedLockSet<ByteSpinlockRef<Cls>, 1 + sizeof...(Rest)>
lock_set_ordered(const char* name, ByteSpinlockRef<Cls> first, Rest... rest) noexcept {
    return ScopedLockSet<ByteSpinlockRef<Cls>, 1 + sizeof...(Rest)>(name, 0, first, rest...);
}

template <LockClass Cls, typename... Rest>
    requires (lockdep::kAllowsSameClassNesting[static_cast<std::uint8_t>(Cls)] &&
              ((std::is_same_v<std::decay_t<Rest>, ByteSpinlockRef<Cls>> ||
                std::is_same_v<std::decay_t<Rest>, std::nullptr_t>) && ...))
[[nodiscard]] inline ScopedLockSet<ByteSpinlockRef<Cls>, 1 + sizeof...(Rest)>
lock_set_ordered(const char* name, std::uint8_t sub_rank, ByteSpinlockRef<Cls> first, Rest... rest) noexcept {
    return ScopedLockSet<ByteSpinlockRef<Cls>, 1 + sizeof...(Rest)>(name, sub_rank, first, rest...);
}

template <LockClass Cls, typename... Rest>
    requires (lockdep::kAllowsSameClassNesting[static_cast<std::uint8_t>(Cls)] &&
              ((std::is_same_v<std::decay_t<Rest>, Spinlock<Cls>*> ||
                std::is_same_v<std::decay_t<Rest>, std::nullptr_t>) && ...))
[[nodiscard]] inline ScopedLockSet<Spinlock<Cls>, 1 + sizeof...(Rest)>
lock_set_ordered(Spinlock<Cls>* first, Rest... rest) noexcept {
    return ScopedLockSet<Spinlock<Cls>, 1 + sizeof...(Rest)>(first, rest...);
}

template <LockClass Cls, typename... Rest>
    requires (lockdep::kAllowsSameClassNesting[static_cast<std::uint8_t>(Cls)] &&
              ((std::is_same_v<std::decay_t<Rest>, Spinlock<Cls>*> ||
                std::is_same_v<std::decay_t<Rest>, std::nullptr_t>) && ...))
[[nodiscard]] inline ScopedLockSet<Spinlock<Cls>, 1 + sizeof...(Rest)>
lock_set_ordered(std::uint8_t sub_rank, Spinlock<Cls>* first, Rest... rest) noexcept {
    return ScopedLockSet<Spinlock<Cls>, 1 + sizeof...(Rest)>(sub_rank, first, rest...);
}

} // namespace oz
