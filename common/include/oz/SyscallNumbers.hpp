#pragma once

#include <cstdint>

namespace oz {

enum class Syscall : std::uint64_t {
    None   = 0,
    Invoke = 1, // すべての Capability 操作および IPC
    Yield  = 2, // 自発的 CPU 放棄 (最高頻度・大域操作)
    Exit   = 3, // プロセス自死
};

// ===========================================================================
// Capability Invocation Operation Enums
// ===========================================================================

enum class CNodeOp : std::uint32_t {
    Copy     = 1,
    Mint     = 2,
    Move     = 3,
    Mutate   = 4,
    Delete   = 5,
    Revoke   = 6,
    Swap     = 7,
    SetGuard = 8,
    Identify = 9,
    Write    = 10,
};

enum class TCBOp : std::uint32_t {
    Configure        = 1,
    Resume           = 2,
    Suspend          = 3,
    SetFaultEp       = 4,
    BindExitNotif    = 5,
    BindSchedNotif   = 6,
    SetChannelMode   = 7,
    BindChannelNotif = 8,
    SetIpcWindows    = 9,
    CancelIPC        = 10,
    GetCPUTime       = 11,
    BindBaton        = 12,
    GetId            = 13,
};

constexpr std::uint32_t TCB_SET_SEND_WINDOW = (1u << 16);
constexpr std::uint32_t TCB_SET_RECV_WINDOW = (1u << 17);

enum class NotifOp : std::uint32_t {
    Signal       = 1,
    Wait         = 2,
    Poll         = 3,
    BindParent   = 4,
    UnbindParent = 5,
};

enum class PTOp : std::uint32_t {
    MapFrame = 1,
    MapChild = 2,
    Unmap    = 3,
};

enum class UntypedOp : std::uint32_t {
    Retype           = 1,
    RetypeBulk       = 2,
    CreateChannel    = 3,
    CreatePageTable  = 4,
    CreateIRQBaton   = 5,
    CreateIRQHandler = 6,
    Revoke           = 7,
};

enum class BatonOp : std::uint32_t {
    Switch    = 1,
    Inject    = 2,
    SetBudget = 3,
    BindNotif = 4,
};

enum class IRQOp : std::uint32_t {
    SetNotification = 1,
    Ack             = 2,
    Wait            = 3,
};

enum class EndpointOp : std::uint32_t {
    Call             = 1,
    ReplyRecv        = 2,
    Send             = 3,
    Recv             = 4,
    Reply            = 5,
    BindNotification = 6,
};

enum class IOPortOp : std::uint32_t {
    Create = 1,
    In     = 2,
    Out    = 3,
};

enum class FrameOp : std::uint32_t {
    GetPhys = 1,
    GetSize = 2,
};

enum class SysOp : std::uint32_t {
    Write = 10,
};

// rax packing constants & helpers (Hybrid Cap Transfer ABI)
constexpr std::uint64_t SEND_SLOT_SHIFT = 16;
constexpr std::uint64_t SEND_SLOT_MASK  = (0xFFFFULL << SEND_SLOT_SHIFT);
constexpr std::uint64_t RECV_SLOT_SHIFT = 32;
constexpr std::uint64_t RECV_SLOT_MASK  = (0xFFFFULL << RECV_SLOT_SHIFT);

inline constexpr std::uint64_t pack_ipc_rax(std::uint16_t send_cptr16, std::uint16_t recv_cptr16, std::uint64_t sys_num = 1) {
    return (sys_num & 0xFFFFULL) |
           (static_cast<std::uint64_t>(send_cptr16) << SEND_SLOT_SHIFT) |
           (static_cast<std::uint64_t>(recv_cptr16) << RECV_SLOT_SHIFT);
}

inline constexpr std::uint16_t get_send_slot(std::uint64_t rax) {
    return static_cast<std::uint16_t>((rax >> SEND_SLOT_SHIFT) & 0xFFFFULL);
}

inline constexpr std::uint16_t get_recv_slot(std::uint64_t rax) {
    return static_cast<std::uint16_t>((rax >> RECV_SLOT_SHIFT) & 0xFFFFULL);
}

// rsi flags / msglen
constexpr std::uint64_t IPC_INVOKE_FLAG_BLOCK = (1ULL << 16);
constexpr std::uint64_t IPC_FLAG_ATTACH_CAP   = (1ULL << 16); // return rsi
constexpr std::uint64_t IPC_MSGLEN_SHIFT      = 24;
constexpr std::uint64_t IPC_BADGE_SHIFT       = 32;

inline constexpr std::uint64_t pack_ipc_rsi(EndpointOp op, std::uint8_t msg_len, std::uint64_t flags = 0) {
    return static_cast<std::uint64_t>(op) |
           (static_cast<std::uint64_t>(msg_len) << IPC_MSGLEN_SHIFT) |
           flags;
}

inline constexpr std::uint8_t get_ipc_msglen(std::uint64_t rsi) {
    return static_cast<std::uint8_t>((rsi >> IPC_MSGLEN_SHIFT) & 0xFULL);
}

} // namespace oz
