#pragma once

#include "tests/lifecycle/LifecycleTestSupport.hpp"
#include "core/cap/Capability.hpp"
#include "core/cap/CapOperations.hpp"
#include "core/mem/PageTableObject.hpp"
#include "core/mem/IOPageTableObject.hpp"
#include "core/mem/RamObject.hpp"
#include "core/device/DeviceManager.hpp"
#include "core/device/IRQDispatch.hpp"
#include "core/ipc/Endpoint.hpp"
#include "core/ipc/Notification.hpp"
#include "core/sched/Thread.hpp"
#include "core/sched/Scheduler.hpp"
#include "hardware/IOMMU.hpp"
#include "hardware/x86_64.hpp"
#include "memory/IFrameManager.hpp"
#include "utils/ScopeExit.hpp"
#include "utils/Spinlock.hpp"
#include "utils/Unaligned.hpp"
#include "utils/utils.hpp"
#include <oz/Result.hpp>
#include <bit>
#include <cstdint>
// ozlib's <bits/exception_helper.hpp> leaves msg unused under -fno-exceptions
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include <optional>
#pragma GCC diagnostic pop

namespace oz {

[[gnu::noinline]] inline LifecycleTestResult test_ipc_and_memory_lifecycle(RamObject* test_ram) {
    constexpr const char* suite_name = "ipc_and_memory";

    // -------------------------------------------------------------------------
    // Test 3: RamObject Slice, Reset, and child reparent on last cap delete
    // -------------------------------------------------------------------------
    {
        CapSlot sub_cap2;
        RefPtr<RamObject> sub_ram_ref = test_ram->slice(4);
        LC_CHECK_FALSE(!sub_ram_ref);
        RamObject* sub_ram = sub_ram_ref.get();
        CapSlot sub_cap1 = CapSlot::create<RamData>(
            test_ram->children_root_ptr(),
            CapRights::for_ram(SlotRights::ALL, CommRights::ALL, ObjectRights::Ram::ALL),
            std::move(sub_ram_ref));
        auto sub_cap2_opt = sub_cap1.derive();
        LC_CHECK_FALSE(!sub_cap2_opt);
        sub_cap2 = std::move(*sub_cap2_opt);

        PhysFrame fphys{};
        LC_CHECK_FALSE(!sub_ram->alloc_back_pages(1, fphys));
        CapSlot frame_in_sub = CapSlot::create<FrameData>(
            sub_ram->children_root_ptr(), CapRights::ALL, fphys.raw(), 1u, 0u,
            RefPtr<PciDeviceEntry>{}, ref_from_this(sub_ram));

        // Delete original sub_cap1: sub_ram stays alive via sub_cap2
        sub_cap1.reset();
        LC_CHECK_FALSE(!sub_cap1.is_null() || sub_cap2.is_null());
        // sub_ram ref_count: test_ram RamMember (+0, owned via live_child_count), sub_cap2 (+1), frame_in_sub.owner_ram (+1)
        LC_CHECK_FALSE(sub_ram->get_ref_count() != 2);

        // Delete last sub_cap2: sub_ram stays alive while frame_in_sub holds owner_ram
        sub_cap2.reset();
        LC_CHECK_FALSE(!sub_cap2.is_null());
        LC_CHECK_FALSE(frame_in_sub.is_null());
        LC_CHECK_FALSE(sub_ram->get_ref_count() != 1);

        // test_ram->reset() cascades through sub_ram's RamMember -> children_root_ -> frame_in_sub
        test_ram->reset();
        LC_CHECK_FALSE(!frame_in_sub.is_null());
        LC_CHECK_FALSE(test_ram->front_offset() != 0 || test_ram->remaining_pages() != 32);
    }


    // -------------------------------------------------------------------------
    // Test 4: Shadow-Slot 32KB PageTableObject + Copy-Delete preservation
    // -------------------------------------------------------------------------
    {
        RefPtr<PageTableObject> pd_ref = test_ram->retype_pagetable(2);
        RefPtr<PageTableObject> pt_ref = test_ram->retype_pagetable(1);
        LC_CHECK_FALSE(!pd_ref || !pt_ref);
        PageTableObject* pd = pd_ref.get();
        PageTableObject* pt = pt_ref.get();
        LC_CHECK_FALSE((pd->phys_addr().raw() & PAGE_MASK) != 0);
        LC_CHECK_FALSE((pt->phys_addr().raw() & PAGE_MASK) != 0);

        CapSlot pt_cap_copy;
        CapSlot pt_cap = CapSlot::create<PageTableData>(test_ram->children_root_ptr(), CapType::PageTable, CapRights::ALL, std::move(pt_ref));

        LC_CHECK_FALSE(pd->map_child_table(10, &pt_cap) != 0);
        LC_CHECK_FALSE(pt->get_ref_count() != 2);
        LC_CHECK_FALSE(!(*pd->hw_table())[10].isPresent());
        LC_CHECK_FALSE(!pd->table_shadow_slots()[10].is_pt_table_shadow());
        LC_CHECK_FALSE(pd->table_shadow_slots()[10].pt_shadow_index() != 10);

        // Copy + Delete original pt_cap: mapping in pd must survive!
        auto pt_cap_copy_opt = pt_cap.derive();
        LC_CHECK_FALSE(!pt_cap_copy_opt);
        pt_cap_copy = std::move(*pt_cap_copy_opt);
        pt_cap.reset();
        LC_CHECK_FALSE(!pt_cap.is_null() || !(*pd->hw_table())[10].isPresent());

        // Map a multi-page frame at offset 1
        CapSlot f_copy;
        PhysFrame fp{};
        LC_CHECK_FALSE(!test_ram->alloc_back_pages(2, fp));
        CapSlot f_orig = CapSlot::create<FrameData>(test_ram->children_root_ptr(), CapRights::ALL, fp.raw(), 2u);

        LC_CHECK_FALSE(pt->map_frame(3, &f_orig, 1, 0x01) != 0);
        LC_CHECK_FALSE(!(*pt->hw_table())[3].isPresent());
        LC_CHECK_FALSE((*pt->hw_table())[3].getAddress() != fp.raw() + PAGE_SIZE);
        LC_CHECK_FALSE(!pt->frame_shadow_slots()[3].is_pt_frame_shadow());
        LC_CHECK_FALSE(pt->frame_shadow_slots()[3].pt_shadow_index() != 3);

        // Copy + Delete f_orig: frame mapping in pt must survive!
        auto f_copy_opt = f_orig.derive();
        LC_CHECK_FALSE(!f_copy_opt);
        f_copy = std::move(*f_copy_opt);
        f_orig.reset();
        LC_CHECK_FALSE(!f_orig.is_null() || !(*pt->hw_table())[3].isPresent());

        // Verify validate_index() boundary rejection & ShadowedPagingOps error paths on CPU page tables
        RefPtr<PageTableObject> pml4_ref = test_ram->retype_pagetable(4);
        LC_CHECK_FALSE(!pml4_ref);
        PageTableObject* pml4 = pml4_ref.get();
        CapSlot pd_cap_for_bounds = CapSlot::create<PageTableData>(
            test_ram->children_root_ptr(), CapType::PageTable, CapRights::ALL, pd_ref);
        LC_CHECK_FALSE(pml4->map_child_table(256, &pd_cap_for_bounds) != SYS_ERR_INVALID);
        LC_CHECK_FALSE(pml4->unmap_entry(256) != SYS_ERR_INVALID);
        pd_cap_for_bounds.reset();
        LC_CHECK_FALSE(pd->map_child_table(512, &pt_cap) != SYS_ERR_INVALID);
        LC_CHECK_FALSE(pd->unmap_entry(512) != SYS_ERR_INVALID);
        LC_CHECK_FALSE(pt->map_frame(512, &f_copy, 0, 0x01) != SYS_ERR_INVALID);
        LC_CHECK_FALSE(pt->unmap_entry(512) != SYS_ERR_INVALID);
        LC_CHECK_FALSE(pt->unmap_entry(4) != SYS_ERR_INVALID);

        // Test explicit Unmap on pd & pt
        LC_CHECK_FALSE(pt->unmap_entry(3) != 0);
        LC_CHECK_FALSE((*pt->hw_table())[3].isPresent());
        LC_CHECK_FALSE(pt->unmap_entry(3) != SYS_ERR_INVALID);

        LC_CHECK_FALSE(pd->unmap_entry(10) != 0);
        LC_CHECK_FALSE((*pd->hw_table())[10].isPresent());
        LC_CHECK_FALSE(pt->get_ref_count() != 1);
        LC_CHECK_FALSE(pd->table_shadow_slots()[10].is_pt_table_shadow());

        // Destroy pd, pt, f_copy via test_ram->reset() (release stack pml4_ref first!)
        pml4_ref.reset();
        CapSlot pd_cap = CapSlot::create<PageTableData>(test_ram->children_root_ptr(), CapType::PageTable, CapRights::ALL, std::move(pd_ref));
        test_ram->reset();
        LC_CHECK_FALSE(!pd_cap.is_null() || !pt_cap_copy.is_null() || !f_copy.is_null());
    }


    // -------------------------------------------------------------------------
    // Test 5: Double-ended RamObject front/back allocation, boundaries & reset
    // -------------------------------------------------------------------------
    {
        RefPtr<Notification> n1 = test_ram->retype_notification();
        RefPtr<Endpoint> ep1 = test_ram->retype_endpoint();
        RefPtr<SchedNode> b1 = test_ram->retype_sched_node();
        RefPtr<CNode> cn1 = test_ram->retype_cnode(2);
        RefPtr<TCB> t1 = test_ram->retype_tcb();
        RefPtr<PageTableObject> pt1 = test_ram->retype_pagetable(1);
        LC_CHECK_FALSE(!n1 || !ep1 || !b1 || !cn1 || !t1 || !pt1);
        LC_CHECK_FALSE(test_ram->front_offset() == 0);

        CapSlot n_cap = CapSlot::create<RecvNotificationData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(n1));
        CapSlot ep_cap = CapSlot::create<RecvEndpointData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(ep1));
        CapSlot b_cap = CapSlot::create<SchedNodeData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(b1));
        CapSlot cn_cap = CapSlot::create<CNodeData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(cn1));
        CapSlot t_cap = CapSlot::create<TcbData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(t1));
        CapSlot pt_cap = CapSlot::create<PageTableData>(test_ram->children_root_ptr(), CapType::PageTable, CapRights::ALL, std::move(pt1));

        PhysFrame fp{};
        LC_CHECK_FALSE(!test_ram->alloc_back_pages(1, fp));
        CapSlot fr_cap = CapSlot::create<FrameData>(test_ram->children_root_ptr(), CapRights::ALL, fp.raw(), 1u);
        // front_offset_ < 4096 (1 page), back used 5 (PT) + 1 (Frame) = 6 pages -> remaining = 25 pages
        LC_CHECK_FALSE(test_ram->remaining_pages() != 25);

        test_ram->reset();
        LC_CHECK_FALSE(!n_cap.is_null() || !ep_cap.is_null() || !b_cap.is_null() ||
            !cn_cap.is_null() || !t_cap.is_null() || !pt_cap.is_null() || !fr_cap.is_null());
        LC_CHECK_FALSE(test_ram->front_offset() != 0 || test_ram->remaining_pages() != 32);

        // Overflow & 1-page Slice(0) non-pollution boundary checks
        PhysFrame dummy_phys{};
        LC_CHECK_FALSE(test_ram->alloc_back_pages(1ULL << 52, dummy_phys) != nullptr);
        LC_CHECK_FALSE(test_ram->slice(1ULL << 52));
        LC_CHECK_FALSE(test_ram->front_offset() != 0 || test_ram->remaining_pages() != 32);

        RefPtr<RamObject> one_page_ref = test_ram->slice(1);
        LC_CHECK_FALSE(!one_page_ref);
        RamObject* one_page = one_page_ref.get();
        CapSlot one_page_cap = CapSlot::create<RamData>(
            test_ram->children_root_ptr(),
            CapRights::for_ram(SlotRights::ALL, CommRights::ALL, ObjectRights::Ram::ALL),
            std::move(one_page_ref));
        LC_CHECK_FALSE(one_page->slice(0));
        LC_CHECK_FALSE(one_page->front_offset() != 0 || one_page->remaining_pages() != 1);
        LC_CHECK_FALSE(!one_page->alloc_back_pages(1, dummy_phys));

        test_ram->reset();
        LC_CHECK_FALSE(!one_page_cap.is_null() || test_ram->front_offset() != 0 || test_ram->remaining_pages() != 32);
    }


    // -------------------------------------------------------------------------
    // Test 5b: Unified TCB/Thread layout, CallNode multiple inheritance & get_pml4_phys
    // -------------------------------------------------------------------------
    {
        RefPtr<Thread> t_ref = test_ram->retype_tcb();
        RefPtr<PageTableObject> pt4_ref = test_ram->retype_pagetable(4);
        LC_CHECK_FALSE(!t_ref || !pt4_ref);
        Thread* t = t_ref.get();
        PageTableObject* pt4 = pt4_ref.get();
        LC_CHECK_FALSE(t->kind() != KernelObjectKind::TCB || t->get_ref_count() != 1);
        LC_CHECK_FALSE(t->get_pml4_phys() != PhysFrame::null());

        CallNode* cn = static_cast<CallNode*>(t);
        LC_CHECK_FALSE(reinterpret_cast<std::uintptr_t>(cn) == reinterpret_cast<std::uintptr_t>(t));
        LC_CHECK_FALSE(as_thread(cn) != t || as_thread(static_cast<CallNode*>(nullptr)) != nullptr);

        CapSlot pt_cap = CapSlot::create<PageTableData>(test_ram->children_root_ptr(), CapType::VSpace, CapRights::ALL, std::move(pt4_ref));
        CapSlot t_cap = CapSlot::create<TcbData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(t_ref));

        auto pt_cap_ref = CapSlotRefOf<PageTableData>::try_from(pt_cap);
        LC_CHECK_FALSE(!pt_cap_ref);
        t->vspace_cslot = PageTableData::create_bound_vspace(*pt_cap_ref, t);
        LC_CHECK_FALSE(t->vspace_cslot.type() != CapType::BoundThreadVSpace);
        LC_CHECK_FALSE(t->get_pml4_phys() != pt4->phys_addr());

        t->vspace_cslot.reset();
        LC_CHECK_FALSE(t->get_pml4_phys() != PhysFrame::null());

        test_ram->reset();
    }


    // -------------------------------------------------------------------------
    // Test 6: RecvEndpoint / SendEndpoint CDT hierarchy & partial revoke
    // -------------------------------------------------------------------------
    {
        CapSlot root_slot = CapSlot::create<FrameData>(nullptr, CapRights::ALL, 0x10000000u, 4u);
        Endpoint ep;
        CapSlot recv_slot = root_slot.create_child<RecvEndpointData>(CapRights::ALL, retain_embedded(&ep));

        LC_CHECK_FALSE(ep.get_ref_count() != 2);

        CapSlot recv_replica;
        auto recv_replica_opt = recv_slot.derive();
        LC_CHECK_FALSE(!recv_replica_opt);
        recv_replica = std::move(*recv_replica_opt);
        LC_CHECK_FALSE(ep.get_ref_count() != 3);

        CapSlot send_slot1 = recv_slot.create_child<SendEndpointData>(CapRights::ALL, retain_embedded(&ep), 100ULL, 0ULL);
        LC_CHECK_FALSE(ep.get_ref_count() != 4);

        CapSlot send_child1;
        auto send_child1_opt = send_slot1.derive();
        LC_CHECK_FALSE(!send_child1_opt);
        send_child1 = std::move(*send_child1_opt);
        LC_CHECK_FALSE(ep.get_ref_count() != 5);

        CapSlot send_from_replica = recv_replica.create_child<SendEndpointData>(CapRights::ALL, retain_embedded(&ep), 200ULL, 0ULL);
        LC_CHECK_FALSE(ep.get_ref_count() != 6);

        recv_replica.revoke_children();
        LC_CHECK_FALSE(!send_from_replica.is_null() || recv_replica.is_null());
        LC_CHECK_FALSE(ep.get_ref_count() != 5);

        send_slot1.revoke_children();
        LC_CHECK_FALSE(!send_child1.is_null() || send_slot1.is_null());
        LC_CHECK_FALSE(ep.get_ref_count() != 4);

        recv_slot.revoke_children();
        LC_CHECK_FALSE(!send_slot1.is_null() || !recv_replica.is_null());
        LC_CHECK_FALSE(ep.get_ref_count() != 2);

        recv_slot.reset();
        LC_CHECK_FALSE(!recv_slot.is_null() || ep.get_ref_count() != 1);
    }


    // -------------------------------------------------------------------------
    // Test 9: IOPageTableObject + IoPtShadow CDT lifecycle & create_bound_ioas
    // -------------------------------------------------------------------------
    {
        test_ram->reset();
        IommuGroupEntry dummy_group{};
        BoundIoasSlot bind_iopt_slot;
        RefPtr<IOPageTableObject> iopt_root_ref = test_ram->retype_io_pagetable(2);
        RefPtr<IOPageTableObject> iopt_l1_ref   = test_ram->retype_io_pagetable(1);
        PhysFrame dma_phys{};
        LC_CHECK_FALSE(!iopt_root_ref || !iopt_l1_ref || !test_ram->alloc_back_pages(1, dma_phys, true));
        IOPageTableObject* iopt_root = iopt_root_ref.get();
        IOPageTableObject* iopt_l1   = iopt_l1_ref.get();

        constexpr CapRights iopt_all = CapRights::for_io_pagetable(SlotRights::ALL, CommRights::ALL, ObjectRights::IOPageTable::ALL);
        CapSlot iopt_root_slot = CapSlot::create<IOPageTableData>(test_ram->children_root_ptr(), iopt_all, std::move(iopt_root_ref));
        CapSlot iopt_l1_slot = CapSlot::create<IOPageTableData>(test_ram->children_root_ptr(), iopt_all, std::move(iopt_l1_ref));
        CapSlot dma_frame_slot = CapSlot::create<FrameData>(test_ram->children_root_ptr(), CapRights::ALL, dma_phys.raw(), 1u);

        LC_CHECK_FALSE(iopt_root->map_child_table(511, &iopt_l1_slot) != 0);
        LC_CHECK_FALSE(iopt_l1->map_frame(511, &dma_frame_slot, 0, IoMapFrameFlags::WRITE) != 0);
        LC_CHECK_FALSE(!(*iopt_root->hw_table())[511].isPresent());
        LC_CHECK_FALSE(!(*iopt_l1->hw_table())[511].isPresent());
        auto iopt_root_ref_slot = CapSlotRefOf<IOPageTableData>::try_from(iopt_root_slot);
        LC_CHECK_FALSE(!iopt_root_ref_slot);
        LC_CHECK_FALSE(!iopt_root->acquire_domain_id_for_bind());
        LC_CHECK_FALSE(iopt_root->bound_group_count() != 1);
        bind_iopt_slot = IOPageTableData::create_bound_ioas(*iopt_root_ref_slot, &dummy_group);
        LC_CHECK_FALSE(bind_iopt_slot.type() != CapType::BoundIommuGroupIoas || bind_iopt_slot.get()->owner != &dummy_group);

        // Verify IOPageTableObject validate_index() boundary rejection & ShadowedPagingOps error paths
        LC_CHECK_FALSE(iopt_root->map_child_table(512, &iopt_l1_slot) != SYS_ERR_INVALID);
        LC_CHECK_FALSE(iopt_root->map_child_table(511, &iopt_l1_slot) != SYS_ERR_BUSY);
        LC_CHECK_FALSE(iopt_root->unmap_entry(512) != SYS_ERR_INVALID);
        LC_CHECK_FALSE(iopt_root->unmap_entry(0) != SYS_ERR_INVALID);
        LC_CHECK_FALSE(iopt_l1->map_frame(512, &dma_frame_slot, 0, IoMapFrameFlags::WRITE) != SYS_ERR_INVALID);
        LC_CHECK_FALSE(iopt_l1->map_frame(511, &dma_frame_slot, 0, IoMapFrameFlags::WRITE) != SYS_ERR_BUSY);
        LC_CHECK_FALSE(iopt_l1->unmap_entry(0) != SYS_ERR_INVALID);

        dma_frame_slot.revoke_children();
        LC_CHECK_FALSE((*iopt_l1->hw_table())[511].isPresent());
        dma_frame_slot.reset();

        bind_iopt_slot.reset();
        LC_CHECK_FALSE(iopt_root->bound_group_count() != 0);
        iopt_l1_slot.revoke_children();
        LC_CHECK_FALSE((*iopt_root->hw_table())[511].isPresent());
        iopt_l1_slot.reset();

        iopt_root_slot.reset();
        test_ram->reset();
    }


    // -------------------------------------------------------------------------
    // Test 15: Bound*WaiterData retention, revoke cancel, delete reparent & detach
    // -------------------------------------------------------------------------
    {
        // 15a. BoundSendWaiterData: refcount +1, cap_count unchanged, revoke cancels, delete reparents, detach frees
        {
            Thread wt(0);
            Endpoint ep{};
            CapSlot send_parent = CapSlot::create<SendEndpointData>(
                nullptr, CapRights::ALL, retain_embedded(&ep), 0x11ULL, 0ULL);
            auto send_child = send_parent.derive();
            LC_CHECK_FALSE(!send_child);
            auto send_child_ref = CapSlotRefOf<SendEndpointData>::try_from(*send_child);
            LC_CHECK_FALSE(!send_child_ref);

            const std::uint32_t rc_before = ep.get_ref_count();

            wt.state = ThreadState::BlockedOnCall;
            wt.blocking_ep = &ep;
            wt.ipc_wait_cslot = SendEndpointData::create_bound_send_waiter(*send_child_ref, &wt);
            ep.add_send_waiter(&wt);

            LC_CHECK_FALSE(wt.ipc_wait_cslot.type() != CapType::BoundSendWaiter);
            LC_CHECK_FALSE(ep.get_ref_count() != rc_before + 1);

            // Delete child -> reparented to send_parent, wait continues
            send_child->reset();
            LC_CHECK_FALSE(wt.state != ThreadState::BlockedOnCall || wt.blocking_ep != &ep ||
                !ep.has_send_waiters() || wt.ipc_wait_cslot.is_null() ||
                wt.ipc_wait_cslot.cdt().resolve_parent() != send_parent.cdt().cdt_header());

            // Revoke send_parent -> cancels wait and releases waiter slot
            send_parent.revoke_children();
            LC_CHECK_FALSE(wt.state != ThreadState::Runnable || wt.blocking_ep != nullptr ||
                ep.has_send_waiters() || !wt.ipc_wait_cslot.is_null() ||
                ep.get_ref_count() != rc_before - 1);

            // detach_ipc_wait_state() releases ipc_wait_cslot without leak
            auto send_parent_ref = CapSlotRefOf<SendEndpointData>::try_from(send_parent);
            LC_CHECK_FALSE(!send_parent_ref);
            const std::uint32_t rc_detach = ep.get_ref_count();
            wt.state = ThreadState::BlockedOnCall;
            wt.blocking_ep = &ep;
            wt.ipc_wait_cslot = SendEndpointData::create_bound_send_waiter(*send_parent_ref, &wt);
            ep.add_send_waiter(&wt);
            LC_CHECK_FALSE(ep.get_ref_count() != rc_detach + 1);
            LC_CHECK_FALSE(!wt.detach_ipc_wait_state());
            LC_CHECK_FALSE(!wt.ipc_wait_cslot.is_null() || ep.has_send_waiters() || ep.get_ref_count() != rc_detach);
            send_parent.reset();
            LC_CHECK_FALSE(ep.get_ref_count() != 1);
        }

        // 15b. BoundRecvWaiterData: refcount +1, revoke cancels, delete reparents, detach frees
        {
            Thread wt(0);
            Endpoint ep{};
            CapSlot recv_parent = CapSlot::create<RecvEndpointData>(
                nullptr, CapRights::ALL, retain_embedded(&ep));
            auto recv_child = recv_parent.derive();
            LC_CHECK_FALSE(!recv_child);
            auto recv_child_ref = CapSlotRefOf<RecvEndpointData>::try_from(*recv_child);
            LC_CHECK_FALSE(!recv_child_ref);

            const std::uint32_t rc_before = ep.get_ref_count();

            wt.state = ThreadState::BlockedOnRecv;
            wt.blocking_ep = &ep;
            wt.ipc_wait_cslot = RecvEndpointData::create_bound_recv_waiter(*recv_child_ref, &wt);
            ep.add_recv_waiter(&wt);

            LC_CHECK_FALSE(wt.ipc_wait_cslot.type() != CapType::BoundRecvWaiter);
            LC_CHECK_FALSE(ep.get_ref_count() != rc_before + 1);

            recv_child->reset();
            LC_CHECK_FALSE(wt.state != ThreadState::BlockedOnRecv || wt.blocking_ep != &ep ||
                !ep.has_recv_waiters() || wt.ipc_wait_cslot.is_null() ||
                wt.ipc_wait_cslot.cdt().resolve_parent() != recv_parent.cdt().cdt_header());

            recv_parent.revoke_children();
            LC_CHECK_FALSE(wt.state != ThreadState::Runnable || wt.blocking_ep != nullptr ||
                ep.has_recv_waiters() || !wt.ipc_wait_cslot.is_null() ||
                ep.get_ref_count() != rc_before - 1);

            auto recv_parent_ref = CapSlotRefOf<RecvEndpointData>::try_from(recv_parent);
            LC_CHECK_FALSE(!recv_parent_ref);
            const std::uint32_t rc_detach = ep.get_ref_count();
            wt.state = ThreadState::BlockedOnRecv;
            wt.blocking_ep = &ep;
            wt.ipc_wait_cslot = RecvEndpointData::create_bound_recv_waiter(*recv_parent_ref, &wt);
            ep.add_recv_waiter(&wt);
            LC_CHECK_FALSE(ep.get_ref_count() != rc_detach + 1);
            LC_CHECK_FALSE(!wt.detach_ipc_wait_state());
            LC_CHECK_FALSE(!wt.ipc_wait_cslot.is_null() || ep.has_recv_waiters() || ep.get_ref_count() != rc_detach);
            recv_parent.reset();
            LC_CHECK_FALSE(ep.get_ref_count() != 1);
        }

        // 15c. BoundNotifWaiterData: refcount +1, revoke cancels, delete reparents, detach frees
        {
            Thread wt(0);
            Notification notif{};
            CapSlot notif_parent = CapSlot::create<RecvNotificationData>(
                nullptr, CapRights::ALL, retain_embedded(&notif));
            auto notif_child = notif_parent.derive();
            LC_CHECK_FALSE(!notif_child);
            auto notif_child_ref = CapSlotRefOf<RecvNotificationData>::try_from(*notif_child);
            LC_CHECK_FALSE(!notif_child_ref);

            const std::uint32_t rc_before = notif.get_ref_count();

            wt.state = ThreadState::BlockedOnNotif;
            wt.blocking_notif = &notif;
            wt.ipc_wait_cslot = RecvNotificationData::create_bound_notif_waiter(*notif_child_ref, &wt);
            notif.add_waiter(&wt);

            LC_CHECK_FALSE(wt.ipc_wait_cslot.type() != CapType::BoundNotifWaiter);
            LC_CHECK_FALSE(notif.get_ref_count() != rc_before + 1);

            notif_child->reset();
            LC_CHECK_FALSE(wt.state != ThreadState::BlockedOnNotif || wt.blocking_notif != &notif ||
                !notif.has_waiters() || wt.ipc_wait_cslot.is_null() ||
                wt.ipc_wait_cslot.cdt().resolve_parent() != notif_parent.cdt().cdt_header());

            notif_parent.revoke_children();
            LC_CHECK_FALSE(wt.state != ThreadState::Runnable || wt.blocking_notif != nullptr ||
                notif.has_waiters() || !wt.ipc_wait_cslot.is_null() ||
                notif.get_ref_count() != rc_before - 1);

            auto notif_parent_ref = CapSlotRefOf<RecvNotificationData>::try_from(notif_parent);
            LC_CHECK_FALSE(!notif_parent_ref);
            const std::uint32_t rc_detach = notif.get_ref_count();
            wt.state = ThreadState::BlockedOnNotif;
            wt.blocking_notif = &notif;
            wt.ipc_wait_cslot = RecvNotificationData::create_bound_notif_waiter(*notif_parent_ref, &wt);
            notif.add_waiter(&wt);
            LC_CHECK_FALSE(notif.get_ref_count() != rc_detach + 1);
            LC_CHECK_FALSE(!wt.detach_ipc_wait_state());
            LC_CHECK_FALSE(!wt.ipc_wait_cslot.is_null() || notif.has_waiters() || notif.get_ref_count() != rc_detach);
            notif_parent.reset();
            LC_CHECK_FALSE(notif.get_ref_count() != 1);
        }
    }

    // -------------------------------------------------------------------------
    // Test 20: IntrusiveWaiterQueue & Endpoint/Notification backpointer invariants (Issue 0122 B2)
    // -------------------------------------------------------------------------
    {
        IntrusiveWaiterQueue q{};
        Thread t1(0), t2(0), t3(0), t_other(0);

        LC_CHECK(q.empty() && !q.has_waiters() && q.peek() == nullptr);
        LC_CHECK(q.pop() == nullptr);
        LC_CHECK(!q.remove(&t1));
        LC_CHECK(!q.remove(nullptr));

        // FIFO order: push -> peek -> pop
        q.push(&t1);
        q.push(&t2);
        q.push(&t3);
        LC_CHECK(!q.empty() && q.has_waiters() && q.peek() == &t1);
        LC_CHECK(!q.remove(&t_other));
        LC_CHECK(q.pop() == &t1 && t1.next_waiter == nullptr);
        LC_CHECK(q.pop() == &t2 && t2.next_waiter == nullptr);
        LC_CHECK(q.pop() == &t3 && t3.next_waiter == nullptr);
        LC_CHECK(q.empty() && q.peek() == nullptr && q.pop() == nullptr);

        // remove head / middle / tail / single element
        q.push(&t1);
        q.push(&t2);
        q.push(&t3);
        LC_CHECK(q.remove(&t2) && t2.next_waiter == nullptr);
        LC_CHECK(q.peek() == &t1);
        LC_CHECK(q.remove(&t3) && t3.next_waiter == nullptr);
        LC_CHECK(q.peek() == &t1);
        LC_CHECK(q.remove(&t1) && t1.next_waiter == nullptr);
        LC_CHECK(q.empty() && q.peek() == nullptr);

        // remove head with remaining nodes, then re-push to ensure tail updated
        q.push(&t1);
        q.push(&t2);
        LC_CHECK(q.remove(&t1) && q.peek() == &t2);
        q.push(&t3);
        LC_CHECK(q.pop() == &t2);
        LC_CHECK(q.pop() == &t3);
        LC_CHECK(q.empty());

        // Endpoint wrappers maintain blocking_ep consistently
        Endpoint ep{};
        ep.add_recv_waiter(&t1);
        ep.add_recv_waiter(&t2);
        LC_CHECK(t1.blocking_ep == &ep && t2.blocking_ep == &ep);
        LC_CHECK(ep.pop_recv_waiter() == &t1 && t1.blocking_ep == nullptr);
        LC_CHECK(ep.remove_recv_waiter(&t2) && t2.blocking_ep == nullptr);
        LC_CHECK(!ep.has_recv_waiters());

        ep.add_send_waiter(&t1);
        ep.add_send_waiter(&t2);
        LC_CHECK(t1.blocking_ep == &ep && t2.blocking_ep == &ep);
        LC_CHECK(ep.remove_send_waiter(&t2) && t2.blocking_ep == nullptr);
        LC_CHECK(ep.pop_send_waiter() == &t1 && t1.blocking_ep == nullptr);
        LC_CHECK(!ep.has_send_waiters());

        // Notification wrappers maintain blocking_notif consistently
        Notification notif{};
        notif.add_waiter(&t1);
        notif.add_waiter(&t2);
        LC_CHECK(t1.blocking_notif == &notif && t2.blocking_notif == &notif);
        LC_CHECK(notif.pop_waiter() == &t1 && t1.blocking_notif == nullptr);
        LC_CHECK(notif.remove_waiter(&t2) && t2.blocking_notif == nullptr);
        LC_CHECK(!notif.has_waiters());
    }

    return LifecycleTestResult{};
}

} // namespace oz
