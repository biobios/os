#include "ktest_helpers.hpp"

namespace oz::ktest {
namespace {


// ===========================================================================
// 9. Hybrid Capability Transfer & Zero-Copy IPC Tests (Step 3)
// ===========================================================================


static volatile bool g_step3_server_got_data = false;
static volatile bool g_step3_server_got_cap = false;
static volatile bool g_step3_server_replied = false;
static volatile std::uint32_t g_step3_srv_ep = 0;
static volatile std::uint32_t g_step3_srv_dest_slot = 0;
static volatile std::uint32_t g_step3_srv_reply_cap = 0;

static void step3_ipc_server_thread() {
    std::uint64_t recv_cptr = oz::to_root_cptr(g_step3_srv_dest_slot);
    std::uint64_t rax = oz::pack_ipc_ctrl(oz::Syscall::Recv);

    auto req = oz::sys_invoke_ipc(rax, g_step3_srv_ep, 0, 0, 0, 0, 0, 0, recv_cptr);
    if (req.code == 0) {
        if (req.rsi == 0x1111 && req.rdx == 0x2222 && req.r10 == 0x3333 && req.r8 == 0x4444 && req.r9 == 0x5555) {
            g_step3_server_got_data = true;
        }
        if (req.has_cap) {
            g_step3_server_got_cap = true;
        }

        // Server replies with Reply, sending g_step3_srv_reply_cap back to client
        bool has_rep_cap = (g_step3_srv_reply_cap != 0);
        std::uint64_t send_cptr = has_rep_cap ? oz::to_root_cptr(g_step3_srv_reply_cap) : oz::CPTR_NULL;
        std::uint64_t rep_rax = oz::pack_ipc_ctrl(oz::Syscall::Reply, false,
                                                  has_rep_cap ? oz::IpcSendCapMode::COPY : oz::IpcSendCapMode::NONE);
        auto rep_res = oz::sys_invoke_ipc(rep_rax, 0, 0xAAAA, 0xBBBB, 0xCCCC, 0xDDDD, 0xEEEE, send_cptr, 0);
        if (rep_res.code == 0) {
            g_step3_server_replied = true;
        }
    }
    worker_exit();
}

void run_step3_ipc_tests() {
    oz::sys_debug_print("\n\r--- 9. 9-Register 64-bit CPTR & Zero-Copy IPC Tests ---\n\r");

    // 1. Eliminated TCBOp::SetIpcWindows (9) returns SYS_ERR_INVALID
    {
        std::uint32_t test_tcb = oz::sys_tcb_create(oz::CAP_RAM);
        std::int64_t ret = oz::sys_invoke(test_tcb, 9ULL, oz::CPTR_ROOT, oz::CPTR_ROOT);
        oz::sys_cap_delete(test_tcb);

        TEST_REPORT("KTEST", "Eliminated TCBOp::SetIpcWindows (9) rejected with SYS_ERR_INVALID",
                    ret == oz::SYS_ERR_INVALID);
    }

    // 2. Hybrid Cap Transfer & 4-word Zero-Copy Register IPC (Call & Reply)
    {
        g_step3_server_got_data = false;
        g_step3_server_got_cap = false;
        g_step3_server_replied = false;

        std::uint32_t ep_cli = oz::g_slot_allocator.allocate_one();
        std::uint32_t ep_srv = oz::g_slot_allocator.allocate_one();
        oz::sys_endpoint_create(oz::CAP_RAM, oz::CAP_SELF_CSPACE, ep_cli, oz::CAP_SELF_CSPACE, ep_srv,
                               oz::ChannelMode::BLOCKING, oz::ChannelMode::BLOCKING);
        g_step3_srv_ep = ep_srv;

        std::uint32_t s_dest = oz::g_slot_allocator.allocate_one();
        clear_slot(s_dest);
        g_step3_srv_dest_slot = s_dest;

        std::uint32_t reply_notif = oz::sys_notification_create(oz::CAP_RAM);
        g_step3_srv_reply_cap = reply_notif;

        std::uint32_t srv_tcb = oz::sys_tcb_create(oz::CAP_RAM);
        std::uint32_t srv_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
        constexpr std::uint64_t SRV_STACK_VA = 0x700100000000ULL;
        oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, srv_stack, SRV_STACK_VA, 0x03, 16384);
        ktest_tcb_configure(srv_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                              reinterpret_cast<std::uint64_t>(step3_ipc_server_thread), SRV_STACK_VA + 16384);
        std::uint32_t srv_sched = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(srv_tcb, srv_sched);

        // Client creates a notification cap to transfer to server
        std::uint32_t client_send_cap = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t client_recv_slot = oz::g_slot_allocator.allocate_one();
        clear_slot(client_recv_slot);

        // Start server so it waits in Recv
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_sched, 50000);

        // Client issues Call: sends client_send_cap, expects reply into client_recv_slot
        std::uint64_t send_cptr = oz::to_root_cptr(client_send_cap);
        std::uint64_t recv_cptr = oz::to_root_cptr(client_recv_slot);
        std::uint64_t rax = oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY);

        auto call_res = oz::sys_invoke_ipc(rax, ep_cli, 0x1111, 0x2222, 0x3333, 0x4444, 0x5555, send_cptr, recv_cptr);

        // Switch back to server so it returns from Reply and exits cleanly
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_sched, 50000);

        bool call_ok = (call_res.code == 0);
        bool regs_ok = (call_res.rsi == 0xAAAA && call_res.rdx == 0xBBBB && call_res.r10 == 0xCCCC &&
                        call_res.r8 == 0xDDDD && call_res.r9 == 0xEEEE);
        bool cap_attached = call_res.has_cap;

        // Test signaling the received reply cap in client_recv_slot
        int sig_res = ktest_notif_signal(client_recv_slot, 0x777);
        bool reply_cap_valid = (sig_res == 0);

        // Test signaling the received cap in s_dest on server
        int srv_sig_res = ktest_notif_signal(s_dest, 0x888);
        bool srv_cap_valid = (srv_sig_res == 0);

        oz::sys_cap_delete(client_recv_slot);
        oz::sys_cap_delete(s_dest);
        oz::sys_cap_delete(ep_cli);
        oz::sys_cap_delete(ep_srv);
        oz::sys_cap_delete(client_send_cap);

        TEST_REPORT("KTEST", "Hybrid Cap Transfer & 5-word Zero-Copy Register IPC",
                    call_ok && regs_ok && cap_attached && reply_cap_valid && srv_cap_valid &&
                    g_step3_server_got_data && g_step3_server_got_cap && g_step3_server_replied);
    }

    // 3. 4-Party Verification: Endpoint without GRANT rejected
    {
        std::uint32_t ep_cli = oz::g_slot_allocator.allocate_one();
        std::uint32_t ep_srv = oz::g_slot_allocator.allocate_one();
        oz::sys_endpoint_create(oz::CAP_RAM, oz::CAP_SELF_CSPACE, ep_cli, oz::CAP_SELF_CSPACE, ep_srv);

        // Mint ep_cli without GRANT
        std::uint32_t ep_no_grant = oz::g_slot_allocator.allocate_one();
        clear_slot(ep_no_grant);
        oz::sys_cap_mint(oz::CAP_SELF_CSPACE, ep_no_grant, ep_cli, oz::CapRights::for_endpoint(oz::SlotRights::NONE, oz::CommRights::NONE).raw(), 0);

        std::uint32_t notif_slot = oz::g_slot_allocator.allocate_one();
        clear_slot(notif_slot);
        int notif_err = oz::sys_notification_create(oz::CAP_RAM, oz::CAP_SELF_CSPACE, notif_slot);
        std::uint32_t notif = (notif_err == 0) ? notif_slot : oz::INVALID_CAP_ID;

        std::uint64_t send_cptr = oz::to_root_cptr(notif);
        std::uint64_t rax = oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY);

        auto res = oz::sys_invoke_ipc(rax, ep_no_grant, 1, 2, 3, 4, 5, send_cptr, 0);
        bool perm_rejected = (res.code == oz::SYS_ERR_PERM);

        // Verify source cap not destroyed
        int sig_ok = ktest_notif_signal(notif, 1);
        bool src_preserved = (sig_ok == 0);

        oz::sys_cap_delete(notif);
        oz::sys_cap_delete(ep_no_grant);
        oz::sys_cap_delete(ep_cli);
        oz::sys_cap_delete(ep_srv);

        TEST_REPORT("KTEST", "4-Party Verification: Endpoint without GRANT rejected",
                    perm_rejected && src_preserved);
    }

    // 4. 4-Party Verification: Cap without DUPLICATE rejected
    {
        std::uint32_t ep_cli = oz::g_slot_allocator.allocate_one();
        std::uint32_t ep_srv = oz::g_slot_allocator.allocate_one();
        oz::sys_endpoint_create(oz::CAP_RAM, oz::CAP_SELF_CSPACE, ep_cli, oz::CAP_SELF_CSPACE, ep_srv);

        std::uint32_t notif = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t notif_no_dup = oz::g_slot_allocator.allocate_one();
        clear_slot(notif_no_dup);
        oz::sys_cap_mint(oz::CAP_SELF_CSPACE, notif_no_dup, notif, oz::CapRights::for_recv_notification(oz::SlotRights::NONE, oz::CommRights::NONE, oz::ObjectRights::RecvNotification::WAIT).raw(), 0);

        std::uint64_t send_cptr = oz::to_root_cptr(notif_no_dup);
        std::uint64_t rax = oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY);

        auto res = oz::sys_invoke_ipc(rax, ep_cli, 1, 2, 3, 4, 5, send_cptr, 0);
        bool perm_rejected = (res.code == oz::SYS_ERR_PERM);

        oz::sys_cap_delete(notif_no_dup);
        oz::sys_cap_delete(notif);
        oz::sys_cap_delete(ep_cli);
        oz::sys_cap_delete(ep_srv);

        TEST_REPORT("KTEST", "4-Party Verification: Cap without DUPLICATE rejected", perm_rejected);
    }

    // 5. CALL_NONBLOCK mode without receiver returns SYS_ERR_WOULDBLOCK
    {
        std::uint32_t ep_nb_cli = oz::g_slot_allocator.allocate_one();
        std::uint32_t ep_nb_srv = oz::g_slot_allocator.allocate_one();
        oz::sys_endpoint_create(oz::CAP_RAM, oz::CAP_SELF_CSPACE, ep_nb_cli, oz::CAP_SELF_CSPACE, ep_nb_srv,
                               oz::ChannelMode::CALL_NONBLOCK, oz::ChannelMode::BLOCKING);

        std::uint64_t rax = oz::pack_ipc_ctrl(oz::Syscall::Call);

        auto res = oz::sys_invoke_ipc(rax, ep_nb_cli, 10, 20, 30, 40, 50);
        bool wouldblock_ok = (res.code == oz::SYS_ERR_WOULDBLOCK);

        oz::sys_cap_delete(ep_nb_cli);
        oz::sys_cap_delete(ep_nb_srv);

        TEST_REPORT("KTEST", "CALL_NONBLOCK mode without receiver returns SYS_ERR_WOULDBLOCK", wouldblock_ok);
    }

    // 6. CPTR_ROOT IPC Copy obeys root_cslot DUPLICATE | GRANT rights
    {
        std::uint32_t ep_cli = oz::g_slot_allocator.allocate_one();
        std::uint32_t ep_srv = oz::g_slot_allocator.allocate_one();
        oz::sys_endpoint_create(oz::CAP_RAM, oz::CAP_SELF_CSPACE, ep_cli, oz::CAP_SELF_CSPACE, ep_srv);

        std::uint64_t rax = oz::pack_ipc_ctrl(oz::Syscall::Call, true, oz::IpcSendCapMode::COPY);

        auto res = oz::sys_invoke_ipc(rax, ep_cli, 1, 2, 3, 4, 5, oz::CPTR_ROOT, 0);
        bool root_copy_allowed = (res.code == oz::SYS_ERR_WOULDBLOCK);

        oz::sys_cap_delete(ep_cli);
        oz::sys_cap_delete(ep_srv);

        TEST_REPORT("KTEST", "CPTR_ROOT IPC Copy permitted via 64-bit CPTR_ROOT in r12", root_copy_allowed);
    }

    // 7. Direct 64-bit CPTR capability transfer across 2-level CNode via r12
    {
        std::uint32_t ep_cli = oz::g_slot_allocator.allocate_one();
        std::uint32_t ep_srv = oz::g_slot_allocator.allocate_one();
        oz::sys_endpoint_create(oz::CAP_RAM, oz::CAP_SELF_CSPACE, ep_cli, oz::CAP_SELF_CSPACE, ep_srv);

        std::uint32_t child_cnode = oz::sys_cspace_create(oz::CAP_RAM);
        std::uint32_t test_notif = oz::sys_notification_create(oz::CAP_RAM);

        // Put test_notif into child_cnode slot 5 via 2-level CPTR
        std::uint64_t leaf_2lvl = oz::compose_cptr(child_cnode, 5);
        oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Copy),
                       leaf_2lvl, oz::to_root_cptr(test_notif), static_cast<std::uint64_t>(oz::CapRights::ALL));

        // Start server thread
        g_step3_server_got_data = false;
        g_step3_server_got_cap = false;
        g_step3_server_replied = false;
        g_step3_srv_ep = ep_srv;

        std::uint32_t s_dest = oz::g_slot_allocator.allocate_one();
        clear_slot(s_dest);
        g_step3_srv_dest_slot = s_dest;
        g_step3_srv_reply_cap = 0;

        std::uint32_t srv_tcb = oz::sys_tcb_create(oz::CAP_RAM);
        std::uint32_t srv_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
        constexpr std::uint64_t SRV2_STACK_VA = 0x700110000000ULL;
        oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, srv_stack, SRV2_STACK_VA, 0x03, 16384);
        ktest_tcb_configure(srv_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                              reinterpret_cast<std::uint64_t>(step3_ipc_server_thread), SRV2_STACK_VA + 16384);
        std::uint32_t srv_sched = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(srv_tcb, srv_sched);

        // Switch to server so it waits in Recv
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_sched, 50000);

        // Send 64-bit 2-level leaf_2lvl directly via r12
        std::uint64_t rax = oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY);

        auto call_res = oz::sys_invoke_ipc(rax, ep_cli, 0x1111, 0x2222, 0x3333, 0x4444, 0x5555, leaf_2lvl, 0);

        // Switch to server to let it exit
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_sched, 50000);

        bool call_ok = (call_res.code == 0);
        int sig_res = ktest_notif_signal(s_dest, 0x999);
        bool srv_cap_valid = (sig_res == 0);

        oz::sys_cap_delete(s_dest);
        oz::sys_cap_delete(ep_cli);
        oz::sys_cap_delete(ep_srv);
        oz::sys_cap_delete(test_notif);
        oz::sys_cap_delete(child_cnode);
        oz::sys_cap_delete(srv_tcb);
        oz::sys_cap_delete(srv_sched);

        TEST_REPORT("KTEST", "64-bit 2-level CPTR capability transfer via r12 without IPC Window",
                    call_ok && srv_cap_valid && g_step3_server_got_cap);
    }

    // 8. Kernel Invocation 5-word return emulation & tier-1 status
    {
        std::uint32_t frame_cap = oz::sys_frame_alloc(oz::CAP_RAM, 1);
        std::uint64_t rax = oz::pack_ipc_ctrl(oz::Syscall::Call);
        auto res = oz::sys_invoke_ipc(rax, frame_cap, static_cast<std::uint64_t>(oz::FrameOp::GetSize));
        bool tier1_ok = (res.code == 0);
        bool tier2_ok = (res.rsi == 0);
        bool size_ok = (res.rdx == 4096);
        oz::sys_cap_delete(frame_cap);

        TEST_REPORT("KTEST", "Kernel Invocation 5-word return emulation & tier-1 status",
                    tier1_ok && tier2_ok && size_ok);
    }
}

REGISTER_TEST_SUITE("ipc/step3_ipc", run_step3_ipc_tests);


// ===========================================================================
// 10. Transparent Interception / Proxy PoC Tests (Step 5)
// ===========================================================================

static volatile bool g_proxy_zero_collision = false;
static volatile bool g_proxy_badge_matched = false;
static volatile bool g_proxy_payload_intact = false;
static volatile bool g_proxy_probe_beef_delivered = false;
static volatile bool g_proxy_probe_ffff_delivered = false;
static volatile bool g_proxy_invalid_param_detected = false;
static volatile bool g_proxy_unknown_op_detected = false;
static volatile std::uint32_t g_proxy_srv_ep = 0;

static void proxy_server_thread() {
    // 1. Wait for initial request (TCBOp::SetContext)
    std::uint64_t rax = oz::pack_ipc_ctrl(oz::Syscall::Recv);

    auto req1 = oz::sys_invoke_ipc(rax, g_proxy_srv_ep, 0, 0, 0, 0, 0);
    if (req1.code == 0) {
        // Verify TCBOp::SetContext in rsi (payload[0])
        if (req1.rsi == static_cast<std::uint64_t>(oz::TCBOp::SetContext)) {
            g_proxy_zero_collision = true;
        }
        // Verify badge 0xCAFEBABE in req1.badge (rdi)
        if (req1.badge == 0xCAFEBABEULL) {
            g_proxy_badge_matched = true;
        }
        // Verify payload registers intact
        if (req1.rdx == 0x1000 && req1.r10 == 0x2000 &&
            req1.r8 == 0x400000 && req1.r9 == 0x7ffffff0000ULL) {
            g_proxy_payload_intact = true;
        }

        // 2. Policy inspection & Reply with status 0, and wait for probing request 1 (0xbeef)
        std::uint64_t rep_rax = oz::pack_ipc_ctrl(oz::Syscall::ReplyRecv);
        auto req2 = oz::sys_invoke_ipc(rep_rax, g_proxy_srv_ep, 0, 0, 0, 0, 0);
        if (req2.code == 0) {
            if (req2.rsi == 0xBEEFULL && req2.badge == 0xCAFEBABEULL) {
                g_proxy_probe_beef_delivered = true;
            }

            // 3. Reply to 0xbeef, and wait for probing request 2 (0xffff)
            auto req3 = oz::sys_invoke_ipc(rep_rax, g_proxy_srv_ep, 0, 0, 0, 0, 0);
            if (req3.code == 0) {
                if (req3.rsi == 0xFFFFULL && req3.badge == 0xCAFEBABEULL) {
                    g_proxy_probe_ffff_delivered = true;
                }

                // 4. Reply to 0xffff, and wait for request 3 (invalid parameters: rsp == 0)
                auto req4 = oz::sys_invoke_ipc(rep_rax, g_proxy_srv_ep, 0, 0, 0, 0, 0);
                if (req4.code == 0) {
                    if (req4.rsi == static_cast<std::uint64_t>(oz::TCBOp::SetContext) &&
                        req4.r9 == 0 /* user_rsp == 0 */) {
                        g_proxy_invalid_param_detected = true;
                    }

                    // 5. Reply to request 3, and wait for request 4 (unknown op: 0x7777)
                    auto req5 = oz::sys_invoke_ipc(rep_rax, g_proxy_srv_ep, 0, 0, 0, 0, 0);
                    if (req5.code == 0) {
                        if (req5.rsi == 0x7777ULL) {
                            g_proxy_unknown_op_detected = true;
                        }

                        // 6. Final reply
                        std::uint64_t final_rep_rax = oz::pack_ipc_ctrl(oz::Syscall::Reply);
                        oz::sys_invoke_ipc(final_rep_rax, 0, 0, 0, 0, 0, 0);
                    }
                }
            }
        }
    }
    worker_exit();
}

void run_transparent_interception_tests() {
    oz::sys_debug_print("\n\r--- 10. Transparent Interception / Proxy PoC Tests ---\n\r");

    g_proxy_zero_collision = false;
    g_proxy_badge_matched = false;
    g_proxy_payload_intact = false;
    g_proxy_probe_beef_delivered = false;
    g_proxy_probe_ffff_delivered = false;
    g_proxy_invalid_param_detected = false;
    g_proxy_unknown_op_detected = false;

    // a) Proxy Server & Client endpoint pair
    std::uint32_t ep_proxy_srv = oz::g_slot_allocator.allocate_one();
    std::uint32_t ep_raw_cli = oz::g_slot_allocator.allocate_one();
    oz::sys_endpoint_create(oz::CAP_RAM, oz::CAP_SELF_CSPACE, ep_raw_cli,
                           oz::CAP_SELF_CSPACE, ep_proxy_srv,
                           oz::ChannelMode::BLOCKING, oz::ChannelMode::BLOCKING);
    g_proxy_srv_ep = ep_proxy_srv;

    // b) Mint v_tcb with badge 0xCAFEBABE and no GRANT/Slot rights (Send-only / Virtual TCB)
    std::uint32_t v_tcb = oz::g_slot_allocator.allocate_one();
    clear_slot(v_tcb);
    oz::sys_cap_mint(oz::CAP_SELF_CSPACE, v_tcb, ep_raw_cli,
                     oz::CapRights::for_endpoint(oz::SlotRights::NONE, oz::CommRights::NONE).raw(), 0xCAFEBABEULL);
    // Delete ep_raw_cli so client only holds v_tcb
    oz::sys_cap_delete(ep_raw_cli);

    // Spawn proxy server thread
    std::uint32_t srv_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t srv_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    constexpr std::uint64_t PROXY_STACK_VA = 0x700200000000ULL;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, srv_stack, PROXY_STACK_VA, 0x03, 16384);
    ktest_tcb_configure(srv_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(proxy_server_thread), PROXY_STACK_VA + 16384);
    std::uint32_t srv_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    oz::sys_tcb_bind_sched_node(srv_tcb, srv_sched);

    // Initial switch to server so it enters Recv
    ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_sched, 50000);

    // c) Client issues regular sys_invoke(v_tcb, TCBOp::SetContext, ...)
    std::int64_t invoke_res = oz::sys_invoke(
        v_tcb,
        static_cast<std::uint64_t>(oz::TCBOp::SetContext),
        0x1000, 0x2000, 0x400000, 0x7ffffff0000ULL
    );

    TEST_REPORT("KTEST", "Transparent Interception: Zero Collision & Badge Verification",
                g_proxy_zero_collision && g_proxy_badge_matched);

    TEST_REPORT("KTEST", "Transparent Interception: 4-word Payload Integrity & Emulation Status",
                (invoke_res == 0) && g_proxy_payload_intact);

    // g) Probing resistance test 1: undefined op 0xbeef
    std::int64_t probe_beef_res = oz::sys_invoke(v_tcb, 0xBEEFULL, 0x11, 0x22, 0x33, 0x44);
    bool probe_beef_ok = (probe_beef_res == 0) && g_proxy_probe_beef_delivered;
    TEST_REPORT("KTEST", "Probing Resistance: Reserved Op 0xbeef transparently delivered", probe_beef_ok);

    // g) Probing resistance test 2: undefined op 0xffff
    std::int64_t probe_ffff_res = oz::sys_invoke(v_tcb, 0xFFFFULL, 0xAA, 0xBB, 0xCC, 0xDD);
    bool probe_ffff_ok = (probe_ffff_res == 0) && g_proxy_probe_ffff_delivered;
    TEST_REPORT("KTEST", "Probing Resistance: Reserved Op 0xffff transparently delivered", probe_ffff_ok);

    // Comparison test: Real kernel TCB rejects undefined op with SYS_ERR_INVALID at kernel boundary
    std::uint32_t real_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::int64_t real_probe_res = oz::sys_invoke(real_tcb, 0xBEEFULL, 0x11, 0x22, 0x33, 0x44);
    bool real_tcb_rejected = (real_probe_res == oz::SYS_ERR_INVALID);
    TEST_REPORT("KTEST", "Probing Comparison: Real kernel TCB rejects 0xbeef at boundary", real_tcb_rejected);

    // Abnormal Case 1: Invalid parameters (SetContext with user_rsp == 0) delivered to proxy
    std::int64_t invalid_param_res = oz::sys_invoke(v_tcb, static_cast<std::uint64_t>(oz::TCBOp::SetContext), 0x1000, 0x2000, 0x400000, 0);
    bool invalid_param_ok = (invalid_param_res == 0) && g_proxy_invalid_param_detected;
    TEST_REPORT("KTEST", "Transparent Proxy: Invalid parameter delivery & policy inspection", invalid_param_ok);

    // Abnormal Case 2: Unknown operation 0x7777 delivered to proxy
    std::int64_t unknown_op_res = oz::sys_invoke(v_tcb, 0x7777ULL, 0x55, 0x66, 0x77, 0x88);
    bool unknown_op_ok = (unknown_op_res == 0) && g_proxy_unknown_op_detected;
    TEST_REPORT("KTEST", "Transparent Proxy: Unknown operation delivery & policy inspection", unknown_op_ok);

    // Abnormal Case 3: Permission error propagation (no-GRANT proxy cap rejects Cap Call at kernel boundary)
    std::uint32_t ep_srv_err = oz::g_slot_allocator.allocate_one();
    std::uint32_t ep_cli_err = oz::g_slot_allocator.allocate_one();
    oz::sys_endpoint_create(oz::CAP_RAM, oz::CAP_SELF_CSPACE, ep_cli_err,
                           oz::CAP_SELF_CSPACE, ep_srv_err,
                           oz::ChannelMode::BLOCKING, oz::ChannelMode::BLOCKING);
    std::uint32_t v_tcb_ro = oz::g_slot_allocator.allocate_one();
    clear_slot(v_tcb_ro);
    oz::sys_cap_mint(oz::CAP_SELF_CSPACE, v_tcb_ro, ep_cli_err,
                     oz::CapRights::for_endpoint(oz::SlotRights::ALL, oz::CommRights::NONE).raw(), 0xBAD0ULL);
    oz::sys_cap_delete(ep_cli_err);

    std::uint32_t dummy_cap = oz::sys_notification_create(oz::CAP_RAM);
    std::uint64_t ro_rax = oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY);
    auto ro_call_res = oz::sys_invoke_ipc(ro_rax, v_tcb_ro, static_cast<std::uint64_t>(oz::TCBOp::SetCSpace),
                                          0, 0, 0, 0, oz::to_root_cptr(dummy_cap), 0);
    bool ro_perm_rejected = (ro_call_res.code == oz::SYS_ERR_PERM);
    TEST_REPORT("KTEST", "Transparent Proxy: Permission error propagation (no-GRANT cap rejected with SYS_ERR_PERM)", ro_perm_rejected);
    oz::sys_cap_delete(dummy_cap);

    oz::sys_cap_delete(v_tcb_ro);
    oz::sys_cap_delete(ep_srv_err);

    // Switch to server to allow it to exit cleanly
    ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_sched, 50000);

    // Abnormal Case 4: Server teardown unblocking & error propagation
    // Revoking server endpoint revokes derived proxy v_tcb cap
    oz::sys_cap_revoke(ep_proxy_srv);
    oz::sys_cap_delete(ep_proxy_srv);
    std::int64_t dead_res = oz::sys_invoke(v_tcb, static_cast<std::uint64_t>(oz::TCBOp::SetContext), 0x10, 0x20, 0x30, 0x40);
    bool dead_handled = (dead_res == oz::SYS_ERR_INVALID_CPTR);
    TEST_REPORT("KTEST", "Transparent Proxy: Server teardown unblocking & error propagation", dead_handled);

    oz::sys_cap_revoke(srv_stack);
    oz::sys_cap_delete(srv_stack);
    oz::sys_cap_delete(real_tcb);
    oz::sys_cap_delete(v_tcb);
    oz::sys_cap_delete(srv_sched);
    oz::sys_cap_delete(srv_tcb);
}

