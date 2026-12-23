#include "ktest_helpers.hpp"

namespace oz::ktest {
namespace {


// =============================================================================
// 6. Hierarchical PageTable & VSpace Integration Tests
// =============================================================================
static void run_hierarchical_pagetable_tests() {
    oz::sys_debug_print("\n\r--- 6. Hierarchical PageTable & VSpace Integration Tests ---\n\r");

    // 1. Separated RAM regions: allocating PageTable in ram_B leaves ram_A with zero waste
    {
        std::uint32_t ut_A = oz::sys_ram_slice(oz::CAP_RAM, 16);
        std::uint32_t ut_B = oz::sys_ram_slice(oz::CAP_RAM, 16);

        bool setup_ok = (ut_A != oz::INVALID_CAP_ID && ut_B != oz::INVALID_CAP_ID);

        // Allocate 16 frames from ut_A with zero padding waste
        std::uint32_t frames[16] = {};
        bool all_frames_ok = true;
        for (int i = 0; i < 16; ++i) {
            frames[i] = oz::sys_frame_alloc(ut_A, 1);
            if (frames[i] == oz::INVALID_CAP_ID) {
                all_frames_ok = false;
                break;
            }
            // In between, create a 20 KiB + Front header shadow-slot PageTableObject from ut_B
            if (i == 4) {
                std::uint32_t pt = oz::sys_pagetable_alloc(ut_B, 1);
                if (pt == oz::INVALID_CAP_ID) all_frames_ok = false;
                oz::sys_cap_delete(pt);
            }
        }

        // ut_A should now be completely full (allocating one more must fail)
        std::uint32_t extra = oz::sys_frame_alloc(ut_A, 1);
        bool full_ok = (extra == oz::INVALID_CAP_ID);

        for (int i = 0; i < 16; ++i) {
            if (frames[i] != oz::INVALID_CAP_ID) oz::sys_cap_delete(frames[i]);
        }
        oz::sys_cap_delete(ut_A);
        oz::sys_cap_delete(ut_B);

        TEST_REPORT("KTEST", "Zero padding waste with separated frame/kernel RAMs", setup_ok && all_frames_ok && full_ok);
    }

    // 2. Direct RamOp::Retype (Notification, RecvEndpoint, SchedNode, TCB, CNode) & RamOp::Reset
    {
        std::uint32_t arena = oz::sys_ram_slice(oz::CAP_RAM, 2);
        bool arena_ok = (arena != oz::INVALID_CAP_ID);
        std::uint32_t notifs[8] = {};
        for (int i = 0; i < 8 && arena_ok; ++i) {
            notifs[i] = oz::sys_notification_create(arena);
            if (notifs[i] == oz::INVALID_CAP_ID) arena_ok = false;
        }
        std::uint32_t ep_recv = arena_ok ? oz::sys_retype_recv_endpoint(arena) : oz::INVALID_CAP_ID;
        std::uint32_t bat = arena_ok ? oz::sys_sched_node_create(arena) : oz::INVALID_CAP_ID;
        std::uint32_t tcb = arena_ok ? oz::sys_tcb_create(arena) : oz::INVALID_CAP_ID;
        std::uint32_t cn  = arena_ok ? oz::sys_cnode_create(arena, 2) : oz::INVALID_CAP_ID;
        std::uint32_t fr  = arena_ok ? oz::sys_frame_alloc(arena, 1) : oz::INVALID_CAP_ID;
        bool allocs_ok = (arena_ok && ep_recv != oz::INVALID_CAP_ID && bat != oz::INVALID_CAP_ID &&
                          tcb != oz::INVALID_CAP_ID && cn != oz::INVALID_CAP_ID && fr != oz::INVALID_CAP_ID);

        int reset_res = arena_ok ? oz::sys_ram_reset(arena) : -1;
        bool rev_ok = (reset_res == 0 && ktest_notif_signal(notifs[0], 1) != 0);
        std::uint64_t tot_b = 0, rem_b = 0, rem_p = 0;
        bool info_ok = (arena_ok && oz::sys_ram_get_info(arena, &tot_b, &rem_b, &rem_p) == 0 &&
                        tot_b == 2uz * 4096 && rem_b == 2uz * 4096 && rem_p == 2);
        std::uint32_t after_reset_tcb = arena_ok ? oz::sys_tcb_create(arena) : oz::INVALID_CAP_ID;
        bool reuse_ok = (after_reset_tcb != oz::INVALID_CAP_ID);
        if (after_reset_tcb != oz::INVALID_CAP_ID) oz::sys_cap_delete(after_reset_tcb);
        if (arena != oz::INVALID_CAP_ID) oz::sys_cap_delete(arena);

        TEST_REPORT("KTEST", "Double-ended RamObject direct Retype (2-page arena) & Reset",
                    allocs_ok && rev_ok && info_ok && reuse_ok);
    }

    // 3. test_shared_pagetable_mapping
    {
        std::uint32_t pt_shared = oz::sys_pagetable_alloc(oz::CAP_RAM, 1);

        std::uint32_t data_frame = oz::sys_frame_alloc(oz::CAP_RAM, 1);
        oz::sys_pagetable_map_frame(pt_shared, 0, data_frame, 0x03);

        // Mint MAP-only copy (allows MapTable/MapFrame, drops UNMAP/BIND_VSPACE)
        std::uint32_t pt_map_only = oz::sys_cap_mint(pt_shared,
            oz::CapRights::for_pagetable(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::PageTable::MAP).raw());
        // Mint UNMAP-only copy (lacks PageTable::MAP)
        std::uint32_t pt_no_map = oz::sys_cap_mint(pt_shared,
            oz::CapRights::for_pagetable(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::PageTable::UNMAP).raw());

        constexpr std::uint64_t VA_RW = 0x380000000000ULL;
        constexpr std::uint64_t VA_RO = 0x380000200000ULL; // 2MB offset (same Level 2 PD)
        constexpr std::uint64_t VA_NO = 0x380000400000ULL;

        int map_rw = oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, pt_shared, VA_RW, 0x01, 4096);
        int map_ro = oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, pt_map_only, VA_RO, 0x00, 4096);
        int map_nomap_child = oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, pt_no_map, VA_NO, 0x00, 4096);

