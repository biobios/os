#include <oz/rt/sync.hpp>
#include <oz/kproto/notif.hpp>

namespace oz::rt {

void NotifMutex::lock_slow() noexcept {
    while (state_.exchange(STATE_CONTENDED, std::impl::memory_order_acq_rel) != STATE_UNLOCKED) {
        if (recv_notif_.is_valid() && send_notif_.is_valid()) {
            auto res = kproto::notif::wait(recv_notif_);
            if (!res.is_ok()) {
                __asm__ volatile("pause" ::: "memory");
            }
        } else {
            while (state_.load(std::impl::memory_order_relaxed) != STATE_UNLOCKED) {
                __asm__ volatile("pause" ::: "memory");
            }
        }
    }
}

void NotifMutex::unlock_slow() noexcept {
    state_.store(STATE_UNLOCKED, std::impl::memory_order_release);
    if (send_notif_.is_valid()) {
        (void)kproto::notif::signal(send_notif_, signal_mask_);
    }
}

} // namespace oz::rt