REGISTER_TEST_SUITE("ipc/transparent_interception", run_transparent_interception_tests);


// =============================================================================
// 12. Tier 0 libozrt Unit Tests (Result, SubCSpace, VSpaceManager, Heap)
// =============================================================================
static void run_tier0_libozrt_tests() {
    oz::sys_debug_print("\n\r--- 12. Tier 0 libozrt Unit Tests ---\n\r");

    // 1. Result<T> basic semantics
    {
        oz::Result<int> ok_res(42);
        bool is_ok = ok_res.is_ok() && !ok_res.is_err() && ok_res.value() == 42;

        oz::Result<int> err_res(oz::OzError::InvalidArgument);
        bool is_err = err_res.is_err() && !ok_res.is_err() && err_res.error() == oz::OzError::InvalidArgument;

        auto mapped = ok_res.map([](int x) { return x * 2; });
        bool map_ok = mapped.is_ok() && mapped.value() == 84;

        auto chained = ok_res.and_then([](int x) -> oz::Result<int> {
            return oz::Result<int>(x + 10);
        });
        bool chain_ok = chained.is_ok() && chained.value() == 52;

        bool val_or_ok = (ok_res.value_or(100) == 42) && (err_res.value_or(100) == 100);
        bool wouldblock_ok = (oz::to_oz_error(-2) == oz::OzError::WouldBlock);

        TEST_REPORT("KTEST", "libozrt: Result<T> basic, map, value_or and and_then",
                    is_ok && is_err && map_ok && chain_ok && val_or_ok && wouldblock_ok);
    }

    // 2. ArenaSlotStrategy & SubCSpace
    {
        oz::ArenaSlotStrategy arena(5);
        auto s1 = arena.allocate_slot();
        auto s2 = arena.allocate_slot();
        bool alloc_ok = (s1 == 0 && s2 == 1 && arena.capacity() == 5 && !arena.is_full());

        TEST_REPORT("KTEST", "libozrt: ArenaSlotStrategy allocation & bounds", alloc_ok);
    }

    // 3. BitmapSlotStrategy allocation & free reuse
    {
        oz::BitmapSlotStrategy<64> bmp;
        auto s1 = bmp.allocate_slot();
        auto s2 = bmp.allocate_slot();
        bool alloc_ok = (s1 == 0 && s2 == 1);
        bmp.free_slot(oz::CapHandle{}, 0, 6);
        auto s3 = bmp.allocate_slot();
        bool reuse_ok = (s3 == 0); // slot 0 was reused

        TEST_REPORT("KTEST", "libozrt: BitmapSlotStrategy reuse on free", alloc_ok && reuse_ok);
    }

    // 4. SubCSpace wrapper
    {
        oz::SubCSpace<oz::ArenaSlotStrategy> sub(oz::CapHandle::borrow_root_slot(0), 12, 6, oz::ArenaSlotStrategy(10));
        auto slot = sub.allocate_cptr();
        auto scoped = sub.allocate_scoped();
        bool slot_ok = slot.is_ok() && (oz::decode_cptr(slot.value()).depth == 18);
        bool scoped_ok = scoped.is_ok() && scoped.value().is_valid() &&
                         (oz::decode_cptr(scoped.value().cptr()).depth == 18);
        bool cnode_ok = sub.cnode_cap().is_valid() && (sub.cnode_cap().cptr() == oz::encode_cptr(0, 12));
        bool sub_ok = slot_ok && scoped_ok && cnode_ok;

        TEST_REPORT("KTEST", "libozrt: SubCSpace slot allocation", sub_ok);
    }
}

REGISTER_TEST_SUITE("ipc/tier0_libozrt", run_tier0_libozrt_tests);


// =============================================================================
// 13. Tier 0 libozipc Unit Tests (SpscRingBuffer, Request/Response packing)
// =============================================================================
static void run_tier0_libozipc_tests() {
    oz::sys_debug_print("\n\r--- 13. Tier 0 libozipc Unit Tests ---\n\r");

    // 1. Request / Response ABI encoding
    {
        struct TestPayload {
            std::uint64_t a;
            std::uint64_t b;
        };

        oz::ipc::Request<std::uint32_t, TestPayload> req{0x1234, {10, 20}, 42};
        bool req_ok = (req.cmd == 0x1234 && req.payload.a == 10 && req.payload.b == 20 &&
                       req.send_cptr == 42);

        oz::ipc::Response<std::uint64_t, TestPayload> resp{0, {100, 200}, oz::CapHandle{}, 99};
        bool resp_ok = (resp.status == 0 && resp.payload.a == 100 && resp.payload.b == 200 &&
                        resp.badge == 99);

        oz::ipc::Response<oz::OzError> err_resp{oz::OzError::OutOfMemory};
        bool err_ok = (err_resp.status == oz::OzError::OutOfMemory);

        TEST_REPORT("KTEST", "libozipc: Request & Response ABI layout", req_ok && resp_ok && err_ok);
    }

    // 2. SpscRingBuffer FIFO & Wrap-Around
    {
        oz::ipc::SpscRingStorage<std::uint32_t, 4> storage;
        oz::ipc::SpscRingBuffer<std::uint32_t, 4> ring(&storage);

        bool init_empty = ring.empty() && !ring.full() && ring.size() == 0; // NOLINT(readability-container-size-empty)
        bool p1 = ring.push(10, oz::ipc::NotifyMode::None).is_ok();
        bool p2 = ring.push(20, oz::ipc::NotifyMode::None).is_ok();
        bool p3 = ring.push(30, oz::ipc::NotifyMode::None).is_ok();
        bool p4 = ring.push(40, oz::ipc::NotifyMode::None).is_ok();
        bool p5_full = ring.push(50, oz::ipc::NotifyMode::None).is_err(); // full

        auto v1 = ring.pop();
        auto v2 = ring.pop();
        bool pop12_ok = (v1.is_ok() && v1.value() == 10 && v2.is_ok() && v2.value() == 20);

        bool p6 = ring.push(50, oz::ipc::NotifyMode::None).is_ok();
        bool p7 = ring.push(60, oz::ipc::NotifyMode::None).is_ok();

        auto v3 = ring.pop();
        auto v4 = ring.pop();
        auto v5 = ring.pop();
        auto v6 = ring.pop();
        bool pop3456_ok = (v3.is_ok() && v3.value() == 30 &&
                           v4.is_ok() && v4.value() == 40 &&
                           v5.is_ok() && v5.value() == 50 &&
                           v6.is_ok() && v6.value() == 60);
        bool final_empty = ring.empty();

        bool ring_pass = init_empty && p1 && p2 && p3 && p4 && p5_full &&
                         pop12_ok && p6 && p7 && pop3456_ok && final_empty;

        TEST_REPORT("KTEST", "libozipc: SpscRingBuffer FIFO & Wrap-Around", ring_pass);
    }
}

REGISTER_TEST_SUITE("ipc/tier0_libozipc", run_tier0_libozipc_tests);


// Local copy of frozen-subchain workers for IPC state-machine tests
static volatile bool g_sm_h_worker_started = false;
static volatile bool g_sm_h_timeout_occurred = false;
static volatile bool g_sm_h_worker_resumed = false;
static volatile bool g_sm_h_subsched_finished = false;
static std::uint32_t g_sm_h_worker_sched = 0;
static std::uint32_t g_sm_h_sub_sched = 0;

static void sm_h_worker_thread() {
    g_sm_h_worker_started = true;
    while (!g_sm_h_timeout_occurred) {
        __asm__ volatile("pause");
    }
    g_sm_h_worker_resumed = true;
    worker_exit();
}

static void sm_h_subsched_thread() {
    ktest_switch(g_sm_h_sub_sched, g_sm_h_worker_sched, 200000);
    g_sm_h_subsched_finished = true;
    worker_exit();
}


// =============================================================================
// 15. Thread/SchedNode State Machine & ReplyRecv Bugfix Tests
// =============================================================================
static volatile std::uint32_t g_rr_ep_s = 0;
static volatile std::uint32_t g_rr_ep_c = 0;
static volatile int g_rr_phase1_err = 0;
static volatile int g_rr_phase2_err = 0;
static volatile int g_rr_reply_res = -1;
static volatile bool g_rr_cli_ok = false;

static void rr_test_client_worker() {
    oz::IPCMessage req{};
    oz::IPCMessage rep{};
    req.data[0] = 0xCAFE0001ULL;
    g_rr_cli_ok = (oz::sys_call(g_rr_ep_c, &req, &rep) && rep.data[0] == 0xCAFE0002ULL);
    worker_exit();
}

static void rr_phase1_err_server_worker() {
    oz::IPCMessage req{};
    if (oz::sys_reply_and_recv(g_rr_ep_s, nullptr, &req, 0) != 0) {
        worker_exit(1);
    }
    oz::IPCMessage bad_rep{};
    bad_rep.data[0] = 0xBAD0;
    bad_rep.has_cap = true;
    bad_rep.transferred_cap = 0x3FFF; // Unpopulated slot -> Phase 1 transfer error
    g_rr_phase1_err = oz::sys_reply_and_recv(g_rr_ep_s, &bad_rep, &req, 0);

    oz::IPCMessage ok_rep{};
    ok_rep.data[0] = 0xCAFE0002ULL;
    oz::sys_reply(&ok_rep);
    worker_exit();
}

static void rr_phase2_err_server_worker() {
    oz::IPCMessage req{};
    if (oz::sys_reply_and_recv(g_rr_ep_s, nullptr, &req, 0) != 0) {
        worker_exit(1);
    }
    oz::IPCMessage ok_rep{};
    ok_rep.data[0] = 0xCAFE0002ULL;
    // Invalid endpoint in Phase 2 after valid Phase 1 Reply
    g_rr_phase2_err = oz::sys_reply_and_recv(0xDEAD, &ok_rep, &req, 0);
    worker_exit();
}

static void rr_standalone_reply_server_worker() {
    oz::IPCMessage req{};
    if (oz::sys_reply_and_recv(g_rr_ep_s, nullptr, &req, 0) != 0) {
        worker_exit(1);
    }
    oz::IPCMessage ok_rep{};
    ok_rep.data[0] = 0xCAFE0002ULL;
    g_rr_reply_res = oz::sys_reply(&ok_rep);
    worker_exit();
}

static volatile std::uint32_t g_sm_notif = 0;
static volatile bool g_sm_woke = false;
static void sm_notif_wait_worker() {
    std::uint64_t badge = 0;
    oz::sys_notification_wait(g_sm_notif, &badge);
    g_sm_woke = true;
    worker_exit();
}

static volatile bool g_sm_spin_stop = false;
static void sm_spin_timeout_worker() {
    while (!g_sm_spin_stop) {
        __asm__ volatile("pause");
    }
    worker_exit();
}


static volatile std::uint32_t g_sm_irq_notif = 0;
static volatile std::uint32_t g_sm_irq_cap = 0;
static volatile int g_sm_irq_wait_res = 0;
static volatile std::uint64_t g_sm_irq_wait_lo = 0;
static void sm_irq_wait_worker() {
    std::uint64_t lo = 0;
    (void)oz::sys_irq_ack(g_sm_irq_cap);
    g_sm_irq_wait_res = oz::sys_notification_wait(g_sm_irq_notif, &lo);
    g_sm_irq_wait_lo = lo;
    worker_exit();
}

static volatile int g_sm_exit_status = 0;
static void sm_sys_exit_worker() {
    oz::sys_exit(g_sm_exit_status);
}

