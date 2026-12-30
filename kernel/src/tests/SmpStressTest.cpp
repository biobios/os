#include "tests/SmpStressTest.hpp"

#ifdef OZ_DEBUG

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "core/cap/CNode.hpp"
#include "core/cap/Capability.hpp"
#include "core/device/IRQDispatch.hpp"
#include "core/device/IRQHandler.hpp"
#include "core/device/IoApic.hpp"
#include "core/ipc/DeferredSignalList.hpp"
#include "core/ipc/Endpoint.hpp"
#include "core/ipc/Notification.hpp"
#include "core/mem/PageTableObject.hpp"
#include "core/mem/RamObject.hpp"
#include "core/sched/CpuLocal.hpp"
#include "core/sched/SchedNode.hpp"
#include "core/sched/Thread.hpp"
#include "hardware/ACPI.hpp"
#include "hardware/x86_64.hpp"
#include "utils/Lockdep.hpp"
#include "utils/Spinlock.hpp"
#include "utils/utils.hpp"

namespace oz {

namespace {

struct SmpBarrier {
    std::uint32_t              target{1};
    std::atomic<std::uint32_t> count{0};
    std::atomic<std::uint32_t> generation{0};

    void init(std::uint32_t num_cpus) noexcept {
        target = (num_cpus == 0) ? 1 : num_cpus;
        count.store(0, std::impl::memory_order::relaxed);
        generation.store(0, std::impl::memory_order::relaxed);
    }

