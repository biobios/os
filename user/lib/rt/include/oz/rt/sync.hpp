#pragma once

#include <oz/CapabilityTypes.hpp>
#include <oz/sys/cptr.hpp>
#include <atomic>
#include <cstdint>

namespace oz::rt {

// Lightweight TTAS spinlock requiring no capabilities.
class Spinlock {
public:
    constexpr Spinlock() noexcept = default;

    Spinlock(const Spinlock&) = delete;
    Spinlock& operator=(const Spinlock&) = delete;
    Spinlock(Spinlock&&) = delete;
    Spinlock& operator=(Spinlock&&) = delete;

    [[nodiscard]] bool try_lock() noexcept {
        return locked_.exchange(1, std::impl::memory_order_acquire) == 0;
    }

    void lock() noexcept {
        while (locked_.exchange(1, std::impl::memory_order_acquire) != 0) {
            while (locked_.load(std::impl::memory_order_relaxed) != 0) {
                __asm__ volatile("pause" ::: "memory");
            }
        }
    }

    void unlock() noexcept {
        locked_.store(0, std::impl::memory_order_release);
    }

    [[nodiscard]] bool is_locked() const noexcept {
        return locked_.load(std::impl::memory_order_acquire) != 0;
    }

private:
    std::atomic<std::uint8_t> locked_{0};
};

// RAII lock guard for Spinlock / NotifMutex.
template <typename LockT>
class ScopedLock {
public:
    explicit ScopedLock(LockT& lock) noexcept : lock_(lock) {
        lock_.lock();
    }

    ~ScopedLock() noexcept {
        lock_.unlock();
    }

    ScopedLock(const ScopedLock&) = delete;
    ScopedLock& operator=(const ScopedLock&) = delete;
    ScopedLock(ScopedLock&&) = delete;
    ScopedLock& operator=(ScopedLock&&) = delete;

private:
    LockT& lock_;
};

// Blocking mutex parameterized by explicit non-owning Notification CPtrs.
// Fast path (uncontended) uses atomic CAS only (zero syscalls).
// Slow path (contended) waits/signals via oz::kproto::notif.
class NotifMutex {
public:
    constexpr NotifMutex() noexcept = default;

    constexpr NotifMutex(sys::CPtr recv_notif,
                         sys::CPtr send_notif,
                         NotifMask signal_mask = NotifMask{.lo = 1, .hi = 0}) noexcept
        : signal_mask_(normalize_mask(signal_mask)),
          recv_notif_(recv_notif),
          send_notif_(send_notif) {}

    NotifMutex(const NotifMutex&) = delete;
    NotifMutex& operator=(const NotifMutex&) = delete;
    NotifMutex(NotifMutex&&) = delete;
    NotifMutex& operator=(NotifMutex&&) = delete;

    // Must be called before concurrent access.
    void init(sys::CPtr recv_notif,
              sys::CPtr send_notif,
              NotifMask signal_mask = NotifMask{.lo = 1, .hi = 0}) noexcept {
        signal_mask_ = normalize_mask(signal_mask);
        recv_notif_ = recv_notif;
        send_notif_ = send_notif;
        state_.store(STATE_UNLOCKED, std::impl::memory_order_release);
    }

    [[nodiscard]] bool try_lock() noexcept {
        std::uint32_t expected = STATE_UNLOCKED;
        return state_.compare_exchange_strong(
            expected,
            STATE_LOCKED,
            std::impl::memory_order_acquire,
            std::impl::memory_order_relaxed);
    }

    void lock() noexcept {
        std::uint32_t expected = STATE_UNLOCKED;
        if (state_.compare_exchange_strong(
                expected,
                STATE_LOCKED,
                std::impl::memory_order_acquire,
                std::impl::memory_order_relaxed)) {
            return;
        }
        lock_slow();
    }

    void unlock() noexcept {
        std::uint32_t expected = STATE_LOCKED;
        if (state_.compare_exchange_strong(
                expected,
                STATE_UNLOCKED,
                std::impl::memory_order_release,
                std::impl::memory_order_relaxed)) {
            return;
        }
        unlock_slow();
    }

    [[nodiscard]] bool is_locked() const noexcept {
        return state_.load(std::impl::memory_order_acquire) != STATE_UNLOCKED;
    }

    [[nodiscard]] bool has_notification() const noexcept {
        return recv_notif_.is_valid() && send_notif_.is_valid();
    }

private:
    static constexpr std::uint32_t STATE_UNLOCKED = 0;
    static constexpr std::uint32_t STATE_LOCKED = 1;
    static constexpr std::uint32_t STATE_CONTENDED = 2;

    static constexpr NotifMask normalize_mask(NotifMask mask) noexcept {
        return mask.non_zero() ? mask : NotifMask{.lo = 1, .hi = 0};
    }

    void lock_slow() noexcept;
    void unlock_slow() noexcept;

    NotifMask signal_mask_{.lo = 1, .hi = 0};
    sys::CPtr recv_notif_{sys::CPTR_NULL};
    sys::CPtr send_notif_{sys::CPTR_NULL};
    std::atomic<std::uint32_t> state_{STATE_UNLOCKED};
};

// Cap-free thread-safe one-time initialization primitive.
class Once {
public:
    constexpr Once() noexcept = default;

    Once(const Once&) = delete;
    Once& operator=(const Once&) = delete;
    Once(Once&&) = delete;
    Once& operator=(Once&&) = delete;

    template <typename Fn>
    void call_once(Fn&& fn) {
        if (state_.load(std::impl::memory_order_acquire) == STATE_DONE) {
            return;
        }

        std::uint32_t expected = STATE_UNINIT;
        if (state_.compare_exchange_strong(
                expected,
                STATE_IN_PROGRESS,
                std::impl::memory_order_acq_rel,
                std::impl::memory_order_acquire)) {
            fn();
            state_.store(STATE_DONE, std::impl::memory_order_release);
            return;
        }

        while (state_.load(std::impl::memory_order_acquire) != STATE_DONE) {
            __asm__ volatile("pause" ::: "memory");
        }
    }

    [[nodiscard]] bool is_done() const noexcept {
        return state_.load(std::impl::memory_order_acquire) == STATE_DONE;
    }

private:
    static constexpr std::uint32_t STATE_UNINIT = 0;
    static constexpr std::uint32_t STATE_IN_PROGRESS = 1;
    static constexpr std::uint32_t STATE_DONE = 2;

    std::atomic<std::uint32_t> state_{STATE_UNINIT};
};

} // namespace oz::rt
