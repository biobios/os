#pragma once

#include <oz/CapabilityTypes.hpp>
#include <oz/Result.hpp>
#include <oz/SchedTypes.hpp>
#include <oz/ipc/ipc.hpp>
#include <oz/sys/cptr.hpp>
#include <cstddef>
#include <cstdint>

namespace oz::sched {

inline constexpr std::uint32_t MAX_CPUS = 64;
inline constexpr std::size_t ROLE_COUNT = 3;

inline constexpr std::uint64_t DEFAULT_HOST_CORE_LIMIT_US = 10000;
inline constexpr std::uint64_t DEFAULT_UX_SEAT_LIMIT_US = 10000;
inline constexpr std::uint64_t DEFAULT_WORKLOAD_LIMIT_US = 20000;
inline constexpr std::uint64_t MAX_TIME_LIMIT_US = 1000000; // 1 s finite upper bound

enum class Role : std::uint32_t {
    HostCore = 0,
    UxSeat = 1,
    Workload = 2,
};

[[nodiscard]] constexpr bool is_valid_role(std::uint32_t raw) noexcept {
    return raw < ROLE_COUNT;
}

[[nodiscard]] constexpr std::uint64_t default_time_limit_us(Role role) noexcept {
    switch (role) {
        case Role::HostCore:
            return DEFAULT_HOST_CORE_LIMIT_US;
        case Role::UxSeat:
            return DEFAULT_UX_SEAT_LIMIT_US;
        case Role::Workload:
        default:
            return DEFAULT_WORKLOAD_LIMIT_US;
    }
}

// Initial CSpace capability names consumed by Tier-1 sched on startup.
namespace init_caps {

inline constexpr const char* CTRL_EP = "sched/ctrl_ep";
inline constexpr const char* ROOT_SCHED = "sched/root_sched";
inline constexpr const char* BSP_DOORBELL = "sched/bsp_doorbell";
inline constexpr const char* CTRL_WORKER_TCB = "sched/ctrl_worker_tcb";
inline constexpr const char* CTRL_WORKER_SCHED = "sched/ctrl_worker_sched";
inline constexpr const char* INIT_HOST_SCHED = "sched/init_host_sched";
inline constexpr const char* CPU_CNODE = "sched/cpu_cnode";
inline constexpr const char* CPU_CORE_PREFIX = "sched/cpu/";

} // namespace init_caps

// sched-local 64-bit unforgeable Endpoint badge permission bitmask.
// Per Issue 0151, badge layout is purely local to sched.
namespace badge {

inline constexpr std::uint64_t ADMIN_UNBADGED = 0ULL;
inline constexpr std::uint64_t PERM_ROLE_HOST_CORE = 1ULL << 0;
inline constexpr std::uint64_t PERM_ROLE_UX_SEAT = 1ULL << 1;
inline constexpr std::uint64_t PERM_ROLE_WORKLOAD = 1ULL << 2;
inline constexpr std::uint64_t PERM_START_AP = 1ULL << 3;
inline constexpr std::uint64_t PERM_QUERY = 1ULL << 4;
inline constexpr std::uint64_t PERM_ALL =
    PERM_ROLE_HOST_CORE | PERM_ROLE_UX_SEAT | PERM_ROLE_WORKLOAD | PERM_START_AP | PERM_QUERY;
inline constexpr std::uint64_t PERM_OSMAN =
    PERM_ROLE_UX_SEAT | PERM_ROLE_WORKLOAD | PERM_QUERY;

[[nodiscard]] constexpr std::uint64_t perm_for_role(Role role) noexcept {
    switch (role) {
        case Role::HostCore:
            return PERM_ROLE_HOST_CORE;
        case Role::UxSeat:
            return PERM_ROLE_UX_SEAT;
        case Role::Workload:
            return PERM_ROLE_WORKLOAD;
        default:
            return 0ULL;
    }
}

[[nodiscard]] constexpr std::uint64_t effective_perms(std::uint64_t raw_badge,
                                                      bool& valid) noexcept {
    if (raw_badge == ADMIN_UNBADGED) {
        valid = true;
        return PERM_ALL;
    }
    if ((raw_badge & ~PERM_ALL) != 0) {
        valid = false;
        return 0ULL;
    }
    valid = true;
    return raw_badge;
}

} // namespace badge

enum class Op : std::uint32_t {
    QueryCpuCount = 1,
    QueryRoleState = 2,
    BindRoleNode = 3,        // + SchedNode Cap
    UnbindRoleNode = 4,
    UpdateRoleTimeLimit = 5,
    ApRegisterTcb = 6,       // + TCB Cap
    ApRegisterBaseSched = 7, // + SchedNode Cap
    StartAp = 8,             // + Doorbell RecvNotification Cap
};

// Zero-padding POD request/response layouts (op / status at offset 0).
struct QueryCpuCountReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::QueryCpuCount)};
    std::uint32_t reserved{0};
};
static_assert(sizeof(QueryCpuCountReq) == 8);
static_assert(sizeof(QueryCpuCountReq) <= ipc::MAX_INLINE_BYTES);