static void run_state_machine_and_replyrecv_tests() {
    oz::sys_debug_print("\n\r--- 15. Thread/SchedNode State Machine & ReplyRecv Tests ---\n\r");

    auto make_worker = [](void (*entry)(), std::uint64_t stack_va) -> std::uint32_t {
        std::uint32_t tcb = oz::sys_tcb_create(oz::CAP_RAM);
        std::uint32_t stk = oz::sys_frame_alloc(oz::CAP_RAM, 4);
        oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, stk, stack_va, 0x03, 16384);
        ktest_tcb_configure(tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                              reinterpret_cast<std::uint64_t>(entry), stack_va + 16384);
        return tcb;
    };

    // 1. ReplyRecv Phase 1 transfer error (with and without own_sched)
    for (int with_own = 0; with_own <= 1; ++with_own) {
        std::uint32_t ep_c = 0, ep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
        g_rr_ep_c = ep_c;
        g_rr_ep_s = ep_s;

        std::uint32_t srv_tcb = make_worker(rr_phase1_err_server_worker,
                                            with_own ? 0x700300000000ULL : 0x700301000000ULL);
        std::uint32_t srv_init_b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(srv_tcb, srv_init_b);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_init_b, 50000);
        if (!with_own) {
            oz::sys_tcb_unbind_sched_node(srv_tcb);
            oz::sys_cap_delete(srv_init_b);
        }

        std::uint32_t cli_tcb = make_worker(rr_test_client_worker,
                                            with_own ? 0x700302000000ULL : 0x700303000000ULL);
        std::uint32_t cli_b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(cli_tcb, cli_b);

        g_rr_phase1_err = 0;
        g_rr_cli_ok = false;
        SchedResult cres = ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_b, 100000);
        bool ok = (g_rr_phase1_err < 0 && g_rr_cli_ok &&
                   (cres.reason == SchedReason::ORPHANED));
        if (with_own) {
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_init_b, 50000);
            oz::sys_cap_delete(srv_init_b);
        } else {
            std::uint32_t b2 = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(srv_tcb, b2);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, b2, 50000);
            oz::sys_cap_delete(b2);
        }
        oz::sys_cap_delete(srv_tcb);
        oz::sys_cap_delete(cli_tcb);
        oz::sys_cap_delete(cli_b);
        oz::sys_cap_delete(ep_c);
        oz::sys_cap_delete(ep_s);

        TEST_REPORT("KTEST",
                    with_own ? "ReplyRecv Phase 1 error preserves sched & retries (own_sched != null)"
                             : "ReplyRecv Phase 1 error preserves sched & retries (own_sched == null)",
                    ok);
    }

    // 2. ReplyRecv Phase 2 invalid ep_cptr (with own_sched != null and == null)
    for (int with_own = 0; with_own <= 1; ++with_own) {
        std::uint32_t ep_c = 0, ep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
        g_rr_ep_c = ep_c;
        g_rr_ep_s = ep_s;

        std::uint32_t srv_tcb = make_worker(rr_phase2_err_server_worker,
                                            with_own ? 0x700304000000ULL : 0x700305000000ULL);
        std::uint32_t srv_b = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t srv_notif = oz::sys_notification_create(oz::CAP_RAM);
        static constexpr std::uint64_t RR_BADGE = 0x1234;
        if (with_own) {
            ktest_bind_sched_node_notif(srv_b, srv_notif, RR_BADGE);
        }
        oz::sys_tcb_bind_sched_node(srv_tcb, srv_b);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_b, 50000);
        if (!with_own) {
            oz::sys_tcb_unbind_sched_node(srv_tcb);
            oz::sys_cap_delete(srv_b);
        }

        std::uint32_t cli_tcb = make_worker(rr_test_client_worker,
                                            with_own ? 0x700306000000ULL : 0x700307000000ULL);
        std::uint32_t cli_b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(cli_tcb, cli_b);

        g_rr_phase2_err = 0;
        g_rr_cli_ok = false;
        SchedResult cres = ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_b, 100000);

        bool notif_ok = true;
        if (with_own) {
            std::uint64_t badge = 0;
            notif_ok = (oz::sys_notification_poll(srv_notif, &badge) == 0 && badge == RR_BADGE);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_b, 50000);
            oz::sys_cap_delete(srv_b);
        } else {
            std::uint32_t b2 = oz::sys_sched_node_create(oz::CAP_RAM);
            ktest_bind_sched_node_notif(b2, srv_notif, RR_BADGE);
            oz::sys_tcb_bind_sched_node(srv_tcb, b2);
            std::uint64_t badge = 0;
            notif_ok = (oz::sys_notification_poll(srv_notif, &badge) == 0 && badge == RR_BADGE);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, b2, 50000);
            oz::sys_cap_delete(b2);
        }

        bool ok = (g_rr_cli_ok && notif_ok &&
                   oz::is_reply_completed_error(g_rr_phase2_err) &&
                   oz::unwrap_recv_phase_error(g_rr_phase2_err) == oz::SYS_ERR_LOOKUP_NOT_CNODE &&
                   (cres.reason == SchedReason::ORPHANED));

        oz::sys_cap_delete(srv_notif);
        oz::sys_cap_delete(srv_tcb);
        oz::sys_cap_delete(cli_tcb);
        oz::sys_cap_delete(cli_b);
        oz::sys_cap_delete(ep_c);
        oz::sys_cap_delete(ep_s);

        TEST_REPORT("KTEST",
                    with_own ? "ReplyRecv Phase 2 error returns sched & notifies (own_sched != null)"
                             : "ReplyRecv Phase 2 error returns sched & resumes on bind (own_sched == null)",
                    ok);
    }

    // 3. Standalone Syscall::Reply (with own_sched != null and == null)
    for (int with_own = 0; with_own <= 1; ++with_own) {
        std::uint32_t ep_c = 0, ep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
        g_rr_ep_c = ep_c;
        g_rr_ep_s = ep_s;

        std::uint32_t srv_tcb = make_worker(rr_standalone_reply_server_worker,
                                            with_own ? 0x700308000000ULL : 0x700309000000ULL);
        std::uint32_t srv_b = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t srv_notif = oz::sys_notification_create(oz::CAP_RAM);
        static constexpr std::uint64_t SR_BADGE = 0x5678;
        if (with_own) {
            ktest_bind_sched_node_notif(srv_b, srv_notif, SR_BADGE);
        }
        oz::sys_tcb_bind_sched_node(srv_tcb, srv_b);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_b, 50000);
        if (!with_own) {
            oz::sys_tcb_unbind_sched_node(srv_tcb);
            oz::sys_cap_delete(srv_b);
        }

        std::uint32_t cli_tcb = make_worker(rr_test_client_worker,
                                            with_own ? 0x70030A000000ULL : 0x70030B000000ULL);
        std::uint32_t cli_b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(cli_tcb, cli_b);

        g_rr_reply_res = -1;
        g_rr_cli_ok = false;
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_b, 100000);

        bool notif_ok = false;
        if (with_own) {
            std::uint64_t badge = 0;
            notif_ok = (oz::sys_notification_poll(srv_notif, &badge) == 0 && badge == SR_BADGE);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_b, 50000);
            oz::sys_cap_delete(srv_b);
        } else {
            std::uint32_t b2 = oz::sys_sched_node_create(oz::CAP_RAM);
            ktest_bind_sched_node_notif(b2, srv_notif, SR_BADGE);
            oz::sys_tcb_bind_sched_node(srv_tcb, b2);
            std::uint64_t badge = 0;
            notif_ok = (oz::sys_notification_poll(srv_notif, &badge) == 0 && badge == SR_BADGE);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, b2, 50000);
            oz::sys_cap_delete(b2);
        }

        bool ok = (g_rr_cli_ok && notif_ok && g_rr_reply_res == 0);
        oz::sys_cap_delete(srv_notif);
        oz::sys_cap_delete(srv_tcb);
        oz::sys_cap_delete(cli_tcb);
        oz::sys_cap_delete(cli_b);
        oz::sys_cap_delete(ep_c);
        oz::sys_cap_delete(ep_s);

        TEST_REPORT("KTEST",
                    with_own ? "Standalone Syscall::Reply notifies own_sched"
                             : "Standalone Syscall::Reply resumes via BindSchedNode (own_sched == null)",
                    ok);
    }

    // 4. Empty VSpace Switch faults -> BlockedOnFault, Configure preserves BlockedOnFault, ResumeFault fires Unready->Ready
    {
        std::uint32_t u_tcb = oz::sys_tcb_create(oz::CAP_RAM);
        std::uint32_t u_sched = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t u_notif = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t u_fnotif = oz::sys_notification_create(oz::CAP_RAM);
        static constexpr std::uint64_t U_BADGE = 0xAAA1;
        static constexpr std::uint64_t U_FBADGE = 0xFA01;
        ktest_bind_sched_node_notif(u_sched, u_notif, U_BADGE);
        ktest_bind_tcb_fault_notif(u_tcb, u_fnotif, U_FBADGE);
        oz::sys_tcb_bind_sched_node(u_tcb, u_sched);

        // Fresh TCB starts Runnable -> BindSchedNode immediately fires 1st Ready notification
        std::uint64_t pre_badge = 0;
        bool pre_notified = (oz::sys_notification_poll(u_notif, &pre_badge) == 0 && pre_badge == U_BADGE);

        // Switch onto empty VSpace -> instruction-fetch #PF -> BlockedOnFault + fault_notif
        SchedResult pre_sw = ktest_switch(oz::CAP_ROOT_SCHED_NODE, u_sched, 50000);
        std::uint64_t f_badge = 0;
        bool faulted_blocked = (pre_sw.reason == SchedReason::BLOCKED &&
                                oz::sys_notification_poll(u_fnotif, &f_badge) == 0 && f_badge == U_FBADGE);

        // Configure (SetCSpace/SetVSpace/SetContext) keeps BlockedOnFault without firing Ready
        std::uint32_t u_stk = oz::sys_frame_alloc(oz::CAP_RAM, 4);
        oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, u_stk, 0x70030C000000ULL, 0x03, 16384);
        g_sm_spin_stop = true;
        int cfg_res = ktest_tcb_configure(u_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                                          reinterpret_cast<std::uint64_t>(sm_spin_timeout_worker), 0x70030C000000ULL + 16384);
        std::uint64_t mid_badge = 0;
        bool cfg_silent = (cfg_res == 0 &&
                           oz::sys_notification_poll(u_notif, &mid_badge) == oz::SYS_ERR_WOULDBLOCK);

        // Explicit ResumeFault transitions BlockedOnFault -> Runnable and fires 2nd Ready notification
        int rf_res = oz::sys_tcb_resume_fault(u_tcb);
        std::uint64_t post_badge = 0;
        bool post_notified = (rf_res == 0 &&
                              oz::sys_notification_poll(u_notif, &post_badge) == 0 && post_badge == U_BADGE);
        SchedResult post_sw = ktest_switch(oz::CAP_ROOT_SCHED_NODE, u_sched, 50000);
        bool post_ran = (post_sw.reason == SchedReason::ORPHANED);

        oz::sys_cap_delete(u_fnotif);
        oz::sys_cap_delete(u_notif);
        oz::sys_cap_delete(u_tcb);
        oz::sys_cap_delete(u_sched);
        TEST_REPORT("KTEST", "Empty VSpace Switch faults -> Configure preserves BlockedOnFault -> ResumeFault fires Ready",
                    pre_notified && faulted_blocked && cfg_silent && post_notified && post_ran);
    }

    // 5. Blocked thread BindSchedNode preserves Blocked state (no state overwrite)
    {
        g_sm_notif = oz::sys_notification_create(oz::CAP_RAM);
        g_sm_woke = false;
        std::uint32_t b_tcb = make_worker(sm_notif_wait_worker, 0x70030D000000ULL);
        std::uint32_t b_sched1 = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b_sched2 = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t w_notif = oz::sys_notification_create(oz::CAP_RAM);
        static constexpr std::uint64_t B_BADGE = 0xBBB2;
        ktest_bind_sched_node_notif(b_sched2, w_notif, B_BADGE);

        oz::sys_tcb_bind_sched_node(b_tcb, b_sched1);
        SchedResult r1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_sched1, 50000);
        bool blocked1 = (r1.reason == SchedReason::BLOCKED && !g_sm_woke);

        oz::sys_tcb_bind_sched_node(b_tcb, b_sched2);
        std::uint64_t poll1 = 0;
        bool no_spurious = (oz::sys_notification_poll(w_notif, &poll1) == oz::SYS_ERR_WOULDBLOCK);
        SchedResult r2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_sched2, 50000);
        bool still_blocked = (r2.reason == SchedReason::BLOCKED && !g_sm_woke);

        ktest_notif_signal(g_sm_notif, 1);
        std::uint64_t poll2 = 0;
        bool woke_notif = (oz::sys_notification_poll(w_notif, &poll2) == 0 && poll2 == B_BADGE);
        SchedResult r3 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_sched2, 50000);
        bool finished = (g_sm_woke && (r3.reason == SchedReason::ORPHANED));

        oz::sys_cap_delete(g_sm_notif);
        g_sm_notif = 0;
        oz::sys_cap_delete(w_notif);
        oz::sys_cap_delete(b_tcb);
        oz::sys_cap_delete(b_sched1);
        oz::sys_cap_delete(b_sched2);

        TEST_REPORT("KTEST", "Blocked thread BindSchedNode preserves Blocked & wakes on Signal",
                    blocked1 && no_spurious && still_blocked && woke_notif && finished);
    }

    // 6. Spurious notification suppression (Timeout & ReplyRecv BlockedOnRecv)
    {
        g_sm_spin_stop = false;
        std::uint32_t sp_tcb = make_worker(sm_spin_timeout_worker, 0x70030E000000ULL);
        std::uint32_t sp_sched = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t sp_notif = oz::sys_notification_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(sp_tcb, sp_sched);
        ktest_bind_sched_node_notif(sp_sched, sp_notif, 0xCCC3);

        std::uint64_t dummy = 0;
        oz::sys_notification_poll(sp_notif, &dummy); // clear initial sync

        SchedResult tres = ktest_switch(oz::CAP_ROOT_SCHED_NODE, sp_sched, 2000);
        bool timeout_ok = (tres.reason == SchedReason::TIMEOUT);
        bool no_timeout_notif = (oz::sys_notification_poll(sp_notif, &dummy) == oz::SYS_ERR_WOULDBLOCK);

        g_sm_spin_stop = true;
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, sp_sched, 50000);
        oz::sys_cap_delete(sp_notif);
        oz::sys_cap_delete(sp_tcb);
        oz::sys_cap_delete(sp_sched);

        // Also test ReplyRecv -> BlockedOnRecv spurious suppression
        std::uint32_t ep_c = 0, ep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
        g_rr_ep_c = ep_c;
        g_rr_ep_s = ep_s;

        std::uint32_t srv_tcb = make_worker(rr_standalone_reply_server_worker, 0x70030F000000ULL);
        std::uint32_t srv_b = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t srv_notif = oz::sys_notification_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(srv_tcb, srv_b);
        ktest_bind_sched_node_notif(srv_b, srv_notif, 0xDDD4);
        oz::sys_notification_poll(srv_notif, &dummy);

        SchedResult sres = ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_b, 50000); // enters BlockedOnRecv
        bool srv_blocked = (sres.reason == SchedReason::BLOCKED);
        bool no_recv_notif = (oz::sys_notification_poll(srv_notif, &dummy) == oz::SYS_ERR_WOULDBLOCK);

        oz::sys_cap_delete(ep_c);
        oz::sys_cap_delete(ep_s);
        oz::sys_cap_delete(srv_notif);
        oz::sys_cap_delete(srv_tcb);
        oz::sys_cap_delete(srv_b);

        TEST_REPORT("KTEST", "Spurious notification suppressed on Timeout & BlockedOnRecv",
                    timeout_ok && no_timeout_notif && srv_blocked && no_recv_notif);
    }

    // 7. Frozen subchain direct Switch rejected with SYS_ERR_DEADLK
    {
        std::uint32_t w_tcb = make_worker(sm_h_worker_thread, 0x700310000000ULL);
        g_sm_h_worker_sched = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(w_tcb, g_sm_h_worker_sched);

        std::uint32_t sub_tcb = make_worker(sm_h_subsched_thread, 0x700311000000ULL);
        std::uint32_t sub_sched = oz::sys_sched_node_create(oz::CAP_RAM);
        g_sm_h_sub_sched = sub_sched;
        oz::sys_tcb_bind_sched_node(sub_tcb, sub_sched);

        g_sm_h_worker_started = false;
        g_sm_h_timeout_occurred = false;
        g_sm_h_worker_resumed = false;
        g_sm_h_subsched_finished = false;

        SchedResult ures = ktest_switch(oz::CAP_ROOT_SCHED_NODE, sub_sched, 5000);
        SchedResult direct_child = ktest_switch(oz::CAP_ROOT_SCHED_NODE, g_sm_h_worker_sched, 50000);
        bool deadlk_rejected = (ures.reason == SchedReason::TIMEOUT &&
                                static_cast<std::int64_t>(direct_child.reason) == oz::SYS_ERR_DEADLK);

        g_sm_h_timeout_occurred = true;
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, sub_sched, 50000);

        oz::sys_cap_delete(w_tcb);
        oz::sys_cap_delete(g_sm_h_worker_sched);
        oz::sys_cap_delete(sub_tcb);
        oz::sys_cap_delete(sub_sched);

        TEST_REPORT("KTEST", "Frozen subchain direct Switch rejected with SYS_ERR_DEADLK", deadlk_rejected);
    }

    // 8. #PF cancel falls through to BlockedOnFault + FaultNotif (no infinite #PF loop)
    {
        std::uint32_t pf_c = 0, pf_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &pf_c, &pf_s);
        std::uint32_t pf_tcb = make_worker(sm_pf_crash_worker, 0x700312000000ULL);
        std::uint32_t pf_sched = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t pf_fn = oz::sys_notification_create(oz::CAP_RAM);
        oz::sys_tcb_set_fault_endpoint(pf_tcb, pf_c);
        ktest_bind_tcb_fault_notif(pf_tcb, pf_fn, 0xF002ULL);
        oz::sys_tcb_bind_sched_node(pf_tcb, pf_sched);

        SchedResult r1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, pf_sched, 50000);
        std::uint64_t b_pre = 0;
        bool blocked_on_pf = (r1.reason == SchedReason::BLOCKED &&
                              oz::sys_notification_poll(pf_fn, &b_pre) == oz::SYS_ERR_WOULDBLOCK);

        int cancel_res = oz::sys_tcb_cancel_ipc(pf_tcb);
        std::uint64_t b_post = 0;
        bool notif_on_cancel = (oz::sys_notification_poll(pf_fn, &b_post) == 0 && b_post == 0xF002ULL);
        int cancel2_res = oz::sys_tcb_cancel_ipc(pf_tcb);
        SchedResult r2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, pf_sched, 50000);
        std::uint64_t b_resw = 0;
        bool fault_exit = (cancel_res == 0 && notif_on_cancel &&
                           cancel2_res == oz::SYS_ERR_INVALID_STATE &&
                           r2.reason == SchedReason::BLOCKED &&
                           oz::sys_notification_poll(pf_fn, &b_resw) == oz::SYS_ERR_WOULDBLOCK);

        oz::sys_cap_delete(pf_fn);
        oz::sys_cap_delete(pf_c);
        oz::sys_cap_delete(pf_s);
        oz::sys_cap_delete(pf_tcb);
        oz::sys_cap_delete(pf_sched);

        TEST_REPORT("KTEST", "Cancelled #PF Fault IPC falls through to BlockedOnFault",
                    blocked_on_pf && fault_exit);
    }

    // 9. Notification-only IRQ wakes waiting thread via Notification::Wait + Doorbell
    {
        std::uint32_t irq_cap = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x46);
        std::uint32_t ev_notif = oz::sys_notification_create(oz::CAP_RAM);
        ktest_bind_irq_notif(irq_cap, ev_notif, 0x4600ULL);
        oz::sys_irq_configure_budget(irq_cap, 50000, 0);
        g_sm_irq_notif = ev_notif;
        g_sm_irq_cap = irq_cap;
        g_sm_irq_wait_res = -1;
        g_sm_irq_wait_lo = 0;

        std::uint32_t iw_tcb = make_worker(sm_irq_wait_worker, 0x700313000000ULL);
        std::uint32_t iw_sched = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t iw_notif = oz::sys_notification_create(oz::CAP_RAM);
        static constexpr std::uint64_t IW_BADGE = 0xEEE5;
        ktest_bind_sched_node_notif(iw_sched, iw_notif, IW_BADGE);
        oz::sys_tcb_bind_sched_node(iw_tcb, iw_sched);

        std::uint64_t dummy = 0;
        oz::sys_notification_poll(iw_notif, &dummy);

        SchedResult r1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, iw_sched, 50000);
        bool blocked_irq = (r1.reason == SchedReason::BLOCKED);

        oz::sys_irq_trigger(irq_cap);
        std::uint64_t badge = 0;
        bool woke_on_irq = (oz::sys_notification_poll(iw_notif, &badge) == 0 && badge == IW_BADGE);
        SchedResult r2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, iw_sched, 50000);
        bool exited_clean = (r2.reason == SchedReason::ORPHANED && g_sm_irq_wait_res == 0 && g_sm_irq_wait_lo == 0x4600ULL);

        oz::sys_cap_delete(iw_notif);
        oz::sys_cap_delete(iw_tcb);
        oz::sys_cap_delete(iw_sched);
        oz::sys_cap_delete(ev_notif);
        oz::sys_cap_delete(irq_cap);

        TEST_REPORT("KTEST", "Notification-only IRQ wakes waiter & fires Doorbell",
                    blocked_irq && woke_on_irq && exited_clean);
    }

    // 10. VSpace destruction causes target TCB to #PF -> BlockedOnFault
    {
        std::uint32_t child_vs = oz::sys_vspace_create(oz::CAP_RAM);
        std::uint32_t v_tcb = oz::sys_tcb_create(oz::CAP_RAM);
        std::uint32_t v_sched = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t v_fnotif = oz::sys_notification_create(oz::CAP_RAM);

        std::uint32_t code_fr = oz::sys_frame_alloc(oz::CAP_RAM, 1);
        constexpr std::uint64_t TMP_VA = 0x700318000000ULL;
        oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, code_fr, TMP_VA, 0x03, 4096);
        volatile std::uint8_t* code_p = reinterpret_cast<volatile std::uint8_t*>(TMP_VA);
        code_p[0] = 0xEB; // jmp short -2
        code_p[1] = 0xFE;
        oz::sys_vspace_unmap(oz::CAP_SELF_VSPACE, TMP_VA);
        std::uint32_t code_ro = oz::sys_cap_mint(code_fr, oz::CapRights::ALL.raw());
        oz::sys_vspace_map_with_pagetables(child_vs, oz::CAP_RAM, code_ro, 0x00400000ULL, 0x02, 4096);
        std::uint32_t v_stk = oz::sys_frame_alloc(oz::CAP_RAM, 1);
        oz::sys_vspace_map_with_pagetables(child_vs, oz::CAP_RAM, v_stk, 0x700319000000ULL, 0x03, 4096);

        ktest_tcb_configure(v_tcb, oz::CAP_SELF_CSPACE, child_vs, 0x00400000ULL, 0x700319001000ULL);
        ktest_bind_tcb_fault_notif(v_tcb, v_fnotif, 0xFA02ULL);
        oz::sys_tcb_bind_sched_node(v_tcb, v_sched);

        // Before destroying child_vs -> runs cleanly until TIMEOUT (no fault)
        SchedResult pre_sw = ktest_switch(oz::CAP_ROOT_SCHED_NODE, v_sched, 2000);
        std::uint64_t pre_fb = 0;
        bool ran_ok = (pre_sw.reason == SchedReason::TIMEOUT &&
                       oz::sys_notification_poll(v_fnotif, &pre_fb) == oz::SYS_ERR_WOULDBLOCK);

        // Evict child_vs -> next Switch executes on empty VSpace -> #PF -> BlockedOnFault
        oz::sys_cap_revoke(child_vs);
        oz::sys_cap_delete(child_vs);
        SchedResult sw = ktest_switch(oz::CAP_ROOT_SCHED_NODE, v_sched, 50000);
        std::uint64_t post_fb = 0;
        bool faulted_ok = (sw.reason == SchedReason::BLOCKED &&
                           oz::sys_notification_poll(v_fnotif, &post_fb) == 0 && post_fb == 0xFA02ULL);

        oz::sys_cap_delete(v_fnotif);
        oz::sys_cap_delete(v_tcb);
        oz::sys_cap_delete(v_sched);
        oz::sys_cap_delete(code_ro);
        oz::sys_cap_revoke(code_fr);
        oz::sys_cap_delete(code_fr);
        oz::sys_cap_delete(v_stk);
        TEST_REPORT("KTEST", "VSpace destruction transitions target TCB to BlockedOnFault on Switch",
                    ran_ok && faulted_ok);
    }

    // 11. Eliminated TCBOp::Exit (15) & TCBOp::BindExitNotif (5) return SYS_ERR_INVALID
    {
        std::int64_t r_exit = oz::sys_invoke(oz::CAP_SELF_TCB, 15ULL, 0);
        std::int64_t r_bind = oz::sys_invoke(oz::CAP_SELF_TCB, 5ULL, 0, 0);
        TEST_REPORT("KTEST", "Eliminated TCBOp::Exit & BindExitNotif return SYS_ERR_INVALID",
                    r_exit == oz::SYS_ERR_INVALID && r_bind == oz::SYS_ERR_INVALID);
    }

    // 12. sys_exit(0) & sys_exit(42) signal CAP_EXIT_NOTIF and return SchedReason::ORPHANED via BindSchedNode(0)
    {
        bool exit0_ok = false;
        bool exit42_ok = false;
        for (int pass = 0; pass < 2; ++pass) {
            int expected_status = (pass == 0) ? 0 : 42;
            g_sm_exit_status = expected_status;
            std::uint32_t exit_notif = oz::sys_notification_create(oz::CAP_RAM);
            std::uint32_t ex_cs = oz::sys_cspace_create(oz::CAP_RAM);
            std::uint64_t stack_va = (pass == 0) ? 0x700314000000ULL : 0x700315000000ULL;
            std::uint32_t ex_tcb = oz::sys_tcb_create(oz::CAP_RAM);
            std::uint32_t ex_stk = oz::sys_frame_alloc(oz::CAP_RAM, 4);
            oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, ex_stk, stack_va, 0x03, 16384);

            oz::sys_cspace_cap_insert(ex_cs, oz::CAP_SELF_TCB, ex_tcb, static_cast<std::uint32_t>(oz::CapRights::ALL));
            oz::sys_notification_create_sender_in(
                exit_notif, ex_cs, oz::CAP_EXIT_NOTIF,
                oz::CapRights::for_send_notification(oz::SlotRights::NONE, oz::CommRights::NONE).raw());

            ktest_tcb_configure(ex_tcb, ex_cs, oz::CAP_SELF_VSPACE,
                                  reinterpret_cast<std::uint64_t>(sm_sys_exit_worker), stack_va + 16384);
            std::uint32_t ex_sched = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(ex_tcb, ex_sched);

            SchedResult ex_res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, ex_sched, 50000);
            std::uint64_t exit_badge = 0;
            int poll_res = oz::sys_notification_poll(exit_notif, &exit_badge);

            bool ok = (ex_res.reason == SchedReason::ORPHANED) &&
                      (poll_res == 0) &&
                      (exit_badge == (oz::EXIT_NOTIF_EXITED_BIT | static_cast<std::uint64_t>(static_cast<std::uint32_t>(expected_status))));
            if (pass == 0) exit0_ok = ok;
            else exit42_ok = ok;

            oz::sys_cap_delete(ex_tcb);
            oz::sys_cap_delete(ex_sched);
            oz::sys_cap_delete(ex_cs);
            oz::sys_cap_delete(exit_notif);
        }
        TEST_REPORT("KTEST", "sys_exit(0/42) signals CAP_EXIT_NOTIF and parks via BindSchedNode(0)",
                    exit0_ok && exit42_ok);
    }
}

REGISTER_TEST_SUITE("ipc/state_machine_and_replyrecv", run_state_machine_and_replyrecv_tests);


// -----------------------------------------------------------------------------
// IPC Call Chain (CallNode) & Orthogonal CancelIPC/BindSchedNode Tests
// -----------------------------------------------------------------------------
static std::uint32_t g_cc_ep1_send = 0;
static std::uint32_t g_cc_ep1_recv = 0;
static std::uint32_t g_cc_ep2_send = 0;
static std::uint32_t g_cc_ep2_recv = 0;
static std::uint32_t g_cc_notif = 0;
static std::uint32_t g_cc_s1_tcb = 0;
static std::uint32_t g_cc_c_tcb = 0;
static std::uint32_t g_cc_c_ram = 0;
static std::uint32_t g_cc_shared_sched = 0;

static volatile bool g_cc_c_ok = false;
static volatile int g_cc_c_call_ret = 0;
static volatile bool g_cc_s1_ok = false;
static volatile int g_cc_s1_call_ret = 0;
static volatile bool g_cc_s2_ok = false;
static volatile int g_cc_s2_reply_ret = 0;
static volatile int g_cc_cancel_ret = -1;
static volatile bool g_cc_s1_saw_cancel_before_s2_resumed = false;

static void cc_roundtrip_s2() {
    oz::IPCMessage req{}, rep{};
    if (oz::sys_reply_and_recv(g_cc_ep2_recv, nullptr, &req) == 0) {
        rep.data[0] = req.data[0] + 200;
        oz::sys_reply_and_recv(g_cc_ep2_recv, &rep, nullptr, oz::IPC_FLAG_NONBLOCK);
    }
    worker_exit();
}

static void cc_roundtrip_s1() {
    oz::IPCMessage req{}, creq{}, crep{}, rep{};
    if (oz::sys_reply_and_recv(g_cc_ep1_recv, nullptr, &req) == 0) {
        creq.data[0] = req.data[0] + 10;
        if (oz::sys_call(g_cc_ep2_send, &creq, &crep)) {
            rep.data[0] = crep.data[0] + 1;
            oz::sys_reply_and_recv(g_cc_ep1_recv, &rep, nullptr, oz::IPC_FLAG_NONBLOCK);
        }
    }
    worker_exit();
}

static void cc_roundtrip_c() {
    oz::IPCMessage req{}, rep{};
    req.data[0] = 5;
    if (oz::sys_call(g_cc_ep1_send, &req, &rep) && rep.data[0] == 216) {
        g_cc_c_ok = true;
    }
    worker_exit();
}

static void cc_wait_notif_s2() {
    oz::IPCMessage req{}, rep{};
    if (oz::sys_reply_and_recv(g_cc_ep2_recv, nullptr, &req) == 0) {
        std::uint64_t b = 0;
        oz::sys_notification_wait(g_cc_notif, &b);
        g_cc_s2_ok = true;
        rep.data[0] = 0xAA;
        g_cc_s2_reply_ret = oz::sys_reply(&rep);
    }
    worker_exit();
}

static void cc_call_s2_then_reply_c() {
    oz::IPCMessage req{}, creq{}, crep{}, rep{};
    if (oz::sys_reply_and_recv(g_cc_ep1_recv, nullptr, &req) == 0) {
        creq.data[0] = 42;
        int ret = oz::sys_call_ext(g_cc_ep2_send, &creq, &crep);
        g_cc_s1_call_ret = ret;
        rep.data[0] = (ret == 0) ? crep.data[0] : 0x5555;
        g_cc_s1_ok = true;
        oz::sys_reply(&rep);
    }
    worker_exit();
}

static void cc_c_expect_val_or_fail() {
    oz::IPCMessage req{}, rep{};
    req.data[0] = 1;
    int ret = oz::sys_call_ext(g_cc_ep1_send, &req, &rep);
    g_cc_c_call_ret = (ret == 0) ? static_cast<int>(rep.data[0]) : ret;
    worker_exit();
}

static void cc_self_cancel_s2() {
    oz::IPCMessage req{}, rep{};
    if (oz::sys_reply_and_recv(g_cc_ep2_recv, nullptr, &req) == 0) {
        g_cc_cancel_ret = oz::sys_tcb_cancel_ipc(g_cc_s1_tcb);
        g_cc_s2_ok = true;
        rep.data[0] = 99;
        g_cc_s2_reply_ret = oz::sys_reply(&rep);
    }
    worker_exit();
}

static void cc_self_cancel_s1() {
    oz::IPCMessage req{}, creq{}, crep{}, rep{};
    if (oz::sys_reply_and_recv(g_cc_ep1_recv, nullptr, &req) == 0) {
        creq.data[0] = 7;
        int ret = oz::sys_call_ext(g_cc_ep2_send, &creq, &crep);
        g_cc_s1_saw_cancel_before_s2_resumed = !g_cc_s2_ok;
        g_cc_s1_call_ret = ret;
        rep.data[0] = 0x77;
        oz::sys_reply(&rep);
    }
    worker_exit();
}

static void cc_rebind_helper_h() {
    oz::sys_tcb_bind_sched_node(g_cc_s1_tcb, g_cc_shared_sched);
    worker_exit();
}

static void cc_kill_root_s2() {
    oz::IPCMessage req{}, rep{};
    if (oz::sys_reply_and_recv(g_cc_ep2_recv, nullptr, &req) == 0) {
        g_cc_s1_ok = true;
        int ret = (g_cc_c_ram != 0) ? oz::sys_ram_reset(g_cc_c_ram) : oz::sys_cap_delete(g_cc_c_tcb);
        if (ret == 0) {
            g_cc_s2_ok = true;
        }
        rep.data[0] = 200;
        oz::sys_reply(&rep);
    }
    worker_exit();
}

