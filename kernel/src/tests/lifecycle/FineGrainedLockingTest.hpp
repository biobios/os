#pragma once

#include "tests/lifecycle/LifecycleTestSupport.hpp"
#include "core/cap/Capability.hpp"
#include "core/device/IRQHandler.hpp"
#include "core/device/IommuGroup.hpp"
#include "core/device/PciDevice.hpp"
#include "core/ipc/DeferredSignalList.hpp"
#include "core/ipc/Endpoint.hpp"
#include "core/ipc/Notification.hpp"
#include "core/mem/IOPageTableObject.hpp"
#include "core/mem/PageTableObject.hpp"
#include "core/mem/RamObject.hpp"
#include "core/sched/SchedNode.hpp"
#include "core/sched/Thread.hpp"
#include "utils/Lockdep.hpp"
#include "utils/Spinlock.hpp"
#include <oz/ErrorCodes.hpp>

namespace oz {

inline LifecycleTestResult test_fine_grained_locking_0140(RamObject* test_ram) {
    static constexpr const char* suite_name = "fine_grained_locking_0140";
    LC_CHECK(test_ram != nullptr);
    ASSERT_NO_LOCKS_HELD();

    // 1. Per-object CdtRoot distinct locks & FrameOwnerRef tagged handle
    {
        RefPtr<Endpoint> ep1 = test_ram->retype_endpoint();
        RefPtr<Endpoint> ep2 = test_ram->retype_endpoint();
        LC_CHECK(ep1 && ep2);
        LC_CHECK(ep1->cdt_lock().lock_address() != ep2->cdt_lock().lock_address());

        FrameOwnerRef null_owner{};
        LC_CHECK(null_owner.is_null() && !null_owner.is_ram() && !null_owner.is_device());

        const std::uint32_t base_refs = test_ram->get_ref_count();
        {
            FrameOwnerRef ram_owner{ref_from_this(test_ram)};
            LC_CHECK(ram_owner.is_ram() && !ram_owner.is_device());
            LC_CHECK(ram_owner.ram() == test_ram);
            LC_CHECK(test_ram->get_ref_count() == base_refs + 1);
            FrameOwnerRef ram_copy = ram_owner;
            LC_CHECK(test_ram->get_ref_count() == base_refs + 2);
            ram_copy.reset();
            LC_CHECK(test_ram->get_ref_count() == base_refs + 1);
        }
        LC_CHECK(test_ram->get_ref_count() == base_refs);

        PciDeviceEntry fake_dev{};
        fake_dev.ref_count.store(1, std::impl::memory_order::relaxed);
        {
            FrameOwnerRef dev_owner{retain_embedded(&fake_dev)};
            LC_CHECK(dev_owner.is_device() && !dev_owner.is_ram());
            LC_CHECK(dev_owner.device() == &fake_dev);
            LC_CHECK(fake_dev.ref_count.load(std::impl::memory_order::relaxed) == 2);
        }
        LC_CHECK(fake_dev.ref_count.load(std::impl::memory_order::relaxed) == 1);

        // Allocate and verify front-allocated PageTableObject / IOPageTableObject shadow recovery
        RefPtr<RamObject> pt_ram = test_ram->slice(28);
        LC_CHECK(pt_ram != nullptr);
        RefPtr<PageTableObject> pt4 = pt_ram->retype_pagetable(4);
        RefPtr<PageTableObject> pt1 = pt_ram->retype_pagetable(1);
        LC_CHECK(pt4 && pt1);
        LC_CHECK(PageTableObject::from_table_shadow(&pt4->table_shadow_slots()[13], 13) == pt4.get());
        LC_CHECK(PageTableObject::from_frame_shadow(&pt1->frame_shadow_slots()[42], 42) == pt1.get());

        // DSL-verified inter-class and intra-class lock chains
        {
            IommuGroupEntry grp{};
            IRQHandler irq_h{};
            {
                SpinlockGuard g_grp(grp.state_lock());
                SpinlockGuard g_dev(fake_dev.state_lock());
            }
            {
                SpinlockGuard g_dev(fake_dev.state_lock());
                SpinlockGuard g_irq(irq_h.state_lock());
            }
            {
                SpinlockGuard g_pt4(pt4->state_lock());
                SpinlockGuard g_pt1(pt1->state_lock());
            }
        }

        RefPtr<IOPageTableObject> iopt4 = pt_ram->retype_io_pagetable(iommu::pt_levels());
        RefPtr<IOPageTableObject> iopt1 = pt_ram->retype_io_pagetable(1);
        LC_CHECK(iopt4 && iopt1);
        LC_CHECK(IOPageTableObject::from_table_shadow(&iopt4->table_shadow_slots()[5], 5) == iopt4.get());
        LC_CHECK(IOPageTableObject::from_frame_shadow(&iopt1->frame_shadow_slots()[9], 9) == iopt1.get());
        {
            IommuGroupEntry grp{};
            SpinlockGuard g_grp(grp.state_lock());
            SpinlockGuard g_i4(iopt4->state_lock());
            SpinlockGuard g_i1(iopt1->state_lock());
        }

        iopt1.reset();
        iopt4.reset();
        pt1.reset();
        pt4.reset();
        pt_ram.reset();
        ep2.reset();
        ep1.reset();
        ASSERT_NO_LOCKS_HELD();
    }

    // 2. ScopedLockSet / lock_set_ordered (null-skip, dedup, reverse-address ordering, LIFO unlock under OZ_LOCKDEP)
    {
        Spinlock<LockClass::SchedNode> s_arr[4]{
            Spinlock<LockClass::SchedNode>("sls_0", 0),
            Spinlock<LockClass::SchedNode>("sls_1", 0),
            Spinlock<LockClass::SchedNode>("sls_2", 0),
            Spinlock<LockClass::SchedNode>("sls_3", 0),
        };
        {
            ScopedLockSet<Spinlock<LockClass::SchedNode>, 4> empty(
                static_cast<Spinlock<LockClass::SchedNode>*>(nullptr),
                static_cast<Spinlock<LockClass::SchedNode>*>(nullptr));
            LC_CHECK(empty.locked_count() == 0);
        }
        {
            ScopedLockSet<Spinlock<LockClass::SchedNode>, 4> set(&s_arr[3], nullptr, &s_arr[1], &s_arr[3]);
            LC_CHECK(set.locked_count() == 2);
            LC_CHECK(s_arr[1].is_locked_debug() && s_arr[3].is_locked_debug());
            LC_CHECK(!s_arr[0].is_locked_debug() && !s_arr[2].is_locked_debug());
        }
        {
            auto all = lock_set_ordered(&s_arr[3], &s_arr[2], &s_arr[1], &s_arr[0]);
            LC_CHECK(all.locked_count() == 4);
        }
        LC_CHECK(!s_arr[0].is_locked_debug() && !s_arr[1].is_locked_debug() &&
                 !s_arr[2].is_locked_debug() && !s_arr[3].is_locked_debug());

        RawByteSpinlock b_arr[3]{};
        ByteSpinlockRef<LockClass::CapSlot> b0(b_arr[0]);
        ByteSpinlockRef<LockClass::CapSlot> b2(b_arr[2]);
        {
            auto bset = lock_set_ordered("sls_byte", b2, ByteSpinlockRef<LockClass::CapSlot>{}, b0, b2);
            LC_CHECK(bset.locked_count() == 2);
            LC_CHECK(b0.is_locked_debug() && b2.is_locked_debug());
        }
        LC_CHECK(!b0.is_locked_debug() && !b2.is_locked_debug());
        ASSERT_NO_LOCKS_HELD();
    }

    // 3. DeferredSignalList coalescing, capacity=8 boundary, and Tx 3 flush()
    {
        RefPtr<Notification> notifs[DeferredSignalList::CAPACITY + 1]{};
        for (std::size_t i = 0; i < DeferredSignalList::CAPACITY + 1; ++i) {
            notifs[i] = test_ram->retype_notification();
            LC_CHECK(notifs[i] != nullptr);
        }
        DeferredSignalList list{};
        LC_CHECK(list.empty());
        LC_CHECK(list.push(notifs[0], NotifMask{0x01ULL, 0x10ULL}));
        LC_CHECK(list.push(notifs[0], NotifMask{0x02ULL, 0x20ULL})); // Coalesces
        LC_CHECK(list.size() == 1);
        for (std::size_t i = 1; i < DeferredSignalList::CAPACITY; ++i) {
            LC_CHECK(list.push(notifs[i], NotifMask{1ULL << i, 0ULL}));
        }
        LC_CHECK(list.full());
        LC_CHECK(!list.push(notifs[DeferredSignalList::CAPACITY], NotifMask{1ULL, 0ULL}));
        LC_CHECK(list.push(notifs[0], NotifMask{0x04ULL, 0x0ULL})); // Coalescing still succeeds when full

        list.flush();
        LC_CHECK(list.empty());
        ASSERT_NO_LOCKS_HELD();

        NotifMask m0 = notifs[0]->poll();
        LC_CHECK(m0.lo == 0x07ULL && m0.hi == 0x30ULL);
        for (std::size_t i = 1; i < DeferredSignalList::CAPACITY; ++i) {
            NotifMask mi = notifs[i]->poll();
            LC_CHECK(mi.lo == (1ULL << i) && mi.hi == 0ULL);
        }
        LC_CHECK(!notifs[DeferredSignalList::CAPACITY]->has_signals());
        for (std::size_t i = 0; i < DeferredSignalList::CAPACITY + 1; ++i) {
            notifs[i].reset();
        }
        ASSERT_NO_LOCKS_HELD();
    }

    // 4. 2-phase relock paths: cancel_ipc (EP & Notif), SchedNode detach, Thread own_sched detach, multi-batch Revoke
    {
        test_ram->reset();
        RefPtr<Endpoint> ep = test_ram->retype_endpoint();
        RefPtr<Notification> notif = test_ram->retype_notification();
        RefPtr<Thread> t = test_ram->retype_tcb();
        RefPtr<SchedNode> s1 = test_ram->retype_sched_node();
        RefPtr<SchedNode> s2 = test_ram->retype_sched_node();
        LC_CHECK(ep && notif && t && s1 && s2);

        CapSlot ep_slot = CapSlot::create<RecvEndpointData>(
            ep->cdt_root_ptr(), CapRights::ALL, ep);
        CapSlot notif_slot = CapSlot::create<RecvNotificationData>(
            notif->cdt_root_ptr(), CapRights::ALL, notif);
        CapSlot t_slot = CapSlot::create<TcbData>(
            t->cdt_root_ptr(), CapRights::ALL, t);
        CapSlot s1_slot = CapSlot::create<SchedNodeData>(
            s1->cdt_root_ptr(), CapRights::ALL, s1);
        CapSlot s2_slot = CapSlot::create<SchedNodeData>(
            s2->cdt_root_ptr(), CapRights::ALL, s2);

        // 4a. cancel_ipc on Endpoint
        auto ep_ref = CapSlotRefOf<RecvEndpointData>::try_from(ep_slot);
        LC_CHECK(ep_ref.has_value());
        {
            SpinlockGuard g_ep(ep->state_lock());
            SpinlockGuard g_t(t->state_lock());
            t->state = ThreadState::BlockedOnRecv;
            t->blocking_ep = ep.get();
            {
                SpinlockGuard g_cdt(ep->cdt_lock(), "test_ep_wait_cdt");
                t->ipc_wait_cslot = RecvEndpointData::create_bound_recv_waiter(*ep_ref, t.get());
            }
            ep->add_recv_waiter_locked(t.get());
        }
        LC_CHECK(t->cancel_ipc());
        LC_CHECK(t->state == ThreadState::Runnable);
        LC_CHECK(t->blocking_ep == nullptr && t->ipc_wait_cslot.is_null());
        LC_CHECK(!ep->has_recv_waiters());
        ASSERT_NO_LOCKS_HELD();

        // 4b. cancel_ipc on Notification
        auto notif_ref = CapSlotRefOf<RecvNotificationData>::try_from(notif_slot);
        LC_CHECK(notif_ref.has_value());
        {
            SpinlockGuard g_n(notif->state_lock());
            SpinlockGuard g_t(t->state_lock());
            t->state = ThreadState::BlockedOnNotif;
            t->blocking_notif = notif.get();
            {
                SpinlockGuard g_cdt(notif->cdt_lock(), "test_notif_wait_cdt");
                t->ipc_wait_cslot = RecvNotificationData::create_bound_notif_waiter(*notif_ref, t.get());
            }
            notif->add_waiter_locked(t.get());
        }
        LC_CHECK(t->cancel_ipc());
        LC_CHECK(t->state == ThreadState::Runnable);
        LC_CHECK(t->blocking_notif == nullptr && t->ipc_wait_cslot.is_null());
        LC_CHECK(!notif->has_waiters());
        ASSERT_NO_LOCKS_HELD();

        // 4c. SchedNode::detach_callee_link 2-phase relock
        auto s1_ref = CapSlotRefOf<SchedNodeData>::try_from(s1_slot);
        auto s2_ref = CapSlotRefOf<SchedNodeData>::try_from(s2_slot);
        LC_CHECK(s1_ref.has_value() && s2_ref.has_value());
        s1->callee_cslot = SchedNodeData::create_bound_callee_sched(*s2_ref, s1.get());
        s2->caller_cslot = SchedNodeData::create_bound_caller_sched(*s1_ref, s2.get());
        s1->attach_prelinked_callee(s2.get());
        s1->detach_callee_link();
        LC_CHECK(s1->get_callee() == nullptr && s2->get_caller() == nullptr);
        LC_CHECK(s1->callee_cslot.is_null() && s2->caller_cslot.is_null());
        ASSERT_NO_LOCKS_HELD();

        // 4d. Thread::detach_own_sched_binding 2-phase relock
        auto t_ref = CapSlotRefOf<TcbData>::try_from(t_slot);
        LC_CHECK(t_ref.has_value());
        t->own_sched_cslot = SchedNodeData::create_bound_own_sched(*s1_ref, t.get());
        s1->tcb_cslot = TcbData::create_bound_sched_tcb(*t_ref, s1.get());
        t->own_sched = s1.get();
        t->detach_own_sched_binding();
        LC_CHECK(t->own_sched == nullptr && t->own_sched_cslot.is_null() && s1->tcb_cslot.is_null());
        ASSERT_NO_LOCKS_HELD();

        // 4e. Multi-batch Revoke (> REVOKE_BATCH_CAPACITY)
        constexpr std::size_t MANY = REVOKE_BATCH_CAPACITY + 8;
        CapSlot children[MANY]{};
        for (std::size_t i = 0; i < MANY; ++i) {
            auto d = ep_slot.derive(CapRights::ALL);
            LC_CHECK(d.has_value());
            children[i] = std::move(*d);
        }
        ep_slot.revoke_children();
        for (std::size_t i = 0; i < MANY; ++i) {
            LC_CHECK(children[i].is_clean_null());
        }
        ASSERT_NO_LOCKS_HELD();

        s2_slot.reset();
        s1_slot.reset();
        t_slot.reset();
        notif_slot.reset();
        ep_slot.reset();
        s2.reset();
        s1.reset();
        t.reset();
        notif.reset();
        ep.reset();
    }

    // 5. RamObject::reset() resetting_ guard & inflight frame shootdown symmetry
    {
        LC_CHECK(test_ram->reset() == 0);
        RefPtr<RamObject> guard_ram = test_ram->slice(2);
        LC_CHECK(guard_ram != nullptr);
        LC_CHECK(guard_ram->try_begin_reset());
        LC_CHECK(!guard_ram->try_begin_reset());
        LC_CHECK(guard_ram->reset() == SYS_ERR_BUSY);
        LC_CHECK(!guard_ram->retype_endpoint());
        LC_CHECK(!guard_ram->slice(1));
        guard_ram.reset();
        LC_CHECK(test_ram->reset() == 0);
    }
    {
        LC_CHECK(inflight_frame_shootdown_count() == 0);
        begin_inflight_frame_shootdown();
        LC_CHECK(inflight_frame_shootdown_count() == 1);
        end_inflight_frame_shootdown();
        LC_CHECK(inflight_frame_shootdown_count() == 0);
    }

    return LifecycleTestResult{};
}

} // namespace oz
