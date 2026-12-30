#include "core/sched/CpuLocal.hpp"
#include "arch/x86_64/CpuContext.hpp"
#include "arch/x86_64/MmuOps.hpp"
#include "core/Kernel.hpp"
#include "core/sched/CartesianTree.hpp"
#include "core/sched/SchedNode.hpp"
#include "core/sched/Scheduler.hpp"
#include "core/sched/Thread.hpp"
#include "core/mem/PageTableObject.hpp"
#include "hardware/IOMMU.hpp"
#include "hardware/Serial.hpp"
#include "hardware/x86_64.hpp"
#include "memory/Address.hpp"
#include <oz/ErrorCodes.hpp>
#include <bit>
#include <cstddef>
#include <memory>
#include <new>

void dprint(const char*);

namespace oz {

namespace {

alignas(64) CpuLocal       g_cpu_local_storage[oz::x86_64::MAX_CPUS]{};
alignas(SchedNode) std::byte g_virtual_base_sched_storage[oz::x86_64::MAX_CPUS][sizeof(SchedNode)]{};
CpuLocal*                  g_cpu_locals[oz::x86_64::MAX_CPUS]{};
std::atomic<std::uint64_t> g_online_cpu_mask{0};
std::uint32_t              g_detected_cpu_count{1};
std::atomic<bool>          g_kernel_panicking{false};

#ifdef OZ_DEBUG
struct SmpTestDispatch {
    std::atomic<std::uint64_t>  generation{0};
    std::atomic<std::uint64_t>  pending_mask{0};
    std::atomic<std::uint64_t>  done_mask{0};
    std::atomic<SmpTestWorkerFn> fn{nullptr};
    std::atomic<void*>          ctx{nullptr};
};

SmpTestDispatch g_smp_test_dispatch{};

bool has_pending_smp_test_worker(const CpuLocal& cpu) noexcept {
    if (cpu.cpu_id >= oz::x86_64::MAX_CPUS) {
        return false;
    }
    const std::uint64_t self_bit = 1ULL << cpu.cpu_id;
    return (g_smp_test_dispatch.pending_mask.load(std::impl::memory_order::seq_cst) & self_bit) != 0;
}

void maybe_run_smp_test_worker(CpuLocal& cpu) noexcept {
    if (cpu.cpu_id >= oz::x86_64::MAX_CPUS) {
        return;
    }
    const std::uint64_t self_bit = 1ULL << cpu.cpu_id;
    const std::uint64_t pending = g_smp_test_dispatch.pending_mask.load(std::impl::memory_order::acquire);
    if ((pending & self_bit) == 0) {
        return;
    }
    const std::uint64_t gen = g_smp_test_dispatch.generation.load(std::impl::memory_order::acquire);
    if (gen == cpu.smp_test_last_gen) {
        return;
    }
    cpu.smp_test_last_gen = gen;
    SmpTestWorkerFn fn = g_smp_test_dispatch.fn.load(std::impl::memory_order::acquire);
    void* ctx = g_smp_test_dispatch.ctx.load(std::impl::memory_order::acquire);
    g_smp_test_dispatch.pending_mask.fetch_and(~self_bit, std::impl::memory_order::acq_rel);
    if (fn != nullptr) {
        fn(cpu.cpu_id, ctx);
    }
    g_smp_test_dispatch.done_mask.fetch_or(self_bit, std::impl::memory_order::release);
}
#endif

void charge_prev_thread(Thread* prev, std::uint64_t& now, bool update_scheduler_domain) {
    if (!prev || prev->last_switched_in == 0) {
        return;
    }
    if (now == 0) {
        now = arch::read_cpu_timestamp();
    }
    std::uint64_t slice = (now >= prev->last_switched_in) ? (now - prev->last_switched_in) : 0;
    if (update_scheduler_domain) {
        Kernel::instance().getScheduler().chargeAndPause(prev, now);
    } else {
        prev->total_cpu_tsc += slice;
        prev->last_switched_in = 0;
    }
    prev->last_consumed_tsc = slice;
}

void execute_local_tlb_op(CpuLocal& cpu,
                          IpiKind kind,
                          PhysFrame target_pml4,
                          const std::uintptr_t* vas,
                          std::size_t va_count) noexcept {
    switch (kind) {
        case IpiKind::None:
            return;
        case IpiKind::TlbInvPage:
            if (target_pml4 && arch::is_address_space_active(target_pml4)) {
                for (std::size_t i = 0; i < va_count; ++i) {
                    arch::invalidate_tlb_page(vas[i]);
                }
            }
            return;
        case IpiKind::TlbFlushContext:
            if (target_pml4 && arch::is_address_space_active(target_pml4)) {
                arch::flush_current_tlb();
                cpu.tlb_flush_pending = false;
            }
            return;
        case IpiKind::TlbFlushAll:
            arch::flush_current_tlb();
            cpu.tlb_flush_pending = false;
            return;
        case IpiKind::TlbEvictContext:
            if ((cpu.active_vspace != nullptr && cpu.active_vspace->phys_addr() == target_pml4) ||
                (target_pml4 && arch::is_address_space_active(target_pml4))) {
                PageTableObject* prev = cpu.active_vspace;
                (void)arch::switch_address_space(cpu.kernel_cr3);
                cpu.active_vspace = nullptr;
                cpu.tlb_flush_pending = false;
                if (prev != nullptr) {
                    prev->clear_cpu_active(cpu.cpu_id);
                }
            }
            return;
    }
}

void send_sync_tlb_ipi(std::uint64_t target_cpus,
                       IpiKind kind,
                       PhysFrame target_pml4,
                       const std::uintptr_t* vas,
                       std::size_t va_count) noexcept {
    ASSERT_NO_LOCKS_HELD();
    if (target_cpus == 0 || kind == IpiKind::None) {
        return;
    }

    CpuLocal& self = get_cpu_local();
    const std::uint64_t self_bit = (self.cpu_id < oz::x86_64::MAX_CPUS)
        ? (1ULL << self.cpu_id)
        : 0ULL;
    const std::uint64_t online = g_online_cpu_mask.load(std::impl::memory_order::acquire);
    const std::uint64_t remote_mask = (target_cpus & online) & ~self_bit;

    if (remote_mask != 0) {
        IpiRequest& req = self.tx_ipi_req;
        req.kind = kind;
        req.va_count = static_cast<std::uint8_t>(va_count <= IPI_TLB_INV_BATCH_MAX ? va_count : 0);
        req.target_pml4 = target_pml4;
        for (std::size_t i = 0; i < req.va_count; ++i) {
            req.vas[i] = vas[i];
        }
        req.ack_mask.store(remote_mask, std::impl::memory_order::release);

        std::uint64_t pending = remote_mask;
        while (pending != 0) {
            const unsigned dest = static_cast<unsigned>(std::countr_zero(pending));
            pending &= ~(1ULL << dest);
            CpuLocal* target = g_cpu_locals[dest];
            if (target == nullptr) {
                req.ack_mask.fetch_and(~(1ULL << dest), std::impl::memory_order::release);
                continue;
            }
            target->pending_ipi_senders.fetch_or(self_bit, std::impl::memory_order::acq_rel);
            oz::x86_64::sendLAPICIPIToTarget(target->lapic_id, oz::x86_64::VEC_IPI_SYNC);
        }
    }

    if ((target_cpus & self_bit) != 0) {
        execute_local_tlb_op(self, kind, target_pml4, vas, va_count);
    }

    if (remote_mask != 0) {
        while (self.tx_ipi_req.ack_mask.load(std::impl::memory_order::acquire) != 0) {
            poll_remote_ipis();
            __asm__ volatile("pause");
        }
    }
}

void acquire_exec_lock_for_cpu(CpuLocal& target, std::uint32_t cid, bool is_remote) noexcept
    OZ_NO_THREAD_SAFETY_ANALYSIS {
    if (is_remote) {
        target.stop_requested.fetch_add(1, std::impl::memory_order::seq_cst);
        if (target.in_user_or_idle.load(std::impl::memory_order::seq_cst) != 0) {
            oz::x86_64::sendLAPICIPIToTarget(target.lapic_id, oz::x86_64::VEC_IPI_RESCHED);
        }
    }
    target.exec_lock.lock(static_cast<std::uint8_t>(cid));
}

void release_exec_lock_for_cpu(CpuLocal& target, bool is_remote) noexcept
    OZ_NO_THREAD_SAFETY_ANALYSIS {
    target.exec_lock.unlock();
    if (is_remote) {
        target.stop_requested.fetch_sub(1, std::impl::memory_order::release);
    }
}

} // namespace

CpuLocal& g_bsp_cpu_local = g_cpu_local_storage[0];

CpuLocal& get_cpu_local_storage(std::uint32_t cpu_id) {
    if (cpu_id >= oz::x86_64::MAX_CPUS) {
        kernel_panic("get_cpu_local_storage: cpu_id out of range");
    }
    return g_cpu_local_storage[cpu_id];
}

CpuLocal* get_cpu_local_by_id(std::uint32_t cpu_id) noexcept {
    if (cpu_id >= oz::x86_64::MAX_CPUS) {
        return nullptr;
    }
    return g_cpu_locals[cpu_id];
}

std::uint64_t online_cpu_mask() noexcept {
    return g_online_cpu_mask.load(std::impl::memory_order::acquire);
}

std::uint32_t online_cpu_count() noexcept {
    const int cnt = __builtin_popcountll(online_cpu_mask());
    return cnt > 0 ? static_cast<std::uint32_t>(cnt) : 1U;
}

std::uint32_t detected_cpu_count() noexcept {
    return g_detected_cpu_count;
}

void set_detected_cpu_count(std::uint32_t count) noexcept {
    if (count == 0) {
        g_detected_cpu_count = 1;
    } else if (count > oz::x86_64::MAX_CPUS) {
        g_detected_cpu_count = static_cast<std::uint32_t>(oz::x86_64::MAX_CPUS);
    } else {
        g_detected_cpu_count = count;
    }
}

bool is_kernel_panicking() noexcept {
    return g_kernel_panicking.load(std::impl::memory_order::acquire);
}

bool try_claim_kernel_panic() noexcept {
    bool expected = false;
    return g_kernel_panicking.compare_exchange_strong(
        expected, true,
        std::impl::memory_order::seq_cst,
        std::impl::memory_order::relaxed);
}

void register_cpu_local(std::uint32_t cpu_id, CpuLocal* cpu) noexcept {
    if (cpu_id >= oz::x86_64::MAX_CPUS || !cpu) {
        kernel_panic("register_cpu_local: invalid cpu_id or pointer");
    }
    g_cpu_locals[cpu_id] = cpu;
    g_online_cpu_mask.fetch_or(1ULL << cpu_id, std::impl::memory_order::release);
}

void unregister_cpu_local(std::uint32_t cpu_id, CpuLocal* cpu) noexcept {
    if (cpu_id >= oz::x86_64::MAX_CPUS) {
        return;
    }
    if (g_cpu_locals[cpu_id] == cpu) {
        g_online_cpu_mask.fetch_and(~(1ULL << cpu_id), std::impl::memory_order::release);
        g_cpu_locals[cpu_id] = nullptr;
    }
}

void poll_remote_ipis() noexcept {
    CpuLocal& self = get_cpu_local();
    if (self.pending_ipi_senders.load(std::impl::memory_order::relaxed) == 0) {
        return;
    }
    std::uint64_t senders = self.pending_ipi_senders.exchange(0, std::impl::memory_order::acq_rel);
    const std::uint64_t self_bit = (self.cpu_id < oz::x86_64::MAX_CPUS)
        ? (1ULL << self.cpu_id)
        : 0ULL;
    while (senders != 0) {
        const unsigned src = static_cast<unsigned>(std::countr_zero(senders));
        senders &= ~(1ULL << src);
        CpuLocal* sender = g_cpu_locals[src];
        if (sender == nullptr) {
            continue;
        }
        IpiRequest& req = sender->tx_ipi_req;
        execute_local_tlb_op(self, req.kind, req.target_pml4, req.vas, req.va_count);
        req.ack_mask.fetch_and(~self_bit, std::impl::memory_order::release);
    }
}

void send_tlb_inv_page(std::uint64_t target_cpus, PhysFrame pml4, std::uintptr_t va) noexcept {
    send_sync_tlb_ipi(target_cpus, IpiKind::TlbInvPage, pml4, &va, 1);
}

void send_tlb_inv_pages(std::uint64_t target_cpus, PhysFrame pml4,
                        const std::uintptr_t* vas, std::size_t count) noexcept {
    if (count == 0) {
        return;
    }
    if (count > IPI_TLB_INV_BATCH_MAX || !vas) {
        send_sync_tlb_ipi(target_cpus, IpiKind::TlbFlushContext, pml4, nullptr, 0);
        return;
    }
    send_sync_tlb_ipi(target_cpus, IpiKind::TlbInvPage, pml4, vas, count);
}

void send_tlb_flush_context(std::uint64_t target_cpus, PhysFrame pml4) noexcept {
    send_sync_tlb_ipi(target_cpus, IpiKind::TlbFlushContext, pml4, nullptr, 0);
}

void send_tlb_flush_all(std::uint64_t target_cpus) noexcept {
    send_sync_tlb_ipi(target_cpus, IpiKind::TlbFlushAll, PhysFrame::null(), nullptr, 0);
}

void send_tlb_evict_context(std::uint64_t target_cpus, PhysFrame pml4) noexcept {
    send_sync_tlb_ipi(target_cpus, IpiKind::TlbEvictContext, pml4, nullptr, 0);
}

void send_resched_ipi(std::uint32_t target_cpu_id) noexcept {
    if (target_cpu_id >= oz::x86_64::MAX_CPUS) {
        return;
    }
    if (target_cpu_id == get_cpu_local().cpu_id) {
        return;
    }
    CpuLocal* target = g_cpu_locals[target_cpu_id];
    if (!target) {
        return;
    }
    oz::x86_64::sendLAPICIPIToTarget(target->lapic_id, oz::x86_64::VEC_IPI_RESCHED);
}

void wake_idle_cpu_for_root_sched(const SchedNode* node) noexcept {
    if (!node) {
        return;
    }
    const std::uint32_t cid = node->bound_base_cpu_id();
    if (cid == INVALID_CPU_ID || cid == get_cpu_local().cpu_id) {
        return;
    }
    send_resched_ipi(cid);
}

#ifdef OZ_DEBUG
void run_on_all_online_cpus(SmpTestWorkerFn fn, void* ctx) noexcept {
    ASSERT_NO_LOCKS_HELD();
    if (!fn) {
        return;
    }
    CpuLocal& self = get_cpu_local();
    const std::uint64_t online = g_online_cpu_mask.load(std::impl::memory_order::acquire);
    const std::uint64_t self_bit = (self.cpu_id < oz::x86_64::MAX_CPUS) ? (1ULL << self.cpu_id) : 0ULL;
    const std::uint64_t remote_mask = online & ~self_bit;

    if (remote_mask != 0) {
        g_smp_test_dispatch.fn.store(fn, std::impl::memory_order::release);
        g_smp_test_dispatch.ctx.store(ctx, std::impl::memory_order::release);
        g_smp_test_dispatch.done_mask.store(0, std::impl::memory_order::release);
        g_smp_test_dispatch.generation.fetch_add(1, std::impl::memory_order::acq_rel);
        g_smp_test_dispatch.pending_mask.store(remote_mask, std::impl::memory_order::seq_cst);

        std::uint64_t to_wake = remote_mask;
        while (to_wake != 0) {
            const std::uint32_t cid = static_cast<std::uint32_t>(std::countr_zero(to_wake));
            to_wake &= ~(1ULL << cid);
            send_resched_ipi(cid);
        }
    }

    fn(self.cpu_id, ctx);

    if (remote_mask != 0) {
        while ((g_smp_test_dispatch.done_mask.load(std::impl::memory_order::acquire) & remote_mask) != remote_mask) {
            poll_remote_ipis();
            __asm__ volatile("pause");
        }
        g_smp_test_dispatch.fn.store(nullptr, std::impl::memory_order::release);
        g_smp_test_dispatch.ctx.store(nullptr, std::impl::memory_order::release);
    }
}
#endif

void switch_active_vspace(CpuLocal& cpu, PageTableObject* next_vspace) noexcept {
    PageTableObject* prev_vspace = cpu.active_vspace;
    if (prev_vspace == next_vspace) {
        const std::uint64_t target_cr3 = next_vspace ? next_vspace->phys_addr().raw() : cpu.kernel_cr3;
        if (target_cr3 != 0 && arch::switch_address_space(target_cr3)) {
            cpu.tlb_flush_pending = false;
        } else {
            flush_tlb_if_pending();
        }
        return;
    }

    if (next_vspace != nullptr) {
        next_vspace->mark_cpu_active(cpu.cpu_id);
    }

    const std::uint64_t target_cr3 = next_vspace ? next_vspace->phys_addr().raw() : cpu.kernel_cr3;
    if (target_cr3 != 0 && arch::switch_address_space(target_cr3)) {
        cpu.tlb_flush_pending = false;
    } else {
        flush_tlb_if_pending();
    }

    cpu.active_vspace = next_vspace;

    if (prev_vspace != nullptr) {
        prev_vspace->clear_cpu_active(cpu.cpu_id);
    }
}

void switch_to_kernel_vspace() noexcept {
    CpuLocal& cpu = get_cpu_local();
    switch_active_vspace(cpu, nullptr);
}

void on_kernel_entry_from_user() noexcept OZ_NO_THREAD_SAFETY_ANALYSIS {
    CpuLocal& cpu = get_cpu_local();
    ASSERT_ONLY_EXEC_LOCK_HELD(cpu.exec_lock.lock_address());
    cpu.in_user_or_idle.store(0, std::impl::memory_order::relaxed);
    if (Thread* cur = cpu.current_thread) {
        arch::save_user_context(cur);
    }
    cpu.exec_lock.unlock();
    ASSERT_NO_LOCKS_HELD();
}

std::uint32_t find_active_cpu_for_sched(SchedNode* node) noexcept {
    if (!node) {
        return INVALID_CPU_ID;
    }
    RefPtr<SchedNode> cur = try_ref_from_this(node);
    std::size_t depth = 0;
    while (cur && depth < 64) {
        RefPtr<SchedNode> next{};
        bool found_head = false;
        std::uint32_t cpu_id = INVALID_CPU_ID;
        {
            SpinlockGuard g(cur->state_lock());
            if (SchedNode* caller = cur->get_caller()) {
                next = try_ref_from_this(caller);
            } else {
                if (SchedDomain* dom = cur->get_owner_domain()) {
                    cpu_id = dom->owner_cpu_id;
                } else {
                    cpu_id = cur->bound_base_cpu_id();
                }
                found_head = true;
            }
        }
        if (found_head) {
            return cpu_id;
        }
        cur = std::move(next);
        ++depth;
    }
    return INVALID_CPU_ID;
}

std::uint32_t find_active_cpu_for_tcb(Thread* t) noexcept {
    if (!t) {
        return INVALID_CPU_ID;
    }
    RefPtr<Thread> cur_t = try_ref_from_this(t);
    if (!cur_t) {
        return INVALID_CPU_ID;
    }

    RefPtr<Thread> root_t{};
    RefPtr<SchedNode> root_sched{};
    {
        SpinlockGuard g_t(cur_t->state_lock());
        if (cur_t->call_prev != nullptr && cur_t->call_root != nullptr) {
            root_t = try_ref_from_this(as_thread(cur_t->call_root));
        } else if (cur_t->own_sched != nullptr) {
            root_sched = try_ref_from_this(cur_t->own_sched);
        }
    }
    if (root_t && !root_sched) {
        SpinlockGuard g_r(root_t->state_lock());
        if (root_t->own_sched != nullptr) {
            root_sched = try_ref_from_this(root_t->own_sched);
        }
    }
    cur_t.reset();
    root_t.reset();
    return root_sched ? find_active_cpu_for_sched(root_sched.get()) : INVALID_CPU_ID;
}

RemoteCpuStopGuard::RemoteCpuStopGuard(std::uint32_t target_cpu_id) noexcept {
    if (target_cpu_id >= oz::x86_64::MAX_CPUS) {
        return;
    }
    CpuLocal* target = g_cpu_locals[target_cpu_id];
    if (!target) {
        return;
    }
    const bool is_remote = (target_cpu_id != get_cpu_local().cpu_id);
    acquire_exec_lock_for_cpu(*target, target_cpu_id, is_remote);
    target_ = target;
    cpu_id_ = target_cpu_id;
    remote_ = is_remote;
}

RemoteCpuStopGuard::~RemoteCpuStopGuard() noexcept {
    release();
}

void RemoteCpuStopGuard::release() noexcept {
    if (target_) {
        CpuLocal* t = target_;
        bool rem = remote_;
        target_ = nullptr;
        cpu_id_ = INVALID_CPU_ID;
        remote_ = false;
        release_exec_lock_for_cpu(*t, rem);
    }
}

void RemoteCpuStopPair::acquire_one(std::uint32_t cid) noexcept {
    if (cid >= oz::x86_64::MAX_CPUS) {
        return;
    }
    CpuLocal* target = g_cpu_locals[cid];
    if (!target) {
        return;
    }
    const bool is_remote = (cid != get_cpu_local().cpu_id);
    acquire_exec_lock_for_cpu(*target, cid, is_remote);
    targets_[count_] = target;
    cpu_ids_[count_] = cid;
    remotes_[count_] = is_remote;
    ++count_;
}

RemoteCpuStopPair::RemoteCpuStopPair(std::uint32_t cpu_a, std::uint32_t cpu_b) noexcept {
    if (cpu_a == INVALID_CPU_ID && cpu_b == INVALID_CPU_ID) {
        return;
    }
    if (cpu_a == INVALID_CPU_ID) {
        acquire_one(cpu_b);
    } else if (cpu_b == INVALID_CPU_ID || cpu_a == cpu_b) {
        acquire_one(cpu_a);
    } else if (cpu_a < cpu_b) {
        acquire_one(cpu_a);
        acquire_one(cpu_b);
    } else {
        acquire_one(cpu_b);
        acquire_one(cpu_a);
    }
}

RemoteCpuStopPair::~RemoteCpuStopPair() noexcept {
    release();
}

void RemoteCpuStopPair::release() noexcept {
    while (count_ > 0) {
        --count_;
        CpuLocal* t = targets_[count_];
        bool rem = remotes_[count_];
        targets_[count_] = nullptr;
        cpu_ids_[count_] = INVALID_CPU_ID;
        remotes_[count_] = false;
        if (t) {
            release_exec_lock_for_cpu(*t, rem);
        }
    }
}

#ifdef OZ_LOCKDEP
namespace lockdep {

void on_lock_acquire(LockClass cls,
                     std::uint8_t sub_rank,
                     std::uintptr_t addr,
                     const char* name) noexcept {
    LockdepViolation v = get_cpu_local().lockdep.try_acquire(cls, sub_rank, addr, name);
    if (v != LockdepViolation::None) {
        kernel_panic(violation_message(v));
    }
}

void on_lock_release(std::uintptr_t addr) noexcept {
    LockdepViolation v = get_cpu_local().lockdep.try_release(addr);
    if (v != LockdepViolation::None) {
        kernel_panic(violation_message(v));
    }
}

void assert_no_locks_held() noexcept {
    CpuLocal& cpu = get_cpu_local();
    LockdepViolation v = cpu.lockdep.check_no_locks_held();
    if (v != LockdepViolation::None) {
        auto write_u32 = [](std::uint32_t val) {
            char buf[12];
            int idx = 11;
            buf[idx] = '\0';
            if (val == 0) {
                buf[--idx] = '0';
            } else {
                while (val > 0 && idx > 0) {
                    buf[--idx] = static_cast<char>('0' + (val % 10U));
                    val /= 10U;
                }
            }
            oz::hardware::Serial::writeStringUnlocked(&buf[idx]);
        };
        auto write_hex = [](std::uintptr_t val) {
            static constexpr char kHex[] = "0123456789ABCDEF";
            char buf[19];
            buf[0] = '0';
            buf[1] = 'x';
            for (int i = 0; i < 16; ++i) {
                buf[2 + i] = kHex[(val >> ((15 - i) * 4)) & 0xFU];
            }
            buf[18] = '\0';
            oz::hardware::Serial::writeStringUnlocked(buf);
        };
        oz::hardware::Serial::writeStringUnlocked("[LOCKDEP] cpu=");
        write_u32(cpu.cpu_id);
        oz::hardware::Serial::writeStringUnlocked(" depth=");
        write_u32(cpu.lockdep.lock_depth);
        oz::hardware::Serial::writeStringUnlocked(" caller=");
        write_hex(reinterpret_cast<std::uintptr_t>(__builtin_return_address(0)));
        for (std::uint8_t i = 0; i < cpu.lockdep.lock_depth; ++i) {
            oz::hardware::Serial::writeStringUnlocked(" [");
            write_u32(i);
            oz::hardware::Serial::writeStringUnlocked("]=");
            const char* name = cpu.lockdep.lock_stack[i].name;
            oz::hardware::Serial::writeStringUnlocked(name ? name : "<null>");
        }
        oz::hardware::Serial::writeStringUnlocked("\n\r");
        kernel_panic(violation_message(v));
    }
}

void assert_only_exec_lock_held(std::uintptr_t exec_lock_addr) noexcept {
    LockdepViolation v = get_cpu_local().lockdep.check_only_exec_lock_held(exec_lock_addr);
    if (v != LockdepViolation::None) {
        kernel_panic(violation_message(v));
    }
}

} // namespace lockdep
#endif

[[noreturn]] void kernel_panic(const char* msg) {
    arch::disable_interrupts();
    if (!try_claim_kernel_panic()) {
        arch::halt_forever();
    }
    oz::x86_64::sendLAPICNmiAllExcludingSelf();
    for (std::uint32_t i = 0; i < 10000U; ++i) {
        __asm__ volatile("pause");
    }
    oz::hardware::Serial::writeStringUnlocked("[KERNEL PANIC] ");
    oz::hardware::Serial::writeStringUnlocked(msg ? msg : "unknown error");
    oz::hardware::Serial::writeStringUnlocked("\n\r");
    arch::halt_forever();
}

std::uint64_t getKernelStackTop(std::uint32_t cpu_id) {
    return arch::get_cpu_kernel_stack_top(cpu_id);
}

std::uint64_t getDfIstStackTop(std::uint32_t cpu_id) {
    return arch::get_cpu_ist_stacks(cpu_id).df_stack_top;
}

std::uint64_t getNmiIstStackTop(std::uint32_t cpu_id) {
    return arch::get_cpu_ist_stacks(cpu_id).nmi_stack_top;
}

std::uint64_t getMcIstStackTop(std::uint32_t cpu_id) {
    return arch::get_cpu_ist_stacks(cpu_id).mc_stack_top;
}

namespace {
void init_cpu_local_struct(CpuLocal& cpu, std::uint32_t cpu_id) {
    cpu.scratch_user_rsp = 0;
    cpu.kernel_stack_top = arch::get_cpu_kernel_stack_top(cpu_id);
    cpu.current_trap_frame_end = 0;
    cpu.current_thread = nullptr;
    cpu.self = &cpu;
    cpu.kernel_cr3 = kernel_virt_to_phys(getMasterPML4()).raw();
    cpu.active_vspace = nullptr;
    cpu.pending_ipi_senders.store(0, std::impl::memory_order::relaxed);
    cpu.cpu_id = cpu_id;
    cpu.stop_requested.store(0, std::impl::memory_order::relaxed);
    cpu.lapic_id = oz::x86_64::getLocalAPICID();
    cpu.in_user_or_idle.store(0, std::impl::memory_order::relaxed);
    cpu.in_idle = false;
    cpu.tlb_flush_pending = false;
    new (&cpu.exec_lock) Spinlock<LockClass::ExecLock>("cpu_exec_lock");
    cpu.sched.reset(cpu_id);
    cpu.drain.reset();
    SchedNode* v_base = std::construct_at(
        reinterpret_cast<SchedNode*>(g_virtual_base_sched_storage[cpu_id]));
    v_base->reset_to_wait_start(/*clear_remaining=*/false);
    v_base->is_infinite = true;
    v_base->is_virtual_root = true;
    v_base->set_remaining_time(~0ULL);
    cpu.virtual_base_sched = v_base;
    cpu.sched.base_domain.root_sched = v_base;
    cpu.bound_base_sched = nullptr;
    cpu.tx_ipi_req.kind = IpiKind::None;
    cpu.tx_ipi_req.va_count = 0;
    cpu.tx_ipi_req.target_pml4 = PhysFrame::null();
    cpu.tx_ipi_req.ack_mask.store(0, std::impl::memory_order::relaxed);
#ifdef OZ_LOCKDEP
    cpu.lockdep.reset();
#endif
#ifdef OZ_DEBUG
    cpu.test_pf_resume_rip = 0;
    cpu.smp_test_last_gen = 0;
    cpu.test_pf_occurred = false;
#endif
    arch::init_cpu_local_msrs(&cpu);
}
} // namespace

void initCpuLocal() {
    init_cpu_local_struct(g_bsp_cpu_local, 0);
    register_cpu_local(0, &g_bsp_cpu_local);
    oz::hardware::Serial::enableLocking();
}

void initApCpuLocal(std::uint32_t cpu_id) {
    if (cpu_id == 0 || cpu_id >= oz::x86_64::MAX_CPUS) {
        kernel_panic("initApCpuLocal: invalid cpu_id");
    }
    init_cpu_local_struct(g_cpu_local_storage[cpu_id], cpu_id);
}

namespace {

void detach_active_base_sched_chain_locked(CpuLocal& target, SchedNode* old_s) noexcept {
    SchedDomain& dom = target.sched.base_domain;
    SchedNode* v_base = target.virtual_base_sched;
    if (v_base && v_base->get_callee() == old_s) {
        const bool is_self_base = (&target == &get_cpu_local() && target.sched.current_domain == &dom);
        if (is_self_base && target.current_thread && target.current_thread->last_switched_in != 0) {
            (void)Kernel::instance().getScheduler().chargeAndPause(
                target.current_thread, oz::x86_64::rdtsc());
        }
        (void)v_base->detachCalleeFromTree(dom.cartesian_root, dom.running_sched);
        if (v_base->is_in_chain()) {
            cartesianPopLeaf(dom.cartesian_root, v_base);
            v_base->detach_chain_links_to_wait_start();
        }
        dom.running_sched = nullptr;
        dom.cartesian_root = nullptr;
        dom.fractional_tsc = 0;
        if (is_self_base) {
            oz::x86_64::stopLAPICTimer();
        }
    }
}

void reset_unbound_base_sched_locked(SchedNode* old_s) noexcept {
    if (!old_s) return;
    old_s->is_infinite = false;
    old_s->set_remaining_time(0);
    old_s->set_bound_base_cpu(INVALID_CPU_ID);
}

} // namespace

int bind_cpu_base_sched(std::uint32_t target_cpu_id, CapSlot* sched_slot) {
    if (target_cpu_id >= oz::x86_64::MAX_CPUS) {
        return SYS_ERR_INVALID;
    }
    CpuLocal* target = get_cpu_local_by_id(target_cpu_id);
    if (!target) {
        return SYS_ERR_INVALID;
    }

    const std::uint32_t self_id = get_cpu_local().cpu_id;
    const bool binding = (sched_slot != nullptr && !sched_slot->is_null());
    DetachedCapSlot old_cslot{};
    bool should_wake = false;
    bool wake_same_node = false;
    int err = 0;

    {
        RemoteCpuStopGuard g_exec(target_cpu_id);
        SpinlockGuard g_src(maybe_slot_lock(sched_slot), "cpu_bind_base_slot");

        SchedNode* old_s = target->bound_base_sched;
        std::optional<CapSlotRefOf<SchedNodeData>> src_ref{};
        SchedNode* new_s = nullptr;

        if (binding) {
            src_ref = CapSlotRefOf<SchedNodeData>::try_from(sched_slot);
            if (!src_ref) {
                return SYS_ERR_INVALID_TYPE;
            }
            if (!src_ref->has_right(ObjectRights::SchedNode::USE)) {
                return SYS_ERR_PERM;
            }
            if (!(*src_ref)->sched_node) {
                return SYS_ERR_INVALID;
            }
            new_s = (*src_ref)->sched_node.get();
        }

        if (new_s != nullptr && new_s == old_s) {
            if (target_cpu_id != self_id) {
                SpinlockGuard g_s(new_s->state_lock());
                wake_same_node = new_s->is_dispatch_ready();
            }
        } else {
            auto run_locked_update = [&]() {
                if (!target->base_sched_cslot.is_null() && !target->base_sched_cslot.cdt().is_linked()) {
                    err = SYS_ERR_BUSY;
                    return;
                }
                if (new_s != nullptr) {
                    if (new_s->bound_base_cpu_id() != INVALID_CPU_ID ||
                        new_s->is_in_chain() ||
                        new_s->get_caller() != nullptr ||
                        !new_s->caller_cslot.is_null()) {
                        err = SYS_ERR_BUSY;
                        return;
                    }
                }

                if (old_s != nullptr) {
                    detach_active_base_sched_chain_locked(*target, old_s);
                    if (!target->base_sched_cslot.is_null()) {
                        SpinlockGuard g_old_cdt(old_s->cdt_lock(), "cpu_unbind_base_cdt");
                        target->base_sched_cslot.detach_into(old_cslot);
                    }
                    target->bound_base_sched = nullptr;
                    reset_unbound_base_sched_locked(old_s);
                }

                if (new_s != nullptr) {
                    {
                        SpinlockGuard g_new_cdt(new_s->cdt_lock(), "cpu_bind_base_cdt");
                        target->base_sched_cslot =
                            SchedNodeData::create_bound_cpu_base_sched(*src_ref, target_cpu_id, target);
                    }
                    if (target->base_sched_cslot.is_null()) {
                        err = SYS_ERR_INVALID;
                        return;
                    }
                    target->bound_base_sched = new_s;
                    new_s->is_infinite = true;
                    new_s->set_remaining_time(~0ULL);
                    new_s->set_bound_base_cpu(target_cpu_id);
                    should_wake = (target_cpu_id != self_id) && new_s->is_dispatch_ready();
                }
            };

            if (old_s != nullptr && new_s != nullptr) {
                auto g_nodes = lock_two_ordered(old_s->state_lock(), new_s->state_lock());
                run_locked_update();
            } else if (old_s != nullptr) {
                SpinlockGuard g_old(old_s->state_lock());
                run_locked_update();
            } else if (new_s != nullptr) {
                SpinlockGuard g_new(new_s->state_lock());
                run_locked_update();
            } else if (!target->base_sched_cslot.is_null()) {
                // Defensive cleanup if bound_base_sched was null while base_sched_cslot remained populated
                SpinlockGuard g_old_cdt(
                    cdt_lock_for_slot(target->base_sched_cslot.slot()),
                    "cpu_unbind_stale_base_cdt");
                target->base_sched_cslot.detach_into(old_cslot);
            }
        }
    }

    old_cslot.reset();
    if (should_wake || wake_same_node) {
        send_resched_ipi(target_cpu_id);
    }
    return err;
}

void CpuLocal::on_base_sched_cslot_released(CpuLocal* owner, SchedNode* old_sched) {
    if (!owner || !old_sched) {
        return;
    }
    bool detached_self_active = false;
    {
        RemoteCpuStopGuard g_exec(owner->cpu_id);
        SpinlockGuard g_s(old_sched->state_lock());
        if (owner->bound_base_sched != old_sched) {
            return;
        }
        const bool was_active =
            (owner->virtual_base_sched != nullptr && owner->virtual_base_sched->get_callee() == old_sched);
        detach_active_base_sched_chain_locked(*owner, old_sched);
        owner->bound_base_sched = nullptr;
        reset_unbound_base_sched_locked(old_sched);
        if (was_active && owner == &get_cpu_local() &&
            owner->sched.current_domain == &owner->sched.base_domain) {
            detached_self_active = true;
        }
    }
    if (detached_self_active) {
        Kernel::instance().getScheduler().setPendingDestructionDecision({nullptr});
    }
}

[[noreturn]] void dispatch_to_user(Thread* next) OZ_NO_THREAD_SAFETY_ANALYSIS {
    ASSERT_NO_LOCKS_HELD();
    CpuLocal& cpu = get_cpu_local();
    Thread* prev = cpu.current_thread;
    std::uint64_t now = 0;

    if (prev && prev != next) {
        charge_prev_thread(prev, now, /*update_scheduler_domain=*/true);
    }

    while (true) {
        oz::iommu::flush_iotlb_if_pending();

        while (cpu.stop_requested.load(std::impl::memory_order::acquire) != 0) {
            poll_remote_ipis();
            __asm__ volatile("pause");
        }

        cpu.exec_lock.lock(static_cast<std::uint8_t>(cpu.cpu_id));
        cpu.in_user_or_idle.store(1, std::impl::memory_order::seq_cst);
        if (cpu.stop_requested.load(std::impl::memory_order::seq_cst) != 0) {
            cpu.in_user_or_idle.store(0, std::impl::memory_order::relaxed);
            cpu.exec_lock.unlock();
            continue;
        }

        SchedNode* run_sched = cpu.sched.current_domain ? cpu.sched.current_domain->running_sched : nullptr;
        if (!run_sched) {
            cpu.in_user_or_idle.store(0, std::impl::memory_order::relaxed);
            cpu.exec_lock.unlock();
            DispatchDecision fb = Kernel::instance().getScheduler().resolveCurrentDispatch(nullptr, nullptr, {});
            if (!fb.next) {
                enter_idle_loop();
            }
            continue;
        }

        Thread* resolved = nullptr;
        bool need_retry = false;
        bool need_resolve = false;
        bool need_fault_suspend = false;
        bool need_charge_prev = false;

        {
            SpinlockGuard g_s(run_sched->state_lock());
            Thread* root_t = run_sched->get_bound_tcb();
            if (!root_t) {
                need_resolve = true;
            } else {
                Thread* leaf_t = root_t->get_call_leaf();
                if (!leaf_t) {
                    need_resolve = true;
                } else {
                    auto g_t = lock_two_ordered(root_t->state_lock(), leaf_t->state_lock());
                    if (root_t->get_call_leaf() != leaf_t) {
                        need_retry = true;
                    } else if (leaf_t->state != ThreadState::Runnable) {
                        need_resolve = true;
                    } else {
                        UserVirtAddr next_rip{};
                        if (!UserVirtAddr::try_from(leaf_t->trap_frame.rip, next_rip) ||
                            leaf_t->trap_frame.cs != USER_CS_SELECTOR ||
                            leaf_t->trap_frame.ss != USER_DS_SELECTOR) {
                            resolved = leaf_t;
                            need_fault_suspend = true;
                        } else if (prev && prev != leaf_t && prev->last_switched_in != 0) {
                            resolved = leaf_t;
                            need_charge_prev = true;
                        } else {
                            resolved = leaf_t;
                            resolved->trap_frame.rflags =
                                (resolved->trap_frame.rflags & USER_RFLAGS_MASK) | USER_RFLAGS_FIXED;

                            if (now == 0) {
                                now = arch::read_cpu_timestamp();
                            }
                            if (prev != resolved) {
                                resolved->last_switched_in = now;
                                arch::restore_user_context(resolved);
                            } else if (resolved->last_switched_in == 0) {
                                resolved->last_switched_in = now;
                            }

                            const auto* vs_cap = resolved->vspace_cslot.get();
                            PageTableObject* new_vspace = (vs_cap && vs_cap->self_pt)
                                ? vs_cap->self_pt.get()
                                : nullptr;
                            switch_active_vspace(cpu, new_vspace);

                            std::uint64_t tf_end =
                                reinterpret_cast<std::uintptr_t>(&resolved->trap_frame) + sizeof(TrapFrame);
                            cpu.current_thread = resolved;
                            cpu.current_trap_frame_end = tf_end;
                            cpu.in_idle = false;
                            arch::set_current_kernel_stack(tf_end);
                        }
                    }
                }
            }
        }

        if (need_retry) {
            cpu.in_user_or_idle.store(0, std::impl::memory_order::relaxed);
            cpu.exec_lock.unlock();
            continue;
        }
        if (need_charge_prev) {
            cpu.in_user_or_idle.store(0, std::impl::memory_order::relaxed);
            cpu.exec_lock.unlock();
            charge_prev_thread(prev, now, /*update_scheduler_domain=*/true);
            continue;
        }
        if (need_resolve) {
            cpu.in_user_or_idle.store(0, std::impl::memory_order::relaxed);
            cpu.exec_lock.unlock();
            DispatchDecision fb = Kernel::instance().getScheduler().resolveCurrentDispatch(nullptr, nullptr, {});
            if (!fb.next) {
                enter_idle_loop();
            }
            continue;
        }
        if (need_fault_suspend) {
            cpu.in_user_or_idle.store(0, std::impl::memory_order::relaxed);
            cpu.exec_lock.unlock();
            if (resolved == prev) {
                charge_prev_thread(prev, now, /*update_scheduler_domain=*/true);
            }
            resolved->trap_frame.trap_num = 13;
            resolved->trap_frame.error_code = 0;
            resolved->fault_addr = 0;
            DispatchDecision fb = suspend_current_on_unhandled_fault(resolved);
            if (!fb.next) {
                enter_idle_loop();
            }
            continue;
        }

        ASSERT_ONLY_EXEC_LOCK_HELD(cpu.exec_lock.lock_address());
        restore_trap_frame_and_iretq(&resolved->trap_frame);
    }
}

[[noreturn]] void enter_idle_loop() {
    ASSERT_NO_LOCKS_HELD();
    CpuLocal& cpu = get_cpu_local();
    Thread* prev = cpu.current_thread;
    std::uint64_t now = 0;
    if (prev) {
        charge_prev_thread(prev, now, /*update_scheduler_domain=*/false);
    }

    cpu.current_thread = nullptr;
    cpu.current_trap_frame_end = 0;
    cpu.in_idle = true;
    arch::set_current_kernel_stack(0);

    switch_to_kernel_vspace();
    oz::iommu::flush_iotlb_if_pending();
    arch::stop_cpu_timer();

    reset_kernel_stack_and_jump(cpu.kernel_stack_top, &idle_loop_body);
}

[[noreturn]] void idle_loop_body() {
    Scheduler& sched = Kernel::instance().getScheduler();
    CpuLocal& cpu = get_cpu_local();
    while (true) {
        arch::disable_interrupts();
        cpu.in_user_or_idle.store(0, std::impl::memory_order::relaxed);
        poll_remote_ipis();
#ifdef OZ_DEBUG
        maybe_run_smp_test_worker(cpu);
#endif
        while (cpu.stop_requested.load(std::impl::memory_order::acquire) != 0) {
            poll_remote_ipis();
            __asm__ volatile("pause");
        }
        Thread* resume_next = nullptr;
        {
            cpu.exec_lock.lock(static_cast<std::uint8_t>(cpu.cpu_id));
            if (cpu.stop_requested.load(std::impl::memory_order::acquire) == 0) {
                SchedNode* rb = cpu.bound_base_sched;
                if (rb != nullptr) {
                    SpinlockGuard g_rb(rb->state_lock());
                    if (rb->is_dispatch_ready() && rb->has_remaining_time()) {
                        resume_next = sched.prepareBaseDomainResume(cpu, rb);
                    }
                }
            }
            cpu.exec_lock.unlock();
        }
        if (resume_next != nullptr) {
            dispatch_to_user(resume_next);
        }
        cpu.in_user_or_idle.store(1, std::impl::memory_order::seq_cst);
        if (cpu.pending_ipi_senders.load(std::impl::memory_order::seq_cst) != 0 ||
            cpu.stop_requested.load(std::impl::memory_order::seq_cst) != 0
#ifdef OZ_DEBUG
            || has_pending_smp_test_worker(cpu)
#endif
        ) {
            cpu.in_user_or_idle.store(0, std::impl::memory_order::relaxed);
            continue;
        }
        arch::enable_interrupts_and_halt();
    }
}

} // namespace oz
