#include "ktest_helpers.hpp"

namespace oz::ktest {
namespace {


// =============================================================================
// 7. CNode & Self-Delimiting cptr Addressing Tests (Step 1)
// =============================================================================
static void run_cnode_and_cptr_tests() {
    oz::sys_debug_print("\n\r--- 7. CNode & Self-Delimiting cptr Addressing Tests ---\n\r");

    // 1. Self-delimiting cptr encode and decode correctness
    {
        bool p1 = (encode_cptr(0, 0) == CPTR_ROOT);
        auto d_root = decode_cptr(CPTR_ROOT);
        bool p2 = (d_root.is_valid && d_root.is_root && d_root.depth == 0 && d_root.address == 0);

        auto d_null = decode_cptr(CPTR_NULL);
        bool p3 = (!d_null.is_valid);

        std::uint64_t c4 = encode_cptr(10, 4);
        auto d4 = decode_cptr(c4);
        bool p4 = (c4 == 0x1A && d4.is_valid && !d4.is_root && d4.depth == 4 && d4.address == 10);

        std::uint64_t c12 = encode_cptr(74, 12);
        auto d12 = decode_cptr(c12);
        bool p5 = (c12 == 0x104A && d12.depth == 12 && d12.address == 74);

        std::uint64_t c32 = encode_cptr(0x12345678ULL, 32);
        auto d32 = decode_cptr(c32);
        bool p6 = (d32.depth == 32 && d32.address == 0x12345678ULL);

        std::uint64_t c63 = encode_cptr(0x7FFFFFFFFFFFFFFFULL, 63);
        auto d63 = decode_cptr(c63);
        bool p7 = (d63.depth == 63 && d63.address == 0x7FFFFFFFFFFFFFFFULL);

        bool p8 = (encode_cptr(1, 64) == CPTR_NULL);

        TEST_REPORT("KTEST", "Self-delimiting cptr encode and decode",
                    p1 && p2 && p3 && p4 && p5 && p6 && p7 && p8);
    }

    // 2. CNode dynamic allocation from RAM
    {
        std::uint32_t cnode_cap = oz::sys_cnode_create(oz::CAP_RAM, 4); // 16 slots
        bool alloc_ok = (cnode_cap != oz::INVALID_CAP_ID);

        CapInfo info{};
        int id_res = oz::sys_cap_identify(cnode_cap, &info);
        bool id_ok = (id_res == 0 && info.type == static_cast<std::uint8_t>(CapType::CNode));

        int del_res = oz::sys_cap_delete(cnode_cap);
        bool del_ok = (del_res == 0);

        TEST_REPORT("KTEST", "CNode dynamic allocation from RAM",
                    alloc_ok && id_ok && del_ok);
    }
}

REGISTER_TEST_SUITE("cnode_cptr/cnode_and_cptr", run_cnode_and_cptr_tests);


void run_invocation_pipeline_tests() {
    oz::sys_debug_print("\n\r--- 8. Register-based Capability Invocation Pipeline Tests ---\n\r");

    // 1. CNode Invocation on Sub-CNode slots directly via sys_invoke
    {
        std::uint32_t cnode_cap = oz::sys_cnode_create(oz::CAP_RAM, 4); // 16 slots
        std::uint32_t notif_cap = oz::sys_notification_create(oz::CAP_RAM);

        std::uint64_t sub_slot1 = oz::encode_cptr(1, 4);
        std::uint64_t sub_slot2 = oz::encode_cptr(2, 4);
        std::uint64_t sub_slot3 = oz::encode_cptr(3, 4);

        // Populate sub_slot1 inside sub-CNode using 2-level CPtr from CPTR_ROOT
        std::uint64_t sub_slot1_2lvl = oz::compose_cptr(cnode_cap, 1, 4);
        std::int64_t ret_copy = oz::sys_invoke(
            oz::CPTR_ROOT,
            static_cast<std::uint64_t>(oz::CNodeOp::Copy),
            sub_slot1_2lvl,
            oz::to_root_cptr(notif_cap),
            static_cast<std::uint64_t>(oz::CapRights::ALL)
        );
        bool copy_ok = (ret_copy == 0);

        // CNodeOp::Mint: sub_slot1 -> sub_slot2 inside sub-CNode (receiver is cnode_cap)
        std::int64_t ret_mint = oz::sys_invoke(
            cnode_cap,
            static_cast<std::uint64_t>(oz::CNodeOp::Mint),
            sub_slot2,
            sub_slot1,
            static_cast<std::uint64_t>(oz::CapRights::for_recv_notification(oz::SlotRights::REVOKE, oz::CommRights::NONE, oz::ObjectRights::RecvNotification::WAIT).raw()),
            0
        );
        bool mint_ok = (ret_mint == 0);

        // CNodeOp::Copy + Delete relocation: sub_slot1 -> sub_slot3 inside sub-CNode
        std::int64_t ret_reloc_cp = oz::sys_invoke(
            cnode_cap,
            static_cast<std::uint64_t>(oz::CNodeOp::Copy),
            sub_slot3,
            sub_slot1,
            static_cast<std::uint64_t>(oz::CapRights::ALL.raw())
        );
        std::int64_t ret_reloc_del = oz::sys_invoke(
            cnode_cap,
            static_cast<std::uint64_t>(oz::CNodeOp::Delete),
            sub_slot1
        );
        bool move_ok = (ret_reloc_cp == 0 && ret_reloc_del == 0);

        // Abolished CNodeOp::Move (3) / Mutate (4) / Swap (7) return SYS_ERR_INVALID
        std::int64_t ret_swap = oz::sys_invoke(
            cnode_cap,
            7ULL,
            sub_slot2,
            sub_slot3
        );
        bool swap_ok = (ret_swap == oz::SYS_ERR_INVALID);

        // CNodeOp::Identify: identify sub_slot2 inside sub-CNode (pointer-free register return)
        CapInfo id_info{};
        std::int64_t ret_id = oz::CNodeHandle::borrow(cnode_cap).identify(sub_slot2, &id_info);
        bool id_ok = (ret_id == 0 && id_info.type == static_cast<std::uint8_t>(CapType::RecvNotification));

        // CNodeOp::Delete: delete sub_slot2 inside sub-CNode
        std::int64_t ret_delete = oz::sys_invoke(
            cnode_cap,
            static_cast<std::uint64_t>(oz::CNodeOp::Delete),
            sub_slot2
        );
        bool delete_ok = (ret_delete == 0);

        // CNodeOp::Revoke: revoke sub_slot3 inside sub-CNode
        std::int64_t ret_revoke = oz::sys_invoke(
            cnode_cap,
            static_cast<std::uint64_t>(oz::CNodeOp::Revoke),
            sub_slot3
        );
        bool revoke_ok = (ret_revoke == 0);

        oz::sys_cap_delete(notif_cap);
        oz::sys_cap_delete(cnode_cap);

        TEST_REPORT("KTEST", "sys_invoke Sub-CNode slot lifecycle operations",
                    copy_ok && mint_ok && move_ok && swap_ok && id_ok && delete_ok && revoke_ok);
    }

    // 1b. Multi-level Sub-CNode Hierarchical Traversal and Invocation via resolve_cslot
    {
        std::uint32_t root_cnode = oz::sys_cnode_create(oz::CAP_RAM, 4); // Radix 4 (16 slots)
        std::uint32_t sub_cnode = oz::sys_cnode_create(oz::CAP_RAM, 3);  // Radix 3 (8 slots)
        std::uint32_t test_notif = oz::sys_notification_create(oz::CAP_RAM);

        // Mount sub_cnode at slot 2 of root_cnode via 2-level CPtr
        std::uint64_t slot_child_2lvl = oz::compose_cptr(root_cnode, 2, 4);
        std::int64_t ret_mount = oz::sys_invoke(
            oz::CPTR_ROOT,
            static_cast<std::uint64_t>(oz::CNodeOp::Copy),
            slot_child_2lvl,
            oz::to_root_cptr(sub_cnode),
            static_cast<std::uint64_t>(oz::CapRights::ALL)
        );

        // Place test_notif at slot 5 of sub_cnode via 2-level CPtr
        std::uint64_t slot_leaf_2lvl = oz::compose_cptr(sub_cnode, 5, 3);
        std::int64_t ret_place = oz::sys_invoke(
            oz::CPTR_ROOT,
            static_cast<std::uint64_t>(oz::CNodeOp::Copy),
            slot_leaf_2lvl,
            oz::to_root_cptr(test_notif),
            static_cast<std::uint64_t>(oz::CapRights::ALL)
        );

        // Multi-level traversal cptr: root[2] -> child[5]
        std::uint64_t multi_cptr = oz::encode_cptr((2ULL << 3) | 5ULL, 7);

        CapInfo leaf_info{};
        std::int64_t ret_multi_id = oz::CNodeHandle::borrow(root_cnode).identify(multi_cptr, &leaf_info);
        bool multi_id_ok = (ret_multi_id == 0 && leaf_info.type == static_cast<std::uint8_t>(CapType::RecvNotification));

        // Delete leaf via multi-level cptr traversal
        std::int64_t ret_multi_del = oz::sys_invoke(
            root_cnode,
            static_cast<std::uint64_t>(oz::CNodeOp::Delete),
            multi_cptr
        );
        bool multi_del_ok = (ret_multi_del == 0);

        // Verify leaf is no longer reachable
        CapInfo leaf_info_after{};
        std::int64_t ret_multi_id2 = oz::CNodeHandle::borrow(root_cnode).identify(multi_cptr, &leaf_info_after);
        bool multi_gone_ok = (ret_multi_id2 != 0);

        oz::sys_cap_delete(test_notif);
        oz::sys_cap_delete(sub_cnode);
        oz::sys_cap_delete(root_cnode);

        TEST_REPORT("KTEST", "Multi-level Sub-CNode hierarchical traversal & Invocation",
                    ret_mount == 0 && ret_place == 0 && multi_id_ok && multi_del_ok && multi_gone_ok);
    }

    // 2. Notification Invocation (CreateSendNotification, Signal & Poll) via sys_invoke
    {
        std::uint32_t notif_cap = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t send_cap = oz::sys_notification_create_sender(notif_cap);

        std::int64_t ret_sig = oz::sys_invoke(
            send_cap,
            static_cast<std::uint64_t>(oz::SendNotificationOp::Signal),
            0xCAFE,
            0xBABE
        );
        bool sig_ok = (ret_sig == 0);

        auto poll_res = oz::sys_invoke_ipc(
            static_cast<std::uint64_t>(oz::Syscall::Call),
            notif_cap,
            static_cast<std::uint64_t>(oz::RecvNotificationOp::Poll)
        );
        bool poll_ok = (poll_res.code == 0 && poll_res.rdx == 0xCAFE && poll_res.r10 == 0xBABE);

        oz::sys_cap_delete(send_cap);
        oz::sys_cap_delete(notif_cap);
        TEST_REPORT("KTEST", "sys_invoke Notification Signal and Poll", sig_ok && poll_ok);
    }

    // 3. TCB Invocation (GetCPUTime, GetId, and abolished Resume/Suspend rejection) via sys_invoke
    {
        std::uint32_t tcb_cap = oz::sys_tcb_create(oz::CAP_RAM);
        bool setup_ok = (tcb_cap != oz::INVALID_CAP_ID);

        std::int64_t ret_resume = oz::sys_invoke(tcb_cap, 2ULL); // old TCBOp::Resume
        bool resume_rejected = (ret_resume == oz::SYS_ERR_INVALID);

        std::int64_t ret_susp = oz::sys_invoke(tcb_cap, 3ULL); // old TCBOp::Suspend
        bool susp_rejected = (ret_susp == oz::SYS_ERR_INVALID);

        std::uint64_t tid = 0;
        std::int64_t ret_id = oz::sys_tcb_get_id(tcb_cap, &tid);
        bool id_ok = (ret_id == 0 && tid != 0);

        std::uint64_t cycles = 0;
        std::int64_t ret_time = oz::sys_tcb_get_cpu_time(tcb_cap, &cycles);
        bool time_ok = (ret_time == 0);

        oz::sys_cap_delete(tcb_cap);
        TEST_REPORT("KTEST", "sys_invoke TCB operations", setup_ok && resume_rejected && susp_rejected && id_ok && time_ok);
    }

    // 4. RAM Invocation (Retype -> RecvNotification) via sys_invoke_ipc (r13 output)
    {
        std::uint32_t target_slot = oz::g_slot_allocator.allocate_one();
        auto ret_retype = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call),
            oz::CAP_RAM,
            static_cast<std::uint64_t>(oz::RamOp::Retype),
            static_cast<std::uint64_t>(oz::ObjectType::RecvNotification),
            0, 0, 0, 0,
            oz::to_root_cptr(target_slot)
        );
        bool retype_ok = (ret_retype.code == 0 && ret_retype.has_cap && ret_retype.rsi == 0);

