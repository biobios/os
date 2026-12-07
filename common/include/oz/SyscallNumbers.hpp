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
    // 1: reserved (eliminated: TCBOp::Configure; split into SetCSpace/SetVSpace/SetContext)
    // 2: reserved (eliminated: TCBOp::Resume)
    // 3: reserved (eliminated: TCBOp::Suspend)
    SetFaultEp       = 4,
    // 5: reserved (eliminated: TCBOp::BindExitNotif)
    BindSchedNotif   = 6,
    SetChannelMode   = 7,
    BindChannelNotif = 8,
    // 9: reserved (eliminated: TCBOp::SetIpcWindows)
    CancelIPC        = 10,
    GetCPUTime       = 11,
    BindBaton        = 12,
    GetId            = 13,
    // 14: reserved (eliminated: TCBOp::Yield)
    // 15: reserved (eliminated: TCBOp::Exit)
    Derive           = 16,
    SetCSpace        = 17,
    SetVSpace        = 18,
    SetContext       = 19,
};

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

namespace MapFrameFlags {
inline constexpr std::uint64_t NONE       = 0x00ULL;
inline constexpr std::uint64_t WRITABLE   = 0x01ULL;
inline constexpr std::uint64_t EXECUTABLE = 0x02ULL;
inline constexpr std::uint64_t NO_CACHE   = 0x10ULL;
} // namespace MapFrameFlags

enum class RecvEndpointOp : std::uint64_t {
    CreateSendEndpoint = 1, // 送信エンドポイント新規生成 (rdx=requested_rights, r10=badge, r8=mode, r13=dest_cptr)
    DeriveSendEndpoint = 2, // 既存送信エンドポイントからの派生 (rdx=requested_rights, r10=badge, r12=parent_send_ep_cptr, r13=dest_cptr)
    BindNotification   = 3, // 通知オブジェクトのバインド (rdx=badge, r12=notif_cptr)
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

// 9-Register IPC control word (rax) definitions
// Bits [2:0]  : Syscall (1..4)
// Bit  [3]    : IPC_FLAG_NONBLOCK
// Bits [5:4]  : IpcSendCapMode (r12 role & transfer mode)
// Bits [63:6] : Reserved (must be 0)
enum class IpcSendCapMode : std::uint64_t {
    NONE        = 0,
    COPY        = 1,
    COPY_EXT    = 2,
    COPY_REVOKE = COPY_EXT,
    COPY_DELETE = COPY_EXT,
    RESERVED    = 3,
};

constexpr std::uint64_t SYSCALL_NUM_MASK       = 0x7ULL;
constexpr std::uint64_t SYSCALL_FLAG_NONBLOCK  = (1ULL << 3);
constexpr std::uint64_t IPC_FLAG_NONBLOCK      = SYSCALL_FLAG_NONBLOCK;
constexpr std::uint64_t IPC_CAP_MODE_SHIFT     = 4;
constexpr std::uint64_t IPC_CAP_MODE_MASK      = (0x3ULL << IPC_CAP_MODE_SHIFT);
constexpr std::uint64_t IPC_CTRL_RESERVED_MASK = ~0x3FULL;

inline constexpr std::uint64_t pack_ipc_ctrl(Syscall sys_num, bool nonblock = false,
                                             IpcSendCapMode cap_mode = IpcSendCapMode::NONE) {
    return (static_cast<std::uint64_t>(sys_num) & SYSCALL_NUM_MASK) |
           (nonblock ? SYSCALL_FLAG_NONBLOCK : 0ULL) |
           ((static_cast<std::uint64_t>(cap_mode) & 0x3ULL) << IPC_CAP_MODE_SHIFT);
}

inline constexpr bool is_nonblock(std::uint64_t rax) {
    return (rax & SYSCALL_FLAG_NONBLOCK) != 0;
}

inline constexpr IpcSendCapMode get_ipc_cap_mode(std::uint64_t rax) {
    return static_cast<IpcSendCapMode>((rax & IPC_CAP_MODE_MASK) >> IPC_CAP_MODE_SHIFT);
}

inline constexpr bool has_reserved_ctrl_bits(std::uint64_t rax) {
    return (rax & IPC_CTRL_RESERVED_MASK) != 0;
}

// Capability transfer return flag (rax bit 16)
constexpr std::uint64_t IPC_FLAG_ATTACH_CAP   = (1ULL << 16); // return rax (bit 16)
constexpr std::uint64_t IPC_BADGE_SHIFT       = 32;
constexpr std::uint64_t IPC_INVOKE_FLAG_BLOCK = (1ULL << 16);

} // namespace oz
