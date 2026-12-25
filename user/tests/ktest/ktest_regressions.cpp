#include "ktest_helpers.hpp"

namespace oz::ktest {
namespace {


// =============================================================================
// 27. Code Review Regression Tests (5 Groups)
// =============================================================================
static volatile std::uint32_t g_cr_reg_ep_b = 0;
static volatile std::uint32_t g_cr_reg_ep_c = 0;
static volatile std::uint32_t g_cr_reg_b_tcb = 0;
static volatile std::uint32_t g_cr_reg_secret_notif = 0;
static volatile std::uint32_t g_cr_reg_ph_slot = 0;
static volatile std::uint32_t g_cr_reg_ep_p = 0;
static volatile std::uint32_t g_cr_reg_b_child = 0;
static volatile std::uint32_t g_cr_reg_b_leaf = 0;
static volatile std::uint32_t g_cr_reg_irq_notif = 0;
static volatile std::uint32_t g_cr_reg_irq_cap = 0;
static volatile std::uint32_t g_cr_reg_tmp_cap = 0;
static volatile std::uint32_t g_cr_reg_ep_c_for_call = 0;
static volatile std::uint32_t g_cr_reg_low5_slot = 0;

static volatile int g_cr_reg_2a_cli_res = 0;
static volatile std::uint32_t g_cr_reg_2b_cli_tcb = 0;
static volatile std::uint32_t g_cr_reg_2b_srv_slot = 0;
static volatile bool g_cr_reg_2b_srv_got_secret = false;
static volatile int g_cr_reg_2b_cancel_res = -1;
static volatile bool g_cr_reg_2b_secret_revoked = false;
static volatile bool g_cr_reg_2b_ph_cleared = false;
static volatile int g_cr_reg_2b_cli_res1 = 0;
static volatile int g_cr_reg_2b_cli_res2 = -1;
static volatile int g_cr_reg_2b_rcv2_res = -1;
static volatile int g_cr_reg_2c_a_res = 0;
static volatile bool g_cr_reg_2d_s_replied = false;
static volatile bool g_cr_reg_3a_stop = false;
static volatile int g_cr_reg_3b_mid_res = -1;
static volatile bool g_cr_reg_3b_stop = false;
static volatile bool g_cr_reg_3c_selfdel_ok = false;
static volatile std::uint64_t g_cr_reg_5_slot1_badge = 0;
static volatile int g_cr_reg_5_slot1_poll_res = -1;
static volatile int g_cr_reg_5_low5_res = -1;
static volatile bool g_cr_reg_5_sl_empty_cap_seen = false;
static volatile oz::OzError g_cr_reg_5_sl_err = oz::OzError::Success;

static void cr_call_hold_self_worker() {
    oz::IPCMessage req{}, resp{};
    req.data[0] = 0x1111;
    req.has_cap = true;
    req.transferred_cap = g_cr_reg_tmp_cap;
    oz::sys_call(g_cr_reg_ep_c_for_call, &req, &resp);
    worker_exit();
}

static void cr_2a_cli_worker() {
    oz::IPCMessage req{}, resp{};
    req.data[0] = 0x2A01;
    g_cr_reg_2a_cli_res = oz::sys_call_ext(g_cr_reg_ep_b, &req, &resp, 0, 0);
    worker_exit();
}

static void cr_2a_mid_worker() {
    oz::IPCMessage req{};
    if (oz::sys_reply_and_recv(g_cr_reg_ep_b, nullptr, &req, 0, 0) == 0) {
        oz::IPCMessage fwd{}, fwd_resp{};
        fwd.data[0] = req.data[0];
        oz::sys_call_ext(g_cr_reg_ep_c, &fwd, &fwd_resp, 0, 0);
    }
    worker_exit();
}

static void cr_2a_leaf_worker() {
    oz::IPCMessage req{};
    if (oz::sys_reply_and_recv(g_cr_reg_ep_c, nullptr, &req, 0, 0) == 0) {
        oz::IPCMessage rep{};
        rep.data[0] = 0x2A02;
        rep.has_cap = true;
        rep.transferred_cap = g_cr_reg_b_tcb;
        oz::sys_reply_and_recv(0, &rep, nullptr, oz::IPC_FLAG_CAP_COPY_DELETE);
    }
    worker_exit();
}

static void cr_2b_cli_worker() {
    std::uint64_t rax1 = oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY_REVOKE);
    auto r1 = oz::sys_invoke_ipc(
        rax1, oz::to_root_cptr(g_cr_reg_ep_c),
        0x2B01, 0, 0, 0, 0,
        oz::to_root_cptr(g_cr_reg_secret_notif),
        oz::to_root_cptr(g_cr_reg_ph_slot));
    g_cr_reg_2b_cli_res1 = static_cast<int>(r1.code);

    oz::CapInfo ph_chk{};
    g_cr_reg_2b_ph_cleared = (oz::sys_cap_identify(g_cr_reg_ph_slot, &ph_chk) != 0);

    std::uint64_t rax2 = oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY);
    auto r2 = oz::sys_invoke_ipc(
        rax2, oz::to_root_cptr(g_cr_reg_ep_c),
        0x2B02, 0, 0, 0, 0,
        oz::to_root_cptr(g_cr_reg_secret_notif),
        oz::to_root_cptr(g_cr_reg_ph_slot));
    g_cr_reg_2b_cli_res2 = static_cast<int>(r2.code);
    worker_exit();
}

static void cr_2b_srv_worker() {
    oz::IPCMessage rx{};
    int r1 = oz::sys_reply_and_recv(g_cr_reg_ep_b, nullptr, &rx, 0, g_cr_reg_2b_srv_slot);
    oz::CapInfo before{};
    g_cr_reg_2b_srv_got_secret = (r1 == 0 && oz::sys_cap_identify(g_cr_reg_2b_srv_slot, &before) == 0);
    g_cr_reg_2b_cancel_res = oz::sys_tcb_cancel_ipc(g_cr_reg_2b_cli_tcb);

    oz::CapInfo after{};
    g_cr_reg_2b_secret_revoked = (oz::sys_cap_identify(g_cr_reg_2b_srv_slot, &after) != 0);
    oz::IPCMessage rx2{};
    g_cr_reg_2b_rcv2_res = oz::sys_reply_and_recv(g_cr_reg_ep_b, nullptr, &rx2, 0, g_cr_reg_2b_srv_slot);
    oz::IPCMessage rep2{};
    rep2.data[0] = 0;
    oz::sys_reply(&rep2);
    worker_exit();
}

static void cr_2c_cli_worker() {
    oz::IPCMessage req{}, resp{};
    req.data[0] = 0x2C01;
    g_cr_reg_2c_a_res = oz::sys_call_ext(g_cr_reg_ep_b, &req, &resp, 0, 0);
    worker_exit();
}

static void cr_2c_mid_worker() {
    oz::IPCMessage req{};
    if (oz::sys_recv(g_cr_reg_ep_b, &req) == 0) {
        volatile std::uint64_t* fault_va = reinterpret_cast<volatile std::uint64_t*>(0x555500000000ULL);
        *fault_va = 0xDEADULL;
    }
    worker_exit();
}

static void cr_2c_pager_worker() {
    oz::IPCMessage fault_msg{};
    if (oz::sys_recv(g_cr_reg_ep_p, &fault_msg) == 0) {
        oz::sys_tcb_cancel_ipc(g_cr_reg_b_tcb);
    }
    worker_exit();
}

static void cr_2d_cli_worker() {
    oz::IPCMessage req{}, resp{};
    req.data[0] = 0x2D01;
    oz::sys_call_ext(g_cr_reg_ep_b, &req, &resp, 0, 0);
    worker_exit();
}

static void cr_2d_srv_worker() {
    oz::IPCMessage req{}, rep{};
    if (oz::sys_recv(g_cr_reg_ep_c, &req) == 0) {
        while (!g_cr_reg_2d_s_replied) {
            for (int i = 0; i < 100000; ++i) {
                __asm__ volatile("pause");
            }
            rep.data[0] = 0x2D02;
            g_cr_reg_2d_s_replied = true;
            oz::sys_reply_and_recv(g_cr_reg_ep_c, &rep, &req);
            break;
        }
    }
    worker_exit();
}

static std::uint32_t g_cr_reg_b_sub = 0;
static std::uint32_t g_cr_reg_b_mid = 0;
static void cr_3a_sub_worker() {
    for (int i = 0; i < 64; ++i) {
        ktest_switch(g_cr_reg_b_sub, g_cr_reg_b_child, 2000);
    }
    worker_exit();
}

static void cr_3a_child_worker() {
    while (!g_cr_reg_3a_stop) {
        __asm__ volatile("pause");
    }
    worker_exit();
}

static void cr_3b_mid_worker() {
    for (int i = 0; i < 4; ++i) {
        SchedResult r = ktest_switch(g_cr_reg_b_mid, g_cr_reg_b_leaf, 500);
        if (i == 0) g_cr_reg_3b_mid_res = static_cast<int>(r.reason);
    }
    while (!g_cr_reg_3b_stop) {
        __asm__ volatile("pause");
    }
    worker_exit();
}

static void cr_3b_leaf_worker() {
    while (!g_cr_reg_3b_stop) {
        __asm__ volatile("pause");
    }
    worker_exit();
}

static void cr_3c_ud_handler() {
    std::uint64_t lo = 0;
    (void)oz::sys_irq_ack(g_cr_reg_irq_cap);
    if (oz::sys_notification_wait(g_cr_reg_irq_notif, &lo) == 0) {
        __asm__ volatile("ud2");
    }
    worker_exit();
}

static void cr_3c_pf_handler() {
    std::uint64_t lo = 0;
    (void)oz::sys_irq_ack(g_cr_reg_irq_cap);
    if (oz::sys_notification_wait(g_cr_reg_irq_notif, &lo) == 0) {
        volatile std::uint64_t* p = reinterpret_cast<volatile std::uint64_t*>(0x555500001000ULL);
        *p = 0xBEEFULL;
    }
    worker_exit();
}

static void cr_3c_selfdel_handler() {
    std::uint64_t lo = 0;
    (void)oz::sys_irq_ack(g_cr_reg_irq_cap);
    if (oz::sys_notification_wait(g_cr_reg_irq_notif, &lo) == 0) {
        oz::sys_cap_delete(g_cr_reg_irq_cap);
        g_cr_reg_3c_selfdel_ok = true;
    }
    worker_exit();
}

static void cr_5_slot1_cs_worker() {
    std::uint64_t badge = 0;
    g_cr_reg_5_slot1_poll_res = oz::sys_notification_poll(2, &badge);
    g_cr_reg_5_slot1_badge = badge;
    oz::sys_park(oz::CAP_SELF_TCB);
    __builtin_unreachable();
}

static void cr_5_sl_worker() {
    oz::ipc::ServerLoop loop(oz::EndpointHandle::from(oz::to_root_cptr(g_cr_reg_ep_c)), true);
    g_cr_reg_5_sl_err = loop.run([](oz::ipc::ServerContext& ctx) -> oz::ipc::ServerReply {
        g_cr_reg_5_sl_empty_cap_seen = ctx.received_cap.is_valid();
        ctx.received_cap.reset();
        return oz::ipc::ServerReply::from_response(0x55AAULL);
    });
    worker_exit();
}

static void cr_5_sl_cli_worker() {
    oz::IPCMessage req{}, resp{};
    req.data[0] = 1;
    req.has_cap = true;
    req.transferred_cap = g_cr_reg_secret_notif;
    oz::sys_call(g_cr_reg_ep_b, &req, &resp);
    worker_exit();
}

static void cr_5_low5_srv_worker() {
    oz::IPCMessage req{}, rep{};
    if (oz::sys_recv(g_cr_reg_ep_c, &req) == 0) {
        rep.data[0] = 0x1055ULL;
        g_cr_reg_5_low5_res = oz::sys_reply_and_recv(0, &rep, nullptr, 0, g_cr_reg_low5_slot);
    }
    worker_exit();
}