        // Verify the created object can create a sender and be signalled
        int sig_ok_res = ktest_notif_signal(target_slot, 0x1234);
        bool sig_ok = (sig_ok_res == 0);

        oz::sys_cap_delete(target_slot);
        TEST_REPORT("KTEST", "sys_invoke RAM Retype (Notification)", retype_ok && sig_ok);
    }

    // 5. PageTable / VSpace Invocation (MapFrame via r12 & Unmap)
    {
        std::uint32_t pt = oz::sys_pagetable_alloc(oz::CAP_RAM, 1);
        std::uint32_t frame = oz::sys_frame_alloc(oz::CAP_RAM, 1);

        int ret_map = oz::sys_pagetable_map_frame(pt, 10, frame, 0x03, 0);
        bool map_ok = (ret_map == 0);

        std::int64_t ret_unmap = oz::sys_invoke(
            pt,
            static_cast<std::uint64_t>(oz::PTOp::Unmap),
            10ULL
        );
        bool unmap_ok = (ret_unmap == 0);

        oz::sys_cap_delete(frame);
        oz::sys_cap_delete(pt);
        TEST_REPORT("KTEST", "sys_invoke PageTable MapFrame and Unmap", map_ok && unmap_ok);
    }

    // 6. SchedNode Invocation (BindNotif via r12)
    {
        std::uint32_t sched = oz::sys_sched_node_create(oz::CAP_RAM);
        bool create_ok = (sched != oz::INVALID_CAP_ID);

        std::uint32_t notif = oz::sys_notification_create(oz::CAP_RAM);
        int ret_bind = ktest_bind_sched_node_notif(sched, notif, 0x777);
        bool bind_ok = (ret_bind == 0);

        oz::sys_cap_delete(notif);
        oz::sys_cap_delete(sched);
        TEST_REPORT("KTEST", "sys_invoke SchedNode BindNotif", create_ok && bind_ok);
    }

    // 7. IRQHandler Invocation (ConfigureBudget, SetNotification, SetBudgetNotif, BindSchedNode, Ack)
    {
        std::uint32_t irq_slot = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x35);
        bool irq_create_ok = (irq_slot != oz::INVALID_CAP_ID);

        std::uint32_t notif = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t bnotif = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t snode = oz::sys_sched_node_create(oz::CAP_RAM);
        int ret_set_notif = ktest_bind_irq_notif(irq_slot, notif, 0x555);
        int ret_set_bnotif = ktest_bind_irq_budget_notif(irq_slot, bnotif, 0x666);
        int ret_bind_sn = oz::sys_irq_bind_sched_node(irq_slot, snode);
        int cfg_ok = oz::sys_irq_configure_budget(irq_slot, 5000, 1000);
        int ack_ok = oz::sys_irq_ack(irq_slot);
        int stop_ok = oz::sys_irq_configure_budget(irq_slot, 0, 0);
        int ack_zero_ok = oz::sys_irq_ack(irq_slot);

        oz::sys_cap_delete(snode);
        oz::sys_cap_delete(bnotif);
        oz::sys_cap_delete(notif);
        oz::sys_cap_delete(irq_slot);
        TEST_REPORT("KTEST", "sys_invoke IRQHandler SetNotification/BudgetNotif/BindSchedNode/ConfigureBudget/Ack",
                    irq_create_ok && ret_set_notif == 0 && ret_set_bnotif == 0 &&
                    ret_bind_sn == 0 && cfg_ok == 0 && ack_ok == 0 &&
                    stop_ok == 0 && ack_zero_ok == 0);
    }
}

REGISTER_TEST_SUITE("cnode_cptr/invocation_pipeline", run_invocation_pipeline_tests);


// ============================================================================
// 14. CNode Operation Receiver Scope Strictness & Hierarchical CPtr Tests
// ============================================================================

