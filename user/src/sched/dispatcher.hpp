#pragma once

#include <oz/sched/protocol.hpp>
#include <oz/rt/owned_cptr.hpp>
#include <oz/sys/cptr.hpp>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace oz::sched {

inline constexpr std::uint64_t DOORBELL_BIT_HOST_CORE = 1ULL << 0;
inline constexpr std::uint64_t DOORBELL_BIT_UX_SEAT = 1ULL << 1;
inline constexpr std::uint64_t DOORBELL_BIT_WORKLOAD = 1ULL << 2;
inline constexpr std::uint64_t DOORBELL_BIT_CTRL_WAKE = 1ULL << 3;

inline constexpr std::size_t RETIRE_RING_CAP = 32; // Must be power of 2
inline constexpr std::size_t AP_STACK_SIZE = 8192;
inline constexpr std::uint32_t MAX_PRIO_TIMEOUT_STREAK = 2;

[[nodiscard]] constexpr std::uint64_t role_doorbell_bit(Role role) noexcept {
    switch (role) {
        case Role::HostCore:
            return DOORBELL_BIT_HOST_CORE;
        case Role::UxSeat:
            return DOORBELL_BIT_UX_SEAT;
        case Role::Workload:
            return DOORBELL_BIT_WORKLOAD;
        default:
            return 0ULL;
    }
}

struct RetireEntry {
    std::uint64_t cptr_raw{0};
    std::uint64_t needs_revoke{0};
};
static_assert(sizeof(RetireEntry) == 16);

// Lock-free SPSC ring: ctrl_worker is sole producer, target CPU dispatcher is sole consumer.
struct alignas(64) RetireRing {
    RetireEntry entries[RETIRE_RING_CAP]{};
    std::atomic<std::uint32_t> head{0};
    std::atomic<std::uint32_t> tail{0};

    [[nodiscard]] bool has_space() const noexcept;
    [[nodiscard]] bool is_empty() const noexcept;
    [[nodiscard]] bool try_push(sys::CPtr cptr, bool needs_revoke) noexcept;
    void drain() noexcept;
};

struct RoleSlot {
    std::atomic<std::uint64_t> published_cptr{0};
    std::atomic<std::uint64_t> time_limit_us{0};
    std::atomic<std::uint64_t> published_gen{0};
    std::atomic<std::uint64_t> dispatch_count{0};
    std::atomic<std::uint64_t> timeout_count{0};
    std::atomic<std::uint32_t> last_dispatch_state{
        static_cast<std::uint32_t>(SchedNodeDispatchState::Unready)};
    std::atomic<std::uint32_t> consecutive_timeouts{0};
};

struct alignas(64) CpuContext {
    RetireRing retire_ring{};
    sys::CPtr cpu_core_cptr{sys::CPTR_NULL};
    sys::CPtr base_sched_cptr{sys::CPTR_NULL};
    sys::CPtr doorbell_recv_cptr{sys::CPTR_NULL};
    sys::CPtr doorbell_send_cptr{sys::CPTR_NULL};
    RoleSlot roles[ROLE_COUNT]{};
    std::uint32_t cpu_id{0};
    std::uint32_t apic_id{0};
    std::uint32_t pad1_{0};
    std::atomic<bool> started{false};
    std::atomic<bool> online{false};
    bool has_core_cap{false};
    std::uint8_t pad0_[1]{};
};

struct ApStaging {
    rt::OwnedCPtr tcb{};
    rt::OwnedCPtr base_sched{};
};

struct ApPermanentCaps {
    rt::OwnedCPtr tcb{};
    rt::OwnedCPtr base_sched{};
    rt::OwnedCPtr doorbell_recv{};
    rt::OwnedCPtr doorbell_send{};
};

extern CpuContext g_cpus[MAX_CPUS];
extern ApStaging g_ap_staging[MAX_CPUS];
extern ApPermanentCaps g_ap_caps[MAX_CPUS];
extern std::uint8_t g_ap_stacks[MAX_CPUS][AP_STACK_SIZE];

extern std::uint32_t g_cpu_count;
extern std::uint32_t g_bsp_cpu_id;

[[nodiscard]] std::uint8_t current_lapic_id() noexcept;
[[nodiscard]] std::uint64_t build_online_cpu_mask() noexcept;

void ap_dispatcher_trampoline() noexcept;
[[noreturn]] void run_cpu_dispatch_loop(std::uint32_t cpu_id) noexcept;

} // namespace oz::sched