static void run_code_review_regression_tests() {
    oz::sys_debug_print("\n\r--- 27. Code Review Regression Tests ---\n\r");

    // Group 1: 513+ TCB VSpace eviction & cascade re-entrant UAF (Critical-1,2,5,6 / High-1,2)
    {
        std::uint32_t sub_ram = oz::sys_ram_slice(oz::CAP_RAM, 384);
        std::uint32_t sub_cn  = (sub_ram != oz::INVALID_CAP_ID) ? oz::sys_cnode_create(sub_ram, 10) : oz::INVALID_CAP_ID;
        bool created_520 = (sub_ram != oz::INVALID_CAP_ID && sub_cn != oz::INVALID_CAP_ID);

        for (std::uint32_t i = 0; i < 520 && created_520; ++i) {
            int r = oz::sys_ram_retype(sub_ram, oz::ObjectType::TCB, 0, sub_cn, i, 10);
            if (r != 0) created_520 = false;
        }

        bool evict_520_ok = false;
        if (created_520) {
            std::uint64_t tcb520 = oz::compose_cptr(sub_cn, 519, 10);
            std::uint32_t vs520 = oz::sys_vspace_create(sub_ram);
            std::uint32_t fn520 = oz::sys_notification_create(oz::CAP_RAM);
            std::uint32_t bat520 = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t code_fr520 = oz::sys_frame_alloc(oz::CAP_RAM, 1);
            constexpr std::uint64_t TMP520_VA = 0x700900400000ULL;
            oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, code_fr520, TMP520_VA, 0x03, 4096);
            volatile std::uint8_t* p520 = reinterpret_cast<volatile std::uint8_t*>(TMP520_VA);
            p520[0] = 0xEB; p520[1] = 0xFE; // jmp $
            oz::sys_vspace_unmap(oz::CAP_SELF_VSPACE, TMP520_VA);
            oz::sys_vspace_map_with_pagetables(vs520, oz::CAP_RAM, code_fr520, 0x00400000ULL, 0x02, 4096);

            std::int64_t r_vs = oz::TCBHandle::borrow(tcb520).set_vspace(oz::to_root_cptr(vs520));
            std::int64_t r_cs = oz::TCBHandle::borrow(tcb520).set_cspace(oz::CAP_SELF_CSPACE);
            std::int64_t r_ctx = oz::TCBHandle::borrow(tcb520).set_context(0x00400000ULL, 0x700900001000ULL);
            std::uint32_t fn520_s = oz::sys_notification_create_sender(fn520);
            std::int64_t r_fn = oz::TCBHandle::borrow(tcb520).set_fault_notification(fn520_s, 0x5201ULL);
            oz::sys_cap_delete(fn520_s);
            std::int64_t r_bat = oz::TCBHandle::borrow(tcb520).bind_sched_node(bat520);

            SchedResult pre_sw = ktest_switch(oz::CAP_ROOT_SCHED_NODE, bat520, 2000);
            std::uint64_t fb520 = 0;
            bool pre_ran = (pre_sw.reason == SchedReason::TIMEOUT &&
                            oz::sys_notification_poll(fn520, &fb520) == oz::SYS_ERR_WOULDBLOCK);

            oz::sys_cap_revoke(vs520);
            oz::sys_cap_delete(vs520);
            SchedResult post_sw = ktest_switch(oz::CAP_ROOT_SCHED_NODE, bat520, 50000);
            bool post_fault = (post_sw.reason == SchedReason::BLOCKED &&
                               oz::sys_notification_poll(fn520, &fb520) == 0 && fb520 == 0x5201ULL);
            evict_520_ok = (r_vs == 0 && r_cs == 0 && r_ctx == 0 && r_fn == 0 && r_bat == 0 &&
                            pre_ran && post_fault);

            oz::sys_cap_delete(bat520);
            oz::sys_cap_delete(fn520);
            oz::sys_cap_revoke(code_fr520);
            oz::sys_cap_delete(code_fr520);
        }
        if (sub_cn != oz::INVALID_CAP_ID) oz::sys_cap_delete(sub_cn);
        if (sub_ram != oz::INVALID_CAP_ID) {
            oz::sys_ram_reset(sub_ram);
            oz::sys_cap_delete(sub_ram);
        }

        // Critical-6: copy of CAP_SELF_CNODE deleted safely while Root remains alive
        std::uint32_t self_cn_copy = oz::sys_cap_mint(oz::CAP_SELF_CNODE, oz::CapRights::ALL.raw());
        oz::CapInfo self_info{};
        bool self_cn_ok = (self_cn_copy != oz::INVALID_CAP_ID &&
                           oz::sys_cap_delete(self_cn_copy) == 0 &&
                           oz::sys_cap_identify(oz::CAP_SELF_CNODE, &self_info) == 0);

        // High-1: self-referential RamOp::Reset
        std::uint32_t rr_ram = oz::sys_ram_slice(oz::CAP_RAM, 32);
        std::uint32_t rr_cn = oz::sys_ram_retype(rr_ram, oz::ObjectType::CNode, 4);
        int ins_rr = oz::sys_cspace_cap_insert(rr_cn, 0, rr_ram, oz::CapRights::ALL.raw(), 4);
        int rst_rr = oz::sys_ram_reset(rr_ram);
        std::uint64_t tot_b = 0, rem_b = 0, rem_p = 0;
        bool rr_ok = (ins_rr == 0 && rst_rr == 0 &&
                      oz::sys_ram_get_info(rr_ram, &tot_b, &rem_b, &rem_p) == 0 &&
                      tot_b == 32uz * 4096 && rem_b == 32uz * 4096 && rem_p == 32);
        oz::sys_cap_delete(rr_cn);
        oz::sys_cap_delete(rr_ram);

        // Critical-5: TCBOp::SetCSpace cascade teardown when target's old CSpace held a sub-CNode
        std::uint32_t tcb_cs = oz::sys_tcb_create(oz::CAP_RAM);
        std::uint32_t cn1 = oz::sys_cnode_create(oz::CAP_RAM, 4);
        std::uint32_t cn2 = oz::sys_cnode_create(oz::CAP_RAM, 4);
        std::uint32_t inner = oz::sys_cnode_create(oz::CAP_RAM, 4);
        oz::sys_cspace_cap_insert(cn1, 0, inner, oz::CapRights::ALL.raw(), 4);
        oz::sys_cap_delete(inner);
        int set1 = oz::sys_tcb_set_cspace(tcb_cs, cn1);
        oz::sys_cap_delete(cn1); // tcb_cs->root_cslot is now sole owner of cn1 -> inner
        int set2 = oz::sys_tcb_set_cspace(tcb_cs, cn2);
        oz::sys_cap_delete(tcb_cs);
        oz::sys_cap_delete(cn2);
        bool set_cs_ok = (set1 == 0 && set2 == 0);

        // High-2: Channel send_waiter whose ipc_send_slot holds a cap to waiter's TCB
        std::uint32_t hw_c = 0, hw_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &hw_c, &hw_s);
        std::uint32_t hw_tcb = ktest_make_worker(cr_call_hold_self_worker, 0x700901000000ULL);
        std::uint32_t hw_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        g_cr_reg_ep_c_for_call = hw_c;
        g_cr_reg_tmp_cap = hw_tcb;
        oz::sys_tcb_bind_sched_node(hw_tcb, hw_bat);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, hw_bat, 50000); // hw_tcb blocks in hw_s->send_waiter holding hw_tcb copy
        oz::sys_tcb_bind_sched_node(hw_tcb, 0); // Unbind so ipc_send_slot is sole remaining ref after delete
        oz::sys_cap_delete(hw_tcb);
        oz::sys_cap_revoke(hw_s); // cancels send_waiter & drops last ref to hw_tcb cleanly
        oz::sys_cap_delete(hw_s);
        SchedResult hw_sw = ktest_switch(oz::CAP_ROOT_SCHED_NODE, hw_bat, 50000);
        oz::g_slot_allocator.free(hw_c);
        oz::sys_cap_delete(hw_bat);
        bool hw_ok = (hw_sw.reason == SchedReason::ORPHANED);

        TEST_REPORT("KTEST", "CR-G1: 520 TCB VSpace eviction, self-ref RamReset & cascade UAF guards",
                    created_520 && evict_520_ok && self_cn_ok && rr_ok && set_cs_ok && hw_ok);
    }

    // Group 2: Multi-hop A->B->C teardown, active Call CancelIPC, #PF pending_fault & BindSchedNode (Critical-3,4 / High-10,11 / Medium-3)
    {
        // 2a. A->B->C where C Reply(CopyDelete, B_tcb) with B's r13 == 0
        std::uint32_t ep_bc = 0, ep_bs = 0, ep_cc = 0, ep_cs = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_bc, &ep_bs);
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_cc, &ep_cs);
        std::uint32_t t_a = ktest_make_worker(cr_2a_cli_worker, 0x700902000000ULL);
        std::uint32_t t_b = ktest_make_worker(cr_2a_mid_worker, 0x700903000000ULL);
        std::uint32_t t_c = ktest_make_worker(cr_2a_leaf_worker, 0x700904000000ULL);
        std::uint32_t b_a = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b_b = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b_c = oz::sys_sched_node_create(oz::CAP_RAM);

        g_cr_reg_ep_b = ep_bs;
        g_cr_reg_ep_c = ep_cs;
        g_cr_reg_b_tcb = t_b;
        g_cr_reg_2a_cli_res = 0;

        oz::sys_tcb_bind_sched_node(t_c, b_c);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_c, 50000);
        oz::sys_tcb_bind_sched_node(t_b, b_b);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_b, 50000);
        oz::sys_tcb_bind_sched_node(t_b, 0); // Unbind so Reply(CopyDelete, t_b) drops last ref mid-Reply

        g_cr_reg_ep_b = ep_bc;
        g_cr_reg_ep_c = ep_cc;
        oz::sys_tcb_bind_sched_node(t_a, b_a);
        SchedResult r2a = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_a, 50000);
        bool ok_2a = (r2a.reason == SchedReason::ORPHANED && g_cr_reg_2a_cli_res == oz::SYS_ERR_CANCELLED);

        oz::sys_cap_delete(t_c);
        oz::sys_cap_delete(t_a);
        oz::sys_cap_delete(b_a);
        oz::sys_cap_delete(b_b);
        oz::sys_cap_delete(b_c);
        oz::sys_cap_delete(ep_bc);
        oz::sys_cap_delete(ep_bs);
        oz::sys_cap_delete(ep_cc);
        oz::sys_cap_delete(ep_cs);

        // 2b. Active Call(CopyRevoke, recv=slotA) cancelled via TCBOp::CancelIPC (self_leaf_handback)
        std::uint32_t ce_c = 0, ce_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ce_c, &ce_s);
        std::uint32_t secret = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t ph_slot = oz::g_slot_allocator.allocate_one();
        std::uint32_t srv_slot = oz::g_slot_allocator.allocate_one();
        clear_slot(ph_slot);
        clear_slot(srv_slot);

        std::uint32_t t_2b_srv = ktest_make_worker(cr_2b_srv_worker, 0x700916000000ULL);
        std::uint32_t b_2b_srv = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t t_2b = ktest_make_worker(cr_2b_cli_worker, 0x700905000000ULL);
        std::uint32_t b_2b = oz::sys_sched_node_create(oz::CAP_RAM);

        g_cr_reg_ep_b = ce_s;
        g_cr_reg_ep_c = ce_c;
        g_cr_reg_secret_notif = secret;
        g_cr_reg_ph_slot = ph_slot;
        g_cr_reg_2b_srv_slot = srv_slot;
        g_cr_reg_2b_cli_tcb = t_2b;
        g_cr_reg_2b_srv_got_secret = false;
        g_cr_reg_2b_cancel_res = -1;
        g_cr_reg_2b_secret_revoked = false;
        g_cr_reg_2b_ph_cleared = false;
        g_cr_reg_2b_cli_res1 = 0;
        g_cr_reg_2b_cli_res2 = -1;
        g_cr_reg_2b_rcv2_res = -1;

        oz::sys_tcb_bind_sched_node(t_2b_srv, b_2b_srv);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_2b_srv, 50000);
        oz::sys_tcb_bind_sched_node(t_2b, b_2b);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_2b, 50000);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_2b_srv, 50000); // Srv observes revoked secret & blocks in rx2
        SchedResult cli_fin = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_2b, 50000); // Cli sees CANCELLED, ph cleared, completes Call #2 & exits
        SchedResult srv_fin = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_2b_srv, 50000); // Srv runs worker_exit() -> ORPHANED
        bool ok_2b = (g_cr_reg_2b_srv_got_secret && g_cr_reg_2b_cancel_res == 0 &&
                      g_cr_reg_2b_secret_revoked && g_cr_reg_2b_ph_cleared &&
                      g_cr_reg_2b_cli_res1 == oz::SYS_ERR_CANCELLED && g_cr_reg_2b_rcv2_res == 0 &&
                      g_cr_reg_2b_cli_res2 == 0 &&
                      srv_fin.reason == SchedReason::ORPHANED &&
                      cli_fin.reason == SchedReason::ORPHANED);

        oz::sys_cap_delete(srv_slot);
        oz::sys_cap_delete(ph_slot);
        oz::g_slot_allocator.free(srv_slot);
        oz::g_slot_allocator.free(ph_slot);
        oz::sys_cap_delete(t_2b_srv);
        oz::sys_cap_delete(b_2b_srv);
        oz::sys_cap_delete(t_2b);
        oz::sys_cap_delete(b_2b);
        oz::sys_cap_delete(secret);
        oz::sys_cap_delete(ce_c);
        oz::sys_cap_delete(ce_s);

        // 2c. A -> B -> Pager (#PF) with CancelIPC(B): B enters BlockedOnFault, then deleting B unwinds A cleanly
        std::uint32_t pf_bc = 0, pf_bs = 0, pf_fc = 0, pf_fs = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &pf_bc, &pf_bs);
        oz::sys_endpoint_create(oz::CAP_RAM, &pf_fc, &pf_fs);
        std::uint32_t pt_p = ktest_make_worker(cr_2c_pager_worker, 0x700906000000ULL);
        std::uint32_t pt_b = ktest_make_worker(cr_2c_mid_worker,   0x700907000000ULL);
        std::uint32_t pt_a = ktest_make_worker(cr_2c_cli_worker,   0x700908000000ULL);
        std::uint32_t pb_p = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t pb_b = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t pb_a = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t pf_bn = oz::sys_notification_create(oz::CAP_RAM);

        g_cr_reg_ep_p = pf_fs;
        g_cr_reg_ep_b = pf_bs;
        g_cr_reg_b_tcb = pt_b;
        g_cr_reg_2c_a_res = 0;
        oz::sys_tcb_set_fault_endpoint(pt_b, pf_fc);
        ktest_bind_tcb_fault_notif(pt_b, pf_bn, 0x2C02ULL);

        oz::sys_tcb_bind_sched_node(pt_p, pb_p);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, pb_p, 50000);
        oz::sys_tcb_bind_sched_node(pt_b, pb_b);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, pb_b, 50000);

        g_cr_reg_ep_b = pf_bc;
        oz::sys_tcb_bind_sched_node(pt_a, pb_a);
        SchedResult r2c = ktest_switch(oz::CAP_ROOT_SCHED_NODE, pb_a, 50000);
        std::uint64_t pf_bn_badge = 0;
        bool b_faulted = (r2c.reason == SchedReason::BLOCKED &&
                          oz::sys_notification_poll(pf_bn, &pf_bn_badge) == 0 &&
                          pf_bn_badge == 0x2C02ULL &&
                          g_cr_reg_2c_a_res == 0);
        oz::sys_cap_revoke(pt_b);
        oz::sys_cap_delete(pt_b);
        SchedResult r2c_after = ktest_switch(oz::CAP_ROOT_SCHED_NODE, pb_a, 50000);
        bool ok_2c = (b_faulted &&
                      r2c_after.reason == SchedReason::ORPHANED &&
                      g_cr_reg_2c_a_res == oz::SYS_ERR_CANCELLED);

        oz::sys_cap_delete(pf_bn);
        oz::sys_cap_delete(pt_p);
        oz::sys_cap_delete(pt_a);
        oz::sys_cap_delete(pb_p);
        oz::sys_cap_delete(pb_b);
        oz::sys_cap_delete(pb_a);
        oz::sys_cap_delete(pf_bc);
        oz::sys_cap_delete(pf_bs);
        oz::sys_cap_delete(pf_fc);
        oz::sys_cap_delete(pf_fs);

        // 2d. High-10: TCBOp::BindSchedNode(C, b_s) clears S->own_sched so destroying S doesn't hurt C
        std::uint32_t d_ep_c = 0, d_ep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &d_ep_c, &d_ep_s);
        g_cr_reg_ep_b = d_ep_c;
        g_cr_reg_ep_c = d_ep_s;
        g_cr_reg_2d_s_replied = false;
        std::uint32_t d_st = ktest_make_worker(cr_2d_srv_worker, 0x700909000000ULL);
        std::uint32_t d_ct = ktest_make_worker(cr_2d_cli_worker, 0x70090A000000ULL);
        std::uint32_t d_sb = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t d_cb = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(d_st, d_sb);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, d_sb, 50000); // S in recv_waiter; d_sb dormant on S
        oz::sys_tcb_bind_sched_node(d_ct, d_cb);
        SchedResult r2d_to = ktest_switch(oz::CAP_ROOT_SCHED_NODE, d_cb, 1000); // C->S active, times out
        int rebind_res = oz::sys_tcb_bind_sched_node(d_ct, d_sb);     // transfer d_sb to C
        SchedResult r2d_cb_det = ktest_switch(oz::CAP_ROOT_SCHED_NODE, d_cb, 50000); // d_cb was detached
        SchedResult r2d_fin = ktest_switch(oz::CAP_ROOT_SCHED_NODE, d_sb, 50000);    // finishes S -> Reply -> C on d_sb
        oz::sys_cap_delete(d_st); // Must not disrupt C/d_sb even though d_st previously owned d_sb!
        int post_bind_ok = oz::sys_tcb_bind_sched_node(d_ct, 0);
        oz::sys_cap_delete(d_ct);
        oz::sys_cap_delete(d_sb);
        oz::sys_cap_delete(d_cb);
        oz::sys_cap_delete(d_ep_c);
        oz::sys_cap_delete(d_ep_s);
        bool ok_2d = (r2d_to.reason == SchedReason::TIMEOUT && rebind_res == 0 &&
                      r2d_cb_det.reason == SchedReason::ORPHANED &&
                      r2d_fin.reason == SchedReason::ORPHANED && post_bind_ok == 0);

        TEST_REPORT("KTEST", "CR-G2: Multi-hop A->B->C, active CancelIPC, #PF teardown & BindSchedNode ownership",
                    ok_2a && ok_2b && ok_2c && ok_2d);
    }

    // Group 3: Hierarchical sched budget, WAIT_START 0-budget resume & IRQ abnormal paths (Critical-8,9,10,11 / High-8)
    {
        // 3a. Critical-8: Root -> Sub(10ms) -> Child(2ms) cumulative timeout
        g_cr_reg_3a_stop = false;
        std::uint32_t t_ch = ktest_make_worker(cr_3a_child_worker, 0x70090B000000ULL);
        std::uint32_t b_ch = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(t_ch, b_ch);
        g_cr_reg_b_child = b_ch;

        std::uint32_t t_sb = ktest_make_worker(cr_3a_sub_worker, 0x70090C000000ULL);
        std::uint32_t b_sb = oz::sys_sched_node_create(oz::CAP_RAM);
        g_cr_reg_b_sub = b_sb;
        oz::sys_tcb_bind_sched_node(t_sb, b_sb);

        SchedResult r_hier = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_sb, 10000);
        g_cr_reg_3a_stop = true;
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_ch, 50000);
        oz::sys_cap_delete(t_ch);
        oz::sys_cap_delete(t_sb);
        oz::sys_cap_delete(b_ch);
        oz::sys_cap_delete(b_sb);
        bool ok_3a = (r_hier.reason == SchedReason::TIMEOUT);

        // 3b. Critical-9: Tied timeout frozen subchain (WAIT_START eff == 0) resumes without timer stall
        g_cr_reg_3b_stop = false;
        g_cr_reg_3b_mid_res = -1;
        std::uint32_t t_lf = ktest_make_worker(cr_3b_leaf_worker, 0x70090D000000ULL);
        std::uint32_t b_lf = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(t_lf, b_lf);
        g_cr_reg_b_leaf = b_lf;

        std::uint32_t t_md = ktest_make_worker(cr_3b_mid_worker, 0x70090E000000ULL);
        std::uint32_t b_md = oz::sys_sched_node_create(oz::CAP_RAM);
        g_cr_reg_b_mid = b_md;
        oz::sys_tcb_bind_sched_node(t_md, b_md);

        SchedResult r_tie = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_md, 500);   // freeze B->C with B exhausted
        SchedResult r_res0 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_md, 2000); // resume C (eff == 0 -> 1 tick timeout)
        // Scenario B: B exhausted (remaining == 0), destroy frozen leaf C and Switch(B, 0) must not hang
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_md, 500); // freeze B->C again
        oz::sys_cap_delete(b_lf);
        SchedResult r_zero_arg = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_md, 0);
        g_cr_reg_3b_stop = true;
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_md, 50000);
        oz::sys_cap_delete(t_lf);
        oz::sys_cap_delete(t_md);
        oz::sys_cap_delete(b_md);
        bool ok_3b = (r_tie.reason == SchedReason::TIMEOUT &&
                      r_res0.reason == SchedReason::TIMEOUT &&
                      g_cr_reg_3b_mid_res == static_cast<int>(SchedReason::TIMEOUT) &&
                      (r_zero_arg.reason == SchedReason::TIMEOUT ||
                       static_cast<std::int64_t>(r_zero_arg.reason) == oz::SYS_ERR_INVALID_STATE));

        // 3c-1. Critical-11: Unhandled #UD inside IRQ handler unwinds V_IRQ -> S cleanly,
        // keeps IRQ masked while BlockedOnFault, and allows ConfigureBudget(0) restart after TCB delete
        std::uint32_t irq_ud = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x50);
        std::uint32_t ud_en = oz::sys_notification_create(oz::CAP_RAM);
        g_cr_reg_irq_cap = irq_ud;
        g_cr_reg_irq_notif = ud_en;
        std::uint32_t h_ud = ktest_make_worker(cr_3c_ud_handler, 0x70090F000000ULL);
        std::uint32_t b_ud = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t ud_fn = oz::sys_notification_create(oz::CAP_RAM);
        ktest_bind_tcb_fault_notif(h_ud, ud_fn, 0x3C01ULL);
        oz::sys_tcb_bind_sched_node(h_ud, b_ud);
        ktest_bind_irq_notif(irq_ud, ud_en, 1ULL);
        oz::sys_irq_bind_sched_node(irq_ud, b_ud);
        oz::sys_irq_configure_budget(irq_ud, 50000, 0);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_ud, 50000);
        oz::sys_irq_trigger(irq_ud);
        std::uint64_t ud_fn_badge = 0;
        bool ud_notified = (oz::sys_notification_poll(ud_fn, &ud_fn_badge) == 0 && ud_fn_badge == 0x3C01ULL);
        // Trigger again while masked: must stay masked (no second fault notif)
        oz::sys_irq_trigger(irq_ud);
        std::uint64_t ud_fn_badge2 = 0;
        bool ud_stayed_masked = (oz::sys_notification_poll(ud_fn, &ud_fn_badge2) == oz::SYS_ERR_WOULDBLOCK);
        oz::sys_cap_delete(h_ud);
        oz::sys_cap_delete(b_ud);
        int cfg_stop = oz::sys_irq_configure_budget(irq_ud, 0, 0);
        int cfg_re = oz::sys_irq_configure_budget(irq_ud, 50000, 0);
        bool ud_restart_ok = (cfg_stop == 0 && cfg_re == 0);
        oz::sys_cap_delete(ud_fn);
        oz::sys_cap_delete(ud_en);
        oz::sys_cap_delete(irq_ud);

        // 3c-2. Critical-10: IRQ #PF with non-waiting Pager demotes cleanly without Cartesian corruption
        std::uint32_t irq_pf = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x51);
        std::uint32_t pf_en = oz::sys_notification_create(oz::CAP_RAM);
        g_cr_reg_irq_cap = irq_pf;
        g_cr_reg_irq_notif = pf_en;
        std::uint32_t f_c = 0, f_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &f_c, &f_s);
        std::uint32_t h_pf = ktest_make_worker(cr_3c_pf_handler, 0x700910000000ULL);
        std::uint32_t b_pf = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_set_fault_endpoint(h_pf, f_c);
        oz::sys_tcb_bind_sched_node(h_pf, b_pf);
        ktest_bind_irq_notif(irq_pf, pf_en, 1ULL);
        oz::sys_irq_bind_sched_node(irq_pf, b_pf);
        oz::sys_irq_configure_budget(irq_pf, 50000, 0);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_pf, 50000);
        oz::sys_irq_trigger(irq_pf);
        // Cartesian tree must still allow normal sched switches
        std::uint32_t chk_b = oz::sys_sched_node_create(oz::CAP_RAM);
        SchedResult chk_sw = ktest_switch(oz::CAP_ROOT_SCHED_NODE, chk_b, 50000);
        oz::sys_irq_configure_budget(irq_pf, 0, 0);
        oz::sys_cap_delete(chk_b);
        oz::sys_cap_delete(f_s);
        oz::sys_cap_delete(f_c);
        oz::sys_cap_delete(h_pf);
        oz::sys_cap_delete(b_pf);
        oz::sys_cap_delete(pf_en);
        oz::sys_cap_delete(irq_pf);

        // 3c-3. High-8: Deleting last IRQHandler Cap while V_IRQ -> S is active cleans up cleanly
        std::uint32_t irq_sd = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x52);
        std::uint32_t sd_en = oz::sys_notification_create(oz::CAP_RAM);
        g_cr_reg_irq_cap = irq_sd;
        g_cr_reg_irq_notif = sd_en;
        g_cr_reg_3c_selfdel_ok = false;
        std::uint32_t h_sd = ktest_make_worker(cr_3c_selfdel_handler, 0x700911000000ULL);
        std::uint32_t b_sd = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(h_sd, b_sd);
        ktest_bind_irq_notif(irq_sd, sd_en, 1ULL);
        oz::sys_irq_bind_sched_node(irq_sd, b_sd);
        oz::sys_irq_configure_budget(irq_sd, 50000, 0);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_sd, 50000);
        oz::sys_irq_trigger(irq_sd);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_sd, 50000);
        oz::sys_cap_delete(h_sd);
        std::uint32_t irq_sd_cleanup = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x52);
        if (irq_sd_cleanup != oz::INVALID_CAP_ID) {
            oz::sys_irq_set_notification(irq_sd_cleanup, 0, 0, 0);
            oz::sys_irq_bind_sched_node(irq_sd_cleanup, 0);
            oz::sys_irq_configure_budget(irq_sd_cleanup, 0, 0);
            oz::sys_cap_delete(irq_sd_cleanup);
        }
        oz::sys_cap_delete(b_sd);
        oz::sys_cap_delete(sd_en);
        bool ok_3c = (ud_notified && ud_stayed_masked && ud_restart_ok &&
                      chk_sw.reason == SchedReason::ORPHANED &&
                      g_cr_reg_3c_selfdel_ok);

        TEST_REPORT("KTEST", "CR-G3: Hierarchical budget, 0-budget resume & IRQ #UD/#PF/inflight-del",
                    ok_3a && ok_3b && ok_3c);
    }

    // Group 4: Permission monotonicity & isolation (Critical-7 / High-3,4,5,6,13 / Medium-1,5 / Low-2,3,4)
    {
        // Critical-7: SLICE-only RAM cannot escalate via Slice; RETYPE-only w/o GRANT inherits CommRights::NONE
        std::uint32_t r_slice_only = oz::sys_cap_mint(
            oz::CAP_RAM,
            oz::CapRights::for_ram(oz::SlotRights::NONE, oz::CommRights::NONE, oz::ObjectRights::Ram::SLICE).raw());
        std::uint32_t child_sliced = oz::sys_ram_slice(r_slice_only, 4);
        std::uint32_t esc_slot = oz::g_slot_allocator.allocate_one();
        clear_slot(esc_slot);
        int child_retype_perm = oz::sys_ram_retype(child_sliced, oz::ObjectType::Frame, 1, oz::CAP_SELF_CSPACE, esc_slot);
        int child_reset_perm = oz::sys_ram_reset(child_sliced);
        oz::sys_cap_delete(child_sliced);
        oz::sys_cap_delete(r_slice_only);

        std::uint32_t r_nogrant = oz::sys_cap_mint(
            oz::CAP_RAM,
            oz::CapRights::for_ram(oz::SlotRights::ALL, oz::CommRights::NONE, oz::ObjectRights::Ram::RETYPE).raw());
        std::uint32_t fr_nogrant = oz::sys_frame_alloc(r_nogrant, 1);
        std::uint32_t sep_c = 0, sep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &sep_c, &sep_s);
        oz::IPCMessage tx_msg{};
        tx_msg.has_cap = true;
        tx_msg.transferred_cap = fr_nogrant;
        int send_nogrant = oz::sys_call_ext(sep_c, &tx_msg, nullptr, oz::IPC_FLAG_NONBLOCK, 0);
        oz::sys_cap_delete(fr_nogrant);
        oz::sys_cap_delete(r_nogrant);
        bool c7_ok = (child_sliced != oz::INVALID_CAP_ID && child_retype_perm == oz::SYS_ERR_PERM &&
                      child_reset_perm == oz::SYS_ERR_PERM && send_nogrant == oz::SYS_ERR_PERM);

        // High-3: INSERT-only / NONE CNode rejects direct Derive/Revoke/Identify
        std::uint32_t cn_base = oz::sys_cnode_create(oz::CAP_RAM, 4);
        std::uint32_t n_tmp = oz::sys_notification_create(oz::CAP_RAM);
        oz::sys_cspace_cap_insert(cn_base, 0, n_tmp, oz::CapRights::ALL.raw(), 4);
        std::uint32_t cn_ins_only = oz::sys_cap_mint(
            cn_base, oz::CapRights::for_cnode(oz::SlotRights::ALL, oz::CommRights::NONE, oz::ObjectRights::CNode::INSERT).raw());
        std::uint32_t cn_none = oz::sys_cap_mint(
            cn_base, oz::CapRights::for_cnode(oz::SlotRights::ALL, oz::CommRights::NONE, oz::ObjectRights::CNode::NONE).raw());
        std::int64_t h3_drv = oz::CNodeHandle::borrow_root_slot(cn_ins_only).derive_slot(
            oz::encode_cptr(0, 4), oz::to_root_cptr(esc_slot), oz::CapRights::ALL.raw());
        std::int64_t h3_rev = oz::sys_invoke(oz::to_root_cptr(cn_none), static_cast<std::uint64_t>(oz::CNodeOp::Revoke), oz::encode_cptr(0, 4));
        oz::CapInfo h3_info{};
        std::int64_t h3_id = oz::CNodeHandle::borrow_root_slot(cn_none).identify(oz::encode_cptr(0, 4), &h3_info);
        oz::sys_cap_delete(cn_none);
        oz::sys_cap_delete(cn_ins_only);
        oz::sys_cap_delete(cn_base);
        bool h3_ok = (h3_drv == oz::SYS_ERR_PERM && h3_rev == oz::SYS_ERR_PERM && h3_id == oz::SYS_ERR_PERM);

        // High-4 & High-6: RecvNotification rejected on BindParent/SetFaultNotif & SendNotification mask forced
        std::uint32_t n_parent = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t n_parent_send = oz::sys_notification_create_sender(n_parent);
        std::uint32_t n_masked = oz::sys_notification_create_sender(
            n_parent, oz::CapRights::for_send_notification(oz::SlotRights::ALL, oz::CommRights::GRANT), 0x40ULL, 0x80ULL);
        std::uint32_t n_child = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t t_sched = oz::sys_tcb_create(oz::CAP_RAM);

        int h4_bp = oz::sys_notification_bind_parent(n_child, n_parent, 1);
        int h4_bs = oz::sys_tcb_set_fault_notification(t_sched, n_parent, 1);
        int h6_sig = oz::sys_notification_signal(n_masked, 0xAAULL, 0xBBULL);
        std::uint64_t h6_p1_lo = 0, h6_p1_hi = 0;
        oz::sys_notification_poll(n_parent, &h6_p1_lo, &h6_p1_hi);
        int h6_bp = oz::sys_notification_bind_parent(n_child, n_masked, 0xAAULL, 0xBBULL);
        ktest_notif_signal(n_child, 1);
        std::uint64_t h6_p2_lo = 0, h6_p2_hi = 0;
        oz::sys_notification_poll(n_parent, &h6_p2_lo, &h6_p2_hi);
        oz::sys_cap_delete(t_sched);
        oz::sys_cap_delete(n_child);
        oz::sys_cap_delete(n_masked);
        oz::sys_cap_delete(n_parent_send);
        oz::sys_cap_delete(n_parent);
        bool h4_h6_ok = (h4_bp == oz::SYS_ERR_INVALID_TYPE && h4_bs == oz::SYS_ERR_INVALID_TYPE &&
                         h6_sig == 0 && h6_p1_lo == 0x40ULL && h6_p1_hi == 0x80ULL &&
                         h6_bp == 0 && h6_p2_lo == 0x40ULL && h6_p2_hi == 0x80ULL);

        // High-13, Medium-1, Low-4: GENERIC_OP_DERIVE on CNode vs RecvEP w/ Frame, PTOp::MapFrame NO_CACHE & type/perm
        std::uint32_t cn_self_drv = oz::sys_cnode_create(oz::CAP_RAM, 4);
        std::uint32_t cn_drv_dest = oz::g_slot_allocator.allocate_one();
        clear_slot(cn_drv_dest);
        int h13_cn = oz::sys_cap_derive(cn_self_drv, cn_drv_dest,
                                        oz::CapRights::for_cnode(oz::SlotRights::ALL, oz::CommRights::NONE, oz::ObjectRights::CNode::LOOKUP).raw());
        auto h13_rep = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY_REVOKE),
            oz::to_root_cptr(sep_s),
            static_cast<std::uint64_t>(oz::GENERIC_OP_DERIVE),
            oz::CapRights::ALL.raw(), 0, 0, 0,
            oz::to_root_cptr(n_tmp),
            oz::to_root_cptr(esc_slot));
        oz::sys_cap_delete(cn_drv_dest);
        oz::sys_cap_delete(cn_self_drv);

        std::uint32_t pt1 = oz::sys_pagetable_alloc(oz::CAP_RAM, 1);
        std::uint32_t fr_cached = oz::sys_frame_alloc(oz::CAP_RAM, 1);
        std::uint32_t fr_cached_only = oz::sys_cap_mint(
            fr_cached, oz::CapRights::for_frame(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::Memory::READ | oz::ObjectRights::Memory::CACHED).raw());
        std::uint32_t fr_no_read = oz::sys_cap_mint(
            fr_cached, oz::CapRights::for_frame(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::Memory::WRITE).raw());
        int l4_type = oz::sys_pagetable_map_frame(pt1, 0, n_tmp, 0);
        int l4_perm = oz::sys_pagetable_map_frame(pt1, 0, fr_no_read, 0);
        int m1_nocache = oz::sys_pagetable_map_frame(pt1, 0, fr_cached_only, oz::MapFrameFlags::NO_CACHE);
        oz::sys_cap_delete(fr_no_read);
        oz::sys_cap_delete(fr_cached_only);
        oz::sys_cap_delete(fr_cached);
        oz::sys_cap_delete(pt1);

        // Medium-5, Low-2, Low-3: !DUPLICATE IOPort, DeriveSendEndpoint CommRights cap, is_same_kernel_object IRQ
        std::uint32_t io_nodup = oz::sys_cap_mint(
            oz::CAP_ROOT_IOPORT,
            oz::CapRights::for_ioport(oz::SlotRights::REVOKE, oz::CommRights::NONE,
                                      oz::ObjectRights::IOPort::PORT_IN | oz::ObjectRights::IOPort::PORT_OUT).raw());
        int m5_io = oz::sys_ioport_create(io_nodup, 0x80, 1, oz::CAP_SELF_CSPACE, esc_slot);
        oz::sys_cap_delete(io_nodup);

        std::uint32_t rep_nogrant = oz::sys_cap_mint(
            sep_s, oz::CapRights::for_recv_endpoint(oz::SlotRights::ALL, oz::CommRights::NONE, oz::ObjectRights::RecvEndpoint::ALL).raw());
        auto l2_dse_nogrant = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY_REVOKE),
            oz::to_root_cptr(rep_nogrant),
            static_cast<std::uint64_t>(oz::RecvEndpointOp::DeriveSendEndpoint),
            oz::CapRights::ALL.raw(), 1, 0, 0,
            oz::to_root_cptr(sep_c),
            oz::to_root_cptr(esc_slot));
        std::uint32_t rep_grant_only = oz::sys_cap_mint(
            sep_s, oz::CapRights::for_recv_endpoint(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::RecvEndpoint::ALL).raw());
        int l2_dse = oz::sys_recv_endpoint_derive_sender(rep_grant_only, sep_c, esc_slot, oz::CapRights::ALL, 1);
        oz::sys_cap_delete(rep_grant_only);
        oz::sys_cap_delete(rep_nogrant);
        oz::sys_cap_delete(sep_c);
        oz::sys_cap_delete(sep_s);

        std::uint32_t irq_a = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x53);
        std::uint32_t irq_b = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x53);
        std::uint32_t irq_d = oz::g_slot_allocator.allocate_one();
        clear_slot(irq_d);
        int l3_drv = oz::sys_cap_derive(irq_a, irq_b, irq_d, oz::CapRights::ALL.raw(), 0);
        oz::sys_cap_delete(irq_d);
        oz::sys_cap_delete(irq_b);
        oz::sys_cap_delete(irq_a);
        oz::sys_cap_delete(n_tmp);
        oz::g_slot_allocator.free(esc_slot);

        // High-5: TCBOp::SetFaultEp accepts SendEndpoint only (rejects RecvEndpoint);
        // deleting RecvEndpoint leaves waiter queued until BoundFaultEpData is revoked (Issue 0135)
        std::uint32_t h5_c = 0, h5_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &h5_c, &h5_s);
        std::uint32_t t_h5 = ktest_make_worker(sm_pf_crash_worker, 0x70094D000000ULL);
        int h5_recv_reject = oz::sys_tcb_set_fault_endpoint(t_h5, h5_s);
        std::uint32_t irq_h5 = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x54);
        int h5_irq_reject = oz::sys_tcb_set_fault_endpoint(t_h5, irq_h5);
        oz::sys_cap_delete(irq_h5);

        int h5_send_ok = oz::sys_tcb_set_fault_endpoint(t_h5, h5_c);
        int h5_clear_ok = oz::sys_tcb_set_fault_endpoint(t_h5, 0);
        int h5_rebind_ok = oz::sys_tcb_set_fault_endpoint(t_h5, h5_c);
        std::uint32_t h5_fn = oz::sys_notification_create(oz::CAP_RAM);
        ktest_bind_tcb_fault_notif(t_h5, h5_fn, 0x4505ULL);
        oz::sys_cap_delete(h5_s);
        std::uint32_t b_h5 = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(t_h5, b_h5);
        SchedResult h5_r = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_h5, 50000);
        std::uint64_t h5_badge = 0;
        int h5_poll_before = oz::sys_notification_poll(h5_fn, &h5_badge);
        oz::sys_cap_revoke(h5_c); // Revokes BoundFaultEpData -> falls back to BlockedOnFault + FaultNotif
        bool h5_fn_ok = (h5_poll_before == oz::SYS_ERR_WOULDBLOCK &&
                         oz::sys_notification_poll(h5_fn, &h5_badge) == 0 && h5_badge == 0x4505ULL &&
                         oz::sys_tcb_cancel_ipc(t_h5) == oz::SYS_ERR_INVALID_STATE);
        oz::sys_cap_delete(h5_fn);
        oz::sys_cap_delete(b_h5);
        oz::sys_cap_delete(t_h5);
        oz::sys_cap_delete(h5_c);
        bool h5_ok = (h5_recv_reject == oz::SYS_ERR_INVALID_TYPE &&
                      h5_irq_reject == oz::SYS_ERR_INVALID_TYPE &&
                      h5_send_ok == 0 && h5_clear_ok == 0 && h5_rebind_ok == 0 &&
                      h5_r.reason == SchedReason::BLOCKED && h5_fn_ok);

        bool misc_ok = (h13_cn == 0 && static_cast<std::int64_t>(h13_rep.rsi) == oz::SYS_ERR_INVALID &&
                        l4_type == oz::SYS_ERR_INVALID_TYPE && l4_perm == oz::SYS_ERR_PERM &&
                        m1_nocache == oz::SYS_ERR_PERM && m5_io == oz::SYS_ERR_PERM &&
                        l2_dse_nogrant.code == oz::SYS_ERR_PERM && l2_dse == oz::SYS_ERR_PERM &&
                        l3_drv == 0 && h5_ok);

        TEST_REPORT("KTEST", "CR-G4: Permission monotonicity, CNode LOOKUP/Derive, Notif badge & PT/IOPort/IRQ",
                    c7_ok && h3_ok && h4_h6_ok && misc_ok);
    }

    // Group 5: Root slot 1 collision, CapHandle::create(), ServerLoop, Notif::poll, Low-5 (Critical-12 / High-16 / Medium-8,9 / Low-5)
    {
        // Critical-12: Root slot 1 vs CPTR_ROOT
        oz::CapInfo slot1_chk{};
        bool slot1_free = (oz::sys_cap_identify(1, &slot1_chk) != 0);
        bool slot1_ep_ok = false, slot1_cs_ok = false;
        if (slot1_free) {
            std::uint32_t ep1_c = 0, ep1_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &ep1_c, &ep1_s);
            int cp1 = oz::sys_cap_copy(1, ep1_c, oz::CapRights::ALL.raw());
            oz::CapInfo id1{};
            int id_ok = oz::sys_cap_identify(1, &id1);
            int nb1 = oz::sys_call_ext(1, nullptr, nullptr, oz::IPC_FLAG_NONBLOCK, 0);
            oz::io::FileHandle fh1 = oz::io::FileHandle::from_slot(1, oz::StartupNodeType::STREAM);
            bool fh_valid = fh1.is_valid();
            int del1 = oz::sys_cap_delete(1);
            slot1_ep_ok = (cp1 == 0 && id_ok == 0 &&
                           id1.type == static_cast<std::uint8_t>(oz::CapType::SendEndpoint) &&
                           nb1 == oz::SYS_ERR_WOULDBLOCK && fh_valid && del1 == 0);
            oz::sys_cap_delete(ep1_c);
            oz::sys_cap_delete(ep1_s);

            std::uint32_t cn_s1 = oz::sys_cspace_create(oz::CAP_RAM);
            std::uint32_t n_s1 = oz::sys_notification_create(oz::CAP_RAM);
            ktest_notif_signal(n_s1, 0x777ULL);
            oz::sys_cspace_cap_insert(cn_s1, 2, n_s1, oz::CapRights::ALL.raw(), 12);
            std::uint32_t t_s1 = ktest_make_worker(cr_5_slot1_cs_worker, 0x700912000000ULL);
            oz::sys_cspace_cap_insert(cn_s1, oz::CAP_SELF_TCB, t_s1, oz::CapRights::ALL.raw(), 12);
            int cp_cn1 = oz::sys_cap_copy(1, cn_s1, oz::CapRights::ALL.raw());
            int set_cs1 = oz::sys_tcb_set_cspace(t_s1, 1);
            std::uint32_t b_s1 = oz::sys_sched_node_create(oz::CAP_RAM);
            g_cr_reg_5_slot1_poll_res = -1;
            g_cr_reg_5_slot1_badge = 0;
            oz::sys_tcb_bind_sched_node(t_s1, b_s1);
            SchedResult r_s1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_s1, 50000);
            int del_cn1 = oz::sys_cap_delete(1);
            oz::sys_cap_delete(t_s1);
            oz::sys_cap_delete(b_s1);
            oz::sys_cap_delete(n_s1);
            oz::sys_cap_delete(cn_s1);
            slot1_cs_ok = (cp_cn1 == 0 && set_cs1 == 0 && del_cn1 == 0 &&
                           r_s1.reason == SchedReason::ORPHANED &&
                           g_cr_reg_5_slot1_poll_res == 0 && g_cr_reg_5_slot1_badge == 0x777ULL);
        }

        // High-16: CapHandle::create() on exhausted RAM does NOT touch slot 4095
        oz::CapInfo chk4095{};
        bool slot4095_free = (oz::sys_cap_identify(4095, &chk4095) != 0);
        bool h16_ok = false;
        if (slot4095_free) {
            oz::g_slot_allocator.reserve_slot(4095);
            std::uint32_t sent = oz::sys_notification_create(oz::CAP_RAM);
            oz::sys_cap_copy(4095, sent, oz::CapRights::ALL.raw());

            std::uint32_t tiny_ram = oz::sys_ram_slice(oz::CAP_RAM, 1);
            std::uint32_t exhaust_fr = oz::sys_frame_alloc(tiny_ram, 1);
            {
                auto n_fail = oz::RecvNotificationHandle::create(tiny_ram);
                auto t_fail = oz::TCBHandle::create(tiny_ram);
                auto b_fail = oz::SchedNodeHandle::create(tiny_ram);
                auto c_fail = oz::CNodeHandle::create(4, tiny_ram);
                h16_ok = (!n_fail.is_valid() && !t_fail.is_valid() && !b_fail.is_valid() && !c_fail.is_valid());
            }
            oz::CapInfo sent_after{};
            int sig_sent = ktest_notif_signal(4095, 0x99ULL);
            h16_ok = h16_ok && (oz::sys_cap_identify(4095, &sent_after) == 0 && sig_sent == 0);

            oz::sys_cap_delete(4095);
            oz::g_slot_allocator.free(4095);
            oz::sys_cap_delete(sent);
            oz::sys_cap_delete(exhaust_fr);
            oz::sys_cap_delete(tiny_ram);
        }

        // Medium-9: RecvNotificationHandle::poll negative SYS_ERR_WOULDBLOCK
        auto n_empty = oz::RecvNotificationHandle::create(oz::CAP_RAM);
        std::uint64_t dummy_b = 0;
        std::int64_t poll_empty = n_empty.poll(&dummy_b);
        bool m9_ok = (poll_empty == oz::SYS_ERR_WOULDBLOCK);

        // Medium-8: ServerLoop invalid EP exits cleanly & occupied slot recovery works
        oz::ipc::ServerLoop bad_loop(oz::EndpointHandle::from(oz::encode_cptr(4094, 12)), false);
        oz::OzError bad_err = bad_loop.run([](oz::ipc::ServerContext&) {
            return oz::ipc::ServerReply::from_response(0ULL);
        });

        std::uint32_t sl_ep_c = 0, sl_ep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &sl_ep_c, &sl_ep_s);

        g_cr_reg_ep_c = sl_ep_s;
        g_cr_reg_ep_b = sl_ep_c;
        g_cr_reg_secret_notif = n_empty.cap();
        g_cr_reg_5_sl_empty_cap_seen = false;
        g_cr_reg_5_sl_err = oz::OzError::Success;

        std::uint32_t sl_srv_t = ktest_make_worker(cr_5_sl_worker, 0x700913000000ULL);
        std::uint32_t sl_cli_t = ktest_make_worker(cr_5_sl_cli_worker, 0x700914000000ULL);
        std::uint32_t sl_srv_b = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t sl_cli_b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(sl_srv_t, sl_srv_b);

        std::uint32_t peek_slot = oz::g_slot_allocator.allocate_one();
        oz::g_slot_allocator.free(peek_slot);
        oz::sys_cap_copy(peek_slot, n_empty.cap(), oz::CapRights::ALL.raw()); // silently occupy peek_slot!

        ktest_switch(oz::CAP_ROOT_SCHED_NODE, sl_srv_b, 50000); // recovers occupied peek_slot via Recv then enters blocking Recv
        oz::sys_tcb_bind_sched_node(sl_cli_t, sl_cli_b);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, sl_cli_b, 50000); // sends cap & gets reply cleanly
        oz::sys_cap_revoke(sl_ep_s);
        oz::sys_cap_delete(sl_ep_s);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, sl_srv_b, 50000); // wakes ServerLoop cleanly on EP death
        bool m8_ok = (bad_err != oz::OzError::Success && g_cr_reg_5_sl_empty_cap_seen &&
                      g_cr_reg_5_sl_err != oz::OzError::Success);
        oz::sys_cap_delete(peek_slot);
        oz::g_slot_allocator.free(peek_slot);
        oz::g_slot_allocator.free(sl_ep_c);
        oz::sys_cap_delete(sl_srv_t);
        oz::sys_cap_delete(sl_cli_t);
        oz::sys_cap_delete(sl_srv_b);
        oz::sys_cap_delete(sl_cli_b);

        // Low-5: sys_reply_and_recv Syscall::Reply with non-zero recv_slot zeroes r13
        std::uint32_t l5_c = 0, l5_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &l5_c, &l5_s);
        std::uint32_t l5_slot = oz::g_slot_allocator.allocate_one();
        clear_slot(l5_slot);
        g_cr_reg_ep_c = l5_s;
        g_cr_reg_low5_slot = l5_slot;
        g_cr_reg_5_low5_res = -1;
        std::uint32_t l5_srv = ktest_make_worker(cr_5_low5_srv_worker, 0x700915000000ULL);
        std::uint32_t l5_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(l5_srv, l5_bat);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, l5_bat, 50000);
        oz::IPCMessage l5_req{}, l5_resp{};
        bool l5_call_ok = oz::sys_call(l5_c, &l5_req, &l5_resp);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, l5_bat, 50000); // let l5_srv finish storing g_cr_reg_5_low5_res
        oz::g_slot_allocator.free(l5_slot);
        oz::sys_cap_delete(l5_srv);
        oz::sys_cap_delete(l5_bat);
        oz::sys_cap_delete(l5_c);
        oz::sys_cap_delete(l5_s);
        bool l5_ok = (l5_call_ok && l5_resp.data[0] == 0x1055ULL && g_cr_reg_5_low5_res == 0);

        TEST_REPORT("KTEST", "CR-G5: Root slot 1 ABI, CapHandle::create(4095), ServerLoop, Notif::poll & Low-5",
                    slot1_ep_ok && slot1_cs_ok && h16_ok && m9_ok && m8_ok && l5_ok);
    }
}