inline void run_cnode_receiver_scope_and_hierarchy_tests() {
    oz::sys_debug_print("\n\r--- 14. CNode Receiver Scope Strictness & Hierarchical CPtr Tests ---\n\r");

    // 1. Confused Deputy prevention: empty slot in receiver does not fallback to caller CSpace
    {
        std::uint32_t cnode_cap = oz::sys_cnode_create(oz::CAP_RAM, 4); // 16 slots
        std::uint32_t secret_notif = oz::sys_notification_create(oz::CAP_RAM);

        // Slot 1 inside cnode_cap is empty (null)
        // Attacker invokes cnode_cap: dest=slot 2, src=slot 1
        std::int64_t ret_copy = oz::sys_invoke(
            cnode_cap,
            static_cast<std::uint64_t>(oz::CNodeOp::Copy),
            oz::encode_cptr(2, 4),
            oz::encode_cptr(1, 4),
            static_cast<std::uint64_t>(oz::CapRights::ALL)
        );
        bool copy_failed = (ret_copy != 0);

        // Slot 2 inside cnode_cap must remain null (no capability copied)
        CapInfo info2{};
        std::int64_t ret_id2 = oz::CNodeHandle::borrow(cnode_cap).identify(oz::encode_cptr(2, 4), &info2);
        bool slot2_empty = (ret_id2 != 0);

        // Passing caller's root CPtr directly to cnode_cap must also fail without fallback
        std::int64_t ret_root_src = oz::sys_invoke(
            cnode_cap,
            static_cast<std::uint64_t>(oz::CNodeOp::Copy),
            oz::encode_cptr(2, 4),
            oz::to_root_cptr(secret_notif),
            static_cast<std::uint64_t>(oz::CapRights::ALL)
        );
        bool root_src_failed = (ret_root_src != 0);

        oz::sys_cap_delete(secret_notif);
        oz::sys_cap_delete(cnode_cap);

        TEST_REPORT("KTEST", "Confused Deputy prevention: empty slot in receiver does not fallback to caller CSpace",
                    copy_failed && slot2_empty && root_src_failed);
    }

    // 2. Move and Mutate receiver scope strictness: caller caps untouched
    {
        std::uint32_t cnode_cap = oz::sys_cnode_create(oz::CAP_RAM, 4);
        std::uint32_t secret_notif = oz::sys_notification_create(oz::CAP_RAM);

        std::int64_t ret_move = oz::sys_invoke(
            cnode_cap,
            3ULL,
            oz::encode_cptr(3, 4),
            oz::encode_cptr(1, 4)
        );
        bool move_failed = (ret_move == oz::SYS_ERR_INVALID);

        std::int64_t ret_mutate = oz::sys_invoke(
            cnode_cap,
            4ULL,
            oz::encode_cptr(3, 4),
            oz::encode_cptr(1, 4),
            0xCAFE
        );
        bool mutate_failed = (ret_mutate == oz::SYS_ERR_INVALID);

        // Caller capability must remain untouched and fully valid
        CapInfo sinfo{};
        std::int64_t ret_sinfo = oz::sys_cap_identify(secret_notif, &sinfo);
        bool caller_cap_intact = (ret_sinfo == 0 && sinfo.type == static_cast<std::uint8_t>(CapType::RecvNotification));

        oz::sys_cap_delete(secret_notif);
        oz::sys_cap_delete(cnode_cap);

        TEST_REPORT("KTEST", "Abolished Move and Mutate opcodes return SYS_ERR_INVALID & leave caller caps untouched",
                    move_failed && mutate_failed && caller_cap_intact);
    }

    // 3. Hierarchical 2-level CPtr Copy & Copy+Delete relocation from parent to child
    {
        std::uint32_t child_cnode = oz::sys_cspace_create(oz::CAP_RAM);
        std::uint32_t test_notif = oz::sys_notification_create(oz::CAP_RAM);

        // Copy via 2-level CPtr using CPTR_ROOT
        std::uint64_t dest_2lvl_5 = oz::compose_cptr(child_cnode, 5);
        std::int64_t res_copy = oz::sys_invoke(
            oz::CPTR_ROOT,
            static_cast<std::uint64_t>(oz::CNodeOp::Copy),
            dest_2lvl_5,
            oz::to_root_cptr(test_notif),
            static_cast<std::uint64_t>(oz::CapRights::ALL)
        );
        bool copy_ok = (res_copy == 0);

        CapInfo cinfo5{};
        std::int64_t res_id5 = oz::CNodeHandle::root().identify(dest_2lvl_5, &cinfo5);
        bool id5_ok = (res_id5 == 0 && cinfo5.type == static_cast<std::uint8_t>(CapType::RecvNotification));

        // Relocate test_notif -> child_cnode[6] via Insert + Delete
        int res_ins6 = oz::sys_cspace_cap_insert(child_cnode, 6, test_notif, static_cast<std::uint32_t>(oz::CapRights::ALL.raw()));
        int res_del_orig = (res_ins6 == 0) ? oz::sys_cap_delete(test_notif) : -1;
        bool move_ok = (res_ins6 == 0 && res_del_orig == 0);

        // Parent test_notif slot must now be empty
        CapInfo orig_info{};
        int res_orig = oz::sys_cap_identify(test_notif, &orig_info);
        bool orig_empty = (res_orig != 0);

        // Child slot 6 must now contain the capability
        std::uint64_t dest_2lvl_6 = oz::compose_cptr(child_cnode, 6);
        CapInfo cinfo6{};
        std::int64_t res_id6 = oz::CNodeHandle::root().identify(dest_2lvl_6, &cinfo6);
        bool id6_ok = (res_id6 == 0 && cinfo6.type == static_cast<std::uint8_t>(CapType::RecvNotification));

        oz::sys_cap_delete(child_cnode);

        TEST_REPORT("KTEST", "Hierarchical 2-level CPtr Copy & Copy+Delete relocation from parent to child",
                    copy_ok && id5_ok && move_ok && orig_empty && id6_ok);
    }

    // 4. Child-to-Child direct capability transfer via parent CPTR_ROOT
    {
        std::uint32_t child_a = oz::sys_cspace_create(oz::CAP_RAM);
        std::uint32_t child_b = oz::sys_cspace_create(oz::CAP_RAM);
        std::uint32_t temp_notif = oz::sys_notification_create(oz::CAP_RAM);

        // Put temp_notif into child_a slot 3 via Insert + Delete
        oz::sys_cspace_cap_insert(child_a, 3, temp_notif, static_cast<std::uint32_t>(oz::CapRights::ALL.raw()));
        oz::sys_cap_delete(temp_notif);

        // Direct Copy: child_a[3] -> child_b[7] via parent CPTR_ROOT
        std::uint64_t c2c_src = oz::compose_cptr(child_a, 3);
        std::uint64_t c2c_dest_copy = oz::compose_cptr(child_b, 7);
        std::int64_t res_c2c_copy = oz::sys_invoke(
            oz::CPTR_ROOT,
            static_cast<std::uint64_t>(oz::CNodeOp::Copy),
            c2c_dest_copy,
            c2c_src,
            static_cast<std::uint64_t>(oz::CapRights::ALL)
        );
        bool copy_ok = (res_c2c_copy == 0);

        // Direct Copy + Delete relocation: child_a[3] -> child_b[8] via parent CPTR_ROOT
        std::uint64_t c2c_dest_move = oz::compose_cptr(child_b, 8);
        std::int64_t res_c2c_cp = oz::sys_invoke(
            oz::CPTR_ROOT,
            static_cast<std::uint64_t>(oz::CNodeOp::Copy),
            c2c_dest_move,
            c2c_src,
            static_cast<std::uint64_t>(oz::CapRights::ALL)
        );
        std::int64_t res_c2c_del = (res_c2c_cp == 0) ? oz::sys_invoke(
            oz::CPTR_ROOT,
            static_cast<std::uint64_t>(oz::CNodeOp::Delete),
            c2c_src
        ) : -1;
        bool move_ok = (res_c2c_cp == 0 && res_c2c_del == 0);

        // child_a[3] must now be null
        CapInfo a_info{};
        std::int64_t res_a = oz::CNodeHandle::root().identify(c2c_src, &a_info);
        bool a_empty = (res_a != 0);

        // child_b[7] and child_b[8] must both be valid notifications
        CapInfo b_info7{}, b_info8{};
        std::int64_t res_b7 = oz::CNodeHandle::root().identify(c2c_dest_copy, &b_info7);
        std::int64_t res_b8 = oz::CNodeHandle::root().identify(c2c_dest_move, &b_info8);
        bool b_ok = (res_b7 == 0 && b_info7.type == static_cast<std::uint8_t>(CapType::RecvNotification) &&
                     res_b8 == 0 && b_info8.type == static_cast<std::uint8_t>(CapType::RecvNotification));

        // 5. Child-to-Parent capability retrieval via parent CPTR_ROOT (Copy + Delete)
        std::uint32_t ret_slot = oz::g_slot_allocator.allocate_one();
        std::uint64_t dest_ret = oz::to_root_cptr(ret_slot);
        std::int64_t res_ret_cp = oz::sys_invoke(
            oz::CPTR_ROOT,
            static_cast<std::uint64_t>(oz::CNodeOp::Copy),
            dest_ret,
            c2c_dest_move,
            static_cast<std::uint64_t>(oz::CapRights::ALL)
        );
        std::int64_t res_ret_del = (res_ret_cp == 0) ? oz::sys_invoke(
            oz::CPTR_ROOT,
            static_cast<std::uint64_t>(oz::CNodeOp::Delete),
            c2c_dest_move
        ) : -1;
        bool ret_ok = (res_ret_cp == 0 && res_ret_del == 0);

        CapInfo ret_info{};
        int id_ret = oz::sys_cap_identify(ret_slot, &ret_info);
        bool ret_valid = (id_ret == 0 && ret_info.type == static_cast<std::uint8_t>(CapType::RecvNotification));

        // child_b[8] should now be null
        CapInfo b8_after{};
        std::int64_t res_b8_after = oz::CNodeHandle::root().identify(c2c_dest_move, &b8_after);
        bool b8_empty = (res_b8_after != 0);

        oz::sys_cap_delete(ret_slot);
        oz::sys_cap_delete(child_a);
        oz::sys_cap_delete(child_b);

        TEST_REPORT("KTEST", "Child-to-Child direct capability transfer via parent CPTR_ROOT",
                    copy_ok && move_ok && a_empty && b_ok);
        TEST_REPORT("KTEST", "Child-to-Parent capability retrieval via parent CPTR_ROOT",
                    ret_ok && ret_valid && b8_empty);
    }

    // 6. Intermediate CNode permission enforcement (READ for lookup, WRITE for dest)
    {
        std::uint32_t node_m = oz::sys_cnode_create(oz::CAP_RAM, 4);

        // Mint without READ (only WRITE)
        std::uint32_t node_no_read = oz::sys_cap_mint(node_m, CapRights::for_cnode(SlotRights::NONE, CommRights::NONE, ObjectRights::CNode::INSERT).raw());
        std::uint64_t path_no_read = oz::compose_cptr(node_no_read, 1, 4);
        CapInfo info_perm{};
        std::int64_t res_no_read = oz::CNodeHandle::root().identify(path_no_read, &info_perm);
        bool no_read_rejected = (res_no_read == SYS_ERR_PERM);

        // Mint without WRITE (only READ)
        std::uint32_t node_no_write = oz::sys_cap_mint(node_m, CapRights::for_cnode(SlotRights::NONE, CommRights::NONE, ObjectRights::CNode::LOOKUP).raw());
        std::uint64_t path_no_write = oz::compose_cptr(node_no_write, 2, 4);
        std::uint32_t dummy_notif = oz::sys_notification_create(oz::CAP_RAM);
        std::int64_t res_no_write = oz::sys_invoke(
            oz::CPTR_ROOT,
            static_cast<std::uint64_t>(oz::CNodeOp::Copy),
            path_no_write,
            oz::to_root_cptr(dummy_notif),
            static_cast<std::uint64_t>(oz::CapRights::ALL)
        );
        bool no_write_rejected = (res_no_write == SYS_ERR_PERM);

        oz::sys_cap_delete(dummy_notif);
        oz::sys_cap_delete(node_no_read);
        oz::sys_cap_delete(node_no_write);
        oz::sys_cap_delete(node_m);

        TEST_REPORT("KTEST", "Intermediate CNode permission enforcement (READ for lookup, WRITE for dest)",
                    no_read_rejected && no_write_rejected);
    }

    // 7. Intermediate node non-CNode type rejection (SYS_ERR_LOOKUP_NOT_CNODE)
    {
        std::uint32_t frame_obj = oz::sys_frame_alloc(oz::CAP_RAM, 1);
        std::uint64_t bad_type_cptr = oz::compose_cptr(frame_obj, 1, 4);
        CapInfo bad_info{};
        std::int64_t res_bad = oz::CNodeHandle::root().identify(bad_type_cptr, &bad_info);
        bool not_cnode_rejected = (res_bad == SYS_ERR_LOOKUP_NOT_CNODE);

        oz::sys_cap_delete(frame_obj);

        TEST_REPORT("KTEST", "Intermediate node non-CNode type rejection (SYS_ERR_LOOKUP_NOT_CNODE)",
                    not_cnode_rejected);
    }

    // 8. Multi-level CPtr edge cases and bounds validation
    {
        bool b_null = (oz::compose_cptr(oz::CPTR_NULL, 1, 12) == oz::CPTR_NULL);
        bool b_root_oob = (oz::compose_cptr(oz::CPTR_ROOT, 4096, 12) == oz::CPTR_NULL);
        bool b_raw_oob = (oz::compose_cptr(10, 16, 4) == oz::CPTR_NULL);
        bool b_bits_0 = (oz::compose_cptr(10, 1, 0) == oz::CPTR_NULL);
        bool b_bits_63 = (oz::compose_cptr(10, 1, 63) == oz::CPTR_NULL);
        std::uint64_t c60 = oz::encode_cptr(1, 60);
        bool b_depth_overflow = (oz::compose_cptr(c60, 5, 4) == oz::CPTR_NULL);

        std::int64_t res_null_invoke = oz::CNodeHandle::root().identify(oz::CPTR_NULL, nullptr);
        bool null_cptr_rejected = (res_null_invoke != 0);

        TEST_REPORT("KTEST", "Multi-level CPtr edge cases and bounds validation",
                    b_null && b_root_oob && b_raw_oob && b_bits_0 && b_bits_63 && b_depth_overflow && null_cptr_rejected);
    }
}

REGISTER_TEST_SUITE("cnode_cptr/cnode_receiver_scope_and_hierarchy", run_cnode_receiver_scope_and_hierarchy_tests);


static std::uint32_t g_cr_ep_cli = 0;
static std::uint32_t g_cr_ep_srv = 0;
static std::uint32_t g_cr_srv_recv_slot = 0;
static std::uint32_t g_cr_srv_reply_notif = 0;
static volatile bool g_cr_srv_got_msg = false;

static void cr_echo_reply_worker() {
    std::uint64_t recv_c = g_cr_srv_recv_slot ? oz::to_root_cptr(g_cr_srv_recv_slot) : oz::CPTR_NULL;
    std::uint64_t recv_rax = oz::pack_ipc_ctrl(oz::Syscall::Recv);
    auto req = oz::sys_invoke_ipc(recv_rax, g_cr_ep_srv, 0, 0, 0, 0, 0, 0, recv_c);
    if (req.code == 0 && req.rsi == 0xCAFE) {
        g_cr_srv_got_msg = true;
    }
    bool has_sc = (g_cr_srv_reply_notif != 0);
    std::uint64_t send_c = has_sc ? oz::to_root_cptr(g_cr_srv_reply_notif) : oz::CPTR_NULL;
    std::uint64_t rep_rax = oz::pack_ipc_ctrl(oz::Syscall::Reply, false,
                                              has_sc ? oz::IpcSendCapMode::COPY : oz::IpcSendCapMode::NONE);
    oz::sys_invoke_ipc(rep_rax, 0, 0xBEEF, 0, 0, 0, 0, send_c, 0);
    worker_exit();
}

