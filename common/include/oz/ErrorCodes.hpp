#pragma once

#include <cstdint>
#include "Result.hpp"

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

constexpr int SYS_OK = 0;
constexpr int SYS_ERR_CAP_PERMISSION = SYS_ERR_PERM;
constexpr int SYS_ERR_SLOT_OCCUPIED  = SYS_ERR_BUSY;
constexpr int SYS_ERR_CAP_NOT_FOUND  = SYS_ERR_INVALID;

constexpr std::uint64_t TIMEOUT_BADGE          = 1ULL << 61;
constexpr std::uint64_t BUDGET_EXHAUSTED_BADGE = 1ULL << 62;

} // namespace oz