void run_ipc_call_chain_tests() {
    oz::sys_debug_print("\n\r--- 20. IPC Call Chain (CallNode) Regression Tests ---\n\r");

    // 1. 3-hop nested Call (C -> S1 -> S2 -> Reply -> Reply)
    {
        oz::sys_endpoint_create(oz::CAP_RAM, &g_cc_ep1_send, &g_cc_ep1_recv);
        oz::sys_endpoint_create(oz::CAP_RAM, &g_cc_ep2_send, &g_cc_ep2_recv);
        g_cc_c_ok = false;

        std::uint32_t s2_tcb = ktest_make_worker(cc_roundtrip_s2, 0x700430000000ULL);
        std::uint32_t s1_tcb = ktest_make_worker(cc_roundtrip_s1, 0x700431000000ULL);
        std::uint32_t c_tcb  = ktest_make_worker(cc_roundtrip_c,  0x700432000000ULL);

        std::uint32_t b_s2 = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b_s1 = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b_c  = oz::sys_sched_node_create(oz::CAP_RAM);

        oz::sys_tcb_bind_sched_node(s2_tcb, b_s2);
        oz::sys_tcb_bind_sched_node(s1_tcb, b_s1);
        oz::sys_tcb_bind_sched_node(c_tcb, b_c);

        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_s2, 50000);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_s1, 50000);
        SchedResult r = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_c, 100000);

        TEST_REPORT("KTEST", "3-hop Call chain C -> S1 -> S2 roundtrip",
                    g_cc_c_ok && r.reason == SchedReason::ORPHANED);

        oz::sys_cap_delete(s2_tcb);
        oz::sys_cap_delete(s1_tcb);
        oz::sys_cap_delete(c_tcb);
        oz::sys_cap_delete(b_s2);
        oz::sys_cap_delete(b_s1);
        oz::sys_cap_delete(b_c);
        oz::sys_cap_delete(g_cc_ep1_send);
        oz::sys_cap_delete(g_cc_ep1_recv);
        oz::sys_cap_delete(g_cc_ep2_send);
        oz::sys_cap_delete(g_cc_ep2_recv);
    }

    // 2a. C -> S1 -> S2 (S2 blocks on notif), external CancelIPC(S1) resumes S1 on B_C and detaches S2
    {
        oz::sys_endpoint_create(oz::CAP_RAM, &g_cc_ep1_send, &g_cc_ep1_recv);
        oz::sys_endpoint_create(oz::CAP_RAM, &g_cc_ep2_send, &g_cc_ep2_recv);
        g_cc_notif = oz::sys_notification_create(oz::CAP_RAM);
        g_cc_s1_ok = false;
        g_cc_s1_call_ret = 0;
        g_cc_c_call_ret = 0;
        g_cc_s2_ok = false;
        g_cc_s2_reply_ret = 0;

        std::uint32_t s2_tcb = ktest_make_worker(cc_wait_notif_s2, 0x700433000000ULL);
        std::uint32_t s1_tcb = ktest_make_worker(cc_call_s2_then_reply_c, 0x700434000000ULL);
        std::uint32_t c_tcb  = ktest_make_worker(cc_c_expect_val_or_fail, 0x700435000000ULL);

        std::uint32_t b_s2 = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b_s1 = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b_c  = oz::sys_sched_node_create(oz::CAP_RAM);

        oz::sys_tcb_bind_sched_node(s2_tcb, b_s2);
        oz::sys_tcb_bind_sched_node(s1_tcb, b_s1);
        oz::sys_tcb_bind_sched_node(c_tcb, b_c);

        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_s2, 50000);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_s1, 50000);
        SchedResult r1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_c, 100000); // stops when S2 waits on notif

        int cret = oz::sys_tcb_cancel_ipc(s1_tcb);
        SchedResult r2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_c, 100000); // resumes S1 -> replies 0x5555 to C

        ktest_notif_signal(g_cc_notif, 1);
        SchedResult r3 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_s2, 50000); // S2 continues on own b_s2

        bool ok = (r1.reason == SchedReason::BLOCKED &&
                   cret == 0 &&
                   g_cc_s1_ok && g_cc_s1_call_ret == oz::SYS_ERR_CANCELLED &&
                   g_cc_c_call_ret == 0x5555 &&
                   r2.reason == SchedReason::ORPHANED &&
                   g_cc_s2_ok && g_cc_s2_reply_ret == oz::SYS_ERR_INVALID &&
                   r3.reason == SchedReason::ORPHANED);
        TEST_REPORT("KTEST", "Call chain external CancelIPC(S1) cuts chain & detaches S2", ok);

        oz::sys_cap_delete(s2_tcb);
        oz::sys_cap_delete(s1_tcb);
        oz::sys_cap_delete(c_tcb);
        oz::sys_cap_delete(b_s2);
        oz::sys_cap_delete(b_s1);
        oz::sys_cap_delete(b_c);
        oz::sys_cap_delete(g_cc_notif);
        oz::sys_cap_delete(g_cc_ep1_send);
        oz::sys_cap_delete(g_cc_ep1_recv);
        oz::sys_cap_delete(g_cc_ep2_send);
        oz::sys_cap_delete(g_cc_ep2_recv);
    }

    // 2b. S2 itself calls CancelIPC(S1) -> hands running B_C directly back to S1
    {
        oz::sys_endpoint_create(oz::CAP_RAM, &g_cc_ep1_send, &g_cc_ep1_recv);
        oz::sys_endpoint_create(oz::CAP_RAM, &g_cc_ep2_send, &g_cc_ep2_recv);
        g_cc_s1_call_ret = 0;
        g_cc_c_call_ret = 0;
        g_cc_s2_ok = false;
        g_cc_cancel_ret = -1;
        g_cc_s1_saw_cancel_before_s2_resumed = false;

        std::uint32_t s2_tcb = ktest_make_worker(cc_self_cancel_s2, 0x700436000000ULL);
        std::uint32_t s1_tcb = ktest_make_worker(cc_self_cancel_s1, 0x700437000000ULL);
        std::uint32_t c_tcb  = ktest_make_worker(cc_c_expect_val_or_fail, 0x700438000000ULL);
        g_cc_s1_tcb = s1_tcb;

        std::uint32_t b_s2 = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b_s1 = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b_c  = oz::sys_sched_node_create(oz::CAP_RAM);

        oz::sys_tcb_bind_sched_node(s2_tcb, b_s2);
        oz::sys_tcb_bind_sched_node(s1_tcb, b_s1);
        oz::sys_tcb_bind_sched_node(c_tcb, b_c);

        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_s2, 50000);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_s1, 50000);
        SchedResult r1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_c, 100000); // S2 calls CancelIPC(S1) -> S1 replies -> C finishes!
        SchedResult r2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_s2, 50000); // S2 finishes after handback

        bool ok = (g_cc_s1_saw_cancel_before_s2_resumed &&
                   g_cc_s1_call_ret == oz::SYS_ERR_CANCELLED &&
                   g_cc_c_call_ret == 0x77 &&
                   r1.reason == SchedReason::ORPHANED &&
                   g_cc_cancel_ret == 0 &&
                   g_cc_s2_ok &&
                   g_cc_s2_reply_ret == oz::SYS_ERR_INVALID &&
                   r2.reason == SchedReason::ORPHANED);
        TEST_REPORT("KTEST", "Call chain leaf S2 calls CancelIPC(S1) direct handback", ok);

        oz::sys_cap_delete(s2_tcb);
        oz::sys_cap_delete(s1_tcb);
        oz::sys_cap_delete(c_tcb);
        oz::sys_cap_delete(b_s2);
        oz::sys_cap_delete(b_s1);
        oz::sys_cap_delete(b_c);
        oz::sys_cap_delete(g_cc_ep1_send);
        oz::sys_cap_delete(g_cc_ep1_recv);
        oz::sys_cap_delete(g_cc_ep2_send);
        oz::sys_cap_delete(g_cc_ep2_recv);
    }

    // 3. Passive server S2 (own_sched == nullptr) promoted root of S2 -> S3:
    //    3a. Normal BindSchedNode(S2, B_new) continues S3 without cancelling S2
    //    3b. Rebind-and-Switch BindSchedNode(S2, B_h) dispatches S3 directly
    //    3c. CancelIPC(S2) cancels S2 and detaches S3
    {
        auto run_promoted_case = [&](int mode) -> bool {
            oz::sys_endpoint_create(oz::CAP_RAM, &g_cc_ep1_send, &g_cc_ep1_recv);
            oz::sys_endpoint_create(oz::CAP_RAM, &g_cc_ep2_send, &g_cc_ep2_recv);
            g_cc_notif = oz::sys_notification_create(oz::CAP_RAM);
            g_cc_s1_ok = false;
            g_cc_s1_call_ret = 0;
            g_cc_s2_ok = false;

            std::uint32_t s3_tcb = ktest_make_worker(cc_wait_notif_s2, 0x700439000000ULL);
            std::uint32_t s2_tcb = ktest_make_worker(cc_call_s2_then_reply_c, 0x70043a000000ULL);
            std::uint32_t c_tcb  = ktest_make_worker(cc_c_expect_val_or_fail, 0x70043b000000ULL);

            std::uint32_t b_init1 = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t b_init2 = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t b_c     = oz::sys_sched_node_create(oz::CAP_RAM);

            oz::sys_tcb_bind_sched_node(s3_tcb, b_init1);
            oz::sys_tcb_bind_sched_node(s2_tcb, b_init2);
            oz::sys_tcb_bind_sched_node(c_tcb, b_c);

            ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_init1, 50000);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_init2, 50000);
            oz::sys_tcb_unbind_sched_node(s3_tcb);
            oz::sys_tcb_unbind_sched_node(s2_tcb);

            // Form C -> S2 -> S3, pause at notif inside S3
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_c, 100000);
            // Cut C <-> S2 so passive S2 -> S3 is promoted root with S2->own_sched == nullptr
            oz::sys_tcb_cancel_ipc(c_tcb);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_c, 50000); // finish C cleanly

            bool ok = false;
            if (mode == 0) {
                std::uint32_t b_new = oz::sys_sched_node_create(oz::CAP_RAM);
                int bres = oz::sys_tcb_bind_sched_node(s2_tcb, b_new);
                ktest_notif_signal(g_cc_notif, 1);
                SchedResult r = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_new, 100000);
                ok = (bres == 0 && g_cc_s2_ok && g_cc_s1_ok && g_cc_s1_call_ret == 0 &&
                      r.reason == SchedReason::ORPHANED);
                oz::sys_cap_delete(b_new);
            } else if (mode == 1) {
                g_cc_s1_tcb = s2_tcb;
                std::uint32_t h_tcb = ktest_make_worker(cc_rebind_helper_h, 0x70043c000000ULL);
                std::uint32_t b_h = oz::sys_sched_node_create(oz::CAP_RAM);
                g_cc_shared_sched = b_h;
                oz::sys_tcb_bind_sched_node(h_tcb, b_h);
                ktest_notif_signal(g_cc_notif, 1);
                SchedResult r = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_h, 100000);
                ok = (g_cc_s2_ok && g_cc_s1_ok && g_cc_s1_call_ret == 0 &&
                      r.reason == SchedReason::ORPHANED);
                oz::sys_cap_delete(h_tcb);
                oz::sys_cap_delete(b_h);
            } else {
                int cret = oz::sys_tcb_cancel_ipc(s2_tcb);
                std::uint32_t b_s2 = oz::sys_sched_node_create(oz::CAP_RAM);
                std::uint32_t b_s3 = oz::sys_sched_node_create(oz::CAP_RAM);
                oz::sys_tcb_bind_sched_node(s2_tcb, b_s2);
                SchedResult r_s2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_s2, 50000);
                oz::sys_tcb_bind_sched_node(s3_tcb, b_s3);
                ktest_notif_signal(g_cc_notif, 1);
                SchedResult r_s3 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_s3, 50000);
                ok = (cret == 0 && g_cc_s1_ok && g_cc_s1_call_ret == oz::SYS_ERR_CANCELLED &&
                      r_s2.reason == SchedReason::ORPHANED && g_cc_s2_ok &&
                      r_s3.reason == SchedReason::ORPHANED);
                oz::sys_cap_delete(b_s2);
                oz::sys_cap_delete(b_s3);
            }

            oz::sys_cap_delete(s3_tcb);
            oz::sys_cap_delete(s2_tcb);
            oz::sys_cap_delete(c_tcb);
            oz::sys_cap_delete(b_init1);
            oz::sys_cap_delete(b_init2);
            oz::sys_cap_delete(b_c);
            oz::sys_cap_delete(g_cc_notif);
            oz::sys_cap_delete(g_cc_ep1_send);
            oz::sys_cap_delete(g_cc_ep1_recv);
            oz::sys_cap_delete(g_cc_ep2_send);
            oz::sys_cap_delete(g_cc_ep2_recv);
            return ok;
        };

        TEST_REPORT("KTEST", "Promoted passive S2->S3: BindSchedNode continues S3 without cancel",
                    run_promoted_case(0));
        TEST_REPORT("KTEST", "Promoted passive S2->S3: Rebind-and-Switch dispatches S3",
                    run_promoted_case(1));
        TEST_REPORT("KTEST", "Promoted passive S2->S3: CancelIPC(S2) unwinds S2 & detaches S3",
                    run_promoted_case(2));
    }

    // 4. C -> S1 -> S2: Destroy middle S1 TCB -> C returns SYS_ERR_CANCELLED, S2 detaches safely
    {
        oz::sys_endpoint_create(oz::CAP_RAM, &g_cc_ep1_send, &g_cc_ep1_recv);
        oz::sys_endpoint_create(oz::CAP_RAM, &g_cc_ep2_send, &g_cc_ep2_recv);
        g_cc_notif = oz::sys_notification_create(oz::CAP_RAM);
        g_cc_c_call_ret = 0;
        g_cc_s2_ok = false;

        std::uint32_t s2_tcb = ktest_make_worker(cc_wait_notif_s2, 0x70043d000000ULL);
        std::uint32_t s1_tcb = ktest_make_worker(cc_call_s2_then_reply_c, 0x70043e000000ULL);
        std::uint32_t c_tcb  = ktest_make_worker(cc_c_expect_val_or_fail, 0x70043f000000ULL);

        std::uint32_t b_s2 = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b_s1 = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b_c  = oz::sys_sched_node_create(oz::CAP_RAM);

        oz::sys_tcb_bind_sched_node(s2_tcb, b_s2);
        oz::sys_tcb_bind_sched_node(s1_tcb, b_s1);
        oz::sys_tcb_bind_sched_node(c_tcb, b_c);

        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_s2, 50000);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_s1, 50000);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_c, 100000);

        oz::sys_cap_revoke(s1_tcb);
        oz::sys_cap_delete(s1_tcb); // destroy middle S1!
        SchedResult r_c = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_c, 50000);

        ktest_notif_signal(g_cc_notif, 1);
        SchedResult r_s2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_s2, 50000);

        bool ok = (g_cc_c_call_ret == oz::SYS_ERR_CANCELLED &&
                   r_c.reason == SchedReason::ORPHANED &&
                   g_cc_s2_ok && r_s2.reason == SchedReason::ORPHANED);
        TEST_REPORT("KTEST", "Destroy middle server S1 returns SYS_ERR_CANCELLED to C & detaches S2", ok);

        oz::sys_cap_delete(s2_tcb);
        oz::sys_cap_delete(c_tcb);
        oz::sys_cap_delete(b_s2);
        oz::sys_cap_delete(b_s1);
        oz::sys_cap_delete(b_c);
        oz::sys_cap_delete(g_cc_notif);
        oz::sys_cap_delete(g_cc_ep1_send);
        oz::sys_cap_delete(g_cc_ep1_recv);
        oz::sys_cap_delete(g_cc_ep2_send);
        oz::sys_cap_delete(g_cc_ep2_recv);
    }

    // 5. C -> S1 -> S2: S2 destroys root C's TCB while S2 is running on B_C -> immediate ORPHANED unwind
    {
        oz::sys_endpoint_create(oz::CAP_RAM, &g_cc_ep1_send, &g_cc_ep1_recv);
        oz::sys_endpoint_create(oz::CAP_RAM, &g_cc_ep2_send, &g_cc_ep2_recv);
        g_cc_s1_ok = false;
        g_cc_s2_ok = false;

        std::uint32_t s2_tcb = ktest_make_worker(cc_kill_root_s2, 0x700440000000ULL);
        std::uint32_t s1_tcb = ktest_make_worker(cc_roundtrip_s1, 0x700441000000ULL);
        std::uint32_t c_ram = oz::sys_ram_slice(oz::CAP_RAM, 4);
        std::uint32_t c_tcb = oz::sys_tcb_create(c_ram);
        std::uint32_t c_stk = oz::sys_frame_alloc(oz::CAP_RAM, 4);
        oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, c_stk, 0x700442000000ULL, 0x03, 16384);
        ktest_tcb_configure(c_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                            reinterpret_cast<std::uint64_t>(cc_roundtrip_c), 0x700442000000ULL + 16384);
        g_cc_c_tcb = c_tcb;
        g_cc_c_ram = c_ram;

        std::uint32_t b_s2 = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b_s1 = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b_c  = oz::sys_sched_node_create(oz::CAP_RAM);

        oz::sys_tcb_bind_sched_node(s2_tcb, b_s2);
        oz::sys_tcb_bind_sched_node(s1_tcb, b_s1);
        oz::sys_tcb_bind_sched_node(c_tcb, b_c);

        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_s2, 50000);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_s1, 50000);
        SchedResult r = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_c, 100000);
        bool preempted_immediately = (r.reason == SchedReason::ORPHANED && g_cc_s1_ok && !g_cc_s2_ok);

        SchedResult r_s2_blocked = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_s2, 50000);
        SchedResult r_s1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_s1, 50000);
        SchedResult r_s2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_s2, 50000);
        bool s2_resumed_cleanly = (r_s2_blocked.reason == SchedReason::BLOCKED &&
                                   g_cc_s2_ok &&
                                   r_s1.reason == SchedReason::ORPHANED &&
                                   r_s2.reason == SchedReason::ORPHANED);

        TEST_REPORT("KTEST", "Destroy root C while S2 running on B_C returns ORPHANED safely",
                    preempted_immediately && s2_resumed_cleanly);

        g_cc_c_ram = 0;
        oz::g_slot_allocator.free(c_tcb);
        oz::sys_cap_delete(c_ram);
        oz::sys_cap_delete(s2_tcb);
        oz::sys_cap_delete(s1_tcb);
        oz::sys_cap_delete(b_s2);
        oz::sys_cap_delete(b_s1);
        oz::sys_cap_delete(b_c);
        oz::sys_cap_delete(g_cc_ep1_send);
        oz::sys_cap_delete(g_cc_ep1_recv);
        oz::sys_cap_delete(g_cc_ep2_send);
        oz::sys_cap_delete(g_cc_ep2_recv);
    }
}

REGISTER_TEST_SUITE("ipc/ipc_call_chain", run_ipc_call_chain_tests);


// =============================================================================
// 23. IPC 64-bit CPTR 9-Register ABI & ReplyRecv 2-Phase Error Contract Tests
// =============================================================================
static volatile std::uint32_t g_abi_ep_srv = 0;
static volatile std::uint32_t g_abi_ep_cli = 0;
static volatile std::uint64_t g_abi_srv_recv_cptr = 0;
static volatile bool g_abi_6word_ok = false;
static volatile bool g_abi_cap64_ok = false;
static volatile bool g_abi_cap64_r12_zero = false;
static volatile bool g_abi_reply_r12_preserved = false;
static volatile std::int64_t g_abi_p2_cancel_err = 0;

static void abi_6word_echo_worker() {
    auto req = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv), g_abi_ep_srv);
    if (req.code == 0 &&
        req.rsi == 0x1111ULL && req.rdx == 0x2222ULL && req.r10 == 0x3333ULL &&
        req.r8  == 0x4444ULL && req.r9  == 0x5555ULL && req.r12 == 0x6666ULL) {
        g_abi_6word_ok = true;
    }
    // Reply with 6 words AND test that standalone Reply preserves caller r12 if we check raw IpcRegs
    oz::IpcRegs rep{};
    rep.rax = oz::pack_ipc_ctrl(oz::Syscall::Reply, true /* ignored NONBLOCK */);
    rep.rsi = 0xAAAAULL;
    rep.rdx = 0xBBBBULL;
    rep.r10 = 0xCCCCULL;
    rep.r8  = 0xDDDDULL;
    rep.r9  = 0xEEEEULL;
    rep.r12 = 0xFFFFULL;
    oz::sys_raw_ipc(&rep);
    g_abi_reply_r12_preserved = (rep.rax == 0 && rep.r12 == 0xFFFFULL);
    worker_exit();
}

static void abi_cap64_receiver_worker() {
    auto req = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv), g_abi_ep_srv,
                                  0, 0, 0, 0, 0, 0, g_abi_srv_recv_cptr);
    if (req.code == 0 && req.has_cap &&
        req.rsi == 0x101ULL && req.rdx == 0x202ULL && req.r10 == 0x303ULL &&
        req.r8  == 0x404ULL && req.r9  == 0x505ULL) {
        g_abi_cap64_ok = true;
    }
    // Sender used CapMode != NONE -> receiver r12 MUST be cleared to 0 (no CPTR leak!)
    g_abi_cap64_r12_zero = (req.r12 == 0);

    // ReplyRecv while no client waiting? First do standalone Reply with sentinel r12 to finish client Call
    oz::IpcRegs rep{};
    rep.rax = oz::pack_ipc_ctrl(oz::Syscall::Reply);
    rep.rsi = 0x7777ULL;
    rep.r12 = 0x123456789ABCDEF0ULL; // Not returned to client since client just checks r12=0x1234...; Wait: NONE sends data[5]!
    rep.r13 = 0;
    oz::sys_raw_ipc(&rep);
    if (rep.r12 != 0x123456789ABCDEF0ULL) {
        g_abi_reply_r12_preserved = false;
    }
    worker_exit();
}

static void abi_phase2_client_worker() {
    oz::IPCMessage req{}, rep{};
    req.data[0] = 0x4242ULL;
    oz::sys_call(g_abi_ep_cli, &req, &rep);
    worker_exit();
}

static void abi_phase2_async_cancel_server_worker() {
    oz::IPCMessage req{};
    if (oz::sys_reply_and_recv(g_abi_ep_srv, nullptr, &req, 0) != 0) {
        worker_exit();
    }
    oz::IPCMessage ok_rep{};
    ok_rep.data[0] = 0x9999ULL;
    // Completes Phase 1 Reply to client, then blocks on Recv with ipc_reply_completed == true
    g_abi_p2_cancel_err = oz::sys_reply_and_recv(g_abi_ep_srv, &ok_rep, &req, 0);
    worker_exit();
}

static void run_ipc_64bit_cptr_abi_tests() {
    oz::sys_debug_print("\n\r--- 23. IPC 64-bit CPTR 9-Register ABI Tests (Milestone 8) ---\n\r");

    // 1. 6-word (48B) payload transfer when CapMode == NONE (Call & Reply)
    {
        std::uint32_t ep_c = 0, ep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
        g_abi_ep_srv = ep_s;
        g_abi_6word_ok = false;
        g_abi_reply_r12_preserved = false;

        std::uint32_t srv_tcb = ktest_make_worker(abi_6word_echo_worker, 0x700500000000ULL);
        std::uint32_t srv_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(srv_tcb, srv_bat);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);

        auto rep = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Call), ep_c,
                                      0x1111ULL, 0x2222ULL, 0x3333ULL, 0x4444ULL, 0x5555ULL, 0x6666ULL, 0);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);

        bool rep_6word_ok = (rep.code == 0 &&
                             rep.rsi == 0xAAAAULL && rep.rdx == 0xBBBBULL && rep.r10 == 0xCCCCULL &&
                             rep.r8  == 0xDDDDULL && rep.r9  == 0xEEEEULL && rep.r12 == 0xFFFFULL);

        oz::sys_cap_delete(srv_bat);
        oz::sys_cap_delete(srv_tcb);
        oz::sys_cap_delete(ep_c);
        oz::sys_cap_delete(ep_s);

        TEST_REPORT("KTEST", "9-Register ABI: 6-word (48B) Call & Reply payload transfer (r12 preserved on Reply)",
                    g_abi_6word_ok && rep_6word_ok && g_abi_reply_r12_preserved);
    }

    // 2. 64-bit multi-level Guarded CPTR (>30 bits) transfer + 5-word payload + r12=0 anti-leak
    {
        std::uint32_t ep_c = 0, ep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
        std::uint32_t cn1 = oz::sys_cnode_create(oz::CAP_RAM, 4);
        std::uint32_t cn2 = oz::sys_cnode_create(oz::CAP_RAM, 4);
        std::uint32_t cn3 = oz::sys_cnode_create(oz::CAP_RAM, 4);
        std::uint32_t test_notif = oz::sys_notification_create(oz::CAP_RAM);

        // Relocate cn2 -> cn1[3], cn3 -> cn2[5], notif -> cn3[9] BEFORE applying guards
        std::uint64_t p_cn2 = oz::compose_cptr(cn1, 3, 4);
        std::uint64_t p_cn3 = oz::compose_cptr(p_cn2, 5, 4);
        std::uint64_t p_notif_pre = oz::compose_cptr(p_cn3, 9, 4);

        oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Copy),
                       p_cn2, oz::to_root_cptr(cn2), oz::CapRights::ALL.raw());
        oz::sys_cap_delete(cn2);
        oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Copy),
                       p_cn3, oz::to_root_cptr(cn3), oz::CapRights::ALL.raw());
        oz::sys_cap_delete(cn3);
        oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Copy),
                       p_notif_pre, oz::to_root_cptr(test_notif), oz::CapRights::ALL.raw());
        oz::sys_cap_delete(test_notif);

        // Apply Guard(0x55, 8) to cn3 at p_cn3, THEN Guard(0x123, 10) to cn2 at p_cn2
        int g3 = static_cast<int>(oz::sys_invoke(p_cn3, static_cast<std::uint64_t>(oz::CNodeOp::SetGuard), oz::CPTR_ROOT, 0x55ULL, 8ULL));
        int g2 = static_cast<int>(oz::sys_invoke(p_cn2, static_cast<std::uint64_t>(oz::CNodeOp::SetGuard), oz::CPTR_ROOT, 0x123ULL, 10ULL));

        // Construct 42-bit guarded CPTRs: root(12) | cn1[3](4) | g2(10) | cn2[5](4) | g3(8) | cn3[slot](4)
        std::uint64_t prefix = (static_cast<std::uint64_t>(cn1) << 26)
                             | (3ULL << 22)
                             | (0x123ULL << 12)
                             | (5ULL << 8)
                             | (0x55ULL);
        std::uint64_t cptr_send42 = oz::encode_cptr((prefix << 4) | 9ULL, 42);
        std::uint64_t cptr_recv42 = oz::encode_cptr((prefix << 4) | 10ULL, 42);

        g_abi_ep_srv = ep_s;
        g_abi_srv_recv_cptr = cptr_recv42;
        g_abi_cap64_ok = false;
        g_abi_cap64_r12_zero = false;
        g_abi_reply_r12_preserved = true;

        std::uint32_t srv_tcb = ktest_make_worker(abi_cap64_receiver_worker, 0x700501000000ULL);
        std::uint32_t srv_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(srv_tcb, srv_bat);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);

        auto rep = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY),
            ep_c, 0x101ULL, 0x202ULL, 0x303ULL, 0x404ULL, 0x505ULL, cptr_send42, 0);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);

        // Verify capability arrived at 42-bit guarded slot cn3[10] and works!
        int sig_ok = (ktest_notif_signal(cptr_recv42, 0x88ULL) == 0);

        oz::sys_cap_delete(srv_bat);
        oz::sys_cap_delete(srv_tcb);
        oz::sys_cap_delete(cn1);
        oz::sys_cap_delete(ep_c);
        oz::sys_cap_delete(ep_s);

        TEST_REPORT("KTEST", "64-bit 42-bit Guarded CPTR transfer via r12/r13 + r12 zeroed anti-leak",
                    g3 == 0 && g2 == 0 && g_abi_cap64_ok && g_abi_cap64_r12_zero &&
                    rep.code == 0 && rep.rsi == 0x7777ULL && sig_ok == 0 && g_abi_reply_r12_preserved);
    }

    // 3. Control-word validation & Kernel Object Invocation ABI rules (§2.2 & §3.3)
    {
        std::uint32_t f = oz::sys_frame_alloc(oz::CAP_RAM, 1);
        std::uint32_t ep_c = 0, ep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);

        // Reserved bits in rax[63:6] -> SYS_ERR_INVALID
        auto r_resv = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Call) | (1ULL << 6), f,
                                         static_cast<std::uint64_t>(oz::FrameOp::GetSize));
        // IpcSendCapMode::RESERVED (3) -> SYS_ERR_INVALID
        auto r_mode3 = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::RESERVED), f,
                                          static_cast<std::uint64_t>(oz::FrameOp::GetSize), 0, 0, 0, 0, oz::to_root_cptr(f), 0);
        // CapMode != NONE with r12 == 0 -> SYS_ERR_INVALID_CPTR
        auto r_null_cptr = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY),
                                              ep_c, 0, 0, 0, 0, 0, 0, 0);
        // Syscall::Recv with CapMode != NONE -> SYS_ERR_INVALID
        auto r_recv_capmode = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv, false, oz::IpcSendCapMode::COPY),
                                                 ep_s, 0, 0, 0, 0, 0, oz::to_root_cptr(f), 0);
        // Syscall::Reply with r13 != 0 -> SYS_ERR_INVALID
        auto r_reply_r13 = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Reply), 0, 0, 0, 0, 0, 0, 0, oz::to_root_cptr(f));
        // Syscall::ReplyRecv with no caller (Reply skipped) and CapMode != NONE -> SYS_ERR_INVALID
        auto r_rr_skip_cap = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::ReplyRecv, false, oz::IpcSendCapMode::COPY),
                                                ep_s, 0, 0, 0, 0, 0, oz::to_root_cptr(f), 0);

        // Kernel Object Invocation: CapMode == NONE with r12(arg4) + nonzero r13 tolerated (IPC_FLAG_ATTACH_CAP == 0)
        auto k_ok = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Call), f,
                                       static_cast<std::uint64_t>(oz::FrameOp::GetSize), 0, 0, 0, 0,
                                       0xDEADBEEFULL, oz::to_root_cptr(f));
        // Kernel Object Invocation: CapMode != NONE rejected with SYS_ERR_INVALID (before Milestone 11)
        auto k_cap_rej = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY), f,
                                            static_cast<std::uint64_t>(oz::FrameOp::GetSize), 0, 0, 0, 0,
                                            oz::to_root_cptr(f), 0);

        oz::sys_cap_delete(f);
        oz::sys_cap_delete(ep_c);
        oz::sys_cap_delete(ep_s);

        TEST_REPORT("KTEST", "Control-word validation & Kernel Invocation r12/r13 ABI rules",
                    r_resv.code == oz::SYS_ERR_INVALID && r_mode3.code == oz::SYS_ERR_INVALID &&
                    r_null_cptr.code == oz::SYS_ERR_INVALID_CPTR && r_recv_capmode.code == oz::SYS_ERR_INVALID &&
                    r_reply_r13.code == oz::SYS_ERR_INVALID && r_rr_skip_cap.code == oz::SYS_ERR_INVALID &&
                    k_ok.code == 0 && k_ok.rsi == 0 && k_ok.rdx == 4096 && !k_ok.has_cap &&
                    k_cap_rej.code == oz::SYS_ERR_INVALID);
    }

    // 4. ReplyRecv Phase 2 async cancellation (-103) via CancelIPC and Endpoint destruction
    {
        for (int via_destroy = 0; via_destroy <= 1; ++via_destroy) {
            std::uint32_t ep_c = 0, ep_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
            g_abi_ep_cli = ep_c;
            g_abi_ep_srv = ep_s;
            g_abi_p2_cancel_err = 0;

            std::uint32_t srv_tcb = ktest_make_worker(abi_phase2_async_cancel_server_worker,
                                                      via_destroy ? 0x700502000000ULL : 0x700503000000ULL);
            std::uint32_t srv_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(srv_tcb, srv_bat);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000); // Server blocks on initial Recv

            std::uint32_t cli_tcb = ktest_make_worker(abi_phase2_client_worker,
                                                      via_destroy ? 0x700504000000ULL : 0x700505000000ULL);
            std::uint32_t cli_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(cli_tcb, cli_bat);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_bat, 50000); // Client calls -> Server completes Phase 1 -> blocks on Phase 2 Recv

            if (via_destroy) {
                oz::sys_cap_revoke(ep_s);
                oz::sys_cap_delete(ep_s);
                oz::g_slot_allocator.free(ep_c);
            } else {
                oz::sys_tcb_cancel_ipc(srv_tcb);
            }
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000); // Dispatch woken server so g_abi_p2_cancel_err settles

            bool ok = (oz::is_reply_completed_error(g_abi_p2_cancel_err) &&
                       oz::unwrap_recv_phase_error(g_abi_p2_cancel_err) == oz::SYS_ERR_CANCELLED);

            oz::sys_cap_delete(srv_bat);
            oz::sys_cap_delete(srv_tcb);
            oz::sys_cap_delete(cli_bat);
            oz::sys_cap_delete(cli_tcb);
            if (!via_destroy) {
                oz::sys_cap_delete(ep_s);
                oz::sys_cap_delete(ep_c);
            }

            TEST_REPORT("KTEST",
                        via_destroy ? "ReplyRecv Phase 2 async Endpoint destruction returns -103"
                                    : "ReplyRecv Phase 2 async CancelIPC returns -103",
                        ok);
        }
    }
}