REGISTER_TEST_SUITE("regressions/code_review_regression", run_code_review_regression_tests);


// =============================================================================
// 36. Hardening Design Regression Tests
// =============================================================================
static volatile bool g_hard_promo_spin = false;
static volatile bool g_hard_promo_entered = false;
static std::uint32_t g_hard_promo_srv_ep = 0;
static std::uint32_t g_hard_promo_cli_ep = 0;

static void hard_promo_srv_worker() {
    oz::IPCMessage rep{}, req{};
    if (oz::sys_reply_and_recv(g_hard_promo_srv_ep, nullptr, &req) == 0) {
        g_hard_promo_entered = true;
        while (g_hard_promo_spin) {
            __asm__ volatile("pause");
        }
        oz::sys_reply_and_recv(0, &rep, nullptr);
    }
    worker_exit();
}

static void hard_promo_cli_worker() {
    oz::IPCMessage req{}, rep{};
    req.data[0] = 0x1234;
    oz::sys_call(g_hard_promo_cli_ep, &req, &rep);
    worker_exit();
}

static std::uint32_t g_hard_irq_cap = 0;
static std::uint32_t g_hard_irq_notif = 0;
static std::uint32_t g_hard_irq_h1_tcb = 0;
static volatile int g_hard_irq_kill_count = 0;

