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

[[gnu::noinline]] inline LifecycleTestResult test_cap_binding_and_raii_hooks(RamObject* test_ram) {
    constexpr const char* suite_name = "cap_binding_and_raii";

    // -------------------------------------------------------------------------
    // Test 13: RefPtr, CapData RAII, Bound* CapType & CapSlot lifecycle (Issue 0119)
    // -------------------------------------------------------------------------
    {
        // Compile-time RefPtr invariants
        static_assert(sizeof(RefPtr<PageTableObject>) == 8);
        static_assert(alignof(RefPtr<PageTableObject>) == 8);
        static_assert(__is_standard_layout(RefPtr<PageTableObject>));
        static_assert(!__is_constructible(RefPtr<PageTableObject>, PageTableObject*));
        static_assert(__is_constructible(RefPtr<PageTableObject>, const RefPtr<PageTableObject>&));
        static_assert(__is_constructible(RefPtr<PageTableObject>, RefPtr<PageTableObject>&&));
        static_assert(__is_assignable(RefPtr<PageTableObject>&, const RefPtr<PageTableObject>&));
        static_assert(__is_assignable(RefPtr<PageTableObject>&, RefPtr<PageTableObject>&&));

        auto check_cloneable = []<typename T>(T*) consteval -> bool {
            return sizeof(T) == 32 && alignof(T) <= 8 && __is_standard_layout(T) &&
                   __is_constructible(T, T&&) &&
                   __is_constructible(T, const T&) &&
                   !__is_assignable(T&, const T&) &&
                   !__is_assignable(T&, T&&);
        };
        auto check_move_only = []<typename T>(T*) consteval -> bool {
            return sizeof(T) == 32 && alignof(T) <= 8 && __is_standard_layout(T) &&
                   __is_constructible(T, T&&) &&
                   !__is_constructible(T, const T&) &&
                   !__is_assignable(T&, const T&) &&
                   !__is_assignable(T&, T&&);
        };

        // 16 cloneable normal CapData types
        static_assert(check_cloneable(static_cast<FrameData*>(nullptr)));
        static_assert(check_cloneable(static_cast<PageTableData*>(nullptr)));
        static_assert(check_cloneable(static_cast<IOPageTableData*>(nullptr)));
        static_assert(check_cloneable(static_cast<RamData*>(nullptr)));
        static_assert(check_cloneable(static_cast<CNodeData*>(nullptr)));
        static_assert(check_cloneable(static_cast<TcbData*>(nullptr)));
        static_assert(check_cloneable(static_cast<SchedNodeData*>(nullptr)));
        static_assert(check_cloneable(static_cast<SendNotificationData*>(nullptr)));
        static_assert(check_cloneable(static_cast<IommuGroupData*>(nullptr)));
        static_assert(check_cloneable(static_cast<DeviceData*>(nullptr)));
        static_assert(check_cloneable(static_cast<IOPortData*>(nullptr)));
        static_assert(check_cloneable(static_cast<DeviceControlData*>(nullptr)));
        static_assert(check_cloneable(static_cast<RecvEndpointData*>(nullptr)));
        static_assert(check_cloneable(static_cast<SendEndpointData*>(nullptr)));
        static_assert(check_cloneable(static_cast<RecvNotificationData*>(nullptr)));
        static_assert(check_cloneable(static_cast<IRQHandlerData*>(nullptr)));

        // 13 move-only CapData types (PlaceholderData + 12 Bound*Data)
        static_assert(check_move_only(static_cast<PlaceholderData*>(nullptr)));
        static_assert(check_move_only(static_cast<BoundVSpaceData*>(nullptr)));
        static_assert(check_move_only(static_cast<BoundFaultEpData*>(nullptr)));
        static_assert(check_move_only(static_cast<BoundOwnSchedData*>(nullptr)));
        static_assert(check_move_only(static_cast<BoundCalleeSchedData*>(nullptr)));
        static_assert(check_move_only(static_cast<BoundCallerSchedData*>(nullptr)));
        static_assert(check_move_only(static_cast<BoundSchedTcbData*>(nullptr)));
        static_assert(check_move_only(static_cast<BoundIoasData*>(nullptr)));
        static_assert(check_move_only(static_cast<BoundDeviceIrqData*>(nullptr)));
        static_assert(check_move_only(static_cast<BoundIrqSchedData*>(nullptr)));
        static_assert(check_move_only(static_cast<BoundSendWaiterData*>(nullptr)));
        static_assert(check_move_only(static_cast<BoundRecvWaiterData*>(nullptr)));
        static_assert(check_move_only(static_cast<BoundNotifWaiterData*>(nullptr)));

        // Bound* CapTypes must NOT be exposed in to_retype_cap_type() or treated as internal CDT nodes
        constexpr CapType bound_types[] = {
            CapType::BoundThreadVSpace,
            CapType::BoundThreadFaultEp,
            CapType::BoundThreadOwnSched,
            CapType::BoundSchedCallee,
            CapType::BoundSchedCaller,
            CapType::BoundSchedTcb,
            CapType::BoundIommuGroupIoas,
            CapType::BoundDeviceIrq,
            CapType::BoundIrqSched,
            CapType::BoundSendWaiter,
            CapType::BoundRecvWaiter,
            CapType::BoundNotifWaiter,
        };
        for (CapType bt : bound_types) {
            LC_CHECK_FALSE(to_retype_cap_type(static_cast<std::uint32_t>(bt)) != CapType::Null);
            LC_CHECK_FALSE(!is_internal_cap_type(bt));
            CdtHeader hdr{};
            hdr.set_type(bt);
            LC_CHECK_FALSE(hdr.is_internal_cdt_node());
        }

        // RefPtr copy, move, self-assignment, and reset refcount symmetry
        {
            Endpoint ep{};
            LC_CHECK_FALSE(ep.get_ref_count() != 1);
            {
                RefPtr<Endpoint> p1 = retain_embedded(&ep);
                LC_CHECK_FALSE(ep.get_ref_count() != 2 || p1.get() != &ep);
                RefPtr<Endpoint> p2(p1);
                LC_CHECK_FALSE(ep.get_ref_count() != 3 || p2 != p1);
                RefPtr<Endpoint>& self_ref = p2;
                p2 = self_ref;
                LC_CHECK_FALSE(ep.get_ref_count() != 3 || p2.get() != &ep);
                p2 = static_cast<RefPtr<Endpoint>&&>(self_ref);
                LC_CHECK_FALSE(ep.get_ref_count() != 3 || p2.get() != &ep);
                RefPtr<Endpoint> p3(std::move(p2));
                LC_CHECK_FALSE(ep.get_ref_count() != 3 || p3.get() != &ep);
                p3.reset();
                LC_CHECK_FALSE(ep.get_ref_count() != 2 || p3 != nullptr);
            }
            LC_CHECK_FALSE(ep.get_ref_count() != 1);
        }

        // BoundFaultEpData hook symmetry & CapSlot::reset() idempotency
        {
            Thread fault_t(0);
            Endpoint fault_ep{};
            CapSlot send_ep_slot = CapSlot::create<SendEndpointData>(
                nullptr, CapRights::ALL, retain_embedded(&fault_ep), 0xBEEFULL, 0ULL);
            LC_CHECK_FALSE(fault_ep.get_ref_count() != 2);

            fault_t.fault_ep_mask = DEFAULT_FAULT_EP_MASK;
            auto send_ep_ref = CapSlotRefOf<SendEndpointData>::try_from(send_ep_slot);
            LC_CHECK_FALSE(!send_ep_ref);
            fault_t.fault_ep_cslot = SendEndpointData::create_bound_fault_ep(*send_ep_ref, &fault_t);
            LC_CHECK_FALSE(fault_t.fault_ep_cslot.type() != CapType::BoundThreadFaultEp);
            LC_CHECK_FALSE(fault_t.fault_ep_cslot.get()->owner != &fault_t);
            LC_CHECK_FALSE(fault_ep.get_ref_count() != 3);

            fault_t.fault_ep_cslot.reset();
            LC_CHECK_FALSE(!fault_t.fault_ep_cslot.is_null() || fault_t.fault_ep_mask != 0);
            LC_CHECK_FALSE(fault_ep.get_ref_count() != 2);

            // Idempotent reset on already-null slot
            fault_t.fault_ep_cslot.reset();
            send_ep_slot.reset();
            send_ep_slot.reset();
            LC_CHECK_FALSE(fault_ep.get_ref_count() != 1);
        }

        // IRQHandlerData copy/move preserves vector/handler and destruction does not reset bindings
        {
            Notification irq_n{};
            irq_n.add_ref();
            IRQHandler local_irq;
            local_irq.init(122);
            CapSlot notif_src = CapSlot::create<SendNotificationData>(
                nullptr, CapRights::ALL, retain_embedded(&irq_n), 0x1ULL, 0ULL);
            auto notif_src_ref = CapSlotRefOf<SendNotificationData>::try_from(notif_src);
            LC_CHECK_FALSE(!notif_src_ref);
            local_irq.irq_notif_cslot = SendNotificationData::create_bound_notif(*notif_src_ref, NotifMask{0x1ULL, 0});
            {
                IRQHandlerData src(0, &local_irq);
                IRQHandlerData copied(src);
                IRQHandlerData moved(std::move(src));
                LC_CHECK_FALSE(copied.handler != &local_irq || moved.handler != &local_irq ||
                    copied.vector != 0 || moved.vector != 0);
            }
            LC_CHECK_FALSE(local_irq.irq_notif_cslot.is_null() || irq_n.get_ref_count() != 4);
            local_irq.irq_notif_cslot.reset();
            notif_src.reset();
            (void)irq_n.release_ref();
        }
    }


    // -------------------------------------------------------------------------
    // Test 16: No implicit ref_count == 0 side effects (Issue 0135)
    // -------------------------------------------------------------------------
    {
        // 16a. IommuGroupEntry::release() to ref_count == 0 preserves ioas_cslot & fault_notif_cslot
        test_ram->reset();
        {
            IommuGroupEntry grp{};
            Notification fn{};
            fn.add_ref();
            RefPtr<IOPageTableObject> iopt_ref = test_ram->retype_io_pagetable(2);
            LC_CHECK_FALSE(!iopt_ref);
            CapSlot iopt_cap = CapSlot::create<IOPageTableData>(
                test_ram->children_root_ptr(),
                CapRights::for_io_pagetable(SlotRights::ALL, CommRights::ALL, ObjectRights::IOPageTable::ALL),
                std::move(iopt_ref));
            CapSlot notif_cap = CapSlot::create<SendNotificationData>(
                nullptr, CapRights::ALL, retain_embedded(&fn), 0x1ULL, 0ULL);
            auto iopt_r = CapSlotRefOf<IOPageTableData>::try_from(iopt_cap);
            auto notif_r = CapSlotRefOf<SendNotificationData>::try_from(notif_cap);
            LC_CHECK_FALSE(!iopt_r || !notif_r);

            grp.add_ref();
            LC_CHECK_FALSE(!(*iopt_r)->table->acquire_domain_id_for_bind());
            LC_CHECK_FALSE((*iopt_r)->table->bound_group_count() != 1);
            grp.ioas_cslot = IOPageTableData::create_bound_ioas(*iopt_r, &grp);
            grp.fault_notif_cslot = SendNotificationData::create_bound_notif(*notif_r, NotifMask{0x1ULL, 0});
            grp.release();
            LC_CHECK_FALSE(grp.ref_count != 0 || grp.ioas_cslot.is_null() || grp.fault_notif_cslot.is_null());

            // Explicit unbind / revoke cleans up
            LC_CHECK_FALSE(grp.unbind_ioas() != 0 || !grp.ioas_cslot.is_null());
            LC_CHECK_FALSE((*iopt_r)->table->bound_group_count() != 0);
            notif_cap.revoke_children();
            LC_CHECK_FALSE(!grp.fault_notif_cslot.is_null());
            notif_cap.reset();
            iopt_cap.reset();
            (void)fn.release_ref();
        }

        // 16b. PciDeviceEntry::release() to ref_count == 0 preserves irq_cslots[0]
        {
            PciDeviceEntry dev{};
            IRQHandler local_irq;
            local_irq.init(124);
            CapSlot irq_cap = CapSlot::create<IRQHandlerData>(
                nullptr, CapRights::ALL, 124ULL, &local_irq);
            auto irq_r = CapSlotRefOf<IRQHandlerData>::try_from(irq_cap);
            LC_CHECK_FALSE(!irq_r);

            dev.add_ref();
            dev.irq_cslots[0] = IRQHandlerData::create_bound_device_irq(*irq_r, &dev);
            dev.release();
            LC_CHECK_FALSE(dev.ref_count != 0 || dev.irq_cslots[0].is_null());

            irq_cap.revoke_children();
            LC_CHECK_FALSE(!dev.irq_cslots[0].is_null());
            irq_cap.reset();
        }

        // 16c. Thread::~Thread() does NOT auto-revoke ipc_send_slot children even with AUTOREVOKE flag
        {
            Notification n{};
            CapSlot parent_n = CapSlot::create<SendNotificationData>(
                nullptr, CapRights::ALL, retain_embedded(&n), 0x2ULL, 0ULL);
            CapSlot child_n{};
            {
                Thread temp_t(0);
                auto derived = parent_n.derive();
                LC_CHECK_FALSE(!derived);
                temp_t.ipc_send_slot = std::move(*derived);
                temp_t.ipc_has_send_cap = true;
                temp_t.ipc_send_flags = IPC_SEND_FLAG_AUTOREVOKE;
                auto grand = temp_t.ipc_send_slot.derive();
                LC_CHECK_FALSE(!grand);
                child_n = std::move(*grand);
            }
            LC_CHECK_FALSE(child_n.is_null() || child_n.cdt().resolve_parent() != parent_n.cdt().cdt_header());
            child_n.reset();
            parent_n.reset();
            LC_CHECK_FALSE(n.get_ref_count() != 1);
        }
    }

    // -------------------------------------------------------------------------
    // Test 19: rebind_cslot<SrcData> helper & call-site rebind invariants (Issue 0122 B1)
    // -------------------------------------------------------------------------
    {
        Notification n1{};
        Notification n2{};
        CapSlot sn1 = CapSlot::create<SendNotificationData>(
            nullptr, CapRights::ALL, retain_embedded(&n1), 0x1ULL, 0ULL);
        CapSlot sn2 = CapSlot::create<SendNotificationData>(
            nullptr, CapRights::ALL, retain_embedded(&n2), 0x2ULL, 0ULL);
        CapSlot wrong_type = CapSlot::create<FrameData>(nullptr, CapRights::ALL, 0x1000u, 1u);
        CapSlot empty_src{};
        SendNotifSlot dst{};

        // Initial bind n1
        LC_CHECK(rebind_cslot<SendNotificationData>(
            dst, &sn1, &SendNotificationData::create_bound_notif, NotifMask{0x1ULL, 0ULL}));
        LC_CHECK(!dst.is_null());
        LC_CHECK(dst.get()->notification.get() == &n1);
        LC_CHECK(dst.get()->mask[0] == 0x1ULL && dst.get()->mask[1] == 0ULL);
        LC_CHECK(n1.get_ref_count() == 3); // embedded + sn1 + dst

        // Wrong-type source must fail and preserve existing binding
        LC_CHECK(!rebind_cslot<SendNotificationData>(
            dst, &wrong_type, &SendNotificationData::create_bound_notif, NotifMask{0x4ULL, 0ULL}));
        LC_CHECK(!dst.is_null());
        LC_CHECK(dst.get()->notification.get() == &n1);
        LC_CHECK(n1.get_ref_count() == 3);

        // Rebind to n2 replaces n1 cleanly; non-zero cap mask on sn2 is preserved
        LC_CHECK(rebind_cslot<SendNotificationData>(
            dst, &sn2, &SendNotificationData::create_bound_notif, NotifMask{0x2ULL, 0x10ULL}));
        LC_CHECK(!dst.is_null());
        LC_CHECK(dst.get()->notification.get() == &n2);
        LC_CHECK(dst.get()->mask[0] == 0x2ULL && dst.get()->mask[1] == 0ULL);
        LC_CHECK(n1.get_ref_count() == 2); // embedded + sn1
        LC_CHECK(n2.get_ref_count() == 3); // embedded + sn2 + dst

        // Unmasked source cap applies default_mask
        CapSlot sn2_unmasked = CapSlot::create<SendNotificationData>(
            nullptr, CapRights::ALL, retain_embedded(&n2), 0ULL, 0ULL);
        LC_CHECK(rebind_cslot<SendNotificationData>(
            dst, &sn2_unmasked, &SendNotificationData::create_bound_notif, NotifMask{0x2ULL, 0x10ULL}));
        LC_CHECK(!dst.is_null());
        LC_CHECK(dst.get()->notification.get() == &n2);
        LC_CHECK(dst.get()->mask[0] == 0x2ULL && dst.get()->mask[1] == 0x10ULL);
        sn2_unmasked.reset();

        // Null-slot source unbinds and returns true
        LC_CHECK(rebind_cslot<SendNotificationData>(
            dst, &empty_src, &SendNotificationData::create_bound_notif, NotifMask{0x1ULL, 0ULL}));
        LC_CHECK(dst.is_null());
        LC_CHECK(n2.get_ref_count() == 2);

        // nullptr source also unbinds and returns true
        LC_CHECK(rebind_cslot<SendNotificationData>(
            dst, &sn1, &SendNotificationData::create_bound_notif, NotifMask{0x1ULL, 0ULL}));
        LC_CHECK(n1.get_ref_count() == 3);
        LC_CHECK(rebind_cslot<SendNotificationData>(
            dst, nullptr, &SendNotificationData::create_bound_notif, NotifMask{0x1ULL, 0ULL}));
        LC_CHECK(dst.is_null());
        LC_CHECK(n1.get_ref_count() == 2);

        // Endpoint::bind_notification & IRQHandler::setNotification wrappers
        Endpoint ep{};
        LC_CHECK(ep.bind_notification(&sn1, NotifMask{0x5ULL, 0ULL}));
        LC_CHECK(ep.get_bound_notification() == &n1);
        LC_CHECK(!ep.bind_notification(&wrong_type, NotifMask{0x5ULL, 0ULL}));
        LC_CHECK(ep.get_bound_notification() == &n1);
        LC_CHECK(ep.bind_notification(&sn2, NotifMask{0x6ULL, 0ULL}));
        LC_CHECK(ep.get_bound_notification() == &n2);
        LC_CHECK(ep.bind_notification(nullptr, NotifMask{}));
        LC_CHECK(ep.get_bound_notification() == nullptr);

        IRQHandler irq_h{};
        LC_CHECK(irq_h.setNotification(&sn1, NotifMask{0x8ULL, 0ULL}));
        LC_CHECK(irq_h.irq_notif_cslot.get() != nullptr && irq_h.irq_notif_cslot.get()->notification.get() == &n1);
        LC_CHECK(!irq_h.setNotification(&wrong_type, NotifMask{0x8ULL, 0ULL}));
        LC_CHECK(irq_h.irq_notif_cslot.get() != nullptr && irq_h.irq_notif_cslot.get()->notification.get() == &n1);
        LC_CHECK(irq_h.setNotification(&sn2, NotifMask{0x9ULL, 0ULL}));
        LC_CHECK(irq_h.irq_notif_cslot.get() != nullptr && irq_h.irq_notif_cslot.get()->notification.get() == &n2);
        LC_CHECK(irq_h.setNotification(nullptr, NotifMask{}));
        LC_CHECK(irq_h.irq_notif_cslot.is_null());

        wrong_type.reset();
        sn2.reset();
        sn1.reset();
        LC_CHECK(n1.get_ref_count() == 1 && n2.get_ref_count() == 1);
    }

    return LifecycleTestResult{};
}

} // namespace oz
