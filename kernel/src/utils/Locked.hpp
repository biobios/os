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
template <typename T, LockClass Cls>
class Locked {
private:
    using LockT = Spinlock<Cls>;

    mutable LockT lock_{};
    T             data_ OZ_GUARDED_BY(lock_){};

public:
    class [[nodiscard]] Guard {
    private:
        LockT& lock_;
        T&     data_;

    public:
        Guard(LockT& l, T& d) noexcept
            OZ_NO_THREAD_SAFETY_ANALYSIS
            : lock_(l), data_(d) {
            lock_.lock();
        }

        Guard(LockT& l, T& d, std::uint8_t sub_rank) noexcept
            OZ_NO_THREAD_SAFETY_ANALYSIS
            : lock_(l), data_(d) {
            lock_.lock(sub_rank);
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
            OZ_NO_THREAD_SAFETY_ANALYSIS
            : lock_(l), data_(d) {
            lock_.lock();
        }

        ConstGuard(LockT& l, const T& d, std::uint8_t sub_rank) noexcept
            OZ_NO_THREAD_SAFETY_ANALYSIS
            : lock_(l), data_(d) {
            lock_.lock(sub_rank);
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

    explicit constexpr Locked(const char* name, std::uint8_t default_sub_rank = 0)
        : lock_(name, default_sub_rank) {}

    template <typename... Args>
    explicit constexpr Locked(in_place_lock_t, const char* name, Args&&... args)
        : lock_(name), data_(std::forward<Args>(args)...) {}

    template <typename... Args>
    explicit constexpr Locked(in_place_lock_t, Args&&... args)
        : data_(std::forward<Args>(args)...) {}

    Locked(const Locked&) = delete;
    Locked& operator=(const Locked&) = delete;
    Locked(Locked&&) = delete;
    Locked& operator=(Locked&&) = delete;
    ~Locked() = default;

    [[nodiscard]] Guard lock() noexcept {
        return Guard(lock_, data_);
    }

    [[nodiscard]] Guard lock(std::uint8_t sub_rank) noexcept {
        return Guard(lock_, data_, sub_rank);
    }

    [[nodiscard]] ConstGuard lock() const noexcept {
        return ConstGuard(lock_, data_);
    }

    [[nodiscard]] ConstGuard lock(std::uint8_t sub_rank) const noexcept {
        return ConstGuard(lock_, data_, sub_rank);
    }

    LockT& raw_lock() noexcept { return lock_; }
    const LockT& raw_lock() const noexcept { return lock_; }

    // Unsynchronized access strictly for boot initialization or destructor when unshared.
    T& unsafe_get_unlocked() noexcept OZ_NO_THREAD_SAFETY_ANALYSIS { return data_; }
    const T& unsafe_get_unlocked() const noexcept OZ_NO_THREAD_SAFETY_ANALYSIS { return data_; }
};

} // namespace oz