        bool map_both_ok = (map_rw == 0 && map_ro == 0 && map_nomap_child == oz::SYS_ERR_PERM);

        // Write via VA_RW, read via VA_RO (shared PT)
        *reinterpret_cast<volatile std::uint32_t*>(VA_RW) = 0xBEEFCAFE;
        std::uint32_t read_back = *reinterpret_cast<volatile std::uint32_t*>(VA_RO);
        bool shared_data_ok = (read_back == 0xBEEFCAFE);

        // Attempting to map frame through pt_no_map must fail due to missing PageTable::MAP right
        std::uint32_t extra_frame = oz::sys_frame_alloc(oz::CAP_RAM, 1);
        int ro_map_attempt = oz::sys_pagetable_map_frame(pt_no_map, 1, extra_frame, 0x01);
        bool ro_enforced = (ro_map_attempt == oz::SYS_ERR_PERM);

        oz::sys_cap_revoke(pt_no_map);
        oz::sys_cap_revoke(pt_map_only);
        oz::sys_cap_revoke(pt_shared);

        oz::sys_cap_delete(pt_shared);
        oz::sys_cap_delete(pt_map_only);
        oz::sys_cap_delete(pt_no_map);
        oz::sys_cap_delete(data_frame);
        oz::sys_cap_delete(extra_frame);

