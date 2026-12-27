#pragma once

#include <oz/IPCProtocol.hpp>
#include "core/cap/RefPtr.hpp"
#include "utils/Lockdep.hpp"
#include <cstddef>
#include <utility>

namespace oz {

class Notification;

// Fixed-capacity stack queue for deferring Stateless Doorbell Notification::signal()
// calls until all kernel locks have been released (Tx 3, ASSERT_NO_LOCKS_HELD()).
class DeferredSignalList {
public:
    static constexpr std::size_t CAPACITY = 8;

    struct Entry {
        RefPtr<Notification> notif{};
        NotifMask            mask{};
    };

private:
    Entry       entries_[CAPACITY]{};
    std::size_t count_{0};

public:
    DeferredSignalList() noexcept = default;
    DeferredSignalList(const DeferredSignalList&) = delete;
    DeferredSignalList& operator=(const DeferredSignalList&) = delete;
    DeferredSignalList(DeferredSignalList&&) = delete;
    DeferredSignalList& operator=(DeferredSignalList&&) = delete;
    ~DeferredSignalList() = default;

    bool empty() const noexcept { return count_ == 0; }
    bool full() const noexcept { return count_ >= CAPACITY; }
    std::size_t size() const noexcept { return count_; }

    // Coalesces duplicate Notification* targets by OR-ing masks.
    // Returns false if the list is already full and the target was not coalesced.
    [[nodiscard]] bool push(RefPtr<Notification> notif, NotifMask mask) noexcept {
        if (!notif || mask.is_zero()) {
            return true;
        }
        for (std::size_t i = 0; i < count_; ++i) {
            if (entries_[i].notif == notif) {
                entries_[i].mask.lo |= mask.lo;
                entries_[i].mask.hi |= mask.hi;
                return true;
            }
        }
        if (count_ >= CAPACITY) {
            return false;
        }
        entries_[count_].notif = std::move(notif);
        entries_[count_].mask = mask;
        ++count_;
        return true;
    }

    void clear() noexcept {
        for (std::size_t i = 0; i < count_; ++i) {
            entries_[i].notif.reset();
            entries_[i].mask = {};
        }
        count_ = 0;
    }

    // Drains all queued signals outside locks (Tx 3). Defined in Notification.cpp.
    void flush() noexcept;

    // Raw entry pop helper for Notification.cpp
    bool pop_front(Entry& out) noexcept {
        if (count_ == 0) {
            return false;
        }
        out.notif = std::move(entries_[0].notif);
        out.mask = entries_[0].mask;
        for (std::size_t i = 1; i < count_; ++i) {
            entries_[i - 1].notif = std::move(entries_[i].notif);
            entries_[i - 1].mask = entries_[i].mask;
        }
        entries_[count_ - 1].notif.reset();
        entries_[count_ - 1].mask = {};
        --count_;
        return true;
    }
};

} // namespace oz
