#pragma once

#include <cstdint>

namespace oz {

constexpr int SYS_ERR_INVALID       = -1;
constexpr int SYS_ERR_WOULDBLOCK    = -2;
constexpr int SYS_ERR_CANCELLED     = -3;
constexpr int SYS_ERR_DEADLK        = -4;
constexpr int SYS_ERR_INVALID_TYPE  = -5;
constexpr int SYS_ERR_BUSY          = -6;
constexpr int SYS_ERR_INVALID_STATE = -7;
constexpr int SYS_ERR_PERM          = -8;
constexpr int SYS_ERR_NO_MEMORY     = -9;
constexpr int SYS_ERR_INVALID_CPTR          = -10;
constexpr int SYS_ERR_LOOKUP_GUARD_MISMATCH = -11;
constexpr int SYS_ERR_LOOKUP_NOT_CNODE      = -12;
constexpr int SYS_ERR_NO_SLOTS              = -13;
constexpr int SYS_ERR_NOT_SUPPORTED         = -14;
constexpr int SYS_ERR_PEER_CLOSED           = -15;

constexpr int SYS_OK = 0;
constexpr int SYS_ERR_CAP_PERMISSION = SYS_ERR_PERM;
constexpr int SYS_ERR_SLOT_OCCUPIED  = SYS_ERR_BUSY;
constexpr int SYS_ERR_CAP_NOT_FOUND  = SYS_ERR_INVALID;

// ReplyRecv Phase 2 error offset contract
constexpr int SYS_ERR_RECV_PHASE_OFFSET = -100;

inline constexpr int make_recv_phase_error(int err) noexcept {
    return (err < 0) ? (err + SYS_ERR_RECV_PHASE_OFFSET) : err;
}

inline constexpr bool is_reply_completed_error(std::int64_t code) noexcept {
    return code < SYS_ERR_RECV_PHASE_OFFSET;
}

inline constexpr int unwrap_recv_phase_error(std::int64_t code) noexcept {
    return is_reply_completed_error(code)
        ? static_cast<int>(code - SYS_ERR_RECV_PHASE_OFFSET)
        : static_cast<int>(code);
}

} // namespace oz
