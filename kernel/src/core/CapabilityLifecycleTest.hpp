#pragma once

#include "core/Capability.hpp"
#include "core/PageTableObject.hpp"
#include "core/IOPageTableObject.hpp"
#include "core/RamObject.hpp"
#include "core/DeviceManager.hpp"
#include "core/VSpace.hpp"
#include "core/Endpoint.hpp"
#include "core/CapOperations.hpp"
#include "core/IRQDispatch.hpp"
#include "hardware/x86_64.hpp"
#include "utils/utils.hpp"
#include <cstdint>

namespace oz {

inline int test_capability_lifecycle_algorithms(RamObject& boot_ram) {
    // -------------------------------------------------------------------------
    // Test 1: CdtNode / Capability / ObjectHeader invariants
    // -------------------------------------------------------------------------
    static_assert(sizeof(CdtNode) == 32, "CdtNode must be exactly 32 bytes");
    static_assert(sizeof(Capability) == 64, "Capability must be exactly 64 bytes");
    static_assert(sizeof(ObjectHeader) == 16, "ObjectHeader must be exactly 16 bytes");
    static_assert(sizeof(RamObject) == 80, "RamObject must be exactly 80 bytes");
    static_assert(sizeof(PageTableObject) == 32, "PageTableObject must be exactly 32 bytes");
    static_assert(sizeof(IOPageTableObject) == 32, "IOPageTableObject must be exactly 32 bytes");
    static_assert(sizeof(IOPageTableData) == 32, "IOPageTableData must be 32 bytes");
    static_assert(sizeof(DeviceControlData) == 32, "DeviceControlData must be 32 bytes");
    static_assert(sizeof(IommuGroupData) == 32, "IommuGroupData must be 32 bytes");
    static_assert(sizeof(DeviceData) == 32, "DeviceData must be 32 bytes");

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
        if (!check_base(static_cast<Baton*>(nullptr))) return 175;
        if (!check_base(static_cast<TCB*>(nullptr))) return 176;
        if (!check_base(static_cast<IOPageTableObject*>(nullptr))) return 177;
    }