struct QueryRoleStateReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::QueryRoleState)};
    std::uint32_t cpu_id{0};
    std::uint32_t role{0};
    std::uint32_t reserved{0};
};
static_assert(sizeof(QueryRoleStateReq) == 16);
static_assert(sizeof(QueryRoleStateReq) <= ipc::MAX_INLINE_BYTES);

struct BindRoleNodeReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::BindRoleNode)};
    std::uint32_t cpu_id{0};
    std::uint32_t role{0};
    std::uint32_t reserved{0};
    std::uint64_t time_limit_us{0};
};
static_assert(sizeof(BindRoleNodeReq) == 24);
static_assert(sizeof(BindRoleNodeReq) <= ipc::MAX_CAP_INLINE_BYTES);

struct UnbindRoleNodeReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::UnbindRoleNode)};
    std::uint32_t cpu_id{0};
    std::uint32_t role{0};
    std::uint32_t reserved{0};
};
static_assert(sizeof(UnbindRoleNodeReq) == 16);
static_assert(sizeof(UnbindRoleNodeReq) <= ipc::MAX_INLINE_BYTES);

struct UpdateRoleTimeLimitReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::UpdateRoleTimeLimit)};
    std::uint32_t cpu_id{0};
    std::uint32_t role{0};
    std::uint32_t reserved{0};
    std::uint64_t time_limit_us{0};
};
static_assert(sizeof(UpdateRoleTimeLimitReq) == 24);
static_assert(sizeof(UpdateRoleTimeLimitReq) <= ipc::MAX_INLINE_BYTES);

struct ApRegisterCapReq {
    std::uint32_t op{0};
    std::uint32_t cpu_id{0};
};
static_assert(sizeof(ApRegisterCapReq) == 8);
static_assert(sizeof(ApRegisterCapReq) <= ipc::MAX_CAP_INLINE_BYTES);

struct StartApReq {
    std::uint32_t op{static_cast<std::uint32_t>(Op::StartAp)};
    std::uint32_t cpu_id{0};
    std::uint64_t stack_top{0};
};
static_assert(sizeof(StartApReq) == 16);
static_assert(sizeof(StartApReq) <= ipc::MAX_CAP_INLINE_BYTES);

struct StatusResp {
    std::int32_t status{static_cast<std::int32_t>(OzError::Success)};
    std::uint32_t reserved{0};
};
static_assert(sizeof(StatusResp) == 8);
static_assert(sizeof(StatusResp) <= ipc::MAX_INLINE_BYTES);

struct QueryCpuCountResp {
    std::int32_t status{static_cast<std::int32_t>(OzError::Success)};
    std::uint32_t cpu_count{0};
    std::uint32_t bsp_cpu_id{0};
    std::uint32_t reserved{0};
    std::uint64_t online_ap_mask{0};
};
static_assert(sizeof(QueryCpuCountResp) == 24);
static_assert(sizeof(QueryCpuCountResp) <= ipc::MAX_INLINE_BYTES);

struct QueryRoleStateResp {
    std::int32_t status{static_cast<std::int32_t>(OzError::Success)};
    std::uint32_t bound{0};
    std::uint32_t dispatch_state{static_cast<std::uint32_t>(SchedNodeDispatchState::Unready)};
    std::uint32_t reserved{0};
    std::uint64_t time_limit_us{0};
    std::uint64_t dispatch_count{0};
    std::uint64_t timeout_count{0};
};
static_assert(sizeof(QueryRoleStateResp) == 40);
static_assert(sizeof(QueryRoleStateResp) <= ipc::MAX_INLINE_BYTES);