static void hard_irq_victim_worker() {
    std::uint64_t lo = 0;
    (void)oz::sys_irq_ack(g_hard_irq_cap);
    if (oz::sys_notification_wait(g_hard_irq_notif, &lo) == 0) {
        oz::sys_cap_revoke(g_hard_irq_h1_tcb);
        oz::sys_cap_delete(g_hard_irq_h1_tcb);
    }
    worker_exit();
}

static void hard_irq_survivor_worker() {
    std::uint64_t lo = 0;
    (void)oz::sys_irq_ack(g_hard_irq_cap);
    if (oz::sys_notification_wait(g_hard_irq_notif, &lo) == 0) {
        g_hard_irq_kill_count = g_hard_irq_kill_count + 1;
        (void)oz::sys_irq_ack(g_hard_irq_cap);
    }
    worker_exit();
}

static std::uint32_t g_hard_pend_notif = 0;
static volatile int g_hard_pend_step = 0;
static volatile int g_hard_pend_wait_res = -999;

static void hard_pending_irq_reply_worker() {
    std::uint64_t lo = 0;
    g_hard_pend_step = 1;
    g_hard_pend_wait_res = oz::sys_notification_wait(g_hard_pend_notif, &lo);
    g_hard_pend_step = 2;
    worker_exit();
}

static std::uint32_t g_hard_zero_ran = 0;
static void hard_zero_budget_worker() {
    g_hard_zero_ran = g_hard_zero_ran + 1;
    worker_exit();
}

static constexpr std::size_t HARD_CHAIN_LEN = 31;
static std::uint32_t g_hard_chain_scheds[HARD_CHAIN_LEN]{};
static std::uint32_t g_hard_chain_extra_sched = 0;
static volatile std::size_t g_hard_chain_idx = 0;
static volatile std::int64_t g_hard_chain_deadlk_res = 0;

static void hard_chain_worker() {
    std::size_t idx = g_hard_chain_idx;
    if (idx + 1 < HARD_CHAIN_LEN) {
        g_hard_chain_idx = idx + 1;
        ktest_switch(g_hard_chain_scheds[idx], g_hard_chain_scheds[idx + 1], 50000);
    } else {
        SchedResult over = ktest_switch(g_hard_chain_scheds[idx], g_hard_chain_extra_sched, 12345);
        g_hard_chain_deadlk_res = static_cast<std::int64_t>(over.reason);
    }
    worker_exit();
}