void run_cnode_and_endpoint_rights_tests() {
    oz::sys_debug_print("\n\r--- 17. CPTR_ROOT Protection & CNode/SendEP Rights Alignment Tests ---\n\r");

    // 1. CPTR_ROOT protection on Delete / SetGuard, removed opcodes return SYS_ERR_INVALID, & Sub-CNode SetGuard
    {
        std::int64_t del_root = oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Delete), oz::CPTR_ROOT);
        std::uint32_t empty_s = oz::g_slot_allocator.allocate_one();
        clear_slot(empty_s);
        std::int64_t move_root = oz::sys_invoke(oz::CPTR_ROOT, 3ULL,
                                                oz::to_root_cptr(empty_s), oz::CPTR_ROOT);
        std::int64_t swap_root = oz::sys_invoke(oz::CPTR_ROOT, 7ULL,
                                                oz::CPTR_ROOT, oz::to_root_cptr(empty_s));
        std::int64_t guard_root = oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::SetGuard),
                                                 oz::CPTR_ROOT, 0, 0);

        std::uint32_t sub_cn = oz::sys_cnode_create(oz::CAP_RAM, 4);
        std::int64_t guard_sub_ok = oz::sys_invoke(sub_cn, static_cast<std::uint64_t>(oz::CNodeOp::SetGuard),
                                                   oz::CPTR_ROOT, 1, 2);
        std::int64_t guard_sub_reset = oz::sys_invoke(sub_cn, static_cast<std::uint64_t>(oz::CNodeOp::SetGuard),
                                                      oz::CPTR_ROOT, 0, 0);

        // Place target_sub inside a parent CNode minted with LOOKUP|INSERT (no REMOVE)
        std::uint32_t parent_full = oz::sys_cnode_create(oz::CAP_RAM, 4);
        std::uint32_t target_sub = oz::sys_cnode_create(oz::CAP_RAM, 4);
        oz::sys_cspace_cap_insert(parent_full, 0, target_sub, oz::CapRights::ALL.raw(), 4);
        std::uint32_t parent_no_rm = oz::sys_cap_mint(
            parent_full, oz::CapRights::for_cnode(
                oz::SlotRights::ALL, oz::CommRights::NONE,
                oz::ObjectRights::CNode::LOOKUP | oz::ObjectRights::CNode::INSERT).raw());
        std::uint64_t target_via_no_rm = oz::compose_cptr(parent_no_rm, 0, 4);
        std::int64_t guard_sub_perm = oz::sys_invoke(target_via_no_rm, static_cast<std::uint64_t>(oz::CNodeOp::SetGuard),
                                                     oz::CPTR_ROOT, 1, 2);

        oz::sys_cap_delete(parent_no_rm);
        oz::sys_cap_delete(target_sub);
        oz::sys_cap_delete(parent_full);
        oz::sys_cap_delete(sub_cn);
        oz::g_slot_allocator.free(empty_s);

        TEST_REPORT("KTEST", "CPTR_ROOT protected from Delete/SetGuard, Move/Swap invalid & Sub-CNode SetGuard",
                    del_root == SYS_ERR_PERM && move_root == SYS_ERR_INVALID &&
                    swap_root == SYS_ERR_INVALID && guard_root == SYS_ERR_PERM &&
                    guard_sub_ok == 0 && guard_sub_reset == 0 && guard_sub_perm == SYS_ERR_PERM);
    }

    // 2. LOOKUP-only & INSERT-only CNode strict rights enforcement
    {
        std::uint32_t cn_full = oz::sys_cnode_create(oz::CAP_RAM, 4);
        std::uint32_t notif = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t sub_child = oz::sys_cnode_create(oz::CAP_RAM, 4);
        oz::sys_cspace_cap_insert(cn_full, 0, notif, oz::CapRights::ALL.raw(), 4);
        oz::sys_cspace_cap_insert(cn_full, 3, sub_child, oz::CapRights::ALL.raw(), 4);

        std::uint32_t cn_lookup = oz::sys_cap_mint(
            cn_full, oz::CapRights::for_cnode(oz::SlotRights::ALL, oz::CommRights::NONE, oz::ObjectRights::CNode::LOOKUP).raw());
        std::uint32_t cn_insert = oz::sys_cap_mint(
            cn_full, oz::CapRights::for_cnode(oz::SlotRights::ALL, oz::CommRights::NONE, oz::ObjectRights::CNode::INSERT).raw());
        std::uint32_t cn_lookup_insert = oz::sys_cap_mint(
            cn_full, oz::CapRights::for_cnode(
                oz::SlotRights::ALL, oz::CommRights::NONE,
                oz::ObjectRights::CNode::LOOKUP | oz::ObjectRights::CNode::INSERT).raw());

        std::uint32_t ep_recv = oz::sys_retype_recv_endpoint(oz::CAP_RAM);

        // LOOKUP-only CNode rejects Derive / Copy / CreateSendEndpoint / IOPortOp::Create
        std::int64_t d_res = oz::CNodeHandle::borrow(cn_lookup).derive_slot(
            oz::encode_cptr(0, 4), oz::compose_cptr(cn_lookup, 1, 4), oz::CapRights::ALL.raw());
        std::int64_t c_res = oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Copy),
                                            oz::compose_cptr(cn_lookup, 1, 4), oz::to_root_cptr(notif), oz::CapRights::ALL.raw());
        std::int64_t se_res = oz::RecvEndpointHandle::borrow(oz::to_root_cptr(ep_recv)).create_send_endpoint(
            oz::compose_cptr(cn_lookup, 2, 4), oz::CapRights::ALL, 0, 0);
        std::int64_t io_res = oz::IOPortHandle::from(oz::CAP_ROOT_IOPORT).create(
            0x80, 1, oz::compose_cptr(cn_lookup, 4, 4));

        // Put a cap via LOOKUP|INSERT (no REMOVE) into slot 5, then verify Delete and SetGuard are rejected
        std::int64_t ins_ok = oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Copy),
                                             oz::compose_cptr(cn_lookup_insert, 5, 4), oz::to_root_cptr(notif), oz::CapRights::ALL.raw());
        std::int64_t del_no_rm = oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Delete),
                                                oz::compose_cptr(cn_lookup_insert, 5, 4));
        std::int64_t guard_no_rm = oz::sys_invoke(cn_lookup_insert, static_cast<std::uint64_t>(oz::CNodeOp::SetGuard),
                                                  oz::encode_cptr(3, 4), 0, 0);

        oz::sys_cap_delete(ep_recv);
        oz::sys_cap_delete(cn_lookup_insert);
        oz::sys_cap_delete(cn_insert);
        oz::sys_cap_delete(cn_lookup);
        oz::sys_cap_delete(sub_child);
        oz::sys_cap_delete(notif);
        oz::sys_cap_delete(cn_full);

        TEST_REPORT("KTEST", "CNode LOOKUP-only and INSERT-only rights strictly enforced",
                    d_res == SYS_ERR_PERM && c_res == SYS_ERR_PERM &&
                    se_res == SYS_ERR_PERM && io_res == SYS_ERR_PERM &&
                    ins_ok == 0 && del_no_rm == SYS_ERR_PERM && guard_no_rm == SYS_ERR_PERM);
    }

    // 3. SendEndpoint for_endpoint(ALL, NONE) message-only Call succeeds & GRANT_REPLY allows Reply Cap
    {
        std::uint32_t ep_cli = 0, ep_srv = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_cli, &ep_srv);

        std::uint32_t send_msg_only = oz::sys_cap_mint(
            ep_cli, oz::CapRights::for_endpoint(oz::SlotRights::ALL, oz::CommRights::NONE).raw());
        std::uint32_t send_grant_reply = oz::sys_cap_mint(
            ep_cli, oz::CapRights::for_endpoint(oz::SlotRights::ALL, oz::CommRights::GRANT_REPLY).raw());

        // (a) Cap Call on CommRights::NONE rejects with SYS_ERR_PERM
        std::uint32_t tmp_notif = oz::sys_notification_create(oz::CAP_RAM);
        std::uint64_t cap_call_rax = oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY);
        auto cap_call_res = oz::sys_invoke_ipc(cap_call_rax, send_msg_only, 1, 0, 0, 0, 0, oz::to_root_cptr(tmp_notif), 0);

        // (b) Message-only Call on CommRights::NONE succeeds
        g_cr_ep_cli = send_msg_only;
        g_cr_ep_srv = ep_srv;
        g_cr_srv_recv_slot = 0;
        g_cr_srv_reply_notif = 0;
        g_cr_srv_got_msg = false;

        std::uint32_t wtcb = ktest_make_worker(cr_echo_reply_worker, 0x70040C000000ULL);
        std::uint32_t wbat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(wtcb, wbat);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, wbat, 50000);

        auto msg_ok_res = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Call),
                                             send_msg_only, 0xCAFE, 0, 0, 0, 0);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, wbat, 50000);
        oz::sys_cap_delete(wtcb);
        oz::sys_cap_delete(wbat);

        // (c) GRANT_REPLY-only SendEndpoint permits Reply Cap transfer
        std::uint32_t cli_recv_slot = oz::g_slot_allocator.allocate_one();
        clear_slot(cli_recv_slot);
        g_cr_srv_reply_notif = tmp_notif;
        g_cr_srv_got_msg = false;

        std::uint32_t wtcb2 = ktest_make_worker(cr_echo_reply_worker, 0x70040D000000ULL);
        std::uint32_t wbat2 = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(wtcb2, wbat2);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, wbat2, 50000);

        std::uint64_t gr_call_rax = oz::pack_ipc_ctrl(oz::Syscall::Call);
        auto gr_res = oz::sys_invoke_ipc(gr_call_rax, send_grant_reply, 0xCAFE, 0, 0, 0, 0, 0, oz::to_root_cptr(cli_recv_slot));
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, wbat2, 50000);
        oz::sys_cap_delete(wtcb2);
        oz::sys_cap_delete(wbat2);

        bool got_reply_cap = (gr_res.code == 0 && gr_res.has_cap && ktest_notif_signal(cli_recv_slot, 1) == 0);

        oz::sys_cap_delete(cli_recv_slot);
        oz::sys_cap_delete(tmp_notif);
        oz::sys_cap_delete(send_msg_only);
        oz::sys_cap_delete(send_grant_reply);
        oz::sys_cap_delete(ep_cli);
        oz::sys_cap_delete(ep_srv);

        TEST_REPORT("KTEST", "SendEndpoint for_endpoint(NONE) allows msg Call & GRANT_REPLY allows Reply Cap",
                    cap_call_res.code == SYS_ERR_PERM && msg_ok_res.code == 0 &&
                    msg_ok_res.rsi == 0xBEEF && g_cr_srv_got_msg && got_reply_cap);
    }

    // 4. RecvEndpointOp::BindNotification / UnbindNotification rights verification
    {
        std::uint32_t ep_recv = oz::sys_retype_recv_endpoint(oz::CAP_RAM);
        std::uint32_t ep_ro = oz::sys_cap_mint(
            ep_recv, oz::CapRights::for_recv_endpoint(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::RecvEndpoint::RECV).raw());
        std::uint32_t notif = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t notif_send = oz::sys_notification_create_sender(notif);

        int bind_ep_ro = oz::sys_recv_endpoint_bind_notification(ep_ro, notif_send, 1);
        int unbind_ep_ro = oz::sys_recv_endpoint_unbind_notification(oz::to_root_cptr(ep_ro));
        int bind_notif_ro = oz::sys_recv_endpoint_bind_notification(ep_recv, notif, 1); // RecvNotification rejected
        int bind_ok = oz::sys_recv_endpoint_bind_notification(ep_recv, notif_send, 1);
        int unbind_ok = oz::sys_recv_endpoint_unbind_notification(oz::to_root_cptr(ep_recv));

        oz::sys_cap_delete(notif_send);
        oz::sys_cap_delete(notif);
        oz::sys_cap_delete(ep_ro);
        oz::sys_cap_delete(ep_recv);

        TEST_REPORT("KTEST", "RecvEndpoint BindNotification/UnbindNotification enforce WRITE rights",
                    bind_ep_ro == SYS_ERR_PERM && unbind_ep_ro == SYS_ERR_PERM &&
                    bind_notif_ro == SYS_ERR_INVALID_TYPE && bind_ok == 0 && unbind_ok == 0);
    }
}

REGISTER_TEST_SUITE("cnode_cptr/cnode_and_endpoint_rights", run_cnode_and_endpoint_rights_tests);


