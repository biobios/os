#pragma once

#include "utils/Spinlock.hpp"
#include <type_traits>
#include <utility>

namespace oz {

struct in_place_lock_t {};
inline constexpr in_place_lock_t in_place_lock{};

// Type-level lock wrapper (analogous to Rust Mutex<T>).
// Protected data can only be accessed through the RAII Guard returned by lock().
//
// RAII invariant:
//   Any stack-local RefPtr<U> MUST be declared in an outer scope outside the Guard,
//   so that ~RefPtr() runs only AFTER the lock has been released.
template <typename T, typename LockT = Spinlock>
class Locked {
private:
    mutable LockT lock_{};
    T             data_ OZ_GUARDED_BY(lock_){};

public:
    class [[nodiscard]] Guard {
    private:
        LockT& lock_;
        T&     data_;

    public:
        Guard(LockT& l, T& d) noexcept
            requires std::is_same_v<LockT, Spinlock>
            OZ_NO_THREAD_SAFETY_ANALYSIS
            : lock_(l), data_(d) {
            lock_.lock();
        }

        Guard(LockT& l, T& d, std::uint8_t sub_rank) noexcept
            requires std::is_same_v<LockT, Spinlock>
            OZ_NO_THREAD_SAFETY_ANALYSIS
            : lock_(l), data_(d) {
            lock_.lock(sub_rank);
        }

        Guard(LockT& l, T& d, LockRank rank, const char* name, std::uint8_t sub_rank) noexcept
            requires std::is_same_v<LockT, ByteSpinlock>
            OZ_NO_THREAD_SAFETY_ANALYSIS
            : lock_(l), data_(d) {
            lock_.lock(rank, sub_rank, name);
        }

        ~Guard() noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
            lock_.unlock();
        }

        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;
        Guard(Guard&&) = delete;
        Guard& operator=(Guard&&) = delete;

        T* operator->() noexcept { return &data_; }
        T& operator*() noexcept { return data_; }
        T* get() noexcept { return &data_; }
    };

    class [[nodiscard]] ConstGuard {
    private:
        LockT&   lock_;
        const T& data_;

    public:
        ConstGuard(LockT& l, const T& d) noexcept
            requires std::is_same_v<LockT, Spinlock>
            OZ_NO_THREAD_SAFETY_ANALYSIS
            : lock_(l), data_(d) {
            lock_.lock();
        }

        ConstGuard(LockT& l, const T& d, std::uint8_t sub_rank) noexcept
            requires std::is_same_v<LockT, Spinlock>
            OZ_NO_THREAD_SAFETY_ANALYSIS
            : lock_(l), data_(d) {
            lock_.lock(sub_rank);
        }

        ConstGuard(LockT& l, const T& d, LockRank rank, const char* name, std::uint8_t sub_rank) noexcept
            requires std::is_same_v<LockT, ByteSpinlock>
            OZ_NO_THREAD_SAFETY_ANALYSIS
            : lock_(l), data_(d) {
            lock_.lock(rank, sub_rank, name);
        }

        ~ConstGuard() noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
            lock_.unlock();
        }

        ConstGuard(const ConstGuard&) = delete;
        ConstGuard& operator=(const ConstGuard&) = delete;
        ConstGuard(ConstGuard&&) = delete;
        ConstGuard& operator=(ConstGuard&&) = delete;

        const T* operator->() const noexcept { return &data_; }
        const T& operator*() const noexcept { return data_; }
        const T* get() const noexcept { return &data_; }
    };

    constexpr Locked() = default;

    explicit constexpr Locked(LockRank rank,
                              const char* name = "locked",
                              std::uint8_t default_sub_rank = 0)
        requires std::is_same_v<LockT, Spinlock>
        : lock_(rank, name, default_sub_rank) {}

    template <typename... Args>
    explicit constexpr Locked(in_place_lock_t, LockRank rank, const char* name, Args&&... args)
        requires std::is_same_v<LockT, Spinlock>
        : lock_(rank, name), data_(std::forward<Args>(args)...) {}

    template <typename... Args>
    explicit constexpr Locked(in_place_lock_t, Args&&... args)
        : data_(std::forward<Args>(args)...) {}

    Locked(const Locked&) = delete;
    Locked& operator=(const Locked&) = delete;
    Locked(Locked&&) = delete;
    Locked& operator=(Locked&&) = delete;
    ~Locked() = default;

    [[nodiscard]] Guard lock() noexcept
        requires std::is_same_v<LockT, Spinlock> {
        return Guard(lock_, data_);
    }

    [[nodiscard]] Guard lock(std::uint8_t sub_rank) noexcept
        requires std::is_same_v<LockT, Spinlock> {
        return Guard(lock_, data_, sub_rank);
    }

    [[nodiscard]] ConstGuard lock() const noexcept
        requires std::is_same_v<LockT, Spinlock> {
        return ConstGuard(lock_, data_);
    }

    [[nodiscard]] ConstGuard lock(std::uint8_t sub_rank) const noexcept
        requires std::is_same_v<LockT, Spinlock> {
        return ConstGuard(lock_, data_, sub_rank);
    }

    [[nodiscard]] Guard lock(LockRank rank,
                             const char* name = "locked",
                             std::uint8_t sub_rank = 0) noexcept
        requires std::is_same_v<LockT, ByteSpinlock> {
        return Guard(lock_, data_, rank, name, sub_rank);
    }

    [[nodiscard]] ConstGuard lock(LockRank rank,
                                  const char* name = "locked",
                                  std::uint8_t sub_rank = 0) const noexcept
        requires std::is_same_v<LockT, ByteSpinlock> {
        return ConstGuard(lock_, data_, rank, name, sub_rank);
    }

    LockT& raw_lock() noexcept { return lock_; }
    const LockT& raw_lock() const noexcept { return lock_; }

    // Unsynchronized access strictly for boot initialization or destructor when unshared.
    T& unsafe_get_unlocked() noexcept OZ_NO_THREAD_SAFETY_ANALYSIS { return data_; }
    const T& unsafe_get_unlocked() const noexcept OZ_NO_THREAD_SAFETY_ANALYSIS { return data_; }
};

} // namespace oz