        TEST_REPORT("KTEST", "Shared PageTable mapping & cross-hierarchy privilege protection",
                    map_both_ok && shared_data_ok && ro_enforced);
    }

    // 4. test_hierarchical_pt_lifecycle_and_unlimited_vspace
    {
        // 4.1 Single-slot unmap and remap
        std::uint32_t f = oz::sys_frame_alloc(oz::CAP_RAM, 1);
        constexpr std::uint64_t VA1 = 0x390000000000ULL;
        constexpr std::uint64_t VA2 = 0x390000001000ULL;

        int m1 = oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, f, VA1, 0x01, 4096);
        int u1 = oz::sys_vspace_unmap(oz::CAP_SELF_VSPACE, VA1);
        int m2 = oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, f, VA2, 0x01, 4096);
        int u2 = oz::sys_vspace_unmap(oz::CAP_SELF_VSPACE, VA2);
        oz::sys_cap_delete(f);
        bool remap_ok = (m1 == 0 && u1 == 0 && m2 == 0 && u2 == 0);

        // 4.2 Pattern 1: Delete PageTable unmaps shadow slot and releases frame cleanly
        std::uint32_t f_pt = oz::sys_frame_alloc(oz::CAP_RAM, 1);
        std::uint32_t pt1 = oz::sys_pagetable_alloc(oz::CAP_RAM, 1);
        int m_fpt = oz::sys_pagetable_map_frame(pt1, 0, f_pt, 0x03);
        oz::sys_cap_delete(pt1); // Destructor sweeps shadow slots cleanly
        int m_bk1 = oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, f_pt, 0x390000002000ULL, 0x01, 4096);
        *reinterpret_cast<volatile std::uint32_t*>(0x390000002000ULL) = 0x12345678;
        bool p1_ok = (m_fpt == 0 && m_bk1 == 0 && *reinterpret_cast<volatile std::uint32_t*>(0x390000002000ULL) == 0x12345678);
        oz::sys_vspace_unmap(oz::CAP_SELF_VSPACE, 0x390000002000ULL);
        oz::sys_cap_delete(f_pt);

        // 4.3 Pattern 2: Revoke PT unmaps shadow link from PD, and PT remains remappable elsewhere
        std::uint32_t pt2 = oz::sys_pagetable_alloc(oz::CAP_RAM, 1);
        std::uint32_t pt2_copy = oz::sys_cap_mint(pt2, static_cast<std::uint32_t>(oz::CapRights::ALL));
        int m_pt2 = oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, pt2_copy, 0x390000200000ULL, 0x01, 4096);
        oz::sys_cap_revoke(pt2); // Unmaps pt2_copy's shadow link from PD and revokes pt2_copy
        int m_pt2_again = oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, pt2, 0x390000400000ULL, 0x01, 4096);
        oz::sys_cap_revoke(pt2);
        bool p2_ok = (m_pt2 == 0 && m_pt2_again == 0);
        oz::sys_cap_delete(pt2_copy);
        oz::sys_cap_delete(pt2);

        // 4.4 Unlimited VSpace allocation (> 256 instances) using reusable RAM slice
        std::uint32_t ram_vs = oz::sys_ram_slice(oz::CAP_RAM, 64);
        bool unlimited_ok = (ram_vs != oz::INVALID_CAP_ID);
        for (int i = 0; i < 270 && unlimited_ok; ++i) {
            if ((i % 6) == 0 && i > 0) {
                oz::sys_ram_reset(ram_vs);
            }
            std::uint32_t vs = oz::sys_vspace_create(ram_vs);
            if (vs == oz::INVALID_CAP_ID) {
                unlimited_ok = false;
                break;
            }
            oz::sys_cap_delete(vs);
        }
        if (ram_vs != oz::INVALID_CAP_ID) oz::sys_cap_delete(ram_vs);

        TEST_REPORT("KTEST", "Hierarchical PageTable lifecycle & unlimited VSpace table",
                    remap_ok && p1_ok && p2_ok && unlimited_ok);
    }

    // 5. test_integer_truncation_rejection_and_none_rights
    {
        // 5.1 Integer truncation test on sys_pagetable_map_frame
        std::uint32_t pt = oz::sys_pagetable_alloc(oz::CAP_RAM, 1);
        std::uint32_t f = oz::sys_frame_alloc(oz::CAP_RAM, 1);

        // index = 65536 (0x10000), 512: must be rejected with -1
        int res_trunc1 = oz::sys_pagetable_map_frame(pt, 65536, f, 0x01);
        int res_trunc2 = oz::sys_pagetable_map_frame(pt, 512, f, 0x01);
        bool trunc_map_frame_rejected = (res_trunc1 == -1 && res_trunc2 == -1);

        // Valid map at 0 works
        int res_valid = oz::sys_pagetable_map_frame(pt, 0, f, 0x01);
        bool valid_map_ok = (res_valid == 0);

        // 5.2 Integer truncation test on sys_pagetable_map
        std::uint32_t pd = oz::sys_pagetable_alloc(oz::CAP_RAM, 2);
        int res_trunc_pd = oz::sys_pagetable_map(pd, 65536, pt);
        int res_trunc_pd512 = oz::sys_pagetable_map(pd, 512, pt);
        bool trunc_map_pd_rejected = (res_trunc_pd == -1 && res_trunc_pd512 == -1);

        // 5.3 CapRights::NONE mint rights check
        std::uint32_t f_none = oz::sys_cap_mint(f, static_cast<std::uint32_t>(oz::CapRights::NONE));
        oz::CapInfo info_none{};
        int id_res = oz::sys_cap_identify(f_none, &info_none);
        bool none_rights_ok = (id_res == 0 && info_none.rights == 0);

        // Attempting to map f_none (which lacks READ right) must fail
        int map_none_attempt = oz::sys_pagetable_map_frame(pt, 1, f_none, 0x01);
        bool none_rejected = (map_none_attempt != 0);

        oz::sys_pt_unmap(pt, 0);
        oz::sys_cap_delete(f_none);
        oz::sys_cap_delete(f);
        oz::sys_cap_delete(pt);
        oz::sys_cap_delete(pd);

        TEST_REPORT("KTEST", "Truncation guard on 64-bit index & CapRights::NONE enforcement",
                    trunc_map_frame_rejected && valid_map_ok && trunc_map_pd_rejected && none_rights_ok && none_rejected);
    }
}

REGISTER_TEST_SUITE("vm_pt/hierarchical_pagetable", run_hierarchical_pagetable_tests);


