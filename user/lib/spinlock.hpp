#pragma once

#include <oz/rt/sync.hpp>

namespace oz {

using UserSpinlock = rt::Spinlock;
using UserScopedLock = rt::ScopedLock<rt::Spinlock>;

} // namespace oz