REGISTER_TEST_SUITE("ipc/ipc_64bit_cptr_abi", run_ipc_64bit_cptr_abi_tests);


// =============================================================================
// 24. IPC Receive Slot Reservation Placeholder Tests (Milestone 9)
// =============================================================================
static volatile std::uint32_t g_ph_ep_srv = 0;
static volatile std::uint32_t g_ph_ep_cli = 0;
static volatile std::uint32_t g_ph_recv_slot = 0;
static volatile std::uint64_t g_ph_recv_cptr = 0;
static volatile std::uint32_t g_ph_extra_cap = 0;
static volatile std::int64_t  g_ph_worker_res = 0;
static volatile std::int64_t  g_ph_worker_res2 = 0;
static volatile bool          g_ph_worker_ok = false;

static void ph_recv_with_slot_worker() {
    auto r = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv), g_ph_ep_srv,
                                0, 0, 0, 0, 0, 0, g_ph_recv_cptr);
    g_ph_worker_res = r.code;
    g_ph_worker_ok = (r.code == 0 && !r.has_cap && r.rsi == 0x5151ULL);
    worker_exit();
}

static void ph_call_exit_worker() {
    auto r = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Call), g_ph_ep_cli);
    g_ph_worker_res = r.code;
    worker_exit();
}

static void ph_replyrecv_phase2_occupied_worker() {
    auto r1 = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv), g_ph_ep_srv);
    if (r1.code != 0) {
        g_ph_worker_res = r1.code;
        worker_exit();
    }
    auto r2 = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::ReplyRecv), g_ph_ep_srv,
                                 0x6262ULL, 0, 0, 0, 0, 0, g_ph_recv_cptr);
    g_ph_worker_res = r2.code;
    worker_exit();
}

static void ph_call_with_slot_worker() {
    auto r = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Call), g_ph_ep_cli,
                                0x7171ULL, 0, 0, 0, 0, 0, g_ph_recv_cptr);
    g_ph_worker_res = r.code;
    g_ph_worker_ok = (r.code == 0 && !r.has_cap && r.rsi == 0x8181ULL);
    worker_exit();
}

static void ph_call_cap_with_slot_worker() {
    auto r = oz::sys_invoke_ipc(
        oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY),
        g_ph_ep_cli, 0x9191ULL, 0, 0, 0, 0,
        oz::to_root_cptr(g_ph_extra_cap), g_ph_recv_cptr);
    g_ph_worker_res = r.code;
    worker_exit();
}

static void ph_midcall_delete_server_worker() {
    auto r1 = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv), g_ph_ep_srv);
    if (r1.code != 0) {
        g_ph_worker_res = r1.code;
        worker_exit();
    }
    // Check client's slot is Placeholder right now, then externally delete it mid-Call!
    oz::CapInfo ph_info{};
    int id_res = oz::sys_cap_identify(g_ph_recv_slot, &ph_info);
    std::int64_t del_res = oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Delete),
                                          oz::to_root_cptr(g_ph_recv_slot));
    g_ph_worker_ok = (id_res == 0 &&
                      ph_info.type == static_cast<std::uint8_t>(oz::CapType::Placeholder) &&
                      ph_info.rights == 0 &&
                      del_res == 0);
    // Reply with COPY_DELETE; since client's Placeholder was deleted, cap is dropped & Call succeeds
    auto r2 = oz::sys_invoke_ipc(
        oz::pack_ipc_ctrl(oz::Syscall::Reply, false, oz::IpcSendCapMode::COPY_DELETE),
        0, 0xA1A1ULL, 0, 0, 0, 0, oz::to_root_cptr(g_ph_extra_cap), 0);
    g_ph_worker_res = r2.code;
    worker_exit();
}

static void ph_capless_recv_and_reply_worker() {
    auto r = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv), g_ph_ep_srv,
                                0, 0, 0, 0, 0, 0, g_ph_recv_cptr);
    if (r.code == 0 && !r.has_cap && r.rsi == 0x1111ULL) {
        auto rep = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Reply), 0, 0x8181ULL);
        g_ph_worker_ok = (rep.code == 0);
        g_ph_worker_res = rep.code;
    } else {
        g_ph_worker_res = r.code ? r.code : -1;
    }
    worker_exit();
}

static volatile std::uint64_t g_ph_pf_addr = 0;
static volatile std::uint32_t g_ph_pf_frame = 0;
static constexpr std::uint64_t PH_FAULT_VA = 0x651000000000ULL;

static void ph_pf_pager_worker() {
    auto r = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv), g_ph_ep_srv,
                                0, 0, 0, 0, 0, 0, g_ph_recv_cptr);
    g_ph_worker_res = r.code;
    if (r.code == 0) {
        g_ph_pf_addr = r.rdx;
        std::uint64_t map_va = r.rdx & ~0xFFFULL;
        oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, g_ph_pf_frame, map_va, oz::MapFrameFlags::WRITABLE, 4096);
        // Check that pager's reserved Placeholder slot is already Null before replying
        oz::CapInfo dummy{};
        g_ph_worker_ok = (oz::sys_cap_identify(g_ph_recv_slot, &dummy) != 0);
        oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Reply), 0, 0);
    }
    worker_exit();
}

static void ph_pf_faulting_worker() {
    volatile std::uint32_t* p = reinterpret_cast<volatile std::uint32_t*>(PH_FAULT_VA);
    *p = 0xDEADC0DEu;
    g_ph_worker_res2 = (*p == 0xDEADC0DEu) ? 1 : -1;
    worker_exit();
}

static void ph_busy_server_hold_worker() {
    auto r = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv), g_ph_ep_srv);
    g_ph_worker_res2 = r.code;
    // Wait until destroyed mid-Call by parent
    oz::sys_notification_wait(g_ph_extra_cap, nullptr);
    worker_exit();
}

static void run_ipc_recv_placeholder_tests() {
    oz::sys_debug_print("\n\r--- 24. IPC Receive Slot Reservation Placeholder Tests (Milestone 9) ---\n\r");

    // Helper: check slot is clean (Identify != 0 AND Copy+raw CNodeOp::Delete succeeds without freeing allocator bit)
    auto verify_slot_clean = [](std::uint32_t slot, std::uint32_t sample_notif) -> bool {
        oz::CapInfo info{};
        if (oz::sys_cap_identify(slot, &info) == 0) return false;
        std::int64_t cp = oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Copy),
                                         oz::to_root_cptr(slot), oz::to_root_cptr(sample_notif),
                                         oz::CapRights::ALL.raw());
        if (cp != 0) return false;
        return (oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Delete),
                               oz::to_root_cptr(slot)) == 0);
    };

    // 1. Pre-validation immediate errors: occupied recv_slot (Recv, ReplyRecv Phase 2, Call, send==recv, CPTR_ROOT)
    {
        std::uint32_t ep_c = 0, ep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
        std::uint32_t occ = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t snd_notif = oz::sys_notification_create(oz::CAP_RAM);

        auto r_recv_occ = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv), ep_s,
                                             0, 0, 0, 0, 0, 0, oz::to_root_cptr(occ));
        auto r_recv_root = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv), ep_s,
                                              0, 0, 0, 0, 0, 0, oz::CPTR_ROOT);
        auto r_call_occ = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Call), ep_c,
                                             0, 0, 0, 0, 0, 0, oz::to_root_cptr(occ));
        auto r_call_root = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Call), ep_c,
                                              0, 0, 0, 0, 0, 0, oz::CPTR_ROOT);
        auto r_call_same = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY),
            ep_c, 0, 0, 0, 0, 0, oz::to_root_cptr(snd_notif), oz::to_root_cptr(snd_notif));

        // ReplyRecv Phase 2 with occupied recv_cptr -> returns -106, client gets 0
        g_ph_ep_srv = ep_s;
        g_ph_recv_cptr = oz::to_root_cptr(occ);
        g_ph_worker_res = 0;
        std::uint32_t srv_tcb = ktest_make_worker(ph_replyrecv_phase2_occupied_worker, 0x700600000000ULL);
        std::uint32_t srv_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(srv_tcb, srv_bat);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);
        auto cli_rep = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Call), ep_c, 0x42ULL);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);

        bool ok = (r_recv_occ.code == oz::SYS_ERR_SLOT_OCCUPIED &&
                   r_recv_root.code == oz::SYS_ERR_PERM &&
                   r_call_occ.code == oz::SYS_ERR_SLOT_OCCUPIED &&
                   r_call_root.code == oz::SYS_ERR_PERM &&
                   r_call_same.code == oz::SYS_ERR_SLOT_OCCUPIED &&
                   cli_rep.code == 0 && cli_rep.rsi == 0x6262ULL &&
                   oz::is_reply_completed_error(g_ph_worker_res) &&
                   oz::unwrap_recv_phase_error(g_ph_worker_res) == oz::SYS_ERR_SLOT_OCCUPIED);

        oz::sys_cap_delete(srv_bat);
        oz::sys_cap_delete(srv_tcb);
        oz::sys_cap_delete(snd_notif);
        oz::sys_cap_delete(occ);
        oz::sys_cap_delete(ep_c);
        oz::sys_cap_delete(ep_s);

        TEST_REPORT("KTEST", "Placeholder pre-validation: occupied / self-collide / CPTR_ROOT errors + Phase 2 -106", ok);
    }

    // 2. Placeholder protection (Copy/Mint/Derive/Revoke/Call rejected, Identify/Delete allowed) + -3/-103 wakeup
    {
        std::uint32_t sample = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t reserved_slot = oz::g_slot_allocator.allocate_one();
        std::uint32_t tmp_slot = oz::g_slot_allocator.allocate_one();
        std::uint32_t ep_c = 0, ep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
        g_ph_ep_srv = ep_s;
        g_ph_recv_cptr = oz::to_root_cptr(reserved_slot);
        g_ph_worker_res = 0;

        std::uint32_t srv_tcb = ktest_make_worker(ph_recv_with_slot_worker, 0x700601000000ULL);
        std::uint32_t srv_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(srv_tcb, srv_bat);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000); // Worker blocks in BlockedOnRecv with Placeholder in reserved_slot

        oz::CapInfo info{};
        int id_ok = oz::sys_cap_identify(reserved_slot, &info);
        std::int64_t cp_rej = oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Copy),
                                             oz::to_root_cptr(tmp_slot), oz::to_root_cptr(reserved_slot),
                                             oz::CapRights::ALL.raw());
        std::int64_t mn_rej = oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Mint),
                                             oz::to_root_cptr(tmp_slot), oz::to_root_cptr(reserved_slot),
                                             oz::CapRights::ALL.raw(), 0);
        std::int64_t dv_rej = oz::CNodeHandle::root().derive_slot(
            oz::to_root_cptr(reserved_slot), oz::to_root_cptr(tmp_slot), oz::CapRights::ALL.raw());
        std::int64_t rv_rej = oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Revoke),
                                             oz::to_root_cptr(reserved_slot));
        auto call_dest_rej = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Call), reserved_slot);
        auto call_src_rej = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY),
            ep_c, 0, 0, 0, 0, 0, oz::to_root_cptr(reserved_slot), 0);

        std::int64_t del_res = oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Delete),
                                              oz::to_root_cptr(reserved_slot));
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);

        bool p1_ok = (id_ok == 0 && info.type == static_cast<std::uint8_t>(oz::CapType::Placeholder) &&
                      info.rights == 0 &&
                      cp_rej != 0 && mn_rej != 0 && dv_rej != 0 && rv_rej != 0 &&
                      call_dest_rej.code == oz::SYS_ERR_INVALID_TYPE &&
                      call_src_rej.code == oz::SYS_ERR_INVALID_TYPE &&
                      del_res == 0 && g_ph_worker_res == oz::SYS_ERR_CANCELLED &&
                      verify_slot_clean(reserved_slot, sample));

        oz::sys_cap_delete(srv_bat);
        oz::sys_cap_delete(srv_tcb);

        // Now test ReplyRecv Phase 2 external Delete -> -103
        g_ph_worker_res = 0;
        std::uint32_t srv2_tcb = ktest_make_worker(ph_replyrecv_phase2_occupied_worker, 0x700602000000ULL);
        std::uint32_t srv2_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(srv2_tcb, srv2_bat);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv2_bat, 50000);
        auto cli_r = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Call), ep_c, 0x44ULL);
        oz::CapInfo info2{};
        int id2 = oz::sys_cap_identify(reserved_slot, &info2);
        std::int64_t del2 = oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Delete),
                                           oz::to_root_cptr(reserved_slot));
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv2_bat, 50000);

        bool p2_ok = (cli_r.code == 0 && id2 == 0 &&
                      info2.type == static_cast<std::uint8_t>(oz::CapType::Placeholder) &&
                      del2 == 0 &&
                      oz::is_reply_completed_error(g_ph_worker_res) &&
                      oz::unwrap_recv_phase_error(g_ph_worker_res) == oz::SYS_ERR_CANCELLED &&
                      verify_slot_clean(reserved_slot, sample));

        oz::sys_cap_delete(srv2_bat);
        oz::sys_cap_delete(srv2_tcb);
        oz::sys_cap_delete(ep_c);
        oz::sys_cap_delete(ep_s);
        oz::g_slot_allocator.free(tmp_slot);
        oz::g_slot_allocator.free(reserved_slot);
        oz::sys_cap_delete(sample);

        TEST_REPORT("KTEST", "Placeholder protection (Copy/Mint/Derive/Revoke/Call rejected) & Delete wakes -3/-103",
                    p1_ok && p2_ok);
    }

    // 3. External Delete of Call client's Placeholder mid-Call -> Call NOT cancelled, Reply drops cap cleanly
    {
        std::uint32_t sample = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t rep_notif = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t reserved_slot = oz::g_slot_allocator.allocate_one();
        std::uint32_t ep_c = 0, ep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);

        g_ph_ep_srv = ep_s;
        g_ph_recv_slot = reserved_slot;
        g_ph_extra_cap = rep_notif;
        g_ph_worker_ok = false;
        g_ph_worker_res = -1;

        std::uint32_t srv_tcb = ktest_make_worker(ph_midcall_delete_server_worker, 0x700603000000ULL);
        std::uint32_t srv_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(srv_tcb, srv_bat);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);

        auto rep = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Call), ep_c,
                                      0x1234ULL, 0, 0, 0, 0, 0, oz::to_root_cptr(reserved_slot));
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);

        oz::CapInfo dropped_info{};
        bool cap_dropped_cleanly = (oz::sys_cap_identify(rep_notif, &dropped_info) != 0);
        bool ok = (g_ph_worker_ok && g_ph_worker_res == 0 &&
                   rep.code == 0 && !rep.has_cap && rep.rsi == 0xA1A1ULL &&
                   cap_dropped_cleanly && verify_slot_clean(reserved_slot, sample));

        oz::sys_cap_delete(srv_bat);
        oz::sys_cap_delete(srv_tcb);
        oz::sys_cap_delete(ep_c);
        oz::sys_cap_delete(ep_s);
        oz::g_slot_allocator.free(reserved_slot);
        oz::sys_cap_delete(sample);

        TEST_REPORT("KTEST", "External Delete of Call Placeholder drops reply cap cleanly without cancelling Call", ok);
    }

    // 4. Zero-zombie / zero-UAF termination paths (cap-less, #PF, NONBLOCK, send_waiter revoke, CancelIPC, EP/VSpace/ServerDeath/CNode)
    {
        std::uint32_t sample = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t r_slot = oz::g_slot_allocator.allocate_one();
        std::uint32_t r_slot2 = oz::g_slot_allocator.allocate_one();

        // (a) Cap-less Recv & Call with Placeholder
        bool capless_ok = false;
        {
            std::uint32_t ep_c = 0, ep_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
            g_ph_ep_srv = ep_s;
            g_ph_recv_cptr = oz::to_root_cptr(r_slot);
            g_ph_worker_ok = false;
            g_ph_worker_res = -1;

            std::uint32_t srv_tcb = ktest_make_worker(ph_capless_recv_and_reply_worker, 0x700604000000ULL);
            std::uint32_t srv_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(srv_tcb, srv_bat);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000); // BlockedOnRecv with Placeholder in r_slot

            auto rep = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Call), ep_c,
                                          0x1111ULL, 0, 0, 0, 0, 0, oz::to_root_cptr(r_slot2));
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);

            capless_ok = (g_ph_worker_ok && rep.code == 0 && !rep.has_cap && rep.rsi == 0x8181ULL &&
                          verify_slot_clean(r_slot, sample) && verify_slot_clean(r_slot2, sample));

            oz::sys_cap_delete(srv_bat);
            oz::sys_cap_delete(srv_tcb);
            oz::sys_cap_delete(ep_c);
            oz::sys_cap_delete(ep_s);
        }

        // (b) #PF Fault IPC delivery clears pager's Placeholder
        bool pf_ok = false;
        {
            std::uint32_t ep_f = 0, ep_p = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &ep_f, &ep_p);
            g_ph_ep_srv = ep_p;
            g_ph_recv_slot = r_slot;
            g_ph_recv_cptr = oz::to_root_cptr(r_slot);
            g_ph_pf_frame = oz::sys_frame_alloc(oz::CAP_RAM, 1);
            g_ph_pf_addr = 0;
            g_ph_worker_ok = false;
            g_ph_worker_res = -1;
            g_ph_worker_res2 = 0;

            std::uint32_t pg_tcb = ktest_make_worker(ph_pf_pager_worker, 0x700605000000ULL);
            std::uint32_t pg_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(pg_tcb, pg_bat);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, pg_bat, 50000); // Pager blocks on Recv with Placeholder in r_slot

            std::uint32_t ft_tcb = ktest_make_worker(ph_pf_faulting_worker, 0x700606000000ULL);
            oz::sys_tcb_set_fault_endpoint(ft_tcb, ep_f);
            std::uint32_t ft_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(ft_tcb, ft_bat);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, ft_bat, 50000);

            pf_ok = (g_ph_worker_res == 0 && g_ph_pf_addr == PH_FAULT_VA && g_ph_worker_ok &&
                     g_ph_worker_res2 == 1 && verify_slot_clean(r_slot, sample));

            oz::sys_cap_delete(ft_bat);
            oz::sys_cap_delete(ft_tcb);
            oz::sys_cap_delete(pg_bat);
            oz::sys_cap_delete(pg_tcb);
            oz::sys_vspace_unmap(oz::CAP_SELF_VSPACE, PH_FAULT_VA);
            oz::sys_cap_delete(g_ph_pf_frame);
            oz::sys_cap_delete(ep_f);
            oz::sys_cap_delete(ep_p);
        }

        // (c) NONBLOCK Recv & NONBLOCK Call returning WOULDBLOCK leave slots clean
        bool nb_ok = false;
        {
            std::uint32_t ep_c = 0, ep_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
            auto r1 = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv, true), ep_s,
                                         0, 0, 0, 0, 0, 0, oz::to_root_cptr(r_slot));
            auto r2 = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Call, true), ep_c,
                                         0, 0, 0, 0, 0, 0, oz::to_root_cptr(r_slot2));
            nb_ok = (r1.code == oz::SYS_ERR_WOULDBLOCK && r2.code == oz::SYS_ERR_WOULDBLOCK &&
                     verify_slot_clean(r_slot, sample) && verify_slot_clean(r_slot2, sample));
            oz::sys_cap_delete(ep_c);
            oz::sys_cap_delete(ep_s);
        }

        // (d) send_waiter with recv_slot whose send_cptr is externally deleted before server Recv
        bool send_revoked_ok = false;
        {
            std::uint32_t ep_c = 0, ep_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
            std::uint32_t send_n = oz::sys_notification_create(oz::CAP_RAM);
            g_ph_ep_cli = ep_c;
            g_ph_extra_cap = send_n;
            g_ph_recv_cptr = oz::to_root_cptr(r_slot);
            g_ph_worker_res = 0;

            std::uint32_t cli_tcb = ktest_make_worker(ph_call_cap_with_slot_worker, 0x700607000000ULL);
            std::uint32_t cli_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(cli_tcb, cli_bat);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_bat, 50000); // Client queues as send_waiter with Placeholder in r_slot

            oz::CapInfo ph_chk{};
            bool had_ph = (oz::sys_cap_identify(r_slot, &ph_chk) == 0 &&
                           ph_chk.type == static_cast<std::uint8_t>(oz::CapType::Placeholder));
            oz::sys_cap_revoke(send_n); // Externally revoke children (clears sender's ipc_send_slot -> CANCELLED on pop)

            auto srv_nb = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv, true), ep_s);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_bat, 50000);

            send_revoked_ok = (had_ph && srv_nb.code == oz::SYS_ERR_WOULDBLOCK &&
                               g_ph_worker_res == oz::SYS_ERR_CANCELLED && verify_slot_clean(r_slot, sample));

            oz::sys_cap_delete(send_n);
            oz::sys_cap_delete(cli_bat);
            oz::sys_cap_delete(cli_tcb);
            oz::sys_cap_delete(ep_c);
            oz::sys_cap_delete(ep_s);
        }

        // (e) CancelIPC on BlockedOnRecv and BlockedOnCall (send_waiter)
        bool cancel_ok = false;
        {
            std::uint32_t ep_c = 0, ep_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
            g_ph_ep_srv = ep_s;
            g_ph_ep_cli = ep_c;

            // Cancel BlockedOnRecv
            g_ph_recv_cptr = oz::to_root_cptr(r_slot);
            g_ph_worker_res = 0;
            std::uint32_t rtcb = ktest_make_worker(ph_recv_with_slot_worker, 0x700608000000ULL);
            std::uint32_t rbat = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(rtcb, rbat);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, rbat, 50000);
            oz::sys_tcb_cancel_ipc(rtcb);
            bool c_recv_clean = verify_slot_clean(r_slot, sample);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, rbat, 50000);

            // Cancel BlockedOnCall (send_waiter)
            g_ph_recv_cptr = oz::to_root_cptr(r_slot2);
            std::int64_t r_res = g_ph_worker_res;
            g_ph_worker_res = 0;
            std::uint32_t ctcb = ktest_make_worker(ph_call_with_slot_worker, 0x700609000000ULL);
            std::uint32_t cbat = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(ctcb, cbat);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, cbat, 50000);
            oz::sys_tcb_cancel_ipc(ctcb);
            bool c_call_clean = verify_slot_clean(r_slot2, sample);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, cbat, 50000);

            cancel_ok = (r_res == oz::SYS_ERR_CANCELLED && g_ph_worker_res == oz::SYS_ERR_CANCELLED &&
                         c_recv_clean && c_call_clean);

            oz::sys_cap_delete(rbat);
            oz::sys_cap_delete(rtcb);
            oz::sys_cap_delete(cbat);
            oz::sys_cap_delete(ctcb);
            oz::sys_cap_delete(ep_c);
            oz::sys_cap_delete(ep_s);
        }

        // (f) Endpoint destruction / RecvEndpoint deletion clears both recv_waiter and send_waiter Placeholders
        bool ep_destroy_ok = false;
        {
            // Case 1: recv_waiter
            std::uint32_t ep_c1 = 0, ep_s1 = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &ep_c1, &ep_s1);
            g_ph_ep_srv = ep_s1;
            g_ph_recv_cptr = oz::to_root_cptr(r_slot);
            g_ph_worker_res = 0;
            std::uint32_t t1 = ktest_make_worker(ph_recv_with_slot_worker, 0x70060A000000ULL);
            std::uint32_t b1 = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(t1, b1);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, b1, 50000);
            oz::sys_cap_revoke(ep_s1);
            oz::sys_cap_delete(ep_s1); // Revokes BoundRecvWaiterData -> cancels waiter & clears Placeholder
            bool r_clean = verify_slot_clean(r_slot, sample);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, b1, 50000);
            std::int64_t r1_code = g_ph_worker_res;
            oz::g_slot_allocator.free(ep_c1);
            oz::sys_cap_delete(b1);
            oz::sys_cap_delete(t1);

            // Case 2: send_waiter
            std::uint32_t ep_c2 = 0, ep_s2 = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &ep_c2, &ep_s2);
            g_ph_ep_cli = ep_c2;
            g_ph_recv_cptr = oz::to_root_cptr(r_slot2);
            g_ph_worker_res = 0;
            std::uint32_t t2 = ktest_make_worker(ph_call_with_slot_worker, 0x70060B000000ULL);
            std::uint32_t b2 = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(t2, b2);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, b2, 50000);
            oz::sys_cap_revoke(ep_s2);
            oz::sys_cap_delete(ep_s2); // Revokes BoundSendWaiterData -> wakes send_waiter & clears Placeholder
            bool s_clean = verify_slot_clean(r_slot2, sample);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, b2, 50000);
            oz::g_slot_allocator.free(ep_c2);
            oz::sys_cap_delete(b2);
            oz::sys_cap_delete(t2);

            ep_destroy_ok = (r1_code == oz::SYS_ERR_CANCELLED && g_ph_worker_res == oz::SYS_ERR_CANCELLED &&
                             r_clean && s_clean);
        }

        // (g) VSpace destruction preserves BlockedOnRecv & Placeholder until Call rendezvous (#PF -> BlockedOnFault)
        bool vs_destroy_ok = false;
        {
            std::uint32_t ep_c = 0, ep_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
            std::uint32_t c_vs = oz::sys_vspace_create(oz::CAP_RAM);
            std::uint32_t c_tcb = oz::sys_tcb_create(oz::CAP_RAM);
            std::uint32_t c_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t c_fn = oz::sys_notification_create(oz::CAP_RAM);
            ktest_bind_tcb_fault_notif(c_tcb, c_fn, 0xFA05ULL);
            oz::sys_tcb_bind_sched_node(c_tcb, c_bat);

            // Tiny x86_64 code in c_vs:
            //   mov eax, SYS_RECV(2); mov edi, to_root_cptr(ep_s); movabs r13, recv_cptr; syscall; jmp $
            std::uint32_t code_fr = oz::sys_frame_alloc(oz::CAP_RAM, 1);
            constexpr std::uint64_t TMP_VA = 0x70060C000000ULL;
            oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, code_fr, TMP_VA, 0x03, 4096);
            volatile std::uint8_t* p = reinterpret_cast<volatile std::uint8_t*>(TMP_VA);
            std::uint64_t ep_s_cptr = oz::to_root_cptr(ep_s);
            std::uint64_t rcptr = oz::to_root_cptr(r_slot);
            std::uint32_t ctrl32 = static_cast<std::uint32_t>(oz::pack_ipc_ctrl(oz::Syscall::Recv));
            std::size_t idx = 0;
            p[idx++] = 0xB8; // mov eax, ctrl32
            for (int i = 0; i < 4; ++i) p[idx++] = static_cast<std::uint8_t>((ctrl32 >> (i * 8)) & 0xFF);
            p[idx++] = 0x48; p[idx++] = 0xBF; // movabs rdi, ep_s_cptr
            for (int i = 0; i < 8; ++i) p[idx++] = static_cast<std::uint8_t>((ep_s_cptr >> (i * 8)) & 0xFF);
            p[idx++] = 0x49; // movabs r13, rcptr
            p[idx++] = 0xBD;
            for (int i = 0; i < 8; ++i) p[idx++] = static_cast<std::uint8_t>((rcptr >> (i * 8)) & 0xFF);
            p[idx++] = 0x0F; p[idx++] = 0x05; // syscall
            p[idx++] = 0xEB; p[idx++] = 0xFE; // jmp $

            std::uint32_t code_ro = oz::sys_cap_mint(code_fr, oz::CapRights::ALL.raw());
            oz::sys_vspace_map_with_pagetables(c_vs, oz::CAP_RAM, code_ro, 0x00400000ULL, 0x02, 4096);
            std::uint32_t c_stk = oz::sys_frame_alloc(oz::CAP_RAM, 1);
            oz::sys_vspace_map_with_pagetables(c_vs, oz::CAP_RAM, c_stk, 0x70060D000000ULL, 0x03, 4096);
            oz::sys_tcb_configure(c_tcb, oz::CAP_SELF_CSPACE, c_vs, 0x00400000ULL, 0x70060D001000ULL);

            auto sw = ktest_switch(oz::CAP_ROOT_SCHED_NODE, c_bat, 50000); // Blocks on Recv -> Placeholder placed in r_slot
            oz::CapInfo ph_chk{};
            bool had_ph = (oz::sys_cap_identify(r_slot, &ph_chk) == 0 &&
                           ph_chk.type == static_cast<std::uint8_t>(oz::CapType::Placeholder));

            oz::sys_cap_revoke(c_vs);
            oz::sys_cap_delete(c_vs); // VSpace eviction does not tear down BlockedOnRecv or Placeholder
            oz::CapInfo ph_chk2{};
            bool ph_kept = (oz::sys_cap_identify(r_slot, &ph_chk2) == 0 &&
                            ph_chk2.type == static_cast<std::uint8_t>(oz::CapType::Placeholder));

            // Rendezvous via child caller -> consumes Placeholder, then c_tcb #PFs on empty VSpace -> BlockedOnFault
            g_ph_ep_cli = ep_c;
            g_ph_worker_res = 0;
            std::uint32_t cli_tcb = ktest_make_worker(ph_call_exit_worker, 0x700612000000ULL);
            std::uint32_t cli_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(cli_tcb, cli_bat);
            auto call_sw = ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_bat, 50000);
            std::uint64_t c_fb = 0;
            bool faulted_on_wake = (call_sw.reason == SchedReason::BLOCKED &&
                                    oz::sys_notification_poll(c_fn, &c_fb) == 0 && c_fb == 0xFA05ULL &&
                                    verify_slot_clean(r_slot, sample));

            oz::sys_cap_revoke(c_tcb);
            oz::sys_cap_delete(c_tcb); // Unwinds Call chain -> cli_tcb wakes with SYS_ERR_CANCELLED
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_bat, 50000);
            vs_destroy_ok = (sw.reason == SchedReason::BLOCKED && had_ph && ph_kept &&
                             faulted_on_wake && g_ph_worker_res == oz::SYS_ERR_CANCELLED);

            oz::sys_cap_delete(cli_bat);
            oz::sys_cap_delete(cli_tcb);
            oz::sys_cap_delete(c_fn);
            oz::sys_cap_delete(c_bat);
            oz::sys_vspace_unmap(oz::CAP_SELF_VSPACE, TMP_VA);
            oz::sys_cap_delete(code_ro);
            oz::sys_cap_revoke(code_fr);
            oz::sys_cap_delete(code_fr);
            oz::sys_cap_delete(c_stk);
            oz::sys_cap_delete(ep_c);
            oz::sys_cap_delete(ep_s);
        }

        // (h) Server TCB destruction mid-Call cleans up client's Placeholder & wakes client with CANCELLED
        bool srv_death_ok = false;
        {
            std::uint32_t ep_c = 0, ep_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
            std::uint32_t hold_notif = oz::sys_notification_create(oz::CAP_RAM);
            g_ph_ep_srv = ep_s;
            g_ph_ep_cli = ep_c;
            g_ph_extra_cap = hold_notif;
            g_ph_recv_cptr = oz::to_root_cptr(r_slot);
            g_ph_worker_res = 0;
            g_ph_worker_res2 = -1;

            std::uint32_t srv_tcb = ktest_make_worker(ph_busy_server_hold_worker, 0x70060E000000ULL);
            std::uint32_t srv_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(srv_tcb, srv_bat);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000); // Server blocks on Recv

            std::uint32_t cli_tcb = ktest_make_worker(ph_call_with_slot_worker, 0x70060F000000ULL);
            std::uint32_t cli_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(cli_tcb, cli_bat);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_bat, 50000); // Client Calls -> Server blocks on hold_notif

            oz::CapInfo ph_chk{};
            bool had_ph = (oz::sys_cap_identify(r_slot, &ph_chk) == 0 &&
                           ph_chk.type == static_cast<std::uint8_t>(oz::CapType::Placeholder));

            oz::sys_cap_revoke(srv_tcb);
            oz::sys_cap_delete(srv_tcb); // Kills server mid-Call -> teardown_call_chain_on_death cleans client's Placeholder
            bool cleaned_on_death = verify_slot_clean(r_slot, sample);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_bat, 50000);

            srv_death_ok = (had_ph && g_ph_worker_res2 == 0 && g_ph_worker_res == oz::SYS_ERR_CANCELLED &&
                            cleaned_on_death);

            oz::sys_cap_delete(srv_bat);
            oz::sys_cap_delete(cli_bat);
            oz::sys_cap_delete(cli_tcb);
            oz::sys_cap_delete(hold_notif);
            oz::sys_cap_delete(ep_c);
            oz::sys_cap_delete(ep_s);
        }

        // (i) Sub-CNode destruction (~CNode()) clears Placeholder cleanly, wakes Recv with -3, no UAF
        bool cnode_destroy_ok = false;
        {
            std::uint32_t ep_c = 0, ep_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
            std::uint32_t sub_cn = oz::sys_cnode_create(oz::CAP_RAM, 4);
            std::uint64_t sub_cptr = oz::compose_cptr(sub_cn, 5, 4);

            g_ph_ep_srv = ep_s;
            g_ph_recv_cptr = sub_cptr;
            g_ph_worker_res = 0;

            std::uint32_t tcb = ktest_make_worker(ph_recv_with_slot_worker, 0x700610000000ULL);
            std::uint32_t bat = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(tcb, bat);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, bat, 50000); // Blocks in Recv with Placeholder at sub_cn[5]

            oz::sys_cap_delete(sub_cn); // ~CNode() triggers release_and_clear() on Placeholder -> wakes with -3
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, bat, 50000); // Let woken worker run to worker_exit() cleanly without UAF

            cnode_destroy_ok = (g_ph_worker_res == oz::SYS_ERR_CANCELLED);

            oz::sys_cap_delete(bat);
            oz::sys_cap_delete(tcb);
            oz::sys_cap_delete(ep_c);
            oz::sys_cap_delete(ep_s);
        }

        oz::g_slot_allocator.free(r_slot);
        oz::g_slot_allocator.free(r_slot2);
        oz::sys_cap_delete(sample);

        TEST_REPORT("KTEST", "Placeholder cleanup across all termination paths (cap-less/#PF/NB/Revoke/Cancel/EP/VS/Death/CNode)",
                    capless_ok && pf_ok && nb_ok && send_revoked_ok && cancel_ok &&
                    ep_destroy_ok && vs_destroy_ok && srv_death_ok && cnode_destroy_ok);
    }
}