    // Verify CdtNode::flags layout (CapType in [7:0], BindingSlotKind in [15:8], pt_entry_index in [31:16])
    {
        CdtNode pt_node;
        pt_node.init_internal_node(CapType::PtShadow, 313);
        if (pt_node.type() != CapType::PtShadow || !pt_node.is_pt_shadow() || pt_node.is_ram_root()) return 180;
        if (!pt_node.is_internal_cdt_node() || pt_node.is_null_node()) return 181;
        if (pt_node.pt_shadow_index() != 313 || pt_node.first_child() != nullptr) return 182;

        CdtNode ram_node;
        ram_node.init_internal_node(CapType::RamRoot);
        if (ram_node.type() != CapType::RamRoot || !ram_node.is_ram_root() || ram_node.is_pt_shadow()) return 183;
        if (!ram_node.is_internal_cdt_node() || ram_node.is_null_node()) return 184;

        CdtNode null_node;
        if (!null_node.is_null_node() || null_node.is_internal_cdt_node()) return 185;
        if (to_retype_cap_type(static_cast<std::uint32_t>(CapType::PtShadow)) != CapType::Null) return 186;
        if (to_retype_cap_type(static_cast<std::uint32_t>(CapType::RamRoot)) != CapType::Null) return 187;
        if (to_retype_cap_type(static_cast<std::uint32_t>(CapType::IoPtShadow)) != CapType::Null) return 240;
        if (to_retype_cap_type(static_cast<std::uint32_t>(CapType::IOPageTable)) != CapType::IOPageTable) return 241;
        if (to_retype_cap_type(static_cast<std::uint32_t>(CapType::DeviceControl)) != CapType::Null) return 242;
        if (to_retype_cap_type(static_cast<std::uint32_t>(CapType::IommuGroup)) != CapType::Null) return 243;
        if (to_retype_cap_type(static_cast<std::uint32_t>(CapType::Device)) != CapType::Null) return 244;
        if (to_retype_cap_type(static_cast<std::uint32_t>(CapType::Ram)) != CapType::Null) return 247;
        if (to_retype_cap_type(static_cast<std::uint32_t>(CapType::SendEndpoint)) != CapType::Null) return 248;

        CdtNode iopt_node;
        iopt_node.init_internal_node(CapType::IoPtShadow, 511);
        if (!iopt_node.is_io_pt_shadow() || !iopt_node.is_shadow_node() || iopt_node.is_pt_shadow()) return 245;
        if (iopt_node.pt_shadow_index() != 511 || iopt_node.first_child() != nullptr) return 246;

        // cap_bind_slot guard checks: reject None and non-whitelisted types; verify [15:8] placement
        Baton dummy_baton;
        dummy_baton.add_ref();
        Capability src_baton, dst_bind, src_frame, src_cnode, src_ram, src_recv;
        init_baton_slot(&src_baton, &dummy_baton, CapRights::ALL);
        init_frame_slot(&src_frame, 0x1000, 1, CapRights::ALL);
        CNode dummy_cnode(1, nullptr);
        dummy_cnode.add_ref();
        init_cnode_slot(&src_cnode, &dummy_cnode, CapRights::ALL);
        init_ram_slot(&src_ram, &boot_ram);
        boot_ram.add_ref(); // Keep boot_ram alive when src_ram clears
        Endpoint dummy_ep;
        dummy_ep.add_ref();
        init_recv_endpoint_slot(&src_recv, &dummy_ep);

        if (cap_bind_slot(&dst_bind, &src_baton, BindingSlotKind::None, &dummy_baton)) return 188;
        if (cap_bind_slot(&dst_bind, &src_frame, BindingSlotKind::ThreadVSpace, &dummy_baton)) return 189;
        if (cap_bind_slot(&dst_bind, &src_cnode, BindingSlotKind::ThreadOwnBaton, &dummy_baton)) return 190;
        if (cap_bind_slot(&dst_bind, &src_ram, BindingSlotKind::ThreadOwnBaton, &dummy_baton)) return 191;
        if (cap_bind_slot(&dst_bind, &src_recv, BindingSlotKind::ThreadFaultEp, &dummy_baton)) return 192;
        if (!cap_bind_slot(&dst_bind, &src_baton, BindingSlotKind::ThreadOwnBaton, &dummy_baton)) return 193;
        if (!dst_bind.is_kernel_binding() || dst_bind.binding_kind() != BindingSlotKind::ThreadOwnBaton) return 194;
        if (((dst_bind.flags >> 8) & 0xFFULL) != static_cast<std::uint64_t>(BindingSlotKind::ThreadOwnBaton)) return 195;
        if (dst_bind.binding_owner() != &dummy_baton) return 196;

        cdt_remove_and_reparent(&dst_bind);
        cdt_remove_and_reparent(&src_baton);
        cdt_remove_and_reparent(&src_cnode);
        cdt_remove_and_reparent(&src_ram);
        cdt_remove_and_reparent(&src_recv);
    }

    Capability test_ram_slot;
    Capability* slice_slot = &test_ram_slot;
    // Slice 32 pages (128KB) from boot_ram for isolated lifecycle tests
    RamObject* test_ram = boot_ram.slice(32, slice_slot);
    if (!test_ram) return 1;
    if (test_ram_slot.type() != CapType::Ram) return 2;
    if (!test_ram_slot.can_duplicate()) return 3;

    // -------------------------------------------------------------------------
    // Test 2: Hierarchical CDT operations & reparenting
    // -------------------------------------------------------------------------
    Capability root_slot;
    init_frame_slot(&root_slot, 0x10000000, 4, CapRights::ALL);

    Capability childA, childB, grandA1, grandA2;
    init_frame_slot(&childA, 0x10000000, 2, CapRights::ALL);
    init_frame_slot(&childB, 0x10001000, 1, CapRights::ALL);
    init_frame_slot(&grandA1, 0x10000000, 1, CapRights::ALL);
    init_frame_slot(&grandA2, 0x10000000, 1, CapRights::ALL);

    cdt_insert_child(&root_slot, &childA);
    cdt_insert_child(&root_slot, &childB);
    cdt_insert_child(&childA, &grandA1);
    cdt_insert_child(&childA, &grandA2);

    if (root_slot.first_child() != &childB) return 10;
    if (childB.cdt_next_sibling != &childA) return 11;
    if (childA.cdt_parent != &root_slot) return 12;

