#pragma once

#include <cstddef>
#include <cstdint>

namespace oz {

enum class LockRank : std::uint8_t {
    Rank0_Exec         = 0, // CpuLocal::exec_lock
    Rank1_CapSlot      = 1, // CNode CapSlot
    Rank2_ObjectState  = 2, // RamObject / PageTable / IOPageTable / Endpoint / Device / IoApic / IRQHandler
    Rank3_Notification = 3, // Notification
    Rank4_SchedNode    = 4, // SchedNode (sub_rank: chain < other)
    Rank5_Tcb          = 5, // TCB (sub_rank: chain < other)
    Rank6_Cdt          = 6, // CdtRoot
    Rank7_HwLeaf       = 7, // Vtd / Serial leaf hardware locks
};

namespace LockSubRank {
inline constexpr std::uint8_t Endpoint     = 0;
inline constexpr std::uint8_t IommuGroup   = 0;
inline constexpr std::uint8_t PciDevice    = 1;
inline constexpr std::uint8_t IoApicGsi    = 1;
inline constexpr std::uint8_t IRQHandler   = 2;
inline constexpr std::uint8_t PageTableL4  = 3; // 3 + (4 - level) -> L4=3, L3=4, L2=5, L1=6
inline constexpr std::uint8_t IOPtBase     = 3; // 3 + (pt_levels - level)
} // namespace LockSubRank

#ifdef OZ_LOCKDEP

enum class LockdepViolation : std::uint8_t {
    None           = 0,
    StackOverflow  = 1,
    LeafHeld       = 2,
    RankInversion  = 3,
    SameRankOrder  = 4,
    RecursiveLock  = 5,
    LifoViolation     = 6,
    LocksStillHeld    = 7,
    ExecLockInvariant = 8,
};

struct HeldLock {
    std::uintptr_t addr{0};
    const char*    name{nullptr};
    LockRank       rank{LockRank::Rank0_Exec};
    std::uint8_t   sub_rank{0};
};

struct LockdepState {
    static constexpr std::size_t MAX_HELD_LOCKS = 16;

    HeldLock     lock_stack[MAX_HELD_LOCKS]{};
    std::uint8_t lock_depth{0};

    void reset() noexcept {
        lock_depth = 0;
    }

    LockdepViolation try_acquire(LockRank rank,
                                 std::uint8_t sub_rank,
                                 std::uintptr_t addr,
                                 const char* name) noexcept {
        for (std::uint8_t i = 0; i < lock_depth; ++i) {
            if (lock_stack[i].addr == addr) {
                return LockdepViolation::RecursiveLock;
            }
        }
        if (lock_depth > 0) {
            const HeldLock& top = lock_stack[lock_depth - 1];
            if (top.rank == LockRank::Rank7_HwLeaf) {
                return LockdepViolation::LeafHeld;
            }
            if (rank < top.rank) {
                return LockdepViolation::RankInversion;
            }
            if (rank == top.rank) {
                if (sub_rank < top.sub_rank) {
                    return LockdepViolation::SameRankOrder;
                }
                if (sub_rank == top.sub_rank && addr <= top.addr) {
                    return LockdepViolation::SameRankOrder;
                }
            }
        }
        if (lock_depth >= MAX_HELD_LOCKS) {
            return LockdepViolation::StackOverflow;
        }
        lock_stack[lock_depth] = HeldLock{addr, name, rank, sub_rank};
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
            lock_stack[0].rank == LockRank::Rank0_Exec &&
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
            return "lockdep: cannot acquire lock while holding Rank7 hardware leaf lock";
        case LockdepViolation::RankInversion:
            return "lockdep: lock rank inversion detected";
        case LockdepViolation::SameRankOrder:
            return "lockdep: same-rank lock ordering violation";
        case LockdepViolation::RecursiveLock:
            return "lockdep: recursive lock acquisition detected";
        case LockdepViolation::LifoViolation:
            return "lockdep: non-LIFO lock release order detected";
        case LockdepViolation::LocksStillHeld:
            return "lockdep: locks still held at ASSERT_NO_LOCKS_HELD boundary";
        case LockdepViolation::ExecLockInvariant:
            return "lockdep: expected only Rank0 exec_lock held";
    }
    return "lockdep: unknown violation";
}

void on_lock_acquire(LockRank rank, std::uint8_t sub_rank, std::uintptr_t addr, const char* name) noexcept;
void on_lock_release(std::uintptr_t addr) noexcept;
void assert_no_locks_held() noexcept;
void assert_only_exec_lock_held(std::uintptr_t exec_lock_addr) noexcept;

} // namespace lockdep

#define OZ_LOCKDEP_ON_ACQUIRE(rank, sub_rank, addr, name) \
    ::oz::lockdep::on_lock_acquire((rank), (sub_rank), (addr), (name))
#define OZ_LOCKDEP_ON_RELEASE(addr) \
    ::oz::lockdep::on_lock_release((addr))
#define ASSERT_NO_LOCKS_HELD() \
    ::oz::lockdep::assert_no_locks_held()
#define ASSERT_ONLY_EXEC_LOCK_HELD(addr) \
    ::oz::lockdep::assert_only_exec_lock_held((addr))

#else

#define OZ_LOCKDEP_ON_ACQUIRE(rank, sub_rank, addr, name) ((void)0)
#define OZ_LOCKDEP_ON_RELEASE(addr) ((void)0)
#define ASSERT_NO_LOCKS_HELD() ((void)0)
#define ASSERT_ONLY_EXEC_LOCK_HELD(addr) ((void)0)

#endif

} // namespace oz