void run_hardening_regression_tests() {
    oz::sys_debug_print("\n\r--- 36. Hardening Design Regression Tests ---\n\r");

    // 1. PageTable::MapFrame req_flags / READ check & index-only MapTable/Unmap validation
    {
        std::uint32_t ram = oz::sys_ram_slice(oz::CAP_RAM, 64);
        std::uint32_t pt2 = oz::sys_pagetable_alloc(ram, 2);
        std::uint32_t pt = oz::sys_pagetable_alloc(ram, 1);
        std::uint32_t pt_child = oz::sys_pagetable_alloc(ram, 1);
        std::uint32_t iopt2 = oz::sys_io_pagetable_alloc(ram, 2);
        std::uint32_t iopt_child = oz::sys_io_pagetable_alloc(ram, 1);
        std::uint32_t fr = oz::sys_frame_alloc(ram, 1);
        std::uint32_t fr_wo = oz::sys_cap_mint(
            fr, oz::CapRights::for_frame(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::Memory::WRITE).raw());

        int unk1 = oz::sys_pagetable_map_frame(pt, 0, fr, 0x07ULL);
        int unk2 = oz::sys_pagetable_map_frame(pt, 0, fr, (1ULL << 8));
        int no_rd = oz::sys_pagetable_map_frame(pt, 1, fr_wo, oz::MapFrameFlags::WRITABLE);
        int ok_rd = oz::sys_pagetable_map_frame(pt, 2, fr, oz::MapFrameFlags::WRITABLE);

        int pt_unmap_va = oz::sys_pt_unmap(pt, 0x400000ULL);
        auto pt_mt_va = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY),
            oz::to_root_cptr(pt2),
            static_cast<std::uint64_t>(oz::PTOp::MapTable),
            0x400000ULL, 0, 0, 0,
            oz::to_root_cptr(pt_child), 0);
        int iopt_unmap_va = oz::sys_iopt_unmap(iopt2, 0x400000ULL);
        int iopt_mt_va = oz::sys_iopt_map_table(iopt2, 512, iopt_child);

        TEST_REPORT("KTEST", "Hardening [1/8] PageTable req_flags / READ & index-only ABI guards",
                    unk1 == oz::SYS_ERR_INVALID && unk2 == oz::SYS_ERR_INVALID &&
                    no_rd == oz::SYS_ERR_PERM && ok_rd == 0 &&
                    pt_unmap_va == oz::SYS_ERR_INVALID &&
                    static_cast<std::int64_t>(pt_mt_va.rsi) == oz::SYS_ERR_INVALID &&
                    iopt_unmap_va == oz::SYS_ERR_INVALID && iopt_mt_va == oz::SYS_ERR_INVALID);

        oz::sys_cap_delete(fr_wo);
        oz::sys_cap_delete(fr);
        oz::sys_cap_delete(iopt_child);
        oz::sys_cap_delete(iopt2);
        oz::sys_cap_delete(pt_child);
        oz::sys_cap_delete(pt);
        oz::sys_cap_delete(pt2);
        oz::sys_cap_delete(ram);
    }

    // 2. IRQHandler ObjectRights separation (CONFIGURE_BUDGET vs TRIGGER vs BIND_MSI)
    {
        std::uint32_t irq = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x80);
        std::uint32_t irq_cfg = oz::sys_cap_mint(
            irq, oz::CapRights::for_irq_handler(oz::SlotRights::ALL, oz::CommRights::NONE, oz::ObjectRights::IRQHandler::CONFIGURE_BUDGET).raw());
        std::uint32_t irq_trg = oz::sys_cap_mint(
            irq, oz::CapRights::for_irq_handler(oz::SlotRights::ALL, oz::CommRights::NONE, oz::ObjectRights::IRQHandler::TRIGGER).raw());
        std::uint32_t irq_nobind = oz::sys_cap_mint(
            irq, oz::CapRights::for_irq_handler(
                oz::SlotRights::ALL, oz::CommRights::GRANT,
                oz::ObjectRights::IRQHandler::CONFIGURE_BUDGET | oz::ObjectRights::IRQHandler::TRIGGER | oz::ObjectRights::IRQHandler::SET_NOTIFICATION).raw());

        int trg_denied = oz::sys_irq_trigger(irq_cfg);
        int cfg_denied = oz::sys_irq_configure_budget(irq_trg, 1000, 0);

        std::uint32_t ahci_gid = 0xFFFFFFFFU, ahci_sbdf = 0;
        std::uint32_t gcnt = 0;
        if (oz::sys_device_control_get_group_count(oz::CAP_DEVICE_CONTROL, &gcnt) == 0) {
            for (std::uint32_t g = 0; g < gcnt && ahci_gid == 0xFFFFFFFFU; ++g) {
                std::uint32_t dcnt = 0;
                if (oz::sys_device_control_get_group_device_count(oz::CAP_DEVICE_CONTROL, g, &dcnt) != 0) continue;
                for (std::uint32_t i = 0; i < dcnt; ++i) {
                    std::uint32_t sbdf = 0, vd = 0, cls = 0;
                    if (oz::sys_device_control_get_group_device_info(oz::CAP_DEVICE_CONTROL, g, i, &sbdf, &vd, &cls) == 0 && cls == 0x010601U) {
                        ahci_gid = g;
                        ahci_sbdf = sbdf;
                        break;
                    }
                }
            }
        }
        int msi_denied = oz::SYS_ERR_PERM;
        if (ahci_gid != 0xFFFFFFFFU) {
            std::uint32_t grp = oz::g_slot_allocator.allocate_one();
            std::uint32_t dev = oz::g_slot_allocator.allocate_one();
            if (oz::sys_device_control_create_group(oz::CAP_DEVICE_CONTROL, ahci_gid, oz::CAP_SELF_CSPACE, grp) == 0 &&
                oz::sys_iommu_group_create_device(grp, ahci_sbdf, oz::CAP_SELF_CSPACE, dev) == 0) {
                msi_denied = oz::sys_device_configure_msi(dev, 0, irq_nobind);
                oz::sys_cap_delete(dev);
            }
            oz::sys_cap_delete(grp);
            oz::g_slot_allocator.free(dev);
            oz::g_slot_allocator.free(grp);
        }

        TEST_REPORT("KTEST", "Hardening [2/8] IRQHandler CONFIGURE_BUDGET/TRIGGER/BIND_MSI separation",
                    trg_denied == oz::SYS_ERR_PERM && cfg_denied == oz::SYS_ERR_PERM &&
                    msi_denied == oz::SYS_ERR_PERM);

        oz::sys_cap_delete(irq_nobind);
        oz::sys_cap_delete(irq_trg);
        oz::sys_cap_delete(irq_cfg);
        oz::sys_cap_delete(irq);
    }

    // 3. promote_call_subchain SchedNodeNotifyTx ordering (wakeup notification on client destruction)
    {
        oz::sys_endpoint_create(oz::CAP_RAM, &g_hard_promo_cli_ep, &g_hard_promo_srv_ep);
        g_hard_promo_spin = true;
        g_hard_promo_entered = false;

        std::uint32_t srv_tcb = ktest_make_worker(hard_promo_srv_worker, 0x700D00000000ULL);
        std::uint32_t srv_sched = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t srv_notif = oz::sys_notification_create(oz::CAP_RAM);
        ktest_bind_sched_node_notif(srv_sched, srv_notif, 0x5A01ULL);
        oz::sys_tcb_bind_sched_node(srv_tcb, srv_sched);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_sched, 50000); // srv enters Recv(g_hard_promo_srv_ep)
        std::uint64_t drain_bdg = 0;
        oz::sys_notification_poll(srv_notif, &drain_bdg); // clear initial bind readiness edge

        std::uint32_t cli_tcb = ktest_make_worker(hard_promo_cli_worker, 0x700D01000000ULL);
        std::uint32_t cli_sched = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(cli_tcb, cli_sched);
        SchedResult cr = ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_sched, 2000); // cli calls srv, srv spins until TIMEOUT

        std::uint64_t bdg_before = 0;
        bool not_ready_before = (oz::sys_notification_poll(srv_notif, &bdg_before) == oz::SYS_ERR_WOULDBLOCK);

        oz::sys_cap_revoke(cli_tcb);
        oz::sys_cap_delete(cli_tcb); // destroys caller while srv is Runnable in Call -> promotes srv
        std::uint64_t bdg_after = 0;
        bool notif_fired = (oz::sys_notification_poll(srv_notif, &bdg_after) == 0 && bdg_after == 0x5A01ULL);

        g_hard_promo_spin = false;
        SchedResult sr = ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_sched, 50000);

        TEST_REPORT("KTEST", "Hardening [3/8] promote_call_subchain wakeup notif on client death",
                    g_hard_promo_entered && cr.reason == SchedReason::TIMEOUT &&
                    not_ready_before && notif_fired && sr.reason == SchedReason::ORPHANED);

        oz::sys_cap_delete(cli_sched);
        oz::sys_cap_delete(srv_tcb);
        oz::sys_cap_delete(srv_sched);
        oz::sys_cap_delete(srv_notif);
        oz::sys_cap_delete(g_hard_promo_srv_ep);
        oz::sys_cap_delete(g_hard_promo_cli_ep);
    }

    // 4. IRQ handler death while budget > 0 leaves IRQ cleanly reusable via Ack
    {
        std::uint32_t irq = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x81);
        std::uint32_t ev_n = oz::sys_notification_create(oz::CAP_RAM);
        g_hard_irq_cap = irq;
        g_hard_irq_notif = ev_n;
        g_hard_irq_kill_count = 0;

        ktest_bind_irq_notif(irq, ev_n, 1ULL);
        oz::sys_irq_configure_budget(irq, 50000, 0);

        g_hard_irq_h1_tcb = ktest_make_worker(hard_irq_victim_worker, 0x700D03000000ULL);
        std::uint32_t h1_sched = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(g_hard_irq_h1_tcb, h1_sched);
        oz::sys_irq_bind_sched_node(irq, h1_sched);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, h1_sched, 50000); // H1 calls Ack and waits

        oz::sys_irq_trigger(irq); // H1 gets IRQ -> self-deletes H1 while inside V_IRQ

        std::uint32_t h2_tcb = ktest_make_worker(hard_irq_survivor_worker, 0x700D04000000ULL);
        std::uint32_t h2_sched = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(h2_tcb, h2_sched);
        oz::sys_irq_bind_sched_node(irq, h2_sched);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, h2_sched, 50000); // H2 calls Ack and waits

        oz::sys_irq_trigger(irq);

        TEST_REPORT("KTEST", "Hardening [4/8] IRQ handler death w/ remaining budget cleanly recovers via Ack",
                    g_hard_irq_kill_count == 1);

        oz::sys_irq_configure_budget(irq, 0, 0);
        oz::sys_cap_delete(h2_sched);
        oz::sys_cap_delete(h2_tcb);
        oz::sys_cap_delete(h1_sched);
        oz::sys_cap_delete(ev_n);
        oz::sys_cap_delete(irq);
    }

    // 5. Accumulated Notification bit before initial Wait returns immediately (no pending flag needed)
    {
        std::uint32_t irq = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x82);
        std::uint32_t ev_n = oz::sys_notification_create(oz::CAP_RAM);
        g_hard_pend_notif = ev_n;
        g_hard_pend_step = 0;
        g_hard_pend_wait_res = -999;

        ktest_bind_irq_notif(irq, ev_n, 0x82ULL);
        oz::sys_irq_configure_budget(irq, 50000, 0);
        oz::sys_irq_ack(irq);
        oz::sys_irq_trigger(irq); // accumulates bit 0x82 in ev_n before any waiter calls Wait

        std::uint32_t w_tcb = ktest_make_worker(hard_pending_irq_reply_worker, 0x700D05000000ULL);
        std::uint32_t w_sched = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(w_tcb, w_sched);
        SchedResult r = ktest_switch(oz::CAP_ROOT_SCHED_NODE, w_sched, 50000);

        TEST_REPORT("KTEST", "Hardening [5/8] Pre-wait IRQ accumulates in Notification & wakes Wait immediately",
                    r.reason == SchedReason::ORPHANED && g_hard_pend_step == 2 && g_hard_pend_wait_res == 0);

        oz::sys_irq_configure_budget(irq, 0, 0);
        oz::sys_cap_delete(w_sched);
        oz::sys_cap_delete(w_tcb);
        oz::sys_cap_delete(ev_n);
        oz::sys_cap_delete(irq);
    }

    // 6. Notification::bind_parent immediate unread signal propagation
    {
        std::uint32_t n_parent_s = 0, n_parent = 0;
        std::uint32_t n_child_s = 0, n_child = 0;
        oz::sys_notification_create_pair(oz::CAP_RAM, &n_parent_s, &n_parent);
        oz::sys_notification_create_pair(oz::CAP_RAM, &n_child_s, &n_child);
        oz::sys_notification_signal(n_child_s, 0x10ULL);

        int bp_res = oz::sys_notification_bind_parent(n_child, n_parent_s, (1ULL << 5));
        std::uint64_t p_val = 0;
        int poll_res = oz::sys_notification_poll(n_parent, &p_val);

        TEST_REPORT("KTEST", "Hardening [6/8] Notification::bind_parent propagates pre-existing signals",
                    bp_res == 0 && poll_res == 0 && p_val == (1ULL << 5));

        oz::sys_cap_delete(n_child_s);
        oz::sys_cap_delete(n_child);
        oz::sys_cap_delete(n_parent_s);
        oz::sys_cap_delete(n_parent);
    }

    // 7. SchedNodeOp::Switch depth overflow preserves 0 budget & Switch(quantum>0) replenishes
    {
        g_hard_chain_idx = 0;
        g_hard_chain_deadlk_res = 0;
        std::uint32_t tcbs[HARD_CHAIN_LEN]{};
        for (std::size_t i = 0; i < HARD_CHAIN_LEN; ++i) {
            tcbs[i] = ktest_make_worker(hard_chain_worker, 0x700D10000000ULL + (i * 0x1000000ULL));
            g_hard_chain_scheds[i] = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(tcbs[i], g_hard_chain_scheds[i]);
        }

        g_hard_zero_ran = 0;
        std::uint32_t z_tcb = ktest_make_worker(hard_zero_budget_worker, 0x700D30000000ULL);
        g_hard_chain_extra_sched = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(z_tcb, g_hard_chain_extra_sched);

        SchedResult chain_res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, g_hard_chain_scheds[0], 50000);
        // After DEADLK, g_hard_chain_extra_sched must still have remaining == 0 (TIMEOUT)
        SchedResult after_deadlk = ktest_switch(oz::CAP_ROOT_SCHED_NODE, g_hard_chain_extra_sched, 0);
        bool zero_before = (g_hard_zero_ran == 0);
        // Now replenish & switch via SchedNodeOp::Switch(time_limit_us > 0)
        SchedResult after_rep = ktest_switch(oz::CAP_ROOT_SCHED_NODE, g_hard_chain_extra_sched, 50000);

        TEST_REPORT("KTEST", "Hardening [7/8] SchedNodeOp::Switch DEADLK no-mutation & zero-budget replenishment",
                    chain_res.reason == SchedReason::ORPHANED &&
                    g_hard_chain_deadlk_res == oz::SYS_ERR_DEADLK &&
                    after_deadlk.reason == SchedReason::TIMEOUT && zero_before &&
                    after_rep.reason == SchedReason::ORPHANED && g_hard_zero_ran == 1);

        oz::sys_cap_delete(g_hard_chain_extra_sched);
        oz::sys_cap_delete(z_tcb);
        for (std::size_t i = 0; i < HARD_CHAIN_LEN; ++i) {
            oz::sys_cap_delete(g_hard_chain_scheds[i]);
            oz::sys_cap_delete(tcbs[i]);
        }
    }

    // 8. Syscall boundary validation (rsi upper bits, IOPort 0x10000, ChannelMode, SetGuard, OzError::NotSupported)
    {
        std::int64_t rsi_hi = oz::sys_invoke(
            oz::to_root_cptr(oz::CAP_SELF_CSPACE),
            (1ULL << 16) | static_cast<std::uint64_t>(oz::CNodeOp::Identify),
            oz::to_root_cptr(oz::CAP_SELF_CSPACE));

        std::uint32_t tmp_slot = oz::g_slot_allocator.allocate_one();
        std::int64_t iop_in_hi = oz::sys_invoke(
            oz::to_root_cptr(oz::CAP_ROOT_IOPORT),
            static_cast<std::uint64_t>(oz::IOPortOp::In),
            0x10000ULL, 1);
        std::int64_t iop_out_hi = oz::sys_invoke(
            oz::to_root_cptr(oz::CAP_ROOT_IOPORT),
            static_cast<std::uint64_t>(oz::IOPortOp::Out),
            0x10000ULL, 1, 0);
        auto iop_cr_base = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call),
            oz::to_root_cptr(oz::CAP_ROOT_IOPORT),
            static_cast<std::uint64_t>(oz::IOPortOp::Create),
            0x10000ULL, 1, 0, 0, 0, oz::to_root_cptr(tmp_slot));
        auto iop_cr_cnt = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call),
            oz::to_root_cptr(oz::CAP_ROOT_IOPORT),
            static_cast<std::uint64_t>(oz::IOPortOp::Create),
            0, 0x10001ULL, 0, 0, 0, oz::to_root_cptr(tmp_slot));

        std::uint32_t ep_c = 0, ep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
        auto bad_mode = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call),
            oz::to_root_cptr(ep_s),
            static_cast<std::uint64_t>(oz::RecvEndpointOp::CreateSendEndpoint),
            oz::CapRights::ALL.raw(), 0, 99, 0, 0, oz::to_root_cptr(tmp_slot));

        std::uint32_t send_ok = 0;
        oz::CapInfo send_info{};
        auto norm_send = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call),
            oz::to_root_cptr(ep_s),
            static_cast<std::uint64_t>(oz::RecvEndpointOp::CreateSendEndpoint),
            oz::CapRights::ALL.raw(), 0x42, static_cast<std::uint64_t>(oz::ChannelMode::BLOCKING),
            0, 0, oz::to_root_cptr(tmp_slot));
        if (norm_send.code == 0 && norm_send.has_cap) {
            send_ok = tmp_slot;
            oz::sys_cap_identify(send_ok, &send_info);
        }

        std::uint32_t sub_cn = oz::sys_cspace_create(oz::CAP_RAM);
        std::int64_t guard_zero_bad = oz::sys_invoke(
            oz::to_root_cptr(oz::CAP_SELF_CSPACE),
            static_cast<std::uint64_t>(oz::CNodeOp::SetGuard),
            oz::to_root_cptr(sub_cn), 1, 0);
        std::int64_t guard_over_bad = oz::sys_invoke(
            oz::to_root_cptr(oz::CAP_SELF_CSPACE),
            static_cast<std::uint64_t>(oz::CNodeOp::SetGuard),
            oz::to_root_cptr(sub_cn), 0x10ULL, 4);
        std::int64_t guard_ok = oz::sys_invoke(
            oz::to_root_cptr(oz::CAP_SELF_CSPACE),
            static_cast<std::uint64_t>(oz::CNodeOp::SetGuard),
            oz::to_root_cptr(sub_cn), 0x5ULL, 4);

        bool err_map_ok = (oz::to_oz_error(oz::SYS_ERR_NOT_SUPPORTED) == oz::OzError::NotSupported);

        TEST_REPORT("KTEST", "Hardening [8/8] Syscall boundary validation & OzError::NotSupported",
                    rsi_hi == oz::SYS_ERR_INVALID &&
                    iop_in_hi == oz::SYS_ERR_INVALID && iop_out_hi == oz::SYS_ERR_INVALID &&
                    static_cast<std::int64_t>(iop_cr_base.rsi) == oz::SYS_ERR_INVALID &&
                    static_cast<std::int64_t>(iop_cr_cnt.rsi) == oz::SYS_ERR_INVALID &&
                    static_cast<std::int64_t>(bad_mode.rsi) == oz::SYS_ERR_INVALID &&
                    send_ok != 0 && oz::CapRights::from_raw(send_info.rights).object == 0 &&
                    guard_zero_bad == oz::SYS_ERR_INVALID && guard_over_bad == oz::SYS_ERR_INVALID &&
                    guard_ok == 0 && err_map_ok);

        if (send_ok != 0) oz::sys_cap_delete(send_ok);
        oz::g_slot_allocator.free(tmp_slot);
        oz::sys_cap_delete(sub_cn);
        oz::sys_cap_delete(ep_s);
        oz::sys_cap_delete(ep_c);
    }
}

