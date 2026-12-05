#pragma once

#include <cstdint>

namespace oz {

enum class Syscall : std::uint64_t {
    None      = 0,
    Call      = 1, // [新 1] 双方向同期 RPC 呼び出し (カーネルオブジェクト操作 & ユーザ空間 IPC)
    ReplyRecv = 2, // [新 2] クライアント返答 ＆ 次要求受信待機 (サーバメインループ)
    Recv      = 3, // [新 3] 単方向メッセージ受信待機 (オープン待機)
    Reply     = 4, // [新 4] クライアント返答のみ (非待機・Baton 返還)
};

// ===========================================================================
// Capability Invocation Operation Enums
// ===========================================================================

enum class CNodeOp : std::uint32_t {
    Copy     = 1,
    Mint     = 2,
    Delete   = 5,
    Revoke   = 6,
    SetGuard = 8,
    Identify = 9,
    Write    = 10,
    Derive   = 11,
};

enum class TCBOp : std::uint32_t {
    Configure        = 1,
    // 2: reserved (eliminated: TCBOp::Resume)
    // 3: reserved (eliminated: TCBOp::Suspend)
    SetFaultEp       = 4,
    // 5: reserved (eliminated: TCBOp::BindExitNotif)
    BindSchedNotif   = 6,
    SetChannelMode   = 7,
    BindChannelNotif = 8,
    SetIpcWindows    = 9,
    CancelIPC        = 10,
    GetCPUTime       = 11,
    BindBaton        = 12,
    GetId            = 13,
    // 14: reserved (eliminated: TCBOp::Yield)
    // 15: reserved (eliminated: TCBOp::Exit)
    Derive           = 16,
};

constexpr std::uint32_t TCB_SET_SEND_WINDOW = (1u << 16);
constexpr std::uint32_t TCB_SET_RECV_WINDOW = (1u << 17);

enum class NotifOp : std::uint32_t {
    Signal       = 1,
    Wait         = 2,
    Poll         = 3,
    BindParent   = 4,
    UnbindParent = 5,
    Derive       = 6,
};

enum class PTOp : std::uint32_t {
    MapFrame = 1,
    MapTable = 2,
    MapChild = MapTable,
    Unmap    = 3,
    Derive   = 4,
};

enum class RecvEndpointOp : std::uint64_t {
    CreateSendEndpoint = 1, // 送信エンドポイント新規生成 (dest_cptr, requested_rights, badge)
    DeriveSendEndpoint = 2, // 既存送信エンドポイントからの派生 (parent_send_ep_cptr, dest_cptr, requested_rights, badge)
    BindNotification   = 3, // 通知オブジェクトのバインド (notif_cptr, badge)
    UnbindNotification = 4, // 通知オブジェクトのアンバインド
};

enum class RamOp : std::uint32_t {
    Retype  = 1,
    Slice   = 2,
    Reset   = 3,
    GetInfo = 4,
    Derive  = 5,
};

enum class SlabOp : std::uint32_t {
    Create = 1,
    Reset  = 2,
    Derive = 3,
};

enum class BatonOp : std::uint32_t {
    Switch    = 1,
    Inject    = 2,
    BindNotif = 4,
    Derive    = 5,
};

enum class IRQOp : std::uint32_t {
    SetNotification = 1,
    ConfigureBudget = 2,
    Trigger         = 3,
    Derive          = 4,
};

enum class IOPortOp : std::uint32_t {
    Create = 1,
    In     = 2,
    Out    = 3,
    Derive = 4,
};

enum class FrameOp : std::uint32_t {
    GetPhys        = 1,
    GetSize        = 2,
    Derive         = 3,
    DeriveSubFrame = 4,
};

enum class SysOp : std::uint32_t {
    Write = 10,
};

constexpr std::uint32_t GENERIC_OP_DERIVE = 0xDE81U;

// rax packing constants & helpers (30-bit Send / 30-bit Recv / 4-bit Control ABI)
constexpr std::uint64_t SYSCALL_NUM_MASK      = 0x7ULL;
constexpr std::uint64_t SYSCALL_FLAG_NONBLOCK = (1ULL << 3);
constexpr std::uint64_t IPC_FLAG_NONBLOCK     = SYSCALL_FLAG_NONBLOCK;
constexpr std::uint64_t SEND_CPTR_SHIFT       = 4;
constexpr std::uint64_t SEND_CPTR_MASK        = (0x3FFFFFFFULL << SEND_CPTR_SHIFT); // 30 bits
constexpr std::uint64_t RECV_CPTR_SHIFT       = 34;
constexpr std::uint64_t RECV_CPTR_MASK        = (0x3FFFFFFFULL << RECV_CPTR_SHIFT); // 30 bits

inline constexpr std::uint64_t pack_ipc_rax(std::uint32_t send_cptr30, std::uint32_t recv_cptr30,
                                            Syscall sys_num, bool nonblock = false) {
    return (static_cast<std::uint64_t>(sys_num) & SYSCALL_NUM_MASK) |
           (nonblock ? SYSCALL_FLAG_NONBLOCK : 0ULL) |
           ((static_cast<std::uint64_t>(send_cptr30) & 0x3FFFFFFFULL) << SEND_CPTR_SHIFT) |
           ((static_cast<std::uint64_t>(recv_cptr30) & 0x3FFFFFFFULL) << RECV_CPTR_SHIFT);
}

inline constexpr std::uint32_t get_send_cptr(std::uint64_t rax) {
    return static_cast<std::uint32_t>((rax >> SEND_CPTR_SHIFT) & 0x3FFFFFFFULL);
}

inline constexpr std::uint32_t get_recv_cptr(std::uint64_t rax) {
    return static_cast<std::uint32_t>((rax >> RECV_CPTR_SHIFT) & 0x3FFFFFFFULL);
}

inline constexpr bool is_nonblock(std::uint64_t rax) {
    return (rax & SYSCALL_FLAG_NONBLOCK) != 0;
}

// Capability transfer return flag (rax bit 16)
constexpr std::uint64_t IPC_FLAG_ATTACH_CAP   = (1ULL << 16); // return rax (bit 16)
constexpr std::uint64_t IPC_BADGE_SHIFT       = 32;

// Compatibility helpers
constexpr std::uint64_t SEND_SLOT_SHIFT = SEND_CPTR_SHIFT;
constexpr std::uint64_t RECV_SLOT_SHIFT = RECV_CPTR_SHIFT;
inline constexpr std::uint32_t get_send_slot(std::uint64_t rax) { return get_send_cptr(rax); }
inline constexpr std::uint32_t get_recv_slot(std::uint64_t rax) { return get_recv_cptr(rax); }
constexpr std::uint64_t IPC_INVOKE_FLAG_BLOCK = (1ULL << 16);

} // namespace oz
