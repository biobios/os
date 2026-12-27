#pragma once

#include "arch/x86_64/MmuOps.hpp"
#include "core/cap/Capability.hpp"
#include "core/mem/PageTableObject.hpp"
#include "core/mem/RamObject.hpp"
#include "core/sched/CpuLocal.hpp"
#include "core/sched/SchedDomain.hpp"
#include "core/sched/SchedNode.hpp"
#include "core/sched/Thread.hpp"
#include "hardware/x86_64.hpp"
#include "tests/lifecycle/LifecycleTestSupport.hpp"
#include "utils/Lockdep.hpp"
#include "utils/Spinlock.hpp"

namespace oz {

[[gnu::noinline]] inline LifecycleTestResult test_smp_sync_and_tlb_shootdown_0141(
    RamObject& boot_ram, RamObject* test_ram) {
    static constexpr const char* suite_name = "smp_sync_and_tlb_shootdown_0141";
    LC_CHECK(test_ram != nullptr);
    ASSERT_NO_LOCKS_HELD();

    // 1. CpuLocal fixed ABI offsets & LockdepState::check_only_exec_lock_held
    {
        static_assert(__builtin_offsetof(CpuLocal, scratch_user_rsp) == 0);
        static_assert(__builtin_offsetof(CpuLocal, kernel_stack_top) == 8);
        static_assert(__builtin_offsetof(CpuLocal, current_trap_frame_end) == 16);
        static_assert(__builtin_offsetof(CpuLocal, current_thread) == 24);
        static_assert(__builtin_offsetof(CpuLocal, self) == 32);
        static_assert(sizeof(CpuLocal) % 64 == 0);
        static_assert(sizeof(IpiRequest) % 64 == 0);

        LC_CHECK(oz::x86_64::VEC_IPI_SYNC == 252);
        LC_CHECK(oz::x86_64::VEC_IPI_RESCHED == 253);
        LC_CHECK(get_cpu_local_by_id(0) == &g_bsp_cpu_local);
        LC_CHECK((online_cpu_mask() & 1ULL) == 1ULL);

#ifdef OZ_LOCKDEP
        LockdepState ld{};
        constexpr std::uintptr_t kExecAddr = 0x1000;
        LC_CHECK(ld.check_only_exec_lock_held(kExecAddr) == LockdepViolation::ExecLockInvariant);
        LC_CHECK(ld.try_acquire(LockClass::ExecLock, 0, kExecAddr, "exec") == LockdepViolation::None);
        LC_CHECK(ld.check_only_exec_lock_held(kExecAddr) == LockdepViolation::None);
        LC_CHECK(ld.check_only_exec_lock_held(0x2000) == LockdepViolation::ExecLockInvariant);
        LC_CHECK(ld.try_acquire(LockClass::SchedNode, 0, 0x3000, "sn") == LockdepViolation::None);
        LC_CHECK(ld.check_only_exec_lock_held(kExecAddr) == LockdepViolation::ExecLockInvariant);
        LC_CHECK(ld.try_release(0x3000) == LockdepViolation::None);
        LC_CHECK(ld.check_only_exec_lock_held(kExecAddr) == LockdepViolation::None);
        LC_CHECK(ld.try_release(kExecAddr) == LockdepViolation::None);
        LC_CHECK(ld.check_only_exec_lock_held(kExecAddr) == LockdepViolation::ExecLockInvariant);
        // Non-exec lock at depth 1 must fail
        LC_CHECK(ld.try_acquire(LockClass::CapSlot, 0, kExecAddr, "slot") == LockdepViolation::None);
        LC_CHECK(ld.check_only_exec_lock_held(kExecAddr) == LockdepViolation::ExecLockInvariant);
        LC_CHECK(ld.try_release(kExecAddr) == LockdepViolation::None);
#endif
    }

    // 2. RemoteCpuStopGuard / RemoteCpuStopPair ordering, dedup & stop_requested symmetry
    {
        constexpr std::uint32_t kMockCpuId = static_cast<std::uint32_t>(oz::x86_64::MAX_CPUS - 1);
        LC_CHECK(get_cpu_local_by_id(kMockCpuId) == nullptr);
        CpuLocal mock_cpu{};
        mock_cpu.cpu_id = kMockCpuId;
        mock_cpu.lapic_id = static_cast<std::uint8_t>(kMockCpuId);
        mock_cpu.in_user_or_idle.store(0, std::impl::memory_order::relaxed);
        mock_cpu.stop_requested.store(0, std::impl::memory_order::relaxed);
        register_cpu_local(kMockCpuId, &mock_cpu);

        {
            RemoteCpuStopGuard empty_g(INVALID_CPU_ID);
            LC_CHECK(!empty_g.is_holding());
        }
        {
            RemoteCpuStopGuard self_g(0);
            LC_CHECK(self_g.is_holding() && self_g.cpu_id() == 0);
            LC_CHECK(g_bsp_cpu_local.stop_requested.load(std::impl::memory_order::relaxed) == 0);
            LC_CHECK(g_bsp_cpu_local.exec_lock.is_locked_debug());
        }
        LC_CHECK(!g_bsp_cpu_local.exec_lock.is_locked_debug());
        {
            RemoteCpuStopGuard rem_g(kMockCpuId);
            LC_CHECK(rem_g.is_holding() && rem_g.cpu_id() == kMockCpuId);
            LC_CHECK(mock_cpu.stop_requested.load(std::impl::memory_order::relaxed) == 1);
            LC_CHECK(mock_cpu.exec_lock.is_locked_debug());
        }
        LC_CHECK(mock_cpu.stop_requested.load(std::impl::memory_order::relaxed) == 0);
        LC_CHECK(!mock_cpu.exec_lock.is_locked_debug());

        // Reverse order (kMockCpuId, 0) must still acquire (0 then kMockCpuId) under OZ_LOCKDEP
        {
            RemoteCpuStopPair pair(kMockCpuId, 0);
            LC_CHECK(pair.count() == 2);
            LC_CHECK(g_bsp_cpu_local.exec_lock.is_locked_debug());
            LC_CHECK(mock_cpu.exec_lock.is_locked_debug());
            LC_CHECK(mock_cpu.stop_requested.load(std::impl::memory_order::relaxed) == 1);
        }
        LC_CHECK(!g_bsp_cpu_local.exec_lock.is_locked_debug());
        LC_CHECK(!mock_cpu.exec_lock.is_locked_debug());
        LC_CHECK(mock_cpu.stop_requested.load(std::impl::memory_order::relaxed) == 0);

        // Dedup (kMockCpuId, kMockCpuId) acquires only once
        {
            RemoteCpuStopPair dup(kMockCpuId, kMockCpuId);
            LC_CHECK(dup.count() == 1);
            LC_CHECK(mock_cpu.stop_requested.load(std::impl::memory_order::relaxed) == 1);
        }
        LC_CHECK(mock_cpu.stop_requested.load(std::impl::memory_order::relaxed) == 0);

        unregister_cpu_local(kMockCpuId, &mock_cpu);
        ASSERT_NO_LOCKS_HELD();
    }

    // 3. Hybrid active-CPU discovery (standalone, frozen subchain, active SchedNode chain, IPC call chain)
    {
        LC_CHECK(test_ram->reset() == 0);
        RefPtr<SchedNode> s_root = test_ram->retype_sched_node();
        RefPtr<SchedNode> s_child = test_ram->retype_sched_node();
        RefPtr<Thread> t_root = test_ram->retype_tcb();
        RefPtr<Thread> t_leaf = test_ram->retype_tcb();
        LC_CHECK(s_root && s_child && t_root && t_leaf);

        // Standalone WAIT_START -> INVALID_CPU_ID
        LC_CHECK(find_active_cpu_for_sched(s_root.get()) == INVALID_CPU_ID);
        LC_CHECK(find_active_cpu_for_tcb(t_root.get()) == INVALID_CPU_ID);

        // Frozen subchain (owner_domain == nullptr) -> INVALID_CPU_ID
        CapSlot sr_cap = CapSlot::create<SchedNodeData>(s_root->cdt_root_ptr(), CapRights::ALL, s_root);
        CapSlot sc_cap = CapSlot::create<SchedNodeData>(s_child->cdt_root_ptr(), CapRights::ALL, s_child);
        auto sr_ref = CapSlotRefOf<SchedNodeData>::try_from(sr_cap);
        auto sc_ref = CapSlotRefOf<SchedNodeData>::try_from(sc_cap);
        LC_CHECK(sr_ref && sc_ref);
        s_root->callee_cslot = SchedNodeData::create_bound_callee_sched(*sc_ref, s_root.get());
        s_child->caller_cslot = SchedNodeData::create_bound_caller_sched(*sr_ref, s_child.get());
        s_root->attach_prelinked_callee(s_child.get());
        LC_CHECK(find_active_cpu_for_sched(s_child.get()) == INVALID_CPU_ID);

        // Active domain on mock CPU 3
        SchedDomain mock_dom{};
        mock_dom.owner_cpu_id = 3;
        mock_dom.root_sched = s_root.get();
        s_root->detach_callee_link();
        mock_dom.push_leaf(nullptr, s_root.get());
        mock_dom.push_leaf(s_root.get(), s_child.get());
        // Rebind mutual links properly after detach? Push alone sets caller_sched/owner_domain.
        LC_CHECK(find_active_cpu_for_sched(s_root.get()) == 3);
        LC_CHECK(find_active_cpu_for_sched(s_child.get()) == 3);

        // IPC call chain: t_root (own_sched = s_child) -> t_leaf (call_root = t_root)
        t_root->own_sched = s_child.get();
        t_root->call_root = t_root.get();
        t_root->call_next = t_leaf.get();
        t_root->call_leaf = t_leaf.get();
        t_leaf->call_prev = t_root.get();
        t_leaf->call_root = t_root.get();
        LC_CHECK(find_active_cpu_for_tcb(t_root.get()) == 3);
        LC_CHECK(find_active_cpu_for_tcb(t_leaf.get()) == 3);

        // Clean up links before releasing RefPtrs
        t_leaf->call_prev = nullptr;
        t_leaf->call_root = nullptr;
        t_root->call_next = nullptr;
        t_root->call_root = nullptr;
        t_root->call_leaf = nullptr;
        t_root->own_sched = nullptr;
        (void)mock_dom.pop_leaf(s_child.get());
        (void)mock_dom.pop_leaf(s_root.get());
        sc_cap.reset();
        sr_cap.reset();
        t_leaf.reset();
        t_root.reset();
        s_child.reset();
        s_root.reset();
        ASSERT_NO_LOCKS_HELD();
    }

    // 4. Soft IPI polling loopback tests (TlbInvPage, TlbFlushContext, TlbFlushAll, TlbEvictContext)
    {
        CpuLocal& self = get_cpu_local();
        // Loopback using a mock sender slot (MAX_CPUS - 2) targeting BSP (cpu_id=0)
        constexpr std::uint32_t kMockSenderId = static_cast<std::uint32_t>(oz::x86_64::MAX_CPUS - 2);
        LC_CHECK(get_cpu_local_by_id(kMockSenderId) == nullptr);
        CpuLocal mock_sender{};
        mock_sender.cpu_id = kMockSenderId;
        mock_sender.lapic_id = self.lapic_id;
        register_cpu_local(kMockSenderId, &mock_sender);

        // TlbInvPage loopback
        {
            mock_sender.tx_ipi_req.kind = IpiKind::TlbInvPage;
            mock_sender.tx_ipi_req.target_pml4 = PhysFrame::from_raw_checked(self.kernel_cr3);
            mock_sender.tx_ipi_req.vas[0] = 0x1000ULL;
            mock_sender.tx_ipi_req.va_count = 1;
            mock_sender.tx_ipi_req.ack_mask.store(1ULL, std::impl::memory_order::release);
            self.pending_ipi_senders.fetch_or(1ULL << kMockSenderId, std::impl::memory_order::acq_rel);
            poll_remote_ipis();
            LC_CHECK(self.pending_ipi_senders.load(std::impl::memory_order::acquire) == 0);
            LC_CHECK(mock_sender.tx_ipi_req.ack_mask.load(std::impl::memory_order::acquire) == 0);
        }

        // TlbFlushContext loopback clears tlb_flush_pending when target matches active CR3
        {
            self.tlb_flush_pending = true;
            mock_sender.tx_ipi_req.kind = IpiKind::TlbFlushContext;
            mock_sender.tx_ipi_req.target_pml4 = PhysFrame::from_raw_checked(self.kernel_cr3);
            mock_sender.tx_ipi_req.va_count = 0;
            mock_sender.tx_ipi_req.ack_mask.store(1ULL, std::impl::memory_order::release);
            self.pending_ipi_senders.fetch_or(1ULL << kMockSenderId, std::impl::memory_order::acq_rel);
            poll_remote_ipis();
            LC_CHECK(!self.tlb_flush_pending);
            LC_CHECK(mock_sender.tx_ipi_req.ack_mask.load(std::impl::memory_order::acquire) == 0);
        }

        // TlbFlushAll loopback clears tlb_flush_pending
        {
            self.tlb_flush_pending = true;
            mock_sender.tx_ipi_req.kind = IpiKind::TlbFlushAll;
            mock_sender.tx_ipi_req.target_pml4 = PhysFrame::null();
            mock_sender.tx_ipi_req.va_count = 0;
            mock_sender.tx_ipi_req.ack_mask.store(1ULL, std::impl::memory_order::release);
            self.pending_ipi_senders.fetch_or(1ULL << kMockSenderId, std::impl::memory_order::acq_rel);
            poll_remote_ipis();
            LC_CHECK(!self.tlb_flush_pending);
            LC_CHECK(mock_sender.tx_ipi_req.ack_mask.load(std::impl::memory_order::acquire) == 0);
        }

        // TlbEvictContext loopback switches active_vspace back to kernel and clears active_cpus_
        {
            RefPtr<RamObject> evict_ram = boot_ram.slice(8);
            LC_CHECK(evict_ram != nullptr);
            RefPtr<PageTableObject> l4_ev = evict_ram->retype_pagetable(4);
            LC_CHECK(l4_ev != nullptr);
            switch_active_vspace(self, l4_ev.get());
            LC_CHECK(self.active_vspace == l4_ev.get());
            LC_CHECK((l4_ev->active_cpus() & 1ULL) == 1ULL);

            mock_sender.tx_ipi_req.kind = IpiKind::TlbEvictContext;
            mock_sender.tx_ipi_req.target_pml4 = l4_ev->phys_addr();
            mock_sender.tx_ipi_req.va_count = 0;
            mock_sender.tx_ipi_req.ack_mask.store(1ULL, std::impl::memory_order::release);
            self.pending_ipi_senders.fetch_or(1ULL << kMockSenderId, std::impl::memory_order::acq_rel);
            poll_remote_ipis();
            LC_CHECK(self.active_vspace == nullptr);
            LC_CHECK(l4_ev->active_cpus() == 0);
            LC_CHECK(mock_sender.tx_ipi_req.ack_mask.load(std::impl::memory_order::acquire) == 0);
            l4_ev.reset();
            evict_ram.reset();
        }

        unregister_cpu_local(kMockSenderId, &mock_sender);
        ASSERT_NO_LOCKS_HELD();
    }

    // 5. PageTableObject single-parent cache (0->1->2->1->0->1), fast-path VA, inactive skip & DAG shared fallback
    {
        RefPtr<RamObject> pt_ram = boot_ram.slice(48);
        LC_CHECK(pt_ram != nullptr);

        RefPtr<PageTableObject> l4_a = pt_ram->retype_pagetable(4);
        RefPtr<PageTableObject> l4_b = pt_ram->retype_pagetable(4);
        RefPtr<PageTableObject> l3_a = pt_ram->retype_pagetable(3);
        RefPtr<PageTableObject> l3_b = pt_ram->retype_pagetable(3);
        RefPtr<PageTableObject> l2_a = pt_ram->retype_pagetable(2);
        RefPtr<PageTableObject> l2_b = pt_ram->retype_pagetable(2);
        RefPtr<PageTableObject> l1_a = pt_ram->retype_pagetable(1);
        PhysFrame data_phys{};
        void* data_virt = pt_ram->alloc_back_pages(1, data_phys, true);
        LC_CHECK(l4_a && l4_b && l3_a && l3_b && l2_a && l2_b && l1_a && data_virt);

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

        // 5a. Build single-parent chain l4_a[1] -> l3_a[2] -> l2_a[3] -> l1_a[4] -> frame
        LC_CHECK(l4_a->map_child_table(1, &c_l3_a) == 0);
        LC_CHECK(l4_a->map_child_table(1, &c_l3_a) == SYS_ERR_BUSY);
        LC_CHECK(l3_a->map_count_debug() == 1 && l3_a->parent_pt_debug() == l4_a.get() && l3_a->parent_idx_debug() == 1);
        LC_CHECK(l3_a->map_child_table(2, &c_l2_a) == 0);
        LC_CHECK(l2_a->map_count_debug() == 1 && l2_a->parent_pt_debug() == l3_a.get() && l2_a->parent_idx_debug() == 2);
        LC_CHECK(l2_a->map_child_table(3, &c_l1_a) == 0);
        LC_CHECK(l1_a->map_count_debug() == 1 && l1_a->parent_pt_debug() == l2_a.get() && l1_a->parent_idx_debug() == 3);
        LC_CHECK(l1_a->map_frame(4, &c_frame, 0, MapFrameFlags::WRITABLE) == 0);

        constexpr std::uintptr_t kExpectedVa =
            (std::uintptr_t{1} << 39) | (std::uintptr_t{2} << 30) |
            (std::uintptr_t{3} << 21) | (std::uintptr_t{4} << 12);

        // Inactive VSpace: unmap skips IPI (0 sent)
        reset_tlb_shootdown_stats();
        LC_CHECK(l1_a->unmap_entry(4) == 0);
        {
            TlbShootdownStats st = get_tlb_shootdown_stats();
            LC_CHECK(st.skipped_inactive_count == 1);
            LC_CHECK(st.inv_page_count == 0 && st.flush_context_count == 0);
            LC_CHECK(inflight_frame_shootdown_count() == 0);
        }

        // Active VSpace: single-parent fast path emits exact VA TlbInvPage
        LC_CHECK(l1_a->map_frame(4, &c_frame, 0, MapFrameFlags::WRITABLE) == 0);
        CpuLocal& self = get_cpu_local();
        switch_active_vspace(self, l4_a.get());
        reset_tlb_shootdown_stats();
        LC_CHECK(l1_a->unmap_entry(4) == 0);
        {
            TlbShootdownStats st = get_tlb_shootdown_stats();
            LC_CHECK(st.last_kind == IpiKind::TlbInvPage);
            LC_CHECK(st.last_pml4 == l4_a->phys_addr());
            LC_CHECK(st.last_va == kExpectedVa);
            LC_CHECK(st.last_target_cpus == 1ULL);
            LC_CHECK(st.fast_path_count == 1 && st.shared_fallback_count == 0);
            LC_CHECK(inflight_frame_shootdown_count() == 0);
        }

        // Intermediate table unmap emits TlbFlushContext
        LC_CHECK(l4_b->map_child_table(5, &c_l3_b) == 0);
        LC_CHECK(l3_b->map_child_table(6, &c_l2_b) == 0);
        // 5b. Share l1_a across l2_a (1) and l2_b (2): transitions 1 -> 2 (parent_pt_ = nullptr)
        LC_CHECK(l2_b->map_child_table(7, &c_l1_a) == 0);
        LC_CHECK(l1_a->map_count_debug() == 2 && l1_a->parent_pt_debug() == nullptr);

        // Unmap frame from shared l1_a: triggers DAG shared fallback across active l4_a (l4_b inactive)
        LC_CHECK(l1_a->map_frame(4, &c_frame, 0, MapFrameFlags::WRITABLE) == 0);
        reset_tlb_shootdown_stats();
        LC_CHECK(l1_a->unmap_entry(4) == 0);
        {
            TlbShootdownStats st = get_tlb_shootdown_stats();
            LC_CHECK(st.last_kind == IpiKind::TlbFlushContext);
            LC_CHECK(st.shared_fallback_count == 1);
            LC_CHECK(st.last_l4_count == 1);
            LC_CHECK(st.skipped_inactive_count == 1); // l4_b skipped
            LC_CHECK(st.last_target_cpus == 1ULL);
            LC_CHECK(inflight_frame_shootdown_count() == 0);
        }

        // Transition 2 -> 1 stays in shared fallback (parent_pt_ remains nullptr)
        LC_CHECK(l2_b->unmap_entry(7) == 0);
        LC_CHECK(l1_a->map_count_debug() == 1 && l1_a->parent_pt_debug() == nullptr);
        LC_CHECK(l1_a->map_frame(4, &c_frame, 0, MapFrameFlags::WRITABLE) == 0);
        reset_tlb_shootdown_stats();
        LC_CHECK(l1_a->unmap_entry(4) == 0);
        LC_CHECK(get_tlb_shootdown_stats().shared_fallback_count == 1);

        // Transition 1 -> 0 -> 1 restores single-parent fast path
        LC_CHECK(l2_a->unmap_entry(3) == 0);
        LC_CHECK(l1_a->map_count_debug() == 0 && l1_a->parent_pt_debug() == nullptr);
        LC_CHECK(l2_a->map_child_table(3, &c_l1_a) == 0);
        LC_CHECK(l1_a->map_count_debug() == 1 && l1_a->parent_pt_debug() == l2_a.get() && l1_a->parent_idx_debug() == 3);

        // 5c. Mid-tree DAG: single-parent l1_a -> shared l2_a (mapped into both l3_a and l3_b)
        LC_CHECK(l3_b->map_child_table(8, &c_l2_a) == 0);
        LC_CHECK(l2_a->map_count_debug() == 2 && l2_a->parent_pt_debug() == nullptr);
        LC_CHECK(l1_a->map_frame(4, &c_frame, 0, MapFrameFlags::WRITABLE) == 0);
        reset_tlb_shootdown_stats();
        LC_CHECK(l1_a->unmap_entry(4) == 0);
        {
            TlbShootdownStats st = get_tlb_shootdown_stats();
            LC_CHECK(st.last_kind == IpiKind::TlbFlushContext);
            LC_CHECK(st.shared_fallback_count == 1);
            LC_CHECK(st.last_target_cpus == 1ULL);
            LC_CHECK(inflight_frame_shootdown_count() == 0);
        }

        // Unmap intermediate l2_a from l3_a (active VSpace l4_a) -> TlbFlushContext
        reset_tlb_shootdown_stats();
        LC_CHECK(l3_a->unmap_entry(2) == 0);
        LC_CHECK(get_tlb_shootdown_stats().last_kind == IpiKind::TlbFlushContext);
        LC_CHECK(get_tlb_shootdown_stats().last_target_cpus == 1ULL);

        // Switch back to kernel VSpace before destroying l4_a
        switch_to_kernel_vspace();
        LC_CHECK(l4_a->active_cpus() == 0 && l4_b->active_cpus() == 0);

        // Clean teardown via CapSlot resets + RamObject reset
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
        LC_CHECK(pt_ram->reset() == 0);
        pt_ram.reset();
        ASSERT_NO_LOCKS_HELD();
    }

    return LifecycleTestResult{};
}

} // namespace oz