REGISTER_TEST_SUITE("regressions/hardening_regression", run_hardening_regression_tests);


// =============================================================================
// 37. Hardening Suite 2 Regression Tests (4 Design Docs)
// =============================================================================
static std::uint32_t g_h2_cancel_ep_c = 0;
static std::uint32_t g_h2_cancel_ep_s = 0;
static std::uint32_t g_h2_cancel_cap  = 0;
static volatile int  g_h2_cancel_res  = -999;

static void h2_cancel_copy_revoke_worker() {
    oz::IPCMessage msg{}, rep{};
    auto res = oz::sys_invoke_ipc(
        oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY_REVOKE),
        oz::to_root_cptr(g_h2_cancel_ep_c),
        0, 0, 0, 0, 0,
        oz::to_root_cptr(g_h2_cancel_cap),
        oz::CPTR_NULL);
    g_h2_cancel_res = static_cast<int>(res.code);
    (void)msg;
    (void)rep;
    worker_exit();
}

static volatile int g_h2_frozen_spin = 0;
static void h2_frozen_spin_worker() {
    while (g_h2_frozen_spin) {
        __asm__ volatile("pause");
    }
    worker_exit();
}

static std::uint32_t g_h2_frozen_root_b = 0;
static std::uint32_t g_h2_frozen_tail_b = 0;
static void h2_frozen_root_worker() {
    ktest_switch(g_h2_frozen_root_b, g_h2_frozen_tail_b, 50000);
    worker_exit();
}

static constexpr std::size_t H2_CHAIN_LEN = 30;
static std::uint32_t g_h2_chain_scheds[H2_CHAIN_LEN]{};
static volatile std::size_t g_h2_chain_idx = 0;
static volatile std::int64_t g_h2_bypass_res = 0;
static void h2_chain_bypass_worker() {
    std::size_t idx = g_h2_chain_idx;
    if (idx + 1 < H2_CHAIN_LEN) {
        g_h2_chain_idx = idx + 1;
        ktest_switch(g_h2_chain_scheds[idx], g_h2_chain_scheds[idx + 1], 50000);
    } else {
        SchedResult r = ktest_switch(g_h2_chain_scheds[idx], g_h2_frozen_root_b, 50000);
        g_h2_bypass_res = static_cast<std::int64_t>(r.reason);
    }
    worker_exit();
}

static std::uint32_t g_h2_wr_mid_self_b = 0;
static std::uint32_t g_h2_wr_mid_next_b = 0;
static std::uint32_t g_h2_wr_mid_b_to_revoke = 0;
static volatile std::int64_t g_h2_wr_reason = -1;
static void h2_wait_return_mid_worker() {
    g_h2_wr_reason = oz::sys_sched_node_switch(g_h2_wr_mid_self_b, g_h2_wr_mid_next_b, 50000);
    worker_exit();
}
static void h2_wait_return_tail_worker() {
    oz::sys_cap_revoke(g_h2_wr_mid_b_to_revoke);
    worker_exit();
}

static std::uint32_t g_h2_idle_cli_ep = 0;
static std::uint32_t g_h2_idle_srv_ep = 0;
static std::uint32_t g_h2_idle_blk_ep_c = 0;
static void h2_idle_cli_worker() {
    oz::IPCMessage req{}, rep{};
    oz::sys_call(g_h2_idle_cli_ep, &req, &rep);
    worker_exit();
}
static void h2_idle_srv_worker() {
    oz::IPCMessage req{}, rep{}, blk{};
    if (oz::sys_recv(g_h2_idle_srv_ep, &req) == 0) {
        oz::sys_call(g_h2_idle_blk_ep_c, &req, &blk);
        oz::sys_reply_and_recv(0, &rep, nullptr);
    }
    worker_exit();
}

static std::uint32_t g_h2_irq_lo = 0;
static std::uint32_t g_h2_irq_hi = 0;
static std::uint32_t g_h2_irq_lo_notif = 0;
static std::uint32_t g_h2_irq_hi_notif = 0;
static std::uint32_t g_h2_lo_tcb = 0;
static std::uint32_t g_h2_hi_action = 0; // 1 = kill lo, 2 = kill srv_b
static std::uint32_t g_h2_srv_b_tcb = 0;
static std::uint32_t g_h2_call_cli_ep = 0;
static std::uint32_t g_h2_call_srv_ep = 0;
static volatile int  g_h2_lo_next_got = 0;
static volatile int  g_h2_bystander_got = 0;

static void h2_irq_lo_victim_worker() {
    std::uint64_t lo = 0;
    (void)oz::sys_irq_ack(g_h2_irq_lo);
    if (oz::sys_notification_wait(g_h2_irq_lo_notif, &lo) == 0) {
        oz::sys_irq_trigger(g_h2_irq_hi);
    }
    worker_exit();
}
static void h2_irq_hi_worker() {
    std::uint64_t lo = 0;
    (void)oz::sys_irq_ack(g_h2_irq_hi);
    if (oz::sys_notification_wait(g_h2_irq_hi_notif, &lo) == 0) {
        if (g_h2_hi_action == 1) {
            oz::sys_cap_revoke(g_h2_lo_tcb);
            oz::sys_cap_delete(g_h2_lo_tcb);  // kill H_lo while irq_lo domain is paused
        } else if (g_h2_hi_action == 2) {
            oz::sys_cap_revoke(g_h2_srv_b_tcb);
            oz::sys_cap_delete(g_h2_srv_b_tcb); // unwind paused irq_lo while H_lo2 stays BlockedOnFault
        }
    }
    worker_exit();
}
static void h2_irq_lo_next_worker() {
    std::uint64_t lo = 0;
    (void)oz::sys_irq_ack(g_h2_irq_lo);
    if (oz::sys_notification_wait(g_h2_irq_lo_notif, &lo) == 0) {
        g_h2_lo_next_got = 1;
    }
    worker_exit();
}
static void h2_irq_lo_blocked_caller() {
    std::uint64_t lo = 0;
    (void)oz::sys_irq_ack(g_h2_irq_lo);
    if (oz::sys_notification_wait(g_h2_irq_lo_notif, &lo) == 0) {
        *reinterpret_cast<volatile std::uint64_t*>(0x1000ULL) = 0xDEADBEEFULL;
    }
    worker_exit();
}
static void h2_irq_lo_callee_srv() {
    oz::IPCMessage req{};
    if (oz::sys_recv(g_h2_call_srv_ep, &req) == 0) {
        oz::sys_irq_trigger(g_h2_irq_hi);
    }
    worker_exit();
}
static void h2_irq_lo_bystander_worker() {
    std::uint64_t lo = 0;
    if (oz::sys_notification_wait(g_h2_irq_lo_notif, &lo) == 0) {
        g_h2_bystander_got = 1;
    }
    worker_exit();
}