// =============================================================================
// 26. Kernel Invocation r12/r13 Unification & Pointer-Free ABI Tests (Milestone 11)
// =============================================================================
static volatile std::uint32_t g_m11_ep_srv = 0;
static volatile std::uint32_t g_m11_real_pt = 0;
static volatile std::uint32_t g_m11_real_tcb = 0;
static volatile std::uint32_t g_m11_real_ram = 0;
static volatile std::uint32_t g_m11_real_recvep = 0;
static volatile std::uint32_t g_m11_real_notif = 0;
static volatile std::uint32_t g_m11_srv_recv_slot = 0;
static volatile std::uint32_t g_m11_srv_out_slot = 0;
static char g_m11_proxy_log_buf[40]{};
static volatile std::size_t g_m11_proxy_log_len = 0;

enum M11ProxyKind : std::uint64_t {
    M11_PROXY_PT     = 1,
    M11_PROXY_TCB    = 2,
    M11_PROXY_RAM    = 3,
    M11_PROXY_RECVEP = 4,
    M11_PROXY_DERIVE = 5,
    M11_PROXY_CNODE  = 6,
};

static void m11_proxy_server_worker() {
    auto recv_raw = [&](std::uint64_t recv_cptr) {
        return oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv), g_m11_ep_srv,
                                  0, 0, 0, 0, 0, 0, recv_cptr);
    };
    auto reply_recv_raw = [&](std::int64_t status, std::uint64_t rdx_val, std::uint64_t r10_val,
                              std::uint64_t reply_cap_cptr, oz::IpcSendCapMode rep_mode,
                              std::uint64_t next_recv_cptr) {
        return oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::ReplyRecv, false, rep_mode),
                                  g_m11_ep_srv,
                                  static_cast<std::uint64_t>(status),
                                  rdx_val, r10_val, 0, 0,
                                  reply_cap_cptr, next_recv_cptr);
    };

    std::uint64_t in_cptr = oz::to_root_cptr(g_m11_srv_recv_slot);
    std::uint64_t out_cptr = oz::to_root_cptr(g_m11_srv_out_slot);
    auto req = recv_raw(in_cptr);

    while (req.code == 0) {
        std::int64_t status = oz::SYS_ERR_INVALID;
        std::uint64_t out_rdx = 0;
        std::uint64_t out_r10 = 0;
        bool attach_out = false;

        if (req.badge == M11_PROXY_PT && req.rsi == static_cast<std::uint64_t>(oz::PTOp::MapFrame)) {
            if (req.has_cap) {
                status = oz::PageTableHandle::borrow(g_m11_real_pt).map_frame(
                    req.rdx, g_m11_srv_recv_slot, req.r8, req.r10);
                oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Delete), in_cptr);
            }
        } else if (req.badge == M11_PROXY_TCB) {
            if (req.rsi == static_cast<std::uint64_t>(oz::TCBOp::SetCSpace)) {
                if (req.has_cap) {
                    status = oz::TCBHandle::borrow(g_m11_real_tcb).set_cspace(g_m11_srv_recv_slot);
                    oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Delete), in_cptr);
                }
            } else if (req.rsi == static_cast<std::uint64_t>(oz::TCBOp::SetVSpace)) {
                if (req.has_cap) {
                    status = oz::TCBHandle::borrow(g_m11_real_tcb).set_vspace(g_m11_srv_recv_slot);
                    oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Delete), in_cptr);
                }
            } else if (req.rsi == static_cast<std::uint64_t>(oz::TCBOp::SetContext)) {
                status = oz::TCBHandle::borrow(g_m11_real_tcb).set_context(req.rdx, req.r10);
            } else if (req.rsi == static_cast<std::uint64_t>(oz::TCBOp::BindSchedNode)) {
                if (req.has_cap) {
                    status = oz::TCBHandle::borrow(g_m11_real_tcb).bind_sched_node(g_m11_srv_recv_slot);
                    oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Delete), in_cptr);
                } else {
                    status = oz::TCBHandle::borrow(g_m11_real_tcb).bind_sched_node(0);
                }
            }
        } else if (req.badge == M11_PROXY_RAM && req.rsi == static_cast<std::uint64_t>(oz::RamOp::Retype)) {
            status = oz::RamHandle::borrow(g_m11_real_ram).retype(
                static_cast<oz::ObjectType>(req.rdx), req.r10, out_cptr);
            if (status == 0) attach_out = true;
        } else if (req.badge == M11_PROXY_RECVEP &&
                   req.rsi == static_cast<std::uint64_t>(oz::RecvEndpointOp::CreateSendEndpoint)) {
            status = oz::RecvEndpointHandle::borrow(oz::to_root_cptr(g_m11_real_recvep)).create_send_endpoint(
                out_cptr, oz::CapRights::from_raw(static_cast<std::uint32_t>(req.rdx)), req.r10, req.r8);
            if (status == 0) attach_out = true;
        } else if (req.badge == M11_PROXY_DERIVE && req.rsi == static_cast<std::uint64_t>(oz::GENERIC_OP_DERIVE)) {
            if (req.has_cap) {
                status = oz::CapHandle::borrow(oz::to_root_cptr(g_m11_real_notif)).derive(
                    out_cptr, static_cast<std::uint32_t>(req.rdx), req.r10, in_cptr);
                oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Delete), in_cptr);
            } else {
                status = oz::CapHandle::borrow(oz::to_root_cptr(g_m11_real_notif)).derive(
                    out_cptr, static_cast<std::uint32_t>(req.rdx), req.r10, 0);
            }
            if (status == 0) attach_out = true;
        } else if (req.badge == M11_PROXY_CNODE) {
            if (req.rsi == static_cast<std::uint64_t>(oz::CNodeOp::Identify)) {
                auto id_res = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Call),
                                                 oz::CPTR_ROOT,
                                                 static_cast<std::uint64_t>(oz::CNodeOp::Identify),
                                                 req.rdx);
                status = (id_res.code < 0) ? id_res.code : static_cast<std::int64_t>(id_res.rsi);
                out_rdx = id_res.rdx;
                out_r10 = id_res.r10;
            } else if (req.rsi == static_cast<std::uint64_t>(oz::CNodeOp::Write)) {
                if (req.rdx > 32) {
                    status = oz::SYS_ERR_INVALID;
                } else {
                    std::uint64_t w[4] = {req.r10, req.r8, req.r9, req.r12};
                    g_m11_proxy_log_len = req.rdx;
                    for (std::size_t i = 0; i < req.rdx; ++i) {
                        g_m11_proxy_log_buf[i] = static_cast<char>((w[i / 8] >> ((i % 8) * 8)) & 0xFFULL);
                    }
                    g_m11_proxy_log_buf[req.rdx] = '\0';
                    status = 0;
                }
            }
        } else {
            if (req.has_cap) {
                oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Delete), in_cptr);
            }
            status = oz::SYS_ERR_INVALID;
        }

        req = reply_recv_raw(status, out_rdx, out_r10,
                             attach_out ? out_cptr : 0ULL,
                             attach_out ? oz::IpcSendCapMode::COPY_DELETE : oz::IpcSendCapMode::NONE,
                             in_cptr);
    }
    worker_exit();
}

static void m11_dummy_tcb_target() {
    worker_exit();
}