    cdt_remove_and_reparent(&childA);
    if (!childA.is_null()) return 16;
    if (grandA1.cdt_parent != &root_slot || grandA2.cdt_parent != &root_slot) return 18;

    cdt_revoke_subtree(&root_slot);
    if (root_slot.first_child() != nullptr) return 21;
    if (!childB.is_null() || !grandA1.is_null() || !grandA2.is_null()) return 22;

    // -------------------------------------------------------------------------
    // Test 3: RamObject Slice, Reset, and child reparent on last cap delete
    // -------------------------------------------------------------------------
    {
        Capability sub_cap1, sub_cap2, frame_in_sub;
        RamObject* sub_ram = test_ram->slice(4, &sub_cap1);
        if (!sub_ram) return 30;
        if (!cap_copy_slot(&sub_cap2, &sub_cap1, CapRights::ALL)) return 31;

        std::uintptr_t fphys = 0;
        if (!sub_ram->alloc_back_pages(1, fphys)) return 32;
        init_frame_slot(&frame_in_sub, fphys, 1, CapRights::ALL);
        cdt_insert_child(sub_ram->children_root_ptr(), &frame_in_sub);

        // Delete original sub_cap1: sub_ram stays alive via sub_cap2
        cdt_remove_and_reparent(&sub_cap1);
        if (!sub_cap1.is_null() || sub_cap2.is_null()) return 33;
        if (sub_ram->get_ref_count() != 1) return 34;

        // Delete last sub_cap2: sub_ram's surviving children reparent to test_ram
        cdt_remove_and_reparent(&sub_cap2);
        if (!sub_cap2.is_null()) return 35;
        if (frame_in_sub.is_null()) return 36;
        if (frame_in_sub.cdt_parent != test_ram->children_root_ptr()) return 37;

        // test_ram->reset() collects frame_in_sub cleanly
        test_ram->reset();
        if (!frame_in_sub.is_null()) return 38;
        if (test_ram->front_offset() != 0 || test_ram->remaining_pages() != 32) return 39;
    }

    // -------------------------------------------------------------------------
    // Test 4: Shadow-Slot 32KB PageTableObject + Copy-Delete preservation
    // -------------------------------------------------------------------------
    {
        PageTableObject* pd = test_ram->retype_pagetable(2);
        PageTableObject* pt = test_ram->retype_pagetable(1);
        if (!pd || !pt) return 50;
        if ((pd->phys_addr() & 0xFFFULL) != 0) return 51;
        if ((pt->phys_addr() & 0xFFFULL) != 0) return 52;

        Capability pt_cap, pt_cap_copy;
        init_pagetable_object_slot(&pt_cap, pt, 1, CapRights::ALL);
        cdt_insert_child(test_ram->children_root_ptr(), &pt_cap);

        if (pd->map_child_table(10, &pt_cap) != 0) return 53;
        if (pt->get_ref_count() != 2) return 54;
        if (!(*pd->hw_table())[10].isPresent()) return 55;
        if (!pd->shadow_slots()[10].is_pt_shadow()) return 155;
        if (pd->shadow_slots()[10].pt_shadow_index() != 10) return 156;
        if (pd->shadow_slots()[10].first_child() != nullptr) return 157;

        // Copy + Delete original pt_cap: mapping in pd must survive!
        if (!cap_copy_slot(&pt_cap_copy, &pt_cap, CapRights::ALL)) return 56;
        cdt_remove_and_reparent(&pt_cap);
        if (!pt_cap.is_null() || !(*pd->hw_table())[10].isPresent()) return 57;

        // Map a multi-page frame at offset 1
        Capability f_orig, f_copy;
        std::uintptr_t fp = 0;
        if (!test_ram->alloc_back_pages(2, fp)) return 58;
        init_frame_slot(&f_orig, fp, 2, CapRights::ALL);
        cdt_insert_child(test_ram->children_root_ptr(), &f_orig);

        if (pt->map_frame(3, &f_orig, 1, 0x01) != 0) return 59;
        if (!(*pt->hw_table())[3].isPresent()) return 60;
        if ((*pt->hw_table())[3].getAddress() != fp + 4096) return 61;
        if (!pt->shadow_slots()[3].is_pt_shadow()) return 161;
        if (pt->shadow_slots()[3].pt_shadow_index() != 3) return 162;

        // Copy + Delete f_orig: frame mapping in pt must survive!
        if (!cap_copy_slot(&f_copy, &f_orig, CapRights::ALL)) return 62;
        cdt_remove_and_reparent(&f_orig);
        if (!f_orig.is_null() || !(*pt->hw_table())[3].isPresent()) return 63;

        // Revoke pt_cap_copy (Wait: pd's shadow[10] was reparented to test_ram->children_root_, not under pt_cap_copy)
        // Test explicit Unmap on pd & pt
        if (pt->unmap_entry(3) != 0) return 64;
        if ((*pt->hw_table())[3].isPresent()) return 65;

        if (pd->unmap_entry(10) != 0) return 66;
        if ((*pd->hw_table())[10].isPresent()) return 67;
        if (pt->get_ref_count() != 1) return 68;
        if (pd->shadow_slots()[10].is_pt_shadow()) return 168;

        // Destroy pd, pt, f_copy via test_ram->reset()
        Capability pd_cap;
        init_pagetable_object_slot(&pd_cap, pd, 2, CapRights::ALL);
        cdt_insert_child(test_ram->children_root_ptr(), &pd_cap);
        test_ram->reset();
        if (!pd_cap.is_null() || !pt_cap_copy.is_null() || !f_copy.is_null()) return 69;
    }

