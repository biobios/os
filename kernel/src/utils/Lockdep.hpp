#pragma once

#include "utils/LockGraphGenerated.hpp"
#include <cstddef>
#include <cstdint>

namespace oz {

using lockdep::LockClass;

#ifdef OZ_LOCKDEP

enum class LockdepViolation : std::uint8_t {
    None               = 0,
    StackOverflow      = 1,
    LeafHeld           = 2,
    DisallowedEdge     = 3,
    SameClassOrder     = 4,
    SameClassForbidden = 5,
    RecursiveLock      = 6,
    LifoViolation      = 7,
    LocksStillHeld     = 8,
    ExecLockInvariant  = 9,
};

struct HeldLock {
    std::uintptr_t addr{0};
    const char*    name{nullptr};
    LockClass      cls{LockClass::ExecLock};
    std::uint8_t   sub_rank{0};
};

struct LockdepState {
    static constexpr std::size_t MAX_HELD_LOCKS = 16;

    HeldLock     lock_stack[MAX_HELD_LOCKS]{};
    std::uint8_t lock_depth{0};

    void reset() noexcept {
        lock_depth = 0;
    }

    LockdepViolation try_acquire(LockClass cls,
                                 std::uint8_t sub_rank,
                                 std::uintptr_t addr,
                                 const char* name) noexcept {
        const auto cls_idx = static_cast<std::uint8_t>(cls);
        if (cls_idx >= static_cast<std::uint8_t>(LockClass::Count)) {
            return LockdepViolation::DisallowedEdge;
        }
        for (std::uint8_t i = 0; i < lock_depth; ++i) {
            if (lock_stack[i].addr == addr) {
                return LockdepViolation::RecursiveLock;
            }
        }
        for (std::uint8_t i = 0; i < lock_depth; ++i) {
            const HeldLock& h = lock_stack[i];
            const auto h_idx = static_cast<std::uint8_t>(h.cls);
            if (lockdep::kIsLeafLock[h_idx]) {
                return LockdepViolation::LeafHeld;
            }
            if (h.cls == cls) {
                if (!lockdep::kAllowsSameClassNesting[cls_idx]) {
                    return LockdepViolation::SameClassForbidden;
                }
                if (sub_rank < h.sub_rank || (sub_rank == h.sub_rank && addr <= h.addr)) {
                    return LockdepViolation::SameClassOrder;
                }
            } else {
                if (!lockdep::kIsUniversalLeaf[cls_idx] &&
                    !lockdep::is_allowed_class_edge(h.cls, cls)) {
                    return LockdepViolation::DisallowedEdge;
                }
            }
        }
        if (lock_depth >= MAX_HELD_LOCKS) {
            return LockdepViolation::StackOverflow;
        }
        lock_stack[lock_depth] = HeldLock{addr, name, cls, sub_rank};
        ++lock_depth;
        return LockdepViolation::None;
    }

    LockdepViolation try_release(std::uintptr_t addr) noexcept {
        if (lock_depth == 0 || lock_stack[lock_depth - 1].addr != addr) {
            return LockdepViolation::LifoViolation;
        }
        --lock_depth;
        return LockdepViolation::None;
    }

    LockdepViolation check_no_locks_held() const noexcept {
        return (lock_depth != 0) ? LockdepViolation::LocksStillHeld : LockdepViolation::None;
    }

    LockdepViolation check_only_exec_lock_held(std::uintptr_t exec_lock_addr) const noexcept {
        if (lock_depth == 1 &&
            lock_stack[0].cls == LockClass::ExecLock &&
            lock_stack[0].addr == exec_lock_addr) {
            return LockdepViolation::None;
        }
        return LockdepViolation::ExecLockInvariant;
    }
};

namespace lockdep {

inline const char* violation_message(LockdepViolation v) noexcept {
    switch (v) {
        case LockdepViolation::None:
            return "lockdep: ok";
        case LockdepViolation::StackOverflow:
            return "lockdep: held lock stack overflow";
        case LockdepViolation::LeafHeld:
            return "lockdep: cannot acquire lock while holding leaf lock";
        case LockdepViolation::DisallowedEdge:
            return "lockdep: disallowed lock class transition (not in lock_graph.dsl)";
        case LockdepViolation::SameClassOrder:
            return "lockdep: same-class lock ordering violation";
        case LockdepViolation::SameClassForbidden:
            return "lockdep: nested acquisition forbidden for lock class";
        case LockdepViolation::RecursiveLock:
            return "lockdep: recursive lock acquisition detected";
        case LockdepViolation::LifoViolation:
            return "lockdep: non-LIFO lock release order detected";
        case LockdepViolation::LocksStillHeld:
            return "lockdep: locks still held at ASSERT_NO_LOCKS_HELD boundary";
        case LockdepViolation::ExecLockInvariant:
            return "lockdep: expected only ExecLock held";
    }
    return "lockdep: unknown violation";
}

void on_lock_acquire(LockClass cls, std::uint8_t sub_rank, std::uintptr_t addr, const char* name) noexcept;
void on_lock_release(std::uintptr_t addr) noexcept;
void assert_no_locks_held() noexcept;
void assert_only_exec_lock_held(std::uintptr_t exec_lock_addr) noexcept;

} // namespace lockdep

#define OZ_LOCKDEP_ON_ACQUIRE(cls, sub_rank, addr, name) \
    ::oz::lockdep::on_lock_acquire((cls), (sub_rank), (addr), (name))
#define OZ_LOCKDEP_ON_RELEASE(addr) \
    ::oz::lockdep::on_lock_release((addr))
#define ASSERT_NO_LOCKS_HELD() \
    ::oz::lockdep::assert_no_locks_held()
#define ASSERT_ONLY_EXEC_LOCK_HELD(addr) \
    ::oz::lockdep::assert_only_exec_lock_held((addr))

#else

#define OZ_LOCKDEP_ON_ACQUIRE(cls, sub_rank, addr, name) ((void)0)
#define OZ_LOCKDEP_ON_RELEASE(addr) ((void)0)
#define ASSERT_NO_LOCKS_HELD() ((void)0)
#define ASSERT_ONLY_EXEC_LOCK_HELD(addr) ((void)0)

#endif

} // namespace oz