// =============================================================================
// 22. RAM, Multi-Page Frame & Shadow PageTable Tests (Milestone 7)
// =============================================================================
static void run_ram_slab_shadow_pt_tests() {
    oz::sys_debug_print("\n\r--- 22. RAM / SubFrame / Shadow PT Tests ---\n\r");

    // 1. Frame::DeriveSubFrame & multi-page page_offset mapping
    {
        std::uint32_t parent_fr = oz::sys_frame_alloc(oz::CAP_RAM, 4);
        bool alloc_ok = (parent_fr != oz::INVALID_CAP_ID && oz::sys_frame_size(parent_fr) == 4uz * 4096);

        std::uint32_t ro_rights = static_cast<std::uint32_t>(
            oz::CapRights::for_frame(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::Memory::READ).raw());
        std::uint32_t sub_fr = alloc_ok ? oz::sys_frame_derive_subframe(parent_fr, 1, 2, ro_rights) : oz::INVALID_CAP_ID;
        bool sub_ok = (sub_fr != oz::INVALID_CAP_ID && oz::sys_frame_size(sub_fr) == 2uz * 4096);

        // Out-of-bounds DeriveSubFrame must fail
        std::uint32_t oob_fr = alloc_ok ? oz::sys_frame_derive_subframe(parent_fr, 3, 2, ro_rights) : oz::INVALID_CAP_ID;
        bool oob_rejected = (oob_fr == oz::INVALID_CAP_ID);
        if (oob_fr != oz::INVALID_CAP_ID) oz::sys_cap_delete(oob_fr);

        // Allocate a dedicated L1 PageTable to test explicit page_offset mapping
        std::uint32_t pt = oz::sys_pagetable_alloc(oz::CAP_RAM, 1);
        constexpr std::uint64_t BASE_VA = 0x3A0000000000ULL;
        constexpr std::uint64_t VA_A = BASE_VA + 0uz * 4096;
        constexpr std::uint64_t VA_B = BASE_VA + 1uz * 4096;
        constexpr std::uint64_t VA_C = BASE_VA + 2uz * 4096;
        constexpr std::uint64_t VA_D = BASE_VA + 3uz * 4096;

        int map_pt = oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, pt, BASE_VA, 0x01, 4096);
        int m_a = oz::sys_pagetable_map_frame(pt, 0, parent_fr, 0x03, 1); // parent page 1 RW
        int m_b = oz::sys_pagetable_map_frame(pt, 1, parent_fr, 0x03, 2); // parent page 2 RW
        int m_c = oz::sys_pagetable_map_frame(pt, 2, sub_fr,    0x00, 0); // subframe page 0 (== parent page 1) RO
        int m_d = oz::sys_pagetable_map_frame(pt, 3, sub_fr,    0x00, 1); // subframe page 1 (== parent page 2) RO
        bool mapped_ok = (map_pt == 0 && m_a == 0 && m_b == 0 && m_c == 0 && m_d == 0);

        bool data_ok = false;
        bool rev_ok = false;
        if (mapped_ok) {
            *reinterpret_cast<volatile std::uint64_t*>(VA_A) = 0x1122334455667788ULL;
            *reinterpret_cast<volatile std::uint64_t*>(VA_B) = 0xAABBCCDDEEFF0011ULL;
            data_ok = (*reinterpret_cast<volatile std::uint64_t*>(VA_C) == 0x1122334455667788ULL &&
                       *reinterpret_cast<volatile std::uint64_t*>(VA_D) == 0xAABBCCDDEEFF0011ULL);

            // Revoke subframe: VA_C and VA_D unmapped, VA_A and VA_B remain mapped
            oz::sys_cap_revoke(sub_fr);
            int u_c = oz::sys_pt_unmap(pt, 2);
            int u_d = oz::sys_pt_unmap(pt, 3);
            bool parent_intact = (*reinterpret_cast<volatile std::uint64_t*>(VA_A) == 0x1122334455667788ULL);

            // Revoke parent_fr: VA_A and VA_B now unmapped too
            oz::sys_cap_revoke(parent_fr);
            int u_a = oz::sys_pt_unmap(pt, 0);
            int u_b = oz::sys_pt_unmap(pt, 1);
            rev_ok = (u_c != 0 && u_d != 0 && parent_intact && u_a != 0 && u_b != 0);
        }

        oz::sys_cap_revoke(pt);
        oz::sys_cap_delete(pt);
        if (sub_fr != oz::INVALID_CAP_ID) oz::sys_cap_delete(sub_fr);
        if (parent_fr != oz::INVALID_CAP_ID) oz::sys_cap_delete(parent_fr);

        TEST_REPORT("KTEST", "Frame::DeriveSubFrame, page_offset mapping & scoped Revoke",
                    alloc_ok && sub_ok && oob_rejected && mapped_ok && data_ok && rev_ok);
    }

    // 2. RAM::Slice(0) & Hierarchical RAM::Reset
    {
        std::uint32_t parent_ram = oz::sys_ram_slice(oz::CAP_RAM, 32);
        std::uint32_t sibling_fr = (parent_ram != oz::INVALID_CAP_ID) ? oz::sys_frame_alloc(parent_ram, 4) : oz::INVALID_CAP_ID;
        std::uint32_t child_ram = (parent_ram != oz::INVALID_CAP_ID) ? oz::sys_ram_slice(parent_ram, 0) : oz::INVALID_CAP_ID;

        std::uint64_t p_rem_b_after_slice = 999, p_rem_p_after_slice = 999;
        std::uint64_t c_tot = 0, c_rem = 0, c_rem_p = 0;
        if (parent_ram != oz::INVALID_CAP_ID) oz::sys_ram_get_info(parent_ram, nullptr, &p_rem_b_after_slice, &p_rem_p_after_slice);
        if (child_ram != oz::INVALID_CAP_ID) oz::sys_ram_get_info(child_ram, &c_tot, &c_rem, &c_rem_p);

        std::uint32_t child_fr = (child_ram != oz::INVALID_CAP_ID) ? oz::sys_frame_alloc(child_ram, 4) : oz::INVALID_CAP_ID;
        int c_reset = (child_ram != oz::INVALID_CAP_ID) ? oz::sys_ram_reset(child_ram) : -1;

        // Child reset revokes child_fr, preserves sibling_fr, and restores child_ram remaining == total
        bool child_fr_revoked = (child_fr != oz::INVALID_CAP_ID && oz::sys_frame_phys_addr(child_fr) == 0);
        bool sibling_intact = (sibling_fr != oz::INVALID_CAP_ID && oz::sys_frame_phys_addr(sibling_fr) != 0);
        std::uint64_t c_rem_after_reset = 0, c_rem_p_after_reset = 0;
        if (child_ram != oz::INVALID_CAP_ID) oz::sys_ram_get_info(child_ram, nullptr, &c_rem_after_reset, &c_rem_p_after_reset);

        // Parent reset revokes both sibling_fr and child_ram, restoring 32 pages (128 KiB)
        int p_reset = (parent_ram != oz::INVALID_CAP_ID) ? oz::sys_ram_reset(parent_ram) : -1;
        std::uint64_t c_dead = 0;
        bool child_ram_revoked = (child_ram != oz::INVALID_CAP_ID && oz::sys_ram_get_info(child_ram, &c_dead, nullptr) != 0);
        bool sibling_revoked = (sibling_fr != oz::INVALID_CAP_ID && oz::sys_frame_phys_addr(sibling_fr) == 0);
        std::uint64_t p_tot = 0, p_rem_final = 0, p_rem_p_final = 0;
        if (parent_ram != oz::INVALID_CAP_ID) oz::sys_ram_get_info(parent_ram, &p_tot, &p_rem_final, &p_rem_p_final);

        if (child_fr != oz::INVALID_CAP_ID) oz::sys_cap_delete(child_fr);
        if (child_ram != oz::INVALID_CAP_ID) oz::sys_cap_delete(child_ram);
        if (sibling_fr != oz::INVALID_CAP_ID) oz::sys_cap_delete(sibling_fr);
        if (parent_ram != oz::INVALID_CAP_ID) oz::sys_cap_delete(parent_ram);

        TEST_REPORT("KTEST", "RAM::Slice(0) isolation & hierarchical RAM::Reset",
                    parent_ram != oz::INVALID_CAP_ID && sibling_fr != oz::INVALID_CAP_ID &&
                    child_ram != oz::INVALID_CAP_ID && p_rem_p_after_slice == 0 && p_rem_b_after_slice < 4096 &&
                    c_tot == 27uz * 4096 && c_tot == c_rem && c_rem_p == 27 && child_fr != oz::INVALID_CAP_ID &&
                    c_reset == 0 && child_fr_revoked && sibling_intact &&
                    c_rem_after_reset == c_tot && c_rem_p_after_reset == 27 && p_reset == 0 &&
                    child_ram_revoked && sibling_revoked &&
                    p_tot == 32uz * 4096 && p_rem_final == 32uz * 4096 && p_rem_p_final == 32);
    }

    // 3. RamOp::Retype argument & eliminated ObjectSlab (CapType 3) validation
    {
        std::uint32_t slot_tmp = oz::g_slot_allocator.allocate_one();
        bool valid_ok = (slot_tmp != oz::INVALID_CAP_ID);

        auto call_retype = [&](std::uint64_t type_val, std::uint64_t arg_val) -> std::int64_t {
            auto r = oz::sys_invoke_ipc(
                oz::pack_ipc_ctrl(oz::Syscall::Call),
                oz::CAP_RAM,
                static_cast<std::uint64_t>(oz::RamOp::Retype),
                type_val,
                arg_val,
                0, 0, 0,
                oz::to_root_cptr(slot_tmp)
            );
            if (r.code == 0 && r.rsi == 0 && r.has_cap) {
                oz::sys_cap_delete(slot_tmp);
                slot_tmp = oz::g_slot_allocator.allocate_one();
            }
            return (r.code < 0) ? r.code : static_cast<std::int64_t>(r.rsi);
        };

        bool non_zero_arg_rejected =
            (call_retype(static_cast<std::uint64_t>(oz::ObjectType::RecvEndpoint), 1) == oz::SYS_ERR_INVALID) &&
            (call_retype(static_cast<std::uint64_t>(oz::ObjectType::RecvNotification), 1) == oz::SYS_ERR_INVALID) &&
            (call_retype(static_cast<std::uint64_t>(oz::ObjectType::SchedNode), 1) == oz::SYS_ERR_INVALID) &&
            (call_retype(static_cast<std::uint64_t>(oz::ObjectType::TCB), 1) == oz::SYS_ERR_INVALID);

        bool invalid_type_rejected =
            (call_retype(3 /* eliminated ObjectSlab */, 256) == oz::SYS_ERR_INVALID_TYPE) &&
            (call_retype(static_cast<std::uint64_t>(oz::ObjectType::SendEndpoint), 0) == oz::SYS_ERR_INVALID_TYPE) &&
            (call_retype(static_cast<std::uint64_t>(oz::ObjectType::Placeholder), 0) == oz::SYS_ERR_INVALID_TYPE);

        if (slot_tmp != oz::INVALID_CAP_ID) oz::g_slot_allocator.free(slot_tmp);
        TEST_REPORT("KTEST", "RamOp::Retype arg!=0 (SYS_ERR_INVALID) & CapType(3)/SendEP rejected",
                    valid_ok && non_zero_arg_rejected && invalid_type_rejected);
    }

    // 4. Slice(1ULL << 52) overflow & 1-page Slice(0) non-pollution boundary checks
    {
        std::uint32_t one_ram = oz::sys_ram_slice(oz::CAP_RAM, 1);
        std::uint32_t big_slice = (one_ram != oz::INVALID_CAP_ID)
            ? oz::sys_ram_slice(oz::CAP_RAM, (1ULL << 52))
            : oz::INVALID_CAP_ID;
        std::uint32_t zero_slice = (one_ram != oz::INVALID_CAP_ID)
            ? oz::sys_ram_slice(one_ram, 0)
            : oz::INVALID_CAP_ID;

        std::uint64_t tot_b = 0, rem_b = 0, rem_p = 0;
        int info_res = (one_ram != oz::INVALID_CAP_ID)
            ? oz::sys_ram_get_info(one_ram, &tot_b, &rem_b, &rem_p)
            : -1;
        std::uint32_t fr_after = (one_ram != oz::INVALID_CAP_ID)
            ? oz::sys_frame_alloc(one_ram, 1)
            : oz::INVALID_CAP_ID;

        if (fr_after != oz::INVALID_CAP_ID) oz::sys_cap_delete(fr_after);
        if (zero_slice != oz::INVALID_CAP_ID) oz::sys_cap_delete(zero_slice);
        if (big_slice != oz::INVALID_CAP_ID) oz::sys_cap_delete(big_slice);
        if (one_ram != oz::INVALID_CAP_ID) oz::sys_cap_delete(one_ram);

        TEST_REPORT("KTEST", "RamOp::Slice overflow & 1-page Slice(0) non-pollution",
                    one_ram != oz::INVALID_CAP_ID && big_slice == oz::INVALID_CAP_ID &&
                    zero_slice == oz::INVALID_CAP_ID && info_res == 0 &&
                    tot_b == 4096 && rem_b == 4096 && rem_p == 1 &&
                    fr_after != oz::INVALID_CAP_ID);
    }

    // 5. 4 KiB-aligned 20 KiB PageTableObject & PT_SHADOW unmap / child PT survival
    {
        // 11 pages holds two 20 KiB PTs (10 pages Back + 64B Front headers)
        std::uint32_t pt_ram = oz::sys_ram_slice(oz::CAP_RAM, 11);
        std::uint32_t pd = (pt_ram != oz::INVALID_CAP_ID) ? oz::sys_pagetable_alloc(pt_ram, 2) : oz::INVALID_CAP_ID;
        std::uint32_t pt = (pt_ram != oz::INVALID_CAP_ID) ? oz::sys_pagetable_alloc(pt_ram, 1) : oz::INVALID_CAP_ID;
        std::uint64_t rem_p = 999;
        if (pt_ram != oz::INVALID_CAP_ID) oz::sys_ram_get_info(pt_ram, nullptr, nullptr, &rem_p);

        std::uint32_t fr = oz::sys_frame_alloc(oz::CAP_RAM, 1);
        bool setup_ok = (pt_ram != oz::INVALID_CAP_ID && pd != oz::INVALID_CAP_ID &&
                         pt != oz::INVALID_CAP_ID && rem_p == 0 && fr != oz::INVALID_CAP_ID);

        // L1 Frame map & unmap via PT_SHADOW index
        bool l1_ok = false;
        if (setup_ok) {
            int m1 = oz::sys_pagetable_map_frame(pt, 7, fr, 0x03, 0);
            int u1 = oz::sys_pt_unmap(pt, 7);
            int u1_dup = oz::sys_pt_unmap(pt, 7);
            l1_ok = (m1 == 0 && u1 == 0 && u1_dup != 0);
        }

        // L2 -> L1 map, unmap (child PT survives), remap, then destroy parent L2
        bool l2_ok = false;
        if (setup_ok) {
            int m2 = oz::sys_pagetable_map(pd, 5, pt);
            int u2 = oz::sys_pt_unmap(pd, 5);
            int u2_dup = oz::sys_pt_unmap(pd, 5);
            oz::CapInfo pt_info{};
            bool child_alive = (oz::sys_cap_identify(pt, &pt_info) == 0 &&
                                pt_info.type == static_cast<std::uint8_t>(oz::CapType::PageTable));
            int remap = oz::sys_pagetable_map(pd, 6, pt);
            oz::sys_cap_delete(pd);
            pd = oz::INVALID_CAP_ID;
            bool child_alive_after_pd_del = (oz::sys_cap_identify(pt, &pt_info) == 0);
            l2_ok = (m2 == 0 && u2 == 0 && u2_dup != 0 && child_alive && remap == 0 && child_alive_after_pd_del);
        }

        if (fr != oz::INVALID_CAP_ID) oz::sys_cap_delete(fr);
        if (pt != oz::INVALID_CAP_ID) oz::sys_cap_delete(pt);
        if (pd != oz::INVALID_CAP_ID) oz::sys_cap_delete(pd);
        if (pt_ram != oz::INVALID_CAP_ID) oz::sys_cap_delete(pt_ram);

        TEST_REPORT("KTEST", "4 KiB-aligned 20 KiB PageTable (2 PTs in 11 pages) & PT_SHADOW survival",
                    setup_ok && l1_ok && l2_ok);
    }
}