    // -------------------------------------------------------------------------
    // Test 5: Double-ended RamObject front/back allocation, boundaries & reset
    // -------------------------------------------------------------------------
    {
        Notification* n1 = test_ram->retype_notification();
        Endpoint* ep1 = test_ram->retype_endpoint();
        Baton* b1 = test_ram->retype_baton();
        CNode* cn1 = test_ram->retype_cnode(2);
        TCB* t1 = test_ram->retype_tcb();
        PageTableObject* pt1 = test_ram->retype_pagetable(1);
        if (!n1 || !ep1 || !b1 || !cn1 || !t1 || !pt1) return 70;
        if (test_ram->front_offset() == 0) return 71;

        Capability n_cap, ep_cap, b_cap, cn_cap, t_cap, pt_cap;
        init_notification_slot(&n_cap, n1, CapRights::ALL);
        init_recv_endpoint_slot(&ep_cap, ep1, CapRights::ALL);
        init_baton_slot(&b_cap, b1, CapRights::ALL);
        init_cnode_slot(&cn_cap, cn1, CapRights::ALL);
        init_tcb_slot(&t_cap, t1, CapRights::ALL);
        init_pagetable_object_slot(&pt_cap, pt1, 1, CapRights::ALL);
        cdt_insert_child(test_ram->children_root_ptr(), &n_cap);
        cdt_insert_child(test_ram->children_root_ptr(), &ep_cap);
        cdt_insert_child(test_ram->children_root_ptr(), &b_cap);
        cdt_insert_child(test_ram->children_root_ptr(), &cn_cap);
        cdt_insert_child(test_ram->children_root_ptr(), &t_cap);
        cdt_insert_child(test_ram->children_root_ptr(), &pt_cap);

        std::uintptr_t fp = 0;
        if (!test_ram->alloc_back_pages(1, fp)) return 72;
        Capability fr_cap;
        init_frame_slot(&fr_cap, fp, 1, CapRights::ALL);
        cdt_insert_child(test_ram->children_root_ptr(), &fr_cap);
        // front_offset_ < 4096 (1 page), back used 5 (PT) + 1 (Frame) = 6 pages -> remaining = 25 pages
        if (test_ram->remaining_pages() != 25) return 73;

        test_ram->reset();
        if (!n_cap.is_null() || !ep_cap.is_null() || !b_cap.is_null() ||
            !cn_cap.is_null() || !t_cap.is_null() || !pt_cap.is_null() || !fr_cap.is_null()) return 74;
        if (test_ram->front_offset() != 0 || test_ram->remaining_pages() != 32) return 75;

        // Overflow & 1-page Slice(0) non-pollution boundary checks
        std::uintptr_t dummy_phys = 0;
        if (test_ram->alloc_back_pages(1ULL << 52, dummy_phys) != nullptr) return 76;
        Capability dummy_slot;
        if (test_ram->slice(1ULL << 52, &dummy_slot) != nullptr) return 77;
        if (test_ram->front_offset() != 0 || test_ram->remaining_pages() != 32) return 78;

        Capability one_page_cap;
        RamObject* one_page = test_ram->slice(1, &one_page_cap);
        if (!one_page) return 79;
        if (one_page->slice(0, &dummy_slot) != nullptr) return 80;
        if (one_page->front_offset() != 0 || one_page->remaining_pages() != 1) return 81;
        if (!one_page->alloc_back_pages(1, dummy_phys)) return 82;

        test_ram->reset();
        if (!one_page_cap.is_null() || test_ram->front_offset() != 0 || test_ram->remaining_pages() != 32) return 83;
    }

