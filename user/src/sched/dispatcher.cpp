#include "dispatcher.hpp"
#include <oz/kproto/cnode.hpp>
#include <oz/kproto/notif.hpp>
#include <oz/kproto/sched.hpp>
#include <oz/rt/root_cspace.hpp>

namespace oz::sched {

CpuContext g_cpus[MAX_CPUS]{};
ApStaging g_ap_staging[MAX_CPUS]{};
ApPermanentCaps g_ap_caps[MAX_CPUS]{};
alignas(16) std::uint8_t g_ap_stacks[MAX_CPUS][AP_STACK_SIZE]{};

std::uint32_t g_cpu_count = 0;
std::uint32_t g_bsp_cpu_id = 0;

bool RetireRing::has_space() const noexcept {
    const std::uint32_t h = head.load(std::impl::memory_order_acquire);
    const std::uint32_t t = tail.load(std::impl::memory_order_relaxed);
    return static_cast<std::uint32_t>(t - h) < static_cast<std::uint32_t>(RETIRE_RING_CAP);
}

bool RetireRing::is_empty() const noexcept {
    const std::uint32_t h = head.load(std::impl::memory_order_relaxed);
    const std::uint32_t t = tail.load(std::impl::memory_order_acquire);
    return h == t;
}

bool RetireRing::try_push(sys::CPtr cptr, bool needs_revoke) noexcept {
    if (cptr.is_null()) {
        return true;
    }
    const std::uint32_t h = head.load(std::impl::memory_order_acquire);
    const std::uint32_t t = tail.load(std::impl::memory_order_relaxed);
    if (static_cast<std::uint32_t>(t - h) >= static_cast<std::uint32_t>(RETIRE_RING_CAP)) {
        return false;
    }
    const std::size_t idx = static_cast<std::size_t>(t) & (RETIRE_RING_CAP - 1);
    entries[idx] = RetireEntry{
        .cptr_raw = cptr.raw,
        .needs_revoke = needs_revoke ? 1ULL : 0ULL,
    };
    tail.store(t + 1, std::impl::memory_order_release);
    return true;
}

void RetireRing::drain() noexcept {
    std::uint32_t h = head.load(std::impl::memory_order_relaxed);
    const std::uint32_t t = tail.load(std::impl::memory_order_acquire);
    while (h != t) {
        const std::size_t idx = static_cast<std::size_t>(h) & (RETIRE_RING_CAP - 1);
        const RetireEntry entry = entries[idx];
        entries[idx] = RetireEntry{};
        if (entry.cptr_raw != 0) {
            const sys::CPtr cptr{entry.cptr_raw};
            if (entry.needs_revoke != 0) {
                (void)kproto::cnode::revoke(sys::CPTR_ROOT, cptr);
            }
            (void)rt::RootCSpace::delete_cptr(cptr);
        }
        ++h;
        head.store(h, std::impl::memory_order_release);
    }
}

std::uint8_t current_lapic_id() noexcept {
    std::uint32_t eax = 1;
    std::uint32_t ebx = 0;
    std::uint32_t ecx = 0;
    std::uint32_t edx = 0;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(eax));
    return static_cast<std::uint8_t>(ebx >> 24);
}

std::uint64_t build_online_cpu_mask() noexcept {
    std::uint64_t mask = 0;
    for (std::uint32_t i = 0; i < MAX_CPUS; ++i) {
        if (g_cpus[i].online.load(std::impl::memory_order_acquire)) {
            mask |= (1ULL << i);
        }
    }
    return mask;
}

extern "C" [[noreturn]] void _oz_sched_ap_entry(std::uint64_t cpu_id) noexcept {
    if (cpu_id >= MAX_CPUS) {
        while (true) {
            __asm__ volatile("pause" ::: "memory");
        }
    }
    run_cpu_dispatch_loop(static_cast<std::uint32_t>(cpu_id));
}

[[gnu::naked]] void ap_dispatcher_trampoline() noexcept {
    __asm__ volatile(
        "movq (%%rsp), %%rdi\n"
        "andq $-16, %%rsp\n"
        "call _oz_sched_ap_entry\n"
        "1:\n"
        "pause\n"
        "jmp 1b\n"
        ::: "memory"
    );
}

