#pragma once

#include <cstdint>

namespace oz {

enum class Syscall : std::uint64_t {
    None                        = 0,
    Invoke                      = 1,
    ChannelCreate               = 3,
    PageTableMapFrame           = 4,
    Write                       = 6,
    PageTableUnmap              = 7,
    FrameGetPhys                = 8,
    CapMint                     = 9,
    CapDelete                   = 10,
    TcbConfigure                = 11,
    TcbResume                   = 13,
    TcbSuspend                  = 14,
    CapCopy                     = 16,
    PageTableCreate             = 17,
    IrqHandlerCreate            = 18,
    IrqAckLegacy                = 19,
    IOPortCreate                = 20,
    IOPortIn                    = 21,
    IOPortOut                   = 22,
    UntypedRetype               = 24,
    PageTableMapChild           = 25,
    FrameGetSize                = 26,
    Call                        = 27,
    ReplyAndRecv                = 28,
    TcbSetFaultEndpoint         = 29,
    CapMove                     = 30,
    CapMoveRemote               = 31,
    CapDerive                   = 32,
    NotificationSignal          = 35,
    NotificationWait            = 36,
    ChannelBindNotification     = 37,
    NotificationPoll            = 38,
    TcbBindNotification         = 39,
    TcbGetBudget                = 40,
    TcbGetConsumption           = 41,
    BatonSwitch                 = 42,
    BatonInject                 = 43,
    Yield                       = 44,
    TcbGetId                    = 45,
    TcbSetTimeoutNotification   = 46,
    IrqAck                      = 47,
    IrqBindNotification         = 48,
    IrqWait                     = 50,
    NotificationDelegate        = 51,
    NotificationUndelegate      = 52,
    TcbBindBaton                = 53,
    BatonSetTimeoutNotification = 54,
    CapRevoke                   = 55,
    BatonCreateIrq              = 56,
    BatonSetBudget              = 57,
    CapIdentify                 = 58,
    UntypedRetypeBulk           = 59,
    Exit                        = 60,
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
};

constexpr std::uint32_t TCB_SET_SEND_WINDOW = (1u << 16);
constexpr std::uint32_t TCB_SET_RECV_WINDOW = (1u << 17);

enum class NotifOp : std::uint32_t {
    Signal     = 1,
    Wait       = 2,
    Poll       = 3,
    BindParent = 4,
};

enum class PTOp : std::uint32_t {
    MapFrame = 1,
    MapChild = 2,
    Unmap    = 3,
};

enum class UntypedOp : std::uint32_t {
    Retype     = 1,
    RetypeBulk = 2,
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
};

enum class EndpointOp : std::uint32_t {
    Call      = 1,
    ReplyRecv = 2,
    Send      = 3,
    Recv      = 4,
    Reply     = 5,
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