    // -------------------------------------------------------------------------
    // Test 6: RecvEndpoint / SendEndpoint CDT hierarchy & partial revoke
    // -------------------------------------------------------------------------
    {
        Endpoint ep;
        ep.add_ref(); // Protect stack object from destroy()
        Capability recv_slot;
        init_recv_endpoint_slot(&recv_slot, &ep);
        cdt_insert_child(&root_slot, &recv_slot);

        if (ep.recv_cap_count() != 1) return 91;
        if (ep.send_cap_count() != 0) return 92;

        Capability recv_replica;
        if (!cap_copy_slot(&recv_replica, &recv_slot, CapRights::ALL)) return 93;
        if (ep.recv_cap_count() != 2) return 94;

        Capability send_slot1;
        init_send_endpoint_slot(&send_slot1, &ep, CapRights::ALL, 100);
        ep.add_ref();
        cdt_insert_child(&recv_slot, &send_slot1);
        if (ep.send_cap_count() != 1) return 95;

        Capability send_child1;
        if (!cap_copy_slot(&send_child1, &send_slot1, CapRights::ALL)) return 96;
        if (ep.send_cap_count() != 2) return 97;

        Capability send_from_replica;
        init_send_endpoint_slot(&send_from_replica, &ep, CapRights::ALL, 200);
        ep.add_ref();
        cdt_insert_child(&recv_replica, &send_from_replica);
        if (ep.send_cap_count() != 3) return 98;

        cdt_revoke_subtree(&recv_replica);
        if (!send_from_replica.is_null() || recv_replica.is_null()) return 104;
        if (ep.send_cap_count() != 2 || ep.recv_cap_count() != 2) return 108;

        cdt_revoke_subtree(&send_slot1);
        if (!send_child1.is_null() || send_slot1.is_null()) return 110;
        if (ep.send_cap_count() != 1) return 112;

        cdt_revoke_subtree(&recv_slot);
        if (!send_slot1.is_null() || !recv_replica.is_null()) return 114;
        if (ep.send_cap_count() != 0 || ep.recv_cap_count() != 1) return 116;

        cdt_remove_and_reparent(&recv_slot);
        if (!recv_slot.is_null() || ep.recv_cap_count() != 0) return 118;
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
            sentinel_ep.add_ref();
            Capability head_slot;

            CNode* prev = test_ram->retype_cnode(1);
            if (!prev) return 200;
            init_cnode_slot(&head_slot, prev, CapRights::ALL);
            cdt_insert_child(test_ram->children_root_ptr(), &head_slot);

            for (std::size_t i = 1; i < kChainDepth; ++i) {
                CNode* next = test_ram->retype_cnode(1);
                if (!next) return 201;
                init_cnode_slot(prev->getSlot(0), next, CapRights::ALL);
                prev = next;
            }
            init_recv_endpoint_slot(prev->getSlot(0), &sentinel_ep, CapRights::ALL);
            if (sentinel_ep.recv_cap_count() != 1) return 202;

            cdt_remove_and_reparent(&head_slot);
            if (!head_slot.is_null() || sentinel_ep.recv_cap_count() != 0) return 203;
        }