REGISTER_TEST_SUITE("ipc/ipc_recv_placeholder", run_ipc_recv_placeholder_tests);


// =============================================================================
// 25. Asymmetric IPC Capability Transfer Semantics Tests (Milestone 10)
// =============================================================================
static volatile std::uint32_t g_ct_ep_srv = 0;
static volatile std::uint32_t g_ct_ep_cli = 0;
static volatile std::uint64_t g_ct_recv_cptr = 0;
static volatile std::uint64_t g_ct_send_cptr = 0;
static volatile std::uint32_t g_ct_stash_slot = 0;
static volatile std::uint32_t g_ct_stash_slot2 = 0;
static volatile std::uint32_t g_ct_sub_cnode = 0;
static volatile std::uint32_t g_ct_hold_notif = 0;
static volatile std::int64_t  g_ct_res = 0;
static volatile bool          g_ct_ok = false;

static void ct_call_copy_verify_worker() {
    // 1. Recv Call(Copy), verify r12==0 anti-leak, Reply(none)
    auto r1 = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv), g_ct_ep_srv,
                                 0, 0, 0, 0, 0, 0, g_ct_recv_cptr);
    bool step1 = (r1.code == 0 && r1.has_cap && r1.r12 == 0);
    oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Reply), 0, 0x101ULL);

    // 2. Recv Call(CopyRevoke), signal lent notif DURING Call -> stash -> Reply(none)
    auto r2 = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv), g_ct_ep_srv,
                                 0, 0, 0, 0, 0, 0, g_ct_recv_cptr);
    bool sig_mid = false;
    if (r2.code == 0 && r2.has_cap) {
        sig_mid = (ktest_notif_signal(g_ct_recv_cptr, 0x55ULL) == 0);
    }
    g_ct_ok = (step1 && r2.code == 0 && r2.has_cap && sig_mid);
    oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Reply), 0, 0x202ULL);

    // 3. Recv Call(CopyRevoke) with IPC_RECV_SLOT_NONE (refuse cap, receive data-only)
    auto r3 = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv), g_ct_ep_srv,
                                 0, 0, 0, 0, 0, 0, 0);
    g_ct_ok = g_ct_ok && (r3.code == 0 && !r3.has_cap && r3.rsi == 0x3333ULL);
    oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Reply), 0, 0x303ULL);
    worker_exit();
}

static void ct_reply_mode_server_worker() {
    // Call 1: Reply(COPY)
    auto r1 = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv), g_ct_ep_srv);
    std::int64_t rep1 = (r1.code == 0)
        ? oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Reply, false, oz::IpcSendCapMode::COPY),
                             0, 0xA1ULL, 0, 0, 0, 0, g_ct_send_cptr, 0).code
        : -1;
    // Call 2: Reply(COPY_DELETE)
    auto r2 = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv), g_ct_ep_srv);
    std::int64_t rep2 = (r2.code == 0)
        ? oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Reply, false, oz::IpcSendCapMode::COPY_DELETE),
                             0, 0xA2ULL, 0, 0, 0, 0, g_ct_send_cptr, 0).code
        : -1;
    g_ct_ok = (rep1 == 0 && rep2 == 0);
    worker_exit();
}

static void ct_replyrecv_reuse_server_worker() {
    auto r1 = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv), g_ct_ep_srv);
    if (r1.code != 0) {
        g_ct_res = r1.code;
        worker_exit();
    }
    // Reply(COPY_DELETE) on g_ct_send_cptr AND Phase 2 Recv into the EXACT SAME g_ct_send_cptr!
    auto r2 = oz::sys_invoke_ipc(
        oz::pack_ipc_ctrl(oz::Syscall::ReplyRecv, false, oz::IpcSendCapMode::COPY_DELETE),
        g_ct_ep_srv, 0xB1ULL, 0, 0, 0, 0, g_ct_send_cptr, g_ct_send_cptr);
    g_ct_res = r2.code;
    if (r2.code == 0 && r2.has_cap) {
        g_ct_ok = (ktest_notif_signal(g_ct_send_cptr, 0x77ULL) == 0);
    }
    oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Reply), 0, 0xB2ULL);
    worker_exit();
}

static void ct_reply_cpdel_perm_err_worker() {
    auto r1 = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv), g_ct_ep_srv);
    if (r1.code != 0) {
        g_ct_res = r1.code;
        worker_exit();
    }
    // Attempt Reply(COPY_DELETE) on slot lacking REMOVE (either CPTR_ROOT or read-only CNode child)
    auto r_bad = oz::sys_invoke_ipc(
        oz::pack_ipc_ctrl(oz::Syscall::Reply, false, oz::IpcSendCapMode::COPY_DELETE),
        0, 0, 0, 0, 0, 0, g_ct_send_cptr, 0);
    g_ct_res = r_bad.code;
    // Server sched must be preserved, so normal Reply now succeeds
    auto r_ok = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Reply), 0, 0xC1ULL);
    g_ct_ok = (r_ok.code == 0);
    worker_exit();
}

static void ct_malicious_server_worker() {
    // 1. Receives CopyRevoke cap at g_ct_recv_cptr, copies to stash, deletes intermediate, copies to sub_cn[0], Replies none
    auto r1 = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv), g_ct_ep_srv,
                                 0, 0, 0, 0, 0, 0, g_ct_recv_cptr);
    if (r1.code == 0 && r1.has_cap) {
        oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Copy),
                       oz::to_root_cptr(g_ct_stash_slot), g_ct_recv_cptr, oz::CapRights::ALL.raw());
        oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Delete), g_ct_recv_cptr);
        std::uint64_t sub0 = oz::compose_cptr(g_ct_sub_cnode, 0, 4);
        oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Copy),
                       sub0, oz::to_root_cptr(g_ct_stash_slot), oz::CapRights::ALL.raw());
    }
    oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Reply), 0, 0xD1ULL);

    // 2. Receives CopyRevoke cap and tries to Reply(COPY) directly back with the lent cap
    auto r2 = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv), g_ct_ep_srv,
                                 0, 0, 0, 0, 0, 0, g_ct_recv_cptr);
    if (r2.code == 0 && r2.has_cap) {
        oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Reply, false, oz::IpcSendCapMode::COPY),
                             0, 0xD2ULL, 0, 0, 0, 0, g_ct_recv_cptr, 0);
    } else {
        oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Reply), 0, 0);
    }

    // 3. Receives CopyRevoke cap, derives grandchild to stash2, tries to Reply(COPY) with stash2
    auto r3 = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv), g_ct_ep_srv,
                                 0, 0, 0, 0, 0, 0, g_ct_recv_cptr);
    if (r3.code == 0 && r3.has_cap) {
        oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Copy),
                       oz::to_root_cptr(g_ct_stash_slot2), g_ct_recv_cptr, oz::CapRights::ALL.raw());
        oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Reply, false, oz::IpcSendCapMode::COPY),
                             0, 0xD3ULL, 0, 0, 0, 0, oz::to_root_cptr(g_ct_stash_slot2), 0);
    } else {
        oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Reply), 0, 0);
    }
    worker_exit();
}

static void ct_cnode_pass_server_worker() {
    // 1. Receives CNode cap via CopyRevoke, replies via Reply(CopyDelete) of sub_cn[3]
    auto r1 = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv), g_ct_ep_srv,
                                 0, 0, 0, 0, 0, 0, g_ct_recv_cptr);
    if (r1.code == 0 && r1.has_cap) {
        std::uint64_t sub3 = oz::compose_cptr(g_ct_recv_cptr, 3, 4);
        oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Reply, false, oz::IpcSendCapMode::COPY_DELETE),
                             0, 0xE1ULL, 0, 0, 0, 0, sub3, 0);
    } else {
        oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Reply), 0, 0);
    }

    // 2. Receives CNode cap via CopyRevoke, copies sub_cn[4] out to g_ct_stash_slot
    auto r2 = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv), g_ct_ep_srv,
                                 0, 0, 0, 0, 0, 0, g_ct_recv_cptr);
    if (r2.code == 0 && r2.has_cap) {
        std::uint64_t sub4 = oz::compose_cptr(g_ct_recv_cptr, 4, 4);
        oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Copy),
                       oz::to_root_cptr(g_ct_stash_slot), sub4, oz::CapRights::ALL.raw());
    }
    oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Reply), 0, 0xE2ULL);
    worker_exit();
}

static void ct_self_tcb_copydelete_server_worker() {
    auto r = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv), g_ct_ep_srv);
    if (r.code == 0) {
        // Sending sole TCB cap with CopyDelete while client refuses cap -> ~TCB runs in Step 4!
        oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Reply, false, oz::IpcSendCapMode::COPY_DELETE),
            0, 0xDEAD5E1FULL, 0, 0, 0, 0, g_ct_send_cptr, 0);
    }
    worker_exit();
}

static void ct_client_call_refuse_cap_worker() {
    auto r = oz::sys_invoke_ipc(
        oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY_REVOKE),
        g_ct_ep_cli, 0x1234ULL, 0, 0, 0, 0, g_ct_send_cptr, g_ct_recv_cptr);
    g_ct_res = r.code;
    worker_exit();
}

static void ct_client_call_hold_worker() {
    auto r = oz::sys_invoke_ipc(
        oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY_REVOKE),
        g_ct_ep_cli, 0x1234ULL, 0, 0, 0, 0, g_ct_send_cptr, g_ct_recv_cptr);
    g_ct_res = r.code;
    oz::sys_notification_wait(g_ct_hold_notif, nullptr);
    worker_exit();
}

static void ct_delete_client_server_worker() {
    auto r = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv), g_ct_ep_srv);
    if (r.code == 0) {
        // Sending sole client TCB cap with CopyDelete while client has pinned CNode Placeholder -> ~client TCB in Step 4!
        auto rep = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Reply, false, oz::IpcSendCapMode::COPY_DELETE),
            0, 0xDEAD0C11ULL, 0, 0, 0, 0, g_ct_send_cptr, 0);
        g_ct_ok = (rep.code == 0);
    }
    worker_exit();
}

static void ct_stash_and_die_server_worker() {
    std::uint64_t my_recv_cptr = g_ct_recv_cptr;
    auto r = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv), g_ct_ep_srv,
                                0, 0, 0, 0, 0, 0, my_recv_cptr);
    if (r.code == 0 && r.has_cap) {
        oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Copy),
                       oz::to_root_cptr(g_ct_stash_slot), my_recv_cptr, oz::CapRights::ALL.raw());
    }
    // Wait on hold notification until destroyed mid-Call
    oz::sys_notification_wait(g_ct_hold_notif, nullptr);
    worker_exit();
}

static void ct_pin_cnode_server_worker() {
    std::uint64_t my_recv_cptr = g_ct_recv_cptr;
    auto r = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv), g_ct_ep_srv,
                                0, 0, 0, 0, 0, 0, my_recv_cptr);
    oz::sys_notification_wait(g_ct_hold_notif, nullptr);
    if (r.code == 0) {
        auto rep = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Reply, false, oz::IpcSendCapMode::COPY),
            0, 0x9988ULL, 0, 0, 0, 0, g_ct_send_cptr, 0);
        g_ct_ok = (rep.code == 0);
    }
    worker_exit();
}

static void ct_irq_roundtrip_worker() {
    auto r = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv), g_ct_ep_srv,
                                0, 0, 0, 0, 0, 0, g_ct_recv_cptr);
    if (r.code == 0 && r.has_cap) {
        oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Reply, false, oz::IpcSendCapMode::COPY),
                             0, 0x9999ULL, 0, 0, 0, 0, g_ct_recv_cptr, 0);
    } else {
        oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Reply), 0, 0);
    }
    worker_exit();
}

