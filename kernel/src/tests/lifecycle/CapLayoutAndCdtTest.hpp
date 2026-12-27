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

[[gnu::noinline]] inline LifecycleTestResult test_cap_layout_and_cdt_invariants(RamObject& boot_ram, RamObject* test_ram) {
    constexpr const char* suite_name = "cap_layout_and_cdt";

    // -------------------------------------------------------------------------
    // Test 1: CdtHeader / CdtRoot / CdtLink / CdtLeaf / CdtNode / CapSlot / ObjectHeader invariants
    // -------------------------------------------------------------------------
    static_assert(sizeof(CdtHeader) == 8 && alignof(CdtHeader) == 8 &&
                  __is_standard_layout(CdtHeader) && __is_trivially_destructible(CdtHeader));
    static_assert(sizeof(CdtRoot) == 16 && alignof(CdtRoot) == 8 && __is_standard_layout(CdtRoot));
    static_assert(sizeof(CdtLink) == 24 && alignof(CdtLink) == 8 && __is_standard_layout(CdtLink));
    static_assert(sizeof(PageTableObject::TableShadow) == 32 && __is_standard_layout(PageTableObject::TableShadow));
    static_assert(sizeof(PageTableObject::FrameShadow) == 32 && __is_standard_layout(PageTableObject::FrameShadow));
    static_assert(sizeof(IOPageTableObject::IoShadow) == 32 && __is_standard_layout(IOPageTableObject::IoShadow));
    static_assert(sizeof(IOPageTableObject::FrameShadow) == 32 && __is_standard_layout(IOPageTableObject::FrameShadow));
    static_assert(sizeof(CdtNode) == 32 && __is_standard_layout(CdtNode));
    static_assert(sizeof(CapSlot) == 64 && alignof(CapSlot) == 64 && __is_standard_layout(CapSlot));
    static_assert(sizeof(ObjectHeader) == 64, "ObjectHeader must be exactly 64 bytes");
#ifndef OZ_LOCKDEP
    static_assert(sizeof(RamObject) == 120, "RamObject must be exactly 120 bytes without OZ_LOCKDEP");
    static_assert(sizeof(PageTableObject) == sizeof(ObjectHeader) + 32 + sizeof(PageTableObject::ShadowStorage),
                  "PageTableObject size mismatch without OZ_LOCKDEP");
    static_assert(sizeof(IOPageTableObject) == sizeof(ObjectHeader) + 16 + sizeof(IOPageTableObject::ShadowStorage),
                  "IOPageTableObject size mismatch without OZ_LOCKDEP");
#else
    static_assert(sizeof(RamObject) == 136, "RamObject must be exactly 136 bytes with OZ_LOCKDEP");
    static_assert(sizeof(PageTableObject) == sizeof(ObjectHeader) + 48 + sizeof(PageTableObject::ShadowStorage),
                  "PageTableObject size mismatch with OZ_LOCKDEP");
    static_assert(sizeof(IOPageTableObject) == sizeof(ObjectHeader) + 32 + sizeof(IOPageTableObject::ShadowStorage),
                  "IOPageTableObject size mismatch with OZ_LOCKDEP");
#endif
    static_assert(sizeof(IOPageTableData) == 32, "IOPageTableData must be 32 bytes");
    static_assert(sizeof(DeviceControlData) == 32, "DeviceControlData must be 32 bytes");
    static_assert(sizeof(CpuControlData) == 32, "CpuControlData must be 32 bytes");
    static_assert(sizeof(CpuCoreData) == 32, "CpuCoreData must be 32 bytes");
    static_assert(sizeof(BoundCpuBaseSchedData) == 32, "BoundCpuBaseSchedData must be 32 bytes");
    static_assert(sizeof(BoundLegacyIrqData) == 32, "BoundLegacyIrqData must be 32 bytes");
    static_assert(sizeof(IommuGroupData) == 32, "IommuGroupData must be 32 bytes");
    static_assert(sizeof(DeviceData) == 32, "DeviceData must be 32 bytes");
    static_assert(__is_standard_layout(ShadowSlotArray<PageTableObject::TableShadow>));
    static_assert(__is_standard_layout(ShadowSlotArray<PageTableObject::FrameShadow>));
    static_assert(__is_standard_layout(ShadowSlotArray<IOPageTableObject::IoShadow>));
    static_assert(__is_standard_layout(ShadowSlotArray<IOPageTableObject::FrameShadow>));

    static_assert(std::is_same_v<TCB, Thread>, "TCB must be an alias of Thread");

    // Verify ObjectHeader base offset == 0 for all 7 kernel object types
    {
        auto check_base = []<typename T>(T*) -> bool {
            T* p = reinterpret_cast<T*>(0x1000);
            return reinterpret_cast<std::uintptr_t>(static_cast<ObjectHeader*>(p)) == 0x1000;
        };
        LC_CHECK_FALSE(!check_base(static_cast<RamObject*>(nullptr)));
        LC_CHECK_FALSE(!check_base(static_cast<PageTableObject*>(nullptr)));
        LC_CHECK_FALSE(!check_base(static_cast<CNode*>(nullptr)));
        LC_CHECK_FALSE(!check_base(static_cast<Endpoint*>(nullptr)));
        LC_CHECK_FALSE(!check_base(static_cast<Notification*>(nullptr)));
        LC_CHECK_FALSE(!check_base(static_cast<SchedNode*>(nullptr)));
        LC_CHECK_FALSE(!check_base(static_cast<TCB*>(nullptr)));
        LC_CHECK_FALSE(!check_base(static_cast<IOPageTableObject*>(nullptr)));
    }

    // Verify CdtHeader / CdtRoot / CdtLeaf / CdtNode layout & CapType rules
    {
        CdtRoot anchor{};
        LC_CHECK_FALSE(!anchor.cdt_header()->is_cdt_root() || !anchor.cdt_header()->is_internal_cdt_node());
        LC_CHECK_FALSE(anchor.first_child() != nullptr);

        // Use aux >= 512 so RAII shadow release safely skips hw_from_shadow_node outside ShadowedTableBody
        PageTableObject::TableShadow pt_tbl_node =
            anchor.create_child_leaf<RefPtr<PageTableObject>>(CapType::PtTableShadow, 512, {});
        LC_CHECK_FALSE(pt_tbl_node.type() != CapType::PtTableShadow || !pt_tbl_node.is_pt_table_shadow() || pt_tbl_node.is_pt_frame_shadow());
        LC_CHECK_FALSE(!pt_tbl_node.is_internal_cdt_node() || pt_tbl_node.is_null_node() || !pt_tbl_node.is_shadow_node());
        LC_CHECK_FALSE(pt_tbl_node.pt_shadow_index() != 512);

        PageTableObject::FrameShadow pt_frame_node =
            anchor.create_child_leaf<FrameOwnerRef>(CapType::PtFrameShadow, 513, {});
        LC_CHECK_FALSE(pt_frame_node.type() != CapType::PtFrameShadow || !pt_frame_node.is_pt_frame_shadow() || pt_frame_node.is_pt_table_shadow());
        LC_CHECK_FALSE(!pt_frame_node.is_internal_cdt_node() || !pt_frame_node.is_shadow_node() || pt_frame_node.pt_shadow_index() != 513);

        CdtNode ram_node = CdtNode::create_rootless(CapType::RamRoot);
        LC_CHECK_FALSE(ram_node.type() != CapType::RamRoot || !ram_node.is_ram_root());
        LC_CHECK_FALSE(!ram_node.is_internal_cdt_node() || ram_node.is_null_node());

        CdtNode null_node{};
        LC_CHECK_FALSE(!null_node.is_null_node() || null_node.is_internal_cdt_node());
        LC_CHECK_FALSE(to_retype_cap_type(static_cast<std::uint32_t>(CapType::PtTableShadow)) != CapType::Null);
        LC_CHECK_FALSE(to_retype_cap_type(static_cast<std::uint32_t>(CapType::PtFrameShadow)) != CapType::Null);
        LC_CHECK_FALSE(to_retype_cap_type(static_cast<std::uint32_t>(CapType::CdtRoot)) != CapType::Null);
        LC_CHECK_FALSE(to_retype_cap_type(static_cast<std::uint32_t>(CapType::RamRoot)) != CapType::Null);
        LC_CHECK_FALSE(to_retype_cap_type(static_cast<std::uint32_t>(CapType::IoPtShadow)) != CapType::Null);
        LC_CHECK_FALSE(to_retype_cap_type(static_cast<std::uint32_t>(CapType::IOPageTable)) != CapType::IOPageTable);
        LC_CHECK_FALSE(to_retype_cap_type(static_cast<std::uint32_t>(CapType::DeviceControl)) != CapType::Null);
        LC_CHECK_FALSE(to_retype_cap_type(static_cast<std::uint32_t>(CapType::CpuControl)) != CapType::Null);
        LC_CHECK_FALSE(to_retype_cap_type(static_cast<std::uint32_t>(CapType::CpuCore)) != CapType::Null);
        LC_CHECK_FALSE(to_retype_cap_type(static_cast<std::uint32_t>(CapType::BoundCpuBaseSched)) != CapType::Null);
        LC_CHECK_FALSE(to_retype_cap_type(static_cast<std::uint32_t>(CapType::BoundLegacyIrq)) != CapType::Null);
        LC_CHECK_FALSE(to_retype_cap_type(static_cast<std::uint32_t>(CapType::IommuGroup)) != CapType::Null);
        LC_CHECK_FALSE(to_retype_cap_type(static_cast<std::uint32_t>(CapType::Device)) != CapType::Null);
        LC_CHECK_FALSE(to_retype_cap_type(static_cast<std::uint32_t>(CapType::Ram)) != CapType::Null);
        LC_CHECK_FALSE(to_retype_cap_type(static_cast<std::uint32_t>(CapType::SendEndpoint)) != CapType::Null);

        LC_CHECK_FALSE(!is_internal_cap_type(CapType::PtTableShadow));
        LC_CHECK_FALSE(!is_internal_cap_type(CapType::RamRoot));
        LC_CHECK_FALSE(!is_internal_cap_type(CapType::IoPtShadow));
        LC_CHECK_FALSE(!is_internal_cap_type(CapType::PtFrameShadow));
        LC_CHECK_FALSE(!is_internal_cap_type(CapType::CdtRoot));
        LC_CHECK_FALSE(!is_internal_cap_type(CapType::RamMember));
        LC_CHECK_FALSE(!is_internal_cap_type(CapType::IoPtFrameShadow));
        LC_CHECK_FALSE(!is_internal_cap_type(static_cast<CapType>(0xFF)));
        LC_CHECK_FALSE(!is_internal_cap_type(CapType::Placeholder));
        LC_CHECK_FALSE(is_internal_cap_type(CapType::Null));
        LC_CHECK_FALSE(is_internal_cap_type(CapType::Frame));
        LC_CHECK_FALSE(is_internal_cap_type(CapType::IOPageTable));
        LC_CHECK_FALSE(is_internal_cap_type(CapType::DeviceControl));
        LC_CHECK_FALSE(is_internal_cap_type(CapType::CpuControl));
        LC_CHECK_FALSE(is_internal_cap_type(CapType::CpuCore));
        LC_CHECK_FALSE(!is_internal_cap_type(CapType::BoundCpuBaseSched));
        LC_CHECK_FALSE(!is_internal_cap_type(CapType::BoundLegacyIrq));
        LC_CHECK_FALSE(is_internal_cap_type(CapType::SendEndpoint));

        IOPageTableObject::IoShadow iopt_node =
            anchor.create_child_leaf<RefPtr<IOPageTableObject>>(CapType::IoPtShadow, 514, {});
        LC_CHECK_FALSE(!iopt_node.is_io_pt_shadow() || !iopt_node.is_shadow_node() || iopt_node.is_pt_table_shadow());
        LC_CHECK_FALSE(iopt_node.pt_shadow_index() != 514);

        // Compile-time CDT copy/move traits
        static_assert(!__is_constructible(CdtRoot, const CdtRoot&) && !__is_constructible(CdtRoot, CdtRoot&&));
        static_assert(!__is_assignable(CdtRoot&, const CdtRoot&) && !__is_assignable(CdtRoot&, CdtRoot&&));
        static_assert(__is_trivially_destructible(CdtRoot));
        static_assert(!__is_constructible(CdtLink, const CdtLink&) && __is_constructible(CdtLink, CdtLink&&));
        static_assert(!__is_assignable(CdtLink&, const CdtLink&) && __is_assignable(CdtLink&, CdtLink&&));
        static_assert(!__is_constructible(CdtNode, const CdtNode&) && __is_constructible(CdtNode, CdtNode&&));
        static_assert(!__is_assignable(CdtNode&, const CdtNode&) && __is_assignable(CdtNode&, CdtNode&&));
        static_assert(!__is_constructible(PageTableObject::TableShadow, const PageTableObject::TableShadow&) &&
                      __is_constructible(PageTableObject::TableShadow, PageTableObject::TableShadow&&));
        static_assert(!__is_assignable(PageTableObject::TableShadow&, const PageTableObject::TableShadow&) &&
                      __is_assignable(PageTableObject::TableShadow&, PageTableObject::TableShadow&&));

        // Compile-time CDT parent safety: CdtLink / CdtLeaf<T> must be rejected as parents
        auto can_create_child_node = []<typename P>(P*) consteval -> bool {
            return requires(P& p, CapType t) { p.create_child_node(t); };
        };
        auto can_create_child_leaf = []<typename P>(P*) consteval -> bool {
            return requires(P& p, CapType t, std::uint16_t a) { p.template create_child_leaf<void*>(t, a, nullptr); };
        };
        auto can_revoke_children = []<typename P>(P*) consteval -> bool {
            return requires(P& p) { p.revoke_children(); };
        };
        static_assert(can_create_child_node(static_cast<CdtRoot*>(nullptr)));
        static_assert(can_create_child_node(static_cast<CdtNode*>(nullptr)));
        static_assert(can_create_child_node(static_cast<CdtParentPtr*>(nullptr)));
        static_assert(!can_create_child_node(static_cast<CdtLink*>(nullptr)));
        static_assert(!can_create_child_node(static_cast<PageTableObject::TableShadow*>(nullptr)));
        static_assert(can_create_child_leaf(static_cast<CdtRoot*>(nullptr)));
        static_assert(can_create_child_leaf(static_cast<CdtNode*>(nullptr)));
        static_assert(can_create_child_leaf(static_cast<CdtParentPtr*>(nullptr)));
        static_assert(!can_create_child_leaf(static_cast<CdtLink*>(nullptr)));
        static_assert(!can_create_child_leaf(static_cast<PageTableObject::FrameShadow*>(nullptr)));
        static_assert(can_revoke_children(static_cast<CdtRoot*>(nullptr)));
        static_assert(can_revoke_children(static_cast<CdtNode*>(nullptr)));
        static_assert(!can_revoke_children(static_cast<CdtLink*>(nullptr)));
        static_assert(!can_revoke_children(static_cast<PageTableObject::FrameShadow*>(nullptr)));

        // Compile-time CDT header lock encapsulation & no raw flags overwrite
        auto has_flags_api = []<typename T>(T*) consteval -> bool {
            return requires(const T& t) { t.flags(); } || requires(T& t) { t.set_flags(0); };
        };
        auto has_slot_lock = []<typename T>(T*) consteval -> bool {
            return requires(T& t) { t.slot_lock(); };
        };
        auto has_cdt_lock = []<typename T>(T*) consteval -> bool {
            return requires(T& t) { t.cdt_lock(); };
        };
        static_assert(!has_flags_api(static_cast<CdtHeader*>(nullptr)));
        static_assert(!has_flags_api(static_cast<CdtLink*>(nullptr)));
        static_assert(!has_flags_api(static_cast<CdtNode*>(nullptr)));
        static_assert(has_slot_lock(static_cast<CapSlot*>(nullptr)));
        static_assert(!has_slot_lock(static_cast<CdtRoot*>(nullptr)));
        static_assert(!has_slot_lock(static_cast<CdtLink*>(nullptr)));
        static_assert(!has_slot_lock(static_cast<CdtNode*>(nullptr)));
        static_assert(!has_slot_lock(static_cast<PageTableObject::TableShadow*>(nullptr)));
        static_assert(!has_slot_lock(static_cast<BoundVSpaceSlot*>(nullptr)));
        static_assert(has_cdt_lock(static_cast<CdtRoot*>(nullptr)));
        static_assert(!has_cdt_lock(static_cast<CapSlot*>(nullptr)));
        static_assert(!has_cdt_lock(static_cast<CdtLink*>(nullptr)));
        static_assert(!has_cdt_lock(static_cast<CdtNode*>(nullptr)));

        // Runtime CapSlot::slot_lock() (CapSlot) + CdtRoot::cdt_lock() (CdtRoot) and move metadata preservation
        {
            CdtRoot lock_root{};
            CapSlot s1 = CapSlot::create<FrameData>(&lock_root, CapRights::ALL, 0x9000u, 1u);
            CapSlot s2 = CapSlot::create<FrameData>(&lock_root, CapRights::for_frame(SlotRights::DUPLICATE, CommRights::NONE, ObjectRights::Memory::READ), 0xA000u, 1u);
            {
                SpinlockGuard g_slot(s1.slot_lock(), "test_slot");
                SpinlockGuard g_cdt(lock_root.cdt_lock(), "test_cdt");
                LC_CHECK_FALSE(!s1.slot_lock().is_locked_debug() || !lock_root.cdt_lock().is_locked_debug());
            }
            {
                auto pair = lock_two_ordered(s2.slot_lock(), s1.slot_lock(), "two_slots");
                LC_CHECK_FALSE(!s1.slot_lock().is_locked_debug() || !s2.slot_lock().is_locked_debug());
            }
            CapSlot moved_s2 = std::move(s2);
            LC_CHECK_FALSE(!s2.is_clean_null());
            LC_CHECK_FALSE(moved_s2.type() != CapType::Frame || moved_s2.rights() != CapRights::for_frame(SlotRights::DUPLICATE, CommRights::NONE, ObjectRights::Memory::READ));
            LC_CHECK_FALSE(moved_s2.slot_lock().is_locked_debug() || s2.slot_lock().is_locked_debug());
            moved_s2.reset();
            s1.reset();
        }

        // CdtRoot insert, is_descendant_of, and revoke_children runtime check
        {
            CdtRoot root_anchor{};
            CapSlot f_parent = CapSlot::create<FrameData>(&root_anchor, CapRights::ALL, 0x7000u, 1u);
            CapSlot f_child = f_parent.create_child<FrameData>(CapRights::ALL, 0x8000u, 1u);
            LC_CHECK_FALSE(root_anchor.first_child() != f_parent.cdt().cdt_link());
            LC_CHECK_FALSE(!f_child.is_descendant_of(f_parent));
            LC_CHECK_FALSE(f_parent.is_descendant_of(f_child));
            root_anchor.revoke_children();
            LC_CHECK_FALSE(root_anchor.first_child() != nullptr || !f_parent.is_null() || !f_child.is_null());
        }

        // *Data::create_bound_* compile-time & runtime checks
        Thread dummy_thread(0);
        SchedNode dummy_sched;
        CNode dummy_cnode(1, nullptr);
        Endpoint dummy_ep;
        BoundOwnSchedSlot dst_sched_bind;
        CapSlot src_sched = CapSlot::create<SchedNodeData>(nullptr, CapRights::ALL, retain_embedded(&dummy_sched));
        CapSlot src_frame = CapSlot::create<FrameData>(nullptr, CapRights::ALL, 0x1000u, 1u);
        CapSlot src_cnode = CapSlot::create<CNodeData>(nullptr, CapRights::ALL, retain_embedded(&dummy_cnode));
        CapSlot src_ram = CapSlot::create<RamData>(nullptr, CapRights::for_ram(SlotRights::ALL, CommRights::ALL, ObjectRights::Ram::ALL), retain_embedded(&boot_ram));
        CapSlot src_recv = CapSlot::create<RecvEndpointData>(nullptr, CapRights::ALL, retain_embedded(&dummy_ep));

        // Compile-time factory signature negative & positive checks
        static_assert(std::is_same_v<decltype(PageTableData::create_bound_vspace(
            std::declval<CapSlotRefOf<PageTableData>&>(), static_cast<Thread*>(nullptr))), BoundVSpaceSlot>);
        static_assert(std::is_same_v<decltype(SendEndpointData::create_bound_fault_ep(
            std::declval<CapSlotRefOf<SendEndpointData>&>(), static_cast<Thread*>(nullptr))), BoundFaultEpSlot>);
        static_assert(std::is_same_v<decltype(SendEndpointData::create_bound_send_waiter(
            std::declval<CapSlotRefOf<SendEndpointData>&>(), static_cast<Thread*>(nullptr))), BoundSendWaiterSlot>);
        static_assert(std::is_same_v<decltype(RecvEndpointData::create_bound_recv_waiter(
            std::declval<CapSlotRefOf<RecvEndpointData>&>(), static_cast<Thread*>(nullptr))), BoundRecvWaiterSlot>);
        static_assert(std::is_same_v<decltype(RecvNotificationData::create_bound_notif_waiter(
            std::declval<CapSlotRefOf<RecvNotificationData>&>(), static_cast<Thread*>(nullptr))), BoundNotifWaiterSlot>);
        static_assert(std::is_same_v<decltype(SchedNodeData::create_bound_own_sched(
            std::declval<CapSlotRefOf<SchedNodeData>&>(), static_cast<Thread*>(nullptr))), BoundOwnSchedSlot>);
        static_assert(std::is_same_v<decltype(SchedNodeData::create_bound_callee_sched(
            std::declval<CapSlotRefOf<SchedNodeData>&>(), static_cast<SchedNode*>(nullptr))), BoundCalleeSchedSlot>);
        static_assert(std::is_same_v<decltype(SchedNodeData::create_bound_caller_sched(
            std::declval<CapSlotRefOf<SchedNodeData>&>(), static_cast<SchedNode*>(nullptr))), BoundCallerSchedSlot>);
        static_assert(std::is_same_v<decltype(TcbData::create_bound_sched_tcb(
            std::declval<CapSlotRefOf<TcbData>&>(), static_cast<SchedNode*>(nullptr))), BoundSchedTcbSlot>);
        static_assert(std::is_same_v<decltype(SchedNodeData::create_bound_irq_sched(
            std::declval<CapSlotRefOf<SchedNodeData>&>(), static_cast<IRQHandler*>(nullptr))), BoundIrqSchedSlot>);
        static_assert(std::is_same_v<decltype(IOPageTableData::create_bound_ioas(
            std::declval<CapSlotRefOf<IOPageTableData>&>(), static_cast<IommuGroupEntry*>(nullptr))), BoundIoasSlot>);
        static_assert(std::is_same_v<decltype(IRQHandlerData::create_bound_device_irq(
            std::declval<CapSlotRefOf<IRQHandlerData>&>(), static_cast<PciDeviceEntry*>(nullptr))), BoundDeviceIrqSlot>);
        static_assert(std::is_same_v<decltype(SendNotificationData::create_bound_notif(
            std::declval<CapSlotRefOf<SendNotificationData>&>(), NotifMask{})), SendNotifSlot>);

        auto can_call_vspace = []<typename S, typename O>(S*, O*) consteval -> bool {
            return requires(S& s, O* o) { PageTableData::create_bound_vspace(s, o); };
        };
        auto can_call_own_sched = []<typename S, typename O>(S*, O*) consteval -> bool {
            return requires(S& s, O* o) { SchedNodeData::create_bound_own_sched(s, o); };
        };
        auto can_call_callee_sched = []<typename S, typename O>(S*, O*) consteval -> bool {
            return requires(S& s, O* o) { SchedNodeData::create_bound_callee_sched(s, o); };
        };
        auto can_call_caller_sched = []<typename S, typename O>(S*, O*) consteval -> bool {
            return requires(S& s, O* o) { SchedNodeData::create_bound_caller_sched(s, o); };
        };
        auto can_call_sched_tcb = []<typename S, typename O>(S*, O*) consteval -> bool {
            return requires(S& s, O* o) { TcbData::create_bound_sched_tcb(s, o); };
        };
        auto can_call_irq_sched = []<typename S, typename O>(S*, O*) consteval -> bool {
            return requires(S& s, O* o) { SchedNodeData::create_bound_irq_sched(s, o); };
        };
        auto can_call_ioas = []<typename S, typename O>(S*, O*) consteval -> bool {
            return requires(S& s, O* o) { IOPageTableData::create_bound_ioas(s, o); };
        };
        auto can_call_notif = []<typename S, typename O>(S*, O*) consteval -> bool {
            return requires(S& s, O* o) { SendNotificationData::create_bound_notif(s, o); };
        };
        auto can_call_fault_ep = []<typename S, typename O>(S*, O*) consteval -> bool {
            return requires(S& s, O* o) { SendEndpointData::create_bound_fault_ep(s, o); };
        };
        auto can_call_send_waiter = []<typename S, typename O>(S*, O*) consteval -> bool {
            return requires(S& s, O* o) { SendEndpointData::create_bound_send_waiter(s, o); };
        };
        auto can_call_recv_waiter = []<typename S, typename O>(S*, O*) consteval -> bool {
            return requires(S& s, O* o) { RecvEndpointData::create_bound_recv_waiter(s, o); };
        };
        auto can_call_notif_waiter = []<typename S, typename O>(S*, O*) consteval -> bool {
            return requires(S& s, O* o) { RecvNotificationData::create_bound_notif_waiter(s, o); };
        };
        static_assert(!can_call_vspace(static_cast<CapSlotRefOf<SchedNodeData>*>(nullptr), static_cast<Thread*>(nullptr)));
        static_assert(!can_call_vspace(static_cast<CapSlotRefOf<const PageTableData>*>(nullptr), static_cast<Thread*>(nullptr)));
        static_assert(!can_call_vspace(static_cast<CapSlotRefOf<PageTableData>*>(nullptr), static_cast<SchedNode*>(nullptr)));
        static_assert(!can_call_own_sched(static_cast<CapSlotRefOf<SchedNodeData>*>(nullptr), static_cast<SchedNode*>(nullptr)));
        static_assert(!can_call_callee_sched(static_cast<CapSlotRefOf<SchedNodeData>*>(nullptr), static_cast<Thread*>(nullptr)));
        static_assert(!can_call_caller_sched(static_cast<CapSlotRefOf<SchedNodeData>*>(nullptr), static_cast<Thread*>(nullptr)));
        static_assert(!can_call_caller_sched(static_cast<CapSlotRefOf<const SchedNodeData>*>(nullptr), static_cast<SchedNode*>(nullptr)));
        static_assert(!can_call_caller_sched(static_cast<CapSlotRefOf<PageTableData>*>(nullptr), static_cast<SchedNode*>(nullptr)));
        static_assert(!can_call_sched_tcb(static_cast<CapSlotRefOf<TcbData>*>(nullptr), static_cast<Thread*>(nullptr)));
        static_assert(!can_call_sched_tcb(static_cast<CapSlotRefOf<const TcbData>*>(nullptr), static_cast<SchedNode*>(nullptr)));
        static_assert(!can_call_sched_tcb(static_cast<CapSlotRefOf<SchedNodeData>*>(nullptr), static_cast<SchedNode*>(nullptr)));
        static_assert(!can_call_irq_sched(static_cast<CapSlotRefOf<SchedNodeData>*>(nullptr), static_cast<Thread*>(nullptr)));
        static_assert(!can_call_ioas(static_cast<CapSlotRefOf<IOPageTableData>*>(nullptr), static_cast<IOPageTableObject*>(nullptr)));
        static_assert(!can_call_notif(static_cast<CapSlotRefOf<SendNotificationData>*>(nullptr), static_cast<Thread*>(nullptr)));
        static_assert(!can_call_fault_ep(static_cast<CapSlotRefOf<RecvEndpointData>*>(nullptr), static_cast<Thread*>(nullptr)));
        static_assert(!can_call_send_waiter(static_cast<CapSlotRefOf<RecvEndpointData>*>(nullptr), static_cast<Thread*>(nullptr)));
        static_assert(!can_call_send_waiter(static_cast<CapSlotRefOf<SendEndpointData>*>(nullptr), static_cast<SchedNode*>(nullptr)));
        static_assert(!can_call_recv_waiter(static_cast<CapSlotRefOf<SendEndpointData>*>(nullptr), static_cast<Thread*>(nullptr)));
        static_assert(!can_call_recv_waiter(static_cast<CapSlotRefOf<RecvEndpointData>*>(nullptr), static_cast<SchedNode*>(nullptr)));
        static_assert(!can_call_notif_waiter(static_cast<CapSlotRefOf<SendNotificationData>*>(nullptr), static_cast<Thread*>(nullptr)));
        static_assert(!can_call_notif_waiter(static_cast<CapSlotRefOf<RecvNotificationData>*>(nullptr), static_cast<SchedNode*>(nullptr)));

        // 3-state SchedNodeState enum values
        static_assert(static_cast<std::uint8_t>(SchedNodeState::WAIT_START) == 0);
        static_assert(static_cast<std::uint8_t>(SchedNodeState::RUNNING) == 1);
        static_assert(static_cast<std::uint8_t>(SchedNodeState::WAIT_RETURN) == 2);

        LC_CHECK_FALSE(CapSlotRefOf<PageTableData>::try_from(src_sched).has_value());
        LC_CHECK_FALSE(CapSlotRefOf<PageTableData>::try_from(src_frame).has_value());
        LC_CHECK_FALSE(CapSlotRefOf<SchedNodeData>::try_from(src_cnode).has_value());
        LC_CHECK_FALSE(CapSlotRefOf<SchedNodeData>::try_from(src_ram).has_value());
        LC_CHECK_FALSE(CapSlotRefOf<SendEndpointData>::try_from(src_recv).has_value());
        auto src_sched_ref = CapSlotRefOf<SchedNodeData>::try_from(src_sched);
        LC_CHECK_FALSE(!src_sched_ref);
        dst_sched_bind = SchedNodeData::create_bound_own_sched(*src_sched_ref, &dummy_thread);
        LC_CHECK_FALSE(dst_sched_bind.type() != CapType::BoundThreadOwnSched);
        LC_CHECK_FALSE(dst_sched_bind.get()->owner != &dummy_thread);

        dst_sched_bind.reset();
        src_sched.reset();
        src_cnode.reset();
        src_ram.reset();
        src_recv.reset();

        // BoundCalleeSchedSlot / BoundCallerSchedSlot mutual binding & CDT Revoke on paused 3-node chain F -> B -> C
        {
            SchedNode nf, nb, nc;
            nf.add_ref();
            nb.add_ref();
            nc.add_ref();
            nf.is_infinite = true;
            nb.remaining_us = 20000;
            nc.remaining_us = 30000;

            Notification notif_f, notif_b;
            notif_f.add_ref();
            notif_b.add_ref();

            LC_CHECK_FALSE(nf.get_state() != SchedNodeState::WAIT_START || nf.is_frozen_root());

            CapSlot cap_f = CapSlot::create<SchedNodeData>(nullptr, CapRights::ALL, retain_embedded(&nf));
            CapSlot cap_b = CapSlot::create<SchedNodeData>(nullptr, CapRights::ALL, retain_embedded(&nb));
            CapSlot cap_c = CapSlot::create<SchedNodeData>(nullptr, CapRights::ALL, retain_embedded(&nc));
            CapSlot cap_nf = CapSlot::create<SendNotificationData>(nullptr, CapRights::ALL, retain_embedded(&notif_f), 0x1ULL, 0ULL);
            CapSlot cap_nb = CapSlot::create<SendNotificationData>(nullptr, CapRights::ALL, retain_embedded(&notif_b), 0x2ULL, 0ULL);

            auto cap_nf_ref = CapSlotRefOf<SendNotificationData>::try_from(cap_nf);
            auto cap_nb_ref = CapSlotRefOf<SendNotificationData>::try_from(cap_nb);
            LC_CHECK_FALSE(!cap_nf_ref);
            LC_CHECK_FALSE(!cap_nb_ref);
            nf.bound_notif_cslot = SendNotificationData::create_bound_notif(*cap_nf_ref, NotifMask{0x1ULL, 0});
            nb.bound_notif_cslot = SendNotificationData::create_bound_notif(*cap_nb_ref, NotifMask{0x2ULL, 0});

            SchedDomain tmp_dom{};
            auto cap_f_ref = CapSlotRefOf<SchedNodeData>::try_from(cap_f);
            auto cap_b_ref = CapSlotRefOf<SchedNodeData>::try_from(cap_b);
            auto cap_c_ref = CapSlotRefOf<SchedNodeData>::try_from(cap_c);
            LC_CHECK_FALSE(!cap_f_ref || !cap_b_ref);
            nf.callee_cslot = SchedNodeData::create_bound_callee_sched(*cap_b_ref, &nf);
            nb.caller_cslot = SchedNodeData::create_bound_caller_sched(*cap_f_ref, &nb);
            tmp_dom.push_leaf(nullptr, &nf);
            LC_CHECK_FALSE(!cap_c_ref);
            nb.callee_cslot = SchedNodeData::create_bound_callee_sched(*cap_c_ref, &nb);
            nc.caller_cslot = SchedNodeData::create_bound_caller_sched(*cap_b_ref, &nc);
            tmp_dom.push_leaf(&nf, &nb);
            tmp_dom.push_leaf(&nb, &nc);

            LC_CHECK_FALSE(nf.callee_cslot.type() != CapType::BoundSchedCallee || nf.callee_cslot.get()->owner != &nf);
            LC_CHECK_FALSE(nb.caller_cslot.type() != CapType::BoundSchedCaller || nb.caller_cslot.get()->owner != &nb);
            LC_CHECK_FALSE(nf.get_bound_callee() != &nb || nb.get_bound_caller() != &nf ||
                nb.get_bound_callee() != &nc || nc.get_bound_caller() != &nb);

            // Revoke F's CDT children -> revokes nb.caller_cslot (and cascades nf.callee_cslot) while B -> C stays frozen
            cap_f.revoke_children();
            LC_CHECK_FALSE(nf.get_state() != SchedNodeState::WAIT_START || nf.is_frozen_root());
            LC_CHECK_FALSE(notif_f.poll().lo != 0x1ULL);
            LC_CHECK_FALSE(!nf.callee_cslot.is_null() || !nb.caller_cslot.is_null() || nf.get_callee() != nullptr);
            // B -> C remains a frozen WAIT_START subchain with mutual links intact
            LC_CHECK_FALSE(!nb.is_frozen_root() || nb.get_callee() != &nc || nb.get_tail() != &nc);
            LC_CHECK_FALSE(nc.get_caller() != &nb || nb.get_caller() != nullptr ||
                nb.get_bound_callee() != &nc || nc.get_bound_caller() != &nb);
            LC_CHECK_FALSE(tmp_dom.running_sched != nullptr || tmp_dom.cartesian_root != nullptr);

            // Revoke C's CDT children -> revokes nb.callee_cslot (and cascades nc.caller_cslot), C becomes standalone WAIT_START
            cap_c.revoke_children();
            LC_CHECK_FALSE(nb.is_frozen_root() || nb.get_state() != SchedNodeState::WAIT_START);
            LC_CHECK_FALSE(notif_b.poll().lo != 0x2ULL);
            LC_CHECK_FALSE(nc.get_state() != SchedNodeState::WAIT_START || nc.get_caller() != nullptr);
            LC_CHECK_FALSE(!nb.callee_cslot.is_null() || !nc.caller_cslot.is_null());

            nb.bound_notif_cslot.reset();
            nf.bound_notif_cslot.reset();
            cap_nb.reset();
            cap_nf.reset();
            cap_c.reset();
            cap_b.reset();
            cap_f.reset();
            // Release extra keep-alive refs without deleting stack objects
            (void)notif_b.release_ref();
            (void)notif_f.release_ref();
            (void)nc.release_ref();
            (void)nb.release_ref();
            (void)nf.release_ref();
        }

        // Compile-time ObjectRightEnum, CapRights, and CapSlotRefOf::has_right checks
        static_assert(ObjectRightEnum<ObjectRights::Memory>);
        static_assert(ObjectRightEnum<ObjectRights::PageTable>);
        static_assert(ObjectRightEnum<ObjectRights::IOPageTable>);
        static_assert(ObjectRightEnum<ObjectRights::Tcb>);
        static_assert(ObjectRightEnum<ObjectRights::CNode>);
        static_assert(ObjectRightEnum<ObjectRights::Ram>);
        static_assert(ObjectRightEnum<ObjectRights::IOPort>);
        static_assert(ObjectRightEnum<ObjectRights::SchedNode>);
        static_assert(ObjectRightEnum<ObjectRights::RecvNotification>);
        static_assert(ObjectRightEnum<ObjectRights::IRQHandler>);
        static_assert(ObjectRightEnum<ObjectRights::RecvEndpoint>);
        static_assert(ObjectRightEnum<ObjectRights::IommuGroup>);
        static_assert(ObjectRightEnum<ObjectRights::Device>);
        static_assert(ObjectRightEnum<ObjectRights::DeviceControl>);
        static_assert(ObjectRightEnum<ObjectRights::CpuControl>);
        static_assert(ObjectRightEnum<ObjectRights::CpuCore>);

        static_assert(!ObjectRightEnum<SlotRights>);
        static_assert(!ObjectRightEnum<CommRights>);
        static_assert(!ObjectRightEnum<std::uint16_t>);
        static_assert(!ObjectRightEnum<int>);
        static_assert(!ObjectRightEnum<CapType>);
        static_assert(!ObjectRightEnum<void>);

        constexpr auto io_rw = ObjectRights::IOPort::PORT_IN | ObjectRights::IOPort::PORT_OUT;
        static_assert((io_rw & ObjectRights::IOPort::PORT_IN) == ObjectRights::IOPort::PORT_IN);
        static_assert((io_rw & ~ObjectRights::IOPort::PORT_IN) == ObjectRights::IOPort::PORT_OUT);
        auto can_or = []<typename A, typename B>(A*, B*) consteval -> bool {
            return requires(A a, B b) { a | b; };
        };
        static_assert(!can_or(static_cast<ObjectRights::Memory*>(nullptr), static_cast<ObjectRights::Tcb*>(nullptr)));

        static_assert(!std::is_constructible<CapRights, SlotRights, CommRights, std::uint16_t>::value);
        auto can_has_object = []<typename T>(T*) consteval -> bool {
            return requires(CapRights r, T v) { r.has_object(v); };
        };
        static_assert(!can_has_object(static_cast<std::uint16_t*>(nullptr)));
        static_assert(can_has_object(static_cast<ObjectRights::IOPort*>(nullptr)));

        constexpr CapRights io_rights = CapRights::for_ioport(
            SlotRights::DUPLICATE | SlotRights::REVOKE, CommRights::GRANT, io_rw);
        static_assert(io_rights.has_object(ObjectRights::IOPort::PORT_IN));
        static_assert(io_rights.has_object(ObjectRights::IOPort::PORT_OUT));
        constexpr CapRights dc_rights = CapRights::for_device_control(SlotRights::REVOKE, CommRights::NONE);
        static_assert(dc_rights.has_object(ObjectRights::DeviceControl::ALL) && dc_rights.has(SlotRights::REVOKE));
        constexpr CapRights dc_enum_rights = CapRights::for_device_control(SlotRights::NONE, CommRights::NONE, ObjectRights::DeviceControl::ENUMERATE);
        static_assert(dc_enum_rights.has_object(ObjectRights::DeviceControl::ENUMERATE) &&
                      !dc_enum_rights.has_object(ObjectRights::DeviceControl::CONFIGURE_LEGACY_IRQ));
        constexpr CapRights cc_rights = CapRights::for_cpu_control(SlotRights::DUPLICATE, CommRights::NONE, ObjectRights::CpuControl::ALL);
        static_assert(cc_rights.has_object(ObjectRights::CpuControl::READ_INFO | ObjectRights::CpuControl::CREATE_CORE));
        constexpr CapRights core_rights = CapRights::for_cpu_core(SlotRights::NONE, CommRights::NONE, ObjectRights::CpuCore::BIND_BASE_SCHED);
        static_assert(core_rights.has_object(ObjectRights::CpuCore::BIND_BASE_SCHED) &&
                      !core_rights.has_object(ObjectRights::CpuCore::CREATE_IRQ));
        constexpr CapRights made_rights = CapRights::make(SlotRights::NONE, CommRights::GRANT, ObjectRights::SchedNode::USE);
        static_assert(made_rights.has_object(ObjectRights::SchedNode::USE));
        constexpr CapRights parts_rights = CapRights::from_parts(SlotRights::NONE, CommRights::NONE, 0x0005);
        static_assert(parts_rights.has_object(ObjectRights::Memory::READ | ObjectRights::Memory::EXECUTE));

        auto can_has_right = []<typename CapT, typename RightT>(CapT*, RightT*) consteval -> bool {
            return requires(CapT cap, RightT r) {
                cap.has_right(r);
            };
        };

        static_assert(can_has_right(static_cast<CapSlotRefOf<FrameData>*>(nullptr), static_cast<ObjectRights::Memory*>(nullptr)));
        static_assert(can_has_right(static_cast<CapSlotRefOf<const FrameData>*>(nullptr), static_cast<ObjectRights::Memory*>(nullptr)));
        static_assert(can_has_right(static_cast<CapSlotRefOf<IOPortData>*>(nullptr), static_cast<ObjectRights::IOPort*>(nullptr)));
        static_assert(!can_has_right(static_cast<CapSlotRefOf<FrameData>*>(nullptr), static_cast<ObjectRights::Tcb*>(nullptr)));
        static_assert(!can_has_right(static_cast<CapSlotRefOf<FrameData>*>(nullptr), static_cast<std::uint16_t*>(nullptr)));
        static_assert(!can_has_right(static_cast<CapSlotRefOf<const FrameData>*>(nullptr), static_cast<ObjectRights::Tcb*>(nullptr)));
        static_assert(!can_has_right(static_cast<CapSlotRefOf<SendEndpointData>*>(nullptr), static_cast<ObjectRights::Memory*>(nullptr)));
        static_assert(!can_has_right(static_cast<CapSlotRefOf<SendEndpointData>*>(nullptr), static_cast<ObjectRights::RecvEndpoint*>(nullptr)));
        static_assert(!can_has_right(static_cast<CapSlotRefOf<PlaceholderData>*>(nullptr), static_cast<ObjectRights::Memory*>(nullptr)));
        static_assert(!can_has_right(static_cast<CapSlotRefOf<DeviceControlData>*>(nullptr), static_cast<ObjectRights::Device*>(nullptr)));
        static_assert(can_has_right(static_cast<CapSlotRefOf<DeviceControlData>*>(nullptr), static_cast<ObjectRights::DeviceControl*>(nullptr)));
        static_assert(can_has_right(static_cast<CapSlotRefOf<CpuControlData>*>(nullptr), static_cast<ObjectRights::CpuControl*>(nullptr)));
        static_assert(can_has_right(static_cast<CapSlotRefOf<CpuCoreData>*>(nullptr), static_cast<ObjectRights::CpuCore*>(nullptr)));
        static_assert(!can_has_right(static_cast<CapSlotRefOf<CpuCoreData>*>(nullptr), static_cast<ObjectRights::CpuControl*>(nullptr)));
        static_assert(!__is_constructible(CapSlotRefOf<FrameData>));

        static_assert(requires(CapSlotRefOf<SendEndpointData> ep) {
            ep.has_slot_right(SlotRights::DUPLICATE);
            ep.has_comm_right(CommRights::GRANT);
        });

        constexpr CapRights io_init_rights = CapRights::for_ioport(
            SlotRights::DUPLICATE | SlotRights::REVOKE,
            CommRights::ALL,
            ObjectRights::IOPort::PORT_IN | ObjectRights::IOPort::PORT_OUT);
        CapSlot io_slot = CapSlot::create<IOPortData>(nullptr, io_init_rights, 0x3F8u, 8u);
        auto io_opt = CapSlotRefOf<IOPortData>::try_from(io_slot);
        LC_CHECK_FALSE(!io_opt);
        auto io_cap = *io_opt;
        LC_CHECK_FALSE(!io_cap.has_right(ObjectRights::IOPort::PORT_IN) || !io_cap.has_right(ObjectRights::IOPort::PORT_OUT));
        LC_CHECK_FALSE(!io_cap.has_slot_right(SlotRights::DUPLICATE | SlotRights::REVOKE) || !io_cap.has_comm_right(CommRights::GRANT));
        LC_CHECK_FALSE(CapSlotRefOf<FrameData>::try_from(io_slot).has_value());
        io_slot.reset();
    }

    // -------------------------------------------------------------------------
    // Test 2: Hierarchical CDT operations & reparenting
    // -------------------------------------------------------------------------
    CapSlot root_slot = CapSlot::create<FrameData>(nullptr, CapRights::ALL, 0x10000000u, 4u);

    CapSlot childA = root_slot.create_child<FrameData>(CapRights::ALL, 0x10000000u, 2u);
    CapSlot childB = root_slot.create_child<FrameData>(CapRights::ALL, 0x10001000u, 1u);
    CapSlot grandA1 = childA.create_child<FrameData>(CapRights::ALL, 0x10000000u, 1u);
    CapSlot grandA2 = childA.create_child<FrameData>(CapRights::ALL, 0x10000000u, 1u);

    LC_CHECK_FALSE(root_slot.cdt().first_child() != childB.cdt().cdt_link());
    LC_CHECK_FALSE(childB.cdt().next_sibling() != childA.cdt().cdt_link());
    LC_CHECK_FALSE(childA.cdt().resolve_parent() != root_slot.cdt().cdt_header());

    childA.reset();
    LC_CHECK_FALSE(!childA.is_null());
    LC_CHECK_FALSE(grandA1.cdt().resolve_parent() != root_slot.cdt().cdt_header() || grandA2.cdt().resolve_parent() != root_slot.cdt().cdt_header());

    root_slot.revoke_children();
    LC_CHECK_FALSE(root_slot.cdt().first_child() != nullptr);
    LC_CHECK_FALSE(!childB.is_null() || !grandA1.is_null() || !grandA2.is_null());


    // -------------------------------------------------------------------------
    // Test 7: O(1) stack Delete / Revoke on 300-deep serial CNode & CDT chains
    // -------------------------------------------------------------------------
    {
        test_ram->reset();
        constexpr std::size_t kChainDepth = 300;

        // 7a. 300-deep serial CNode chain single Delete
        {
            Endpoint sentinel_ep;

            RefPtr<CNode> prev_ref = test_ram->retype_cnode(1);
            LC_CHECK_FALSE(!prev_ref);
            CNode* prev = prev_ref.get();
            CapSlot head_slot = CapSlot::create<CNodeData>(prev->cdt_root_ptr(), CapRights::ALL, std::move(prev_ref));

            for (std::size_t i = 1; i < kChainDepth; ++i) {
                RefPtr<CNode> next_ref = test_ram->retype_cnode(1);
                LC_CHECK_FALSE(!next_ref);
                CNode* next = next_ref.get();
                *prev->getSlot(0) = CapSlot::create<CNodeData>(next->cdt_root_ptr(), CapRights::ALL, std::move(next_ref));
                prev = next;
            }
            *prev->getSlot(0) = CapSlot::create<RecvEndpointData>(sentinel_ep.cdt_root_ptr(), CapRights::ALL, retain_embedded(&sentinel_ep));
            LC_CHECK_FALSE(sentinel_ep.get_ref_count() != 2);

            head_slot.reset();
            LC_CHECK_FALSE(!head_slot.is_null() || sentinel_ep.get_ref_count() != 1);
        }

        // 7b. 300-deep serial CNode chain single Revoke
        test_ram->reset();
        {
            Endpoint sentinel_ep;
            RefPtr<CNode> prev_ref = test_ram->retype_cnode(1);
            LC_CHECK_FALSE(!prev_ref);
            CNode* prev = prev_ref.get();
            CapSlot head_slot = CapSlot::create<CNodeData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(prev_ref));
            // Wait: use test_ram->children_root_ptr() as parent so revoking test_ram->children_root_ptr() cleans it,
            // or attach to test_ram->retype_cnode root:
            for (std::size_t i = 1; i < kChainDepth; ++i) {
                RefPtr<CNode> next_ref = test_ram->retype_cnode(1);
                LC_CHECK_FALSE(!next_ref);
                CNode* next = next_ref.get();
                *prev->getSlot(0) = CapSlot::create<CNodeData>(next->cdt_root_ptr(), CapRights::ALL, std::move(next_ref));
                prev = next;
            }
            *prev->getSlot(0) = CapSlot::create<RecvEndpointData>(sentinel_ep.cdt_root_ptr(), CapRights::ALL, retain_embedded(&sentinel_ep));
            LC_CHECK_FALSE(sentinel_ep.get_ref_count() != 2);

            test_ram->children_root_ptr()->revoke_children();
            LC_CHECK_FALSE(test_ram->children_root_ptr()->first_child() != nullptr);
            LC_CHECK_FALSE(!head_slot.is_null() || sentinel_ep.get_ref_count() != 1);
        }

        // 7c. 300-deep CDT derivation chain inside a 512-slot CNode
        test_ram->reset();
        {
            RefPtr<CNode> flat_cn = test_ram->retype_cnode(9); // 512 slots
            LC_CHECK_FALSE(!flat_cn);
            *flat_cn->getSlot(0) = CapSlot::create<FrameData>(nullptr, CapRights::ALL, 0x30000000u, 1u);
            for (std::size_t i = 1; i < kChainDepth; ++i) {
                auto derived = flat_cn->getSlot(i - 1)->derive();
                LC_CHECK_FALSE(!derived);
                *flat_cn->getSlot(i) = std::move(*derived);
            }
            flat_cn->getSlot(0)->revoke_children();
            LC_CHECK_FALSE(flat_cn->getSlot(0)->is_null() || flat_cn->getSlot(0)->cdt().first_child() != nullptr);
            for (std::size_t i = 1; i < kChainDepth; ++i) {
                LC_CHECK_FALSE(!flat_cn->getSlot(i)->is_null());
            }
            flat_cn->getSlot(0)->reset();
        }
    }


    // -------------------------------------------------------------------------
    // Test 8: Re-entrant root self-deletion during Revoke & RamObject::reset() cascade
    // -------------------------------------------------------------------------
    {
        test_ram->reset();
        RefPtr<CNode> holder_cn_ref = test_ram->retype_cnode(2);
        LC_CHECK_FALSE(!holder_cn_ref);
        CNode* holder_cn = holder_cn_ref.get();

        CapSlot* root_in_holder = holder_cn->getSlot(0);
        *root_in_holder = CapSlot::create<FrameData>(nullptr, CapRights::ALL, 0x40000000u, 1u);

        Endpoint sentinel_ep;
        *holder_cn->getSlot(1) = CapSlot::create<RecvEndpointData>(nullptr, CapRights::ALL, retain_embedded(&sentinel_ep));

        CapSlot child_holder_cap = root_in_holder->create_child<CNodeData>(CapRights::ALL, std::move(holder_cn_ref));

        root_in_holder->revoke_children();
        LC_CHECK_FALSE(!child_holder_cap.is_null());
        LC_CHECK_FALSE(!root_in_holder->is_null() || !holder_cn->getSlot(1)->is_null());
        LC_CHECK_FALSE(sentinel_ep.get_ref_count() != 1);

        // RamObject::reset() cascade reclamation of 64-deep CNode chain
        test_ram->reset();
        RefPtr<RamObject> sub_ram_ref = test_ram->slice(16);
        LC_CHECK_FALSE(!sub_ram_ref);
        RamObject* sub_ram = sub_ram_ref.get();
        CapSlot sub_cap = CapSlot::create<RamData>(
            sub_ram->cdt_root_ptr(),
            CapRights::for_ram(SlotRights::ALL, CommRights::ALL, ObjectRights::Ram::ALL),
            std::move(sub_ram_ref));

        Endpoint sentinel_ep2;
        RefPtr<CNode> prev_ref = sub_ram->retype_cnode(1);
        LC_CHECK_FALSE(!prev_ref);
        CNode* prev = prev_ref.get();
        CapSlot sub_head_slot = CapSlot::create<CNodeData>(prev->cdt_root_ptr(), CapRights::ALL, std::move(prev_ref));
        for (std::size_t i = 1; i < 64; ++i) {
            RefPtr<CNode> next_ref = sub_ram->retype_cnode(1);
            LC_CHECK_FALSE(!next_ref);
            CNode* next = next_ref.get();
            *prev->getSlot(0) = CapSlot::create<CNodeData>(next->cdt_root_ptr(), CapRights::ALL, std::move(next_ref));
            prev = next;
        }
        *prev->getSlot(0) = CapSlot::create<RecvEndpointData>(sentinel_ep2.cdt_root_ptr(), CapRights::ALL, retain_embedded(&sentinel_ep2));
        LC_CHECK_FALSE(sentinel_ep2.get_ref_count() != 2);

        sub_ram->reset();
        LC_CHECK_FALSE(!sub_head_slot.is_null() || sentinel_ep2.get_ref_count() != 1);
        LC_CHECK_FALSE(sub_ram->front_offset() != 0 || sub_ram->remaining_pages() != 16);
        LC_CHECK_FALSE(sub_ram->live_child_count() != 0);

        sub_cap.reset();
    }

    // -------------------------------------------------------------------------
    // Test 8b: RamObject::live_child_count_ / ObjectHeader::owner_ram_ / per-CPU drain balance
    // -------------------------------------------------------------------------
    {
        test_ram->reset();
        ASSERT_NO_LOCKS_HELD();
        const std::uint32_t base_live = test_ram->live_child_count();

        RefPtr<RamObject> sub_ref = test_ram->slice(24);
        LC_CHECK_FALSE(!sub_ref);
        RamObject* sub = sub_ref.get();
        LC_CHECK_FALSE(sub->owner_ram() != test_ram);
        LC_CHECK_FALSE(test_ram->live_child_count() != base_live + 1);
        LC_CHECK_FALSE(sub->live_child_count() != 0);

        {
            RefPtr<CNode> cn = sub->retype_cnode(1);
            RefPtr<Endpoint> ep = sub->retype_endpoint();
            RefPtr<Notification> nf = sub->retype_notification();
            RefPtr<SchedNode> sn = sub->retype_sched_node();
            RefPtr<Thread> tcb = sub->retype_tcb();
            RefPtr<PageTableObject> pt = sub->retype_pagetable(1);
            RefPtr<IOPageTableObject> iopt = sub->retype_io_pagetable(1);
            RefPtr<RamObject> nested = sub->slice(4);
            LC_CHECK_FALSE(!cn || !ep || !nf || !sn || !tcb || !pt || !iopt || !nested);
            LC_CHECK_FALSE(cn->owner_ram() != sub || ep->owner_ram() != sub || nf->owner_ram() != sub ||
                           sn->owner_ram() != sub || tcb->owner_ram() != sub || pt->owner_ram() != sub ||
                           iopt->owner_ram() != sub || nested->owner_ram() != sub);
            LC_CHECK_FALSE(sub->live_child_count() != 8);

            nested.reset();
            LC_CHECK_FALSE(sub->live_child_count() != 7);
            iopt.reset();
            pt.reset();
            tcb.reset();
            sn.reset();
            nf.reset();
            ep.reset();
            cn.reset();
        }
        LC_CHECK_FALSE(sub->live_child_count() != 0);

        // Per-CPU drain queue must be completely empty and idle after synchronous drain
        {
            const PerCpuDrainState& drain = get_cpu_local().drain;
            LC_CHECK_FALSE(drain.in_drain || drain.dead_head != nullptr || drain.dead_tail != nullptr);
        }

        // Release via CapSlot / reset path as well
        CapSlot sub_slot = CapSlot::create<RamData>(
            test_ram->children_root_ptr(),
            CapRights::for_ram(SlotRights::ALL, CommRights::ALL, ObjectRights::Ram::ALL),
            std::move(sub_ref));
        {
            RefPtr<Endpoint> ep2 = sub->retype_endpoint();
            LC_CHECK_FALSE(!ep2 || sub->live_child_count() != 1);
            CapSlot ep2_slot = CapSlot::create<RecvEndpointData>(sub->children_root_ptr(), CapRights::ALL, std::move(ep2));
            sub->reset();
            LC_CHECK_FALSE(!ep2_slot.is_null() || sub->live_child_count() != 0);
        }
        sub_slot.reset();
        LC_CHECK_FALSE(test_ram->live_child_count() != base_live);
        ASSERT_NO_LOCKS_HELD();
    }

    // -------------------------------------------------------------------------
    // Test 8c: prev_tagged_ reverse-link invariants & O(1) unlink / reparenting
    // -------------------------------------------------------------------------
    {
        CdtRoot root{};
        CdtNode n1 = root.create_child_node(CapType::RamRoot);
        CdtNode n2 = root.create_child_node(CapType::RamRoot);
        CdtNode n3 = root.create_child_node(CapType::RamRoot);
        // LIFO list: n3 -> n2 -> n1 -> nullptr
        LC_CHECK_FALSE(!n3.prev_is_parent() || n3.prev_as_parent() != root.cdt_header());
        LC_CHECK_FALSE(!n2.prev_is_sibling() || n2.prev_as_sibling() != n3.cdt_link());
        LC_CHECK_FALSE(!n1.prev_is_sibling() || n1.prev_as_sibling() != n2.cdt_link());
        LC_CHECK_FALSE(n3.resolve_parent() != root.cdt_header() ||
                       n2.resolve_parent() != root.cdt_header() ||
                       n1.resolve_parent() != root.cdt_header());

        // Leaf unlink: middle (n2)
        n2.reset();
        LC_CHECK_FALSE(n2.is_linked() || n2.next_sibling() != nullptr);
        LC_CHECK_FALSE(n3.next_sibling() != n1.cdt_link());
        LC_CHECK_FALSE(!n1.prev_is_sibling() || n1.prev_as_sibling() != n3.cdt_link());
        LC_CHECK_FALSE(n1.resolve_parent() != root.cdt_header());

        // Leaf unlink: head (n3)
        n3.reset();
        LC_CHECK_FALSE(root.first_child() != n1.cdt_link());
        LC_CHECK_FALSE(!n1.prev_is_parent() || n1.prev_as_parent() != root.cdt_header());

        // Leaf unlink: tail/only (n1)
        n1.reset();
        LC_CHECK_FALSE(root.first_child() != nullptr || n1.is_linked());

        // Interior node reparenting at head, middle, and tail of sibling list
        CdtNode s_tail = root.create_child_node(CapType::RamRoot);
        CdtNode s_mid  = root.create_child_node(CapType::RamRoot);
        CdtNode s_head = root.create_child_node(CapType::RamRoot);
        // Children of s_mid: m2 -> m1
        CdtNode m1 = s_mid.create_child_node(CapType::RamRoot);
        CdtNode m2 = s_mid.create_child_node(CapType::RamRoot);
        // Children of s_head: h2 -> h1
        CdtNode h1 = s_head.create_child_node(CapType::RamRoot);
        CdtNode h2 = s_head.create_child_node(CapType::RamRoot);
        // Children of s_tail: t2 -> t1
        CdtNode t1 = s_tail.create_child_node(CapType::RamRoot);
        CdtNode t2 = s_tail.create_child_node(CapType::RamRoot);

        // Reparent middle: s_head -> m2 -> m1 -> s_tail
        s_mid.reset();
        LC_CHECK_FALSE(s_head.next_sibling() != m2.cdt_link());
        LC_CHECK_FALSE(!m2.prev_is_sibling() || m2.prev_as_sibling() != s_head.cdt_link());
        LC_CHECK_FALSE(!m1.prev_is_sibling() || m1.prev_as_sibling() != m2.cdt_link());
        LC_CHECK_FALSE(m1.next_sibling() != s_tail.cdt_link());
        LC_CHECK_FALSE(!s_tail.prev_is_sibling() || s_tail.prev_as_sibling() != m1.cdt_link());
        LC_CHECK_FALSE(m2.resolve_parent() != root.cdt_header() ||
                       m1.resolve_parent() != root.cdt_header() ||
                       s_tail.resolve_parent() != root.cdt_header());

        // Reparent head: h2 -> h1 -> m2 -> m1 -> s_tail
        s_head.reset();
        LC_CHECK_FALSE(root.first_child() != h2.cdt_link());
        LC_CHECK_FALSE(!h2.prev_is_parent() || h2.prev_as_parent() != root.cdt_header());
        LC_CHECK_FALSE(h1.next_sibling() != m2.cdt_link());
        LC_CHECK_FALSE(!m2.prev_is_sibling() || m2.prev_as_sibling() != h1.cdt_link());

        // Reparent tail: ... -> m1 -> t2 -> t1 -> nullptr
        s_tail.reset();
        LC_CHECK_FALSE(m1.next_sibling() != t2.cdt_link());
        LC_CHECK_FALSE(!t2.prev_is_sibling() || t2.prev_as_sibling() != m1.cdt_link());
        LC_CHECK_FALSE(t1.next_sibling() != nullptr);
        LC_CHECK_FALSE(t1.resolve_parent() != root.cdt_header());

        root.revoke_children();
        LC_CHECK_FALSE(root.first_child() != nullptr);
    }

    // -------------------------------------------------------------------------
    // Test 8d: Wide tree (>3 batches) & branching Pre-order Revoke + re-entrant RamRoot drain
    // -------------------------------------------------------------------------
    {
        static_assert(REVOKE_BATCH_CAPACITY == 32);
        test_ram->reset();

        // 1. Wide tree: 100 direct CapSlot children (exceeds 3 full batches of 32) + 4 PT frame shadow children
        {
            RefPtr<CNode> wide_cn = test_ram->retype_cnode(7); // 128 slots
            RefPtr<PageTableObject> pt1 = test_ram->retype_pagetable(1);
            LC_CHECK_FALSE(!wide_cn || !pt1);

            CapSlot* parent = wide_cn->getSlot(0);
            *parent = CapSlot::create<FrameData>(test_ram->children_root_ptr(), CapRights::ALL, 0x50000000u, 1u);

            // 100 direct CapSlot children (slots 1..100)
            for (std::size_t i = 1; i <= 100; ++i) {
                auto dup = parent->derive();
                LC_CHECK_FALSE(!dup);
                *wide_cn->getSlot(i) = std::move(*dup);
            }
            // Add 4 shadow leaf children under the same parent
            for (std::size_t idx = 0; idx < 4; ++idx) {
                LC_CHECK_FALSE(pt1->map_frame(idx, parent, 0, MapFrameFlags::WRITABLE) != 0);
            }
            // Add 2-level branching grandchildren under slots 10, 45, 90
            const std::size_t branch_bases[] = {10, 45, 90};
            std::size_t g_slot = 101;
            for (std::size_t b : branch_bases) {
                for (std::size_t k = 0; k < 4; ++k) {
                    auto g = wide_cn->getSlot(b)->derive();
                    LC_CHECK_FALSE(!g);
                    *wide_cn->getSlot(g_slot++) = std::move(*g);
                }
            }

            parent->revoke_children();
            LC_CHECK_FALSE(parent->is_null() || parent->cdt().first_child() != nullptr);
            for (std::size_t i = 1; i < g_slot; ++i) {
                LC_CHECK_FALSE(!wide_cn->getSlot(i)->is_null());
            }
            for (std::size_t idx = 0; idx < 4; ++idx) {
                LC_CHECK_FALSE((*pt1->hw_table())[idx].isPresent());
            }
            const PerCpuDrainState& drain = get_cpu_local().drain;
            LC_CHECK_FALSE(drain.in_drain || drain.revoke_root.first_child() != nullptr ||
                           drain.dead_head != nullptr || drain.dead_tail != nullptr);
            parent->reset();
        }

        // 2. Re-entrant revoke during drain: parent RamObject::reset() revokes a child RamObject
        //    whose own subtree contains multiple children (absorbed non-recursively into drain.revoke_root)
        test_ram->reset();
        {
            RefPtr<RamObject> parent_ram_ref = test_ram->slice(20);
            LC_CHECK_FALSE(!parent_ram_ref);
            RamObject* parent_ram = parent_ram_ref.get();
            CapSlot parent_ram_cap = CapSlot::create<RamData>(
                test_ram->children_root_ptr(),
                CapRights::for_ram(SlotRights::ALL, CommRights::ALL, ObjectRights::Ram::ALL),
                std::move(parent_ram_ref));

            RefPtr<RamObject> child_ram_ref = parent_ram->slice(8);
            LC_CHECK_FALSE(!child_ram_ref);
            RamObject* child_ram = child_ram_ref.get();
            CapSlot child_ram_cap = CapSlot::create<RamData>(
                parent_ram->children_root_ptr(),
                CapRights::for_ram(SlotRights::ALL, CommRights::ALL, ObjectRights::Ram::ALL),
                std::move(child_ram_ref));

            RefPtr<Endpoint> ep1 = child_ram->retype_endpoint();
            RefPtr<Endpoint> ep2 = child_ram->retype_endpoint();
            LC_CHECK_FALSE(!ep1 || !ep2);
            CapSlot ep1_slot = CapSlot::create<RecvEndpointData>(ep1->cdt_root_ptr(), CapRights::ALL, std::move(ep1));
            CapSlot ep2_slot = CapSlot::create<RecvEndpointData>(ep2->cdt_root_ptr(), CapRights::ALL, std::move(ep2));
            CapSlot ep1_dup = ep1_slot.create_child<RecvEndpointData>(CapRights::ALL, retain_embedded(ep1_slot.as<RecvEndpointData>()->endpoint.get()));

            // Also attach a COPY_REVOKE ipc_send_slot whose teardown re-enters revoke_children()
            Thread t(0);
            Endpoint sentinel_ep;
            CapSlot send_parent = CapSlot::create<SendEndpointData>(
                parent_ram->children_root_ptr(), CapRights::ALL, retain_embedded(&sentinel_ep), 0ULL, 0ULL);
            auto send_child = send_parent.derive();
            LC_CHECK_FALSE(!send_child);
            t.ipc_send_slot = std::move(*send_child);
            t.ipc_has_send_cap = true;
            t.ipc_send_flags = IPC_SEND_FLAG_AUTOREVOKE;
            auto send_grand = t.ipc_send_slot.derive();
            LC_CHECK_FALSE(!send_grand);
            CapSlot grand_holder = std::move(*send_grand);

            parent_ram->reset();
            LC_CHECK_FALSE(!child_ram_cap.is_null() || !ep1_slot.is_null() || !ep2_slot.is_null() || !ep1_dup.is_null());
            LC_CHECK_FALSE(!send_parent.is_null() || !t.ipc_send_slot.is_null() || !grand_holder.is_null());
            LC_CHECK_FALSE(sentinel_ep.get_ref_count() != 1);
            LC_CHECK_FALSE(parent_ram->live_child_count() != 0);

            const PerCpuDrainState& drain = get_cpu_local().drain;
            LC_CHECK_FALSE(drain.in_drain || drain.revoke_root.first_child() != nullptr ||
                           drain.dead_head != nullptr || drain.dead_tail != nullptr);
            parent_ram_cap.reset();
        }
        test_ram->reset();
    }


    return LifecycleTestResult{};
}

} // namespace oz
