#include <oz/sys/ipc.hpp>

namespace oz::sys {

namespace {

struct alignas(8) RawIpcRegs {
    std::uint64_t rax;
    std::uint64_t rdi;
    std::uint64_t rsi;
    std::uint64_t rdx;
    std::uint64_t r10;
    std::uint64_t r8;
    std::uint64_t r9;
    std::uint64_t r12;
    std::uint64_t r13;
};
static_assert(sizeof(RawIpcRegs) == 72);

inline void raw_ipc(RawIpcRegs& regs) noexcept {
    register std::uint64_t r_rax __asm__("rax") = regs.rax;
    register std::uint64_t r_rdi __asm__("rdi") = regs.rdi;
    register std::uint64_t r_rsi __asm__("rsi") = regs.rsi;
    register std::uint64_t r_rdx __asm__("rdx") = regs.rdx;
    register std::uint64_t r_r10 __asm__("r10") = regs.r10;
    register std::uint64_t r_r8  __asm__("r8")  = regs.r8;
    register std::uint64_t r_r9  __asm__("r9")  = regs.r9;
    register std::uint64_t r_r12 __asm__("r12") = regs.r12;
    register std::uint64_t r_r13 __asm__("r13") = regs.r13;

    __asm__ volatile(
        "syscall"
        : "+a"(r_rax), "+D"(r_rdi), "+S"(r_rsi), "+d"(r_rdx),
          "+r"(r_r10), "+r"(r_r8), "+r"(r_r9), "+r"(r_r12), "+r"(r_r13)
        :
        : "rcx", "r11", "memory"
    );

    regs.rax = r_rax;
    regs.rdi = r_rdi;
    regs.rsi = r_rsi;
    regs.rdx = r_rdx;
    regs.r10 = r_r10;
    regs.r8  = r_r8;
    regs.r9  = r_r9;
    regs.r12 = r_r12;
    regs.r13 = r_r13;
}

} // namespace

Result<Reply> call(CPtr target,
                   const Message& msg,
                   CPtr recv_slot,
                   bool nonblock) noexcept {
    RawIpcRegs regs{
        .rax = pack_ipc_ctrl(Syscall::Call, nonblock, msg.cap_mode),
        .rdi = target.raw,
        .rsi = msg.data[0],
        .rdx = msg.data[1],
        .r10 = msg.data[2],
        .r8  = msg.data[3],
        .r9  = msg.data[4],
        .r12 = (msg.cap_mode != IpcSendCapMode::NONE) ? msg.send_cap.raw : msg.data[5],
        .r13 = recv_slot.raw,
    };

    raw_ipc(regs);

    const auto raw_rax = static_cast<std::int64_t>(regs.rax);
    if (raw_rax < 0) {
        return to_oz_error(raw_rax);
    }

    return Reply{
        .data    = {regs.rsi, regs.rdx, regs.r10, regs.r8, regs.r9, regs.r12},
        .has_cap = (regs.rax & IPC_FLAG_ATTACH_CAP) != 0,
    };
}

Result<Incoming> recv(CPtr ep,
                      CPtr recv_slot,
                      bool nonblock) noexcept {
    RawIpcRegs regs{
        .rax = pack_ipc_ctrl(Syscall::Recv, nonblock, IpcSendCapMode::NONE),
        .rdi = ep.raw,
        .rsi = 0,
        .rdx = 0,
        .r10 = 0,
        .r8  = 0,
        .r9  = 0,
        .r12 = 0,
        .r13 = recv_slot.raw,
    };

    raw_ipc(regs);

    const auto raw_rax = static_cast<std::int64_t>(regs.rax);
    if (raw_rax < 0) {
        return to_oz_error(raw_rax);
    }

    return Incoming{
        .badge   = regs.rdi,
        .data    = {regs.rsi, regs.rdx, regs.r10, regs.r8, regs.r9, regs.r12},
        .has_cap = (regs.rax & IPC_FLAG_ATTACH_CAP) != 0,
    };
}

Result<void> reply(const Message& msg) noexcept {
    RawIpcRegs regs{
        .rax = pack_ipc_ctrl(Syscall::Reply, false, msg.cap_mode),
        .rdi = 0,
        .rsi = msg.data[0],
        .rdx = msg.data[1],
        .r10 = msg.data[2],
        .r8  = msg.data[3],
        .r9  = msg.data[4],
        .r12 = (msg.cap_mode != IpcSendCapMode::NONE) ? msg.send_cap.raw : msg.data[5],
        .r13 = 0,
    };

    raw_ipc(regs);

    const auto raw_rax = static_cast<std::int64_t>(regs.rax);
    if (raw_rax < 0) {
        return to_oz_error(raw_rax);
    }
    return {};
}

Result<Incoming> reply_recv(CPtr ep,
                            const Message& reply_msg,
                            CPtr recv_slot,
                            bool nonblock,
                            bool* out_reply_completed) noexcept {
    RawIpcRegs regs{
        .rax = pack_ipc_ctrl(Syscall::ReplyRecv, nonblock, reply_msg.cap_mode),
        .rdi = ep.raw,
        .rsi = reply_msg.data[0],
        .rdx = reply_msg.data[1],
        .r10 = reply_msg.data[2],
        .r8  = reply_msg.data[3],
        .r9  = reply_msg.data[4],
        .r12 = (reply_msg.cap_mode != IpcSendCapMode::NONE) ? reply_msg.send_cap.raw : reply_msg.data[5],
        .r13 = recv_slot.raw,
    };

    raw_ipc(regs);

    const auto raw_rax = static_cast<std::int64_t>(regs.rax);
    if (raw_rax < 0) {
        if (out_reply_completed != nullptr) {
            *out_reply_completed = is_reply_completed_error(raw_rax);
        }
        return to_oz_error(raw_rax);
    }

    if (out_reply_completed != nullptr) {
        *out_reply_completed = true;
    }
    return Incoming{
        .badge   = regs.rdi,
        .data    = {regs.rsi, regs.rdx, regs.r10, regs.r8, regs.r9, regs.r12},
        .has_cap = (regs.rax & IPC_FLAG_ATTACH_CAP) != 0,
    };
}

} // namespace oz::sys