static void ct_highlevel_server_worker() {
    oz::ipc::ServerLoop loop(oz::EndpointHandle::from(oz::to_root_cptr(g_ct_ep_srv)), true);
    loop.run([](oz::ipc::ServerContext& ctx) -> oz::ipc::ServerReply {
        std::uint32_t tmp = oz::sys_notification_create(oz::CAP_RAM);
        g_ct_stash_slot = tmp;
        g_ct_ok = (ctx.cmd == 0x77ULL && ctx.received_cap.is_valid() &&
                   ktest_notif_signal(ctx.received_cap.cptr(), 0x42ULL) == 0);
        // Reply with CopyDelete on tmp (ServerReply::with_cap)
        std::uint64_t tmp_cptr = oz::to_root_cptr(tmp);
        return oz::ipc::ServerReply::from_response(0x88ULL).with_cap(tmp_cptr, true);
    });
    g_ct_res = 0;
    worker_exit();
}

static void run_ipc_cap_transfer_semantics_tests() {
    oz::sys_debug_print("\n\r--- 25. Asymmetric IPC Capability Transfer Semantics Tests (Milestone 10) ---\n\r");

    auto raw_del = [](std::uint32_t slot) {
        return oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Delete),
                              oz::to_root_cptr(slot));
    };

    // 1. Call(Copy) vs Call(CopyRevoke) vs data-only on IPC_RECV_SLOT_NONE
    {
        std::uint32_t ep_c = 0, ep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
        std::uint32_t src_n = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t srv_slot = oz::g_slot_allocator.allocate_one();
        g_ct_ep_srv = ep_s;
        g_ct_recv_cptr = oz::to_root_cptr(srv_slot);
        g_ct_ok = false;

        std::uint32_t srv_tcb = ktest_make_worker(ct_call_copy_verify_worker, 0x700700000000ULL);
        std::uint32_t srv_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(srv_tcb, srv_bat);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);

        // Step 1: Call(Copy)
        auto rep1 = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY),
            ep_c, 0x1111ULL, 0, 0, 0, 0, oz::to_root_cptr(src_n), 0);
        // Server's received copy MUST still be alive after Call(Copy)
        oz::CapInfo copy_info{};
        bool copy_survived = (oz::sys_cap_identify(srv_slot, &copy_info) == 0);
        raw_del(srv_slot);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000); // Let server advance to next Recv

        // Step 2: Call(CopyRevoke)
        auto rep2 = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY_REVOKE),
            ep_c, 0x2222ULL, 0, 0, 0, 0, oz::to_root_cptr(src_n), 0);
        std::uint64_t mid_badge = 0;
        bool mid_polled = (oz::sys_notification_poll(src_n, &mid_badge) == 0 && mid_badge == 0x55ULL);
        oz::CapInfo revoked_info{};
        bool srv_revoked = (oz::sys_cap_identify(srv_slot, &revoked_info) != 0);
        oz::CapInfo src_info{};
        bool src_survived = (oz::sys_cap_identify(src_n, &src_info) == 0);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000); // Let server advance to next Recv

        // Step 3: Call(CopyRevoke) when server passes IPC_RECV_SLOT_NONE
        auto rep3 = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY_REVOKE),
            ep_c, 0x3333ULL, 0, 0, 0, 0, oz::to_root_cptr(src_n), 0);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);

        bool ok = (g_ct_ok && rep1.code == 0 && rep1.rsi == 0x101ULL && copy_survived &&
                   rep2.code == 0 && rep2.rsi == 0x202ULL && mid_polled && srv_revoked && src_survived &&
                   rep3.code == 0 && rep3.rsi == 0x303ULL);

        oz::g_slot_allocator.free(srv_slot);
        oz::sys_cap_delete(src_n);
        oz::sys_cap_delete(srv_bat);
        oz::sys_cap_delete(srv_tcb);
        oz::sys_cap_delete(ep_c);
        oz::sys_cap_delete(ep_s);

        TEST_REPORT("KTEST", "Call(Copy) vs Call(CopyRevoke) & data-only on IPC_RECV_SLOT_NONE", ok);
    }

    // 2. Reply(Copy) vs Reply(CopyDelete), send_cptr == recv_cptr on ReplyRecv, and REMOVE/CPTR_ROOT guards
    {
        // (2a) Reply(Copy) vs Reply(CopyDelete) with both valid recv_slot and IPC_RECV_SLOT_NONE
        bool modes_ok = true;
        for (int with_recv = 0; with_recv <= 1; ++with_recv) {
            std::uint32_t ep_c = 0, ep_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
            std::uint32_t srv_n = oz::sys_notification_create(oz::CAP_RAM);
            std::uint32_t cli_r1 = oz::g_slot_allocator.allocate_one();
            std::uint32_t cli_r2 = oz::g_slot_allocator.allocate_one();
            g_ct_ep_srv = ep_s;
            g_ct_send_cptr = oz::to_root_cptr(srv_n);
            g_ct_ok = false;

            std::uint32_t srv_tcb = ktest_make_worker(ct_reply_mode_server_worker,
                                                      with_recv ? 0x700701000000ULL : 0x700702000000ULL);
            std::uint32_t srv_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(srv_tcb, srv_bat);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);

            auto c1 = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Call), ep_c, 0, 0, 0, 0, 0, 0,
                                         with_recv ? oz::to_root_cptr(cli_r1) : 0ULL);
            oz::CapInfo info1{};
            bool after_copy_alive = (oz::sys_cap_identify(srv_n, &info1) == 0);
            bool c1_cap_ok = with_recv ? (c1.has_cap && oz::sys_cap_identify(cli_r1, &info1) == 0) : !c1.has_cap;
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000); // Let server advance to Call 2 Recv

            auto c2 = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Call), ep_c, 0, 0, 0, 0, 0, 0,
                                         with_recv ? oz::to_root_cptr(cli_r2) : 0ULL);
            oz::CapInfo info2{};
            bool after_cpdel_gone = (oz::sys_cap_identify(srv_n, &info2) != 0);
            bool c2_cap_ok = with_recv ? (c2.has_cap && oz::sys_cap_identify(cli_r2, &info2) == 0) : !c2.has_cap;
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);

            modes_ok = modes_ok && g_ct_ok && c1.code == 0 && c1.rsi == 0xA1ULL && after_copy_alive && c1_cap_ok &&
                       c2.code == 0 && c2.rsi == 0xA2ULL && after_cpdel_gone && c2_cap_ok;

            if (with_recv) {
                raw_del(cli_r1);
                raw_del(cli_r2);
            }
            oz::g_slot_allocator.free(cli_r1);
            oz::g_slot_allocator.free(cli_r2);
            oz::g_slot_allocator.free(srv_n);
            oz::sys_cap_delete(srv_bat);
            oz::sys_cap_delete(srv_tcb);
            oz::sys_cap_delete(ep_c);
            oz::sys_cap_delete(ep_s);
        }

        // (2b) ReplyRecv(CopyDelete) with send_cptr == recv_cptr reuse
        bool reuse_ok = false;
        {
            std::uint32_t ep_c = 0, ep_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
            std::uint32_t shared_slot = oz::sys_notification_create(oz::CAP_RAM);
            std::uint32_t cli_recv = oz::g_slot_allocator.allocate_one();
            std::uint32_t cli2_send = oz::sys_notification_create(oz::CAP_RAM);
            g_ct_ep_srv = ep_s;
            g_ct_send_cptr = oz::to_root_cptr(shared_slot);
            g_ct_res = -1;
            g_ct_ok = false;

            std::uint32_t srv_tcb = ktest_make_worker(ct_replyrecv_reuse_server_worker, 0x700703000000ULL);
            std::uint32_t srv_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(srv_tcb, srv_bat);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);

            auto r1 = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Call), ep_c,
                                         0, 0, 0, 0, 0, 0, oz::to_root_cptr(cli_recv));
            auto r2 = oz::sys_invoke_ipc(
                oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY),
                ep_c, 0, 0, 0, 0, 0, oz::to_root_cptr(cli2_send), 0);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);

            std::uint64_t badge2 = 0;
            bool badge_ok = (oz::sys_notification_poll(cli2_send, &badge2) == 0 && badge2 == 0x77ULL);
            reuse_ok = (r1.code == 0 && r1.has_cap && r1.rsi == 0xB1ULL &&
                        r2.code == 0 && r2.rsi == 0xB2ULL &&
                        g_ct_res == 0 && g_ct_ok && badge_ok);

            raw_del(cli_recv);
            oz::g_slot_allocator.free(cli_recv);
            oz::sys_cap_delete(cli2_send);
            oz::sys_cap_delete(shared_slot);
            oz::sys_cap_delete(srv_bat);
            oz::sys_cap_delete(srv_tcb);
            oz::sys_cap_delete(ep_c);
            oz::sys_cap_delete(ep_s);
        }

        // (2c) Reply(CopyDelete) rejects CPTR_ROOT and sub-CNode lacking REMOVE with SYS_ERR_PERM
        bool perm_ok = false;
        {
            std::uint32_t ep_c = 0, ep_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
            std::uint32_t sub_rw = oz::sys_cnode_create(oz::CAP_RAM, 4);
            std::uint32_t child_n = oz::sys_notification_create(oz::CAP_RAM);
            std::uint64_t child_slot_full = oz::compose_cptr(sub_rw, 2, 4);
            oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Copy),
                           child_slot_full, oz::to_root_cptr(child_n), oz::CapRights::ALL.raw());
            std::uint32_t sub_norem = oz::g_slot_allocator.allocate_one();
            oz::CapRights norem_rights = oz::CapRights::for_cnode(
                oz::SlotRights::ALL, oz::CommRights::ALL,
                oz::ObjectRights::CNode::LOOKUP | oz::ObjectRights::CNode::INSERT);
            oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Copy),
                           oz::to_root_cptr(sub_norem), oz::to_root_cptr(sub_rw), norem_rights.raw());
            std::uint64_t child_norem = oz::compose_cptr(sub_norem, 2, 4);

            bool case_root = false, case_norem = false;
            for (int c = 0; c < 2; ++c) {
                g_ct_ep_srv = ep_s;
                g_ct_send_cptr = (c == 0) ? oz::CPTR_ROOT : child_norem;
                g_ct_res = 0;
                g_ct_ok = false;
                std::uint32_t srv_tcb = ktest_make_worker(ct_reply_cpdel_perm_err_worker,
                                                          c == 0 ? 0x700704000000ULL : 0x700705000000ULL);
                std::uint32_t srv_bat = oz::sys_sched_node_create(oz::CAP_RAM);
                oz::sys_tcb_bind_sched_node(srv_tcb, srv_bat);
                ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);
                auto crep = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Call), ep_c, 1);
                ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);
                bool res_ok = (g_ct_res == oz::SYS_ERR_PERM && g_ct_ok && crep.code == 0 && crep.rsi == 0xC1ULL);
                if (c == 0) case_root = res_ok; else case_norem = res_ok;
                oz::sys_cap_delete(srv_bat);
                oz::sys_cap_delete(srv_tcb);
            }
            perm_ok = case_root && case_norem;

            raw_del(sub_norem);
            oz::g_slot_allocator.free(sub_norem);
            oz::sys_cap_delete(child_n);
            oz::sys_cap_delete(sub_rw);
            oz::sys_cap_delete(ep_c);
            oz::sys_cap_delete(ep_s);
        }

        TEST_REPORT("KTEST", "Reply(Copy) vs Reply(CopyDelete), send==recv reuse & REMOVE/CPTR_ROOT guards",
                    modes_ok && reuse_ok && perm_ok);
    }

    // 3. CopyRevoke Security Regressions: grandchild stash / CNode destroy / self-return skip / CNode ref-pass
    {
        // (3a) Stash + sub-CNode + self-return + grandchild self-return
        bool sec1_ok = false;
        {
            std::uint32_t ep_c = 0, ep_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
            std::uint32_t src_n = oz::sys_notification_create(oz::CAP_RAM);
            std::uint32_t srv_recv = oz::g_slot_allocator.allocate_one();
            std::uint32_t stash1 = oz::g_slot_allocator.allocate_one();
            std::uint32_t stash2 = oz::g_slot_allocator.allocate_one();
            std::uint32_t cli_recv1 = oz::g_slot_allocator.allocate_one();
            std::uint32_t cli_recv2 = oz::g_slot_allocator.allocate_one();
            std::uint32_t sub_cn = oz::sys_cnode_create(oz::CAP_RAM, 4);

            g_ct_ep_srv = ep_s;
            g_ct_recv_cptr = oz::to_root_cptr(srv_recv);
            g_ct_stash_slot = stash1;
            g_ct_stash_slot2 = stash2;
            g_ct_sub_cnode = sub_cn;

            std::uint32_t srv_tcb = ktest_make_worker(ct_malicious_server_worker, 0x700706000000ULL);
            std::uint32_t srv_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(srv_tcb, srv_bat);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);

            // 1: Server stashes copy & sub-CNode copy -> all revoked on Reply
            auto r1 = oz::sys_invoke_ipc(
                oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY_REVOKE),
                ep_c, 1, 0, 0, 0, 0, oz::to_root_cptr(src_n), 0);
            oz::CapInfo chk{};
            std::uint64_t sub0 = oz::compose_cptr(sub_cn, 0, 4);
            bool stashed_gone = (oz::sys_cap_identify(srv_recv, &chk) != 0 &&
                                 oz::sys_cap_identify(stash1, &chk) != 0 &&
                                 oz::sys_cap_identify(sub0, &chk) != 0);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);

            // 2: Server attempts self-return of lent CopyRevoke cap directly
            auto r2 = oz::sys_invoke_ipc(
                oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY_REVOKE),
                ep_c, 2, 0, 0, 0, 0, oz::to_root_cptr(src_n), oz::to_root_cptr(cli_recv1));
            bool self_ret_skipped = (r2.code == 0 && r2.rsi == 0xD2ULL && !r2.has_cap &&
                                     oz::sys_cap_identify(cli_recv1, &chk) != 0);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);

            // 3: Server derives grandchild stash2 and attempts self-return
            auto r3 = oz::sys_invoke_ipc(
                oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY_REVOKE),
                ep_c, 3, 0, 0, 0, 0, oz::to_root_cptr(src_n), oz::to_root_cptr(cli_recv2));
            bool grand_ret_skipped = (r3.code == 0 && r3.rsi == 0xD3ULL && !r3.has_cap &&
                                      oz::sys_cap_identify(cli_recv2, &chk) != 0 &&
                                      oz::sys_cap_identify(stash2, &chk) != 0);

            ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);
            sec1_ok = (r1.code == 0 && r1.rsi == 0xD1ULL && stashed_gone &&
                       self_ret_skipped && grand_ret_skipped &&
                       oz::sys_cap_identify(src_n, &chk) == 0);

            oz::g_slot_allocator.free(srv_recv);
            oz::g_slot_allocator.free(stash1);
            oz::g_slot_allocator.free(stash2);
            oz::g_slot_allocator.free(cli_recv1);
            oz::g_slot_allocator.free(cli_recv2);
            oz::sys_cap_delete(sub_cn);
            oz::sys_cap_delete(src_n);
            oz::sys_cap_delete(srv_bat);
            oz::sys_cap_delete(srv_tcb);
            oz::sys_cap_delete(ep_c);
            oz::sys_cap_delete(ep_s);
        }

        // (3b) CNode ref-pass via CopyRevoke: Reply(CopyDelete) of sub-slot runs before CopyRevoke, AND copied-out child survives (§2.3 item 5)
        bool cnode_ref_ok = false;
        {
            std::uint32_t ep_c = 0, ep_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
            std::uint32_t lent_cn = oz::sys_cnode_create(oz::CAP_RAM, 4);
            std::uint32_t n3 = oz::sys_notification_create(oz::CAP_RAM);
            std::uint32_t n4 = oz::sys_notification_create(oz::CAP_RAM);
            oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Copy),
                           oz::compose_cptr(lent_cn, 3, 4), oz::to_root_cptr(n3), oz::CapRights::ALL.raw());
            oz::sys_cap_delete(n3);
            oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Copy),
                           oz::compose_cptr(lent_cn, 4, 4), oz::to_root_cptr(n4), oz::CapRights::ALL.raw());
            oz::sys_cap_delete(n4);

            std::uint32_t srv_recv = oz::g_slot_allocator.allocate_one();
            std::uint32_t stash = oz::g_slot_allocator.allocate_one();
            std::uint32_t cli_recv = oz::g_slot_allocator.allocate_one();
            g_ct_ep_srv = ep_s;
            g_ct_recv_cptr = oz::to_root_cptr(srv_recv);
            g_ct_stash_slot = stash;

            std::uint32_t srv_tcb = ktest_make_worker(ct_cnode_pass_server_worker, 0x700707000000ULL);
            std::uint32_t srv_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(srv_tcb, srv_bat);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);

            auto r1 = oz::sys_invoke_ipc(
                oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY_REVOKE),
                ep_c, 1, 0, 0, 0, 0, oz::to_root_cptr(lent_cn), oz::to_root_cptr(cli_recv));
            oz::CapInfo chk{};
            bool got_n3 = (r1.code == 0 && r1.rsi == 0xE1ULL && r1.has_cap &&
                           oz::sys_cap_identify(cli_recv, &chk) == 0 &&
                           oz::sys_cap_identify(srv_recv, &chk) != 0);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);

            auto r2 = oz::sys_invoke_ipc(
                oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY_REVOKE),
                ep_c, 2, 0, 0, 0, 0, oz::to_root_cptr(lent_cn), 0);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);

            // lent_cn cap in srv_recv was revoked, while copied-out child in stash survives!
            bool stash_survived = (oz::sys_cap_identify(srv_recv, &chk) != 0 &&
                                   oz::sys_cap_identify(stash, &chk) == 0 &&
                                   ktest_notif_signal(stash, 0x33ULL) == 0);
            cnode_ref_ok = (got_n3 && r2.code == 0 && r2.rsi == 0xE2ULL && stash_survived);

            raw_del(cli_recv);
            raw_del(stash);
            oz::g_slot_allocator.free(cli_recv);
            oz::g_slot_allocator.free(stash);
            oz::g_slot_allocator.free(srv_recv);
            oz::sys_cap_delete(lent_cn);
            oz::sys_cap_delete(srv_bat);
            oz::sys_cap_delete(srv_tcb);
            oz::sys_cap_delete(ep_c);
            oz::sys_cap_delete(ep_s);
        }

        TEST_REPORT("KTEST", "CopyRevoke security: stash/subCNode/self-return/CNode CopyDelete+ref-pass",
                    sec1_ok && cnode_ref_ok);
    }

    // 4. Self/Client TCB destruction during Reply(CopyDelete) & Server death / Queue revoke cleanup
    {
        // (4a) Server sole TCB destroyed via Reply(CopyDelete) mid-Reply
        bool srv_self_del_ok = false;
        {
            std::uint32_t ep_c = 0, ep_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
            std::uint32_t srv_tcb = ktest_make_worker(ct_self_tcb_copydelete_server_worker, 0x700708000000ULL);
            std::uint32_t srv_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(srv_tcb, srv_bat);
            g_ct_ep_srv = ep_s;
            g_ct_send_cptr = oz::to_root_cptr(srv_tcb);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);
            oz::sys_tcb_bind_sched_node(srv_tcb, 0); // Unbind so Reply(CopyDelete) drops last ref to srv_tcb

            auto r = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Call), ep_c, 1, 0, 0, 0, 0, 0, 0);
            oz::CapInfo chk{};
            srv_self_del_ok = (r.code == 0 && r.rsi == 0xDEAD5E1FULL &&
                               oz::sys_cap_identify(srv_tcb, &chk) != 0);

            oz::g_slot_allocator.free(srv_tcb);
            oz::sys_cap_delete(srv_bat);
            oz::sys_cap_delete(ep_c);
            oz::sys_cap_delete(ep_s);
        }

        // (4b) Client sole TCB cap removed via Reply(CopyDelete) stays alive via cli_bat->tcb_cslot until Revoke(cli_bat)
        bool cli_del_pin_ok = false;
        {
            std::uint32_t ep_c = 0, ep_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
            std::uint32_t hold_n = oz::sys_notification_create(oz::CAP_RAM);
            g_ct_hold_notif = hold_n;
            std::uint32_t srv_tcb = ktest_make_worker(ct_delete_client_server_worker, 0x700709000000ULL);
            std::uint32_t srv_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(srv_tcb, srv_bat);
            g_ct_ep_srv = ep_s;
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);

            std::uint32_t cli_tcb = ktest_make_worker(ct_client_call_hold_worker, 0x70070A000000ULL);
            std::uint32_t cli_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(cli_tcb, cli_bat);
            g_ct_ep_cli = ep_c;
            g_ct_send_cptr = oz::to_root_cptr(cli_tcb);
            g_ct_recv_cptr = 0; // Refuses cap -> CopyDelete deletes sole cli_tcb user cap!
            g_ct_ok = false;
            g_ct_res = -1;

            SchedResult cres = ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_bat, 50000);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);

            oz::CapInfo chk{};
            oz::SchedNodeStateInfo bat_st{};
            oz::sys_sched_node_get_state(cli_bat, &bat_st);
            bool id_gone = (oz::sys_cap_identify(cli_tcb, &chk) != 0);
            oz::sys_cap_revoke(cli_bat);
            SchedResult after_rev = ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_bat, 50000);
            cli_del_pin_ok = (cres.reason == SchedReason::BLOCKED && g_ct_ok && g_ct_res == 0 &&
                              id_gone && bat_st.has_tcb && after_rev.reason == SchedReason::ORPHANED);

            oz::g_slot_allocator.free(cli_tcb);
            oz::sys_cap_delete(cli_bat);
            oz::sys_cap_delete(srv_bat);
            oz::sys_cap_delete(srv_tcb);
            oz::sys_cap_delete(hold_n);
            oz::sys_cap_delete(ep_c);
            oz::sys_cap_delete(ep_s);
        }

        // (4c) Server destroyed mid-Call cleans client's CopyRevoke lent cap & stashed copies
        bool srv_die_revoke_ok = false;
        {
            std::uint32_t ep_c = 0, ep_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
            std::uint32_t hold_n = oz::sys_notification_create(oz::CAP_RAM);
            std::uint32_t src_n = oz::sys_notification_create(oz::CAP_RAM);
            std::uint32_t srv_recv = oz::g_slot_allocator.allocate_one();
            std::uint32_t stash = oz::g_slot_allocator.allocate_one();
            std::uint32_t cli_recv = oz::g_slot_allocator.allocate_one();

            g_ct_ep_srv = ep_s;
            g_ct_ep_cli = ep_c;
            g_ct_recv_cptr = oz::to_root_cptr(srv_recv);
            g_ct_stash_slot = stash;
            g_ct_hold_notif = hold_n;

            std::uint32_t srv_tcb = ktest_make_worker(ct_stash_and_die_server_worker, 0x70070B000000ULL);
            std::uint32_t srv_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(srv_tcb, srv_bat);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000); // Server blocks on Recv

            g_ct_send_cptr = oz::to_root_cptr(src_n);
            g_ct_recv_cptr = oz::to_root_cptr(cli_recv);
            g_ct_res = 0;
            std::uint32_t cli_tcb = ktest_make_worker(ct_client_call_refuse_cap_worker, 0x70070F000000ULL);
            std::uint32_t cli_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(cli_tcb, cli_bat);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_bat, 50000); // Client Calls with CopyRevoke -> server stashes & waits on hold_n

            oz::CapInfo chk{};
            bool stashed_during_call = (oz::sys_cap_identify(stash, &chk) == 0);
            oz::sys_cap_revoke(srv_tcb);
            oz::sys_cap_delete(srv_tcb); // Kills server mid-Call -> NO implicit COPY_REVOKE on death (Issue 0135)
            bool kept_on_death = (oz::sys_cap_identify(stash, &chk) == 0 &&
                                  oz::sys_cap_identify(srv_recv, &chk) == 0 &&
                                  oz::sys_cap_identify(cli_recv, &chk) != 0 &&
                                  oz::sys_cap_identify(src_n, &chk) == 0);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_bat, 50000);
            // Explicit Revoke on ancestor src_n reclaims reparented stash and srv_recv
            oz::sys_cap_revoke(src_n);
            bool revoked_explicitly = (oz::sys_cap_identify(stash, &chk) != 0 &&
                                       oz::sys_cap_identify(srv_recv, &chk) != 0 &&
                                       oz::sys_cap_identify(src_n, &chk) == 0);

            srv_die_revoke_ok = (stashed_during_call && kept_on_death && revoked_explicitly &&
                                 g_ct_res == oz::SYS_ERR_CANCELLED);

            oz::sys_cap_delete(srv_bat);
            oz::sys_cap_delete(cli_bat);
            oz::sys_cap_delete(cli_tcb);
            oz::g_slot_allocator.free(srv_recv);
            oz::g_slot_allocator.free(stash);
            oz::g_slot_allocator.free(cli_recv);
            oz::sys_cap_delete(src_n);
            oz::sys_cap_delete(hold_n);
            oz::sys_cap_delete(ep_c);
            oz::sys_cap_delete(ep_s);
        }

        // (4e) Parent CNode pinning race: last external ref to cli_cnode is client->ipc_send_slot during Reply
        bool pin_race_ok = false;
        {
            std::uint32_t ep_c = 0, ep_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
            std::uint32_t hold_n = oz::sys_notification_create(oz::CAP_RAM);
            std::uint32_t rep_n = oz::sys_notification_create(oz::CAP_RAM);
            std::uint32_t cli_cnode = oz::sys_cnode_create(oz::CAP_RAM, 4);
            std::uint32_t srv_recv = oz::g_slot_allocator.allocate_one();

            g_ct_ep_srv = ep_s;
            g_ct_ep_cli = ep_c;
            g_ct_recv_cptr = oz::to_root_cptr(srv_recv);
            g_ct_hold_notif = hold_n;
            g_ct_ok = false;

            std::uint32_t srv_tcb = ktest_make_worker(ct_pin_cnode_server_worker, 0x700710000000ULL);
            std::uint32_t srv_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(srv_tcb, srv_bat);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);

            g_ct_send_cptr = oz::to_root_cptr(cli_cnode);
            g_ct_recv_cptr = oz::compose_cptr(cli_cnode, 2, 4);
            g_ct_res = -1;
            std::uint32_t cli_tcb = ktest_make_worker(ct_client_call_refuse_cap_worker, 0x700711000000ULL);
            std::uint32_t cli_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(cli_tcb, cli_bat);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_bat, 50000); // Client lends cli_cnode (CopyRevoke) + Placeholder in cli_cnode[2]

            // Now delete root cap to cli_cnode; only ipc_send_slot + srv_recv remain! Set g_ct_send_cptr for server Reply
            oz::sys_cap_delete(cli_cnode);
            g_ct_send_cptr = oz::to_root_cptr(rep_n);
            ktest_notif_signal(hold_n, 1);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_bat, 50000); // srv runs on borrowed cli_bat: Reply returns cli_bat -> cli_tcb exits
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000); // srv completes & sets g_ct_ok

            pin_race_ok = (g_ct_ok && g_ct_res == 0);

            oz::g_slot_allocator.free(srv_recv);
            oz::sys_cap_delete(rep_n);
            oz::sys_cap_delete(hold_n);
            oz::sys_cap_delete(cli_bat);
            oz::sys_cap_delete(cli_tcb);
            oz::sys_cap_delete(srv_bat);
            oz::sys_cap_delete(srv_tcb);
            oz::sys_cap_delete(ep_c);
            oz::sys_cap_delete(ep_s);
        }

        // (4d) Queued send_waiter with CopyRevoke whose src_slot is externally Revoked before server Recv
        bool queue_rev_ok = false;
        {
            std::uint32_t ep_c = 0, ep_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
            std::uint32_t src_n = oz::sys_notification_create(oz::CAP_RAM);
            std::uint32_t send_copy = oz::sys_cap_mint(src_n, oz::CapRights::ALL.raw());
            std::uint32_t cli_recv = oz::g_slot_allocator.allocate_one();

            g_ct_ep_cli = ep_c;
            g_ct_send_cptr = oz::to_root_cptr(send_copy);
            g_ct_recv_cptr = oz::to_root_cptr(cli_recv);
            g_ct_res = 0;

            std::uint32_t cli_tcb = ktest_make_worker(ct_client_call_refuse_cap_worker, 0x70070C000000ULL);
            std::uint32_t cli_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(cli_tcb, cli_bat);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_bat, 50000); // Queued as send_waiter with ipc_send_slot staged under send_copy

            oz::sys_cap_revoke(src_n); // Externally revokes send_copy -> client->ipc_send_slot becomes Null!
            auto nb_r = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv, true), ep_s);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_bat, 50000);

            oz::CapInfo chk{};
            queue_rev_ok = (nb_r.code == oz::SYS_ERR_WOULDBLOCK && g_ct_res == oz::SYS_ERR_CANCELLED &&
                            oz::sys_cap_identify(cli_recv, &chk) != 0);

            oz::g_slot_allocator.free(cli_recv);
            oz::sys_cap_delete(cli_bat);
            oz::sys_cap_delete(cli_tcb);
            oz::sys_cap_delete(send_copy);
            oz::sys_cap_delete(src_n);
            oz::sys_cap_delete(ep_c);
            oz::sys_cap_delete(ep_s);
        }

        TEST_REPORT("KTEST", "Reply(CopyDelete) TCB destruction (self/client), CNode pin & queued CopyRevoke Revoke",
                    srv_self_del_ok && cli_del_pin_ok && srv_die_revoke_ok && pin_race_ok && queue_rev_ok);
    }

    // 5. IRQHandler transfer preservation & user/lib/ipc.hpp with_cap high-level helpers
    {
        // (5a) IRQHandler transferred via Call(Copy) & Reply(Copy) retains refcount
        std::uint32_t irq_cap = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x46);
        std::uint32_t ep_c = 0, ep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
        std::uint32_t srv_recv = oz::g_slot_allocator.allocate_one();
        std::uint32_t cli_recv = oz::g_slot_allocator.allocate_one();

        g_ct_ep_srv = ep_s;
        g_ct_recv_cptr = oz::to_root_cptr(srv_recv);
        std::uint32_t irq_srv_tcb = ktest_make_worker(ct_irq_roundtrip_worker, 0x70070D000000ULL);
        std::uint32_t irq_srv_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(irq_srv_tcb, irq_srv_bat);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, irq_srv_bat, 50000);

        auto irq_rep = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY),
            ep_c, 1, 0, 0, 0, 0, oz::to_root_cptr(irq_cap), oz::to_root_cptr(cli_recv));
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, irq_srv_bat, 50000);

        int irq_cfg_rc = oz::sys_irq_configure_budget(cli_recv, 50000, 0);
        bool irq_ok = (irq_cap != oz::INVALID_CAP_ID && irq_rep.code == 0 && irq_rep.has_cap &&
                       irq_cfg_rc == 0);

        raw_del(srv_recv);
        raw_del(cli_recv);
        oz::g_slot_allocator.free(srv_recv);
        oz::g_slot_allocator.free(cli_recv);
        oz::sys_cap_delete(irq_cap);
        oz::sys_cap_delete(irq_srv_bat);
        oz::sys_cap_delete(irq_srv_tcb);
        oz::sys_cap_delete(ep_c);
        oz::sys_cap_delete(ep_s);

        // (5b) oz::ipc::Request::with_cap(copy_revoke=true) + ServerReply::with_cap(copy_delete=true)
        std::uint32_t hep_c = 0, hep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &hep_c, &hep_s);
        std::uint32_t cli_notif = oz::sys_notification_create(oz::CAP_RAM);
        g_ct_ep_srv = hep_s;
        g_ct_stash_slot = 0;
        g_ct_ok = false;
        g_ct_res = -1;

        std::uint32_t hsrv_tcb = ktest_make_worker(ct_highlevel_server_worker, 0x70070E000000ULL);
        std::uint32_t hsrv_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(hsrv_tcb, hsrv_bat);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, hsrv_bat, 50000);

        oz::EndpointHandle cep = oz::EndpointHandle::from(oz::to_root_cptr(hep_c));
        oz::ipc::Request<std::uint64_t> req{};
        req.cmd = 0x77ULL;
        req.with_cap(oz::to_root_cptr(cli_notif), true /* copy_revoke */);
        auto hresp = oz::ipc::call_recv_cap<std::uint64_t, void>(cep, req);
        oz::sys_cap_revoke(hep_s); // Wake ServerLoop out of next Recv cleanly
        oz::sys_cap_delete(hep_s);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, hsrv_bat, 50000);

        std::uint64_t badge = 0;
        oz::CapInfo chk{};
        bool hl_ok = (hresp.is_ok() && hresp.value().status == 0x88ULL &&
                      hresp.value().received_cap.is_valid() && g_ct_ok && g_ct_res == 0 &&
                      oz::sys_notification_poll(cli_notif, &badge) == 0 && badge == 0x42ULL &&
                      oz::sys_cap_identify(g_ct_stash_slot, &chk) != 0);

        oz::g_slot_allocator.free(g_ct_stash_slot);
        oz::sys_cap_delete(cli_notif);
        oz::sys_cap_delete(hsrv_bat);
        oz::sys_cap_delete(hsrv_tcb);
        oz::g_slot_allocator.free(hep_c);

        TEST_REPORT("KTEST", "IRQHandler Call/Reply preservation & oz::ipc::with_cap(copy_revoke/copy_delete)",
                    irq_ok && hl_ok);
    }
}

