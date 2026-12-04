#pragma once

#include <cstdint>
#include <cstddef>

#ifndef SIZE_MAX
#define SIZE_MAX (~static_cast<std::size_t>(0))
#endif
#include <oz/SyscallNumbers.hpp>
#include <oz/ErrorCodes.hpp>
#include <oz/CapabilityTypes.hpp>
#include <oz/SchedTypes.hpp>

#include "core/Capability.hpp"
#include "core/CapOperations.hpp"
#include "core/Thread.hpp"
#include "core/Kernel.hpp"
#include "core/KernelUtils.hpp"
#include "core/PageTableObject.hpp"
#include "core/TCB.hpp"
#include "core/Channel.hpp"
#include "core/Notification.hpp"
#include "core/Baton.hpp"
#include "core/CartesianTree.hpp"
#include "core/UntypedMemory.hpp"
#include "core/IRQHandler.hpp"
#include "core/IRQDispatch.hpp"
#include "core/CNode.hpp"
#include "core/SavedInterruptFrame.hpp"
#include "hardware/x86_64.hpp"
#include "utils/utils.hpp"

namespace oz {

// ===========================================================================
// Syscall Data Structures
// ===========================================================================

struct SyscallResult {
    std::uint64_t rax{0};
    std::uint64_t rdx{0};

    constexpr SyscallResult(std::uint64_t rax = 0, std::uint64_t rdx = 0) : rax(rax), rdx(rdx) {}
    constexpr SyscallResult(std::int64_t rax) : rax(static_cast<std::uint64_t>(rax)), rdx(0) {}
    constexpr SyscallResult(int rax) : rax(static_cast<std::uint64_t>(static_cast<std::int64_t>(rax))), rdx(0) {}
};

struct IpcPayload {
    union {
        std::uint64_t data[5]{0, 0, 0, 0, 0};
        struct {
            union {
                std::uint64_t rsi;
                std::uint64_t rax; // legacy alias
            };
            std::uint64_t rdx;
            std::uint64_t r10;
            std::uint64_t r8;
            std::uint64_t r9;
        };
    };

    constexpr IpcPayload() : data{0, 0, 0, 0, 0} {}
    constexpr IpcPayload(std::uint64_t d0, std::uint64_t d1 = 0, std::uint64_t d2 = 0, std::uint64_t d3 = 0, std::uint64_t d4 = 0)
        : data{d0, d1, d2, d3, d4} {}
    constexpr IpcPayload(std::int64_t status)
        : data{static_cast<std::uint64_t>(status), 0, 0, 0, 0} {}
    constexpr IpcPayload(int status)
        : data{static_cast<std::uint64_t>(static_cast<std::int64_t>(status)), 0, 0, 0, 0} {}
};

struct SyscallArgs {
    std::uint64_t rdi;
    std::uint64_t rsi;
    std::uint64_t rdx;
    std::uint64_t r10;
    std::uint64_t r8;
    std::uint64_t r9;
    Syscall number;
};

// ===========================================================================
// Phase 5: Security & Pointer validation helpers
// ===========================================================================

inline constexpr std::uintptr_t USER_SPACE_LIMIT = 0x0000800000000000ULL;

inline bool is_user_address(std::uintptr_t addr) {
    return addr != 0 && addr < USER_SPACE_LIMIT;
}

inline bool is_user_buffer(std::uintptr_t addr, std::size_t size) {
    if (addr == 0 || size == 0) return false;
    if (addr >= USER_SPACE_LIMIT) return false;
    if (addr + size < addr) return false;  // overflow check
    if (addr + size > USER_SPACE_LIMIT) return false;
    return true;
}

// ===========================================================================
// Capability Resolution & Type Traits (Refactoring Proposal 5)
// ===========================================================================

template <typename T>
struct CapTraits;

template <> struct CapTraits<UntypedMemory>   { static constexpr CapType type = CapType::UntypedMemory; };
template <> struct CapTraits<Endpoint>        { static constexpr CapType type = CapType::RecvEndpoint; };
template <> struct CapTraits<Notification>    { static constexpr CapType type = CapType::Notification; };
template <> struct CapTraits<TCB>             { static constexpr CapType type = CapType::TCB; };
template <> struct CapTraits<Baton>           { static constexpr CapType type = CapType::Baton; };
template <> struct CapTraits<PageTableObject> { static constexpr CapType type = CapType::PageTable; };
template <> struct CapTraits<IRQHandler>      { static constexpr CapType type = CapType::IRQHandler; };
template <> struct CapTraits<CNode>           { static constexpr CapType type = CapType::CNode; };

template <typename T>
struct CapResult {
    T* value = nullptr;
    std::int64_t error = 0; // SYS_ERR_* or 0 on success