REGISTER_TEST_SUITE("vm_pt/ram_slab_shadow_pt", run_ram_slab_shadow_pt_tests);


// =============================================================================
// 32. Empty VSpace Execution & SchedNode Purification Tests
// =============================================================================
static std::uint32_t g_ev_pager_ep_s = 0;
static std::uint32_t g_ev_park_notif = 0;
static volatile std::int64_t g_ev_fault_recv_res = -1;
static volatile std::uint64_t g_ev_fault_badge = 0;
static volatile std::uint64_t g_ev_fault_vec = 0;
static volatile std::uint64_t g_ev_fault_cr2 = 0;
static volatile std::uint64_t g_ev_fault_err = 0;
static volatile std::uint64_t g_ev_fault_rip = 0;

static void ev_fault_ep_pager_worker() {
    oz::SysInvokeResult r = oz::sys_invoke_ipc(
        oz::pack_ipc_ctrl(oz::Syscall::Recv),
        oz::to_root_cptr(g_ev_pager_ep_s));
    g_ev_fault_recv_res = r.code;
    g_ev_fault_badge = r.badge;
    g_ev_fault_vec = r.rsi;
    g_ev_fault_cr2 = r.rdx;
    g_ev_fault_err = r.r10;
    g_ev_fault_rip = r.r8;
    std::uint64_t dummy = 0;
    oz::sys_notification_wait(g_ev_park_notif, &dummy);
    worker_exit();
}

