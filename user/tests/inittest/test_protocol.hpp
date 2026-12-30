#pragma once

#include <oz/ErrorCodes.hpp>
#include <oz/Result.hpp>
#include <oz/ipc/ipc.hpp>
#include <oz/sys/cptr.hpp>
#include <cstdint>

namespace oz::inittest {

inline constexpr std::uint32_t ROLE_TIER2 = 1U;
inline constexpr std::uint32_t ROLE_OSMAN = 2U;

inline constexpr std::uint32_t CHK_HWMAN_SUMMARY = 1U << 0;
inline constexpr std::uint32_t CHK_HWMAN_ATTEN = 1U << 1;
inline constexpr std::uint32_t CHK_INITRD_INFO = 1U << 2;
inline constexpr std::uint32_t CHK_INITRD_RO_MAP = 1U << 3;
inline constexpr std::uint32_t CHK_INITRD_RW_DENIED = 1U << 4;
inline constexpr std::uint32_t CHK_INITRD_BOOT_CFG = 1U << 5;
inline constexpr std::uint32_t TIER2_ALL_CHECKS =
    CHK_HWMAN_SUMMARY | CHK_HWMAN_ATTEN | CHK_INITRD_INFO |
    CHK_INITRD_RO_MAP | CHK_INITRD_RW_DENIED | CHK_INITRD_BOOT_CFG;

inline constexpr std::uint32_t CHK_SCHED_QUERY = 1U << 0;
inline constexpr std::uint32_t CHK_SCHED_ATTEN = 1U << 1;
inline constexpr std::uint32_t CHK_MEMMAN_STATS = 1U << 2;
inline constexpr std::uint32_t CHK_VMM_STATS = 1U << 3;
inline constexpr std::uint32_t CHK_OSMAN_HWMAN_SUM = 1U << 4;
inline constexpr std::uint32_t CHK_OSMAN_HWMAN_ATTEN = 1U << 5;
inline constexpr std::uint32_t CHK_PEER_TIER2_PING = 1U << 6;
inline constexpr std::uint32_t OSMAN_ALL_CHECKS =
    CHK_SCHED_QUERY | CHK_SCHED_ATTEN | CHK_MEMMAN_STATS |
    CHK_VMM_STATS | CHK_OSMAN_HWMAN_SUM | CHK_OSMAN_HWMAN_ATTEN |
    CHK_PEER_TIER2_PING;

enum class Op : std::uint32_t {
    Ping = 1,
};

struct PingReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::Ping)};
    std::uint32_t reserved{0};
};
static_assert(sizeof(PingReq) == 8);
static_assert(sizeof(PingReq) <= ipc::MAX_INLINE_BYTES);

struct PingResp {
    std::int32_t status{static_cast<std::int32_t>(OzError::Success)};
    std::uint32_t role_tag{0};
    std::uint32_t check_mask{0};
    std::uint32_t reserved{0};
};
static_assert(sizeof(PingResp) == 16);
static_assert(sizeof(PingResp) <= ipc::MAX_INLINE_BYTES);

[[nodiscard]] inline Result<PingResp> ping(sys::CPtr ep) noexcept {
    const PingReq req{};
    auto res = ipc::call<PingResp>(ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return res.value();
}

} // namespace oz::inittest
