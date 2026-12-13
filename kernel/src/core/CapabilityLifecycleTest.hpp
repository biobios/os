#pragma once

#include "core/Capability.hpp"
#include "core/PageTableObject.hpp"
#include "core/RamObject.hpp"
#include "core/VSpace.hpp"
#include "core/Endpoint.hpp"
#include "core/CapOperations.hpp"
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
        cdt_insert_child(&recv_slot, &send_slot1);
        if (ep.send_cap_count() != 1) return 95;

        Capability send_child1;
        if (!cap_copy_slot(&send_child1, &send_slot1, CapRights::ALL)) return 96;
        if (ep.send_cap_count() != 2) return 97;

        Capability send_from_replica;
        init_send_endpoint_slot(&send_from_replica, &ep, CapRights::ALL, 200);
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

    // Reclaim test_ram slice cleanly
    cdt_remove_and_reparent(&test_ram_slot);
    return 0;
}

} // namespace oz