// Thin client helpers layered directly over oz_ipc.
namespace client {

[[nodiscard]] inline Result<QueryCpuCountResp> query_cpu_count(sys::CPtr ep) noexcept {
    const QueryCpuCountReq req{};
    auto res = ipc::call<QueryCpuCountResp>(ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return res.value();
}

[[nodiscard]] inline Result<QueryRoleStateResp> query_role_state(sys::CPtr ep,
                                                                 std::uint32_t cpu_id,
                                                                 Role role) noexcept {
    const QueryRoleStateReq req{
        .op = static_cast<std::uint32_t>(Op::QueryRoleState),
        .cpu_id = cpu_id,
        .role = static_cast<std::uint32_t>(role),
        .reserved = 0,
    };
    auto res = ipc::call<QueryRoleStateResp>(ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return res.value();
}

[[nodiscard]] inline Result<void> bind_role_node(sys::CPtr ep,
                                                 std::uint32_t cpu_id,
                                                 Role role,
                                                 sys::CPtr sched_node,
                                                 std::uint64_t time_limit_us = 0) noexcept {
    const BindRoleNodeReq req{
        .op = static_cast<std::uint32_t>(Op::BindRoleNode),
        .cpu_id = cpu_id,
        .role = static_cast<std::uint32_t>(role),
        .reserved = 0,
        .time_limit_us = time_limit_us,
    };
    auto res = ipc::call<StatusResp>(ep, ipc::pack_with_cap(req, sched_node, IpcSendCapMode::COPY));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return {};
}

[[nodiscard]] inline Result<void> unbind_role_node(sys::CPtr ep,
                                                   std::uint32_t cpu_id,
                                                   Role role) noexcept {
    const UnbindRoleNodeReq req{
        .op = static_cast<std::uint32_t>(Op::UnbindRoleNode),
        .cpu_id = cpu_id,
        .role = static_cast<std::uint32_t>(role),
        .reserved = 0,
    };
    auto res = ipc::call<StatusResp>(ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return {};
}

[[nodiscard]] inline Result<void> update_role_time_limit(sys::CPtr ep,
                                                         std::uint32_t cpu_id,
                                                         Role role,
                                                         std::uint64_t time_limit_us) noexcept {
    const UpdateRoleTimeLimitReq req{
        .op = static_cast<std::uint32_t>(Op::UpdateRoleTimeLimit),
        .cpu_id = cpu_id,
        .role = static_cast<std::uint32_t>(role),
        .reserved = 0,
        .time_limit_us = time_limit_us,
    };
    auto res = ipc::call<StatusResp>(ep, ipc::pack(req));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return {};
}

[[nodiscard]] inline Result<void> ap_register_tcb(sys::CPtr ep,
                                                  std::uint32_t cpu_id,
                                                  sys::CPtr tcb) noexcept {
    const ApRegisterCapReq req{
        .op = static_cast<std::uint32_t>(Op::ApRegisterTcb),
        .cpu_id = cpu_id,
    };
    auto res = ipc::call<StatusResp>(ep, ipc::pack_with_cap(req, tcb, IpcSendCapMode::COPY));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return {};
}

[[nodiscard]] inline Result<void> ap_register_base_sched(sys::CPtr ep,
                                                         std::uint32_t cpu_id,
                                                         sys::CPtr base_sched) noexcept {
    const ApRegisterCapReq req{
        .op = static_cast<std::uint32_t>(Op::ApRegisterBaseSched),
        .cpu_id = cpu_id,
    };
    auto res = ipc::call<StatusResp>(ep, ipc::pack_with_cap(req, base_sched, IpcSendCapMode::COPY));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return {};
}

[[nodiscard]] inline Result<void> start_ap(sys::CPtr ep,
                                           std::uint32_t cpu_id,
                                           sys::CPtr doorbell_recv,
                                           std::uint64_t stack_top = 0) noexcept {
    const StartApReq req{
        .op = static_cast<std::uint32_t>(Op::StartAp),
        .cpu_id = cpu_id,
        .stack_top = stack_top,
    };
    auto res = ipc::call<StatusResp>(ep, ipc::pack_with_cap(req, doorbell_recv, IpcSendCapMode::COPY));
    if (!res.is_ok()) {
        return res.error();
    }
    if (res.value().status != static_cast<std::int32_t>(OzError::Success)) {
        return static_cast<OzError>(res.value().status);
    }
    return {};
}

[[nodiscard]] inline Result<void> start_ap_full(sys::CPtr ep,
                                                std::uint32_t cpu_id,
                                                sys::CPtr tcb,
                                                sys::CPtr base_sched,
                                                sys::CPtr doorbell_recv,
                                                std::uint64_t stack_top = 0) noexcept {
    if (auto r = ap_register_tcb(ep, cpu_id, tcb); !r.is_ok()) {
        return r.error();
    }
    if (auto r = ap_register_base_sched(ep, cpu_id, base_sched); !r.is_ok()) {
        return r.error();
    }
    return start_ap(ep, cpu_id, doorbell_recv, stack_top);
}

} // namespace client

} // namespace oz::sched
