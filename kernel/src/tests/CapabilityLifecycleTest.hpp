#pragma once

#include "core/cap/Capability.hpp"
#include "core/mem/PageTableObject.hpp"
#include "core/mem/IOPageTableObject.hpp"
#include "core/mem/RamObject.hpp"
#include "core/device/DeviceManager.hpp"
#include "core/ipc/Endpoint.hpp"
#include "core/sched/Thread.hpp"
#include "core/sched/Scheduler.hpp"
#include "core/cap/CapOperations.hpp"
#include "core/device/IRQDispatch.hpp"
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

inline int test_capability_lifecycle_algorithms(RamObject& boot_ram) {
    // -------------------------------------------------------------------------
    // Test 1: CdtHeader / CdtRoot / CdtLink / CdtLeaf / CdtNode / CapSlot / ObjectHeader invariants
    // -------------------------------------------------------------------------
    static_assert(sizeof(CdtHeader) == 8 && alignof(CdtHeader) == 8 && __is_standard_layout(CdtHeader));
    static_assert(sizeof(CdtRoot) == 16 && alignof(CdtRoot) == 8 && __is_standard_layout(CdtRoot));
    static_assert(sizeof(CdtLink) == 24 && alignof(CdtLink) == 8 && __is_standard_layout(CdtLink));
    static_assert(sizeof(PageTableObject::TableShadow) == 32 && __is_standard_layout(PageTableObject::TableShadow));
    static_assert(sizeof(PageTableObject::FrameShadow) == 32 && __is_standard_layout(PageTableObject::FrameShadow));
    static_assert(sizeof(IOPageTableObject::IoShadow) == 32 && __is_standard_layout(IOPageTableObject::IoShadow));
    static_assert(sizeof(CdtNode) == 32 && __is_standard_layout(CdtNode));
    static_assert(sizeof(CapSlot) == 64 && alignof(CapSlot) == 64 && __is_standard_layout(CapSlot));
    static_assert(sizeof(ObjectHeader) == 16, "ObjectHeader must be exactly 16 bytes");
    static_assert(sizeof(RamObject) == 80, "RamObject must be exactly 80 bytes");
    static_assert(sizeof(PageTableObject) == 32, "PageTableObject must be exactly 32 bytes");
    static_assert(sizeof(IOPageTableObject) == 32, "IOPageTableObject must be exactly 32 bytes");
    static_assert(sizeof(IOPageTableData) == 32, "IOPageTableData must be 32 bytes");
    static_assert(sizeof(DeviceControlData) == 32, "DeviceControlData must be 32 bytes");
    static_assert(sizeof(IommuGroupData) == 32, "IommuGroupData must be 32 bytes");
    static_assert(sizeof(DeviceData) == 32, "DeviceData must be 32 bytes");
    static_assert(__is_standard_layout(ShadowSlotArray<PageTableObject::TableShadow>));
    static_assert(__is_standard_layout(ShadowSlotArray<PageTableObject::FrameShadow>));
    static_assert(__is_standard_layout(ShadowSlotArray<IOPageTableObject::IoShadow>));
    static_assert(__is_standard_layout(PageTableObject::TableBody));
    static_assert(__is_standard_layout(PageTableObject::FrameBody));
    static_assert(__is_standard_layout(IOPageTableObject::Body));

    static_assert(std::is_same_v<TCB, Thread>, "TCB must be an alias of Thread");

    // Verify ObjectHeader base offset == 0 for all 7 kernel object types
    {
        auto check_base = []<typename T>(T*) -> bool {
            T* p = reinterpret_cast<T*>(0x1000);
            return reinterpret_cast<std::uintptr_t>(static_cast<ObjectHeader*>(p)) == 0x1000;
        };
        if (!check_base(static_cast<RamObject*>(nullptr))) return 170;
        if (!check_base(static_cast<PageTableObject*>(nullptr))) return 171;
        if (!check_base(static_cast<CNode*>(nullptr))) return 172;
        if (!check_base(static_cast<Endpoint*>(nullptr))) return 173;
        if (!check_base(static_cast<Notification*>(nullptr))) return 174;
        if (!check_base(static_cast<SchedNode*>(nullptr))) return 175;
        if (!check_base(static_cast<TCB*>(nullptr))) return 176;
        if (!check_base(static_cast<IOPageTableObject*>(nullptr))) return 177;
    }

    // Verify CdtHeader / CdtRoot / CdtLeaf / CdtNode layout & CapType rules
    {
        CdtRoot anchor{};
        if (!anchor.cdt_header()->is_cdt_root() || !anchor.cdt_header()->is_internal_cdt_node()) return 184;
        if (anchor.first_child() != nullptr) return 184;

        // Use aux >= 512 so RAII shadow release safely skips hw_from_shadow_node outside ShadowedTableBody
        PageTableObject::TableShadow pt_tbl_node =
            anchor.create_child_leaf<RefPtr<PageTableObject>>(CapType::PtTableShadow, 512, {});
        if (pt_tbl_node.type() != CapType::PtTableShadow || !pt_tbl_node.is_pt_table_shadow() || pt_tbl_node.is_pt_frame_shadow()) return 180;
        if (!pt_tbl_node.is_internal_cdt_node() || pt_tbl_node.is_null_node() || !pt_tbl_node.is_shadow_node()) return 181;
        if (pt_tbl_node.pt_shadow_index() != 512) return 182;

        PageTableObject::FrameShadow pt_frame_node =
            anchor.create_child_leaf<RefPtr<PciDeviceEntry>>(CapType::PtFrameShadow, 513, {});
        if (pt_frame_node.type() != CapType::PtFrameShadow || !pt_frame_node.is_pt_frame_shadow() || pt_frame_node.is_pt_table_shadow()) return 182;
        if (!pt_frame_node.is_internal_cdt_node() || !pt_frame_node.is_shadow_node() || pt_frame_node.pt_shadow_index() != 513) return 182;

        CdtNode ram_node = CdtNode::create_rootless(CapType::RamRoot);
        if (ram_node.type() != CapType::RamRoot || !ram_node.is_ram_root()) return 183;
        if (!ram_node.is_internal_cdt_node() || ram_node.is_null_node()) return 184;

        CdtNode null_node{};
        if (!null_node.is_null_node() || null_node.is_internal_cdt_node()) return 185;
        if (to_retype_cap_type(static_cast<std::uint32_t>(CapType::PtTableShadow)) != CapType::Null) return 186;
        if (to_retype_cap_type(static_cast<std::uint32_t>(CapType::PtFrameShadow)) != CapType::Null) return 186;
        if (to_retype_cap_type(static_cast<std::uint32_t>(CapType::CdtRoot)) != CapType::Null) return 186;
        if (to_retype_cap_type(static_cast<std::uint32_t>(CapType::RamRoot)) != CapType::Null) return 187;
        if (to_retype_cap_type(static_cast<std::uint32_t>(CapType::IoPtShadow)) != CapType::Null) return 240;
        if (to_retype_cap_type(static_cast<std::uint32_t>(CapType::IOPageTable)) != CapType::IOPageTable) return 241;
        if (to_retype_cap_type(static_cast<std::uint32_t>(CapType::DeviceControl)) != CapType::Null) return 242;
        if (to_retype_cap_type(static_cast<std::uint32_t>(CapType::IommuGroup)) != CapType::Null) return 243;
        if (to_retype_cap_type(static_cast<std::uint32_t>(CapType::Device)) != CapType::Null) return 244;
        if (to_retype_cap_type(static_cast<std::uint32_t>(CapType::Ram)) != CapType::Null) return 247;
        if (to_retype_cap_type(static_cast<std::uint32_t>(CapType::SendEndpoint)) != CapType::Null) return 248;

        IOPageTableObject::IoShadow iopt_node =
            anchor.create_child_leaf<RefPtr<IOPageTableObject>>(CapType::IoPtShadow, 514, {});
        if (!iopt_node.is_io_pt_shadow() || !iopt_node.is_shadow_node() || iopt_node.is_pt_table_shadow()) return 245;
        if (iopt_node.pt_shadow_index() != 514) return 246;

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

        // CdtRoot insert, is_descendant_of, and revoke_children runtime check
        {
            CdtRoot root_anchor{};
            CapSlot f_parent = CapSlot::create<FrameData>(&root_anchor, CapRights::ALL, 0x7000u, 1u);
            CapSlot f_child = f_parent.create_child<FrameData>(CapRights::ALL, 0x8000u, 1u);
            if (root_anchor.first_child() != f_parent.cdt().cdt_link()) return 185;
            if (!f_child.is_descendant_of(f_parent)) return 185;
            if (f_parent.is_descendant_of(f_child)) return 185;
            root_anchor.revoke_children();
            if (root_anchor.first_child() != nullptr || !f_parent.is_null() || !f_child.is_null()) return 185;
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

        if (CapSlotRefOf<PageTableData>::try_from(src_sched).has_value()) return 188;
        if (CapSlotRefOf<PageTableData>::try_from(src_frame).has_value()) return 189;
        if (CapSlotRefOf<SchedNodeData>::try_from(src_cnode).has_value()) return 190;
        if (CapSlotRefOf<SchedNodeData>::try_from(src_ram).has_value()) return 191;
        if (CapSlotRefOf<SendEndpointData>::try_from(src_recv).has_value()) return 192;
        auto src_sched_ref = CapSlotRefOf<SchedNodeData>::try_from(src_sched);
        if (!src_sched_ref) return 193;
        dst_sched_bind = SchedNodeData::create_bound_own_sched(*src_sched_ref, &dummy_thread);
        if (dst_sched_bind.type() != CapType::BoundThreadOwnSched) return 194;
        if (dst_sched_bind.get()->owner != &dummy_thread) return 196;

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

            if (nf.get_state() != SchedNodeState::WAIT_START || nf.is_frozen_root()) return 420;

            CapSlot cap_f = CapSlot::create<SchedNodeData>(nullptr, CapRights::ALL, retain_embedded(&nf));
            CapSlot cap_b = CapSlot::create<SchedNodeData>(nullptr, CapRights::ALL, retain_embedded(&nb));
            CapSlot cap_c = CapSlot::create<SchedNodeData>(nullptr, CapRights::ALL, retain_embedded(&nc));
            CapSlot cap_nf = CapSlot::create<SendNotificationData>(nullptr, CapRights::ALL, retain_embedded(&notif_f), 0x1ULL, 0ULL);
            CapSlot cap_nb = CapSlot::create<SendNotificationData>(nullptr, CapRights::ALL, retain_embedded(&notif_b), 0x2ULL, 0ULL);

            auto cap_nf_ref = CapSlotRefOf<SendNotificationData>::try_from(cap_nf);
            auto cap_nb_ref = CapSlotRefOf<SendNotificationData>::try_from(cap_nb);
            if (!cap_nf_ref) return 435;
            if (!cap_nb_ref) return 436;
            nf.bound_notif_cslot = SendNotificationData::create_bound_notif(*cap_nf_ref, NotifMask{0x1ULL, 0});
            nb.bound_notif_cslot = SendNotificationData::create_bound_notif(*cap_nb_ref, NotifMask{0x2ULL, 0});

            SchedDomain tmp_dom{};
            auto cap_f_ref = CapSlotRefOf<SchedNodeData>::try_from(cap_f);
            auto cap_b_ref = CapSlotRefOf<SchedNodeData>::try_from(cap_b);
            auto cap_c_ref = CapSlotRefOf<SchedNodeData>::try_from(cap_c);
            if (!cap_f_ref || !cap_b_ref) return 421;
            nf.callee_cslot = SchedNodeData::create_bound_callee_sched(*cap_b_ref, &nf);
            nb.caller_cslot = SchedNodeData::create_bound_caller_sched(*cap_f_ref, &nb);
            tmp_dom.push_leaf(nullptr, &nf);
            if (!cap_c_ref) return 422;
            nb.callee_cslot = SchedNodeData::create_bound_callee_sched(*cap_c_ref, &nb);
            nc.caller_cslot = SchedNodeData::create_bound_caller_sched(*cap_b_ref, &nc);
            tmp_dom.push_leaf(&nf, &nb);
            tmp_dom.push_leaf(&nb, &nc);

            if (nf.callee_cslot.type() != CapType::BoundSchedCallee || nf.callee_cslot.get()->owner != &nf) return 423;
            if (nb.caller_cslot.type() != CapType::BoundSchedCaller || nb.caller_cslot.get()->owner != &nb) return 423;
            if (nf.get_bound_callee() != &nb || nb.get_bound_caller() != &nf ||
                nb.get_bound_callee() != &nc || nc.get_bound_caller() != &nb) return 424;

            // Revoke F's CDT children -> revokes nb.caller_cslot (and cascades nf.callee_cslot) while B -> C stays frozen
            cap_f.revoke_children();
            if (nf.get_state() != SchedNodeState::WAIT_START || nf.is_frozen_root()) return 425;
            if (notif_f.poll().lo != 0x1ULL) return 426;
            if (!nf.callee_cslot.is_null() || !nb.caller_cslot.is_null() || nf.get_callee() != nullptr) return 427;
            // B -> C remains a frozen WAIT_START subchain with mutual links intact
            if (!nb.is_frozen_root() || nb.get_callee() != &nc || nb.get_tail() != &nc) return 428;
            if (nc.get_caller() != &nb || nb.get_caller() != nullptr ||
                nb.get_bound_callee() != &nc || nc.get_bound_caller() != &nb) return 429;
            if (tmp_dom.running_sched != nullptr || tmp_dom.cartesian_root != nullptr) return 430;

            // Revoke C's CDT children -> revokes nb.callee_cslot (and cascades nc.caller_cslot), C becomes standalone WAIT_START
            cap_c.revoke_children();
            if (nb.is_frozen_root() || nb.get_state() != SchedNodeState::WAIT_START) return 431;
            if (notif_b.poll().lo != 0x2ULL) return 432;
            if (nc.get_state() != SchedNodeState::WAIT_START || nc.get_caller() != nullptr) return 433;
            if (!nb.callee_cslot.is_null() || !nc.caller_cslot.is_null()) return 434;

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
        static_assert(dc_rights.object == 0 && dc_rights.has(SlotRights::REVOKE));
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
        if (!io_opt) return 328;
        auto io_cap = *io_opt;
        if (!io_cap.has_right(ObjectRights::IOPort::PORT_IN) || !io_cap.has_right(ObjectRights::IOPort::PORT_OUT)) return 329;
        if (!io_cap.has_slot_right(SlotRights::DUPLICATE | SlotRights::REVOKE) || !io_cap.has_comm_right(CommRights::GRANT)) return 330;
        if (CapSlotRefOf<FrameData>::try_from(io_slot).has_value()) return 331;
        io_slot.reset();
    }

    // Slice 32 pages (128KB) from boot_ram for isolated lifecycle tests
    RefPtr<RamObject> test_ram_ref = boot_ram.slice(32);
    if (!test_ram_ref) return 1;
    RamObject* test_ram = test_ram_ref.get();
    CapSlot test_ram_slot = CapSlot::create<RamData>(
        boot_ram.children_root_ptr(),
        CapRights::for_ram(SlotRights::ALL, CommRights::ALL, ObjectRights::Ram::ALL),
        std::move(test_ram_ref));
    if (test_ram_slot.type() != CapType::Ram) return 2;
    if (!test_ram_slot.has_slot_right(SlotRights::DUPLICATE)) return 3;

    // -------------------------------------------------------------------------
    // Test 2: Hierarchical CDT operations & reparenting
    // -------------------------------------------------------------------------
    CapSlot root_slot = CapSlot::create<FrameData>(nullptr, CapRights::ALL, 0x10000000u, 4u);

    CapSlot childA = root_slot.create_child<FrameData>(CapRights::ALL, 0x10000000u, 2u);
    CapSlot childB = root_slot.create_child<FrameData>(CapRights::ALL, 0x10001000u, 1u);
    CapSlot grandA1 = childA.create_child<FrameData>(CapRights::ALL, 0x10000000u, 1u);
    CapSlot grandA2 = childA.create_child<FrameData>(CapRights::ALL, 0x10000000u, 1u);

    if (root_slot.cdt().first_child() != childB.cdt().cdt_link()) return 10;
    if (childB.cdt().next_sibling() != childA.cdt().cdt_link()) return 11;
    if (childA.cdt().parent() != root_slot.cdt().cdt_header()) return 12;

    childA.reset();
    if (!childA.is_null()) return 16;
    if (grandA1.cdt().parent() != root_slot.cdt().cdt_header() || grandA2.cdt().parent() != root_slot.cdt().cdt_header()) return 18;

    root_slot.revoke_children();
    if (root_slot.cdt().first_child() != nullptr) return 21;
    if (!childB.is_null() || !grandA1.is_null() || !grandA2.is_null()) return 22;

    // -------------------------------------------------------------------------
    // Test 3: RamObject Slice, Reset, and child reparent on last cap delete
    // -------------------------------------------------------------------------
    {
        CapSlot sub_cap2;
        RefPtr<RamObject> sub_ram_ref = test_ram->slice(4);
        if (!sub_ram_ref) return 30;
        RamObject* sub_ram = sub_ram_ref.get();
        CapSlot sub_cap1 = CapSlot::create<RamData>(
            test_ram->children_root_ptr(),
            CapRights::for_ram(SlotRights::ALL, CommRights::ALL, ObjectRights::Ram::ALL),
            std::move(sub_ram_ref));
        auto sub_cap2_opt = sub_cap1.derive();
        if (!sub_cap2_opt) return 31;
        sub_cap2 = std::move(*sub_cap2_opt);

        PhysFrame fphys{};
        if (!sub_ram->alloc_back_pages(1, fphys)) return 32;
        CapSlot frame_in_sub = CapSlot::create<FrameData>(sub_ram->children_root_ptr(), CapRights::ALL, fphys.raw(), 1u);

        // Delete original sub_cap1: sub_ram stays alive via sub_cap2
        sub_cap1.reset();
        if (!sub_cap1.is_null() || sub_cap2.is_null()) return 33;
        if (sub_ram->get_ref_count() != 1) return 34;

        // Delete last sub_cap2: sub_ram's surviving children reparent to test_ram
        sub_cap2.reset();
        if (!sub_cap2.is_null()) return 35;
        if (frame_in_sub.is_null()) return 36;
        if (frame_in_sub.cdt().parent() != test_ram->children_root_ptr()->cdt_header()) return 37;

        // test_ram->reset() collects frame_in_sub cleanly
        test_ram->reset();
        if (!frame_in_sub.is_null()) return 38;
        if (test_ram->front_offset() != 0 || test_ram->remaining_pages() != 32) return 39;
    }

    // -------------------------------------------------------------------------
    // Test 4: Shadow-Slot 32KB PageTableObject + Copy-Delete preservation
    // -------------------------------------------------------------------------
    {
        RefPtr<PageTableObject> pd_ref = test_ram->retype_pagetable(2);
        RefPtr<PageTableObject> pt_ref = test_ram->retype_pagetable(1);
        if (!pd_ref || !pt_ref) return 50;
        PageTableObject* pd = pd_ref.get();
        PageTableObject* pt = pt_ref.get();
        if ((pd->phys_addr().raw() & PAGE_MASK) != 0) return 51;
        if ((pt->phys_addr().raw() & PAGE_MASK) != 0) return 52;

        CapSlot pt_cap_copy;
        CapSlot pt_cap = CapSlot::create<PageTableData>(test_ram->children_root_ptr(), CapType::PageTable, CapRights::ALL, std::move(pt_ref));

        if (pd->map_child_table(10, &pt_cap) != 0) return 53;
        if (pt->get_ref_count() != 2) return 54;
        if (!(*pd->hw_table())[10].isPresent()) return 55;
        if (!pd->table_shadow_slots()[10].is_pt_table_shadow()) return 155;
        if (pd->table_shadow_slots()[10].pt_shadow_index() != 10) return 156;

        // Copy + Delete original pt_cap: mapping in pd must survive!
        auto pt_cap_copy_opt = pt_cap.derive();
        if (!pt_cap_copy_opt) return 56;
        pt_cap_copy = std::move(*pt_cap_copy_opt);
        pt_cap.reset();
        if (!pt_cap.is_null() || !(*pd->hw_table())[10].isPresent()) return 57;

        // Map a multi-page frame at offset 1
        CapSlot f_copy;
        PhysFrame fp{};
        if (!test_ram->alloc_back_pages(2, fp)) return 58;
        CapSlot f_orig = CapSlot::create<FrameData>(test_ram->children_root_ptr(), CapRights::ALL, fp.raw(), 2u);

        if (pt->map_frame(3, &f_orig, 1, 0x01) != 0) return 59;
        if (!(*pt->hw_table())[3].isPresent()) return 60;
        if ((*pt->hw_table())[3].getAddress() != fp.raw() + PAGE_SIZE) return 61;
        if (!pt->frame_shadow_slots()[3].is_pt_frame_shadow()) return 161;
        if (pt->frame_shadow_slots()[3].pt_shadow_index() != 3) return 162;

        // Copy + Delete f_orig: frame mapping in pt must survive!
        auto f_copy_opt = f_orig.derive();
        if (!f_copy_opt) return 62;
        f_copy = std::move(*f_copy_opt);
        f_orig.reset();
        if (!f_orig.is_null() || !(*pt->hw_table())[3].isPresent()) return 63;

        // Test explicit Unmap on pd & pt
        if (pt->unmap_entry(3) != 0) return 64;
        if ((*pt->hw_table())[3].isPresent()) return 65;

        if (pd->unmap_entry(10) != 0) return 66;
        if ((*pd->hw_table())[10].isPresent()) return 67;
        if (pt->get_ref_count() != 1) return 68;
        if (pd->table_shadow_slots()[10].is_pt_table_shadow()) return 168;

        // Destroy pd, pt, f_copy via test_ram->reset()
        CapSlot pd_cap = CapSlot::create<PageTableData>(test_ram->children_root_ptr(), CapType::PageTable, CapRights::ALL, std::move(pd_ref));
        test_ram->reset();
        if (!pd_cap.is_null() || !pt_cap_copy.is_null() || !f_copy.is_null()) return 69;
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
        if (!n1 || !ep1 || !b1 || !cn1 || !t1 || !pt1) return 70;
        if (test_ram->front_offset() == 0) return 71;

        CapSlot n_cap = CapSlot::create<RecvNotificationData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(n1));
        CapSlot ep_cap = CapSlot::create<RecvEndpointData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(ep1));
        CapSlot b_cap = CapSlot::create<SchedNodeData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(b1));
        CapSlot cn_cap = CapSlot::create<CNodeData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(cn1));
        CapSlot t_cap = CapSlot::create<TcbData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(t1));
        CapSlot pt_cap = CapSlot::create<PageTableData>(test_ram->children_root_ptr(), CapType::PageTable, CapRights::ALL, std::move(pt1));

        PhysFrame fp{};
        if (!test_ram->alloc_back_pages(1, fp)) return 72;
        CapSlot fr_cap = CapSlot::create<FrameData>(test_ram->children_root_ptr(), CapRights::ALL, fp.raw(), 1u);
        // front_offset_ < 4096 (1 page), back used 5 (PT) + 1 (Frame) = 6 pages -> remaining = 25 pages
        if (test_ram->remaining_pages() != 25) return 73;

        test_ram->reset();
        if (!n_cap.is_null() || !ep_cap.is_null() || !b_cap.is_null() ||
            !cn_cap.is_null() || !t_cap.is_null() || !pt_cap.is_null() || !fr_cap.is_null()) return 74;
        if (test_ram->front_offset() != 0 || test_ram->remaining_pages() != 32) return 75;

        // Overflow & 1-page Slice(0) non-pollution boundary checks
        PhysFrame dummy_phys{};
        if (test_ram->alloc_back_pages(1ULL << 52, dummy_phys) != nullptr) return 76;
        if (test_ram->slice(1ULL << 52)) return 77;
        if (test_ram->front_offset() != 0 || test_ram->remaining_pages() != 32) return 78;

        RefPtr<RamObject> one_page_ref = test_ram->slice(1);
        if (!one_page_ref) return 79;
        RamObject* one_page = one_page_ref.get();
        CapSlot one_page_cap = CapSlot::create<RamData>(
            test_ram->children_root_ptr(),
            CapRights::for_ram(SlotRights::ALL, CommRights::ALL, ObjectRights::Ram::ALL),
            std::move(one_page_ref));
        if (one_page->slice(0)) return 80;
        if (one_page->front_offset() != 0 || one_page->remaining_pages() != 1) return 81;
        if (!one_page->alloc_back_pages(1, dummy_phys)) return 82;

        test_ram->reset();
        if (!one_page_cap.is_null() || test_ram->front_offset() != 0 || test_ram->remaining_pages() != 32) return 83;
    }

    // -------------------------------------------------------------------------
    // Test 5b: Unified TCB/Thread layout, CallNode multiple inheritance & get_pml4_phys
    // -------------------------------------------------------------------------
    {
        RefPtr<Thread> t_ref = test_ram->retype_tcb();
        RefPtr<PageTableObject> pt4_ref = test_ram->retype_pagetable(4);
        if (!t_ref || !pt4_ref) return 332;
        Thread* t = t_ref.get();
        PageTableObject* pt4 = pt4_ref.get();
        if (t->kind() != KernelObjectKind::TCB || t->get_ref_count() != 1) return 333;
        if (t->get_pml4_phys() != PhysFrame::null()) return 334;

        CallNode* cn = static_cast<CallNode*>(t);
        if (reinterpret_cast<std::uintptr_t>(cn) == reinterpret_cast<std::uintptr_t>(t)) return 335;
        if (as_thread(cn) != t || as_thread(static_cast<CallNode*>(nullptr)) != nullptr) return 336;

        CapSlot pt_cap = CapSlot::create<PageTableData>(test_ram->children_root_ptr(), CapType::VSpace, CapRights::ALL, std::move(pt4_ref));
        CapSlot t_cap = CapSlot::create<TcbData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(t_ref));

        auto pt_cap_ref = CapSlotRefOf<PageTableData>::try_from(pt_cap);
        if (!pt_cap_ref) return 337;
        t->vspace_cslot = PageTableData::create_bound_vspace(*pt_cap_ref, t);
        if (t->vspace_cslot.type() != CapType::BoundThreadVSpace) return 337;
        if (t->get_pml4_phys() != pt4->phys_addr()) return 338;

        t->vspace_cslot.reset();
        if (t->get_pml4_phys() != PhysFrame::null()) return 339;

        test_ram->reset();
    }

    // -------------------------------------------------------------------------
    // Test 6: RecvEndpoint / SendEndpoint CDT hierarchy & partial revoke
    // -------------------------------------------------------------------------
    {
        Endpoint ep;
        CapSlot recv_slot = root_slot.create_child<RecvEndpointData>(CapRights::ALL, retain_embedded(&ep));

        if (ep.get_ref_count() != 2) return 91;

        CapSlot recv_replica;
        auto recv_replica_opt = recv_slot.derive();
        if (!recv_replica_opt) return 93;
        recv_replica = std::move(*recv_replica_opt);
        if (ep.get_ref_count() != 3) return 94;

        CapSlot send_slot1 = recv_slot.create_child<SendEndpointData>(CapRights::ALL, retain_embedded(&ep), 100ULL, 0ULL);
        if (ep.get_ref_count() != 4) return 95;

        CapSlot send_child1;
        auto send_child1_opt = send_slot1.derive();
        if (!send_child1_opt) return 96;
        send_child1 = std::move(*send_child1_opt);
        if (ep.get_ref_count() != 5) return 97;

        CapSlot send_from_replica = recv_replica.create_child<SendEndpointData>(CapRights::ALL, retain_embedded(&ep), 200ULL, 0ULL);
        if (ep.get_ref_count() != 6) return 98;

        recv_replica.revoke_children();
        if (!send_from_replica.is_null() || recv_replica.is_null()) return 104;
        if (ep.get_ref_count() != 5) return 108;

        send_slot1.revoke_children();
        if (!send_child1.is_null() || send_slot1.is_null()) return 110;
        if (ep.get_ref_count() != 4) return 112;

        recv_slot.revoke_children();
        if (!send_slot1.is_null() || !recv_replica.is_null()) return 114;
        if (ep.get_ref_count() != 2) return 116;

        recv_slot.reset();
        if (!recv_slot.is_null() || ep.get_ref_count() != 1) return 118;
    }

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
            if (!prev_ref) return 200;
            CNode* prev = prev_ref.get();
            CapSlot head_slot = CapSlot::create<CNodeData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(prev_ref));

            for (std::size_t i = 1; i < kChainDepth; ++i) {
                RefPtr<CNode> next_ref = test_ram->retype_cnode(1);
                if (!next_ref) return 201;
                CNode* next = next_ref.get();
                *prev->getSlot(0) = CapSlot::create<CNodeData>(nullptr, CapRights::ALL, std::move(next_ref));
                prev = next;
            }
            *prev->getSlot(0) = CapSlot::create<RecvEndpointData>(nullptr, CapRights::ALL, retain_embedded(&sentinel_ep));
            if (sentinel_ep.get_ref_count() != 2) return 202;

            head_slot.reset();
            if (!head_slot.is_null() || sentinel_ep.get_ref_count() != 1) return 203;
        }

        // 7b. 300-deep serial CNode chain single Revoke
        test_ram->reset();
        {
            Endpoint sentinel_ep;
            CapSlot revoke_root_slot = CapSlot::create<FrameData>(nullptr, CapRights::ALL, 0x20000000u, 1u);

            RefPtr<CNode> prev_ref = test_ram->retype_cnode(1);
            if (!prev_ref) return 210;
            CNode* prev = prev_ref.get();
            CapSlot head_slot = revoke_root_slot.create_child<CNodeData>(CapRights::ALL, std::move(prev_ref));

            for (std::size_t i = 1; i < kChainDepth; ++i) {
                RefPtr<CNode> next_ref = test_ram->retype_cnode(1);
                if (!next_ref) return 211;
                CNode* next = next_ref.get();
                *prev->getSlot(0) = CapSlot::create<CNodeData>(nullptr, CapRights::ALL, std::move(next_ref));
                prev = next;
            }
            *prev->getSlot(0) = CapSlot::create<RecvEndpointData>(nullptr, CapRights::ALL, retain_embedded(&sentinel_ep));
            if (sentinel_ep.get_ref_count() != 2) return 212;

            revoke_root_slot.revoke_children();
            if (revoke_root_slot.is_null() || revoke_root_slot.cdt().first_child() != nullptr) return 213;
            if (!head_slot.is_null() || sentinel_ep.get_ref_count() != 1) return 214;
        }

        // 7c. 300-deep CDT derivation chain inside a 512-slot CNode
        test_ram->reset();
        {
            RefPtr<CNode> flat_cn = test_ram->retype_cnode(9); // 512 slots
            if (!flat_cn) return 220;
            *flat_cn->getSlot(0) = CapSlot::create<FrameData>(nullptr, CapRights::ALL, 0x30000000u, 1u);
            for (std::size_t i = 1; i < kChainDepth; ++i) {
                auto derived = flat_cn->getSlot(i - 1)->derive();
                if (!derived) return 221;
                *flat_cn->getSlot(i) = std::move(*derived);
            }
            flat_cn->getSlot(0)->revoke_children();
            if (flat_cn->getSlot(0)->is_null() || flat_cn->getSlot(0)->cdt().first_child() != nullptr) return 222;
            for (std::size_t i = 1; i < kChainDepth; ++i) {
                if (!flat_cn->getSlot(i)->is_null()) return 223;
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
        if (!holder_cn_ref) return 230;
        CNode* holder_cn = holder_cn_ref.get();

        CapSlot* root_in_holder = holder_cn->getSlot(0);
        *root_in_holder = CapSlot::create<FrameData>(nullptr, CapRights::ALL, 0x40000000u, 1u);

        Endpoint sentinel_ep;
        *holder_cn->getSlot(1) = CapSlot::create<RecvEndpointData>(nullptr, CapRights::ALL, retain_embedded(&sentinel_ep));

        CapSlot child_holder_cap = root_in_holder->create_child<CNodeData>(CapRights::ALL, std::move(holder_cn_ref));

        root_in_holder->revoke_children();
        if (!child_holder_cap.is_null()) return 231;
        if (!root_in_holder->is_null() || !holder_cn->getSlot(1)->is_null()) return 232;
        if (sentinel_ep.get_ref_count() != 1) return 233;

        // RamObject::reset() cascade reclamation of 64-deep CNode chain
        test_ram->reset();
        RefPtr<RamObject> sub_ram_ref = test_ram->slice(16);
        if (!sub_ram_ref) return 234;
        RamObject* sub_ram = sub_ram_ref.get();
        CapSlot sub_cap = CapSlot::create<RamData>(
            test_ram->children_root_ptr(),
            CapRights::for_ram(SlotRights::ALL, CommRights::ALL, ObjectRights::Ram::ALL),
            std::move(sub_ram_ref));

        Endpoint sentinel_ep2;
        RefPtr<CNode> prev_ref = sub_ram->retype_cnode(1);
        if (!prev_ref) return 235;
        CNode* prev = prev_ref.get();
        CapSlot sub_head_slot = CapSlot::create<CNodeData>(sub_ram->children_root_ptr(), CapRights::ALL, std::move(prev_ref));
        for (std::size_t i = 1; i < 64; ++i) {
            RefPtr<CNode> next_ref = sub_ram->retype_cnode(1);
            if (!next_ref) return 236;
            CNode* next = next_ref.get();
            *prev->getSlot(0) = CapSlot::create<CNodeData>(nullptr, CapRights::ALL, std::move(next_ref));
            prev = next;
        }
        *prev->getSlot(0) = CapSlot::create<RecvEndpointData>(nullptr, CapRights::ALL, retain_embedded(&sentinel_ep2));
        if (sentinel_ep2.get_ref_count() != 2) return 237;

        sub_ram->reset();
        if (!sub_head_slot.is_null() || sentinel_ep2.get_ref_count() != 1) return 238;
        if (sub_ram->front_offset() != 0 || sub_ram->remaining_pages() != 16) return 239;

        sub_cap.reset();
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
        if (!iopt_root_ref || !iopt_l1_ref || !test_ram->alloc_back_pages(1, dma_phys, true)) return 250;
        IOPageTableObject* iopt_root = iopt_root_ref.get();
        IOPageTableObject* iopt_l1   = iopt_l1_ref.get();

        constexpr CapRights iopt_all = CapRights::for_io_pagetable(SlotRights::ALL, CommRights::ALL, ObjectRights::IOPageTable::ALL);
        CapSlot iopt_root_slot = CapSlot::create<IOPageTableData>(test_ram->children_root_ptr(), iopt_all, std::move(iopt_root_ref));
        CapSlot iopt_l1_slot = CapSlot::create<IOPageTableData>(test_ram->children_root_ptr(), iopt_all, std::move(iopt_l1_ref));
        CapSlot dma_frame_slot = CapSlot::create<FrameData>(test_ram->children_root_ptr(), CapRights::ALL, dma_phys.raw(), 1u);

        if (iopt_root->map_child_table(511, &iopt_l1_slot) != 0) return 251;
        if (iopt_l1->map_frame(511, &dma_frame_slot, 0, IoMapFrameFlags::WRITE) != 0) return 252;
        if (!(*iopt_root->hw_table())[511].isPresent()) return 253;
        if (!(*iopt_l1->hw_table())[511].isPresent()) return 254;
        auto iopt_root_ref_slot = CapSlotRefOf<IOPageTableData>::try_from(iopt_root_slot);
        if (!iopt_root_ref_slot) return 255;
        bind_iopt_slot = IOPageTableData::create_bound_ioas(*iopt_root_ref_slot, &dummy_group);
        if (bind_iopt_slot.type() != CapType::BoundIommuGroupIoas || bind_iopt_slot.get()->owner != &dummy_group) return 327;

        dma_frame_slot.revoke_children();
        if ((*iopt_l1->hw_table())[511].isPresent()) return 256;
        dma_frame_slot.reset();

        bind_iopt_slot.reset();
        iopt_l1_slot.revoke_children();
        if ((*iopt_root->hw_table())[511].isPresent()) return 257;
        iopt_l1_slot.reset();

        iopt_root_slot.reset();
        test_ram->reset();
    }

    // -------------------------------------------------------------------------
    // Test 10: IDT/TSS IST vectors, irq::registerHandler checks, std::has_single_bit, Cptr
    // -------------------------------------------------------------------------
    {
        if (oz::x86_64::getIdtEntryIst(2) != 2) return 260;  // NMI -> IST2
        if (oz::x86_64::getIdtEntryIst(8) != 1) return 261;  // #DF -> IST1
        if (oz::x86_64::getIdtEntryIst(18) != 3) return 262; // #MC -> IST3

        std::uint64_t df_ist = oz::x86_64::getTssIst(1);
        std::uint64_t nmi_ist = oz::x86_64::getTssIst(2);
        std::uint64_t mc_ist = oz::x86_64::getTssIst(3);
        if (df_ist == 0 || nmi_ist == 0 || mc_ist == 0) return 263;
        if ((df_ist & 0xFULL) != 0 || (nmi_ist & 0xFULL) != 0 || (mc_ist & 0xFULL) != 0) return 264;
        if (df_ist == nmi_ist || df_ist == mc_ist || nmi_ist == mc_ist) return 265;

        IRQHandler dummy1, dummy2;
        if (oz::irq::registerHandler(0, &dummy1)) return 266;
        if (oz::irq::registerHandler(31, &dummy1)) return 267;
        if (oz::irq::isValidUserVector(32) || oz::irq::isValidUserVector(254) || oz::irq::isValidUserVector(255)) return 278;
        if (!oz::irq::isValidUserVector(33) || !oz::irq::isValidUserVector(253)) return 279;
        if (oz::irq::registerHandler(32, &dummy1)) return 280;
        if (oz::irq::registerHandler(254, &dummy1)) return 281;
        if (oz::irq::registerHandler(255, &dummy1)) return 282;
        if (oz::irq::registerHandler(250, nullptr)) return 268;
        if (!oz::irq::registerHandler(250, &dummy1)) return 269;
        if (oz::irq::registerHandler(250, &dummy2)) return 270;
        if (oz::irq::getHandler(250) != &dummy1) return 271;
        if (!oz::irq::unregisterHandler(250, &dummy1)) return 272;
        if (oz::irq::getHandler(250) != nullptr) return 273;

        // Re-initializing an inactive IRQHandler via init() must preserve clean state without panicking
        dummy1.init(250);
        dummy1.init(251);
        if (dummy1.get_vector() != 251 || !dummy1.isMasked() || dummy1.isRegistered()) return 283;

        if (std::has_single_bit(0ULL) || !std::has_single_bit(1ULL) || !std::has_single_bit(2ULL) ||
            std::has_single_bit(3ULL) || !std::has_single_bit(4ULL) ||
            !std::has_single_bit(1ULL << 63) || std::has_single_bit(~0ULL)) {
            return 274;
        }

        std::uint64_t enc = encode_root_slot(5, 12);
        if (enc == CPTR_NULL || encode_root_slot(5, 64) != CPTR_NULL) return 275;
        if (to_root_cptr(5, 0) != CPTR_NULL || to_root_cptr(5, 63) != CPTR_NULL) return 276;
        if (to_root_cptr(5, 12) != enc || to_root_cptr(enc, 12) != enc) return 277;
    }

    // -------------------------------------------------------------------------
    // Test 11: C++20 Result assignment, BAR shadow release & IOMMU/Switch invariants
    // -------------------------------------------------------------------------
    {
        // 11a. BAR Frame PtFrameShadow release (dedicated CdtLeaf<RefPtr<PciDeviceEntry>>)
        test_ram->reset();
        RefPtr<PageTableObject> pt_bar_ref = test_ram->retype_pagetable(1);
        if (!pt_bar_ref) return 290;
        PageTableObject* pt_bar = pt_bar_ref.get();
        PciDeviceEntry dummy_dev{};
        dummy_dev.add_ref(); // ref_count = 1
        CapSlot pt_bar_cap = CapSlot::create<PageTableData>(test_ram->children_root_ptr(), CapType::PageTable, CapRights::ALL, std::move(pt_bar_ref));
        CapSlot bar_frame_cap = CapSlot::create<FrameData>(
            test_ram->children_root_ptr(), CapRights::ALL,
            0xE0000000ULL, 1u, FRAME_FLAG_IS_DEVICE, retain_embedded(&dummy_dev)); // ref = 2
        if (pt_bar->map_frame(7, &bar_frame_cap, 0, MapFrameFlags::WRITABLE) != 0) return 291; // ref = 3
        if (!pt_bar->frame_shadow_slots()[7].is_pt_frame_shadow() || pt_bar->frame_shadow_slots()[7].data() != &dummy_dev) return 292;
        if (dummy_dev.ref_count != 3) return 293;
        if (pt_bar->unmap_entry(7) != 0) return 294; // ref = 2
        if (dummy_dev.ref_count != 2 || pt_bar->frame_shadow_slots()[7].is_pt_frame_shadow() || pt_bar->frame_shadow_slots()[7].data() != nullptr) return 295;
        bar_frame_cap.reset(); // ref = 1
        pt_bar_cap.reset();
        if (dummy_dev.ref_count != 1) return 296;
        test_ram->reset();

        // 11b. Result<NonTrivial, OzError> 4 assignment combinations + self-assignment
        struct NonTrivialCounter {
            int val{0};
            int* alive_cnt{nullptr};
            NonTrivialCounter(int v, int* c) : val(v), alive_cnt(c) { ++(*alive_cnt); }
            NonTrivialCounter(const NonTrivialCounter& o) : val(o.val), alive_cnt(o.alive_cnt) { ++(*alive_cnt); }
            NonTrivialCounter(NonTrivialCounter&& o) noexcept : val(o.val), alive_cnt(o.alive_cnt) { ++(*alive_cnt); }
            ~NonTrivialCounter() { --(*alive_cnt); }
        };
        int live = 0;
        {
            using R = Result<NonTrivialCounter, OzError>;
            R r_ok1(NonTrivialCounter(10, &live));
            R r_ok2(NonTrivialCounter(20, &live));
            R r_err1(OzError::InvalidArgument);
            R r_err2(OzError::PermissionDenied);
            if (live != 2) return 297;

            r_ok1 = r_ok2;   // Ok <- Ok
            if (!r_ok1.is_ok() || r_ok1.value().val != 20 || live != 2) return 298;
            r_ok1 = r_err1;  // Ok <- Err
            if (!r_ok1.is_err() || r_ok1.error() != OzError::InvalidArgument || live != 1) return 299;
            r_err2 = r_err1; // Err <- Err
            if (!r_err2.is_err() || r_err2.error() != OzError::InvalidArgument || live != 1) return 300;
            r_err2 = r_ok2;  // Err <- Ok
            if (!r_err2.is_ok() || r_err2.value().val != 20 || live != 2) return 301;

            // Self-assignment (copy and move)
            R& self_ref = r_err2;
            r_err2 = self_ref;
            if (!r_err2.is_ok() || r_err2.value().val != 20 || live != 2) return 302;
            r_err2 = static_cast<R&&>(self_ref);
            if (!r_err2.is_ok() || r_err2.value().val != 20 || live != 2) return 303;

            // Move assignments across Ok/Err
            r_err2 = R(OzError::Timeout);
            if (!r_err2.is_err() || r_err2.error() != OzError::Timeout || live != 1) return 304;
            r_err2 = R(NonTrivialCounter(30, &live));
            if (!r_err2.is_ok() || r_err2.value().val != 30 || live != 2) return 305;
        }
        if (live != 0) return 306;

        // 11c. PCIe Switch Union-Find isolation (single-level & multi-level)
        {
            PciDeviceEntry devs[11]{};
            // 0: Root Switch Upstream Port (bus 1 -> sec 2..8)
            devs[0].is_bridge = true; devs[0].is_pcie = true; devs[0].device_port_type = 5;
            devs[0].bus = 1; devs[0].secondary_bus = 2; devs[0].subordinate_bus = 8;
            // 1: Non-ACS Downstream Port D1 (bus 2 -> sec 3..3), 2: Endpoint E1 (bus 3)
            devs[1].is_bridge = true; devs[1].is_pcie = true; devs[1].device_port_type = 6;
            devs[1].bus = 2; devs[1].dev = 0; devs[1].secondary_bus = 3; devs[1].subordinate_bus = 3; devs[1].acs_isolated = false;
            devs[2].is_bridge = false; devs[2].bus = 3;
            // 3: Non-ACS Downstream Port D2 (bus 2 -> sec 4..4), 4: Endpoint E2 (bus 4)
            devs[3].is_bridge = true; devs[3].is_pcie = true; devs[3].device_port_type = 6;
            devs[3].bus = 2; devs[3].dev = 1; devs[3].secondary_bus = 4; devs[3].subordinate_bus = 4; devs[3].acs_isolated = false;
            devs[4].is_bridge = false; devs[4].bus = 4;
            // 5: ACS-isolated Downstream Port D3 (bus 2 -> sec 5..7)
            devs[5].is_bridge = true; devs[5].is_pcie = true; devs[5].device_port_type = 6;
            devs[5].bus = 2; devs[5].dev = 2; devs[5].secondary_bus = 5; devs[5].subordinate_bus = 7; devs[5].acs_isolated = true;
            // 6: Nested Switch Upstream Port U1 (bus 5 -> sec 6..7)
            devs[6].is_bridge = true; devs[6].is_pcie = true; devs[6].device_port_type = 5;
            devs[6].bus = 5; devs[6].secondary_bus = 6; devs[6].subordinate_bus = 7;
            // 7: Nested non-ACS Downstream Port D4 (bus 6 -> sec 7..7), 8: Endpoint E3 (bus 7)
            devs[7].is_bridge = true; devs[7].is_pcie = true; devs[7].device_port_type = 6;
            devs[7].bus = 6; devs[7].secondary_bus = 7; devs[7].subordinate_bus = 7; devs[7].acs_isolated = false;
            devs[8].is_bridge = false; devs[8].bus = 7;
            // 9: ACS-isolated Downstream Port D5 (bus 2 -> sec 8..8), 10: Endpoint E4 (bus 8)
            devs[9].is_bridge = true; devs[9].is_pcie = true; devs[9].device_port_type = 6;
            devs[9].bus = 2; devs[9].dev = 3; devs[9].secondary_bus = 8; devs[9].subordinate_bus = 8; devs[9].acs_isolated = true;
            devs[10].is_bridge = false; devs[10].bus = 8;

            std::size_t uf[11]{};
            build_iommu_groups_uf(devs, 11, uf);
            auto find_root = [&](std::size_t x) {
                while (uf[x] != x) x = uf[x];
                return x;
            };
            // E1 and E2 share group with U0; E3 (nested switch) and E4 (ACS port) stay isolated
            if (find_root(2) != find_root(4)) return 307;
            if (find_root(2) != find_root(0)) return 308;
            if (find_root(8) == find_root(2)) return 309;
            if (find_root(8) != find_root(6)) return 310;
            if (find_root(10) == find_root(2) || find_root(10) == find_root(8)) return 311;
        }

        // 11d. Multi-DRHD no-fallback & QI ring full invariants
        if (oz::iommu::test_iommu_internal_invariants() != 0) return 312;

        // 11e. derive_bar_frame LAPIC / DRHD MMIO overlap rejection
        {
            PciDeviceEntry overlap_dev{};
            overlap_dev.add_ref();
            overlap_dev.bars[0].valid = true;
            overlap_dev.bars[0].phys_base = 0xFEE00000ULL;
            overlap_dev.bars[0].size = 4096ULL;
            CapSlot odest_cap;
            CapSlot odev_cap = CapSlot::create<DeviceData>(nullptr, CapRights::ALL, retain_embedded(&overlap_dev), overlap_dev.segment_bdf());
            if (overlap_dev.derive_bar_frame(0, &odev_cap, &odest_cap) != SYS_ERR_PERM) return 313;
            if (oz::iommu::drhd_count() > 0) {
                overlap_dev.bars[0].phys_base = oz::iommu::drhd_mmio_base(0) & ~0xFFFULL;
                if (overlap_dev.derive_bar_frame(0, &odev_cap, &odest_cap) != SYS_ERR_PERM) return 314;
            }
            odev_cap.reset();
        }

        // 11f. PciDeviceEntry FLR state machine, ACS re-enable, ATS disable & IRQHandler exclusive MSI bind
        {
            test_ram->reset();
            PhysFrame cfg_phys{};
            void* cfg_ptr = test_ram->alloc_back_pages(1, cfg_phys, true);
            if (!cfg_ptr) return 315;
            auto cfg_virt = reinterpret_cast<std::uintptr_t>(cfg_ptr);

            auto w16 = [&](std::uint16_t off, std::uint16_t v) {
                *reinterpret_cast<volatile std::uint16_t*>(cfg_virt + off) = v;
            };
            auto w32 = [&](std::uint16_t off, std::uint32_t v) {
                *reinterpret_cast<volatile std::uint32_t*>(cfg_virt + off) = v;
            };
            auto r16 = [&](std::uint16_t off) -> std::uint16_t {
                return *reinterpret_cast<const volatile std::uint16_t*>(cfg_virt + off);
            };

            w16(0x06, 1U << 4);        // Status: Capabilities List
            *reinterpret_cast<volatile std::uint8_t*>(cfg_virt + 0x34) = 0x40;
            w16(0x40, 0x0010U);        // PCIe Cap ID=0x10, Next=0
            w32(0x44, 1U << 28);       // DevCap: FLR supported
            w32(0x100, 0x000DU | (0x120U << 20)); // ExtCap ACS(0x000D) -> next 0x120
            w16(0x104, 0x001FU);       // ACS Cap: SV|TB|RR|CR|UF
            w16(0x106, 0x0000U);       // ACS Ctrl: cleared (simulating post-FLR reset)
            w32(0x120, 0x000FU);       // ExtCap ATS(0x000F) -> next 0
            w16(0x126, 1U << 15);      // ATS Ctrl: Enable=1 (must be cleared after FLR)

            PciDeviceEntry flr_dev{};
            flr_dev.is_pcie = true;
            flr_dev.has_flr = true;
            flr_dev.is_multifunction = true;
            flr_dev.pcie_cap_offset = 0x40;
            flr_dev.acs_isolated = true; // Was isolated prior to FLR
            flr_dev.config_virt = cfg_virt;
            flr_dev.msi.present = true;
            flr_dev.msi.cap_offset = 0x80;

            if (flr_dev.reset_flr(1) != SYS_ERR_INVALID_STATE) return 316;
            if (flr_dev.reset_flr(0) != 0 || !flr_dev.flr_in_progress) return 317;
            if (flr_dev.reset_flr(0) != SYS_ERR_BUSY) return 318;

            std::uint32_t tmp_cfg = 0;
            if (flr_dev.read_config(0x00, 2, tmp_cfg) != SYS_ERR_BUSY) return 319;
            if (flr_dev.write_config(0x0C, 1, 0) != SYS_ERR_BUSY) return 320;
            CapSlot dummy_irq_slot;
            if (flr_dev.configure_msi(0, &dummy_irq_slot) != SYS_ERR_BUSY) return 321;

            // Before 100ms elapsed: phase=1 must return SYS_ERR_BUSY
            flr_dev.flr_start_tsc = oz::x86_64::rdtsc();
            if (flr_dev.reset_flr(1) != SYS_ERR_BUSY) return 322;

            // Simulate >100ms elapsed
            flr_dev.flr_start_tsc = 0;
            if (flr_dev.reset_flr(1) != 0 || flr_dev.flr_in_progress) return 323;
            if (!flr_dev.acs_isolated || (r16(0x106) & 0x001DU) != 0x001DU) return 324;
            if ((r16(0x126) & (1U << 15)) != 0) return 325;

            // Exclusive IRQHandler ownership check in configure_msi (checked before IRTE allocation)
            IRQHandler excl_irq;
            excl_irq.init(120);
            excl_irq.setHwMaskOwner(&flr_dev, 0, nullptr);
            PciDeviceEntry other_dev{};
            other_dev.config_virt = cfg_virt;
            other_dev.msi.present = true;
            CapSlot irq_cap = CapSlot::create<IRQHandlerData>(nullptr, CapRights::ALL, 120ULL, &excl_irq);
            if (other_dev.configure_msi(0, &irq_cap) != SYS_ERR_BUSY) return 326;
            excl_irq.clearHwMaskOwner(&flr_dev, 0);
            irq_cap.reset();
            test_ram->reset();
        }
    }

    // -------------------------------------------------------------------------
    // Test 12: Ownership APIs, Notif binding validation, Fault IPC guard, UB/type hardening
    // -------------------------------------------------------------------------
    {
        // 12a. RefPtr + CapSlot::create ownership & refcount symmetry
        test_ram->reset();
        RefPtr<Notification> n_owned_ref = test_ram->retype_notification();
        if (!n_owned_ref) return 340;
        Notification* n_owned = n_owned_ref.get();
        CapSlot adopt_slot = CapSlot::create<RecvNotificationData>(
            test_ram->children_root_ptr(),
            CapRights::for_recv_notification(SlotRights::ALL, CommRights::ALL, ObjectRights::RecvNotification::ALL),
            std::move(n_owned_ref));
        if (n_owned->get_ref_count() != 1 || adopt_slot.cdt().parent() != test_ram->children_root_ptr()->cdt_header()) return 341;
        CapSlot send_unmasked = adopt_slot.create_child<SendNotificationData>(
            CapRights::for_send_notification(SlotRights::ALL, CommRights::ALL),
            retain_embedded(n_owned), 0ULL, 0ULL);
        CapSlot send_masked = adopt_slot.create_child<SendNotificationData>(
            CapRights::for_send_notification(SlotRights::ALL, CommRights::ALL),
            retain_embedded(n_owned), 0x10ULL, 0x20ULL);
        if (n_owned->get_ref_count() != 3 || send_unmasked.cdt().parent() != adopt_slot.cdt().cdt_header()) return 342;

        Endpoint ep_owned;
        CapSlot ep_recv_slot = adopt_slot.create_child<RecvEndpointData>(CapRights::ALL, retain_embedded(&ep_owned));
        if (ep_owned.get_ref_count() != 2) return 343;
        CapSlot ep_send_slot = ep_recv_slot.create_child<SendEndpointData>(CapRights::ALL, retain_embedded(&ep_owned), 7ULL, 0ULL);
        if (ep_owned.get_ref_count() != 3) return 344;
        ep_send_slot.reset();
        ep_recv_slot.reset();
        if (ep_owned.get_ref_count() != 1) return 345;

        // 12b. validate_notification_binding (128-bit SendNotification)
        auto v_null = validate_notification_binding(nullptr, 0, 0);
        if (v_null.error != 0 || v_null.notification != nullptr || v_null.effective_mask.non_zero()) return 346;
        CapSlot empty_slot;
        if (validate_notification_binding(&empty_slot, 1, 0).error != SYS_ERR_INVALID) return 347;
        CapSlot non_notif_slot = CapSlot::create<FrameData>(nullptr, CapRights::ALL, 0x5000u, 1u);
        if (validate_notification_binding(&non_notif_slot, 1, 0).error != SYS_ERR_INVALID_TYPE) return 348;
        if (validate_notification_binding(&adopt_slot, 1, 0).error != SYS_ERR_INVALID_TYPE) return 349;
        if (validate_notification_binding(&send_unmasked, 0, 0).error != SYS_ERR_INVALID) return 350;
        auto v_128 = validate_notification_binding(&send_unmasked, 0x3, 0x5);
        if (v_128.error != 0 || v_128.notification != n_owned ||
            v_128.effective_mask.lo != 0x3 || v_128.effective_mask.hi != 0x5) return 351;
        auto v_override = validate_notification_binding(&send_masked, 0x2, 0x4);
        if (v_override.error != 0 || v_override.notification != n_owned ||
            v_override.effective_mask.lo != 0x10 || v_override.effective_mask.hi != 0x20) return 352;

        // 12b2. Notification 128-bit signal OR, hop limit & cycle natural termination
        n_owned->signal(0x11, 0x22);
        n_owned->signal(0x04, 0x40);
        NotifMask got = n_owned->poll();
        if (got.lo != 0x15 || got.hi != 0x62 || n_owned->has_signals()) return 353;

        // Hop limit check: chain of MAX_NOTIF_PROPAGATION_HOPS + 2 nodes
        {
            constexpr std::size_t CHAIN_LEN = MAX_NOTIF_PROPAGATION_HOPS + 2;
            Notification* nodes[CHAIN_LEN]{};
            CapSlot rcaps[CHAIN_LEN]{};
            CapSlot scaps[CHAIN_LEN]{};
            for (std::size_t i = 0; i < CHAIN_LEN; ++i) {
                RefPtr<Notification> node_ref = test_ram->retype_notification();
                if (!node_ref) return 353;
                nodes[i] = node_ref.get();
                rcaps[i] = CapSlot::create<RecvNotificationData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(node_ref));
                scaps[i] = rcaps[i].create_child<SendNotificationData>(CapRights::ALL, retain_embedded(nodes[i]), 0ULL, 0ULL);
            }
            for (std::size_t i = 0; i + 1 < CHAIN_LEN; ++i) {
                if (nodes[i]->bind_parent(&scaps[i + 1], NotifMask{1ULL << (i % 64), 1ULL << ((i + 1) % 64)}) != 0) {
                    return 353;
                }
            }
            nodes[0]->signal(1ULL, 0ULL);
            if (!nodes[MAX_NOTIF_PROPAGATION_HOPS]->has_signals()) return 353;
            if (nodes[MAX_NOTIF_PROPAGATION_HOPS + 1]->has_signals()) return 353;
            for (std::size_t i = 0; i < CHAIN_LEN; ++i) {
                scaps[i].reset();
                rcaps[i].reset();
            }
        }

        // Cycle natural termination check (A -> B -> A)
        {
            RefPtr<Notification> na_ref = test_ram->retype_notification();
            RefPtr<Notification> nb_ref = test_ram->retype_notification();
            Notification* na = na_ref.get();
            Notification* nb = nb_ref.get();
            CapSlot ra = CapSlot::create<RecvNotificationData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(na_ref));
            CapSlot rb = CapSlot::create<RecvNotificationData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(nb_ref));
            CapSlot sa = ra.create_child<SendNotificationData>(CapRights::ALL, retain_embedded(na), 0x1ULL, 0x0ULL);
            CapSlot sb = rb.create_child<SendNotificationData>(CapRights::ALL, retain_embedded(nb), 0x0ULL, 0x1ULL);
            if (na->bind_parent(&sb, NotifMask{0x0, 0x1}) != 0) return 353;
            if (nb->bind_parent(&sa, NotifMask{0x1, 0x0}) != 0) return 353;
            na->signal(0x2, 0x0);
            NotifMask ma = na->poll();
            NotifMask mb = nb->poll();
            if (ma.lo != 0x3 || ma.hi != 0x0 || mb.lo != 0x0 || mb.hi != 0x1) return 353;
            na->unbind_parent();
            nb->unbind_parent();
            sa.reset();
            sb.reset();
            ra.reset();
            rb.reset();
        }

        send_masked.reset();
        send_unmasked.reset();
        adopt_slot.reset();
        test_ram->reset();

        // 12c. Thread::is_in_fault_ipc() & set_invocation_result_words() guard
        Thread ft(0);
        ft.trap_frame.trap_num = 14;
        ft.trap_frame.rax = 0xDEAD;
        ft.trap_frame.rsi = 0xBEEF;
        if (!ft.is_in_fault_ipc()) return 354;
        set_invocation_result_words(&ft, 0x11, 0x22);
        if (ft.trap_frame.rax != 0xDEAD || ft.trap_frame.rsi != 0xBEEF) return 355;
        ft.trap_frame.trap_num = TRAP_NUM_SYSCALL;
        if (ft.is_in_fault_ipc()) return 356;
        set_invocation_result_words(&ft, 0x11, 0x22);
        if (ft.trap_frame.rax != 0 || ft.trap_frame.rsi != 0x11 || ft.trap_frame.rdx != 0x22) return 357;

        // 12d. PageBlock conversion constraint & BootBumpEntry metadata
        static_assert(std::is_convertible_v<PageBlock<BootBumpEntry>, PageBlock<>>);
        static_assert(!std::is_convertible_v<PageBlock<>, PageBlock<BootBumpEntry>>);
        static_assert(!std::is_convertible_v<PageBlock<BootBumpEntry>, PageBlock<BuddyFreeListEntry>>);
        static_assert(!std::is_convertible_v<PageBlock<BuddyFreeListEntry>, PageBlock<BootBumpEntry>>);
        PageFrameDescriptor pfd{};
        pfd.ownerType = PageOwnerType::BOOT_BUMP;
        std::construct_at(reinterpret_cast<BootBumpEntry*>(pfd.ownerData), BootBumpEntry{0x1234000ULL});
        PageBlock<> blk(&pfd);
        auto typed_bump = blk.withMetadata<BootBumpEntry>();
        if (!typed_bump || typed_bump[0].phys_addr != 0x1234000ULL) return 358;
        if (blk.withMetadata<BuddyFreeListEntry>()) return 359;

        // 12e. CallNode layout (virtual_irq_owner removed in Issue 0120) & IRQHandler::init() clean-null checks
        static_assert(sizeof(CallNode) == 32);
        IRQHandler irq_test;
        irq_test.init(252);
        if (!irq_test.irq_notif_cslot.is_clean_null()) return 360;
        if (!irq_test.sched_cslot.is_clean_null()) return 361;
        if (!irq_test.virtual_sched.bound_notif_cslot.is_clean_null()) return 362;
        if (!irq_test.isMasked() || irq_test.isRegistered() || irq_test.is_domain_active()) return 363;

        // 12f. Unaligned volatile compound-assignment guard
        auto can_assign = []<typename U>(U*) consteval -> bool {
            return requires(U u, std::uint64_t v) { u = v; };
        };
        auto can_convert = []<typename U>(U*) consteval -> bool {
            return requires(U u) { static_cast<std::uint64_t>(u); };
        };
        auto can_or_eq = []<typename U>(U*) consteval -> bool {
            return requires(U u, std::uint64_t v) { u |= v; };
        };
        auto can_and_eq = []<typename U>(U*) consteval -> bool {
            return requires(U u, std::uint64_t v) { u &= v; };
        };
        using U64 = Unaligned<std::uint64_t, Aligned4>;
        static_assert(can_assign(static_cast<U64*>(nullptr)));
        static_assert(can_convert(static_cast<U64*>(nullptr)));
        static_assert(can_or_eq(static_cast<U64*>(nullptr)));
        static_assert(can_and_eq(static_cast<U64*>(nullptr)));
        static_assert(can_assign(static_cast<volatile U64*>(nullptr)));
        static_assert(can_convert(static_cast<volatile U64*>(nullptr)));
        static_assert(!can_or_eq(static_cast<volatile U64*>(nullptr)));
        static_assert(!can_and_eq(static_cast<volatile U64*>(nullptr)));

        // 12g. Freestanding std::optional<std::uint16_t> (without .value())
        std::optional<std::uint16_t> empty_opt = std::nullopt;
        if (empty_opt || empty_opt.has_value() || empty_opt.value_or(7U) != 7U) return 364;
        std::optional<std::uint16_t> set_opt = static_cast<std::uint16_t>(42U);
        if (!set_opt || !set_opt.has_value() || *set_opt != 42U || set_opt.value_or(7U) != 42U) return 365;

        // 12h. Strong address types (PhysAddr/PhysFrame/VirtAddr/UserVirtAddr)
        static_assert(sizeof(PhysAddr) == 8 && alignof(PhysAddr) == 8);
        static_assert(sizeof(PhysFrame) == 8 && alignof(PhysFrame) == 8);
        static_assert(sizeof(VirtAddr) == 8 && alignof(VirtAddr) == 8);
        static_assert(sizeof(UserVirtAddr) == 8 && alignof(UserVirtAddr) == 8);
        static_assert(__is_trivially_copyable(PhysAddr) && !__is_polymorphic(PhysAddr));
        static_assert(__is_trivially_copyable(PhysFrame) && !__is_polymorphic(PhysFrame));
        static_assert(__is_trivially_copyable(VirtAddr) && !__is_polymorphic(VirtAddr));
        static_assert(__is_trivially_copyable(UserVirtAddr) && !__is_polymorphic(UserVirtAddr));

        PhysAddr pa{};
        if (!PhysAddr::null().is_null()) return 366;
        if (!PhysAddr::try_from_raw(MAX_PHYS_ADDR, pa) || pa.raw() != MAX_PHYS_ADDR) return 367;
        if (PhysAddr::try_from_raw(MAX_PHYS_ADDR + 1ULL, pa)) return 368;
        if (pa.is_page_aligned() || !pa.align_down().is_page_aligned()) return 369;
        if (PhysAddr::from_raw(0x1234ULL).align_down().raw() != 0x1000ULL) return 370;
        if (PhysAddr::from_raw(0x1000ULL).add(0x40ULL).raw() != 0x1040ULL) return 371;
        if (!(PhysAddr::from_raw(0x1000ULL) < PhysAddr::from_raw(0x2000ULL))) return 372;

        PhysFrame pf{};
        if (!PhysFrame::try_from_raw(0ULL, pf) || !pf.is_null()) return 373;
        if (!PhysFrame::try_from_raw(0x1000ULL, pf) || pf.pfn() != 1ULL || pf.raw() != 0x1000ULL) return 374;
        if (PhysFrame::try_from_raw(0x1ULL, pf)) return 375;
        if (PhysFrame::try_from_raw(0x1001ULL, pf)) return 376;
        if (PhysFrame::try_from_raw(0x1FFFULL, pf)) return 377;
        if (PhysFrame::try_from_raw(MAX_PHYS_ADDR, pf)) return 378;
        if (PhysFrame::try_from_raw(MAX_PHYS_ADDR + 1ULL, pf)) return 379;
        constexpr std::uintptr_t MAX_PHYS_FRAME = MAX_PHYS_ADDR & ~PAGE_MASK;
        if (!PhysFrame::try_from_raw(MAX_PHYS_FRAME, pf) || pf.raw() != MAX_PHYS_FRAME) return 380;

        PhysFrame pf_next{};
        if (!PhysFrame::from_raw_checked(0x2000ULL).try_next(3, pf_next) || pf_next.raw() != 0x5000ULL) return 381;
        if (!pf.try_next(0, pf_next) || pf_next != pf) return 382;
        if (pf.try_next(1, pf_next)) return 383;
        if (PhysFrame::from_raw_checked(0x1000ULL).try_next(~static_cast<std::size_t>(0), pf_next)) return 384;

        VirtAddr va_user = VirtAddr::from_raw(USER_SPACE_LIMIT - 1ULL);
        VirtAddr va_non_user = VirtAddr::from_raw(USER_SPACE_LIMIT);
        VirtAddr va_high = kernel_virt_base();
        if (!va_user.is_user() || !va_user.is_canonical()) return 385;
        if (va_non_user.is_user() || va_non_user.is_canonical()) return 386;
        if (va_high.is_user() || !va_high.is_canonical()) return 387;
        VirtAddr va_idx = VirtAddr::from_raw((1ULL << 39) | (2ULL << 30) | (3ULL << 21) | (4ULL << 12) | 0x567ULL);
        if (va_idx.pml4_index() != 1 || va_idx.pdpt_index() != 2 ||
            va_idx.pd_index() != 3 || va_idx.pt_index() != 4 || va_idx.page_offset() != 0x567ULL) {
            return 388;
        }

        UserVirtAddr uva{};
        if (!UserVirtAddr::try_from(0ULL, uva) || uva.is_non_null()) return 389;
        if (!UserVirtAddr::try_from(USER_SPACE_LIMIT - 1ULL, uva) || !uva.is_non_null()) return 390;
        if (UserVirtAddr::try_from(USER_SPACE_LIMIT, uva)) return 391;
        if (!UserVirtAddr::try_from_range(USER_SPACE_LIMIT - PAGE_SIZE, PAGE_SIZE, uva)) return 392;
        if (UserVirtAddr::try_from_range(USER_SPACE_LIMIT - PAGE_SIZE, PAGE_SIZE + 1ULL, uva)) return 393;
        if (UserVirtAddr::try_from_range(USER_SPACE_LIMIT - PAGE_SIZE, ~static_cast<std::size_t>(0), uva)) return 394;
        if (UserVirtAddr::try_from_range(USER_SPACE_LIMIT, 0, uva)) return 395;
        if (!UserVirtAddr::try_from_range(0, USER_SPACE_LIMIT, uva)) return 396;
        if (UserVirtAddr::try_from_range(0, USER_SPACE_LIMIT + 1ULL, uva)) return 397;

        if (is_direct_mappable_span(PhysAddr::null(), PAGE_SIZE)) return 398;
        if (is_direct_mappable_span(PhysAddr::from_raw(PAGE_SIZE), ~static_cast<std::size_t>(0))) return 399;
        if (!is_direct_mappable_span(PhysAddr::from_raw(PAGE_SIZE), PAGE_SIZE)) return 400;

        PhysFrame rt_frame{};
        void* rt_virt = test_ram->alloc_back_pages(1, rt_frame, true);
        if (!rt_virt) return 401;
        if (phys_to_virt(rt_frame) != rt_virt) return 402;
        if (virt_to_phys_direct(rt_virt) != rt_frame.addr()) return 403;
        test_ram->reset();

        // 12i. Hardware RAII guards, VT-d encapsulation, MSI descendant guard & CpuLocal TLB flag
        static_assert(sizeof(Spinlock) == 1, "Spinlock must only hold atomic_flag");
        static_assert(!__is_constructible(SpinlockGuard, const SpinlockGuard&));
        static_assert(!__is_constructible(SpinlockGuard, SpinlockGuard&&));
        static_assert(!__is_assignable(SpinlockGuard&, const SpinlockGuard&));
        static_assert(!__is_assignable(SpinlockGuard&, SpinlockGuard&&));
        {
            auto has_public_lock = []<typename S>(S*) consteval -> bool {
                return requires(S& s) { s.lock(); };
            };
            auto has_public_unlock = []<typename S>(S*) consteval -> bool {
                return requires(S& s) { s.unlock(0); };
            };
            static_assert(!has_public_lock(static_cast<Spinlock*>(nullptr)));
            static_assert(!has_public_unlock(static_cast<Spinlock*>(nullptr)));

            auto read_rflags = []() -> std::uint64_t {
                std::uint64_t rf = 0;
                __asm__ volatile("pushfq; popq %0" : "=r"(rf) :: "memory");
                return rf;
            };
            Spinlock lk;
            std::uint64_t before_if = read_rflags() & (1ULL << 9);
            {
                auto guard = lk.acquire();
                if ((read_rflags() & (1ULL << 9)) != 0) return 404;
            }
            if ((read_rflags() & (1ULL << 9)) != before_if) return 405;
        }

        // ScopeExit / ScopeRollback behavior
        {
            int exit_cnt = 0;
            int rb_cnt = 0;
            {
                auto se = make_scope_exit([&] { ++exit_cnt; });
                auto rb_run = make_scope_rollback([&] { ++rb_cnt; });
                auto rb_skip = make_scope_rollback([&] { rb_cnt += 100; });
                if (!rb_run.active() || !rb_skip.active()) return 406;
                rb_skip.dismiss();
                if (rb_skip.active()) return 407;
            }
            if (exit_cnt != 1 || rb_cnt != 1) return 408;
        }

        // UniqueIrte & UniqueDomainId move-only RAII invariants
        static_assert(sizeof(iommu::UniqueDomainId) == 2 && alignof(iommu::UniqueDomainId) == 2);
        static_assert(!__is_constructible(iommu::UniqueIrte, const iommu::UniqueIrte&));
        static_assert(__is_constructible(iommu::UniqueIrte, iommu::UniqueIrte&&));
        static_assert(!__is_constructible(iommu::UniqueDomainId, const iommu::UniqueDomainId&));
        static_assert(__is_constructible(iommu::UniqueDomainId, iommu::UniqueDomainId&&));
        {
            auto irte_has_release = []<typename R>(R*) consteval -> bool {
                return requires(R& r) { r.release(); };
            };
            static_assert(!irte_has_release(static_cast<iommu::UniqueIrte*>(nullptr)));

            iommu::UniqueIrte empty_irte;
            if (empty_irte || empty_irte.valid() || empty_irte.index() != -1) return 409;

            iommu::UniqueDomainId d1 = iommu::UniqueDomainId::from_unbound_fallback();
            if (!d1 || !d1.valid() || d1.get() != 1) return 410;
            iommu::UniqueDomainId d2 = std::move(d1);
            if (d1.valid() || d1.get() != 0 || !d2.valid() || d2.get() != 1) return 411;
            d2.reset();
            if (d2.valid() || d2.get() != 0) return 412;
        }

        // IoPageTableEntry / IoPageTable encapsulation (no external set/clear or non-const operator[])
        {
            auto can_entry_set_raw = []<typename E>(E*) consteval -> bool {
                return requires(E& e) { e.set(0ULL, 1ULL); };
            };
            auto can_entry_set_frame = []<typename E>(E*) consteval -> bool {
                return requires(E& e, PhysFrame f) { e.set(f, 1ULL); };
            };
            auto can_entry_clear = []<typename E>(E*) consteval -> bool {
                return requires(E& e) { e.clear(); };
            };
            auto can_table_nonconst_idx = []<typename T>(T*) consteval -> bool {
                return requires(T& t) { static_cast<IoPageTableEntry&>(t[0]); };
            };
            static_assert(!can_entry_set_raw(static_cast<IoPageTableEntry*>(nullptr)));
            static_assert(!can_entry_set_frame(static_cast<IoPageTableEntry*>(nullptr)));
            static_assert(!can_entry_clear(static_cast<IoPageTableEntry*>(nullptr)));
            static_assert(!can_table_nonconst_idx(static_cast<IoPageTable*>(nullptr)));
        }

        // PciDeviceEntry::configure_msi must reject CDT descendants before releasing existing binding
        {
            test_ram->reset();
            PhysFrame cfg_phys{};
            void* cfg_ptr = test_ram->alloc_back_pages(1, cfg_phys, true);
            if (!cfg_ptr) return 413;
            auto cfg_virt = reinterpret_cast<std::uintptr_t>(cfg_ptr);
            auto w16 = [&](std::uint16_t off, std::uint16_t v) {
                *reinterpret_cast<volatile std::uint16_t*>(cfg_virt + off) = v;
            };
            w16(0x06, 1U << 4);
            *reinterpret_cast<volatile std::uint8_t*>(cfg_virt + 0x34) = 0x80;
            w16(0x80, 0x0005U); // MSI Cap ID=0x05, Next=0
            w16(0x82, 0x0080U); // 64-bit capable

            PciDeviceEntry msi_dev{};
            msi_dev.config_virt = cfg_virt;
            msi_dev.msi.present = true;
            msi_dev.msi.cap_offset = 0x80;
            msi_dev.msi.is_64bit = true;

            IRQHandler msi_irq;
            msi_irq.init(121);
            CapSlot root_irq_cap = CapSlot::create<IRQHandlerData>(nullptr, CapRights::ALL, 121ULL, &msi_irq);
            if (msi_dev.configure_msi(0, &root_irq_cap) != 0) return 414;
            if (!msi_dev.irq_active[0] || msi_dev.irq_cslots[0].is_null()) return 415;
            if (msi_dev.irq_cslots[0].type() != CapType::BoundDeviceIrq || msi_dev.irq_cslots[0].get()->owner != &msi_dev) return 415;

            CapSlot desc_irq_cap = msi_dev.irq_cslots[0].slot().create_child<IRQHandlerData>(CapRights::ALL, 121ULL, &msi_irq);
            if (msi_dev.configure_msi(0, &desc_irq_cap) != SYS_ERR_INVALID) return 416;
            if (!msi_dev.irq_active[0] || msi_dev.irq_cslots[0].is_null()) return 417;

            desc_irq_cap.reset();
            msi_dev.irq_cslots[0].reset();
            root_irq_cap.reset();
            iommu::flush_iotlb_if_pending();
            test_ram->reset();
        }

        // CpuLocal::tlb_flush_pending state transition
        {
            bool saved_pending = get_cpu_local().tlb_flush_pending;
            get_cpu_local().tlb_flush_pending = false;
            mark_tlb_flush_pending();
            if (!get_cpu_local().tlb_flush_pending) return 418;
            flush_tlb_if_pending();
            if (get_cpu_local().tlb_flush_pending) return 419;
            get_cpu_local().tlb_flush_pending = saved_pending;
        }
    }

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
            if (to_retype_cap_type(static_cast<std::uint32_t>(bt)) != CapType::Null) return 440;
            CdtHeader hdr{};
            hdr.set_type(bt);
            if (hdr.is_internal_cdt_node()) return 441;
        }

        // RefPtr copy, move, self-assignment, and reset refcount symmetry
        {
            Endpoint ep{};
            if (ep.get_ref_count() != 1) return 442;
            {
                RefPtr<Endpoint> p1 = retain_embedded(&ep);
                if (ep.get_ref_count() != 2 || p1.get() != &ep) return 443;
                RefPtr<Endpoint> p2(p1);
                if (ep.get_ref_count() != 3 || p2 != p1) return 444;
                RefPtr<Endpoint>& self_ref = p2;
                p2 = self_ref;
                if (ep.get_ref_count() != 3 || p2.get() != &ep) return 445;
                p2 = static_cast<RefPtr<Endpoint>&&>(self_ref);
                if (ep.get_ref_count() != 3 || p2.get() != &ep) return 446;
                RefPtr<Endpoint> p3(std::move(p2));
                if (ep.get_ref_count() != 3 || p3.get() != &ep) return 447;
                p3.reset();
                if (ep.get_ref_count() != 2 || p3 != nullptr) return 448;
            }
            if (ep.get_ref_count() != 1) return 449;
        }

        // BoundFaultEpData hook symmetry & CapSlot::reset() idempotency
        {
            Thread fault_t(0);
            Endpoint fault_ep{};
            CapSlot send_ep_slot = CapSlot::create<SendEndpointData>(
                nullptr, CapRights::ALL, retain_embedded(&fault_ep), 0xBEEFULL, 0ULL);
            if (fault_ep.get_ref_count() != 2) return 450;

            fault_t.fault_ep_mask = DEFAULT_FAULT_EP_MASK;
            auto send_ep_ref = CapSlotRefOf<SendEndpointData>::try_from(send_ep_slot);
            if (!send_ep_ref) return 451;
            fault_t.fault_ep_cslot = SendEndpointData::create_bound_fault_ep(*send_ep_ref, &fault_t);
            if (fault_t.fault_ep_cslot.type() != CapType::BoundThreadFaultEp) return 452;
            if (fault_t.fault_ep_cslot.get()->owner != &fault_t) return 453;
            if (fault_ep.get_ref_count() != 3) return 454;

            fault_t.fault_ep_cslot.reset();
            if (!fault_t.fault_ep_cslot.is_null() || fault_t.fault_ep_mask != 0) return 455;
            if (fault_ep.get_ref_count() != 2) return 456;

            // Idempotent reset on already-null slot
            fault_t.fault_ep_cslot.reset();
            send_ep_slot.reset();
            send_ep_slot.reset();
            if (fault_ep.get_ref_count() != 1) return 457;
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
            if (!notif_src_ref) return 458;
            local_irq.irq_notif_cslot = SendNotificationData::create_bound_notif(*notif_src_ref, NotifMask{0x1ULL, 0});
            {
                IRQHandlerData src(0, &local_irq);
                IRQHandlerData copied(src);
                IRQHandlerData moved(std::move(src));
                if (copied.handler != &local_irq || moved.handler != &local_irq ||
                    copied.vector != 0 || moved.vector != 0) return 459;
            }
            if (local_irq.irq_notif_cslot.is_null() || irq_n.get_ref_count() != 4) return 460;
            local_irq.irq_notif_cslot.reset();
            notif_src.reset();
            (void)irq_n.release_ref();
        }
    }

    // -------------------------------------------------------------------------
    // Test 12: CdtNode / CdtLeaf move semantics, RAII destruction & CdtParentPtr factories
    // -------------------------------------------------------------------------
    {
        // 12a. CdtNode single move (rootless, under CdtRoot, under CdtNode)
        {
            CdtNode rootless_src = CdtNode::create_rootless(CapType::RamRoot);
            if (!rootless_src.is_ram_root() || rootless_src.parent() != nullptr) return 470;
            CdtNode rootless_dst(std::move(rootless_src));
            if (!rootless_dst.is_ram_root() || rootless_dst.parent() != nullptr) return 471;
            if (!rootless_src.is_null_node() || rootless_src.parent() != nullptr || rootless_src.first_child() != nullptr) return 472;

            CdtRoot root{};
            CdtNode n1 = root.create_child_node(CapType::RamRoot);
            if (root.first_child() != n1.cdt_link() || n1.parent() != root.cdt_header()) return 473;
            CdtNode n1_moved(std::move(n1));
            if (root.first_child() != n1_moved.cdt_link() || n1_moved.parent() != root.cdt_header()) return 474;
            if (!n1.is_null_node() || n1.parent() != nullptr || n1.first_child() != nullptr) return 475;

            CdtNode sub = n1_moved.create_child_node(CapType::RamRoot);
            CdtNode sub_moved(std::move(sub));
            if (n1_moved.first_child() != sub_moved.cdt_link() || sub_moved.parent() != n1_moved.cdt_header()) return 476;
            if (!sub.is_null_node() || sub.parent() != nullptr) return 477;
        }

        // 12b. CdtNode move with siblings (head, middle, tail under CdtRoot)
        {
            CdtRoot root{};
            // List order is LIFO: tail -> mid -> head -> nullptr
            CdtNode head = root.create_child_node(CapType::RamRoot);
            CdtNode mid  = root.create_child_node(CapType::RamRoot);
            CdtNode tail = root.create_child_node(CapType::RamRoot);
            if (root.first_child() != tail.cdt_link() || tail.next_sibling() != mid.cdt_link() || mid.next_sibling() != head.cdt_link()) return 478;

            CdtNode tail_m(std::move(tail));
            if (root.first_child() != tail_m.cdt_link() || tail_m.next_sibling() != mid.cdt_link() || tail_m.parent() != root.cdt_header()) return 479;
            if (!tail.is_null_node()) return 480;

            CdtNode mid_m(std::move(mid));
            if (tail_m.next_sibling() != mid_m.cdt_link() || mid_m.next_sibling() != head.cdt_link() || mid_m.parent() != root.cdt_header()) return 481;
            if (!mid.is_null_node()) return 482;

            CdtNode head_m(std::move(head));
            if (mid_m.next_sibling() != head_m.cdt_link() || head_m.next_sibling() != nullptr || head_m.parent() != root.cdt_header()) return 483;
            if (!head.is_null_node()) return 484;
        }

        // 12c. CdtNode move with children & revoke_children
        {
            CdtRoot root{};
            CdtNode parent = root.create_child_node(CapType::RamRoot);
            CdtNode c1 = parent.create_child_node(CapType::RamRoot);
            CdtNode c2 = parent.create_child_node(CapType::RamRoot);

            CdtNode parent_m(std::move(parent));
            if (root.first_child() != parent_m.cdt_link()) return 485;
            if (!parent.is_null_node() || parent.first_child() != nullptr || parent.parent() != nullptr) return 486;
            if (parent_m.first_child() != c2.cdt_link() || c2.next_sibling() != c1.cdt_link()) return 487;
            if (c1.parent() != parent_m.cdt_header() || c2.parent() != parent_m.cdt_header()) return 488;
            if (!c1.is_descendant_of(parent_m) || !c2.is_descendant_of(parent_m)) return 489;

            root.revoke_children();
            if (root.first_child() != nullptr) return 490;
            if (!parent_m.is_null_node() || !c1.is_null_node() || !c2.is_null_node()) return 491;
        }

        // 12d. CdtNode move assignment (live replace w/ reparent, self-move, null assign)
        {
            CdtRoot root{};
            CdtNode victim = root.create_child_node(CapType::RamRoot);
            CdtNode reparented = victim.create_child_node(CapType::RamRoot);
            CdtNode replacement = root.create_child_node(CapType::RamRoot);

            victim = std::move(replacement);
            if (!replacement.is_null_node() || !victim.is_ram_root()) return 492;
            if (reparented.parent() != root.cdt_header()) return 493;
            if (root.first_child() != victim.cdt_link() || victim.next_sibling() != reparented.cdt_link()) return 494;

            CdtNode& self = victim;
            victim = static_cast<CdtNode&&>(self);
            if (!victim.is_ram_root() || victim.parent() != root.cdt_header() || root.first_child() != victim.cdt_link()) return 495;

            CdtNode empty_src{};
            victim = std::move(empty_src);
            if (!victim.is_null_node() || victim.parent() != nullptr || root.first_child() != reparented.cdt_link()) return 496;
        }

        // 12e. CdtNode RAII destructor auto-release & reparenting
        {
            CdtRoot root{};
            CdtNode surviving_child{};
            {
                CdtNode inner = root.create_child_node(CapType::RamRoot);
                surviving_child = inner.create_child_node(CapType::RamRoot);
                if (surviving_child.parent() != inner.cdt_header()) return 497;
            }
            if (surviving_child.parent() != root.cdt_header() || root.first_child() != surviving_child.cdt_link()) return 498;
            surviving_child.reset();
            if (root.first_child() != nullptr || !surviving_child.is_null_node()) return 499;
        }

        // 12f. CdtLeaf<RefPtr<PciDeviceEntry>> move, siblings, move-assign, self-move & RAII
        {
            PciDeviceEntry dev_a{}, dev_b{};
            dev_a.add_ref(); // ref_count = 1
            dev_b.add_ref(); // ref_count = 1
            {
                CdtRoot root{};
                // aux >= 512 keeps shadow release from touching hw_from_shadow_node outside ShadowedTableBody
                auto leaf1 = root.create_child_leaf<RefPtr<PciDeviceEntry>>(
                    CapType::PtFrameShadow, 512, retain_embedded(&dev_a));
                auto leaf2 = root.create_child_leaf<RefPtr<PciDeviceEntry>>(
                    CapType::PtFrameShadow, 513, retain_embedded(&dev_b));
                if (dev_a.ref_count != 2 || dev_b.ref_count != 2) return 500;
                if (root.first_child() != leaf2.cdt_link() || leaf2.next_sibling() != leaf1.cdt_link()) return 501;

                // Single move of head (leaf2) with sibling (leaf1)
                auto leaf2_m(std::move(leaf2));
                if (!leaf2.is_null_node() || leaf2.data() != nullptr || leaf2.parent() != nullptr) return 502;
                if (root.first_child() != leaf2_m.cdt_link() || leaf2_m.next_sibling() != leaf1.cdt_link()) return 503;
                if (leaf2_m.data() != &dev_b || dev_b.ref_count != 2) return 504;

                // Self move-assignment
                auto& self_leaf = leaf2_m;
                leaf2_m = static_cast<PageTableObject::FrameShadow&&>(self_leaf);
                if (!leaf2_m.is_pt_frame_shadow() || leaf2_m.data() != &dev_b || dev_b.ref_count != 2) return 505;

                // Move-assign leaf1 (dev_a) onto leaf2_m (dev_b): releases dev_b, keeps dev_a
                leaf2_m = std::move(leaf1);
                if (dev_b.ref_count != 1 || dev_a.ref_count != 2) return 506;
                if (!leaf1.is_null_node() || leaf1.data() != nullptr) return 507;
                if (root.first_child() != leaf2_m.cdt_link() || leaf2_m.next_sibling() != nullptr) return 508;
                if (leaf2_m.data() != &dev_a || leaf2_m.pt_shadow_index() != 512) return 509;
            }
            if (dev_a.ref_count != 1 || dev_b.ref_count != 1) return 510;
        }

        // 12g. Real PageTableObject RAII destruction without explicit unmap_entry
        {
            test_ram->reset();
            RefPtr<PageTableObject> pt_ref = test_ram->retype_pagetable(1);
            if (!pt_ref) return 511;
            PageTableObject* pt = pt_ref.get();
            PciDeviceEntry bar_dev{};
            bar_dev.add_ref(); // ref_count = 1
            CapSlot bar_cap = CapSlot::create<FrameData>(
                test_ram->children_root_ptr(), CapRights::ALL,
                0xE1000000ULL, 1u, FRAME_FLAG_IS_DEVICE, retain_embedded(&bar_dev)); // ref_count = 2
            if (pt->map_frame(5, &bar_cap, 0, MapFrameFlags::WRITABLE) != 0) return 512; // ref_count = 3
            if (bar_dev.ref_count != 3 || !(*pt->hw_table())[5].isPresent() || bar_cap.cdt().first_child() == nullptr) return 513;

            pt_ref.reset(); // ~PageTableObject() -> std::destroy_at(frame_body()) -> ~CdtLeaf()
            if (bar_dev.ref_count != 2 || bar_cap.cdt().first_child() != nullptr) return 514;
            bar_cap.reset();
            if (bar_dev.ref_count != 1) return 515;
            test_ram->reset();
        }

        // 12h. CdtParentPtr delegation from CdtRoot* and CdtNode*
        {
            CdtRoot root{};
            CdtParentPtr p_root(&root);
            CdtNode child = p_root.create_child_node(CapType::RamRoot);
            if (child.parent() != root.cdt_header() || root.first_child() != child.cdt_link()) return 516;

            CdtParentPtr p_node(&child);
            auto grandchild = p_node.create_child_node(CapType::RamRoot);
            auto leaf = p_node.create_child_leaf<RefPtr<PciDeviceEntry>>(CapType::PtFrameShadow, 515, {});
            if (grandchild.parent() != child.cdt_header() || leaf.parent() != child.cdt_header()) return 517;
            if (child.first_child() != leaf.cdt_link() || leaf.next_sibling() != grandchild.cdt_link()) return 518;
            if (leaf.pt_shadow_index() != 515) return 519;
        }
    }

    // -------------------------------------------------------------------------
    // Test 14: CapSlot / CapSlotOf move, operator CapSlot() && & CapSlotRefOf (Issue 0131)
    // -------------------------------------------------------------------------
    {
        // 14a. Incomplete-type template declaration & CapSlot lacks has_right()
        struct IncompleteCapData;
        struct IncompleteDeclCheck {
            CapSlotOf<IncompleteCapData> make_slot();
            void take_ref(CapSlotRefOf<IncompleteCapData>&);
            void take_const_ref(CapSlotRefOf<const IncompleteCapData>&);
        };
        static_assert(sizeof(IncompleteDeclCheck*) == sizeof(void*));
        auto slot_can_has_right = []<typename SlotT, typename RightT>(SlotT*, RightT*) consteval -> bool {
            return requires(SlotT& s, RightT r) { s.has_right(r); };
        };
        static_assert(!slot_can_has_right(static_cast<CapSlot*>(nullptr), static_cast<ObjectRights::Memory*>(nullptr)));
        static_assert(!slot_can_has_right(static_cast<const CapSlot*>(nullptr), static_cast<ObjectRights::CNode*>(nullptr)));

        // 14b. CapSlot move constructor (rootless refcount + parent/siblings/children)
        {
            PciDeviceEntry dev{};
            dev.add_ref(); // ref_count = 1
            {
                CapSlot rootless = CapSlot::create<FrameData>(
                    nullptr, CapRights::ALL, 0xA0000ULL, 1u, FRAME_FLAG_IS_DEVICE, retain_embedded(&dev));
                if (dev.ref_count != 2) return 520;
                CapSlot moved(std::move(rootless));
                if (!rootless.is_clean_null()) return 521;
                if (moved.type() != CapType::Frame || dev.ref_count != 2) return 522;
                const auto* f = moved.as<FrameData>();
                if (!f || f->phys_base != 0xA0000ULL || f->owner_device != &dev) return 523;
            }
            if (dev.ref_count != 1) return 524;

            CdtRoot root{};
            CapSlot sib1 = CapSlot::create<FrameData>(&root, CapRights::ALL, 0xB0000ULL, 1u);
            CapSlot mid  = CapSlot::create<FrameData>(&root, CapRights::ALL, 0xB1000ULL, 1u);
            CapSlot sib2 = CapSlot::create<FrameData>(&root, CapRights::ALL, 0xB2000ULL, 1u);
            CapSlot child = mid.create_child<FrameData>(CapRights::ALL, 0xB3000ULL, 1u);

            CapSlot mid_moved(std::move(mid));
            if (!mid.is_clean_null()) return 525;
            if (root.first_child() != sib2.cdt().cdt_link() ||
                sib2.cdt().next_sibling() != mid_moved.cdt().cdt_link() ||
                mid_moved.cdt().next_sibling() != sib1.cdt().cdt_link()) return 526;
            if (child.cdt().parent() != mid_moved.cdt().cdt_header() ||
                !child.is_descendant_of(mid_moved)) return 527;

            mid_moved.revoke_children();
            if (!child.is_clean_null() || mid_moved.cdt().first_child() != nullptr) return 528;
            root.revoke_children();
            if (!sib1.is_clean_null() || !sib2.is_clean_null() || !mid_moved.is_clean_null()) return 529;
        }

        // 14c. CapSlot move assignment (overwrite w/ reparent, self-move, empty assign, cascade nullify)
        {
            PciDeviceEntry dev_old{}, dev_new{};
            dev_old.add_ref();
            dev_new.add_ref();
            {
                CdtRoot root{};
                CapSlot dst = CapSlot::create<FrameData>(
                    &root, CapRights::ALL, 0xC0000ULL, 1u, FRAME_FLAG_IS_DEVICE, retain_embedded(&dev_old));
                CapSlot child = dst.create_child<FrameData>(CapRights::ALL, 0xC1000ULL, 1u);
                CapSlot src = CapSlot::create<FrameData>(
                    &root, CapRights::ALL, 0xC2000ULL, 2u, FRAME_FLAG_IS_DEVICE, retain_embedded(&dev_new));

                dst = std::move(src);
                if (!src.is_clean_null()) return 530;
                if (dev_old.ref_count != 1 || dev_new.ref_count != 2) return 531;
                if (child.cdt().parent() != root.cdt_header()) return 532;
                const auto* f = dst.as<FrameData>();
                if (!f || f->phys_base != 0xC2000ULL || f->page_count != 2u) return 533;

                // Self move-assignment must be a safe no-op
                CapSlot& self = dst;
                dst = static_cast<CapSlot&&>(self);
                if (!dst.is_valid() || dev_new.ref_count != 2 || dst.as<FrameData>() == nullptr) return 534;

                // Assigning an empty slot releases dst cleanly
                CapSlot empty_src{};
                dst = std::move(empty_src);
                if (!dst.is_clean_null() || dev_new.ref_count != 1) return 535;
            }
            if (dev_old.ref_count != 1 || dev_new.ref_count != 1) return 536;

            // Cascade reset during move-assignment: this->reset() nullifies live `other`
            // (~PlaceholderData() -> Thread::cancel_ipc() -> wt.ipc_wait_cslot.reset())
            {
                Thread wt(0);
                Endpoint ep{};
                CapSlot recv_parent = CapSlot::create<RecvEndpointData>(
                    nullptr, CapRights::ALL, retain_embedded(&ep)); // ref = 2
                auto recv_parent_ref = CapSlotRefOf<RecvEndpointData>::try_from(recv_parent);
                if (!recv_parent_ref) return 537;
                wt.state = ThreadState::BlockedOnRecv;
                wt.blocking_ep = &ep;
                wt.ipc_wait_cslot = RecvEndpointData::create_bound_recv_waiter(*recv_parent_ref, &wt); // ref = 3
                ep.add_recv_waiter(&wt);
                CapSlot ph = CapSlot::create<PlaceholderData>(
                    &wt.recv_placeholder_root, CapRights::NONE, &wt);
                if (ep.get_ref_count() != 3 || !ep.has_recv_waiters()) return 538;

                ph = std::move(wt.ipc_wait_cslot);
                if (!ph.is_clean_null() || !wt.ipc_wait_cslot.is_clean_null()) return 539;
                if (ep.has_recv_waiters() || ep.get_ref_count() != 2) return 539;
                recv_parent.reset();
                if (ep.get_ref_count() != 1) return 540;
            }
        }

        // 14d. CapSlotOf<T> composition, move, move-assign & operator CapSlot() &&
        {
            static_assert(sizeof(SendNotifSlot) == 64 && alignof(SendNotifSlot) == 64 &&
                          __is_standard_layout(SendNotifSlot) && SendNotifSlot::verify_layout());

            Notification n{}; // ObjectHeader starts at ref_count = 1
            {
                CapSlot parent = CapSlot::create<SendNotificationData>(
                    nullptr, CapRights::ALL, retain_embedded(&n), 0x1ULL, 0ULL);
                SendNotifSlot s1 = parent.create_child_of<SendNotificationData>(
                    CapRights::ALL, retain_embedded(&n), 0x2ULL, 0ULL);
                if (&s1.slot() != reinterpret_cast<CapSlot*>(&s1)) return 540;
                if (n.get_ref_count() != 3) return 541;
                if (s1.cdt().parent() != parent.cdt().cdt_header()) return 542;

                SendNotifSlot s2(std::move(s1));
                if (!s1.is_clean_null() || !s2.is_valid() || n.get_ref_count() != 3) return 543;
                if (parent.cdt().first_child() != s2.cdt().cdt_link()) return 544;

                SendNotifSlot s3{};
                s3 = std::move(s2);
                if (!s2.is_clean_null() || s3.get() == nullptr || s3.get()->mask[0] != 0x2ULL) return 545;

                // Implicit conversion operator CapSlot() &&
                CapSlot generic = std::move(s3);
                if (!s3.is_clean_null() || generic.type() != CapType::SendNotification) return 546;
                if (generic.as<SendNotificationData>() == nullptr || n.get_ref_count() != 3) return 547;
                if (parent.cdt().first_child() != generic.cdt().cdt_link()) return 548;

                parent.revoke_children();
                if (!generic.is_clean_null() || n.get_ref_count() != 2) return 549;
            }
            if (n.get_ref_count() != 1) return 550;
        }

        // 14e. CapSlotRefOf<T>::try_from(), VSpace/PageTable match, const conversion & optional reassign
        {
            test_ram->reset();
            RefPtr<PageTableObject> pt1 = test_ram->retype_pagetable(1);
            RefPtr<PageTableObject> pt4 = test_ram->retype_pagetable(4);
            if (!pt1 || !pt4) return 551;

            constexpr CapRights pt_r = CapRights::for_pagetable(
                SlotRights::DUPLICATE | SlotRights::REVOKE,
                CommRights::GRANT,
                ObjectRights::PageTable::MAP | ObjectRights::PageTable::BIND_VSPACE);
            CapSlot pt_slot = CapSlot::create<PageTableData>(
                test_ram->children_root_ptr(), CapType::PageTable, pt_r, std::move(pt1));
            CapSlot vs_slot = CapSlot::create<PageTableData>(
                test_ram->children_root_ptr(), CapType::VSpace, pt_r, std::move(pt4));
            CapSlot empty_slot{};

            if (CapSlotRefOf<PageTableData>::try_from(static_cast<CapSlot*>(nullptr)).has_value()) return 552;
            if (CapSlotRefOf<PageTableData>::try_from(empty_slot).has_value()) return 553;
            if (CapSlotRefOf<FrameData>::try_from(pt_slot).has_value()) return 554;

            auto ref_opt = CapSlotRefOf<PageTableData>::try_from(pt_slot);
            if (!ref_opt) return 555;
            auto ref = *ref_opt;
            if (&ref.slot() != &pt_slot || &ref.data() != pt_slot.as<PageTableData>()) return 556;
            if (ref->self_pt.get() != (*ref).self_pt.get()) return 557;
            if (ref.rights() != pt_r) return 558;
            if (!ref.has_slot_right(SlotRights::DUPLICATE | SlotRights::REVOKE)) return 559;
            if (!ref.has_comm_right(CommRights::GRANT) || ref.has_comm_right(CommRights::GRANT_REPLY)) return 560;
            if (!ref.has_right(ObjectRights::PageTable::MAP) || ref.has_right(ObjectRights::PageTable::UNMAP)) return 561;

            // Implicit non-const -> const conversion and const CapSlot construction
            CapSlotRefOf<const PageTableData> cref = ref;
            if (&cref.slot() != &pt_slot || &cref.data() != &ref.data()) return 562;
            const CapSlot& const_vs = vs_slot;
            auto cvs_opt = CapSlotRefOf<const PageTableData>::try_from(const_vs);
            if (!cvs_opt || !(*cvs_opt).has_right(ObjectRights::PageTable::BIND_VSPACE)) return 563;

            // Reassignment of std::optional<CapSlotRefOf<T>> (verifies pointer members allow move-assign)
            ref_opt = CapSlotRefOf<PageTableData>::try_from(&vs_slot);
            if (!ref_opt || &(*ref_opt).slot() != &vs_slot) return 564;

            test_ram->reset();
        }

        // 14f. CapSlot::derive / derive_via / derive_unchecked & SendNotificationData::create_bound_notif
        {
            test_ram->reset();

            // 1. CapSlot::derive()
            constexpr CapRights frame_reduced = CapRights::for_frame(
                SlotRights::DUPLICATE | SlotRights::REVOKE,
                CommRights::GRANT,
                ObjectRights::Memory::READ);
            CapSlot frame_src = CapSlot::create<FrameData>(nullptr, frame_reduced, 0x2000u, 1u);
            auto frame_dup = frame_src.derive();
            if (!frame_dup || frame_dup->rights() != frame_reduced) return 565;
            if (frame_dup->cdt().parent() != frame_src.cdt().cdt_header()) return 566;

            constexpr CapRights frame_sub = CapRights::for_frame(
                SlotRights::REVOKE, CommRights::NONE, ObjectRights::Memory::READ);
            auto frame_sub_dup = frame_src.derive(frame_sub);
            if (!frame_sub_dup || frame_sub_dup->rights() != frame_sub) return 567;

            constexpr CapRights frame_escalated = CapRights::for_frame(
                SlotRights::DUPLICATE | SlotRights::REVOKE,
                CommRights::GRANT,
                ObjectRights::Memory::READ | ObjectRights::Memory::WRITE);
            if (frame_src.derive(frame_escalated).has_value()) return 568;
            if (frame_sub_dup->derive().has_value()) return 569; // lacks DUPLICATE
            if (frame_src.derive(CapRights::ALL, 0x1ULL, 0ULL).has_value()) return 570; // badge on Frame

            CapSlot null_slot{};
            if (null_slot.derive().has_value()) return 571;
            Thread dummy_t(0);
            CapSlot placeholder_slot = CapSlot::create<PlaceholderData>(nullptr, CapRights::ALL, &dummy_t);
            if (placeholder_slot.derive().has_value()) return 572;
            placeholder_slot.reset();

            // Bound* slot cannot be derived
            RefPtr<PageTableObject> pt4_ref = test_ram->retype_pagetable(4);
            if (!pt4_ref) return 573;
            CapSlot vs_src = CapSlot::create<PageTableData>(
                test_ram->children_root_ptr(), CapType::VSpace, CapRights::ALL, std::move(pt4_ref));
            auto vs_ref = CapSlotRefOf<PageTableData>::try_from(vs_src);
            if (!vs_ref) return 574;
            BoundVSpaceSlot bound_vs = PageTableData::create_bound_vspace(*vs_ref, &dummy_t);
            if (bound_vs.slot().derive().has_value()) return 575;
            if (bound_vs.slot().derive_unchecked().has_value()) return 576;

            // SendEndpoint badge minting & object rights clearing
            Endpoint ep{};
            constexpr CapRights ep_rights = CapRights::from_parts(
                SlotRights::DUPLICATE | SlotRights::REVOKE, CommRights::GRANT, 0xFFu);
            CapSlot send_ep = CapSlot::create<SendEndpointData>(
                nullptr, ep_rights, retain_embedded(&ep), 0ULL, 0ULL);
            auto badged_ep = send_ep.derive(ep_rights, 0x1234ULL, 0ULL);
            if (!badged_ep || badged_ep->rights().object != 0) return 577;
            if (const auto* sep = badged_ep->as<SendEndpointData>(); !sep || sep->badge != 0x1234ULL) return 578;
            if (send_ep.derive(ep_rights, 0x1ULL, 0x2ULL).has_value()) return 579; // badge_hi != 0
            if (badged_ep->derive(ep_rights, 0x5678ULL, 0ULL).has_value()) return 580; // re-badge denied

            // SendNotification 128-bit mask minting & object rights clearing
            Notification notif{};
            constexpr CapRights notif_rights = CapRights::from_parts(
                SlotRights::DUPLICATE | SlotRights::REVOKE, CommRights::GRANT, 0xFFu);
            CapSlot send_notif = CapSlot::create<SendNotificationData>(
                nullptr, notif_rights, retain_embedded(&notif), 0ULL, 0ULL);
            auto masked_notif = send_notif.derive(notif_rights, 0xAAULL, 0xBBULL);
            if (!masked_notif || masked_notif->rights().object != 0) return 581;
            if (const auto* sn = masked_notif->as<SendNotificationData>();
                !sn || sn->mask[0] != 0xAAULL || sn->mask[1] != 0xBBULL) {
                return 582;
            }
            if (masked_notif->derive(notif_rights, 0x1ULL, 0ULL).has_value()) return 583; // re-mask denied

            // 2. CapSlot::derive_via(receiver, ...)
            // Same kernel object: bounded by both this and receiver rights
            CapSlot frame_recv = CapSlot::create<FrameData>(nullptr, frame_sub, 0x2000u, 1u);
            if (frame_src.derive_via(frame_recv, CapRights::ALL).has_value()) return 584;
            if (frame_src.derive_via(frame_recv, frame_reduced).has_value()) return 585;
            auto frame_via_same = frame_src.derive_via(frame_recv, frame_sub);
            if (!frame_via_same || frame_via_same->rights() != frame_sub) return 586;

            // CNode receiver with INSERT: checks slot/comm subset, preserves source object rights
            RefPtr<CNode> cn_ins_ref = test_ram->retype_cnode(2);
            RefPtr<CNode> cn_noins_ref = test_ram->retype_cnode(2);
            if (!cn_ins_ref || !cn_noins_ref) return 587;
            CapSlot cn_ins = CapSlot::create<CNodeData>(
                test_ram->children_root_ptr(),
                CapRights::for_cnode(SlotRights::ALL, CommRights::ALL, ObjectRights::CNode::INSERT),
                std::move(cn_ins_ref));
            CapSlot cn_noins = CapSlot::create<CNodeData>(
                test_ram->children_root_ptr(),
                CapRights::for_cnode(SlotRights::ALL, CommRights::ALL, ObjectRights::CNode::REMOVE),
                std::move(cn_noins_ref));

            constexpr CapRights req_slot_comm_only = CapRights::for_frame(
                SlotRights::REVOKE, CommRights::NONE, ObjectRights::Memory::WRITE);
            auto frame_via_cn = frame_src.derive_via(cn_ins, req_slot_comm_only);
            if (!frame_via_cn) return 588;
            if (frame_via_cn->rights().slot != SlotRights::REVOKE ||
                frame_via_cn->rights().comm != CommRights::NONE ||
                frame_via_cn->rights().object != frame_reduced.object) {
                return 589;
            }
            if (frame_src.derive_via(cn_noins, req_slot_comm_only).has_value()) return 590;
            // Unrelated non-CNode receiver rejected
            if (frame_src.derive_via(send_ep, frame_sub).has_value()) return 591;

            // 3. CapSlot::derive_unchecked()
            auto unchecked_dup = frame_sub_dup->derive_unchecked();
            if (!unchecked_dup || unchecked_dup->rights() != frame_sub) return 592;
            if (unchecked_dup->cdt().parent() != frame_sub_dup->cdt().cdt_header()) return 593;
            if (null_slot.derive_unchecked().has_value()) return 594;
            CapSlot ph2 = CapSlot::create<PlaceholderData>(nullptr, CapRights::ALL, &dummy_t);
            if (ph2.derive_unchecked().has_value()) return 595;
            ph2.reset();

            // 4. SendNotificationData::create_bound_notif
            auto unmasked_ref = CapSlotRefOf<SendNotificationData>::try_from(send_notif);
            if (!unmasked_ref) return 596;
            SendNotifSlot bound_default = SendNotificationData::create_bound_notif(
                *unmasked_ref, NotifMask{0x11ULL, 0x22ULL});
            if (!bound_default.get() ||
                bound_default.get()->mask[0] != 0x11ULL ||
                bound_default.get()->mask[1] != 0x22ULL) {
                return 597;
            }
            if (bound_default.cdt().parent() != send_notif.cdt().cdt_header()) return 598;

            auto masked_ref = CapSlotRefOf<SendNotificationData>::try_from(*masked_notif);
            if (!masked_ref) return 599;
            SendNotifSlot bound_preserved = SendNotificationData::create_bound_notif(
                *masked_ref, NotifMask{0x99ULL, 0x88ULL});
            if (!bound_preserved.get() ||
                bound_preserved.get()->mask[0] != 0xAAULL ||
                bound_preserved.get()->mask[1] != 0xBBULL) {
                return 600;
            }

            send_notif.revoke_children();
            if (!bound_default.is_null() || !bound_preserved.is_null()) return 601;

            bound_vs.reset();
            test_ram->reset();
        }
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
            if (!send_child) return 610;
            auto send_child_ref = CapSlotRefOf<SendEndpointData>::try_from(*send_child);
            if (!send_child_ref) return 611;

            const std::uint32_t rc_before = ep.get_ref_count();

            wt.state = ThreadState::BlockedOnCall;
            wt.blocking_ep = &ep;
            wt.ipc_wait_cslot = SendEndpointData::create_bound_send_waiter(*send_child_ref, &wt);
            ep.add_send_waiter(&wt);

            if (wt.ipc_wait_cslot.type() != CapType::BoundSendWaiter) return 612;
            if (ep.get_ref_count() != rc_before + 1) return 613;

            // Delete child -> reparented to send_parent, wait continues
            send_child->reset();
            if (wt.state != ThreadState::BlockedOnCall || wt.blocking_ep != &ep ||
                !ep.has_send_waiters() || wt.ipc_wait_cslot.is_null() ||
                wt.ipc_wait_cslot.cdt().parent() != send_parent.cdt().cdt_header()) {
                return 615;
            }

            // Revoke send_parent -> cancels wait and releases waiter slot
            send_parent.revoke_children();
            if (wt.state != ThreadState::Runnable || wt.blocking_ep != nullptr ||
                ep.has_send_waiters() || !wt.ipc_wait_cslot.is_null() ||
                ep.get_ref_count() != rc_before - 1) {
                return 616;
            }

            // detach_ipc_wait_state() releases ipc_wait_cslot without leak
            auto send_parent_ref = CapSlotRefOf<SendEndpointData>::try_from(send_parent);
            if (!send_parent_ref) return 617;
            const std::uint32_t rc_detach = ep.get_ref_count();
            wt.state = ThreadState::BlockedOnCall;
            wt.blocking_ep = &ep;
            wt.ipc_wait_cslot = SendEndpointData::create_bound_send_waiter(*send_parent_ref, &wt);
            ep.add_send_waiter(&wt);
            if (ep.get_ref_count() != rc_detach + 1) return 618;
            if (!wt.detach_ipc_wait_state()) return 619;
            if (!wt.ipc_wait_cslot.is_null() || ep.has_send_waiters() || ep.get_ref_count() != rc_detach) {
                return 620;
            }
            send_parent.reset();
            if (ep.get_ref_count() != 1) return 621;
        }

        // 15b. BoundRecvWaiterData: refcount +1, revoke cancels, delete reparents, detach frees
        {
            Thread wt(0);
            Endpoint ep{};
            CapSlot recv_parent = CapSlot::create<RecvEndpointData>(
                nullptr, CapRights::ALL, retain_embedded(&ep));
            auto recv_child = recv_parent.derive();
            if (!recv_child) return 622;
            auto recv_child_ref = CapSlotRefOf<RecvEndpointData>::try_from(*recv_child);
            if (!recv_child_ref) return 623;

            const std::uint32_t rc_before = ep.get_ref_count();

            wt.state = ThreadState::BlockedOnRecv;
            wt.blocking_ep = &ep;
            wt.ipc_wait_cslot = RecvEndpointData::create_bound_recv_waiter(*recv_child_ref, &wt);
            ep.add_recv_waiter(&wt);

            if (wt.ipc_wait_cslot.type() != CapType::BoundRecvWaiter) return 624;
            if (ep.get_ref_count() != rc_before + 1) return 625;

            recv_child->reset();
            if (wt.state != ThreadState::BlockedOnRecv || wt.blocking_ep != &ep ||
                !ep.has_recv_waiters() || wt.ipc_wait_cslot.is_null() ||
                wt.ipc_wait_cslot.cdt().parent() != recv_parent.cdt().cdt_header()) {
                return 627;
            }

            recv_parent.revoke_children();
            if (wt.state != ThreadState::Runnable || wt.blocking_ep != nullptr ||
                ep.has_recv_waiters() || !wt.ipc_wait_cslot.is_null() ||
                ep.get_ref_count() != rc_before - 1) {
                return 628;
            }

            auto recv_parent_ref = CapSlotRefOf<RecvEndpointData>::try_from(recv_parent);
            if (!recv_parent_ref) return 629;
            const std::uint32_t rc_detach = ep.get_ref_count();
            wt.state = ThreadState::BlockedOnRecv;
            wt.blocking_ep = &ep;
            wt.ipc_wait_cslot = RecvEndpointData::create_bound_recv_waiter(*recv_parent_ref, &wt);
            ep.add_recv_waiter(&wt);
            if (ep.get_ref_count() != rc_detach + 1) return 630;
            if (!wt.detach_ipc_wait_state()) return 631;
            if (!wt.ipc_wait_cslot.is_null() || ep.has_recv_waiters() || ep.get_ref_count() != rc_detach) {
                return 632;
            }
            recv_parent.reset();
            if (ep.get_ref_count() != 1) return 633;
        }

        // 15c. BoundNotifWaiterData: refcount +1, revoke cancels, delete reparents, detach frees
        {
            Thread wt(0);
            Notification notif{};
            CapSlot notif_parent = CapSlot::create<RecvNotificationData>(
                nullptr, CapRights::ALL, retain_embedded(&notif));
            auto notif_child = notif_parent.derive();
            if (!notif_child) return 634;
            auto notif_child_ref = CapSlotRefOf<RecvNotificationData>::try_from(*notif_child);
            if (!notif_child_ref) return 635;

            const std::uint32_t rc_before = notif.get_ref_count();

            wt.state = ThreadState::BlockedOnNotif;
            wt.blocking_notif = &notif;
            wt.ipc_wait_cslot = RecvNotificationData::create_bound_notif_waiter(*notif_child_ref, &wt);
            notif.add_waiter(&wt);

            if (wt.ipc_wait_cslot.type() != CapType::BoundNotifWaiter) return 636;
            if (notif.get_ref_count() != rc_before + 1) return 637;

            notif_child->reset();
            if (wt.state != ThreadState::BlockedOnNotif || wt.blocking_notif != &notif ||
                !notif.has_waiters() || wt.ipc_wait_cslot.is_null() ||
                wt.ipc_wait_cslot.cdt().parent() != notif_parent.cdt().cdt_header()) {
                return 639;
            }

            notif_parent.revoke_children();
            if (wt.state != ThreadState::Runnable || wt.blocking_notif != nullptr ||
                notif.has_waiters() || !wt.ipc_wait_cslot.is_null() ||
                notif.get_ref_count() != rc_before - 1) {
                return 640;
            }

            auto notif_parent_ref = CapSlotRefOf<RecvNotificationData>::try_from(notif_parent);
            if (!notif_parent_ref) return 641;
            const std::uint32_t rc_detach = notif.get_ref_count();
            wt.state = ThreadState::BlockedOnNotif;
            wt.blocking_notif = &notif;
            wt.ipc_wait_cslot = RecvNotificationData::create_bound_notif_waiter(*notif_parent_ref, &wt);
            notif.add_waiter(&wt);
            if (notif.get_ref_count() != rc_detach + 1) return 642;
            if (!wt.detach_ipc_wait_state()) return 643;
            if (!wt.ipc_wait_cslot.is_null() || notif.has_waiters() || notif.get_ref_count() != rc_detach) {
                return 644;
            }
            notif_parent.reset();
            if (notif.get_ref_count() != 1) return 645;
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
            if (!iopt_ref) return 650;
            CapSlot iopt_cap = CapSlot::create<IOPageTableData>(
                test_ram->children_root_ptr(),
                CapRights::for_io_pagetable(SlotRights::ALL, CommRights::ALL, ObjectRights::IOPageTable::ALL),
                std::move(iopt_ref));
            CapSlot notif_cap = CapSlot::create<SendNotificationData>(
                nullptr, CapRights::ALL, retain_embedded(&fn), 0x1ULL, 0ULL);
            auto iopt_r = CapSlotRefOf<IOPageTableData>::try_from(iopt_cap);
            auto notif_r = CapSlotRefOf<SendNotificationData>::try_from(notif_cap);
            if (!iopt_r || !notif_r) return 651;

            grp.add_ref();
            grp.ioas_cslot = IOPageTableData::create_bound_ioas(*iopt_r, &grp);
            grp.fault_notif_cslot = SendNotificationData::create_bound_notif(*notif_r, NotifMask{0x1ULL, 0});
            grp.release();
            if (grp.ref_count != 0 || grp.ioas_cslot.is_null() || grp.fault_notif_cslot.is_null()) return 652;

            // Explicit unbind / revoke cleans up
            if (grp.unbind_ioas() != 0 || !grp.ioas_cslot.is_null()) return 653;
            notif_cap.revoke_children();
            if (!grp.fault_notif_cslot.is_null()) return 654;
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
            if (!irq_r) return 655;

            dev.add_ref();
            dev.irq_cslots[0] = IRQHandlerData::create_bound_device_irq(*irq_r, &dev);
            dev.release();
            if (dev.ref_count != 0 || dev.irq_cslots[0].is_null()) return 656;

            irq_cap.revoke_children();
            if (!dev.irq_cslots[0].is_null()) return 657;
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
                if (!derived) return 658;
                temp_t.ipc_send_slot = std::move(*derived);
                temp_t.ipc_has_send_cap = true;
                temp_t.ipc_send_flags = IPC_SEND_FLAG_AUTOREVOKE;
                auto grand = temp_t.ipc_send_slot.derive();
                if (!grand) return 659;
                child_n = std::move(*grand);
            }
            if (child_n.is_null() || child_n.cdt().parent() != parent_n.cdt().cdt_header()) return 660;
            child_n.reset();
            parent_n.reset();
            if (n.get_ref_count() != 1) return 661;
        }
    }

    // -------------------------------------------------------------------------
    // Test 17: SchedNode mutual Cap delegation link (Issue 0136)
    // -------------------------------------------------------------------------
    {
        // 17a. Deleting all user Caps to frozen root A does NOT release B or trigger Ready notif
        test_ram->reset();
        {
            RefPtr<SchedNode> sa_ref = test_ram->retype_sched_node();
            RefPtr<SchedNode> sb_ref = test_ram->retype_sched_node();
            RefPtr<Thread> tb_ref = test_ram->retype_tcb();
            RefPtr<Notification> nb_ref = test_ram->retype_notification();
            if (!sa_ref || !sb_ref || !tb_ref || !nb_ref) return 670;

            SchedNode* sa = sa_ref.get();
            SchedNode* sb = sb_ref.get();
            Notification* nb = nb_ref.get();
            sa->remaining_us = 10000;
            sb->remaining_us = 20000;
            tb_ref->state = ThreadState::Runnable;

            CapSlot cap_a = CapSlot::create<SchedNodeData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(sa_ref));
            CapSlot cap_b = CapSlot::create<SchedNodeData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(sb_ref));
            auto cap_b_link = cap_b.derive();
            if (!cap_b_link) return 671;
            CapSlot cap_tb = CapSlot::create<TcbData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(tb_ref));
            CapSlot cap_nb = CapSlot::create<SendNotificationData>(
                test_ram->children_root_ptr(), CapRights::ALL, nb_ref, 0x1360ULL, 0ULL);

            auto a_r = CapSlotRefOf<SchedNodeData>::try_from(cap_a);
            auto b_r = CapSlotRefOf<SchedNodeData>::try_from(cap_b);
            auto bl_r = CapSlotRefOf<SchedNodeData>::try_from(*cap_b_link);
            auto tb_r = CapSlotRefOf<TcbData>::try_from(cap_tb);
            auto nb_r = CapSlotRefOf<SendNotificationData>::try_from(cap_nb);
            if (!a_r || !b_r || !bl_r || !tb_r || !nb_r) return 671;

            sb->bound_notif_cslot = SendNotificationData::create_bound_notif(*nb_r, NotifMask{0x1360ULL, 0});
            sb->thread = cap_tb.as<TcbData>()->tcb.get();
            sb->thread->own_sched = sb;
            sb->thread->own_sched_cslot = SchedNodeData::create_bound_own_sched(*b_r, sb->thread);
            sb->tcb_cslot = TcbData::create_bound_sched_tcb(*tb_r, sb);

            sa->callee_cslot = SchedNodeData::create_bound_callee_sched(*bl_r, sa);
            sb->caller_cslot = SchedNodeData::create_bound_caller_sched(*a_r, sb);
            sa->attach_prelinked_callee(sb);
            (void)nb->poll(); // drain any pre-link signal

            // Delete A's only user Cap -> A stays alive via sb->caller_cslot; B stays in chain
            cap_a.reset();
            if (sa->get_ref_count() != 1) return 672;
            if (sb->get_state() != SchedNodeState::RUNNING || sb->get_caller() != sa ||
                sb->caller_cslot.is_null() || sa->get_callee() != sb) return 673;
            if (nb->poll().non_zero()) return 674;

            // Revoke B's link Cap -> breaks A <-> B, transitions B to WAIT_START, fires Ready notif
            cap_b_link->revoke_children();
            if (sb->get_state() != SchedNodeState::WAIT_START || sb->get_caller() != nullptr ||
                !sb->caller_cslot.is_null() || !sa->callee_cslot.is_null()) return 675;
            if (nb->poll().lo != 0x1360ULL) return 676;

            cap_nb.reset();
            cap_tb.reset();
            cap_b_link->reset();
            cap_b.reset();
            nb_ref.reset();
            test_ram->reset();
            if (test_ram->remaining_bytes() != test_ram->total_bytes()) return 677;
        }

        // 17b. Bidirectional Revoke via derived children (A_orig / B_orig) & middle-node revoke on F -> B -> C
        test_ram->reset();
        {
            for (int dir = 0; dir < 2; ++dir) {
                RefPtr<SchedNode> sa_ref = test_ram->retype_sched_node();
                RefPtr<SchedNode> sb_ref = test_ram->retype_sched_node();
                RefPtr<Thread> tb_ref = test_ram->retype_tcb();
                RefPtr<Notification> na_ref = test_ram->retype_notification();
                RefPtr<Notification> nb_ref = test_ram->retype_notification();
                if (!sa_ref || !sb_ref || !tb_ref || !na_ref || !nb_ref) return 678;

                SchedNode* sa = sa_ref.get();
                SchedNode* sb = sb_ref.get();
                Notification* na = na_ref.get();
                Notification* nb = nb_ref.get();
                sa->remaining_us = 10000;
                sb->remaining_us = 20000;
                tb_ref->state = ThreadState::Runnable;

                CapSlot cap_a_orig = CapSlot::create<SchedNodeData>(
                    test_ram->children_root_ptr(), CapRights::ALL, std::move(sa_ref));
                CapSlot cap_b_orig = CapSlot::create<SchedNodeData>(
                    test_ram->children_root_ptr(), CapRights::ALL, std::move(sb_ref));
                auto cap_a_child = cap_a_orig.derive();
                auto cap_b_child = cap_b_orig.derive();
                auto cap_b_tcb = cap_b_orig.derive();
                if (!cap_a_child || !cap_b_child || !cap_b_tcb) return 679;

                CapSlot cap_tb = CapSlot::create<TcbData>(
                    test_ram->children_root_ptr(), CapRights::ALL, std::move(tb_ref));
                CapSlot cap_na = CapSlot::create<SendNotificationData>(
                    test_ram->children_root_ptr(), CapRights::ALL, na_ref, 0x11ULL, 0ULL);
                CapSlot cap_nb = CapSlot::create<SendNotificationData>(
                    test_ram->children_root_ptr(), CapRights::ALL, nb_ref, 0x22ULL, 0ULL);

                auto ac_r = CapSlotRefOf<SchedNodeData>::try_from(*cap_a_child);
                auto bc_r = CapSlotRefOf<SchedNodeData>::try_from(*cap_b_child);
                auto bt_r = CapSlotRefOf<SchedNodeData>::try_from(*cap_b_tcb);
                auto tb_r = CapSlotRefOf<TcbData>::try_from(cap_tb);
                auto na_r = CapSlotRefOf<SendNotificationData>::try_from(cap_na);
                auto nb_r = CapSlotRefOf<SendNotificationData>::try_from(cap_nb);
                if (!ac_r || !bc_r || !bt_r || !tb_r || !na_r || !nb_r) return 680;

                sa->bound_notif_cslot = SendNotificationData::create_bound_notif(*na_r, NotifMask{0x11ULL, 0});
                sb->bound_notif_cslot = SendNotificationData::create_bound_notif(*nb_r, NotifMask{0x22ULL, 0});
                sb->thread = cap_tb.as<TcbData>()->tcb.get();
                sb->thread->own_sched = sb;
                sb->thread->own_sched_cslot = SchedNodeData::create_bound_own_sched(*bt_r, sb->thread);
                sb->tcb_cslot = TcbData::create_bound_sched_tcb(*tb_r, sb);

                sa->callee_cslot = SchedNodeData::create_bound_callee_sched(*bc_r, sa);
                sb->caller_cslot = SchedNodeData::create_bound_caller_sched(*ac_r, sb);
                sa->attach_prelinked_callee(sb);
                (void)na->poll();
                (void)nb->poll();

                if (dir == 0) {
                    cap_a_orig.revoke_children();
                } else {
                    cap_b_child->revoke_children();
                }
                if (!sa->callee_cslot.is_null() || !sb->caller_cslot.is_null()) return 681;
                if (sa->get_callee() != nullptr || sb->get_caller() != nullptr) return 682;
                if (sa->get_state() != SchedNodeState::WAIT_START || sa->is_frozen_root()) return 683;
                if (sb->get_state() != SchedNodeState::WAIT_START) return 684;
                if (na->poll().lo != 0x11ULL || nb->poll().lo != 0x22ULL) return 685;

                sa->bound_notif_cslot.reset();
                sb->bound_notif_cslot.reset();
                cap_na.reset();
                cap_nb.reset();
                cap_tb.reset();
                cap_b_tcb->reset();
                cap_b_child->reset();
                cap_a_child->reset();
                cap_b_orig.reset();
                cap_a_orig.reset();
                na_ref.reset();
                nb_ref.reset();
                test_ram->reset();
                if (test_ram->remaining_bytes() != test_ram->total_bytes()) return 686;
            }
        }

        // 17c. Same RamObject bulk reset() on 3-level frozen chain A -> B -> C (with live caps & after deleting caps)
        for (int delete_first = 0; delete_first < 2; ++delete_first) {
            test_ram->reset();
            RefPtr<SchedNode> sa_ref = test_ram->retype_sched_node();
            RefPtr<SchedNode> sb_ref = test_ram->retype_sched_node();
            RefPtr<SchedNode> sc_ref = test_ram->retype_sched_node();
            if (!sa_ref || !sb_ref || !sc_ref) return 687;

            SchedNode* sa = sa_ref.get();
            SchedNode* sb = sb_ref.get();
            SchedNode* sc = sc_ref.get();
            sa->remaining_us = 10000;
            sb->remaining_us = 20000;
            sc->remaining_us = 30000;

            CapSlot cap_a = CapSlot::create<SchedNodeData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(sa_ref));
            CapSlot cap_b = CapSlot::create<SchedNodeData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(sb_ref));
            CapSlot cap_c = CapSlot::create<SchedNodeData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(sc_ref));

            auto a_r = CapSlotRefOf<SchedNodeData>::try_from(cap_a);
            auto b_r = CapSlotRefOf<SchedNodeData>::try_from(cap_b);
            auto c_r = CapSlotRefOf<SchedNodeData>::try_from(cap_c);
            if (!a_r || !b_r || !c_r) return 688;

            sb->callee_cslot = SchedNodeData::create_bound_callee_sched(*c_r, sb);
            sc->caller_cslot = SchedNodeData::create_bound_caller_sched(*b_r, sc);
            sb->attach_prelinked_callee(sc);

            sa->callee_cslot = SchedNodeData::create_bound_callee_sched(*b_r, sa);
            sb->caller_cslot = SchedNodeData::create_bound_caller_sched(*a_r, sb);
            sa->attach_prelinked_callee(sb);

            if (delete_first) {
                cap_a.reset();
                cap_b.reset();
                cap_c.reset();
            }

            test_ram->reset();
            if (!cap_a.is_null() || !cap_b.is_null() || !cap_c.is_null()) return 689;
            if (test_ram->remaining_bytes() != test_ram->total_bytes()) return 690;
        }
    }

    // -------------------------------------------------------------------------
    // Test 18: SchedNode <-> TCB mutual Cap binding (Issue 0137)
    // -------------------------------------------------------------------------
    {
        // 18a. Deleting T's sole user Cap keeps T alive & S Ready; Revoke(S) severs both sides
        test_ram->reset();
        {
            RefPtr<SchedNode> s_ref = test_ram->retype_sched_node();
            RefPtr<Thread> t_ref = test_ram->retype_tcb();
            if (!s_ref || !t_ref) return 691;
            SchedNode* s = s_ref.get();
            Thread* t = t_ref.get();
            s->remaining_us = 10000;
            t->state = ThreadState::Runnable;

            CapSlot cap_s = CapSlot::create<SchedNodeData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(s_ref));
            CapSlot cap_t = CapSlot::create<TcbData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(t_ref));
            auto s_r = CapSlotRefOf<SchedNodeData>::try_from(cap_s);
            auto t_r = CapSlotRefOf<TcbData>::try_from(cap_t);
            if (!s_r || !t_r) return 692;

            t->own_sched_cslot = SchedNodeData::create_bound_own_sched(*s_r, t);
            s->tcb_cslot = TcbData::create_bound_sched_tcb(*t_r, s);
            t->own_sched = s;
            s->thread = t;

            if (s->tcb_cslot.type() != CapType::BoundSchedTcb || s->tcb_cslot.get()->owner != s) return 693;
            if (s->get_bound_tcb() != t || t->get_bound_own_sched() != s) return 694;

            cap_t.reset();
            if (t->get_ref_count() != 1) return 695;
            if (s->thread != t || s->dispatch_state() != SchedNodeDispatchState::Ready) return 696;

            cap_s.revoke_children();
            if (!t->own_sched_cslot.is_null() || !s->tcb_cslot.is_null()) return 697;
            if (s->thread != nullptr || s->dispatch_state() != SchedNodeDispatchState::Unready) return 698;

            cap_s.reset();
            test_ram->reset();
            if (test_ram->remaining_bytes() != test_ram->total_bytes()) return 699;
        }

        // 18b. Deleting standalone S's sole user Cap preserves bound_notif_cslot notification on T wakeup
        test_ram->reset();
        {
            RefPtr<SchedNode> s_ref = test_ram->retype_sched_node();
            RefPtr<Thread> t_ref = test_ram->retype_tcb();
            RefPtr<Notification> n_ref = test_ram->retype_notification();
            if (!s_ref || !t_ref || !n_ref) return 700;
            SchedNode* s = s_ref.get();
            Thread* t = t_ref.get();
            Notification* n = n_ref.get();
            s->remaining_us = 10000;
            t->state = ThreadState::BlockedOnNotif;

            CapSlot cap_s = CapSlot::create<SchedNodeData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(s_ref));
            CapSlot cap_t = CapSlot::create<TcbData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(t_ref));
            CapSlot cap_n = CapSlot::create<SendNotificationData>(
                test_ram->children_root_ptr(), CapRights::ALL, n_ref, 0x1370ULL, 0ULL);
            auto s_r = CapSlotRefOf<SchedNodeData>::try_from(cap_s);
            auto t_r = CapSlotRefOf<TcbData>::try_from(cap_t);
            auto n_r = CapSlotRefOf<SendNotificationData>::try_from(cap_n);
            if (!s_r || !t_r || !n_r) return 701;

            s->bound_notif_cslot = SendNotificationData::create_bound_notif(*n_r, NotifMask{0x1370ULL, 0});
            t->own_sched_cslot = SchedNodeData::create_bound_own_sched(*s_r, t);
            s->tcb_cslot = TcbData::create_bound_sched_tcb(*t_r, s);
            t->own_sched = s;
            s->thread = t;

            cap_s.reset();
            if (s->get_ref_count() != 1) return 702;

            unblock_thread(t);
            if (n->poll().lo != 0x1370ULL) return 703;

            cap_t.revoke_children();
            cap_t.reset();
            cap_n.reset();
            n_ref.reset();
            test_ram->reset();
            if (test_ram->remaining_bytes() != test_ram->total_bytes()) return 704;
        }

        // 18c. Bidirectional Revoke(S_orig / T_orig) including IPC Call Chain root C -> S1
        for (int dir = 0; dir < 2; ++dir) {
            test_ram->reset();
            RefPtr<SchedNode> s_ref = test_ram->retype_sched_node();
            RefPtr<Thread> c_ref = test_ram->retype_tcb();
            RefPtr<Thread> s1_ref = test_ram->retype_tcb();
            if (!s_ref || !c_ref || !s1_ref) return 705;
            SchedNode* s = s_ref.get();
            Thread* c = c_ref.get();
            Thread* s1 = s1_ref.get();
            s->remaining_us = 10000;
            c->state = ThreadState::BlockedOnCall;
            s1->state = ThreadState::Runnable;

            c->call_root = c;
            c->call_next = s1;
            s1->call_root = c;
            s1->call_prev = c;

            CapSlot cap_s_orig = CapSlot::create<SchedNodeData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(s_ref));
            CapSlot cap_c_orig = CapSlot::create<TcbData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(c_ref));
            CapSlot cap_s1 = CapSlot::create<TcbData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(s1_ref));
            auto cap_s_child = cap_s_orig.derive();
            auto cap_c_child = cap_c_orig.derive();
            if (!cap_s_child || !cap_c_child) return 706;
            auto sc_r = CapSlotRefOf<SchedNodeData>::try_from(*cap_s_child);
            auto cc_r = CapSlotRefOf<TcbData>::try_from(*cap_c_child);
            if (!sc_r || !cc_r) return 707;

            c->own_sched_cslot = SchedNodeData::create_bound_own_sched(*sc_r, c);
            s->tcb_cslot = TcbData::create_bound_sched_tcb(*cc_r, s);
            c->own_sched = s;
            s->thread = s1; // IPC Call Chain leaf, while s->tcb_cslot points to root C

            if (s->get_bound_tcb() != c || s->thread != s1) return 708;

            if (dir == 0) {
                cap_s_orig.revoke_children();
            } else {
                cap_c_orig.revoke_children();
            }
            if (!c->own_sched_cslot.is_null() || !s->tcb_cslot.is_null()) return 709;
            if (c->own_sched != nullptr || s->thread != nullptr) return 710;

            // Detach raw CallNode pointers before teardown
            c->call_next = nullptr;
            c->call_root = nullptr;
            s1->call_prev = nullptr;
            s1->call_root = nullptr;

            cap_c_child->reset();
            cap_s_child->reset();
            cap_s1.reset();
            cap_c_orig.reset();
            cap_s_orig.reset();
            test_ram->reset();
            if (test_ram->remaining_bytes() != test_ram->total_bytes()) return 711;
        }

        // 18d. Same RamObject bulk reset() with A->B->C delegation chain AND T_A<->A, T_B<->B, T_C<->C
        for (int delete_first = 0; delete_first < 2; ++delete_first) {
            test_ram->reset();
            RefPtr<SchedNode> sa_ref = test_ram->retype_sched_node();
            RefPtr<SchedNode> sb_ref = test_ram->retype_sched_node();
            RefPtr<SchedNode> sc_ref = test_ram->retype_sched_node();
            RefPtr<Thread> ta_ref = test_ram->retype_tcb();
            RefPtr<Thread> tb_ref = test_ram->retype_tcb();
            RefPtr<Thread> tc_ref = test_ram->retype_tcb();
            if (!sa_ref || !sb_ref || !sc_ref || !ta_ref || !tb_ref || !tc_ref) return 712;

            SchedNode* sa = sa_ref.get();
            SchedNode* sb = sb_ref.get();
            SchedNode* sc = sc_ref.get();
            Thread* ta = ta_ref.get();
            Thread* tb = tb_ref.get();
            Thread* tc = tc_ref.get();
            sa->remaining_us = 10000;
            sb->remaining_us = 20000;
            sc->remaining_us = 30000;

            CapSlot cap_a = CapSlot::create<SchedNodeData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(sa_ref));
            CapSlot cap_b = CapSlot::create<SchedNodeData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(sb_ref));
            CapSlot cap_c = CapSlot::create<SchedNodeData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(sc_ref));
            CapSlot cap_ta = CapSlot::create<TcbData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(ta_ref));
            CapSlot cap_tb = CapSlot::create<TcbData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(tb_ref));
            CapSlot cap_tc = CapSlot::create<TcbData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(tc_ref));

            auto a_r = CapSlotRefOf<SchedNodeData>::try_from(cap_a);
            auto b_r = CapSlotRefOf<SchedNodeData>::try_from(cap_b);
            auto c_r = CapSlotRefOf<SchedNodeData>::try_from(cap_c);
            auto ta_r = CapSlotRefOf<TcbData>::try_from(cap_ta);
            auto tb_r = CapSlotRefOf<TcbData>::try_from(cap_tb);
            auto tc_r = CapSlotRefOf<TcbData>::try_from(cap_tc);
            if (!a_r || !b_r || !c_r || !ta_r || !tb_r || !tc_r) return 713;

            ta->own_sched_cslot = SchedNodeData::create_bound_own_sched(*a_r, ta);
            sa->tcb_cslot = TcbData::create_bound_sched_tcb(*ta_r, sa);
            ta->own_sched = sa;
            sa->thread = ta;

            tb->own_sched_cslot = SchedNodeData::create_bound_own_sched(*b_r, tb);
            sb->tcb_cslot = TcbData::create_bound_sched_tcb(*tb_r, sb);
            tb->own_sched = sb;
            sb->thread = tb;

            tc->own_sched_cslot = SchedNodeData::create_bound_own_sched(*c_r, tc);
            sc->tcb_cslot = TcbData::create_bound_sched_tcb(*tc_r, sc);
            tc->own_sched = sc;
            sc->thread = tc;

            sb->callee_cslot = SchedNodeData::create_bound_callee_sched(*c_r, sb);
            sc->caller_cslot = SchedNodeData::create_bound_caller_sched(*b_r, sc);
            sb->attach_prelinked_callee(sc);

            sa->callee_cslot = SchedNodeData::create_bound_callee_sched(*b_r, sa);
            sb->caller_cslot = SchedNodeData::create_bound_caller_sched(*a_r, sb);
            sa->attach_prelinked_callee(sb);

            if (delete_first) {
                cap_a.reset();
                cap_b.reset();
                cap_c.reset();
                cap_ta.reset();
                cap_tb.reset();
                cap_tc.reset();
            }

            test_ram->reset();
            if (!cap_a.is_null() || !cap_b.is_null() || !cap_c.is_null() ||
                !cap_ta.is_null() || !cap_tb.is_null() || !cap_tc.is_null()) return 714;
            if (test_ram->remaining_bytes() != test_ram->total_bytes()) return 715;
        }
    }

    // Reclaim test_ram slice cleanly
    test_ram_slot.reset();
    return 0;
}

} // namespace oz