[[noreturn]] void run_cpu_dispatch_loop(std::uint32_t cpu_id) noexcept {
    CpuContext& cpu = g_cpus[cpu_id];
    cpu.online.store(true, std::impl::memory_order_release);

    constexpr auto HOST_IDX = static_cast<std::size_t>(Role::HostCore);
    constexpr auto UX_IDX = static_cast<std::size_t>(Role::UxSeat);
    constexpr auto WL_IDX = static_cast<std::size_t>(Role::Workload);

    bool role_exhausted[ROLE_COUNT]{false, false, false};
    std::uint32_t prio_timeout_streak = 0;

    while (true) {
        cpu.retire_ring.drain();

        // Clear pending doorbell bits before observing role states to prevent lost wakeups.
        (void)kproto::notif::poll(cpu.doorbell_recv_cptr);

        std::uint64_t cptr_raw[ROLE_COUNT]{};
        std::uint64_t limit_us[ROLE_COUNT]{};
        bool ready[ROLE_COUNT]{false, false, false};

        for (std::size_t r = 0; r < ROLE_COUNT; ++r) {
            RoleSlot& slot = cpu.roles[r];
            const std::uint64_t raw = slot.published_cptr.load(std::impl::memory_order_acquire);
            cptr_raw[r] = raw;
            if (raw == 0) {
                role_exhausted[r] = false;
                slot.last_dispatch_state.store(
                    static_cast<std::uint32_t>(SchedNodeDispatchState::Unready),
                    std::impl::memory_order_relaxed);
                continue;
            }
            limit_us[r] = slot.time_limit_us.load(std::impl::memory_order_relaxed);

            auto st_res = kproto::sched::get_state(sys::CPtr{raw});
            if (st_res.is_ok()) {
                const SchedNodeDispatchState ds = st_res.value().dispatch_state;
                slot.last_dispatch_state.store(
                    static_cast<std::uint32_t>(ds),
                    std::impl::memory_order_relaxed);
                ready[r] = (ds == SchedNodeDispatchState::Ready);
            } else {
                ready[r] = false;
            }

            if (!ready[r]) {
                role_exhausted[r] = false;
            }
        }

        if (!ready[HOST_IDX] && !ready[UX_IDX] && !ready[WL_IDX]) {
            if (!cpu.retire_ring.is_empty()) {
                continue;
            }
            (void)kproto::notif::wait(cpu.doorbell_recv_cptr);
            continue;
        }

        std::size_t chosen = WL_IDX;
        if (prio_timeout_streak >= MAX_PRIO_TIMEOUT_STREAK && ready[WL_IDX]) {
            chosen = WL_IDX;
            prio_timeout_streak = 0;
            role_exhausted[HOST_IDX] = false;
            role_exhausted[UX_IDX] = false;
        } else if (ready[HOST_IDX] && !role_exhausted[HOST_IDX]) {
            chosen = HOST_IDX;
        } else if (ready[UX_IDX] && !role_exhausted[UX_IDX]) {
            chosen = UX_IDX;
        } else if (ready[HOST_IDX] || ready[UX_IDX]) {
            if (ready[WL_IDX]) {
                chosen = WL_IDX;
                prio_timeout_streak = 0;
                role_exhausted[HOST_IDX] = false;
                role_exhausted[UX_IDX] = false;
            } else {
                role_exhausted[HOST_IDX] = false;
                role_exhausted[UX_IDX] = false;
                chosen = ready[HOST_IDX] ? HOST_IDX : UX_IDX;
            }
        } else {
            chosen = WL_IDX;
            prio_timeout_streak = 0;
        }

        const sys::CPtr target{cptr_raw[chosen]};
        const std::uint64_t slice_us =
            (limit_us[chosen] > 0) ? limit_us[chosen]
                                   : default_time_limit_us(static_cast<Role>(chosen));

        const auto sw_res = kproto::sched::switch_to(cpu.base_sched_cptr, target, slice_us);
        if (!sw_res.is_ok()) {
            role_exhausted[chosen] = false;
            continue;
        }

        RoleSlot& chosen_slot = cpu.roles[chosen];
        chosen_slot.dispatch_count.fetch_add(1, std::impl::memory_order_relaxed);

        auto after_res = kproto::sched::get_state(target);
        if (!after_res.is_ok()) {
            role_exhausted[chosen] = false;
            continue;
        }

        const SchedNodeStateInfo& after = after_res.value();
        chosen_slot.last_dispatch_state.store(
            static_cast<std::uint32_t>(after.dispatch_state),
            std::impl::memory_order_relaxed);

        const bool timed_out =
            (after.dispatch_state == SchedNodeDispatchState::Ready && after.remaining_us == 0);
        if (timed_out) {
            chosen_slot.timeout_count.fetch_add(1, std::impl::memory_order_relaxed);
            chosen_slot.consecutive_timeouts.fetch_add(1, std::impl::memory_order_relaxed);
            role_exhausted[chosen] = true;
            if (chosen != WL_IDX) {
                ++prio_timeout_streak;
            }
        } else {
            chosen_slot.consecutive_timeouts.store(0, std::impl::memory_order_relaxed);
            role_exhausted[chosen] = false;
            if (chosen == WL_IDX) {
                prio_timeout_streak = 0;
            }
        }
    }
}

} // namespace oz::sched