static void run_kernel_invocation_unification_tests() {
    oz::sys_debug_print("\n\r--- 26. Kernel Invocation r12/r13 Unification & Pointer-Free ABI Tests (Milestone 11) ---\n\r");

    // 1. Identical Client Code Transparent Emulation (Real Kernel Objects vs SendEndpoint Virtual Proxy)
    {
        std::uint32_t frame = oz::sys_frame_alloc(oz::CAP_RAM, 1);
        std::uint32_t pt = oz::sys_pagetable_alloc(oz::CAP_RAM, 1);
        std::uint32_t ram = oz::sys_ram_slice(oz::CAP_RAM, 16);
        std::uint32_t recvep = oz::sys_retype_recv_endpoint(oz::CAP_RAM);
        std::uint32_t base_notif = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t sched = oz::sys_sched_node_create(oz::CAP_RAM);

        auto run_client_sequence = [&](std::uint64_t h_pt, std::uint64_t h_tcb, std::uint64_t h_ram,
                                       std::uint64_t h_rep, std::uint64_t h_deriv, std::uint64_t h_cnode,
                                       std::uint32_t id_target_slot, std::uint32_t parent_notif_slot) -> bool {
            std::int64_t r_map = oz::PageTableHandle::borrow(h_pt).map_frame(5, oz::to_root_cptr(frame), 0x03, 0);
            std::int64_t r_cs  = oz::TCBHandle::borrow(h_tcb).set_cspace(oz::CAP_SELF_CSPACE);
            std::int64_t r_vs  = oz::TCBHandle::borrow(h_tcb).set_vspace(oz::CAP_SELF_VSPACE);
            std::int64_t r_ctx = oz::TCBHandle::borrow(h_tcb).set_context(
                reinterpret_cast<std::uint64_t>(m11_dummy_tcb_target), 0x700800004000ULL);
            std::int64_t r_bb1 = oz::TCBHandle::borrow(h_tcb).bind_sched_node(sched);
            std::int64_t r_bb0 = oz::TCBHandle::borrow(h_tcb).bind_sched_node(0);

            std::uint32_t s_fr = oz::g_slot_allocator.allocate_one();
            std::uint32_t s_se = oz::g_slot_allocator.allocate_one();
            std::uint32_t s_d1 = oz::g_slot_allocator.allocate_one();
            std::uint32_t s_d2 = oz::g_slot_allocator.allocate_one();
            clear_slot(s_fr);
            clear_slot(s_se);
            clear_slot(s_d1);
            clear_slot(s_d2);

            std::int64_t r_ret = oz::RamHandle::borrow(h_ram).retype(oz::ObjectType::Frame, 1, s_fr);
            std::int64_t r_cse = oz::RecvEndpointHandle::borrow(h_rep).create_send_endpoint(s_se, oz::CapRights::ALL, 0x321, 0);
            std::uint32_t d1_rights = oz::CapRights::for_recv_notification(oz::SlotRights::ALL, oz::CommRights::ALL, oz::ObjectRights::RecvNotification::WAIT).raw();
            std::uint32_t d2_rights = oz::CapRights::for_send_notification(oz::SlotRights::ALL, oz::CommRights::ALL).raw();
            std::int64_t r_d1  = oz::CapHandle::borrow(h_deriv).derive(s_d1, d1_rights, 0, 0);
            std::uint32_t parent_send_slot = oz::sys_notification_create_sender(parent_notif_slot);
            auto res_d2 = oz::sys_invoke_ipc(
                oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::NONE),
                oz::to_root_cptr(parent_send_slot),
                static_cast<std::uint64_t>(oz::GENERIC_OP_DERIVE),
                d2_rights,
                0x11ULL,
                0, 0,
                0,
                oz::to_root_cptr(s_d2));
            std::int64_t r_d2 = (res_d2.code < 0) ? res_d2.code : static_cast<std::int64_t>(res_d2.rsi);
            oz::sys_cap_delete(parent_send_slot);

            oz::CapInfo id_info{};
            std::int64_t r_id = oz::CNodeHandle::borrow(h_cnode).identify(oz::to_root_cptr(id_target_slot), &id_info);
            static constexpr const char MSG32[] = "0123456789ABCDEF0123456789abcdef";
            std::int64_t r_wr = oz::CNodeHandle::borrow(h_cnode).write(MSG32, 32);
            auto res_wr_bad = oz::sys_invoke_ipc(
                oz::pack_ipc_ctrl(oz::Syscall::Call),
                h_cnode,
                static_cast<std::uint64_t>(oz::CNodeOp::Write),
                33ULL, 0, 0, 0, 0, 0);
            std::int64_t r_wr_bad = (res_wr_bad.code < 0) ? res_wr_bad.code : static_cast<std::int64_t>(res_wr_bad.rsi);

            bool frame_works = (oz::sys_frame_size(s_fr) == 4096);
            bool ep_works    = (oz::sys_call_ext(s_se, nullptr, nullptr, oz::IPC_FLAG_NONBLOCK, 0) == oz::SYS_ERR_WOULDBLOCK);
            bool d1_works    = (oz::sys_notification_poll(s_d1, nullptr) == oz::SYS_ERR_WOULDBLOCK &&
                                oz::sys_notification_signal(s_d1, 1) == oz::SYS_ERR_INVALID);
            bool d2_works    = (oz::sys_notification_signal(s_d2, 0x22) == 0);
            std::uint64_t badge = 0;
            bool poll_ok     = (oz::sys_notification_poll(base_notif, &badge) == 0 && badge == 0x11);

            oz::sys_cap_delete(s_fr);
            oz::sys_cap_delete(s_se);
            oz::sys_cap_delete(s_d1);
            oz::sys_cap_delete(s_d2);

            return (r_map == 0 && r_cs == 0 && r_vs == 0 && r_ctx == 0 && r_bb1 == 0 && r_bb0 == 0 &&
                    r_ret == 0 && r_cse == 0 && r_d1 == 0 && r_d2 == 0 && res_d2.has_cap &&
                    r_id == 0 && id_info.type == static_cast<std::uint8_t>(oz::CapType::Frame) && id_info.size == 4096 &&
                    r_wr == 0 && r_wr_bad == oz::SYS_ERR_INVALID &&
                    frame_works && ep_works && d1_works && d2_works && poll_ok);
        };

        std::uint32_t parent_notif_copy = oz::g_slot_allocator.allocate_one();
        oz::sys_cap_copy(parent_notif_copy, base_notif, oz::CapRights::ALL.raw());

        // Run A: Direct real kernel objects
        std::uint32_t tcb_direct = oz::sys_tcb_create(oz::CAP_RAM);
        bool direct_ok = run_client_sequence(
            oz::to_root_cptr(pt), oz::to_root_cptr(tcb_direct), oz::to_root_cptr(ram),
            oz::to_root_cptr(recvep), oz::to_root_cptr(base_notif), oz::CPTR_ROOT, frame, parent_notif_copy);
        oz::sys_cap_delete(tcb_direct);

        // Run B: Same exact client sequence through SendEndpoint virtual proxy!
        std::uint32_t ep_cli = 0, ep_srv = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_cli, &ep_srv);
        std::uint32_t tcb_proxied = oz::sys_tcb_create(oz::CAP_RAM);
        std::uint32_t srv_recv_slot = oz::g_slot_allocator.allocate_one();
        std::uint32_t srv_out_slot = oz::g_slot_allocator.allocate_one();
        clear_slot(srv_recv_slot);
        clear_slot(srv_out_slot);

        g_m11_ep_srv = ep_srv;
        g_m11_real_pt = pt;
        g_m11_real_tcb = tcb_proxied;
        g_m11_real_ram = ram;
        g_m11_real_recvep = recvep;
        g_m11_real_notif = base_notif;
        g_m11_srv_recv_slot = srv_recv_slot;
        g_m11_srv_out_slot = srv_out_slot;
        g_m11_proxy_log_len = 0;

        std::uint32_t srv_tcb = ktest_make_worker(m11_proxy_server_worker, 0x700801000000ULL);
        std::uint32_t srv_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(srv_tcb, srv_bat);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);

        // Unmap pt entry 5 from earlier direct test before proxy repeats MapFrame(5)
        oz::PageTableHandle::borrow(oz::to_root_cptr(pt)).unmap(5);

        std::uint32_t v_pt     = oz::sys_cap_mint(ep_cli, oz::CapRights::ALL.raw(), M11_PROXY_PT);
        std::uint32_t v_tcb    = oz::sys_cap_mint(ep_cli, oz::CapRights::ALL.raw(), M11_PROXY_TCB);
        std::uint32_t v_ram    = oz::sys_cap_mint(ep_cli, oz::CapRights::ALL.raw(), M11_PROXY_RAM);
        std::uint32_t v_rep    = oz::sys_cap_mint(ep_cli, oz::CapRights::ALL.raw(), M11_PROXY_RECVEP);
        std::uint32_t v_deriv  = oz::sys_cap_mint(ep_cli, oz::CapRights::ALL.raw(), M11_PROXY_DERIVE);
        std::uint32_t v_cnode  = oz::sys_cap_mint(ep_cli, oz::CapRights::ALL.raw(), M11_PROXY_CNODE);

        bool proxy_ok = run_client_sequence(
            oz::to_root_cptr(v_pt), oz::to_root_cptr(v_tcb), oz::to_root_cptr(v_ram),
            oz::to_root_cptr(v_rep), oz::to_root_cptr(v_deriv), oz::to_root_cptr(v_cnode), frame, parent_notif_copy);
        oz::sys_cap_delete(parent_notif_copy);

        oz::sys_cap_delete(v_cnode);
        oz::sys_cap_delete(v_deriv);
        oz::sys_cap_delete(v_rep);
        oz::sys_cap_delete(v_ram);
        oz::sys_cap_delete(v_tcb);
        oz::sys_cap_delete(v_pt);

        bool proxy_log_ok = (g_m11_proxy_log_len == 32);
        for (std::size_t i = 0; i < 32 && proxy_log_ok; ++i) {
            if (g_m11_proxy_log_buf[i] != "0123456789ABCDEF0123456789abcdef"[i]) {
                proxy_log_ok = false;
            }
        }

        oz::sys_cap_revoke(ep_srv);
        oz::sys_cap_delete(ep_srv);
        oz::sys_cap_delete(ep_cli);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);
        oz::sys_cap_revoke(srv_bat);
        oz::sys_cap_delete(srv_bat);
        oz::sys_cap_delete(srv_tcb);
        oz::g_slot_allocator.free(srv_recv_slot);
        oz::g_slot_allocator.free(srv_out_slot);
        oz::sys_cap_delete(tcb_proxied);
        oz::sys_cap_delete(sched);
        oz::sys_cap_delete(base_notif);
        oz::sys_cap_delete(recvep);
        oz::sys_cap_delete(ram);
        oz::sys_cap_delete(pt);
        oz::sys_cap_delete(frame);

        TEST_REPORT("KTEST", "Unified ABI: identical client code works on Real Objects & SendEndpoint Proxy",
                    direct_ok && proxy_ok && proxy_log_ok);
    }

    // 2. Unified GRANT & DUPLICATE Tier-1 symmetry (Real Objects & SendEndpoint) + CapMode::NONE unbind exemption
    {
        std::uint32_t pt = oz::sys_pagetable_alloc(oz::CAP_RAM, 1);
        std::uint32_t pt_nogrant = oz::sys_cap_mint(
            pt,
            oz::CapRights::for_pagetable(oz::SlotRights::ALL, oz::CommRights::NONE, oz::ObjectRights::PageTable::ALL).raw());
        std::uint32_t frame = oz::sys_frame_alloc(oz::CAP_RAM, 1);
        std::uint32_t frame_nogrant = oz::sys_cap_mint(
            frame,
            oz::CapRights::for_frame(oz::SlotRights::ALL, oz::CommRights::NONE, oz::ObjectRights::Memory::READ).raw());
        std::uint32_t frame_nodup = oz::sys_cap_mint(
            frame,
            oz::CapRights::for_frame(oz::SlotRights::REVOKE, oz::CommRights::GRANT, oz::ObjectRights::Memory::READ).raw());

        std::uint32_t tcb = oz::sys_tcb_create(oz::CAP_RAM);
        std::uint32_t tcb_nogrant = oz::sys_cap_mint(
            tcb,
            oz::CapRights::for_tcb(oz::SlotRights::ALL, oz::CommRights::NONE, oz::ObjectRights::Tcb::ALL).raw());
        std::uint32_t bat = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t bat_nogrant = oz::sys_cap_mint(
            bat,
            oz::CapRights::for_sched_node(oz::SlotRights::ALL, oz::CommRights::NONE, oz::ObjectRights::SchedNode::ALL).raw());
        std::uint32_t bat_nodup = oz::sys_cap_mint(
            bat,
            oz::CapRights::for_sched_node(oz::SlotRights::REVOKE, oz::CommRights::GRANT, oz::ObjectRights::SchedNode::ALL).raw());

        std::uint32_t ep_cli = 0, ep_srv = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_cli, &ep_srv,
                                oz::ChannelMode::CALL_NONBLOCK, oz::ChannelMode::BLOCKING);
        std::uint32_t ep_cli_nogrant = oz::sys_cap_mint(
            ep_cli,
            oz::CapRights::for_endpoint(oz::SlotRights::ALL, oz::CommRights::NONE).raw());

        const std::uint64_t copy_ctrl = oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY);

        // (a) Non-GRANT input Cap rejected at Tier-1 on BOTH Real Objects & SendEndpoint
        auto real_map_nogrant = oz::sys_invoke_ipc(
            copy_ctrl, oz::to_root_cptr(pt), static_cast<std::uint64_t>(oz::PTOp::MapFrame),
            0, 0, 0, 0, oz::to_root_cptr(frame_nogrant), 0);
        auto real_bat_nogrant = oz::sys_invoke_ipc(
            copy_ctrl, oz::to_root_cptr(tcb), static_cast<std::uint64_t>(oz::TCBOp::BindSchedNode),
            0, 0, 0, 0, oz::to_root_cptr(bat_nogrant), 0);
        auto proxy_map_nogrant = oz::sys_invoke_ipc(
            copy_ctrl, oz::to_root_cptr(ep_cli), static_cast<std::uint64_t>(oz::PTOp::MapFrame),
            0, 0, 0, 0, oz::to_root_cptr(frame_nogrant), 0);
        auto proxy_bat_nogrant = oz::sys_invoke_ipc(
            copy_ctrl, oz::to_root_cptr(ep_cli), static_cast<std::uint64_t>(oz::TCBOp::BindSchedNode),
            0, 0, 0, 0, oz::to_root_cptr(bat_nogrant), 0);

        // (b) Non-GRANT receiver rejected at Tier-1 when CapMode != NONE on BOTH Real Objects & SendEndpoint
        auto real_recv_pt_nogrant = oz::sys_invoke_ipc(
            copy_ctrl, oz::to_root_cptr(pt_nogrant), static_cast<std::uint64_t>(oz::PTOp::MapFrame),
            0, 0, 0, 0, oz::to_root_cptr(frame), 0);
        auto real_recv_tcb_nogrant = oz::sys_invoke_ipc(
            copy_ctrl, oz::to_root_cptr(tcb_nogrant), static_cast<std::uint64_t>(oz::TCBOp::BindSchedNode),
            0, 0, 0, 0, oz::to_root_cptr(bat), 0);
        auto proxy_recv_nogrant = oz::sys_invoke_ipc(
            copy_ctrl, oz::to_root_cptr(ep_cli_nogrant), static_cast<std::uint64_t>(oz::PTOp::MapFrame),
            0, 0, 0, 0, oz::to_root_cptr(frame), 0);

        // (c) !DUPLICATE (with GRANT) input Cap rejected at Tier-1 on BOTH Real Objects & SendEndpoint
        auto real_map_nodup = oz::sys_invoke_ipc(
            copy_ctrl, oz::to_root_cptr(pt), static_cast<std::uint64_t>(oz::PTOp::MapFrame),
            0, 0, 0, 0, oz::to_root_cptr(frame_nodup), 0);
        auto real_bat_nodup = oz::sys_invoke_ipc(
            copy_ctrl, oz::to_root_cptr(tcb), static_cast<std::uint64_t>(oz::TCBOp::BindSchedNode),
            0, 0, 0, 0, oz::to_root_cptr(bat_nodup), 0);
        auto proxy_map_nodup = oz::sys_invoke_ipc(
            copy_ctrl, oz::to_root_cptr(ep_cli), static_cast<std::uint64_t>(oz::PTOp::MapFrame),
            0, 0, 0, 0, oz::to_root_cptr(frame_nodup), 0);

        // (d) Non-GRANT receiver with CapMode::NONE unbind succeeds
        int bind_ok = oz::sys_tcb_bind_sched_node(tcb, bat);
        int unbind_nogrant_ok = oz::sys_tcb_bind_sched_node(tcb_nogrant, 0);

        oz::sys_cap_delete(ep_cli_nogrant);
        oz::sys_cap_delete(ep_cli);
        oz::sys_cap_delete(ep_srv);
        oz::sys_cap_delete(bat_nodup);
        oz::sys_cap_delete(bat_nogrant);
        oz::sys_cap_delete(bat);
        oz::sys_cap_delete(tcb_nogrant);
        oz::sys_cap_delete(tcb);
        oz::sys_cap_delete(frame_nodup);
        oz::sys_cap_delete(frame_nogrant);
        oz::sys_cap_delete(frame);
        oz::sys_cap_delete(pt_nogrant);
        oz::sys_cap_delete(pt);

        TEST_REPORT("KTEST", "Unified GRANT/DUPLICATE Tier-1 enforcement symmetric across Real Objects & SendEndpoint",
                    real_map_nogrant.code == oz::SYS_ERR_PERM && real_bat_nogrant.code == oz::SYS_ERR_PERM &&
                    proxy_map_nogrant.code == oz::SYS_ERR_PERM && proxy_bat_nogrant.code == oz::SYS_ERR_PERM &&
                    real_recv_pt_nogrant.code == oz::SYS_ERR_PERM && real_recv_tcb_nogrant.code == oz::SYS_ERR_PERM &&
                    proxy_recv_nogrant.code == oz::SYS_ERR_PERM &&
                    real_map_nodup.code == oz::SYS_ERR_PERM && real_bat_nodup.code == oz::SYS_ERR_PERM &&
                    proxy_map_nodup.code == oz::SYS_ERR_PERM &&
                    bind_ok == 0 && unbind_nogrant_ok == 0);
    }

    // 3. Tier 1 / Tier 2 error symmetry, r13 output guards & r12 zeroing anti-leak
    {
        std::uint32_t occ = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t cnode_full = oz::sys_cnode_create(oz::CAP_RAM, 4);
        std::uint32_t cnode_ro = oz::sys_cap_mint(
            cnode_full, oz::CapRights::for_cnode(oz::SlotRights::ALL, oz::CommRights::NONE, oz::ObjectRights::CNode::LOOKUP).raw());
        std::uint32_t recvep = oz::sys_retype_recv_endpoint(oz::CAP_RAM);
        std::uint32_t sendep = oz::g_slot_allocator.allocate_one();
        oz::sys_recv_endpoint_create_sender(recvep, sendep, oz::CapRights::ALL, 0, 0);

        // Tier 1 failures on output r13 (with r12 input untouched on Tier 1 error)
        std::uint64_t s_cptr = oz::to_root_cptr(sendep);
        auto t1_occ = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY_REVOKE),
            recvep, static_cast<std::uint64_t>(oz::RecvEndpointOp::DeriveSendEndpoint),
            oz::CapRights::ALL.raw(), 0, 0, 0, s_cptr, oz::to_root_cptr(occ));
        auto t1_no_ins = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call),
            oz::CAP_RAM, static_cast<std::uint64_t>(oz::RamOp::Retype),
            static_cast<std::uint64_t>(oz::ObjectType::Frame), 1, 0, 0, 0,
            oz::compose_cptr(cnode_ro, 1, 4));
        auto t1_root = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call),
            oz::CAP_RAM, static_cast<std::uint64_t>(oz::RamOp::Retype),
            static_cast<std::uint64_t>(oz::ObjectType::Frame), 1, 0, 0, 0, oz::CPTR_ROOT);
        auto t1_null = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call),
            oz::CAP_RAM, static_cast<std::uint64_t>(oz::RamOp::Retype),
            static_cast<std::uint64_t>(oz::ObjectType::Frame), 1, 0, 0, 0, 0);

        // Tier 2 method error with CapMode != NONE must zero r12 on return
        std::uint32_t pt = oz::sys_pagetable_alloc(oz::CAP_RAM, 1);
        auto t2_badtype = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY),
            pt, static_cast<std::uint64_t>(oz::PTOp::MapFrame),
            0, 0, 0, 0, oz::to_root_cptr(occ), 0);

        // Output-producing success sets has_cap (IPC_FLAG_ATTACH_CAP), rsi==0, r12==0
        std::uint32_t fr = oz::sys_frame_alloc(oz::CAP_RAM, 2);
        std::uint32_t sub_slot = oz::g_slot_allocator.allocate_one();
        clear_slot(sub_slot);
        auto out_sub = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call),
            fr, static_cast<std::uint64_t>(oz::FrameOp::DeriveSubFrame),
            1, 1, oz::CapRights::ALL.raw(), 0, 0, oz::to_root_cptr(sub_slot));
        std::uint32_t drv_slot = oz::g_slot_allocator.allocate_one();
        clear_slot(drv_slot);
        auto out_cn_drv = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call),
            oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Derive),
            oz::to_root_cptr(occ), oz::CapRights::ALL.raw(), 0, 0, 0, oz::to_root_cptr(drv_slot));

        // Ensure occ remained untouched across T1 error
        oz::CapInfo occ_chk{};
        bool occ_intact = (oz::sys_cap_identify(occ, &occ_chk) == 0 &&
                           occ_chk.type == static_cast<std::uint8_t>(oz::CapType::RecvNotification));

        oz::sys_cap_delete(drv_slot);
        oz::sys_cap_delete(sub_slot);
        oz::sys_cap_delete(fr);
        oz::sys_cap_delete(pt);
        oz::sys_cap_delete(sendep);
        oz::sys_cap_delete(recvep);
        oz::sys_cap_delete(cnode_ro);
        oz::sys_cap_delete(cnode_full);
        oz::sys_cap_delete(occ);

        TEST_REPORT("KTEST", "Tier 1 r13 errors, Tier 2 r12 zeroing anti-leak & IPC_FLAG_ATTACH_CAP",
                    t1_occ.code == oz::SYS_ERR_SLOT_OCCUPIED && t1_occ.r12 == s_cptr && occ_intact &&
                    t1_no_ins.code == oz::SYS_ERR_PERM && t1_root.code == oz::SYS_ERR_PERM &&
                    t1_null.code == oz::SYS_ERR_INVALID_CPTR &&
                    t2_badtype.code == 0 && static_cast<std::int64_t>(t2_badtype.rsi) < 0 && t2_badtype.r12 == 0 &&
                    out_sub.code == 0 && out_sub.has_cap && out_sub.rsi == 0 && out_sub.r12 == 0 &&
                    out_cn_drv.code == 0 && out_cn_drv.has_cap && out_cn_drv.rsi == 0 && out_cn_drv.r12 == 0);
    }

    // 4. Pointer-Free Register-Only Operations & Eliminated TCBOp::Configure
    {
        std::uint32_t tcb = oz::sys_tcb_create(oz::CAP_RAM);
        std::uint64_t tid = 0, cycles = 12345;
        int id_ok = oz::sys_tcb_get_id(tcb, &tid);
        int cpu_ok = oz::sys_tcb_get_cpu_time(tcb, &cycles);
        std::int64_t cfg_dead = oz::sys_invoke(tcb, 1ULL); // eliminated TCBOp::Configure

        std::uint32_t f2 = oz::sys_frame_alloc(oz::CAP_RAM, 2);
        std::uint32_t pt3 = oz::sys_pagetable_alloc(oz::CAP_RAM, 3);
        oz::CapInfo f_info{}, pt_info{}, ram_info{};
        int id_f = oz::sys_cap_identify(f2, &f_info);
        int id_pt = oz::sys_cap_identify(pt3, &pt_info);
        int id_ram = oz::sys_cap_identify(oz::CAP_RAM, &ram_info);

        std::int64_t wr0 = oz::CNodeHandle::root().write("", 0);
        std::int64_t wr32 = oz::CNodeHandle::root().write("[M11:32B_INLINE_WRITE_TEST_OK!]\n", 32);
        std::int64_t wr33 = oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Write),
                                           33ULL, 0, 0, 0, 0);
        int wr_long = oz::sys_debug_write("[M11:chunked>32B_write_0123456789ABCDEFGH]\n", 43);

        oz::sys_cap_delete(pt3);
        oz::sys_cap_delete(f2);
        oz::sys_cap_delete(tcb);

        TEST_REPORT("KTEST", "Pointer-free GetId/GetCPUTime/Identify/Write(0,32,33,>32B) & eliminated Configure",
                    id_ok == 0 && tid != 0 && cpu_ok == 0 && cfg_dead == oz::SYS_ERR_INVALID &&
                    id_f == 0 && f_info.type == static_cast<std::uint8_t>(oz::CapType::Frame) && f_info.size == 8192 &&
                    id_pt == 0 && pt_info.type == static_cast<std::uint8_t>(oz::CapType::PageTable) && pt_info.level == 3 &&
                    id_ram == 0 && ram_info.type == static_cast<std::uint8_t>(oz::CapType::Ram) && ram_info.size > 0 &&
                    wr0 == 0 && wr32 == 0 && wr33 == oz::SYS_ERR_INVALID && wr_long == 0);
    }
}