void run_hardening_suite2_regression_tests() {
    oz::sys_debug_print("\n\r--- 37. Hardening Suite 2 Regression Tests ---\n\r");

    // [1/6] CapRights upper-32bit non-zero rejection (all 7 paths) & VSpace level validation
    {
        std::uint32_t ram = oz::sys_ram_slice(oz::CAP_RAM, 32);
        std::uint32_t fr  = oz::sys_frame_alloc(ram, 2);
        std::uint32_t nt  = oz::sys_notification_create(ram);
        std::uint32_t ep_c = 0, ep_s = 0;
        oz::sys_endpoint_create(ram, &ep_c, &ep_s);

        std::uint32_t tmp = oz::g_slot_allocator.allocate_one();
        const std::uint64_t hi_rights = (1ULL << 32) | oz::CapRights::ALL.raw();

        auto r_cnode_drv = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call),
            oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Derive),
            oz::to_root_cptr(nt), hi_rights, 0, 0, 0, oz::to_root_cptr(tmp));
        std::int64_t r_cnode_cpy = oz::sys_invoke(
            oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Copy),
            oz::to_root_cptr(tmp), oz::to_root_cptr(nt), hi_rights);
        std::int64_t r_cnode_mnt = oz::sys_invoke(
            oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Mint),
            oz::to_root_cptr(tmp), oz::to_root_cptr(nt), hi_rights, 0x11);
        auto r_gen_drv = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call),
            oz::to_root_cptr(nt), oz::GENERIC_OP_DERIVE,
            hi_rights, 0, 0, 0, 0, oz::to_root_cptr(tmp));
        auto r_sub_hi = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call),
            oz::to_root_cptr(fr), static_cast<std::uint64_t>(oz::FrameOp::DeriveSubFrame),
            0, 1, hi_rights, 0, 0, oz::to_root_cptr(tmp));
        auto r_sub_all1 = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call),
            oz::to_root_cptr(fr), static_cast<std::uint64_t>(oz::FrameOp::DeriveSubFrame),
            0, 1, ~0ULL, 0, 0, oz::to_root_cptr(tmp));
        auto r_ep_create = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call),
            oz::to_root_cptr(ep_s), static_cast<std::uint64_t>(oz::RecvEndpointOp::CreateSendEndpoint),
            hi_rights, 0, 0, 0, 0, oz::to_root_cptr(tmp));
        auto r_ep_drv = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY),
            oz::to_root_cptr(ep_s), static_cast<std::uint64_t>(oz::RecvEndpointOp::DeriveSendEndpoint),
            hi_rights, 0, 0, 0, oz::to_root_cptr(ep_c), oz::to_root_cptr(tmp));

        // RamOp::Retype(ObjectType::VSpace): 0 and 4 allowed; 1, 3, 5 rejected
        auto vs_retype = [&](std::uint64_t lvl) -> std::int64_t {
            auto res = oz::sys_invoke_ipc(
                oz::pack_ipc_ctrl(oz::Syscall::Call),
                oz::to_root_cptr(ram), static_cast<std::uint64_t>(oz::RamOp::Retype),
                static_cast<std::uint64_t>(oz::ObjectType::VSpace), lvl, 0, 0, 0, oz::to_root_cptr(tmp));
            if (res.code == 0 && res.has_cap) oz::sys_cap_delete(tmp);
            return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
        };
        std::int64_t vs0 = vs_retype(0);
        std::int64_t vs4 = vs_retype(4);
        std::int64_t vs1 = vs_retype(1);
        std::int64_t vs3 = vs_retype(3);
        std::int64_t vs5 = vs_retype(5);

        oz::g_slot_allocator.free(tmp);
        oz::sys_cap_delete(ep_s);
        oz::sys_cap_delete(ep_c);
        oz::sys_cap_delete(nt);
        oz::sys_cap_delete(fr);
        oz::sys_cap_delete(ram);

        bool ok = (static_cast<std::int64_t>(r_cnode_drv.rsi) == oz::SYS_ERR_INVALID) &&
                  (r_cnode_cpy == oz::SYS_ERR_INVALID) &&
                  (r_cnode_mnt == oz::SYS_ERR_INVALID) &&
                  (static_cast<std::int64_t>(r_gen_drv.rsi) == oz::SYS_ERR_INVALID) &&
                  (static_cast<std::int64_t>(r_sub_hi.rsi) == oz::SYS_ERR_INVALID) &&
                  (static_cast<std::int64_t>(r_sub_all1.rsi) == oz::SYS_ERR_INVALID) &&
                  (static_cast<std::int64_t>(r_ep_create.rsi) == oz::SYS_ERR_INVALID) &&
                  (static_cast<std::int64_t>(r_ep_drv.rsi) == oz::SYS_ERR_INVALID) &&
                  (vs0 == 0 && vs4 == 0 &&
                   vs1 == oz::SYS_ERR_INVALID && vs3 == oz::SYS_ERR_INVALID && vs5 == oz::SYS_ERR_INVALID);
        TEST_REPORT("KTEST", "Hardening2 [1/6] CapRights upper-32bit rejection (7 paths) & VSpace level", ok);
    }

    // [2/6] CancelIPC + COPY_REVOKE self-TCB & ~Thread() ipc_send_slot cleanup
    {
        oz::sys_endpoint_create(oz::CAP_RAM, &g_h2_cancel_ep_c, &g_h2_cancel_ep_s);
        std::uint32_t w1_tcb = ktest_make_worker(h2_cancel_copy_revoke_worker, 0x700E00000000ULL);
        std::uint32_t w1_sched = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(w1_tcb, w1_sched);
        std::uint32_t w1_copy = oz::g_slot_allocator.allocate_one();
        oz::sys_cap_copy(w1_copy, w1_tcb, oz::CapRights::ALL.raw());
        g_h2_cancel_cap = w1_copy;
        g_h2_cancel_res = -999;

        ktest_switch(oz::CAP_ROOT_SCHED_NODE, w1_sched, 50000); // w1 blocks on Call sending w1_copy with COPY_REVOKE
        int cancel_ok = oz::sys_tcb_cancel_ipc(w1_tcb);
        SchedResult sr1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, w1_sched, 50000);

        // ~Thread() cleanup of ipc_send_slot while BlockedOnCall with COPY_REVOKE
        std::uint32_t fr_orig = oz::sys_frame_alloc(oz::CAP_RAM, 1);
        std::uint32_t fr_copy = oz::g_slot_allocator.allocate_one();
        oz::sys_cap_copy(fr_copy, fr_orig, oz::CapRights::ALL.raw());
        g_h2_cancel_cap = fr_copy;
        std::uint32_t w2_tcb = ktest_make_worker(h2_cancel_copy_revoke_worker, 0x700E01000000ULL);
        std::uint32_t w2_sched = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(w2_tcb, w2_sched);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, w2_sched, 50000);
        oz::sys_cap_delete(w2_tcb); // destroys Thread while ipc_send_slot holds COPY_REVOKE child of fr_copy
        std::uint64_t fr_sz = oz::sys_frame_size(fr_orig);

        oz::sys_cap_delete(w2_sched);
        oz::sys_cap_delete(fr_copy);
        oz::g_slot_allocator.free(fr_copy);
        oz::sys_cap_delete(fr_orig);
        oz::sys_cap_delete(w1_copy);
        oz::g_slot_allocator.free(w1_copy);
        oz::sys_cap_delete(w1_sched);
        oz::sys_cap_delete(w1_tcb);
        oz::sys_cap_delete(g_h2_cancel_ep_s);
        oz::sys_cap_delete(g_h2_cancel_ep_c);

        TEST_REPORT("KTEST", "Hardening2 [2/6] CancelIPC COPY_REVOKE safety & ~Thread() ipc_send_slot cleanup",
                    cancel_ok == 0 && g_h2_cancel_res == oz::SYS_ERR_CANCELLED &&
                    sr1.reason == SchedReason::ORPHANED && fr_sz == 4096);
    }

    // [3/6] SchedNodeOp::Switch depth bypass guard, IDLE own_sched Revoke & WAIT_RETURN ORPHANED
    {
        // 3a. Depth bypass attempt on WAIT_START frozen subchain (depth 31 + 2 > 32)
        g_h2_frozen_spin = 1;
        std::uint32_t ft_tcb = ktest_make_worker(h2_frozen_spin_worker, 0x700E02000000ULL);
        g_h2_frozen_tail_b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(ft_tcb, g_h2_frozen_tail_b);

        std::uint32_t fr_tcb = ktest_make_worker(h2_frozen_root_worker, 0x700E03000000ULL);
        g_h2_frozen_root_b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(fr_tcb, g_h2_frozen_root_b);
        SchedResult fr_r = ktest_switch(oz::CAP_ROOT_SCHED_NODE, g_h2_frozen_root_b, 2000); // times out & freezes root_b -> tail_b (sub_depth=2)

        g_h2_chain_idx = 0;
        g_h2_bypass_res = 0;
        std::uint32_t c_tcbs[H2_CHAIN_LEN]{};
        for (std::size_t i = 0; i < H2_CHAIN_LEN; ++i) {
            c_tcbs[i] = ktest_make_worker(h2_chain_bypass_worker, 0x700E10000000ULL + (i * 0x1000000ULL));
            g_h2_chain_scheds[i] = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(c_tcbs[i], g_h2_chain_scheds[i]);
        }
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, g_h2_chain_scheds[0], 50000);
        bool depth_rejected = (fr_r.reason == SchedReason::TIMEOUT) &&
                              (g_h2_bypass_res == oz::SYS_ERR_DEADLK);

        g_h2_frozen_spin = 0;
        for (std::size_t i = 0; i < H2_CHAIN_LEN; ++i) {
            oz::sys_cap_delete(g_h2_chain_scheds[i]);
            oz::sys_cap_delete(c_tcbs[i]);
        }
        oz::sys_cap_delete(g_h2_frozen_root_b);
        oz::sys_cap_delete(g_h2_frozen_tail_b);
        oz::sys_cap_delete(fr_tcb);
        oz::sys_cap_delete(ft_tcb);

        // 3b. IDLE own_sched Revoke while in Call chain clears SchedNode::thread (leaf)
        oz::sys_endpoint_create(oz::CAP_RAM, &g_h2_idle_cli_ep, &g_h2_idle_srv_ep);
        std::uint32_t blk_ep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &g_h2_idle_blk_ep_c, &blk_ep_s);
        std::uint32_t isrv_tcb = ktest_make_worker(h2_idle_srv_worker, 0x700E30000000ULL);
        std::uint32_t isrv_sched = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(isrv_tcb, isrv_sched);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, isrv_sched, 50000);

        std::uint32_t icli_tcb = ktest_make_worker(h2_idle_cli_worker, 0x700E31000000ULL);
        std::uint32_t icli_sched = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t icli_sched_child = oz::g_slot_allocator.allocate_one();
        oz::sys_cap_copy(icli_sched_child, icli_sched, oz::CapRights::ALL.raw());
        oz::sys_tcb_bind_sched_node(icli_tcb, icli_sched_child);

        // cli calls srv -> srv blocks on Call to g_h2_idle_blk_ep_c -> returns to main with icli_sched IDLE & thread==isrv_tcb!
        SchedResult ic_r = ktest_switch(oz::CAP_ROOT_SCHED_NODE, icli_sched, 50000);
        // Revoking icli_sched destroys icli_sched_child and icli_tcb->own_sched_cslot while icli_sched is IDLE & thread==leaf!
        oz::sys_cap_revoke(icli_sched);
        oz::g_slot_allocator.free(icli_sched_child);
        SchedResult ic_after = ktest_switch(oz::CAP_ROOT_SCHED_NODE, icli_sched, 50000); // old_sched->thread must be null (ORPHANED)
        bool idle_revoke_ok = (ic_r.reason == SchedReason::BLOCKED && ic_after.reason == SchedReason::ORPHANED);

        oz::sys_cap_delete(icli_sched);
        oz::sys_cap_delete(icli_tcb);
        oz::sys_cap_delete(isrv_sched);
        oz::sys_cap_delete(isrv_tcb);
        oz::sys_cap_delete(blk_ep_s);
        oz::sys_cap_delete(g_h2_idle_blk_ep_c);
        oz::sys_cap_delete(g_h2_idle_srv_ep);
        oz::sys_cap_delete(g_h2_idle_cli_ep);

        // 3c. WAIT_RETURN sched detach returns immediate 0 and clears has_tcb
        std::uint32_t wr_mid_tcb = ktest_make_worker(h2_wait_return_mid_worker, 0x700E32000000ULL);
        std::uint32_t wr_mid_b = oz::sys_sched_node_create(oz::CAP_RAM);
        g_h2_wr_mid_self_b = wr_mid_b;
        std::uint32_t wr_mid_b_child = oz::g_slot_allocator.allocate_one();
        oz::sys_cap_copy(wr_mid_b_child, wr_mid_b, oz::CapRights::ALL.raw());
        oz::sys_tcb_bind_sched_node(wr_mid_tcb, wr_mid_b_child);

        g_h2_wr_reason = -1;
        std::uint32_t wr_tail_tcb = ktest_make_worker(h2_wait_return_tail_worker, 0x700E34000000ULL);
        std::uint32_t wr_tail_b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(wr_tail_tcb, wr_tail_b);
        g_h2_wr_mid_next_b = wr_tail_b;
        g_h2_wr_mid_b_to_revoke = wr_mid_b;
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, wr_mid_b, 50000);
        oz::SchedNodeStateInfo wr_st{};
        int wr_st_res = oz::sys_sched_node_get_state(wr_mid_b, &wr_st);
        oz::g_slot_allocator.free(wr_mid_b_child);
        oz::sys_cap_delete(wr_mid_b);
        std::uint32_t wr_rebind_b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(wr_mid_tcb, wr_rebind_b);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, wr_rebind_b, 50000);
        bool wr_orphaned_ok = (g_h2_wr_reason == 0 && wr_st_res == 0 && !wr_st.has_tcb);

        oz::sys_cap_delete(wr_rebind_b);
        oz::sys_cap_delete(wr_tail_b);
        oz::sys_cap_delete(wr_tail_tcb);
        oz::sys_cap_delete(wr_mid_tcb);

        TEST_REPORT("KTEST", "Hardening2 [3/6] Switch depth bypass, IDLE Revoke & WAIT_RETURN ORPHANED",
                    depth_rejected && idle_revoke_ok && wr_orphaned_ok);
    }

    // [4/6] Paused IRQ domain unwind: dead handler cleanly unlinks & blocked handler stays masked
    {
        g_h2_irq_lo = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x85);
        g_h2_irq_hi = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x86);
        g_h2_irq_lo_notif = oz::sys_notification_create(oz::CAP_RAM);
        g_h2_irq_hi_notif = oz::sys_notification_create(oz::CAP_RAM);
        ktest_bind_irq_notif(g_h2_irq_lo, g_h2_irq_lo_notif, 1ULL);
        ktest_bind_irq_notif(g_h2_irq_hi, g_h2_irq_hi_notif, 1ULL);
        oz::sys_irq_configure_budget(g_h2_irq_lo, 50000, 0);
        oz::sys_irq_configure_budget(g_h2_irq_hi, 50000, 0);

        std::uint32_t hi_tcb = ktest_make_worker(h2_irq_hi_worker, 0x700E40000000ULL);
        std::uint32_t hi_sched = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(hi_tcb, hi_sched);
        oz::sys_irq_bind_sched_node(g_h2_irq_hi, hi_sched);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, hi_sched, 50000);

        g_h2_lo_next_got = 0;
        g_h2_lo_tcb = ktest_make_worker(h2_irq_lo_victim_worker, 0x700E42000000ULL);
        std::uint32_t lo_b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(g_h2_lo_tcb, lo_b);
        oz::sys_irq_bind_sched_node(g_h2_irq_lo, lo_b);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, lo_b, 50000);

        g_h2_hi_action = 1;
        oz::sys_irq_trigger(g_h2_irq_lo); // lo_victim runs inside V_IRQ -> triggers irq_hi -> pauses irq_lo -> hi kills lo_tcb!

        std::uint32_t lo_next_tcb = ktest_make_worker(h2_irq_lo_next_worker, 0x700E41000000ULL);
        std::uint32_t lo_next_b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(lo_next_tcb, lo_next_b);
        oz::sys_irq_bind_sched_node(g_h2_irq_lo, lo_next_b);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, lo_next_b, 50000); // calls Ack & waits
        oz::sys_irq_trigger(g_h2_irq_lo);
        bool dead_recovered = (g_h2_lo_next_got == 1);

        oz::sys_cap_delete(lo_next_b);
        oz::sys_cap_delete(lo_next_tcb);
        oz::sys_cap_delete(lo_b);

        // 4b. Blocked handler alive in paused IRQ domain -> stays masked until Ack
        g_h2_bystander_got = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &g_h2_call_cli_ep, &g_h2_call_srv_ep);
        std::uint32_t lo2_tcb = ktest_make_worker(h2_irq_lo_blocked_caller, 0x700E44000000ULL);
        oz::sys_tcb_set_fault_endpoint(lo2_tcb, g_h2_call_cli_ep);
        std::uint32_t lo2_b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(lo2_tcb, lo2_b);
        oz::sys_irq_bind_sched_node(g_h2_irq_lo, lo2_b);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, lo2_b, 50000);

        std::uint32_t bys_tcb = ktest_make_worker(h2_irq_lo_bystander_worker, 0x700E45000000ULL);
        std::uint32_t bys_b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(bys_tcb, bys_b);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, bys_b, 50000);

        g_h2_srv_b_tcb = ktest_make_worker(h2_irq_lo_callee_srv, 0x700E46000000ULL);
        std::uint32_t srv_b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(g_h2_srv_b_tcb, srv_b);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_b, 50000);

        oz::sys_cap_delete(hi_sched);
        oz::sys_cap_delete(hi_tcb);
        hi_tcb = ktest_make_worker(h2_irq_hi_worker, 0x700E40000000ULL);
        hi_sched = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(hi_tcb, hi_sched);
        oz::sys_irq_bind_sched_node(g_h2_irq_hi, hi_sched);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, hi_sched, 50000);

        g_h2_hi_action = 2;
        oz::sys_irq_trigger(g_h2_irq_lo); // lo2 faults -> srv triggers irq_hi -> hi kills srv_b
        oz::sys_irq_trigger(g_h2_irq_lo); // must remain masked -> bystander does NOT receive
        bool stays_masked = (g_h2_bystander_got == 0);

        oz::sys_irq_configure_budget(g_h2_irq_lo, 0, 0);
        oz::sys_irq_configure_budget(g_h2_irq_hi, 0, 0);
        oz::sys_cap_delete(srv_b);
        oz::sys_cap_delete(bys_b);
        oz::sys_cap_delete(bys_tcb);
        oz::sys_cap_delete(lo2_b);
        oz::sys_cap_delete(lo2_tcb);
        oz::sys_cap_delete(hi_sched);
        oz::sys_cap_delete(hi_tcb);
        oz::sys_cap_delete(g_h2_call_srv_ep);
        oz::sys_cap_delete(g_h2_call_cli_ep);
        oz::sys_cap_delete(g_h2_irq_hi_notif);
        oz::sys_cap_delete(g_h2_irq_lo_notif);
        oz::sys_cap_delete(g_h2_irq_hi);
        oz::sys_cap_delete(g_h2_irq_lo);

        TEST_REPORT("KTEST", "Hardening2 [4/6] Paused IRQ unwind: dead recovers via Ack, live stays masked",
                    dead_recovered && stays_masked);
    }

    // [5/6] Notification bind 5 handlers: badge==0 rejected & CapMode::NONE unbind + ChannelMode(1) rejected
    {
        std::uint32_t ram = oz::sys_ram_slice(oz::CAP_RAM, 32);
        std::uint32_t nt  = oz::sys_notification_create(ram);
        std::uint32_t nts = oz::sys_notification_create_sender(nt);
        std::uint32_t ep_c = 0, ep_s = 0;
        oz::sys_endpoint_create(ram, &ep_c, &ep_s);
        std::uint32_t btn = oz::sys_sched_node_create(ram);
        std::uint32_t tcb = oz::sys_tcb_create(ram);
        std::uint32_t irq = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x87);

        int e_zero  = oz::sys_endpoint_bind_notification(ep_s, nts, 0);
        int e_ok    = oz::sys_endpoint_bind_notification(ep_s, nts, 0x11);
        int e_unb   = ktest_bind_ep_notif(ep_s, 0, 0);

        int b_zero  = oz::sys_sched_node_bind_notification(btn, nts, 0);
        int b_ok    = oz::sys_sched_node_bind_notification(btn, nts, 0x22);
        int b_unb   = ktest_bind_sched_node_notif(btn, 0, 0);

        int t_zero  = oz::sys_tcb_set_fault_notification(tcb, nts, 0);
        int t_ok    = oz::sys_tcb_set_fault_notification(tcb, nts, 0x33);
        int t_unb   = ktest_bind_tcb_fault_notif(tcb, 0, 0);

        int i_zero  = oz::sys_irq_set_notification(irq, nts, 0);
        int i_ok    = oz::sys_irq_set_notification(irq, nts, 0x44);
        int i_unb   = ktest_bind_irq_notif(irq, 0, 0);

        int g_zero = oz::SYS_ERR_INVALID, g_ok = 0, g_unb = 0;
        std::uint32_t gcnt = 0;
        std::uint8_t ptl = 0;
        bool iommu_on = false;
        if (oz::sys_device_control_get_group_count(oz::CAP_DEVICE_CONTROL, &gcnt, &ptl, &iommu_on) == 0 && gcnt > 0) {
            std::uint32_t grp = oz::g_slot_allocator.allocate_one();
            if (oz::sys_device_control_create_group(oz::CAP_DEVICE_CONTROL, 0, oz::CAP_SELF_CSPACE, grp) == 0) {
                g_zero = oz::sys_iommu_group_set_fault_notification(grp, nts, 0);
                g_ok   = oz::sys_iommu_group_set_fault_notification(grp, nts, 0x55);
                g_unb  = ktest_bind_iommu_fault_notif(grp, 0, 0);
                oz::sys_cap_delete(grp);
            }
            oz::g_slot_allocator.free(grp);
        }

        oz::sys_cap_delete(nts);

        std::uint32_t tmp = oz::g_slot_allocator.allocate_one();
        auto bad_mode1 = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call),
            oz::to_root_cptr(ep_s),
            static_cast<std::uint64_t>(oz::RecvEndpointOp::CreateSendEndpoint),
            oz::CapRights::ALL.raw(), 0, 1 /* deprecated RECV_NONBLOCK */, 0, 0, oz::to_root_cptr(tmp));
        oz::g_slot_allocator.free(tmp);

        oz::sys_cap_delete(irq);
        oz::sys_cap_delete(tcb);
        oz::sys_cap_delete(btn);
        oz::sys_cap_delete(ep_s);
        oz::sys_cap_delete(ep_c);
        oz::sys_cap_delete(nt);
        oz::sys_cap_delete(ram);

        bool ok = (e_zero == oz::SYS_ERR_INVALID && e_ok == 0 && e_unb == 0) &&
                  (b_zero == oz::SYS_ERR_INVALID && b_ok == 0 && b_unb == 0) &&
                  (t_zero == oz::SYS_ERR_INVALID && t_ok == 0 && t_unb == 0) &&
                  (i_zero == oz::SYS_ERR_INVALID && i_ok == 0 && i_unb == 0) &&
                  (g_zero == oz::SYS_ERR_INVALID && g_ok == 0 && g_unb == 0) &&
                  (static_cast<std::int64_t>(bad_mode1.rsi) == oz::SYS_ERR_INVALID);
        TEST_REPORT("KTEST", "Hardening2 [5/6] Notif bind badge==0 & unbind (5 handlers) + ChannelMode(1) rejected", ok);
    }

    // [6/6] Device FLR state machine / exclusive ConfigureMsi guard on real PCI devices
    {
        std::uint32_t gcnt = 0;
        std::uint8_t ptl = 0;
        bool iommu_on = false;
        oz::sys_device_control_get_group_count(oz::CAP_DEVICE_CONTROL, &gcnt, &ptl, &iommu_on);

        std::uint32_t msi_devs[2]{};
        std::uint32_t msi_grps[2]{};
        std::size_t msi_found = 0;
        bool flr_tested = false;
        bool flr_ok = true;

        for (std::uint32_t g = 0; g < gcnt; ++g) {
            std::uint32_t dcnt = 0;
            if (oz::sys_device_control_get_group_device_count(oz::CAP_DEVICE_CONTROL, g, &dcnt) != 0) continue;
            for (std::uint32_t i = 0; i < dcnt; ++i) {
                std::uint32_t sbdf = 0, vd = 0, cls = 0;
                if (oz::sys_device_control_get_group_device_info(oz::CAP_DEVICE_CONTROL, g, i, &sbdf, &vd, &cls) != 0) continue;

                std::uint32_t grp = oz::g_slot_allocator.allocate_one();
                std::uint32_t dev = oz::g_slot_allocator.allocate_one();
                if (oz::sys_device_control_create_group(oz::CAP_DEVICE_CONTROL, g, oz::CAP_SELF_CSPACE, grp) == 0 &&
                    oz::sys_iommu_group_create_device(grp, sbdf, oz::CAP_SELF_CSPACE, dev) == 0) {
                    int p1_init = oz::sys_device_reset(dev, 1);
                    if (!flr_tested && p1_init == oz::SYS_ERR_INVALID_STATE) {
                        flr_tested = true;
                        int p0_ok = oz::sys_device_reset(dev, 0);
                        int p0_re = oz::sys_device_reset(dev, 0);
                        std::uint32_t tmpv = 0;
                        int rc_busy = oz::sys_device_read_config(dev, 0, 2, &tmpv);
                        int wc_busy = oz::sys_device_write_config(dev, 0x0C, 1, 0);
                        int bm_busy = oz::sys_device_set_bus_master(dev, false);
                        int p1_done = oz::SYS_ERR_BUSY;
                        for (int spin = 0; spin < 20000000; ++spin) {
                            p1_done = oz::sys_device_reset(dev, 1);
                            if (p1_done != oz::SYS_ERR_BUSY) break;
                            __asm__ volatile("pause");
                        }
                        flr_ok = (p0_ok == 0 && p0_re == oz::SYS_ERR_BUSY &&
                                  rc_busy == oz::SYS_ERR_BUSY && wc_busy == oz::SYS_ERR_BUSY &&
                                  bm_busy == oz::SYS_ERR_BUSY && p1_done == 0);
                    }
                    if (msi_found < 2) {
                        std::uint32_t test_irq = oz::sys_irq_get(oz::CAP_IRQ_CNODE, static_cast<std::uint8_t>(0x90 + msi_found));
                        if (oz::sys_device_configure_msi(dev, 0, test_irq) == 0) {
                            oz::sys_device_configure_msi(dev, 0, 0);
                            msi_devs[msi_found] = dev;
                            msi_grps[msi_found] = grp;
                            ++msi_found;
                            oz::sys_cap_delete(test_irq);
                            continue;
                        }
                        oz::sys_cap_delete(test_irq);
                    }
                }
                oz::sys_cap_delete(dev);
                oz::sys_cap_delete(grp);
                oz::g_slot_allocator.free(dev);
                oz::g_slot_allocator.free(grp);
            }
        }

        bool excl_ok = true;
        if (msi_found >= 2) {
            std::uint32_t shared_irq = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x92);
            int b0 = oz::sys_device_configure_msi(msi_devs[0], 0, shared_irq);
            int b1 = oz::sys_device_configure_msi(msi_devs[1], 0, shared_irq);
            oz::sys_device_configure_msi(msi_devs[0], 0, 0);
            oz::sys_cap_delete(shared_irq);
            excl_ok = (b0 == 0 && b1 == oz::SYS_ERR_BUSY);
        } else if (msi_found == 1) {
            // Even with 1 MSI device, test invalid vector rejection or reconfig
            std::uint32_t shared_irq = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x92);
            int b0 = oz::sys_device_configure_msi(msi_devs[0], 0, shared_irq);
            int b_re = oz::sys_device_configure_msi(msi_devs[0], 0, shared_irq);
            oz::sys_device_configure_msi(msi_devs[0], 0, 0);
            oz::sys_cap_delete(shared_irq);
            excl_ok = (b0 == 0 && b_re == 0);
        }
        for (std::size_t i = 0; i < msi_found; ++i) {
            oz::sys_cap_delete(msi_devs[i]);
            oz::sys_cap_delete(msi_grps[i]);
            oz::g_slot_allocator.free(msi_devs[i]);
            oz::g_slot_allocator.free(msi_grps[i]);
        }

        // Also test FLR NOT_SUPPORTED on non-FLR device (e.g. AHCI on Q35) if no FLR device in Q35
        TEST_REPORT("KTEST", "Hardening2 [6/6] Device FLR / ConfigureMsi exclusive guards",
                    flr_ok && excl_ok && msi_found >= 1);
    }
}

