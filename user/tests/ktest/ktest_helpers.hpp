#pragma once

#include "syscall.hpp"
#include "cap_handle.hpp"
#include "ioas_manager.hpp"
#include "sub_cspace.hpp"
#include "vspace_manager.hpp"
#include "ipc.hpp"
#include "../../src/common/ipc/io.hpp"
#include <oz/boot_env/boot_env.hpp>
#include <oz/Result.hpp>
#include <new>
#include "../common/test_harness.hpp"

namespace oz::ktest {

inline void restore_ktest_root_cspace() noexcept {
    (void)oz::rt::RootCSpace::init(oz::boot_env::ROOT_CNODE_SIZE_BITS);
    oz::boot_env::reserve_active_slots();
    // Reserve hardcoded slots used by ktest_cap.cpp and the entire legacy allocator range.
    oz::rt::RootCSpace::reserve_range(50, 2);
    oz::rt::RootCSpace::reserve_range(oz::CSpaceSlotAllocator::DYNAMIC_START,
                                      oz::CSpaceSlotAllocator::MAX_SLOTS - oz::CSpaceSlotAllocator::DYNAMIC_START);
}

[[maybe_unused]] static void print_hex(std::uint64_t val) {
    char buf[17];
    for (int i = 15; i >= 0; --i) {
        int nibble = static_cast<int>((val >> (i * 4)) & 0xF);
        buf[15 - i] = static_cast<char>((nibble < 10) ? ('0' + nibble) : ('A' + nibble - 10));
    }
    buf[16] = '\0';
    oz::sys_debug_print(buf);
}

inline void clear_slot(std::uint32_t slot) {
    oz::sys_cap_delete(slot);
}

inline std::uint32_t g_ktest_bsp_core_slot = oz::INVALID_CAP_ID;

inline std::uint32_t ktest_get_bsp_core_slot() {
    if (g_ktest_bsp_core_slot == oz::INVALID_CAP_ID) {
        std::uint32_t core_slot = oz::g_slot_allocator.allocate_one();
        if (core_slot == oz::CSpaceSlotAllocator::INVALID_SLOT) {
            return oz::INVALID_CAP_ID;
        }
        if (oz::CpuControlHandle::root().create_core(0, oz::encode_cptr(core_slot, 12)) != 0) {
            oz::g_slot_allocator.free(core_slot);
            return oz::INVALID_CAP_ID;
        }
        g_ktest_bsp_core_slot = core_slot;
    }
    return g_ktest_bsp_core_slot;
}

inline std::uint32_t ktest_get_bsp_irq(std::uint8_t vector) {
    std::uint32_t core_slot = ktest_get_bsp_core_slot();
    if (core_slot == oz::INVALID_CAP_ID) {
        return oz::INVALID_CAP_ID;
    }
    std::uint32_t irq_slot = oz::g_slot_allocator.allocate_one();
    if (irq_slot == oz::CSpaceSlotAllocator::INVALID_SLOT) {
        return oz::INVALID_CAP_ID;
    }
    if (oz::CpuCoreHandle::borrow_root_slot(core_slot)
            .create_irq_handler(vector, oz::encode_cptr(irq_slot, 12)) != 0) {
        oz::g_slot_allocator.free(irq_slot);
        return oz::INVALID_CAP_ID;
    }
    return irq_slot;
}

// Helper wrappers for tests that exercise non-Notification features using a RecvNotification slot as a doorbell.
// Temporary SendNotification caps are deleted immediately; CDT reparents any internal binding CSlot under recv_notif.
inline int ktest_notif_signal(std::uint32_t recv_notif, std::uint64_t lo, std::uint64_t hi = 0) {
    oz::CapInfo info{};
    if (oz::sys_cap_identify(recv_notif, &info) != 0) return oz::SYS_ERR_INVALID_CPTR;
    if (info.type == static_cast<std::uint8_t>(oz::CapType::SendNotification)) {
        return oz::sys_notification_signal(recv_notif, lo, hi);
    }
    if (info.type != static_cast<std::uint8_t>(oz::CapType::RecvNotification)) {
        return oz::SYS_ERR_INVALID_TYPE;
    }
    std::uint32_t send_cap = oz::sys_notification_create_sender(recv_notif);
    if (send_cap == oz::INVALID_CAP_ID) return oz::SYS_ERR_PERM;
    int res = oz::sys_notification_signal(send_cap, lo, hi);
    oz::sys_cap_delete(send_cap);
    return res;
}

inline int ktest_bind_ep_notif(std::uint32_t ep, std::uint32_t recv_notif, std::uint64_t lo, std::uint64_t hi = 0) {
    if (recv_notif == 0 || recv_notif == oz::INVALID_CAP_ID) {
        return oz::sys_endpoint_bind_notification(ep, 0, 0, 0);
    }
    oz::CapInfo info{};
    if (oz::sys_cap_identify(recv_notif, &info) != 0) return oz::SYS_ERR_INVALID_CPTR;
    if (info.type == static_cast<std::uint8_t>(oz::CapType::SendNotification)) {
        return oz::sys_endpoint_bind_notification(ep, recv_notif, lo, hi);
    }
    if (info.type != static_cast<std::uint8_t>(oz::CapType::RecvNotification)) {
        return oz::SYS_ERR_INVALID_TYPE;
    }
    std::uint32_t send_cap = oz::sys_notification_create_sender(recv_notif);
    if (send_cap == oz::INVALID_CAP_ID) return oz::SYS_ERR_PERM;
    int res = oz::sys_endpoint_bind_notification(ep, send_cap, lo, hi);
    oz::sys_cap_delete(send_cap);
    return res;
}


// Local ktest helper for stateless Switch + Pull GetState compatibility.
enum class SchedReason : std::uint64_t {
    NONE      = 0,
    TIMEOUT   = 1,
    BLOCKED   = 3,
    PREEMPTED = 5,
    ORPHANED  = 7,
    REVOKED   = 8
};

struct SchedResult {
    SchedReason   reason{SchedReason::NONE};
    std::uint64_t detail{0};
};

inline SchedResult ktest_switch(std::uint32_t caller_cap, std::uint32_t callee_cap, std::uint64_t time_limit_us = 0) {
    std::int64_t sw = oz::sys_sched_node_switch(caller_cap, callee_cap, time_limit_us);
    if (sw != 0) {
        return SchedResult{static_cast<SchedReason>(sw), 0};
    }
    oz::SchedNodeStateInfo st{};
    int sr = oz::sys_sched_node_get_state(callee_cap, &st);
    if (sr == oz::SYS_ERR_INVALID_CPTR || sr == oz::SYS_ERR_INVALID_TYPE) {
        return SchedResult{SchedReason::REVOKED, 0};
    }
    if (sr != 0) {
        return SchedResult{static_cast<SchedReason>(sr), 0};
    }
    if (st.remaining_us == 0) {
        return SchedResult{SchedReason::TIMEOUT, 0};
    }
    if (!st.has_tcb && !st.has_callee) {
        return SchedResult{SchedReason::ORPHANED, 0};
    }
    if (st.dispatch_state == oz::SchedNodeDispatchState::Unready) {
        return SchedResult{SchedReason::BLOCKED, 0};
    }
    return SchedResult{SchedReason::REVOKED, 0};
}

inline int ktest_bind_sched_node_notif(std::uint32_t sched, std::uint32_t recv_notif, std::uint64_t lo, std::uint64_t hi = 0) {
    if (recv_notif == 0 || recv_notif == oz::INVALID_CAP_ID) {
        return oz::sys_sched_node_bind_notification(sched, 0, 0, 0);
    }
    oz::CapInfo info{};
    if (oz::sys_cap_identify(recv_notif, &info) != 0) return oz::SYS_ERR_INVALID_CPTR;
    if (info.type == static_cast<std::uint8_t>(oz::CapType::SendNotification)) {
        return oz::sys_sched_node_bind_notification(sched, recv_notif, lo, hi);
    }
    if (info.type != static_cast<std::uint8_t>(oz::CapType::RecvNotification)) {
        return oz::SYS_ERR_INVALID_TYPE;
    }
    std::uint32_t send_cap = oz::sys_notification_create_sender(recv_notif);
    if (send_cap == oz::INVALID_CAP_ID) return oz::SYS_ERR_PERM;
    int res = oz::sys_sched_node_bind_notification(sched, send_cap, lo, hi);
    oz::sys_cap_delete(send_cap);
    return res;
}

inline int ktest_bind_tcb_fault_notif(std::uint32_t tcb, std::uint32_t recv_notif, std::uint64_t lo, std::uint64_t hi = 0) {
    if (recv_notif == 0 || recv_notif == oz::INVALID_CAP_ID) {
        return oz::sys_tcb_set_fault_notification(tcb, 0, 0, 0);
    }
    oz::CapInfo info{};
    if (oz::sys_cap_identify(recv_notif, &info) != 0) return oz::SYS_ERR_INVALID_CPTR;
    if (info.type == static_cast<std::uint8_t>(oz::CapType::SendNotification)) {
        return oz::sys_tcb_set_fault_notification(tcb, recv_notif, lo, hi);
    }
    if (info.type != static_cast<std::uint8_t>(oz::CapType::RecvNotification)) {
        return oz::SYS_ERR_INVALID_TYPE;
    }
    std::uint32_t send_cap = oz::sys_notification_create_sender(recv_notif);
    if (send_cap == oz::INVALID_CAP_ID) return oz::SYS_ERR_PERM;
    int res = oz::sys_tcb_set_fault_notification(tcb, send_cap, lo, hi);
    oz::sys_cap_delete(send_cap);
    return res;
}

inline int ktest_bind_irq_notif(std::uint32_t irq, std::uint32_t recv_notif, std::uint64_t lo, std::uint64_t hi = 0) {
    if (recv_notif == 0 || recv_notif == oz::INVALID_CAP_ID) {
        return oz::sys_irq_set_notification(irq, 0, 0, 0);
    }
    oz::CapInfo info{};
    if (oz::sys_cap_identify(recv_notif, &info) != 0) return oz::SYS_ERR_INVALID_CPTR;
    if (info.type == static_cast<std::uint8_t>(oz::CapType::SendNotification)) {
        return oz::sys_irq_set_notification(irq, recv_notif, lo, hi);
    }
    if (info.type != static_cast<std::uint8_t>(oz::CapType::RecvNotification)) {
        return oz::SYS_ERR_INVALID_TYPE;
    }
    std::uint32_t send_cap = oz::sys_notification_create_sender(recv_notif);
    if (send_cap == oz::INVALID_CAP_ID) return oz::SYS_ERR_PERM;
    int res = oz::sys_irq_set_notification(irq, send_cap, lo, hi);
    oz::sys_cap_delete(send_cap);
    return res;
}

inline int ktest_bind_irq_budget_notif(std::uint32_t irq, std::uint32_t recv_notif, std::uint64_t lo, std::uint64_t hi = 0) {
    if (recv_notif == 0 || recv_notif == oz::INVALID_CAP_ID) {
        return oz::sys_irq_set_budget_notif(irq, 0, 0, 0);
    }
    oz::CapInfo info{};
    if (oz::sys_cap_identify(recv_notif, &info) != 0) return oz::SYS_ERR_INVALID_CPTR;
    if (info.type == static_cast<std::uint8_t>(oz::CapType::SendNotification)) {
        return oz::sys_irq_set_budget_notif(irq, recv_notif, lo, hi);
    }
    if (info.type != static_cast<std::uint8_t>(oz::CapType::RecvNotification)) {
        return oz::SYS_ERR_INVALID_TYPE;
    }
    std::uint32_t send_cap = oz::sys_notification_create_sender(recv_notif);
    if (send_cap == oz::INVALID_CAP_ID) return oz::SYS_ERR_PERM;
    int res = oz::sys_irq_set_budget_notif(irq, send_cap, lo, hi);
    oz::sys_cap_delete(send_cap);
    return res;
}

inline int ktest_bind_iommu_fault_notif(std::uint32_t grp, std::uint32_t recv_notif, std::uint64_t lo, std::uint64_t hi = 0) {
    if (recv_notif == 0 || recv_notif == oz::INVALID_CAP_ID) {
        return oz::sys_iommu_group_set_fault_notification(grp, 0, 0, 0);
    }
    oz::CapInfo info{};
    if (oz::sys_cap_identify(recv_notif, &info) != 0) return oz::SYS_ERR_INVALID_CPTR;
    if (info.type == static_cast<std::uint8_t>(oz::CapType::SendNotification)) {
        return oz::sys_iommu_group_set_fault_notification(grp, recv_notif, lo, hi);
    }
    if (info.type != static_cast<std::uint8_t>(oz::CapType::RecvNotification)) {
        return oz::SYS_ERR_INVALID_TYPE;
    }
    std::uint32_t send_cap = oz::sys_notification_create_sender(recv_notif);
    if (send_cap == oz::INVALID_CAP_ID) return oz::SYS_ERR_PERM;
    int res = oz::sys_iommu_group_set_fault_notification(grp, send_cap, lo, hi);
    oz::sys_cap_delete(send_cap);
    return res;
}

// Shared worker tracking & lifecycle helpers
struct KtestWorkerSlot {
    std::uint32_t tcb_cap;
    std::uint64_t stack_low;
    std::uint64_t stack_high;
};
inline constexpr std::size_t MAX_KTEST_WORKERS = 512;
inline KtestWorkerSlot g_ktest_workers[MAX_KTEST_WORKERS]{};
inline std::size_t g_ktest_worker_count = 0;

inline void register_ktest_worker(std::uint32_t tcb_cap, std::uint64_t stack_top, std::uint64_t stack_size = 16384) {
    std::uint64_t low = stack_top - stack_size;
    for (std::size_t i = 0; i < g_ktest_worker_count; ++i) {
        if (g_ktest_workers[i].tcb_cap == tcb_cap ||
            (g_ktest_workers[i].stack_low == low && g_ktest_workers[i].stack_high == stack_top)) {
            g_ktest_workers[i].tcb_cap = tcb_cap;
            g_ktest_workers[i].stack_low = low;
            g_ktest_workers[i].stack_high = stack_top;
            return;
        }
    }
    if (g_ktest_worker_count < MAX_KTEST_WORKERS) {
        g_ktest_workers[g_ktest_worker_count++] = {tcb_cap, low, stack_top};
    }
}

inline int ktest_tcb_configure(std::uint32_t tcb_cap, std::uint32_t cspace_cap, std::uint32_t vspace_cap,
                               std::uint64_t rip, std::uint64_t stack_top, std::uint64_t stack_size = 16384) {
    if (cspace_cap == oz::CAP_SELF_CSPACE) {
        register_ktest_worker(tcb_cap, stack_top, stack_size);
    }
    return oz::sys_tcb_configure(tcb_cap, cspace_cap, vspace_cap, rip, stack_top);
}

inline std::uint32_t current_worker_tcb_cap() {
    std::uint64_t rsp = 0;
    __asm__ volatile("mov %%rsp, %0" : "=r"(rsp));
    for (std::size_t i = 0; i < g_ktest_worker_count; ++i) {
        if (rsp >= g_ktest_workers[i].stack_low && rsp <= g_ktest_workers[i].stack_high) {
            return g_ktest_workers[i].tcb_cap;
        }
    }
    return oz::CAP_SELF_TCB;
}

[[noreturn]] inline void worker_exit(int = 0) {
    oz::sys_park(current_worker_tcb_cap());
    __builtin_unreachable();
}

inline std::uint32_t ktest_make_worker(void (*entry)(), std::uint64_t stack_va) {
    std::uint32_t tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t stk = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, stk, stack_va, 0x03, 16384);
    ktest_tcb_configure(tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                        reinterpret_cast<std::uint64_t>(entry), stack_va + 16384);
    return tcb;
}

// Shared generic worker entrypoints used by multiple domains
inline void sm_pf_crash_worker() {
    *reinterpret_cast<volatile int*>(0xdead0000ULL) = 1;
    worker_exit();
}

inline void cdt_spin_worker() {
    while (true) {
        __asm__ volatile("pause" ::: "memory");
    }
}

} // namespace oz::ktest