REGISTER_TEST_SUITE("cnode_cptr/kernel_invocation_unification", run_kernel_invocation_unification_tests);


// =============================================================================
// 34. O(1) Stack Revoke / Delete & Deep CNode Chain Regression Tests
// =============================================================================
static void run_o1_revoke_and_deep_cnode_tests() {
    oz::sys_debug_print("\n\r--- 34. O(1) Stack Revoke / Delete & Deep CNode Chain Tests ---\n\r");

    // 1. 300-deep serial CNode chain single sys_cap_delete + bound Notification sentinel
    {
        constexpr std::size_t kDepth = 300;
        std::uint32_t ram = oz::sys_ram_slice(oz::CAP_RAM, 32);
        std::uint32_t sentinel_notif = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t leaf_ep = oz::sys_ram_retype(ram, oz::ObjectType::RecvEndpoint, 0);
        int bind_res = ktest_bind_ep_notif(leaf_ep, sentinel_notif, 0x1111);

        std::uint32_t head_cn = oz::sys_cnode_create(ram, 1);
        std::uint32_t cur_cn = oz::g_slot_allocator.allocate_one();
        bool chain_ok = (ram != oz::INVALID_CAP_ID && sentinel_notif != oz::INVALID_CAP_ID &&
                         leaf_ep != oz::INVALID_CAP_ID && bind_res == 0 &&
                         head_cn != oz::INVALID_CAP_ID && cur_cn != oz::INVALID_CAP_ID);

        if (chain_ok) {
            chain_ok = (oz::sys_cap_copy(cur_cn, head_cn, oz::CapRights::ALL.raw()) == 0);
        }
        for (std::size_t i = 1; i < kDepth && chain_ok; ++i) {
            std::uint32_t next_cn = oz::g_slot_allocator.allocate_one();
            if (next_cn == oz::INVALID_CAP_ID) {
                chain_ok = false;
                break;
            }
            if (oz::sys_ram_retype(ram, oz::ObjectType::CNode, 1, cur_cn, 0, 1) != 0) {
                oz::g_slot_allocator.free(next_cn);
                chain_ok = false;
                break;
            }
            std::int64_t cp_res = static_cast<std::int64_t>(oz::sys_invoke(
                oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Copy),
                oz::encode_cptr(next_cn, 12),
                oz::compose_cptr(cur_cn, 0, 1),
                oz::CapRights::ALL.raw()));
            oz::sys_cap_delete(cur_cn);
            if (cp_res != 0) {
                oz::g_slot_allocator.free(next_cn);
                chain_ok = false;
                break;
            }
            cur_cn = next_cn;
        }
        if (chain_ok) {
            std::int64_t ep_cp = static_cast<std::int64_t>(oz::sys_invoke(
                oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Copy),
                oz::compose_cptr(cur_cn, 0, 1),
                oz::encode_cptr(leaf_ep, 12),
                oz::CapRights::ALL.raw()));
            oz::sys_cap_delete(leaf_ep);
            oz::sys_cap_delete(cur_cn);
            chain_ok = (ep_cp == 0);
        }

        std::uint64_t before_badge = 0xDEAD;
        oz::sys_notification_poll(sentinel_notif, &before_badge);
        int del_res = chain_ok ? oz::sys_cap_delete(head_cn) : -1;
        oz::CapInfo head_chk{};
        int head_after = oz::sys_cap_identify(head_cn, &head_chk);
        std::uint64_t after_badge = 0;
        oz::sys_notification_poll(sentinel_notif, &after_badge);

        oz::sys_ram_reset(ram);
        std::uint64_t total_b = 0, rem_b = 0, rem_p = 0;
        oz::sys_ram_get_info(ram, &total_b, &rem_b, &rem_p);
        oz::sys_cap_delete(ram);
        oz::sys_cap_delete(sentinel_notif);

        TEST_REPORT("KTEST", "O(1) Delete [1/3] 300-deep serial CNode chain single sys_cap_delete",
                    chain_ok && before_badge == 0 && del_res == 0 &&
                    head_after != 0 && after_badge == 0 && rem_p == 32);
    }

    // 2. 300-deep CNode chain sys_ram_reset cascade & 300-deep CDT derivation sys_cap_revoke
    {
        constexpr std::size_t kDepth = 300;
        std::uint32_t ram = oz::sys_ram_slice(oz::CAP_RAM, 32);
        std::uint32_t sentinel_notif = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t leaf_ep = oz::sys_ram_retype(ram, oz::ObjectType::RecvEndpoint, 0);
        int bind_res = ktest_bind_ep_notif(leaf_ep, sentinel_notif, 0x2222);

        std::uint32_t head_cn = oz::sys_cnode_create(ram, 1);
        std::uint32_t cur_cn = oz::g_slot_allocator.allocate_one();
        bool reset_chain_ok = (ram != oz::INVALID_CAP_ID && sentinel_notif != oz::INVALID_CAP_ID &&
                               leaf_ep != oz::INVALID_CAP_ID && bind_res == 0 &&
                               head_cn != oz::INVALID_CAP_ID && cur_cn != oz::INVALID_CAP_ID &&
                               oz::sys_cap_copy(cur_cn, head_cn, oz::CapRights::ALL.raw()) == 0);

        for (std::size_t i = 1; i < kDepth && reset_chain_ok; ++i) {
            std::uint32_t next_cn = oz::g_slot_allocator.allocate_one();
            if (next_cn == oz::INVALID_CAP_ID ||
                oz::sys_ram_retype(ram, oz::ObjectType::CNode, 1, cur_cn, 0, 1) != 0) {
                if (next_cn != oz::INVALID_CAP_ID) oz::g_slot_allocator.free(next_cn);
                reset_chain_ok = false;
                break;
            }
            std::int64_t cp_res = static_cast<std::int64_t>(oz::sys_invoke(
                oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Copy),
                oz::encode_cptr(next_cn, 12),
                oz::compose_cptr(cur_cn, 0, 1),
                oz::CapRights::ALL.raw()));
            oz::sys_cap_delete(cur_cn);
            if (cp_res != 0) {
                oz::g_slot_allocator.free(next_cn);
                reset_chain_ok = false;
                break;
            }
            cur_cn = next_cn;
        }
        if (reset_chain_ok) {
            std::int64_t ep_cp = static_cast<std::int64_t>(oz::sys_invoke(
                oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Copy),
                oz::compose_cptr(cur_cn, 0, 1),
                oz::encode_cptr(leaf_ep, 12),
                oz::CapRights::ALL.raw()));
            oz::sys_cap_delete(leaf_ep);
            oz::sys_cap_delete(cur_cn);
            reset_chain_ok = (ep_cp == 0);
        }

        int reset_res = reset_chain_ok ? oz::sys_ram_reset(ram) : -1;
        std::uint64_t reset_badge = 0;
        oz::sys_notification_poll(sentinel_notif, &reset_badge);
        oz::CapInfo head_info{};
        int head_after = oz::sys_cap_identify(head_cn, &head_info);
        oz::g_slot_allocator.free(head_cn);
        std::uint64_t total_b = 0, rem_b = 0, rem_p = 0;
        oz::sys_ram_get_info(ram, &total_b, &rem_b, &rem_p);

        // 300-deep CDT derivation chain inside a 512-slot CNode
        std::uint32_t flat_cn = oz::sys_cnode_create(ram, 9);
        std::uint32_t ep_cdt = oz::sys_ram_retype(ram, oz::ObjectType::RecvEndpoint, 0);
        std::uint32_t notif_cdt = oz::sys_notification_create(oz::CAP_RAM);
        bool cdt_ok = (flat_cn != oz::INVALID_CAP_ID && ep_cdt != oz::INVALID_CAP_ID &&
                       notif_cdt != oz::INVALID_CAP_ID &&
                       ktest_bind_ep_notif(ep_cdt, notif_cdt, 0x3333) == 0);
        if (cdt_ok) {
            cdt_ok = (static_cast<std::int64_t>(oz::sys_invoke(
                oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Copy),
                oz::compose_cptr(flat_cn, 0, 9),
                oz::encode_cptr(ep_cdt, 12),
                oz::CapRights::ALL.raw())) == 0);
            oz::sys_cap_delete(ep_cdt);
        }
        for (std::size_t i = 1; i < kDepth && cdt_ok; ++i) {
            std::int64_t r = static_cast<std::int64_t>(oz::sys_invoke(
                oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Copy),
                oz::compose_cptr(flat_cn, static_cast<std::uint32_t>(i), 9),
                oz::compose_cptr(flat_cn, static_cast<std::uint32_t>(i - 1), 9),
                oz::CapRights::ALL.raw()));
            if (r != 0) cdt_ok = false;
        }
        std::int64_t rev_res = cdt_ok ? static_cast<std::int64_t>(oz::sys_invoke(
            oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Revoke),
            oz::compose_cptr(flat_cn, 0, 9))) : -1;
        std::uint64_t mid_badge = 0;
        oz::sys_notification_poll(notif_cdt, &mid_badge);

        std::int64_t id_root = static_cast<std::int64_t>(oz::sys_invoke(
            oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Identify),
            oz::compose_cptr(flat_cn, 0, 9)));
        std::int64_t id_leaf = static_cast<std::int64_t>(oz::sys_invoke(
            oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Identify),
            oz::compose_cptr(flat_cn, kDepth - 1, 9)));

        oz::sys_cap_delete(flat_cn);
        std::uint64_t end_badge = 0;
        oz::sys_notification_poll(notif_cdt, &end_badge);

        oz::sys_ram_reset(ram);
        oz::sys_cap_delete(ram);
        oz::sys_cap_delete(sentinel_notif);
        oz::sys_cap_delete(notif_cdt);

        TEST_REPORT("KTEST", "O(1) Revoke [2/3] 300-deep CNode sys_ram_reset & 300-deep CDT sys_cap_revoke",
                    reset_chain_ok && reset_res == 0 && reset_badge == 0 &&
                    head_after != 0 && rem_p == 32 &&
                    cdt_ok && rev_res == 0 && mid_badge == 0 &&
                    id_root == 0 && id_leaf != 0 && end_badge == 0);
    }

    // 3. Self-referencing RamObject::reset() where invoked Ram cap lives inside a CNode from that RamObject
    {
        std::uint32_t self_ram = oz::sys_ram_slice(oz::CAP_RAM, 16);
        std::uint32_t notif = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t ep = oz::sys_ram_retype(self_ram, oz::ObjectType::RecvEndpoint, 0);
        std::uint32_t inner_cn = oz::sys_cnode_create(self_ram, 2);

        bool setup_ok = (self_ram != oz::INVALID_CAP_ID && notif != oz::INVALID_CAP_ID &&
                         ep != oz::INVALID_CAP_ID && inner_cn != oz::INVALID_CAP_ID &&
                         ktest_bind_ep_notif(ep, notif, 0x4444) == 0);
        if (setup_ok) {
            std::int64_t c0 = static_cast<std::int64_t>(oz::sys_invoke(
                oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Copy),
                oz::compose_cptr(inner_cn, 0, 2),
                oz::encode_cptr(self_ram, 12),
                oz::CapRights::ALL.raw()));
            std::int64_t c1 = static_cast<std::int64_t>(oz::sys_invoke(
                oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Copy),
                oz::compose_cptr(inner_cn, 1, 2),
                oz::encode_cptr(ep, 12),
                oz::CapRights::ALL.raw()));
            oz::sys_cap_delete(ep);
            setup_ok = (c0 == 0 && c1 == 0);
        }

        // Invoke RamOp::Reset via the Ram cap stored inside inner_cn[0] itself
        std::int64_t self_reset_res = setup_ok ? static_cast<std::int64_t>(oz::sys_invoke(
            oz::compose_cptr(inner_cn, 0, 2),
            static_cast<std::uint64_t>(oz::RamOp::Reset))) : -1;

        oz::CapInfo cn_info{};
        int cn_after = oz::sys_cap_identify(inner_cn, &cn_info);
        oz::g_slot_allocator.free(inner_cn);

        std::uint64_t self_badge = 0;
        oz::sys_notification_poll(notif, &self_badge);

        std::uint64_t total_b = 0, rem_b = 0, rem_p = 0;
        oz::sys_ram_get_info(self_ram, &total_b, &rem_b, &rem_p);
        oz::sys_cap_delete(self_ram);
        oz::sys_cap_delete(notif);

        TEST_REPORT("KTEST", "O(1) Reset [3/3] Self-referencing RamOp::Reset via inner CNode cap",
                    setup_ok && self_reset_res == 0 && cn_after != 0 &&
                    self_badge == 0 && rem_p == 16);
    }
}

REGISTER_TEST_SUITE("cnode_cptr/o1_revoke_and_deep_cnode", run_o1_revoke_and_deep_cnode_tests);

} // namespace
} // namespace oz::ktest