REGISTER_TEST_SUITE("regressions/hardening_suite2_regression", run_hardening_suite2_regression_tests);

static std::uint32_t g_pin_reg_ep_c = 0;

static void pin_reg_blocking_sender_worker() {
    oz::sys_invoke_ipc(
        oz::pack_ipc_ctrl(oz::Syscall::Call),
        oz::to_root_cptr(g_pin_reg_ep_c),
        0, 0, 0, 0, 0);
    oz::sys_park();
}

void run_invocation_entry_pinning_regression_tests() {
    // 1. CNodeOp::Delete(CPTR_ROOT) on a last-ref CNode holding an inner sub-CNode
    //    must cleanly destroy the CNode via receiver_pin teardown before finalize_kernel_invocation.
    {
        std::uint32_t sub_ram = oz::g_slot_allocator.allocate_one();
        int sl_res = oz::sys_ram_slice(oz::CAP_RAM, 16, oz::CAP_SELF_CSPACE, sub_ram);
        std::uint64_t total_b = 0, rem_before = 0, rem_pages_before = 0;
        oz::sys_ram_get_info(sub_ram, &total_b, &rem_before, &rem_pages_before);

        std::uint32_t cn = oz::sys_cnode_create(sub_ram, 4);
        std::uint32_t inner = oz::sys_cnode_create(sub_ram, 4);
        int ins_res = oz::sys_cspace_cap_insert(cn, 0, inner, oz::CapRights::ALL.raw(), 4);
        int del_inner = oz::sys_cap_delete(inner); // cn[0] is now sole owner of inner

        // Invoke CNodeOp::Delete(CPTR_ROOT) directly on cn itself (last ref)
        auto self_del = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call),
            oz::to_root_cptr(cn),
            static_cast<std::uint64_t>(oz::CNodeOp::Delete),
            oz::CPTR_ROOT);

        // Slot must now be empty; reset linear RAM allocator to verify clean teardown with no leak
        int del_after = oz::sys_cap_delete(cn);
        oz::g_slot_allocator.free(cn);
        int rst_res = oz::sys_ram_reset(sub_ram);
        std::uint64_t rem_after = 0, rem_pages_after = 0;
        oz::sys_ram_get_info(sub_ram, &total_b, &rem_after, &rem_pages_after);
        oz::sys_cap_delete(sub_ram);

        bool ok = (sl_res == 0 && ins_res == 0 && del_inner == 0 &&
                   self_del.code == 0 && static_cast<std::int64_t>(self_del.rsi) == 0 &&
                   del_after == oz::SYS_ERR_INVALID &&
                   rst_res == 0 &&
                   rem_pages_after == rem_pages_before);
        TEST_REPORT("KTEST", "EntryPin [1/3] CNodeOp::Delete(CPTR_ROOT) last-ref cascade teardown", ok);
    }

    // 2. CDT reparenting after stack-derived receiver_pin and in.slot exit scope
    {
        // 2a. GENERIC_OP_DERIVE (self-derive via receiver_pin and explicit parent via in.slot)
        std::uint32_t ep_c = 0, ep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
        std::uint32_t ep_s_self = oz::g_slot_allocator.allocate_one();
        std::uint32_t ep_s_exp = oz::g_slot_allocator.allocate_one();
        auto r_self = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call),
            oz::to_root_cptr(ep_s),
            static_cast<std::uint64_t>(oz::GENERIC_OP_DERIVE),
            oz::CapRights::ALL.raw(), 0, 0, 0,
            0, oz::to_root_cptr(ep_s_self));
        auto r_exp = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY),
            oz::to_root_cptr(ep_s),
            static_cast<std::uint64_t>(oz::GENERIC_OP_DERIVE),
            oz::CapRights::ALL.raw(), 0, 0, 0,
            oz::to_root_cptr(ep_s), oz::to_root_cptr(ep_s_exp));
        int rev_eps = oz::sys_cap_revoke(ep_s);
        int del_self_after = oz::sys_cap_delete(ep_s_self);
        int del_exp_after = oz::sys_cap_delete(ep_s_exp);
        oz::g_slot_allocator.free(ep_s_self);
        oz::g_slot_allocator.free(ep_s_exp);
        bool drv_ok = (r_self.code == 0 && r_self.has_cap &&
                       r_exp.code == 0 && r_exp.has_cap &&
                       rev_eps == 0 &&
                       del_self_after == oz::SYS_ERR_INVALID &&
                       del_exp_after == oz::SYS_ERR_INVALID);

        // 2b. CreateSendEndpoint (receiver_pin) & DeriveSendEndpoint (in.slot)
        std::uint32_t ep_c1 = oz::g_slot_allocator.allocate_one();
        std::uint32_t ep_c2 = oz::g_slot_allocator.allocate_one();
        auto r_mk = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call),
            oz::to_root_cptr(ep_s),
            static_cast<std::uint64_t>(oz::RecvEndpointOp::CreateSendEndpoint),
            oz::CapRights::for_endpoint(oz::SlotRights::ALL, oz::CommRights::ALL).raw(),
            0x101, static_cast<std::uint64_t>(oz::ChannelMode::BLOCKING), 0,
            0, oz::to_root_cptr(ep_c1));
        auto r_dse = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY),
            oz::to_root_cptr(ep_s),
            static_cast<std::uint64_t>(oz::RecvEndpointOp::DeriveSendEndpoint),
            oz::CapRights::for_endpoint(oz::SlotRights::ALL, oz::CommRights::ALL).raw(),
            0x202, 0, 0,
            oz::to_root_cptr(ep_c1), oz::to_root_cptr(ep_c2));
        int rev_c1 = oz::sys_cap_revoke(ep_c1);
        int del_c2_after = oz::sys_cap_delete(ep_c2);
        int rev_eps2 = oz::sys_cap_revoke(ep_s);
        int del_c1_after = oz::sys_cap_delete(ep_c1);
        if (oz::sys_cap_delete(ep_c) != 0) {
            oz::g_slot_allocator.free(ep_c);
        }
        oz::sys_cap_delete(ep_s);
        oz::g_slot_allocator.free(ep_c1);
        oz::g_slot_allocator.free(ep_c2);
        bool ep_drv_ok = (r_mk.code == 0 && r_mk.has_cap &&
                          r_dse.code == 0 && r_dse.has_cap &&
                          rev_c1 == 0 && del_c2_after == oz::SYS_ERR_INVALID &&
                          rev_eps2 == 0 && del_c1_after == oz::SYS_ERR_INVALID);

        // 2c. Rebind CDT reparenting: BindParent & BindNotification & SetCSpace
        std::uint32_t ep2_c = 0, ep2_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep2_c, &ep2_s);
        std::uint32_t n_parent = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t n_parent_s = oz::sys_notification_create_sender(n_parent);
        std::uint32_t n_child = oz::sys_notification_create(oz::CAP_RAM);
        int bp_ok = oz::sys_notification_bind_parent(n_child, n_parent_s, 0x11ULL);
        int rev_ps = oz::sys_cap_revoke(n_parent_s);
        ktest_notif_signal(n_child, 0x01ULL);
        std::uint64_t badge = 0;
        int poll_after_rev = oz::sys_notification_poll(n_parent, &badge);
        std::uint64_t dummy = 0;
        oz::sys_notification_poll(n_child, &dummy);

        int bn_ok = oz::sys_endpoint_bind_notification(ep2_s, n_parent_s, 0x22ULL);
        int rev_ps2 = oz::sys_cap_revoke(n_parent_s);
        g_pin_reg_ep_c = ep2_c;
        std::uint32_t w_tcb = ktest_make_worker(pin_reg_blocking_sender_worker, 0x700960000000ULL);
        std::uint32_t w_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(w_tcb, w_bat);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, w_bat, 50000);
        int poll_bn_rev = oz::sys_notification_poll(n_parent, &badge);
        oz::sys_cap_delete(w_bat);
        oz::sys_cap_delete(w_tcb);
        oz::sys_cap_delete(n_parent_s);
        oz::sys_cap_delete(n_child);
        oz::sys_cap_delete(n_parent);
        oz::sys_cap_delete(ep2_c);
        oz::sys_cap_delete(ep2_s);

        // SetCSpace: revoke source CNode must tear down target's root_cslot (so inner CNode's RAM is freed)
        std::uint32_t cs_ram = oz::g_slot_allocator.allocate_one();
        oz::sys_ram_slice(oz::CAP_RAM, 16, oz::CAP_SELF_CSPACE, cs_ram);
        std::uint32_t cs_tcb = oz::sys_tcb_create(oz::CAP_RAM);
        std::uint32_t cs_cn = oz::sys_cnode_create(cs_ram, 4);
        int cs_set = oz::sys_tcb_set_cspace(cs_tcb, cs_cn);
        int cs_rev = oz::sys_cap_revoke(cs_cn);
        oz::sys_cap_delete(cs_cn);
        oz::sys_cap_delete(cs_tcb);
        oz::sys_cap_delete(cs_ram);

        bool rebind_ok = (bp_ok == 0 && rev_ps == 0 && poll_after_rev == oz::SYS_ERR_WOULDBLOCK &&
                          bn_ok == 0 && rev_ps2 == 0 && poll_bn_rev == oz::SYS_ERR_WOULDBLOCK &&
                          cs_set == 0 && cs_rev == 0);

        TEST_REPORT("KTEST", "EntryPin [2/3] CDT reparenting after receiver_pin & in.slot exit scope",
                    drv_ok && ep_drv_ok && rebind_ok);
    }

    // 3. Error-code priority: unsupported op vs input cap, !GRANT receiver, !DUPLICATE input cap
    {
        std::uint32_t ep_c = 0, ep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
        std::uint32_t n = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t n_s = oz::sys_notification_create_sender(n);
        std::uint32_t n_s_nodup = oz::sys_cap_mint(
            n_s, oz::CapRights::for_send_notification(oz::SlotRights::REVOKE, oz::CommRights::GRANT).raw());
        std::uint32_t ep_s_nogrant = oz::sys_cap_mint(
            ep_s, oz::CapRights::for_recv_endpoint(
                      oz::SlotRights::ALL, oz::CommRights::NONE, oz::ObjectRights::RecvEndpoint::ALL).raw());

        // Unsupported op with COPY + non-null input cap must return Tier-1 SYS_ERR_INVALID first
        auto bad_op = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY),
            oz::to_root_cptr(ep_s_nogrant),
            0xFFFFULL,
            0, 0, 0, 0,
            oz::to_root_cptr(n_s_nodup), 0);

        // Accepted op with !GRANT receiver returns SYS_ERR_PERM
        auto nogrant_recv = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY),
            oz::to_root_cptr(ep_s_nogrant),
            static_cast<std::uint64_t>(oz::RecvEndpointOp::BindNotification),
            0x1, 0, 0, 0,
            oz::to_root_cptr(n_s), 0);

        // Accepted op with GRANT receiver and !DUPLICATE input cap returns SYS_ERR_PERM
        auto nodup_in = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY),
            oz::to_root_cptr(ep_s),
            static_cast<std::uint64_t>(oz::RecvEndpointOp::BindNotification),
            0x1, 0, 0, 0,
            oz::to_root_cptr(n_s_nodup), 0);

        oz::sys_cap_delete(ep_s_nogrant);
        oz::sys_cap_delete(n_s_nodup);
        oz::sys_cap_delete(n_s);
        oz::sys_cap_delete(n);
        oz::sys_cap_delete(ep_c);
        oz::sys_cap_delete(ep_s);

        bool ok = (bad_op.code == oz::SYS_ERR_INVALID &&
                   nogrant_recv.code == oz::SYS_ERR_PERM &&
                   nodup_in.code == oz::SYS_ERR_PERM);
        TEST_REPORT("KTEST", "EntryPin [3/3] Error-code priority (unsupported op vs !GRANT vs !DUPLICATE)", ok);
    }
}

REGISTER_TEST_SUITE("regressions/invocation_entry_pinning", run_invocation_entry_pinning_regression_tests);

} // namespace
} // namespace oz::ktest
