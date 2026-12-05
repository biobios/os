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
#include "core/RamObject.hpp"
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
        std::uint64_t data[6]{0, 0, 0, 0, 0, 0};
        struct {
            union {
                std::uint64_t rsi;
                std::uint64_t rax; // legacy alias
            };
            std::uint64_t rdx;
            std::uint64_t r10;
            std::uint64_t r8;
            std::uint64_t r9;
            std::uint64_t r12;
        };
    };

    constexpr IpcPayload() : data{0, 0, 0, 0, 0, 0} {}
    constexpr IpcPayload(std::uint64_t d0, std::uint64_t d1 = 0, std::uint64_t d2 = 0,
                         std::uint64_t d3 = 0, std::uint64_t d4 = 0, std::uint64_t d5 = 0)
        : data{d0, d1, d2, d3, d4, d5} {}
    constexpr IpcPayload(std::int64_t status)
        : data{static_cast<std::uint64_t>(status), 0, 0, 0, 0, 0} {}
    constexpr IpcPayload(int status)
        : data{static_cast<std::uint64_t>(static_cast<std::int64_t>(status)), 0, 0, 0, 0, 0} {}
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

// User virtual address upper bound
inline constexpr std::uintptr_t USER_SPACE_LIMIT = 0x0000800000000000ULL;

// ===========================================================================
// Capability Resolution & Type Traits (Refactoring Proposal 5)
// ===========================================================================

template <typename T>
struct CapTraits;

template <> struct CapTraits<RamObject>       { static constexpr CapType type = CapType::Ram; };
template <> struct CapTraits<ObjectSlab>      { static constexpr CapType type = CapType::ObjectSlab; };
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

// ===========================================================================
// TrapFrame Result Helpers (Tier 1 / Tier 2 ABI Separation)
// ===========================================================================

inline void set_invocation_result(Thread* t, const IpcPayload& p,
                                  bool cap_attached = false, bool force_zero_r12 = false) {
    if (!t) return;
    t->trap_frame.rax = cap_attached ? IPC_FLAG_ATTACH_CAP : 0ULL;
    t->trap_frame.rdi = 0;
    t->trap_frame.rsi = p.data[0];
    t->trap_frame.rdx = p.data[1];
    t->trap_frame.r10 = p.data[2];
    t->trap_frame.r8  = p.data[3];
    t->trap_frame.r9  = p.data[4];
    t->trap_frame.r12 = force_zero_r12 ? 0ULL : p.data[5];
}

inline void set_ipc_message_result(Thread* dst, std::uint64_t rax_status,
                                   std::uint64_t badge_rdi, const IpcPayload& payload) {
    if (!dst) return;
    dst->ipc_reply_completed = false;
    if (dst->trap_frame.trap_num != TRAP_NUM_SYSCALL) {
        return; // Protect user registers of #PF Fault IPC waiter
    }
    dst->trap_frame.rax = rax_status;
    dst->trap_frame.rdi = badge_rdi;
    dst->trap_frame.rsi = payload.data[0];
    dst->trap_frame.rdx = payload.data[1];
    dst->trap_frame.r10 = payload.data[2];
    dst->trap_frame.r8  = payload.data[3];
    dst->trap_frame.r9  = payload.data[4];
    dst->trap_frame.r12 = payload.data[5];
}

} // namespace oz