    constexpr bool ok() const { return value != nullptr && error == 0; }
    constexpr explicit operator bool() const { return ok(); }
    constexpr T* operator->() const { return value; }
    constexpr T& operator*() const { return *value; }
    constexpr T* get() const { return value; }
};

inline CNode* resolve_target_cnode(
    ExecutionContext* ctx,
    std::uint64_t target_cnode_cptr,
    CapRights rights = CapRights::for_cnode(SlotRights::NONE, CommRights::NONE, ObjectRights::CNode::INSERT)) {
    if (!ctx || target_cnode_cptr == CPTR_NULL) return nullptr;
    auto res = resolve_cslot(ctx, target_cnode_cptr);
    if (res.error != 0 || !res.slot) return nullptr;
    if (res.slot->type() != CapType::CNode || !res.slot->has_rights(rights)) {
        return nullptr;
    }
    if (auto cnode_cap = TypedCap<CNodeData>::from(res.slot)) {
        return cnode_cap->cnode;
    }
    return nullptr;
}

// ===========================================================================
// TrapFrame Result Helpers (Tier 1 / Tier 2 ABI Separation)
// ===========================================================================

inline void set_invocation_result(Thread* t, const IpcPayload& p) {
    set_invocation_result_words(t, p.data[0], p.data[1], p.data[2], p.data[3], p.data[4]);
}

inline void set_ipc_message_result(Thread* dst, std::uint64_t rax_status,
                                   std::uint64_t badge_rdi, const IpcPayload& payload) {
    if (!dst || dst->trap_frame.trap_num != TRAP_NUM_SYSCALL) {
        return; // Protect user registers of #PF Fault IPC waiter
    }
    dst->trap_frame.rax = rax_status;
    dst->trap_frame.rdi = badge_rdi;
    dst->trap_frame.rsi = payload.data[0];
    dst->trap_frame.rdx = payload.data[1];
    dst->trap_frame.r10 = payload.data[2];
    dst->trap_frame.r8  = payload.data[3];
    dst->trap_frame.r9  = payload.data[4];
}

// ===========================================================================
// Untyped Allocation Simulation
// ===========================================================================

inline bool untyped_can_allocate_bulk(
    const Capability* ut_slot,
    ObjectType        target_type,
    std::uint64_t     size_or_arg,
    std::size_t       count
) {
    auto ut = TypedCap<UntypedData>::from(ut_slot);
    if (!ut) return false;
    std::uint64_t current_watermark = ut->watermark;
    std::uint64_t total_size = ut->size_bytes;
    std::uint64_t simulated_wm = current_watermark;

    auto align_up = [](std::uint64_t val, std::uint64_t align) -> std::uint64_t {
        return (val + align - 1) & ~(align - 1);
    };

    for (std::size_t i = 0; i < count; ++i) {
        switch (target_type) {
            case ObjectType::Frame: {
                simulated_wm = align_up(simulated_wm, 4096);
                if (simulated_wm + 4096 > total_size || simulated_wm + 4096 < simulated_wm) return false;
                simulated_wm += 4096;
                break;
            }
            case ObjectType::UntypedMemory: {
                simulated_wm = align_up(simulated_wm, 4096);
                if (simulated_wm + size_or_arg > total_size || simulated_wm + size_or_arg < simulated_wm) return false;
                simulated_wm += size_or_arg;
                break;
            }
            case ObjectType::TCB: {
                simulated_wm = align_up(simulated_wm, TCB_BLOCK_ALIGN);
                if (simulated_wm + TCB_BLOCK_SIZE > total_size || simulated_wm + TCB_BLOCK_SIZE < simulated_wm) return false;
                simulated_wm += TCB_BLOCK_SIZE;
                break;
            }
            case ObjectType::RecvEndpoint: {
                constexpr std::size_t sz = sizeof(Endpoint);
                constexpr std::size_t al = alignof(Endpoint);
                simulated_wm = align_up(simulated_wm, al);
                if (simulated_wm + sz > total_size || simulated_wm + sz < simulated_wm) return false;
                simulated_wm += sz;
                break;
            }
            case ObjectType::Notification: {
                constexpr std::size_t sz = sizeof(Notification);
                constexpr std::size_t al = alignof(Notification);
                simulated_wm = align_up(simulated_wm, al);
                if (simulated_wm + sz > total_size || simulated_wm + sz < simulated_wm) return false;
                simulated_wm += sz;
                break;
            }
            case ObjectType::Baton: {
                constexpr std::size_t sz = sizeof(Baton);
                constexpr std::size_t al = alignof(Baton);
                simulated_wm = align_up(simulated_wm, al);
                if (simulated_wm + sz > total_size || simulated_wm + sz < simulated_wm) return false;
                simulated_wm += sz;
                break;
            }
            case ObjectType::CNode: {
                if (size_or_arg == 0 || size_or_arg > MAX_CNODE_SIZE_BITS) return false;
                std::size_t count = 1ULL << size_or_arg;
                if (count > (SIZE_MAX - sizeof(CNode)) / sizeof(Capability)) return false;
                std::size_t sz = sizeof(CNode) + count * sizeof(Capability);
                simulated_wm = align_up(simulated_wm, 64);
                if (simulated_wm + sz > total_size || simulated_wm + sz < simulated_wm) return false;
                simulated_wm += sz;
                break;
            }
            default:
                return false;
        }
    }

    return true;
}

} // namespace oz