    void wait() noexcept {
        const std::uint32_t gen = generation.load(std::impl::memory_order::acquire);
        if (count.fetch_add(1, std::impl::memory_order::acq_rel) + 1 == target) {
            count.store(0, std::impl::memory_order::relaxed);
            generation.fetch_add(1, std::impl::memory_order::release);
            return;
        }
        while (generation.load(std::impl::memory_order::acquire) == gen) {
            poll_remote_ipis();
            __asm__ volatile("pause");
        }
    }
};

std::uint32_t count_online_cpus(std::uint64_t mask) noexcept {
    std::uint32_t count = 0;
    while (mask != 0) {
        mask &= (mask - 1);
        ++count;
    }
    return count;
}

bool fail_step(const char* suite, int step) noexcept {
    dprint("[SMP-TEST] FAILED suite=");
    dprint(suite);
    dprint(" step=");
    dprint_dec(static_cast<std::uint64_t>(step));
    dprint("\n\r");
    return false;
}

void delete_shared_slot_locked(CapSlot* slot) noexcept {
    if (!slot) return;
    DetachedCapSlot detached{};
    {
        SpinlockGuard g_slot(slot->slot_lock(), "smp_del_slot");
        if (!slot->is_null()) {
            SpinlockGuard g_cdt(cdt_lock_for_slot(*slot), "smp_del_cdt");
            slot->detach_into(detached);
        }
    }
    detached.reset();
}

void revoke_shared_slot_locked(CapSlot* slot) noexcept {
    if (!slot) return;
    RevokeBatch batch{};
    while (true) {
        {
            SpinlockGuard g_slot(slot->slot_lock(), "smp_rev_slot");
            if (slot->is_null()) {
                break;
            }
            SpinlockGuard g_cdt(cdt_lock_for_slot(*slot), "smp_rev_cdt");
            if (detail::cdt_collect_preorder_revoke_batch_locked(
                    const_cast<CdtHeader*>(slot->cdt().cdt_header()), batch) == 0) {
                break;
            }
        }
        detail::cdt_release_revoke_batch_and_drain(batch);
    }
}

// Safely probes a user virtual address from Ring 0 using #PF recovery hook in TrapDispatch.cpp.
// Checks CR4.SMAP (bit 21) before executing stac/clac so TCG CPUs without SMAP never #UD.
bool probe_user_va_read(std::uintptr_t va, std::uint64_t& out_val) noexcept {
    CpuLocal& cpu = get_cpu_local();
    cpu.test_pf_occurred = false;
    std::uint64_t cr4 = 0;
    __asm__ volatile("movq %%cr4, %0" : "=r"(cr4));
    const bool has_smap = (cr4 & (1ULL << 21)) != 0;

    if (has_smap) {
        __asm__ volatile("stac" ::: "memory");
    }

    std::uint64_t val = 0;
    std::uint64_t resume_addr = 0;
    __asm__ volatile(
        "leaq 1f(%%rip), %1\n"
        "movq %1, %2\n"
        "movq (%3), %0\n"
        "1:\n"
        "movq $0, %2\n"
        : "=r"(val), "=&r"(resume_addr), "+m"(cpu.test_pf_resume_rip)
        : "r"(va)
        : "memory");

    if (has_smap) {
        __asm__ volatile("clac" ::: "memory");
    }

    const bool faulted = cpu.test_pf_occurred;
    cpu.test_pf_occurred = false;
    if (!faulted) {
        out_val = val;
        return true;
    }
    return false;
}

// =============================================================================
// Suite 1: ACPI MADT parser unit test + multi-core boot + IPI / soft-poll stress
// =============================================================================
bool test_madt_parser_unit() noexcept {
    alignas(8) std::uint8_t buf[128]{};
    auto* madt = reinterpret_cast<ACPI::MadtTable*>(buf);
    madt->SDTH.Signature[0] = 'A';
    madt->SDTH.Signature[1] = 'P';
    madt->SDTH.Signature[2] = 'I';
    madt->SDTH.Signature[3] = 'C';
    madt->LocalApicAddress = 0xFEE0'0000U;
    madt->Flags = 1;

    std::size_t off = sizeof(ACPI::MadtTable);
    auto append_lapic = [&](std::uint8_t uid, std::uint8_t apic_id, std::uint32_t flags) {
        ACPI::MadtLocalApic e{};
        e.Header.Type = 0;
        e.Header.Length = sizeof(ACPI::MadtLocalApic);
        e.AcpiProcessorUid = uid;
        e.ApicId = apic_id;
        e.Flags = flags;
        __builtin_memcpy(buf + off, &e, sizeof(e));
        off += sizeof(e);
    };
    auto append_override = [&](std::uint64_t addr) {
        ACPI::MadtLapicAddrOverride e{};
        e.Header.Type = 5;
        e.Header.Length = sizeof(ACPI::MadtLapicAddrOverride);
        e.Reserved = 0;
        e.LocalApicAddressLo = static_cast<std::uint32_t>(addr & 0xFFFFFFFFULL);
        e.LocalApicAddressHi = static_cast<std::uint32_t>(addr >> 32);
        __builtin_memcpy(buf + off, &e, sizeof(e));
        off += sizeof(e);
    };

    append_lapic(0, 7, 1);           // enabled non-BSP AP
    append_lapic(1, 3, 1);           // BSP (must land at index 0)
    append_lapic(2, 9, 0);           // disabled (must skip)
    append_lapic(3, 11, 2);          // online capable (must include)
    append_lapic(4, 7, 1);           // duplicate (must skip)
    append_override(0x0000'0001'FEE0'0000ULL);
    madt->SDTH.Length = static_cast<std::uint32_t>(off);

    const x86_64::CpuTopology topo = x86_64::parseMadtTopologyFromTable(madt, 3);
    if (topo.cpu_count != 3) return fail_step("madt_unit", 1);
    if (topo.lapic_ids[0] != 3) return fail_step("madt_unit", 2);
    if (topo.lapic_ids[1] != 7) return fail_step("madt_unit", 3);
    if (topo.lapic_ids[2] != 11) return fail_step("madt_unit", 4);
    if (topo.lapic_phys_base != 0x0000'0001'FEE0'0000ULL) return fail_step("madt_unit", 5);

    const x86_64::CpuTopology fallback = x86_64::parseMadtTopologyFromTable(nullptr, 5);
    if (fallback.cpu_count != 1 || fallback.lapic_ids[0] != 5) {
        return fail_step("madt_unit", 6);
    }
    return true;
}

struct IpiStressCtx {
    SmpBarrier                 barrier{};
    std::uint64_t              online_mask{0};
    std::atomic<std::uint32_t> failed{0};
    std::atomic<std::uint32_t> seen_mask{0};
};

void ipi_stress_worker(std::uint32_t cpu_id, void* raw_ctx) noexcept {
    auto* ctx = static_cast<IpiStressCtx*>(raw_ctx);
    CpuLocal& self = get_cpu_local();
    if (self.cpu_id != cpu_id || self.self != &self) {
        ctx->failed.store(1, std::impl::memory_order::relaxed);
    }
    ctx->seen_mask.fetch_or(1U << cpu_id, std::impl::memory_order::relaxed);
    ctx->barrier.wait();

    constexpr std::uint32_t kRounds = 24;
    const std::uint64_t peer_mask = ctx->online_mask & ~(1ULL << cpu_id);
    for (std::uint32_t r = 0; r < kRounds; ++r) {
        if ((r & 1U) == 0) {
            send_tlb_flush_all(peer_mask);
        } else {
            send_tlb_inv_page(peer_mask, PhysFrame::from_raw_checked(self.kernel_cr3), 0x1000ULL + r * 4096ULL);
        }
        poll_remote_ipis();
    }
    ctx->barrier.wait();
    ASSERT_NO_LOCKS_HELD();
}

bool test_smp_boot_and_ipi() noexcept {
    if (!test_madt_parser_unit()) {
        return false;
    }

    const std::uint32_t detected = detected_cpu_count();
    const std::uint64_t online = online_cpu_mask();
    const std::uint32_t online_cnt = count_online_cpus(online);
    if (online_cnt != detected) {
        return fail_step("boot_ipi", 1);
    }

    // Verify every online CPU has unique hardware resources
    for (std::uint32_t i = 0; i < online_cnt; ++i) {
        CpuLocal* ci = get_cpu_local_by_id(i);
        if (!ci || ci->cpu_id != i || ci->self != ci) return fail_step("boot_ipi", 2);
        if (ci->kernel_stack_top == 0 || (ci->kernel_stack_top & 0xFULL) != 0) return fail_step("boot_ipi", 3);
        if (x86_64::getTssIst(1, i) == 0 || x86_64::getTssIst(2, i) == 0 || x86_64::getTssIst(3, i) == 0) {
            return fail_step("boot_ipi", 4);
        }
        for (std::uint32_t j = i + 1; j < online_cnt; ++j) {
            CpuLocal* cj = get_cpu_local_by_id(j);
            if (!cj) return fail_step("boot_ipi", 5);
            if (ci == cj || ci->lapic_id == cj->lapic_id ||
                ci->kernel_stack_top == cj->kernel_stack_top ||
                x86_64::getTssIst(1, i) == x86_64::getTssIst(1, j) ||
                x86_64::getTssIst(2, i) == x86_64::getTssIst(2, j) ||
                x86_64::getTssIst(3, i) == x86_64::getTssIst(3, j)) {
                return fail_step("boot_ipi", 6);
            }
        }
    }

    if (online_cnt <= 1) {
        return true;
    }

    // First send a sync IPI while APs are asleep in hlt.
    const std::uint64_t ap_mask = online & ~1ULL;
    send_tlb_flush_all(ap_mask);

    IpiStressCtx ctx{};
    ctx.online_mask = online;
    ctx.barrier.init(online_cnt);
    run_on_all_online_cpus(&ipi_stress_worker, &ctx);

    if (ctx.failed.load(std::impl::memory_order::acquire) != 0) return fail_step("boot_ipi", 7);
    if (ctx.seen_mask.load(std::impl::memory_order::acquire) != static_cast<std::uint32_t>(online)) {
        return fail_step("boot_ipi", 8);
    }
    return true;
}

// =============================================================================
// Suite 2: Parallel CNode / CapSlot contention (Copy / Derive / Delete / Revoke)
// =============================================================================
struct CNodeStressCtx {
    SmpBarrier                 barrier{};
    CNode*                     cnode{nullptr};
    CapSlot*                   src_slot{nullptr};
    std::atomic<std::uint32_t> failed{0};
};

void cnode_stress_worker(std::uint32_t cpu_id, void* raw_ctx) noexcept {
    auto* ctx = static_cast<CNodeStressCtx*>(raw_ctx);
    CNode* cn = ctx->cnode;
    CapSlot* src = ctx->src_slot;
    ctx->barrier.wait();

    constexpr std::uint32_t kIters = 80;
    const std::size_t own_base = 32 + static_cast<std::size_t>(cpu_id) * 8;
    for (std::uint32_t i = 0; i < kIters; ++i) {
        // Part A: distinct per-CPU slots deriving from the same shared source cap
        CapSlot* s_own_a = cn->getSlot(own_base);
        CapSlot* s_own_b = cn->getSlot(own_base + 1);
        {
            auto g = lock_set_ordered("smp_cn_own", src->slot_lock(), s_own_a->slot_lock(), s_own_b->slot_lock());
            if (!src->is_null() && src->cdt().is_linked() && s_own_a->is_null()) {
                SpinlockGuard g_cdt(cdt_lock_for_slot(*src), "smp_cn_own_cdt");
                if (!src->is_null() && src->cdt().is_linked()) {
                    if (auto d = src->derive(CapRights::ALL)) {
                        *s_own_a = std::move(*d);
                    }
                }
            }
            if (!s_own_a->is_null() && s_own_a->cdt().is_linked() && s_own_b->is_null()) {
                SpinlockGuard g_cdt(cdt_lock_for_slot(*s_own_a), "smp_cn_own_cdt2");
                if (!s_own_a->is_null() && s_own_a->cdt().is_linked()) {
                    if (auto d = s_own_a->derive(CapRights::ALL)) {
                        *s_own_b = std::move(*d);
                    }
                }
            }
        }
        if ((i & 3U) == 0) {
            revoke_shared_slot_locked(s_own_a);
        }
        delete_shared_slot_locked(s_own_b);
        delete_shared_slot_locked(s_own_a);

        // Part B: heavily contended shared slots [1..12]
        const std::size_t shared_idx = 1 + ((i + cpu_id * 3U) % 12U);
        CapSlot* s_shared = cn->getSlot(shared_idx);
        const std::uint32_t op = (i + cpu_id) % 4U;
        if (op == 0) {
            auto g = lock_set_ordered("smp_cn_sh_copy", src->slot_lock(), s_shared->slot_lock());
            if (s_shared->is_null() && !src->is_null() && src->cdt().is_linked()) {
                SpinlockGuard g_cdt(cdt_lock_for_slot(*src), "smp_cn_sh_cdt");
                if (s_shared->is_null() && !src->is_null() && src->cdt().is_linked()) {
                    if (auto d = src->derive(CapRights::ALL)) {
                        *s_shared = std::move(*d);
                    }
                }
            }
        } else if (op == 1) {
            CapSlot* s_child = cn->getSlot(16 + ((i + cpu_id) % 12U));
            auto g = lock_set_ordered("smp_cn_sh_der", s_shared->slot_lock(), s_child->slot_lock());
            if (s_child->is_null() && !s_shared->is_null() && s_shared->cdt().is_linked()) {
                SpinlockGuard g_cdt(cdt_lock_for_slot(*s_shared), "smp_cn_sh_der_cdt");
                if (s_child->is_null() && !s_shared->is_null() && s_shared->cdt().is_linked()) {
                    if (auto d = s_shared->derive(CapRights::ALL)) {
                        *s_child = std::move(*d);
                    }
                }
            }
        } else if (op == 2) {
            revoke_shared_slot_locked(s_shared);
        } else {
            delete_shared_slot_locked(s_shared);
        }
    }

    ctx->barrier.wait();
    ASSERT_NO_LOCKS_HELD();
}

bool test_smp_cnode_contention(RamObject& boot_ram) noexcept {
    RefPtr<RamObject> ram = boot_ram.slice(16);
    if (!ram) return fail_step("cnode", 1);
    RefPtr<CNode> cn = ram->retype_cnode(7); // 128 slots
    RefPtr<Endpoint> ep = ram->retype_endpoint();
    if (!cn || !ep) return fail_step("cnode", 2);

    const std::uint32_t base_ep_refs = ep->get_ref_count();
    *cn->getSlot(0) = CapSlot::create<RecvEndpointData>(ep->cdt_root_ptr(), CapRights::ALL, ep);

    CNodeStressCtx ctx{};
    ctx.barrier.init(count_online_cpus(online_cpu_mask()));
    ctx.cnode = cn.get();
    ctx.src_slot = cn->getSlot(0);
    run_on_all_online_cpus(&cnode_stress_worker, &ctx);

    if (ctx.failed.load(std::impl::memory_order::acquire) != 0) return fail_step("cnode", 3);

    cn->getSlot(0)->revoke_children();
    for (std::size_t i = 1; i < 128; ++i) {
        cn->getSlot(i)->reset();
    }
    cn->getSlot(0)->reset();

    if (ep->get_ref_count() != base_ep_refs) return fail_step("cnode", 4);
    ep.reset();
    cn.reset();
    if (ram->reset() != 0) return fail_step("cnode", 5);
    ram.reset();
    return true;
}

// =============================================================================
// Suite 3: Parallel IPC / Notification / CancelIPC 2-phase relock stress
// =============================================================================
struct IpcStressCtx {
    static constexpr std::size_t kThreads = 4;

    SmpBarrier                 barrier{};
    Endpoint*                  ep{nullptr};
    Notification*              child_notif{nullptr};
    Notification*              parent_notif{nullptr};
    Thread*                    threads[kThreads]{};
    SchedNode*                 scheds[kThreads]{};
    std::atomic<std::uint32_t> failed{0};
};

void ipc_stress_worker(std::uint32_t cpu_id, void* raw_ctx) noexcept {
    auto* ctx = static_cast<IpcStressCtx*>(raw_ctx);
    ctx->barrier.wait();

    constexpr std::uint32_t kIters = 60;
    for (std::uint32_t i = 0; i < kIters; ++i) {
        const std::size_t tidx = (cpu_id + i) % IpcStressCtx::kThreads;
        Thread* t = ctx->threads[tidx];
        const std::uint32_t action = (i + cpu_id * 2U) % 5U;

        if (action == 0) {
            DeferredSignalList deferred{};
            {
                SpinlockGuard g_ep(ctx->ep->state_lock());
                SpinlockGuard g_t(t->state_lock());
                if (t->state == ThreadState::Runnable) {
                    t->state = ThreadState::BlockedOnCall;
                    t->blocking_ep = ctx->ep;
                    ctx->ep->add_send_waiter_locked(t);
                    ctx->ep->collect_bound_notif_locked(deferred);
                }
            }
            deferred.flush();
        } else if (action == 1) {
            Thread* w = ctx->ep->pop_send_waiter();
            if (w) {
                SpinlockGuard g_t(w->state_lock());
                if (w->state == ThreadState::BlockedOnCall && w->blocking_ep == nullptr) {
                    unblock_thread_raw(w);
                }
            }
            DeferredSignalList deferred{};
            {
                SpinlockGuard g_ep(ctx->ep->state_lock());
                SpinlockGuard g_t(t->state_lock());
                if (t->state == ThreadState::Runnable) {
                    t->state = ThreadState::BlockedOnRecv;
                    t->blocking_ep = ctx->ep;
                    ctx->ep->add_recv_waiter_locked(t);
                    ctx->ep->collect_bound_notif_locked(deferred);
                }
            }
            deferred.flush();
        } else if (action == 2) {
            if (Thread* r = ctx->ep->pop_recv_waiter()) {
                SpinlockGuard g_t(r->state_lock());
                if (r->state == ThreadState::BlockedOnRecv && r->blocking_ep == nullptr) {
                    unblock_thread_raw(r);
                }
            }
            ctx->child_notif->signal(1ULL << (i & 63U), 0ULL);
            (void)ctx->parent_notif->poll();
        } else if (action == 3) {
            SpinlockGuard g_n(ctx->child_notif->state_lock());
            SpinlockGuard g_t(t->state_lock());
            if (t->state == ThreadState::Runnable) {
                t->state = ThreadState::BlockedOnNotif;
                t->blocking_notif = ctx->child_notif;
                ctx->child_notif->add_waiter_locked(t);
            }
        } else {
            (void)t->cancel_ipc();
        }
    }

    ctx->barrier.wait();
    ASSERT_NO_LOCKS_HELD();
}

bool test_smp_ipc_notif_cancel_stress(RamObject& boot_ram) noexcept {
    RefPtr<RamObject> ram = boot_ram.slice(24);
    if (!ram) return fail_step("ipc", 1);

    RefPtr<Endpoint> ep = ram->retype_endpoint();
    RefPtr<Notification> child_n = ram->retype_notification();
    RefPtr<Notification> parent_n = ram->retype_notification();
    if (!ep || !child_n || !parent_n) return fail_step("ipc", 2);

    CapSlot child_send = CapSlot::create<SendNotificationData>(child_n->cdt_root_ptr(), CapRights::ALL, child_n, 0ULL, 0ULL);
    CapSlot parent_send = CapSlot::create<SendNotificationData>(parent_n->cdt_root_ptr(), CapRights::ALL, parent_n, 0ULL, 0ULL);
    if (!ep->bind_notification(&child_send, NotifMask{0x1ULL, 0ULL})) return fail_step("ipc", 3);
    if (child_n->bind_parent(&parent_send, NotifMask{0x2ULL, 0ULL}) != 0) return fail_step("ipc", 4);

    IpcStressCtx ctx{};
    ctx.barrier.init(count_online_cpus(online_cpu_mask()));
    ctx.ep = ep.get();
    ctx.child_notif = child_n.get();
    ctx.parent_notif = parent_n.get();

    RefPtr<Thread> thread_refs[IpcStressCtx::kThreads]{};
    RefPtr<SchedNode> sched_refs[IpcStressCtx::kThreads]{};
    CapSlot t_caps[IpcStressCtx::kThreads]{};
    CapSlot s_caps[IpcStressCtx::kThreads]{};

    for (std::size_t i = 0; i < IpcStressCtx::kThreads; ++i) {
        thread_refs[i] = ram->retype_tcb();
        sched_refs[i] = ram->retype_sched_node();
        if (!thread_refs[i] || !sched_refs[i]) return fail_step("ipc", 5);
        t_caps[i] = CapSlot::create<TcbData>(thread_refs[i]->cdt_root_ptr(), CapRights::ALL, thread_refs[i]);
        s_caps[i] = CapSlot::create<SchedNodeData>(sched_refs[i]->cdt_root_ptr(), CapRights::ALL, sched_refs[i]);
        auto t_ref = CapSlotRefOf<TcbData>::try_from(t_caps[i]);
        auto s_ref = CapSlotRefOf<SchedNodeData>::try_from(s_caps[i]);
        if (!t_ref || !s_ref) return fail_step("ipc", 6);
        thread_refs[i]->own_sched = sched_refs[i].get();
        thread_refs[i]->own_sched_cslot = SchedNodeData::create_bound_own_sched(*s_ref, thread_refs[i].get());
        sched_refs[i]->tcb_cslot = TcbData::create_bound_sched_tcb(*t_ref, sched_refs[i].get());
        ctx.threads[i] = thread_refs[i].get();
        ctx.scheds[i] = sched_refs[i].get();
    }

    run_on_all_online_cpus(&ipc_stress_worker, &ctx);

    // Drain any remaining waiters cleanly
    for (std::size_t i = 0; i < IpcStressCtx::kThreads; ++i) {
        (void)thread_refs[i]->cancel_ipc();
    }
    while (Thread* w = ep->pop_send_waiter()) {
        SpinlockGuard g(w->state_lock());
        unblock_thread_raw(w);
    }
    while (Thread* r = ep->pop_recv_waiter()) {
        SpinlockGuard g(r->state_lock());
        unblock_thread_raw(r);
    }
    while (Thread* nw = child_n->pop_waiter()) {
        SpinlockGuard g(nw->state_lock());
        unblock_thread_raw(nw);
    }
    for (std::size_t i = 0; i < IpcStressCtx::kThreads; ++i) {
        thread_refs[i]->detach_own_sched_binding();
        s_caps[i].reset();
        t_caps[i].reset();
        sched_refs[i].reset();
        thread_refs[i].reset();
    }
    ep->unbind_notification();
    (void)child_n->unbind_parent();
    parent_send.reset();
    child_send.reset();
    parent_n.reset();
    child_n.reset();
    ep.reset();
    if (ram->reset() != 0) return fail_step("ipc", 7);
    ram.reset();
    return true;
}

// =============================================================================
// Suite 4: Parallel SchedNode Switch / Unwind & exec_lock Rank 0 Dekker stress
// =============================================================================
struct SchedStressCtx {
    SmpBarrier                 barrier{};
    std::uint32_t              online_count{1};
    std::uint64_t              exec_shared_counter[oz::x86_64::MAX_CPUS]{};
    SchedNode*                 nodes[4]{};
    CapSlot*                   node_caps[4]{};
    Thread*                    tcb{nullptr};
    std::atomic<std::uint32_t> failed{0};
};

void sched_stress_worker(std::uint32_t cpu_id, void* raw_ctx) noexcept {
    auto* ctx = static_cast<SchedStressCtx*>(raw_ctx);
    CpuLocal& self = get_cpu_local();
    ctx->barrier.wait();

    // Part A: exec_lock Rank 0 + stop_requested / in_user_or_idle stress
    constexpr std::uint32_t kExecIters = 40;
    for (std::uint32_t i = 0; i < kExecIters; ++i) {
        const std::uint32_t peer_a = (cpu_id + 1U) % ctx->online_count;
        const std::uint32_t peer_b = (cpu_id + ctx->online_count - 1U) % ctx->online_count;
        if ((i & 1U) == 0) {
            RemoteCpuStopGuard g(peer_a);
            if (!g.is_holding()) {
                ctx->failed.store(1, std::impl::memory_order::relaxed);
            }
            const std::uint64_t before = ctx->exec_shared_counter[peer_a];
            __asm__ volatile("pause");
            if (ctx->exec_shared_counter[peer_a] != before) {
                ctx->failed.store(2, std::impl::memory_order::relaxed);
            }
            ctx->exec_shared_counter[peer_a] = before + 1;
        } else {
            // Deliberately pass unsorted pair (peer_b, peer_a) to verify ascending acquisition
            RemoteCpuStopPair pair(peer_b, peer_a);
            ctx->exec_shared_counter[peer_a] += 1;
            ctx->exec_shared_counter[peer_b] += 1;
            // Read/write TCB trap frame under Rank 0 stop guard
            SpinlockGuard g_t(ctx->tcb->state_lock());
            ctx->tcb->trap_frame.rax = (static_cast<std::uint64_t>(cpu_id) << 32) | i;
        }

        // Simulate dispatch_to_user's Dekker handshake with stop_requested
        if (self.stop_requested.load(std::impl::memory_order::acquire) == 0) {
            self.exec_lock.lock(static_cast<std::uint8_t>(cpu_id));
            self.in_user_or_idle.store(1, std::impl::memory_order::seq_cst);
            if (self.stop_requested.load(std::impl::memory_order::seq_cst) == 0) {
                ctx->exec_shared_counter[cpu_id] += 1;
            }
            self.in_user_or_idle.store(0, std::impl::memory_order::relaxed);
            self.exec_lock.unlock();
        }
    }

    ctx->barrier.wait();

    // Part B: Concurrent SchedNode prelink Switch / detach / unwind on shared nodes
    constexpr std::uint32_t kSchedIters = 50;
    for (std::uint32_t i = 0; i < kSchedIters; ++i) {
        const std::size_t a_idx = (cpu_id + i) % 2U;
        const std::size_t b_idx = 2U + ((cpu_id + i) % 2U);
        SchedNode* a = ctx->nodes[a_idx];
        SchedNode* b = ctx->nodes[b_idx];

        if ((i & 1U) == 0) {
            DetachedCapSlot rollback{};
            DeferredSignalList deferred{};
            bool attached = false;
            {
                auto g_n = lock_two_ordered(a->state_lock(), b->state_lock());
                if (a->get_callee() == nullptr && a->callee_cslot.is_null() &&
                    b->get_caller() == nullptr && b->caller_cslot.is_null() &&
                    a->get_state() == SchedNodeState::WAIT_START &&
                    b->get_state() == SchedNodeState::WAIT_START) {
                    auto a_ref = CapSlotRefOf<SchedNodeData>::try_from(*ctx->node_caps[a_idx]);
                    auto b_ref = CapSlotRefOf<SchedNodeData>::try_from(*ctx->node_caps[b_idx]);
                    if (a_ref && b_ref) {
                        {
                            SpinlockGuard g_cdt(b->cdt_lock(), "smp_sched_b_cdt");
                            a->callee_cslot = SchedNodeData::create_bound_callee_sched(*b_ref, a);
                        }
                        {
                            SpinlockGuard g_cdt(a->cdt_lock(), "smp_sched_a_cdt");
                            b->caller_cslot = SchedNodeData::create_bound_caller_sched(*a_ref, b);
                        }
                        if (!a->callee_cslot.is_null() && !b->caller_cslot.is_null()) {
                            b->set_remaining_time(1000);
                            attached = true;
                        } else {
                            if (!a->callee_cslot.is_null()) {
                                SpinlockGuard g_cdt(b->cdt_lock(), "smp_sched_rb_cdt");
                                a->callee_cslot.detach_into(rollback);
                            }
                        }
                    }
                }
            }
            if (attached) {
                a->attach_prelinked_callee(b, &deferred);
            }
            rollback.reset();
            deferred.flush();
        } else {
            a->detach_callee_link();
        }
        (void)find_active_cpu_for_sched(a);
        (void)find_active_cpu_for_tcb(ctx->tcb);
    }

    ctx->barrier.wait();
    ASSERT_NO_LOCKS_HELD();
}

bool test_smp_sched_exec_lock_stress(RamObject& boot_ram) noexcept {
    RefPtr<RamObject> ram = boot_ram.slice(16);
    if (!ram) return fail_step("sched", 1);

    RefPtr<SchedNode> nodes[4]{};
    CapSlot caps[4]{};
    for (std::size_t i = 0; i < 4; ++i) {
        nodes[i] = ram->retype_sched_node();
        if (!nodes[i]) return fail_step("sched", 2);
        caps[i] = CapSlot::create<SchedNodeData>(nodes[i]->cdt_root_ptr(), CapRights::ALL, nodes[i]);
    }
    RefPtr<Thread> tcb = ram->retype_tcb();
    if (!tcb) return fail_step("sched", 3);

    SchedStressCtx ctx{};
    ctx.online_count = count_online_cpus(online_cpu_mask());
    ctx.barrier.init(ctx.online_count);
    for (std::size_t i = 0; i < 4; ++i) {
        ctx.nodes[i] = nodes[i].get();
        ctx.node_caps[i] = &caps[i];
    }
    ctx.tcb = tcb.get();

    run_on_all_online_cpus(&sched_stress_worker, &ctx);

    if (ctx.failed.load(std::impl::memory_order::acquire) != 0) return fail_step("sched", 4);

    for (std::size_t i = 0; i < 2; ++i) {
        nodes[i]->detach_callee_link();
    }
    for (std::size_t i = 0; i < 4; ++i) {
        caps[i].reset();
        nodes[i].reset();
    }
    tcb.reset();
    if (ram->reset() != 0) return fail_step("sched", 5);
    ram.reset();
    return true;
}

// =============================================================================
// Suite 5: Parallel PageTable Map / Unmap / Revoke + real hardware TLB Shootdown
// =============================================================================
struct TlbProbeCtx {
    SmpBarrier                 barrier{};
    PageTableObject*           l4_a{nullptr};
    PageTableObject*           l4_b{nullptr};
    PageTableObject*           l1_a{nullptr};
    CapSlot*                   frame_slot{nullptr};
    std::uintptr_t             va{0};
    std::uint64_t              expected_magic{0};
    std::uint32_t              online_count{1};
    std::atomic<std::uint32_t> failed{0};
};

void tlb_fastpath_probe_worker(std::uint32_t cpu_id, void* raw_ctx) noexcept {
    auto* ctx = static_cast<TlbProbeCtx*>(raw_ctx);
    CpuLocal& self = get_cpu_local();

    if (cpu_id != 0) {
        switch_active_vspace(self, ctx->l4_a);
        std::uint64_t v = 0;
        if (!probe_user_va_read(ctx->va, v) || v != ctx->expected_magic) {
            ctx->failed.store(10, std::impl::memory_order::relaxed);
        }
    }
    ctx->barrier.wait();

    if (cpu_id == 0) {
        if (ctx->l1_a->unmap_entry(4) != 0) {
            ctx->failed.store(11, std::impl::memory_order::relaxed);
        }
    }
    ctx->barrier.wait();

    if (cpu_id != 0) {
        std::uint64_t v = 0;
        if (probe_user_va_read(ctx->va, v)) {
            ctx->failed.store(12, std::impl::memory_order::relaxed);
        }
        switch_to_kernel_vspace();
    }
    ctx->barrier.wait();
    ASSERT_NO_LOCKS_HELD();
}

void tlb_dag_probe_worker(std::uint32_t cpu_id, void* raw_ctx) noexcept {
    auto* ctx = static_cast<TlbProbeCtx*>(raw_ctx);
    CpuLocal& self = get_cpu_local();

    if (cpu_id != 0) {
        PageTableObject* my_l4 = ((cpu_id & 1U) == 1U) ? ctx->l4_a : ctx->l4_b;
        switch_active_vspace(self, my_l4);
        std::uint64_t v = 0;
        if (!probe_user_va_read(ctx->va, v) || v != ctx->expected_magic) {
            ctx->failed.store(20, std::impl::memory_order::relaxed);
        }
    }
    ctx->barrier.wait();

    if (cpu_id == 0) {
        if (ctx->l1_a->unmap_entry(4) != 0) {
            ctx->failed.store(21, std::impl::memory_order::relaxed);
        }
    }
    ctx->barrier.wait();

    if (cpu_id != 0) {
        std::uint64_t v = 0;
        if (probe_user_va_read(ctx->va, v)) {
            ctx->failed.store(22, std::impl::memory_order::relaxed);
        }
        switch_to_kernel_vspace();
    }
    ctx->barrier.wait();
    ASSERT_NO_LOCKS_HELD();
}

void tlb_mutual_unmap_worker(std::uint32_t cpu_id, void* raw_ctx) noexcept {
    auto* ctx = static_cast<TlbProbeCtx*>(raw_ctx);
    CpuLocal& self = get_cpu_local();
    PageTableObject* my_l4 = ((cpu_id & 1U) == 0U) ? ctx->l4_a : ctx->l4_b;
    switch_active_vspace(self, my_l4);
    ctx->barrier.wait();

    constexpr std::uint32_t kIters = 32;
    const std::size_t idx = 8 + static_cast<std::size_t>(cpu_id) * 2;
    for (std::uint32_t i = 0; i < kIters; ++i) {
        (void)ctx->l1_a->map_frame(idx, ctx->frame_slot, 0, MapFrameFlags::WRITABLE);
        (void)ctx->l1_a->unmap_entry(idx);
        if (cpu_id == 0 && (i % 8U) == 0) {
            revoke_shared_slot_locked(ctx->frame_slot);
        }
    }

    ctx->barrier.wait();
    switch_to_kernel_vspace();
    ASSERT_NO_LOCKS_HELD();
}

bool test_smp_pagetable_tlb_shootdown(RamObject& boot_ram) noexcept {
    RefPtr<RamObject> pt_ram = boot_ram.slice(64);
    if (!pt_ram) return fail_step("tlb", 1);

    RefPtr<PageTableObject> l4_a = pt_ram->retype_pagetable(4);
    RefPtr<PageTableObject> l4_b = pt_ram->retype_pagetable(4);
    RefPtr<PageTableObject> l3_a = pt_ram->retype_pagetable(3);
    RefPtr<PageTableObject> l3_b = pt_ram->retype_pagetable(3);
    RefPtr<PageTableObject> l2_a = pt_ram->retype_pagetable(2);
    RefPtr<PageTableObject> l2_b = pt_ram->retype_pagetable(2);
    RefPtr<PageTableObject> l1_a = pt_ram->retype_pagetable(1);
    PhysFrame data_phys{};
    auto* data_virt = static_cast<std::uint64_t*>(pt_ram->alloc_back_pages(1, data_phys, true));
    if (!l4_a || !l4_b || !l3_a || !l3_b || !l2_a || !l2_b || !l1_a || !data_virt) {
        return fail_step("tlb", 2);
    }

    constexpr std::uint64_t kMagic = 0xCAFE'BABE'0142'5A5AULL;
    *data_virt = kMagic;

    CapSlot c_l4_a = CapSlot::create<PageTableData>(l4_a->cdt_root_ptr(), CapType::VSpace, CapRights::ALL, l4_a);
    CapSlot c_l4_b = CapSlot::create<PageTableData>(l4_b->cdt_root_ptr(), CapType::VSpace, CapRights::ALL, l4_b);
    CapSlot c_l3_a = CapSlot::create<PageTableData>(l3_a->cdt_root_ptr(), CapType::PageTable, CapRights::ALL, l3_a);
    CapSlot c_l3_b = CapSlot::create<PageTableData>(l3_b->cdt_root_ptr(), CapType::PageTable, CapRights::ALL, l3_b);
    CapSlot c_l2_a = CapSlot::create<PageTableData>(l2_a->cdt_root_ptr(), CapType::PageTable, CapRights::ALL, l2_a);
    CapSlot c_l2_b = CapSlot::create<PageTableData>(l2_b->cdt_root_ptr(), CapType::PageTable, CapRights::ALL, l2_b);
    CapSlot c_l1_a = CapSlot::create<PageTableData>(l1_a->cdt_root_ptr(), CapType::PageTable, CapRights::ALL, l1_a);
    CapSlot c_frame = CapSlot::create<FrameData>(
        pt_ram->children_root_ptr(), CapRights::ALL, data_phys.raw(), 1u, 0u,
        RefPtr<PciDeviceEntry>{}, pt_ram);

    constexpr std::uintptr_t kVa =
        (std::uintptr_t{1} << 39) | (std::uintptr_t{2} << 30) |
        (std::uintptr_t{3} << 21) | (std::uintptr_t{4} << 12);

    // 5a. Single-parent fast path shootdown + hardware #PF probe on APs
    if (l4_a->map_child_table(1, &c_l3_a) != 0 ||
        l3_a->map_child_table(2, &c_l2_a) != 0 ||
        l2_a->map_child_table(3, &c_l1_a) != 0 ||
        l1_a->map_frame(4, &c_frame, 0, MapFrameFlags::WRITABLE) != 0) {
        return fail_step("tlb", 3);
    }

    const std::uint32_t online_cnt = count_online_cpus(online_cpu_mask());
    TlbProbeCtx ctx{};
    ctx.l4_a = l4_a.get();
    ctx.l4_b = l4_b.get();
    ctx.l1_a = l1_a.get();
    ctx.frame_slot = &c_frame;
    ctx.va = kVa;
    ctx.expected_magic = kMagic;
    ctx.online_count = online_cnt;

    if (online_cnt > 1) {
        ctx.barrier.init(online_cnt);
        run_on_all_online_cpus(&tlb_fastpath_probe_worker, &ctx);
        if (ctx.failed.load(std::impl::memory_order::acquire) != 0) return fail_step("tlb", 4);
    } else {
        (void)l1_a->unmap_entry(4);
    }

    // 5b. DAG shared table shootdown across l4_a and l4_b + hardware #PF probe
    if (l4_b->map_child_table(1, &c_l3_b) != 0 ||
        l3_b->map_child_table(2, &c_l2_b) != 0 ||
        l2_b->map_child_table(3, &c_l1_a) != 0 ||
        l1_a->map_frame(4, &c_frame, 0, MapFrameFlags::WRITABLE) != 0) {
        return fail_step("tlb", 5);
    }
    if (online_cnt > 1) {
        ctx.barrier.init(online_cnt);
        run_on_all_online_cpus(&tlb_dag_probe_worker, &ctx);
        if (ctx.failed.load(std::impl::memory_order::acquire) != 0) return fail_step("tlb", 6);
    } else {
        (void)l1_a->unmap_entry(4);
    }

    // 5c. Concurrent mutual Map / Unmap / Revoke across all active CPUs (deadlock freedom)
    ctx.barrier.init(online_cnt);
    run_on_all_online_cpus(&tlb_mutual_unmap_worker, &ctx);
    if (ctx.failed.load(std::impl::memory_order::acquire) != 0) return fail_step("tlb", 7);

    if (l4_a->active_cpus() != 0 || l4_b->active_cpus() != 0) return fail_step("tlb", 8);
    if (inflight_frame_shootdown_count() != 0) return fail_step("tlb", 9);

    c_frame.reset();
    c_l1_a.reset();
    c_l2_b.reset();
    c_l2_a.reset();
    c_l3_b.reset();
    c_l3_a.reset();
    c_l4_b.reset();
    c_l4_a.reset();
    l1_a.reset();
    l2_b.reset();
    l2_a.reset();
    l3_b.reset();
    l3_a.reset();
    l4_b.reset();
    l4_a.reset();
    if (pt_ram->reset() != 0) return fail_step("tlb", 10);
    pt_ram.reset();
    return true;
}

// =============================================================================
// Suite 6: Parallel & nested RamObject::reset() stress + shootdown barrier
// =============================================================================
std::optional<PinnedCap> try_pin_slot(CapSlot* slot) noexcept {
    if (!slot) return std::nullopt;
    SpinlockGuard g(slot->slot_lock(), "smp_ram_pin_slot");
    return PinnedCap::try_from(*slot);
}

struct RamReset6aCtx {
    SmpBarrier                 barrier{};
    RamObject*                 r1{nullptr};
    CNode*                     cn{nullptr};
    std::atomic<std::uint32_t> failed{0};
};

void ram_reset_6a_worker(std::uint32_t cpu_id, void* raw_ctx) noexcept {
    auto* ctx = static_cast<RamReset6aCtx*>(raw_ctx);
    ctx->barrier.wait();

    if (cpu_id == 0) {
        (void)ctx->r1->reset();
    } else if (cpu_id == 1) {
        for (std::uint32_t i = 0; i < 8; ++i) {
            auto pin = try_pin_slot(ctx->cn->getSlot(i % 4));
            if (pin) {
                if (const auto* n = pin->as<SendNotificationData>(); n && n->notification) {
                    n->notification->signal(1ULL << (i & 7U), 0ULL);
                } else if (const auto* ep = pin->as<RecvEndpointData>(); ep && ep->endpoint) {
                    (void)ep->endpoint->has_send_waiters();
                }
                pin->reset();
            }
        }
    } else if (cpu_id == 2) {
        for (std::uint32_t i = 0; i < 4; ++i) {
            CapSlot* src = ctx->cn->getSlot(i);
            CapSlot* dst = ctx->cn->getSlot(8 + i);
            {
                auto g = lock_set_ordered("smp_6a_copy", src->slot_lock(), dst->slot_lock());
                if (dst->is_null() && !src->is_null() && src->cdt().is_linked()) {
                    SpinlockGuard g_cdt(cdt_lock_for_slot(*src), "smp_6a_copy_cdt");
                    if (dst->is_null() && !src->is_null() && src->cdt().is_linked()) {
                        if (auto d = src->derive(CapRights::ALL)) {
                            *dst = std::move(*d);
                        }
                    }
                }
            }
            revoke_shared_slot_locked(src);
            delete_shared_slot_locked(dst);
            delete_shared_slot_locked(src);
        }
    } else {
        for (std::uint32_t i = 0; i < 4; ++i) {
            RefPtr<Endpoint> ep = ctx->r1->retype_endpoint();
            ep.reset();
            if ((i & 1U) == 0) {
                const int rc = ctx->r1->reset();
                if (rc != 0 && rc != SYS_ERR_BUSY) {
                    ctx->failed.store(1, std::impl::memory_order::relaxed);
                }
            }
        }
    }

    ctx->barrier.wait();
    ASSERT_NO_LOCKS_HELD();
}

struct RamReset6bCtx {
    SmpBarrier                 barrier{};
    RamObject*                 r1{nullptr};
    CNode*                     cn{nullptr};
    PageTableObject*           l4{nullptr};
    PageTableObject*           l1{nullptr};
    std::atomic<std::uint32_t> failed{0};
};

void ram_reset_6b_worker(std::uint32_t cpu_id, void* raw_ctx) noexcept {
    auto* ctx = static_cast<RamReset6bCtx*>(raw_ctx);
    CpuLocal& self = get_cpu_local();
    if (cpu_id == 3) {
        switch_active_vspace(self, ctx->l4);
    }
    ctx->barrier.wait();

    if (cpu_id == 0) {
        (void)ctx->r1->reset();
    } else if (cpu_id == 1) {
        (void)ctx->l1->unmap_entry(0);
    } else if (cpu_id == 2) {
        delete_shared_slot_locked(ctx->cn->getSlot(0));
    } else {
        for (std::uint32_t i = 0; i < 64; ++i) {
            poll_remote_ipis();
            __asm__ volatile("pause");
        }
    }

    ctx->barrier.wait();
    if (cpu_id == 3) {
        switch_to_kernel_vspace();
    }
    ASSERT_NO_LOCKS_HELD();
}

struct RamReset6cCtx {
    SmpBarrier                 barrier{};
    RamObject*                 r1{nullptr};
    CNode*                     cn{nullptr};
    std::atomic<std::uint32_t> failed{0};
};

void ram_reset_6c_worker(std::uint32_t cpu_id, void* raw_ctx) noexcept {
    auto* ctx = static_cast<RamReset6cCtx*>(raw_ctx);
    ctx->barrier.wait();

    if (cpu_id == 0) {
        (void)ctx->r1->reset();
    } else if (cpu_id == 1) {
        auto pin = try_pin_slot(ctx->cn->getSlot(2));
        if (pin) {
            if (const auto* r = pin->as<RamData>(); r && r->ram) {
                const int rc = r->ram->reset();
                if (rc != 0 && rc != SYS_ERR_BUSY) {
                    ctx->failed.store(1, std::impl::memory_order::relaxed);
                }
            }
            pin->reset();
        }
    } else if (cpu_id == 2) {
        auto pin = try_pin_slot(ctx->cn->getSlot(3));
        if (pin) {
            if (const auto* r = pin->as<RamData>(); r && r->ram) {
                const int rc = r->ram->reset();
                if (rc != 0 && rc != SYS_ERR_BUSY) {
                    ctx->failed.store(2, std::impl::memory_order::relaxed);
                }
            }
            pin->reset();
        }
    } else {
        for (std::uint32_t i = 0; i < 3; ++i) {
            auto pin = try_pin_slot(ctx->cn->getSlot(i));
            if (pin) {
                if (const auto* ep = pin->as<RecvEndpointData>(); ep && ep->endpoint) {
                    (void)ep->endpoint->has_recv_waiters();
                } else if (const auto* r = pin->as<RamData>(); r && r->ram) {
                    RefPtr<Endpoint> child_ep = r->ram->retype_endpoint();
                    child_ep.reset();
                }
                pin->reset();
            }
            delete_shared_slot_locked(ctx->cn->getSlot(i));
        }
    }

    ctx->barrier.wait();
    ASSERT_NO_LOCKS_HELD();
}

bool test_smp_ram_reset_stress(RamObject& boot_ram) noexcept {
    RefPtr<RamObject> ctrl_ram = boot_ram.slice(24);
    RefPtr<RamObject> r1 = boot_ram.slice(64);
    if (!ctrl_ram || !r1) return fail_step("ram_reset", 1);

    RefPtr<CNode> cn = ctrl_ram->retype_cnode(5); // 32 slots
    RefPtr<PageTableObject> l4 = ctrl_ram->retype_pagetable(4);
    RefPtr<PageTableObject> l3 = ctrl_ram->retype_pagetable(3);
    RefPtr<PageTableObject> l2 = ctrl_ram->retype_pagetable(2);
    RefPtr<PageTableObject> l1 = ctrl_ram->retype_pagetable(1);
    if (!cn || !l4 || !l3 || !l2 || !l1) return fail_step("ram_reset", 2);

    CapSlot c_l3 = CapSlot::create<PageTableData>(l3->cdt_root_ptr(), CapType::PageTable, CapRights::ALL, l3);
    CapSlot c_l2 = CapSlot::create<PageTableData>(l2->cdt_root_ptr(), CapType::PageTable, CapRights::ALL, l2);
    CapSlot c_l1 = CapSlot::create<PageTableData>(l1->cdt_root_ptr(), CapType::PageTable, CapRights::ALL, l1);
    if (l4->map_child_table(0, &c_l3) != 0 ||
        l3->map_child_table(0, &c_l2) != 0 ||
        l2->map_child_table(0, &c_l1) != 0) {
        return fail_step("ram_reset", 3);
    }

    const std::uint32_t online_cnt = count_online_cpus(online_cpu_mask());

    // Part 6a: reset() vs child operations, Delete, retype_*, and concurrent reset()
    for (std::uint32_t round = 0; round < 12; ++round) {
        for (std::size_t i = 0; i < 2; ++i) {
            RefPtr<Endpoint> ep = r1->retype_endpoint();
            if (!ep) return fail_step("ram_reset", 10);
            *cn->getSlot(i) = CapSlot::create<RecvEndpointData>(ep->cdt_root_ptr(), CapRights::ALL, std::move(ep));
        }
        for (std::size_t i = 2; i < 4; ++i) {
            RefPtr<Notification> n = r1->retype_notification();
            if (!n) return fail_step("ram_reset", 11);
            *cn->getSlot(i) = CapSlot::create<SendNotificationData>(n->cdt_root_ptr(), CapRights::ALL, std::move(n), 0ULL, 0ULL);
        }

        RamReset6aCtx ctx{};
        ctx.barrier.init(online_cnt);
        ctx.r1 = r1.get();
        ctx.cn = cn.get();
        run_on_all_online_cpus(&ram_reset_6a_worker, &ctx);
        if (ctx.failed.load(std::impl::memory_order::acquire) != 0) return fail_step("ram_reset", 12);

        for (std::size_t i = 0; i < 16; ++i) {
            cn->getSlot(i)->reset();
        }
        if (r1->reset() != 0) return fail_step("ram_reset", 13);
        if (r1->live_child_count() != 0) return fail_step("ram_reset", 14);
    }

    // Part 6b: reset() during active Frame Unmap Tx 2 TLB shootdown barrier
    for (std::uint32_t round = 0; round < 10; ++round) {
        PhysFrame fphys{};
        void* fv = r1->alloc_back_pages(1, fphys, true);
        if (!fv) return fail_step("ram_reset", 20);
        *cn->getSlot(0) = CapSlot::create<FrameData>(
            r1->children_root_ptr(), CapRights::ALL, fphys.raw(), 1u, 0u,
            RefPtr<PciDeviceEntry>{}, r1);
        if (l1->map_frame(0, cn->getSlot(0), 0, MapFrameFlags::WRITABLE) != 0) {
            return fail_step("ram_reset", 21);
        }

        RamReset6bCtx ctx{};
        ctx.barrier.init(online_cnt);
        ctx.r1 = r1.get();
        ctx.cn = cn.get();
        ctx.l4 = l4.get();
        ctx.l1 = l1.get();
        run_on_all_online_cpus(&ram_reset_6b_worker, &ctx);
        if (ctx.failed.load(std::impl::memory_order::acquire) != 0) return fail_step("ram_reset", 22);

        (void)l1->unmap_entry(0);
        cn->getSlot(0)->reset();
        if (r1->reset() != 0) return fail_step("ram_reset", 23);
        if (r1->live_child_count() != 0) return fail_step("ram_reset", 24);
        if (inflight_frame_shootdown_count() != 0) return fail_step("ram_reset", 25);
        if (l4->active_cpus() != 0) return fail_step("ram_reset", 26);
    }

    // Part 6c: concurrent nested Reset(R1) + Reset(R2) + Reset(R3)
    // Local r2/r3 RefPtrs are dropped BEFORE dispatching workers so R1::reset() never waits on caller frame.
    constexpr CapRights kRamAll = CapRights::for_ram(SlotRights::ALL, CommRights::ALL, ObjectRights::Ram::ALL);
    for (std::uint32_t round = 0; round < 12; ++round) {
        {
            RefPtr<RamObject> r2 = r1->slice(24);
            if (!r2) return fail_step("ram_reset", 30);
            RefPtr<RamObject> r3 = r2->slice(8);
            if (!r3) return fail_step("ram_reset", 31);
            RefPtr<Endpoint> ep0 = r3->retype_endpoint();
            RefPtr<Endpoint> ep1 = r3->retype_endpoint();
            if (!ep0 || !ep1) return fail_step("ram_reset", 32);

            *cn->getSlot(0) = CapSlot::create<RecvEndpointData>(ep0->cdt_root_ptr(), CapRights::ALL, std::move(ep0));
            *cn->getSlot(1) = CapSlot::create<RecvEndpointData>(ep1->cdt_root_ptr(), CapRights::ALL, std::move(ep1));
            *cn->getSlot(2) = CapSlot::create<RamData>(r1->children_root_ptr(), kRamAll, std::move(r2));
            *cn->getSlot(3) = CapSlot::create<RamData>(
                cn->getSlot(2)->as<RamData>()->ram->children_root_ptr(), kRamAll, std::move(r3));
        }

        RamReset6cCtx ctx{};
        ctx.barrier.init(online_cnt);
        ctx.r1 = r1.get();
        ctx.cn = cn.get();
        run_on_all_online_cpus(&ram_reset_6c_worker, &ctx);
        if (ctx.failed.load(std::impl::memory_order::acquire) != 0) return fail_step("ram_reset", 33);

        for (std::size_t i = 0; i < 4; ++i) {
            cn->getSlot(i)->reset();
        }
        if (r1->reset() != 0) return fail_step("ram_reset", 34);
        if (r1->live_child_count() != 0) return fail_step("ram_reset", 35);
    }

    // Verify r1 is cleanly reusable after all stress rounds
    RefPtr<Endpoint> check_ep = r1->retype_endpoint();
    if (!check_ep) return fail_step("ram_reset", 40);
    check_ep.reset();
    if (r1->reset() != 0) return fail_step("ram_reset", 41);

    c_l1.reset();
    c_l2.reset();
    c_l3.reset();
    l1.reset();
    l2.reset();
    l3.reset();
    l4.reset();
    cn.reset();
    r1.reset();
    if (ctrl_ram->reset() != 0) return fail_step("ram_reset", 42);
    ctrl_ram.reset();
    ASSERT_NO_LOCKS_HELD();
    return true;
}

// =============================================================================
// Suite 7: Issue 0143 — CpuControl/CpuCore, BaseDomain bind/revoke, per-CPU IRQHandler
// =============================================================================
bool test_smp_0143_cpu_core_irq_ioapic(RamObject& boot_ram) noexcept {
    const std::uint32_t online_cnt = online_cpu_count();
    if (online_cnt == 0) return fail_step("0143", 1);

    // 7a. Per-CPU IRQHandler allocation & isolation across cores
    if (oz::irq::perCpuHandlerCount() != detected_cpu_count()) return fail_step("0143", 2);
    IRQHandler* h0 = oz::irq::getPerCpuHandler(0, 0x4E);
    if (!h0 || h0->owner_cpu_id != 0 || h0->vector != 0x4E) return fail_step("0143", 3);

    if (online_cnt <= 1) {
        ASSERT_NO_LOCKS_HELD();
        return true;
    }

    RefPtr<RamObject> ram = boot_ram.slice(24);
    if (!ram) return fail_step("0143", 4);

    if (online_cnt > 1) {
        IRQHandler* h1 = oz::irq::getPerCpuHandler(1, 0x4E);
        if (!h1 || h1 == h0 || h1->owner_cpu_id != 1 || h1->vector != 0x4E) return fail_step("0143", 5);

        // 7b. CpuControl -> CpuCore -> IRQHandler CDT hierarchy & revoke preservation
        CapSlot cc_slot = CapSlot::create<CpuControlData>(
            cpu_irq_cdt_root_ptr(),
            CapRights::for_cpu_control(SlotRights::ALL, CommRights::ALL, ObjectRights::CpuControl::ALL));
        CapSlot core1_slot = cc_slot.create_child<CpuCoreData>(
            CapRights::for_cpu_core(SlotRights::ALL, CommRights::ALL, ObjectRights::CpuCore::ALL), 1U);
        CapSlot irq1_slot = core1_slot.create_child<IRQHandlerData>(
            CapRights::for_irq_handler(SlotRights::ALL, CommRights::ALL, ObjectRights::IRQHandler::ALL),
            0x4EULL, h1);

        // Cross-CPU real hardware IPI targeting AP 1's per-CPU IRQHandler (CPU 0's h0 must stay untouched)
        RefPtr<Notification> n0 = ram->retype_notification();
        RefPtr<Notification> n1 = ram->retype_notification();
        if (!n0 || !n1) return fail_step("0143", 6);
        CapSlot s0 = CapSlot::create<SendNotificationData>(n0->cdt_root_ptr(), CapRights::ALL, n0, 0x1ULL, 0ULL);
        CapSlot s1 = CapSlot::create<SendNotificationData>(n1->cdt_root_ptr(), CapRights::ALL, n1, 0x2ULL, 0ULL);
        if (!h0->setNotification(&s0, NotifMask{0x1ULL, 0ULL})) return fail_step("0143", 7);
        if (!h1->setNotification(&s1, NotifMask{0x2ULL, 0ULL})) return fail_step("0143", 8);
        if (!h0->registerHandler() || !h1->registerHandler()) return fail_step("0143", 9);
        h0->unmask();
        h1->unmask();

        CpuLocal* ap1 = get_cpu_local_by_id(1);
        if (!ap1) return fail_step("0143", 10);
        oz::x86_64::sendLAPICIPIToTarget(ap1->lapic_id, 0x4E);

        bool got_ap1 = false;
        for (std::uint32_t spin = 0; spin < 2000000U; ++spin) {
            if (n1->has_signals()) {
                got_ap1 = true;
                break;
            }
            poll_remote_ipis();
            __asm__ volatile("pause");
        }
        if (!got_ap1) return fail_step("0143", 11);
        if (n0->has_signals()) return fail_step("0143", 12);
        if (n1->poll().lo != 0x2ULL) return fail_step("0143", 13);

        // Revoking CpuCore destroys derived IRQHandler Cap while preserving handler's software bindings
        core1_slot.revoke_children();
        if (!irq1_slot.is_null()) return fail_step("0143", 14);
        if (!h1->isRegistered()) return fail_step("0143", 15);

        // Explicit cleanup
        h0->mask();
        h1->mask();
        (void)h0->setNotification(nullptr, {});
        (void)h1->setNotification(nullptr, {});
        h0->unregisterHandler();
        h1->unregisterHandler();
        s1.reset();
        s0.reset();
        n1.reset();
        n0.reset();
        core1_slot.reset();
        cc_slot.reset();

        // 7c. BaseDomain bind / 1-to-1 exclusivity / overwrite / NONE unbind / SchedNode::Revoke on AP 1
        RefPtr<SchedNode> sn_a = ram->retype_sched_node();
        RefPtr<SchedNode> sn_b = ram->retype_sched_node();
        if (!sn_a || !sn_b) return fail_step("0143", 16);
        sn_a->set_remaining_time(12345);
        sn_b->set_remaining_time(67890);

        CapSlot c_a = CapSlot::create<SchedNodeData>(sn_a->cdt_root_ptr(), CapRights::ALL, sn_a);
        CapSlot c_b = CapSlot::create<SchedNodeData>(sn_b->cdt_root_ptr(), CapRights::ALL, sn_b);

        if (bind_cpu_base_sched(1, &c_a) != 0) return fail_step("0143", 17);
        if (!sn_a->is_infinite || sn_a->remaining_us != ~0ULL || sn_a->bound_base_cpu_id() != 1) {
            return fail_step("0143", 18);
        }
        if (ap1->bound_base_sched != sn_a.get() || ap1->base_sched_cslot.is_null()) {
            return fail_step("0143", 19);
        }
        if (find_active_cpu_for_sched(sn_a.get()) != 1) return fail_step("0143", 20);

        // 1-to-1 exclusivity: binding already-bound sn_a to another CPU fails with SYS_ERR_BUSY
        if (online_cnt > 2) {
            if (bind_cpu_base_sched(2, &c_a) != SYS_ERR_BUSY) return fail_step("0143", 21);
        }

        // Overwrite AP 1 with sn_b -> sn_a returns to non-infinite/0
        if (bind_cpu_base_sched(1, &c_b) != 0) return fail_step("0143", 22);
        if (sn_a->is_infinite || sn_a->remaining_us != 0 || sn_a->bound_base_cpu_id() != INVALID_CPU_ID) {
            return fail_step("0143", 23);
        }
        if (!sn_b->is_infinite || sn_b->remaining_us != ~0ULL || sn_b->bound_base_cpu_id() != 1) {
            return fail_step("0143", 24);
        }

        // Explicit NONE unbind
        if (bind_cpu_base_sched(1, nullptr) != 0) return fail_step("0143", 25);
        if (ap1->bound_base_sched != nullptr || !ap1->base_sched_cslot.is_null()) {
            return fail_step("0143", 26);
        }
        if (sn_b->is_infinite || sn_b->bound_base_cpu_id() != INVALID_CPU_ID) {
            return fail_step("0143", 27);
        }

        // Rebind then Revoke parent SchedNode Cap -> automatic teardown via BoundCpuBaseSched
        if (bind_cpu_base_sched(1, &c_a) != 0) return fail_step("0143", 28);
        c_a.revoke_children();
        if (ap1->bound_base_sched != nullptr || !ap1->base_sched_cslot.is_null()) {
            return fail_step("0143", 29);
        }
        if (sn_a->is_infinite || sn_a->remaining_us != 0 || sn_a->bound_base_cpu_id() != INVALID_CPU_ID) {
            return fail_step("0143", 30);
        }

        c_b.reset();
        c_a.reset();
        sn_b.reset();
        sn_a.reset();
    }

    if (ram->reset() != 0) return fail_step("0143", 31);
    ram.reset();
    ASSERT_NO_LOCKS_HELD();
    return true;
}

}  // namespace

int test_smp_stress_0142(RamObject& boot_ram) {
    ASSERT_NO_LOCKS_HELD();
    if (!test_smp_boot_and_ipi()) return 1;
    if (!test_smp_cnode_contention(boot_ram)) return 2;
    if (!test_smp_ipc_notif_cancel_stress(boot_ram)) return 3;
    if (!test_smp_sched_exec_lock_stress(boot_ram)) return 4;
    if (!test_smp_pagetable_tlb_shootdown(boot_ram)) return 5;
    if (!test_smp_ram_reset_stress(boot_ram)) return 6;
    if (!test_smp_0143_cpu_core_irq_ioapic(boot_ram)) return 7;
    ASSERT_NO_LOCKS_HELD();
    return 0;
}

}  // namespace oz

#else

namespace oz {
int test_smp_stress_0142(RamObject&) {
    return 0;
}
}  // namespace oz

#endif