REGISTER_TEST_SUITE("ipc/ipc_cap_transfer_semantics", run_ipc_cap_transfer_semantics_tests);

// ===========================================================================
// Issue 0134: IPC Waiter Cap Retention & Revoke Auto-Cancel Tests
// ===========================================================================

static volatile std::uint32_t g_wcr_ep = 0;
static volatile std::int64_t g_wcr_res = -999;
static volatile std::uint64_t g_wcr_val = 0;
static volatile std::uint32_t g_wcr_srv_ep = 0;
static volatile std::int64_t g_wcr_srv_res = -999;
static volatile std::uint64_t g_wcr_srv_val = 0;
static volatile std::uint64_t g_wcr_srv_reply_val = 0xCAFEULL;

static void wcr_call_worker() {
    auto res = oz::sys_invoke_ipc(
        oz::pack_ipc_ctrl(oz::Syscall::Call), g_wcr_ep, 0x1234ULL, 0x5678ULL);
    g_wcr_res = res.code;
    g_wcr_val = res.rsi;
    worker_exit();
}

static void wcr_recv_worker() {
    auto res = oz::sys_invoke_ipc(
        oz::pack_ipc_ctrl(oz::Syscall::Recv), g_wcr_ep);
    g_wcr_res = res.code;
    g_wcr_val = res.rsi;
    if (res.code == 0) {
        oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Reply), 0, 0xCAFEULL);
    }
    worker_exit();
}

static void wcr_srv_worker() {
    auto res = oz::sys_invoke_ipc(
        oz::pack_ipc_ctrl(oz::Syscall::Recv), g_wcr_srv_ep);
    g_wcr_srv_res = res.code;
    g_wcr_srv_val = res.rsi;
    if (res.code == 0) {
        oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Reply), 0, g_wcr_srv_reply_val);
    }
    worker_exit();
}

static void run_ipc_waiter_cap_retention_tests() {
    oz::sys_debug_print("\n\r--- IPC Waiter Cap Retention & Revoke Auto-Cancel (Issue 0134) Tests ---\n\r");

    // Helper: mint/copy a cap into a fresh slot
    auto copy_cap = [](std::uint32_t src) -> std::uint32_t {
        std::uint32_t dst = oz::g_slot_allocator.allocate_one();
        clear_slot(dst);
        int rc = oz::sys_cap_copy(dst, src, oz::CapRights::ALL.raw());
        return (rc == 0) ? dst : oz::INVALID_CAP_ID;
    };

    // (1) BlockedOnCall: Revoke child, parent, and RecvEndpoint ancestor cancel waiter with SYS_ERR_CANCELLED
    {
        bool ok = true;
        for (int mode = 0; mode < 3; ++mode) {
            std::uint32_t ep_c = 0, ep_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
            std::uint32_t ep_c_child = copy_cap(ep_c);
            std::uint32_t bn_s = 0, bn_r = 0;
            oz::sys_notification_create_pair(oz::CAP_RAM, &bn_s, &bn_r);

            g_wcr_ep = ep_c_child;
            g_wcr_res = -999;
            std::uint32_t wt = ktest_make_worker(wcr_call_worker, 0x701000000000ULL + static_cast<std::uint64_t>(mode) * 0x1000000ULL);
            std::uint32_t wb = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_sched_node_bind_notification(wb, bn_s, 0x55ULL, 0);
            oz::sys_tcb_bind_sched_node(wt, wb);
            std::uint64_t drain = 0;
            oz::sys_notification_poll(bn_r, &drain);

            SchedResult r_blk = ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb, 50000);
            std::uint32_t target = (mode == 0) ? ep_c_child : (mode == 1 ? ep_c : ep_s);
            int rev_rc = oz::sys_cap_revoke(target);

            std::uint64_t bn_lo = 0;
            int bn_poll = oz::sys_notification_poll(bn_r, &bn_lo);
            auto nb_recv = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Recv, true), ep_s);
            std::int64_t expected_nb = oz::SYS_ERR_WOULDBLOCK;
            SchedResult r_woke = ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb, 50000);

            oz::sys_cap_delete(wb);
            oz::sys_cap_delete(wt);
            oz::sys_cap_delete(bn_s);
            oz::sys_cap_delete(bn_r);
            oz::sys_cap_delete(ep_c_child);
            oz::sys_cap_delete(ep_c);
            oz::sys_cap_delete(ep_s);

            ok = ok && r_blk.reason == SchedReason::BLOCKED && rev_rc == 0 &&
                 bn_poll == 0 && bn_lo == 0x55ULL &&
                 nb_recv.code == expected_nb &&
                 r_woke.reason == SchedReason::ORPHANED &&
                 g_wcr_res == oz::SYS_ERR_CANCELLED;
        }
        TEST_REPORT("KTEST", "WaiterCap [1/5] BlockedOnCall revoked via child/parent/RecvEndpoint cancels with SYS_ERR_CANCELLED", ok);
    }

    // (2) BlockedOnCall: Delete parent keeps wait alive; ancestor Revoke cancels reparented waiter
    {
        // (2a) Delete ep_c_child keeps wait alive, rendezvous completes normally
        std::uint32_t ep_c = 0, ep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
        std::uint32_t ep_c_child = copy_cap(ep_c);

        g_wcr_ep = ep_c_child;
        g_wcr_res = -999;
        g_wcr_val = 0;
        std::uint32_t wt = ktest_make_worker(wcr_call_worker, 0x701003000000ULL);
        std::uint32_t wb = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(wt, wb);
        SchedResult r_blk = ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb, 50000);

        oz::sys_cap_delete(ep_c_child);
        SchedResult r_still = ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb, 50000);

        g_wcr_srv_ep = ep_s;
        g_wcr_srv_res = -999;
        g_wcr_srv_val = 0;
        g_wcr_srv_reply_val = 0xABCDULL;
        std::uint32_t st = ktest_make_worker(wcr_srv_worker, 0x70100E000000ULL);
        std::uint32_t sb = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(st, sb);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, sb, 50000);
        SchedResult r_done = ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb, 50000);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, sb, 50000);

        oz::sys_cap_delete(sb);
        oz::sys_cap_delete(st);
        oz::sys_cap_delete(wb);
        oz::sys_cap_delete(wt);
        oz::sys_cap_delete(ep_c);
        oz::sys_cap_delete(ep_s);

        bool cont_ok = (r_blk.reason == SchedReason::BLOCKED &&
                        r_still.reason == SchedReason::BLOCKED &&
                        g_wcr_srv_res == 0 && g_wcr_srv_val == 0x1234ULL &&
                        r_done.reason == SchedReason::ORPHANED &&
                        g_wcr_res == 0 && g_wcr_val == 0xABCDULL);

        // (2b) Delete ep_c_child2, then Revoke ancestor ep_c cancels reparented waiter
        std::uint32_t ep_c2 = 0, ep_s2 = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_c2, &ep_s2);
        std::uint32_t ep_c2_child = copy_cap(ep_c2);
        g_wcr_ep = ep_c2_child;
        g_wcr_res = -999;
        std::uint32_t wt2 = ktest_make_worker(wcr_call_worker, 0x701004000000ULL);
        std::uint32_t wb2 = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(wt2, wb2);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb2, 50000);
        oz::sys_cap_delete(ep_c2_child);
        int rev_anc = oz::sys_cap_revoke(ep_c2);
        SchedResult r_woke2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb2, 50000);

        oz::sys_cap_delete(wb2);
        oz::sys_cap_delete(wt2);
        oz::sys_cap_delete(ep_c2);
        oz::sys_cap_delete(ep_s2);

        TEST_REPORT("KTEST", "WaiterCap [2/5] BlockedOnCall survives parent Delete and cancels on ancestor Revoke",
                    cont_ok && rev_anc == 0 && r_woke2.reason == SchedReason::ORPHANED &&
                    g_wcr_res == oz::SYS_ERR_CANCELLED);
    }

    // (3) BlockedOnRecv: Revoke child or parent RecvEndpoint cancels waiter with SYS_ERR_CANCELLED
    {
        bool ok = true;
        for (int mode = 0; mode < 2; ++mode) {
            std::uint32_t ep_c = 0, ep_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
            std::uint32_t ep_s_child = copy_cap(ep_s);
            std::uint32_t bn_s = 0, bn_r = 0;
            oz::sys_notification_create_pair(oz::CAP_RAM, &bn_s, &bn_r);

            g_wcr_ep = ep_s_child;
            g_wcr_res = -999;
            std::uint32_t wt = ktest_make_worker(wcr_recv_worker, 0x701005000000ULL + static_cast<std::uint64_t>(mode) * 0x1000000ULL);
            std::uint32_t wb = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_sched_node_bind_notification(wb, bn_s, 0x66ULL, 0);
            oz::sys_tcb_bind_sched_node(wt, wb);
            std::uint64_t drain = 0;
            oz::sys_notification_poll(bn_r, &drain);

            SchedResult r_blk = ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb, 50000);
            int rev_rc = oz::sys_cap_revoke(mode == 0 ? ep_s_child : ep_s);

            std::uint64_t bn_lo = 0;
            int bn_poll = oz::sys_notification_poll(bn_r, &bn_lo);
            auto nb_call = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Call, true), ep_c, 1);
            std::int64_t expected_nb = (mode == 1) ? oz::SYS_ERR_INVALID_CPTR : oz::SYS_ERR_WOULDBLOCK;
            SchedResult r_woke = ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb, 50000);

            oz::sys_cap_delete(wb);
            oz::sys_cap_delete(wt);
            oz::sys_cap_delete(bn_s);
            oz::sys_cap_delete(bn_r);
            oz::sys_cap_delete(ep_s_child);
            oz::sys_cap_delete(ep_c);
            oz::sys_cap_delete(ep_s);

            ok = ok && r_blk.reason == SchedReason::BLOCKED && rev_rc == 0 &&
                 bn_poll == 0 && bn_lo == 0x66ULL &&
                 nb_call.code == expected_nb &&
                 r_woke.reason == SchedReason::ORPHANED &&
                 g_wcr_res == oz::SYS_ERR_CANCELLED;
        }
        TEST_REPORT("KTEST", "WaiterCap [3/5] BlockedOnRecv revoked via child/parent cancels with SYS_ERR_CANCELLED", ok);
    }

    // (4) BlockedOnRecv: Delete parent keeps wait alive; ancestor Revoke cancels reparented waiter
    {
        std::uint32_t ep_c = 0, ep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
        std::uint32_t ep_s_child = copy_cap(ep_s);

        g_wcr_ep = ep_s_child;
        g_wcr_res = -999;
        g_wcr_val = 0;
        std::uint32_t wt = ktest_make_worker(wcr_recv_worker, 0x701007000000ULL);
        std::uint32_t wb = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(wt, wb);
        SchedResult r_blk = ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb, 50000);

        oz::sys_cap_delete(ep_s_child);
        SchedResult r_still = ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb, 50000);
        auto cli_call = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Call, true), ep_c, 0x7777ULL);
        SchedResult r_done = ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb, 50000);

        oz::sys_cap_delete(wb);
        oz::sys_cap_delete(wt);
        oz::sys_cap_delete(ep_c);
        oz::sys_cap_delete(ep_s);

        bool cont_ok = (r_blk.reason == SchedReason::BLOCKED &&
                        r_still.reason == SchedReason::BLOCKED &&
                        cli_call.code == 0 && cli_call.rsi == 0xCAFEULL &&
                        r_done.reason == SchedReason::ORPHANED &&
                        g_wcr_res == 0 && g_wcr_val == 0x7777ULL);

        std::uint32_t ep_c2 = 0, ep_s2 = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_c2, &ep_s2);
        std::uint32_t ep_s2_child = copy_cap(ep_s2);
        g_wcr_ep = ep_s2_child;
        g_wcr_res = -999;
        std::uint32_t wt2 = ktest_make_worker(wcr_recv_worker, 0x701008000000ULL);
        std::uint32_t wb2 = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(wt2, wb2);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb2, 50000);
        oz::sys_cap_delete(ep_s2_child);
        int rev_anc = oz::sys_cap_revoke(ep_s2);
        SchedResult r_woke2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb2, 50000);

        oz::sys_cap_delete(wb2);
        oz::sys_cap_delete(wt2);
        oz::sys_cap_delete(ep_c2);
        oz::sys_cap_delete(ep_s2);

        TEST_REPORT("KTEST", "WaiterCap [4/5] BlockedOnRecv survives parent Delete and cancels on ancestor Revoke",
                    cont_ok && rev_anc == 0 && r_woke2.reason == SchedReason::ORPHANED &&
                    g_wcr_res == oz::SYS_ERR_CANCELLED);
    }

    // (5) No leak after rendezvous wake & TCBOp::CancelIPC + clean RamObject teardown
    {
        std::uint32_t test_ram = oz::sys_ram_slice(oz::CAP_RAM, 4);
        std::uint32_t ep_c = 0, ep_s = 0;
        oz::sys_endpoint_create(test_ram, &ep_c, &ep_s);
        std::uint32_t ep_c_child = copy_cap(ep_c);
        std::uint32_t ep_s_child = copy_cap(ep_s);

        std::uint32_t ep2_c = 0, ep2_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep2_c, &ep2_s);

        std::uint32_t wt = ktest_make_worker(wcr_call_worker, 0x701009000000ULL);
        std::uint32_t wb = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(wt, wb);

        // (5a) send wait -> rendezvous wake via dedicated server worker
        g_wcr_ep = ep_c_child;
        g_wcr_res = -999;
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb, 50000);
        g_wcr_srv_ep = ep_s;
        g_wcr_srv_res = -999;
        g_wcr_srv_reply_val = 0x11ULL;
        std::uint32_t st1 = ktest_make_worker(wcr_srv_worker, 0x70100F000000ULL);
        std::uint32_t sb1 = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(st1, sb1);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, sb1, 50000);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb, 50000);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, sb1, 50000);
        bool send_rdv_ok = (g_wcr_srv_res == 0 && g_wcr_res == 0 && g_wcr_val == 0x11ULL);
        oz::sys_cap_delete(sb1);
        oz::sys_cap_delete(st1);
        oz::sys_cap_delete(wb);
        oz::sys_cap_delete(wt);

        // (5b) recv wait -> rendezvous wake
        std::uint32_t wt2 = ktest_make_worker(wcr_recv_worker, 0x70100A000000ULL);
        std::uint32_t wb2 = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(wt2, wb2);
        g_wcr_ep = ep_s_child;
        g_wcr_res = -999;
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb2, 50000);
        auto c2 = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Call, true), ep_c, 0x22ULL);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb2, 50000);
        oz::sys_cap_delete(wb2);
        oz::sys_cap_delete(wt2);

        // (5c) send wait -> CancelIPC
        std::uint32_t wt3 = ktest_make_worker(wcr_call_worker, 0x70100B000000ULL);
        std::uint32_t wb3 = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(wt3, wb3);
        g_wcr_ep = ep_c_child;
        g_wcr_res = -999;
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb3, 50000);
        int cancel_s = oz::sys_tcb_cancel_ipc(wt3);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb3, 50000);
        oz::sys_cap_delete(wb3);
        oz::sys_cap_delete(wt3);

        // (5d) recv wait -> CancelIPC
        std::uint32_t wt4 = ktest_make_worker(wcr_recv_worker, 0x70100C000000ULL);
        std::uint32_t wb4 = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(wt4, wb4);
        g_wcr_ep = ep_s_child;
        g_wcr_res = -999;
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb4, 50000);
        int cancel_r = oz::sys_tcb_cancel_ipc(wt4);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb4, 50000);
        oz::sys_cap_delete(wb4);
        oz::sys_cap_delete(wt4);

        // (5e) Verify revoking old ep_c_child/ep_s_child doesn't affect an active waiter on ep2
        std::uint32_t wt5 = ktest_make_worker(wcr_call_worker, 0x70100D000000ULL);
        std::uint32_t wb5 = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(wt5, wb5);
        g_wcr_ep = ep2_c;
        g_wcr_res = -999;
        g_wcr_val = 0;
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb5, 50000);
        oz::sys_cap_revoke(ep_c_child);
        oz::sys_cap_revoke(ep_s_child);
        SchedResult ep2_still = ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb5, 50000);

        g_wcr_srv_ep = ep2_s;
        g_wcr_srv_res = -999;
        g_wcr_srv_reply_val = 0x55ULL;
        std::uint32_t st5 = ktest_make_worker(wcr_srv_worker, 0x701018000000ULL);
        std::uint32_t sb5 = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(st5, sb5);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, sb5, 50000);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb5, 50000);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, sb5, 50000);

        oz::sys_cap_delete(sb5);
        oz::sys_cap_delete(st5);
        oz::sys_cap_delete(wb5);
        oz::sys_cap_delete(wt5);
        oz::sys_cap_delete(ep2_c);
        oz::sys_cap_delete(ep2_s);
        oz::sys_cap_delete(ep_c_child);
        oz::sys_cap_delete(ep_s_child);
        oz::sys_cap_delete(ep_c);
        oz::sys_cap_delete(ep_s);
        oz::sys_cap_delete(test_ram);

        TEST_REPORT("KTEST", "WaiterCap [5/5] No leak after rendezvous/CancelIPC and clean Endpoint/RamObject teardown",
                    send_rdv_ok && c2.code == 0 &&
                    cancel_s == 0 && cancel_r == 0 &&
                    ep2_still.reason == SchedReason::BLOCKED &&
                    g_wcr_srv_res == 0 && g_wcr_res == 0 && g_wcr_val == 0x55ULL);
    }
}

REGISTER_TEST_SUITE("ipc/waiter_cap_retention", run_ipc_waiter_cap_retention_tests);

} // namespace
} // namespace oz::ktest