static std::uint32_t g_ev_self_vs_cap = 0;
static volatile bool g_ev_self_before = false;
static volatile bool g_ev_self_after = false;

static void ev_self_revoke_worker() {
    g_ev_self_before = true;
    oz::sys_cap_revoke(g_ev_self_vs_cap);
    g_ev_self_after = true;
    worker_exit();
}

static void run_empty_vspace_execution_tests() {
    oz::sys_debug_print("\n\r--- 32. Empty VSpace Execution & SchedNode Purification Tests ---\n\r");

    // 1. Empty VSpace execution delivers hardware #PF (vec=14, CR2=rip) to Fault EP
    {
        bool zero_rip_ok = false, custom_rip_ok = false;

        // (1a) Fresh TCB without SetVSpace or SetContext (rip=0, vspace_cslot=Null)
        {
            std::uint32_t fep_c = 0, fep_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &fep_c, &fep_s);
            std::uint32_t park_n = oz::sys_notification_create(oz::CAP_RAM);
            g_ev_pager_ep_s = fep_s;
            g_ev_park_notif = park_n;
            g_ev_fault_recv_res = -1;
            g_ev_fault_badge = 0;
            g_ev_fault_vec = 0;
            g_ev_fault_cr2 = 0xDEADULL;
            g_ev_fault_err = 0;
            g_ev_fault_rip = 0xDEADULL;

            std::uint32_t pg_t = ktest_make_worker(ev_fault_ep_pager_worker, 0x700B01000000ULL);
            std::uint32_t pg_b = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(pg_t, pg_b);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, pg_b, 50000); // parks pager in Recv on fep_s

            std::uint32_t t = oz::sys_tcb_create(oz::CAP_RAM);
            std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t fep_badged = oz::sys_cap_mint(fep_c, oz::CapRights::ALL.raw(), 0xE001ULL);
            oz::sys_tcb_set_fault_endpoint(t, fep_badged, (1u << 14));
            oz::sys_tcb_bind_sched_node(t, b);

            SchedResult r = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);
            zero_rip_ok = (r.reason == SchedReason::BLOCKED &&
                           g_ev_fault_recv_res == 0 &&
                           g_ev_fault_badge == 0xE001ULL &&
                           g_ev_fault_vec == 14 &&
                           g_ev_fault_cr2 == 0 &&
                           g_ev_fault_rip == 0 &&
                           (g_ev_fault_err & 0x14ULL) == 0x14ULL);

            oz::sys_cap_delete(t);
            ktest_notif_signal(park_n, 1);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, pg_b, 50000);
            oz::sys_cap_delete(b);
            oz::sys_cap_delete(fep_badged);
            oz::sys_cap_delete(pg_b);
            oz::sys_cap_delete(pg_t);
            oz::sys_cap_delete(park_n);
            oz::sys_cap_delete(fep_c);
            oz::sys_cap_delete(fep_s);
        }

        // (1b) SetContext without SetVSpace -> SetContext succeeds & Fault EP gets vec=14, CR2=0x00401230
        {
            std::uint32_t fep_c = 0, fep_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &fep_c, &fep_s);
            std::uint32_t park_n = oz::sys_notification_create(oz::CAP_RAM);
            g_ev_pager_ep_s = fep_s;
            g_ev_park_notif = park_n;
            g_ev_fault_recv_res = -1;
            g_ev_fault_badge = 0;
            g_ev_fault_vec = 0;
            g_ev_fault_cr2 = 0;
            g_ev_fault_err = 0;
            g_ev_fault_rip = 0;

            std::uint32_t pg_t = ktest_make_worker(ev_fault_ep_pager_worker, 0x700B02000000ULL);
            std::uint32_t pg_b = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(pg_t, pg_b);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, pg_b, 50000);

            std::uint32_t t = oz::sys_tcb_create(oz::CAP_RAM);
            std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
            int sctx = oz::sys_tcb_set_context(t, 0x00401230ULL, 0x700B00001000ULL);
            std::uint32_t fep_badged = oz::sys_cap_mint(fep_c, oz::CapRights::ALL.raw(), 0xE002ULL);
            oz::sys_tcb_set_fault_endpoint(t, fep_badged, (1u << 14));
            oz::sys_tcb_bind_sched_node(t, b);

            SchedResult r = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);
            custom_rip_ok = (sctx == 0 &&
                             r.reason == SchedReason::BLOCKED &&
                             g_ev_fault_recv_res == 0 &&
                             g_ev_fault_badge == 0xE002ULL &&
                             g_ev_fault_vec == 14 &&
                             g_ev_fault_cr2 == 0x00401230ULL &&
                             g_ev_fault_rip == 0x00401230ULL &&
                             (g_ev_fault_err & 0x14ULL) == 0x14ULL);

            oz::sys_cap_delete(t);
            ktest_notif_signal(park_n, 1);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, pg_b, 50000);
            oz::sys_cap_delete(b);
            oz::sys_cap_delete(fep_badged);
            oz::sys_cap_delete(pg_b);
            oz::sys_cap_delete(pg_t);
            oz::sys_cap_delete(park_n);
            oz::sys_cap_delete(fep_c);
            oz::sys_cap_delete(fep_s);
        }

        TEST_REPORT("KTEST", "Empty VSpace Fault EP delivery (vec=14, CR2=rip, user/exec #PF)",
                    zero_rip_ok && custom_rip_ok);
    }

    // 2. Self VSpace eviction (Revoke on bound vspace cap) -> immediate #PF -> BlockedOnFault & recovery
    {
        g_ev_self_before = false;
        g_ev_self_after = false;
        std::uint32_t self_vs_child = oz::sys_cap_mint(oz::CAP_SELF_VSPACE, oz::CapRights::ALL.raw());
        g_ev_self_vs_cap = self_vs_child;

        std::uint32_t w_tcb = oz::sys_tcb_create(oz::CAP_RAM);
        std::uint32_t w_stk = oz::sys_frame_alloc(oz::CAP_RAM, 4);
        oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, w_stk, 0x700B03000000ULL, 0x03, 16384);
        ktest_tcb_configure(w_tcb, oz::CAP_SELF_CSPACE, self_vs_child,
                            reinterpret_cast<std::uint64_t>(ev_self_revoke_worker), 0x700B03000000ULL + 16384);
        std::uint32_t w_fn = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t w_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        ktest_bind_tcb_fault_notif(w_tcb, w_fn, 0xE003ULL);
        oz::sys_tcb_bind_sched_node(w_tcb, w_bat);

        SchedResult r1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, w_bat, 50000);
        std::uint64_t bdg = 0;
        bool self_evicted = (r1.reason == SchedReason::BLOCKED &&
                             g_ev_self_before && !g_ev_self_after &&
                             oz::sys_notification_poll(w_fn, &bdg) == 0 && bdg == 0xE003ULL);

        // Re-bind CAP_SELF_VSPACE + ResumeFault -> resumes right after syscall and finishes cleanly
        int svs = oz::sys_tcb_set_vspace(w_tcb, oz::CAP_SELF_VSPACE);
        int rf = oz::sys_tcb_resume_fault(w_tcb);
        SchedResult r2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, w_bat, 50000);
        bool recovered = (svs == 0 && rf == 0 &&
                          r2.reason == SchedReason::ORPHANED && g_ev_self_after);

        oz::sys_cap_delete(w_bat);
        oz::sys_cap_delete(w_fn);
        oz::sys_cap_delete(w_tcb);
        oz::sys_cap_delete(self_vs_child);

        TEST_REPORT("KTEST", "Self VSpace eviction -> immediate #PF BlockedOnFault & ResumeFault recovery",
                    self_evicted && recovered);
    }

    // 3. BlockedOnFault with vspace_cslot == Null allows ResumeFault(0) and re-faults on re-Switch
    {
        std::uint32_t t = oz::sys_tcb_create(oz::CAP_RAM);
        std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t fn = oz::sys_notification_create(oz::CAP_RAM);
        ktest_bind_tcb_fault_notif(t, fn, 0xE004ULL);
        oz::sys_tcb_bind_sched_node(t, b);

        SchedResult r1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);
        std::uint64_t b1 = 0;
        bool first_fault = (r1.reason == SchedReason::BLOCKED &&
                            oz::sys_notification_poll(fn, &b1) == 0 && b1 == 0xE004ULL);

        int rf = oz::sys_tcb_resume_fault(t);
        SchedResult r2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);
        std::uint64_t b2 = 0;
        bool second_fault = (rf == 0 &&
                             r2.reason == SchedReason::BLOCKED &&
                             oz::sys_notification_poll(fn, &b2) == 0 && b2 == 0xE004ULL);

        oz::sys_cap_delete(fn);
        oz::sys_cap_delete(b);
        oz::sys_cap_delete(t);

        TEST_REPORT("KTEST", "ResumeFault on empty-VSpace BlockedOnFault succeeds(0) & re-faults on Switch",
                    first_fault && second_fault);
    }
}

REGISTER_TEST_SUITE("vm_pt/empty_vspace_execution", run_empty_vspace_execution_tests);

} // namespace
} // namespace oz::ktest