        // 7b. 300-deep serial CNode chain single Revoke
        test_ram->reset();
        {
            Endpoint sentinel_ep;
            sentinel_ep.add_ref();
            Capability revoke_root_slot, head_slot;
            init_frame_slot(&revoke_root_slot, 0x20000000, 1, CapRights::ALL);

            CNode* prev = test_ram->retype_cnode(1);
            if (!prev) return 210;
            init_cnode_slot(&head_slot, prev, CapRights::ALL);
            cdt_insert_child(&revoke_root_slot, &head_slot);

            for (std::size_t i = 1; i < kChainDepth; ++i) {
                CNode* next = test_ram->retype_cnode(1);
                if (!next) return 211;
                init_cnode_slot(prev->getSlot(0), next, CapRights::ALL);
                prev = next;
            }
            init_recv_endpoint_slot(prev->getSlot(0), &sentinel_ep, CapRights::ALL);
            if (sentinel_ep.recv_cap_count() != 1) return 212;

            cdt_revoke_subtree(&revoke_root_slot);
            if (revoke_root_slot.is_null() || revoke_root_slot.first_child() != nullptr) return 213;
            if (!head_slot.is_null() || sentinel_ep.recv_cap_count() != 0) return 214;
        }

        // 7c. 300-deep CDT derivation chain inside a 512-slot CNode
        test_ram->reset();
        {
            CNode* flat_cn = test_ram->retype_cnode(9); // 512 slots
            if (!flat_cn) return 220;
            init_frame_slot(flat_cn->getSlot(0), 0x30000000, 1, CapRights::ALL);
            for (std::size_t i = 1; i < kChainDepth; ++i) {
                if (!cap_copy_slot(flat_cn->getSlot(i), flat_cn->getSlot(i - 1), CapRights::ALL)) return 221;
            }
            cdt_revoke_subtree(flat_cn->getSlot(0));
            if (flat_cn->getSlot(0)->is_null() || flat_cn->getSlot(0)->first_child() != nullptr) return 222;
            for (std::size_t i = 1; i < kChainDepth; ++i) {
                if (!flat_cn->getSlot(i)->is_null()) return 223;
            }
            cdt_remove_and_reparent(flat_cn->getSlot(0));
            flat_cn->release();
        }
    }

    // -------------------------------------------------------------------------
    // Test 8: Re-entrant root self-deletion during Revoke & RamObject::reset() cascade
    // -------------------------------------------------------------------------
    {
        test_ram->reset();
        CNode* holder_cn = test_ram->retype_cnode(2);
        if (!holder_cn) return 230;

        Capability* root_in_holder = holder_cn->getSlot(0);
        init_frame_slot(root_in_holder, 0x40000000, 1, CapRights::ALL);

        Endpoint sentinel_ep;
        sentinel_ep.add_ref();
        init_recv_endpoint_slot(holder_cn->getSlot(1), &sentinel_ep, CapRights::ALL);

        Capability child_holder_cap;
        init_cnode_slot(&child_holder_cap, holder_cn, CapRights::ALL);
        cdt_insert_child(root_in_holder, &child_holder_cap);

        cdt_revoke_subtree(root_in_holder);
        if (!child_holder_cap.is_null()) return 231;
        if (!root_in_holder->is_null() || !holder_cn->getSlot(1)->is_null()) return 232;
        if (sentinel_ep.recv_cap_count() != 0) return 233;

        // RamObject::reset() cascade reclamation of 64-deep CNode chain
        test_ram->reset();
        Capability sub_cap;
        RamObject* sub_ram = test_ram->slice(16, &sub_cap);
        if (!sub_ram) return 234;

        Endpoint sentinel_ep2;
        sentinel_ep2.add_ref();
        Capability sub_head_slot;
        CNode* prev = sub_ram->retype_cnode(1);
        if (!prev) return 235;
        init_cnode_slot(&sub_head_slot, prev, CapRights::ALL);
        cdt_insert_child(sub_ram->children_root_ptr(), &sub_head_slot);
        for (std::size_t i = 1; i < 64; ++i) {
            CNode* next = sub_ram->retype_cnode(1);
            if (!next) return 236;
            init_cnode_slot(prev->getSlot(0), next, CapRights::ALL);
            prev = next;
        }
        init_recv_endpoint_slot(prev->getSlot(0), &sentinel_ep2, CapRights::ALL);
        if (sentinel_ep2.recv_cap_count() != 1) return 237;

        sub_ram->reset();
        if (!sub_head_slot.is_null() || sentinel_ep2.recv_cap_count() != 0) return 238;
        if (sub_ram->front_offset() != 0 || sub_ram->remaining_pages() != 16) return 239;

        cdt_remove_and_reparent(&sub_cap);
    }

    // -------------------------------------------------------------------------
    // Test 9: IOPageTableObject + IoPtShadow CDT lifecycle & cap_bind_slot
    // -------------------------------------------------------------------------
    {
        test_ram->reset();
        Capability iopt_root_slot, iopt_l1_slot, dma_frame_slot, bind_iopt_slot;
        IOPageTableObject* iopt_root = test_ram->retype_io_pagetable(2);
        IOPageTableObject* iopt_l1   = test_ram->retype_io_pagetable(1);
        std::uintptr_t dma_phys = 0;
        if (!iopt_root || !iopt_l1 || !test_ram->alloc_back_pages(1, dma_phys, true)) return 250;

        init_io_pagetable_slot(&iopt_root_slot, iopt_root, 2);
        init_io_pagetable_slot(&iopt_l1_slot, iopt_l1, 1);
        init_frame_slot(&dma_frame_slot, dma_phys, 1, CapRights::ALL);
        cdt_insert_child(test_ram->children_root_ptr(), &iopt_root_slot);
        cdt_insert_child(test_ram->children_root_ptr(), &iopt_l1_slot);
        cdt_insert_child(test_ram->children_root_ptr(), &dma_frame_slot);

        if (iopt_root->map_child_table(511, &iopt_l1_slot) != 0) return 251;
        if (iopt_l1->map_frame(511, &dma_frame_slot, 0, IoMapFrameFlags::WRITE) != 0) return 252;
        if (!(*iopt_root->hw_table())[511].isPresent()) return 253;
        if (!(*iopt_l1->hw_table())[511].isPresent()) return 254;
        if (!cap_bind_slot(&bind_iopt_slot, &iopt_root_slot, BindingSlotKind::IommuGroupIoas, iopt_root)) return 255;

        cdt_revoke_subtree(&dma_frame_slot);
        if ((*iopt_l1->hw_table())[511].isPresent()) return 256;
        cdt_remove_and_reparent(&dma_frame_slot);

        cdt_remove_and_reparent(&bind_iopt_slot);
        cdt_revoke_subtree(&iopt_l1_slot);
        if ((*iopt_root->hw_table())[511].isPresent()) return 257;
        cdt_remove_and_reparent(&iopt_l1_slot);

        cdt_remove_and_reparent(&iopt_root_slot);
        test_ram->reset();
    }

    // -------------------------------------------------------------------------
    // Test 10: IDT/TSS IST vectors, irq::registerHandler checks, isPowerOf2, Cptr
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
        if (oz::irq::registerHandler(250, nullptr)) return 268;
        if (!oz::irq::registerHandler(250, &dummy1)) return 269;
        if (oz::irq::registerHandler(250, &dummy2)) return 270;
        if (oz::irq::getHandler(250) != &dummy1) return 271;
        if (!oz::irq::unregisterHandler(250, &dummy1)) return 272;
        if (oz::irq::getHandler(250) != nullptr) return 273;

        if (oz::utils::isPowerOf2(0) || !oz::utils::isPowerOf2(1) || !oz::utils::isPowerOf2(2) ||
            oz::utils::isPowerOf2(3) || !oz::utils::isPowerOf2(4) ||
            !oz::utils::isPowerOf2(1ULL << 63) || oz::utils::isPowerOf2(~0ULL)) {
            return 274;
        }

        std::uint64_t enc = encode_root_slot(5, 12);
        if (enc == CPTR_NULL || encode_root_slot(5, 64) != CPTR_NULL) return 275;
        if (to_root_cptr(5, 0) != CPTR_NULL || to_root_cptr(5, 63) != CPTR_NULL) return 276;
        if (to_root_cptr(5, 12) != enc || to_root_cptr(enc, 12) != enc) return 277;
    }

    // Reclaim test_ram slice cleanly
    cdt_remove_and_reparent(&test_ram_slot);
    return 0;
}

} // namespace oz
