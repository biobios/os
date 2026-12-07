#pragma once

#include <cstdint>

#include <oz/SyscallNumbers.hpp>
#include <oz/Cptr.hpp>

namespace oz {

// ===========================================================================
// Invocation Register Arguments (x86-64 ABI)
// ===========================================================================

struct InvocationArgs {
    std::uint64_t raw_rax{0};
    std::uint64_t raw_rsi{0};
    std::uint64_t receiver_cptr{0}; // rdi
    std::uint32_t op{0};            // rsi[15:0]
    std::uint32_t flags{0};         // unshifted flags (rsi & ~0xFFFFULL)
    IpcSendCapMode send_cap_mode{IpcSendCapMode::NONE};
    std::uint64_t send_cptr{0};     // r12 (when send_cap_mode != NONE)
    std::uint64_t recv_cptr{0};     // r13
    std::uint64_t payload[5]{0, 0, 0, 0, 0}; // rdx, r10, r8, r9, r12 (0 when send_cap_mode != NONE)
};

inline InvocationArgs make_invocation_args(
    std::uint64_t rdi, std::uint64_t rsi, std::uint64_t rdx,
    std::uint64_t r10, std::uint64_t r8,  std::uint64_t r9,
    std::uint64_t r12, std::uint64_t r13, std::uint64_t raw_rax) {
    InvocationArgs args{};
    args.raw_rax = raw_rax;
    args.raw_rsi = rsi;
    args.receiver_cptr = rdi;
    args.op = static_cast<std::uint32_t>(rsi & 0xFFFFULL);
    args.flags = static_cast<std::uint32_t>(rsi & ~0xFFFFULL);
    args.send_cap_mode = get_ipc_cap_mode(raw_rax);
    args.send_cptr = (args.send_cap_mode != IpcSendCapMode::NONE) ? r12 : CPTR_NULL;
    args.recv_cptr = r13;
    args.payload[0] = rdx;
    args.payload[1] = r10;
    args.payload[2] = r8;
    args.payload[3] = r9;
    args.payload[4] = (args.send_cap_mode == IpcSendCapMode::NONE) ? r12 : 0ULL;
    return args;
}

} // namespace oz
