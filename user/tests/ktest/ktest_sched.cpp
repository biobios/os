#include "ktest_helpers.hpp"

extern "C" {
alignas(16) std::uint8_t g_fpu_init_fxsave[512];
void fpu_clean_worker_body();
}

namespace oz::ktest {
namespace {


// =============================================================================
// 2. SchedNode Scheduling Context Tests
// =============================================================================

static volatile bool g_rebind_t1_entered = false;
static volatile bool g_rebind_t2_entered = false;
static volatile bool g_rebind_t1_resumed = false;
static std::uint32_t g_rebind_t1_tcb = 0;
static std::uint32_t g_rebind_t2_tcb = 0;
static std::uint32_t g_rebind_shared_sched = 0;

static void test_rebind_t1_thread() {
    g_rebind_t1_entered = true;
    oz::sys_tcb_bind_sched_node(g_rebind_t2_tcb, g_rebind_shared_sched);
    g_rebind_t1_resumed = true;
    worker_exit();
}

static void test_rebind_t2_thread() {
    g_rebind_t2_entered = true;
    oz::sys_tcb_bind_sched_node(g_rebind_t1_tcb, g_rebind_shared_sched);
    worker_exit();
}

static volatile bool g_zero_worker_ran = false;
static void test_zero_worker_thread() {
    g_zero_worker_ran = true;
    worker_exit();
}

static volatile bool g_abort_worker_ran = false;
static volatile int g_abort_result = 0;
static volatile std::uint32_t g_abort_ep = 0;
static void test_abort_worker_thread() {
    g_abort_worker_ran = true;
    oz::IPCMessage msg{};
    std::int64_t ret = static_cast<std::int64_t>(
        oz::sys_reply_and_recv(g_abort_ep, nullptr, &msg));
    g_abort_result = static_cast<int>(ret);
    worker_exit();
}

static volatile bool g_server_first_recv_ok = false;
static volatile std::uint32_t g_dead_client_srv_ep = 0;
static volatile std::uint32_t g_dead_client_cli_ep = 0;
static void test_orphan_server_thread() {
    oz::IPCMessage req{};
    oz::IPCMessage rep{};
    int res = oz::sys_reply_recv(g_dead_client_srv_ep, nullptr, &req);
    g_server_first_recv_ok = (res == 0);
    oz::sys_reply_recv(g_dead_client_srv_ep, &rep, &req);
    worker_exit();
}

static void test_orphan_client_thread() {
    oz::IPCMessage send_msg{};
    oz::IPCMessage recv_msg{};
    send_msg.data[0] = 0x1234;
    oz::sys_call(g_dead_client_cli_ep, &send_msg, &recv_msg);
    worker_exit();
}

static volatile bool g_pf_resolved = false;
static volatile std::uint64_t g_pf_fault_addr = 0;
static volatile bool g_pf_client_success = false;
static std::uint32_t g_pf_pager_ep = 0;
static std::uint32_t g_pf_frame_cap = 0;
static constexpr std::uint64_t FAULT_TEST_VADDR = 0x650000000000ULL;

static void test_pf_pager_thread() {
    oz::IPCMessage req{};
    oz::IPCMessage rep{};
    oz::sys_reply_recv(g_pf_pager_ep, nullptr, &req);
    g_pf_fault_addr = req.data[1];

    std::uint64_t map_vaddr = g_pf_fault_addr & ~0xFFFULL;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, g_pf_frame_cap, map_vaddr, oz::MapFrameFlags::WRITABLE, 4096);
    g_pf_resolved = true;

    oz::sys_reply_recv(g_pf_pager_ep, &rep, &req);
    worker_exit();
}

static void test_pf_client_thread() {
    volatile std::uint32_t* ptr = reinterpret_cast<volatile std::uint32_t*>(FAULT_TEST_VADDR);
    *ptr = 0xCAFEBABE;
    if (*ptr == 0xCAFEBABE) {
        g_pf_client_success = true;
    }
    worker_exit();
}

static volatile int g_irq_replenish_step = 0;
static std::uint32_t g_test_irq_notif = 0;
static std::uint32_t g_test_irq_cap = 0;
static volatile int g_test_irq_wait_res = 0;
static volatile std::uint64_t g_test_irq_wait_mask = 0;

static void test_irq_replenish_handler_entry() {
    g_irq_replenish_step = 1;
    std::uint64_t lo = 0;
    (void)oz::sys_irq_ack(g_test_irq_cap);
    g_test_irq_wait_res = oz::sys_notification_wait(g_test_irq_notif, &lo);
    g_test_irq_wait_mask = lo;
    g_irq_replenish_step = 3;
    worker_exit();
}

// Helpers for Dual SchedNode & Nonblocking IPC Tests
static volatile bool g_forced_block_ran = false;
static volatile std::uint32_t g_forced_block_ep = 0;
static void test_forced_block_worker() {
    g_forced_block_ran = true;
    oz::IPCMessage msg{};
    oz::sys_reply_and_recv(g_forced_block_ep, nullptr, &msg, 0);
    worker_exit();
}

static volatile int g_safety_guard_exit_res = 0;
static volatile std::uint32_t g_safety_srv_ep = 0;
static void test_safety_guard_worker() {
    oz::IPCMessage req{};
    oz::IPCMessage rep{};
    int res = oz::sys_reply_and_recv(g_safety_srv_ep, nullptr, &req, 0);
    if (res == 0) {
        std::int64_t exit_ret = oz::sys_tcb_bind_sched_node(current_worker_tcb_cap(), 0);
        g_safety_guard_exit_res = static_cast<int>(exit_ret);
        rep.data[0] = 0x7777;
        oz::sys_reply_and_recv(g_safety_srv_ep, &rep, nullptr, 0);
    }
    worker_exit();
}

static volatile bool g_safety_client_received_reply = false;
static volatile std::uint32_t g_safety_cli_ep = 0;
static void test_safety_guard_client() {
    oz::IPCMessage req{};
    oz::IPCMessage rep{};
    req.data[0] = 0x1111;
    if (oz::sys_call(g_safety_cli_ep, &req, &rep) && rep.data[0] == 0x7777) {
        g_safety_client_received_reply = true;
    }
    worker_exit();
}

static volatile bool g_nb_worker_ran = false;
static volatile std::uint32_t g_nb_srv_ep = 0;
static void test_nb_rpc_worker() {
    oz::IPCMessage req{};
    oz::IPCMessage rep{};
    int res = oz::sys_reply_and_recv(g_nb_srv_ep, nullptr, &req, 0);
    if (res == 0) {
        rep.data[0] = req.data[0] + 1;
        int rep_res = oz::sys_reply_and_recv(g_nb_srv_ep, &rep, &req, oz::IPC_FLAG_NONBLOCK);
        if (rep_res == oz::make_recv_phase_error(oz::SYS_ERR_WOULDBLOCK)) {
            g_nb_worker_ran = true;
        }
    }
    worker_exit();
}

static volatile bool g_nb_client_reply_ok = false;
static volatile std::uint32_t g_nb_cli_ep = 0;
static void test_nb_rpc_client() {
    oz::IPCMessage req{};
    oz::IPCMessage rep{};
    req.data[0] = 41;
    if (oz::sys_call(g_nb_cli_ep, &req, &rep) && rep.data[0] == 42) {
        g_nb_client_reply_ok = true;
    }
    worker_exit();
}

static volatile bool g_dead_cli_srv_ran = false;
static volatile std::uint32_t g_dead_cli_srv_ep = 0;
static std::uint32_t g_dead_cli_pause_notif = 0;
static void test_dead_client_nb_server() {
    oz::IPCMessage req{};
    oz::IPCMessage rep{};
    int res = oz::sys_reply_and_recv(g_dead_cli_srv_ep, nullptr, &req, 0);
    if (res == 0) {
        std::uint64_t badge = 0;
        oz::sys_notification_wait(g_dead_cli_pause_notif, &badge);
        int res2 = oz::sys_reply_and_recv(g_dead_cli_srv_ep, &rep, &req, oz::IPC_FLAG_NONBLOCK);
        if (res2 == oz::SYS_ERR_WOULDBLOCK) {
            g_dead_cli_srv_ran = true;
        }
    }
    worker_exit();
}

static volatile std::uint32_t g_dead_cli_ep = 0;
static void test_dead_client_call() {
    oz::IPCMessage req{};
    oz::IPCMessage rep{};
    req.data[0] = 0x9999;
    oz::sys_call(g_dead_cli_ep, &req, &rep);
    worker_exit();
}

static volatile bool g_call_first_cli_ok = false;
static volatile std::uint32_t g_call_first_cli_ep = 0;
static void test_call_first_client() {
    oz::IPCMessage req{};
    oz::IPCMessage rep{};
    req.data[0] = 100;
    if (oz::sys_call(g_call_first_cli_ep, &req, &rep) && rep.data[0] == 200) {
        g_call_first_cli_ok = true;
    }
    worker_exit();
}

static volatile bool g_call_first_srv_ran = false;
static volatile std::uint32_t g_call_first_srv_ep = 0;
static void test_call_first_server() {
    oz::IPCMessage req{};
    oz::IPCMessage rep{};
    int res = oz::sys_reply_and_recv(g_call_first_srv_ep, nullptr, &req, 0);
    if (res == 0) {
        g_call_first_srv_ran = true;
        rep.data[0] = req.data[0] + 100;
        oz::sys_reply_and_recv(g_call_first_srv_ep, &rep, nullptr, 0);
    }
    worker_exit();
}

static volatile std::uint32_t g_nested_srv_c_ep = 0;
static volatile std::uint32_t g_nested_call_c_ep = 0;
static volatile std::uint32_t g_nested_srv_b_ep = 0;
static volatile std::uint32_t g_nested_call_b_ep = 0;
static void test_nested_server_c() {
    oz::IPCMessage req{};
    oz::IPCMessage rep{};
    int res = oz::sys_reply_and_recv(g_nested_srv_c_ep, nullptr, &req, 0);
    if (res == 0) {
        rep.data[0] = req.data[0] * 10;
        oz::sys_reply_and_recv(g_nested_srv_c_ep, &rep, nullptr, 0);
    }
    worker_exit();
}

static void test_nested_server_b() {
    oz::IPCMessage req{};
    oz::IPCMessage rep{};
    int res = oz::sys_reply_and_recv(g_nested_srv_b_ep, nullptr, &req, 0);
    if (res == 0) {
        oz::IPCMessage c_req{};
        oz::IPCMessage c_rep{};
        c_req.data[0] = 20;
        oz::sys_call(g_nested_call_c_ep, &c_req, &c_rep);
        rep.data[0] = req.data[0] + c_rep.data[0];
        oz::sys_reply_and_recv(g_nested_srv_b_ep, &rep, nullptr, 0);
    }
    worker_exit();
}

static volatile std::uint64_t g_nested_client_res = 0;
static void test_nested_client_a() {
    oz::IPCMessage req{};
    oz::IPCMessage rep{};
    req.data[0] = 10;
    if (oz::sys_call(g_nested_call_b_ep, &req, &rep)) {
        g_nested_client_res = rep.data[0];
    }
    worker_exit();
}

// -----------------------------------------------------------------------------
// Hierarchical Cartesian Scheduling Test Helpers
// -----------------------------------------------------------------------------
static volatile int g_h_explicit_counter = 0;
static std::uint32_t g_h_explicit_pause_notif = 0;
static void test_h_explicit_worker() {
    g_h_explicit_counter = 1;
    std::uint64_t badge = 0;
    oz::sys_notification_wait(g_h_explicit_pause_notif, &badge);
    g_h_explicit_counter = 2;
    worker_exit();
}

static volatile int g_h_deadlock_res = 0;
static std::uint32_t g_h_parent_sched = 0;
static std::uint32_t g_h_deadlock_child_sched = 0;
static void test_h_deadlock_child() {
    SchedResult res = ktest_switch(g_h_deadlock_child_sched, g_h_parent_sched, 10000);
    g_h_deadlock_res = static_cast<int>(res.reason);
    worker_exit();
}
static void test_h_deadlock_parent() {
    std::uint32_t c_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t c_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    std::uint64_t c_stack_top = 0x7000d8000000ULL + 16384;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, c_stack, 0x7000d8000000ULL, 0x03, 16384);
    ktest_tcb_configure(c_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(test_h_deadlock_child), c_stack_top);
    std::uint32_t c_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    g_h_deadlock_child_sched = c_sched;
    oz::sys_tcb_bind_sched_node(c_tcb, c_sched);

    ktest_switch(g_h_parent_sched, c_sched, 50000);
    worker_exit();
}

static volatile bool g_h_worker_started = false;
static volatile bool g_h_timeout_occurred = false;
static volatile bool g_h_worker_resumed = false;
static volatile bool g_h_subsched_finished = false;
static std::uint32_t g_h_worker_sched = 0;
static std::uint32_t g_h_sub_sched = 0;

static void test_h_worker_thread() {
    g_h_worker_started = true;
    while (!g_h_timeout_occurred) {
        __asm__ volatile("pause");
    }
    g_h_worker_resumed = true;
    worker_exit();
}

static void test_h_subsched_thread() {
    ktest_switch(g_h_sub_sched, g_h_worker_sched, 200000);
    g_h_subsched_finished = true;
    worker_exit();
}

static void test_h_crash_worker() {
    *reinterpret_cast<volatile int*>(0xdead0000ULL) = 42;
    worker_exit();
}

static void run_sched_scheduling_tests() {
    oz::sys_debug_print("\n\r--- 2. SchedNode Scheduling Context Tests ---\n\r");

    // 1. Rebind-and-Switch cooperative thread switching
    g_rebind_shared_sched = oz::sys_sched_node_create(oz::CAP_RAM);

    g_rebind_t1_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t t1_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    std::uint64_t t1_stack_top = 0x700000000000ULL + 16384;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, t1_stack, 0x700000000000ULL, 0x03, 16384);
    ktest_tcb_configure(g_rebind_t1_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(test_rebind_t1_thread), t1_stack_top);

    g_rebind_t2_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t t2_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    std::uint64_t t2_stack_top = 0x700008000000ULL + 16384;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, t2_stack, 0x700008000000ULL, 0x03, 16384);
    ktest_tcb_configure(g_rebind_t2_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(test_rebind_t2_thread), t2_stack_top);

    g_rebind_t1_entered = false;
    g_rebind_t2_entered = false;
    g_rebind_t1_resumed = false;

    oz::sys_tcb_bind_sched_node(g_rebind_t1_tcb, g_rebind_shared_sched);
    SchedResult res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, g_rebind_shared_sched, 100000);
    bool rebind_ok = (g_rebind_t1_entered && g_rebind_t2_entered && g_rebind_t1_resumed &&
                      (res.reason == SchedReason::ORPHANED));
    TEST_REPORT("KTEST", "Rebind-and-Switch cooperative thread switching", rebind_ok);

    // 2. Test budget == 0 Notification Wakeup + sys_sched_node_switch Replenishment
    std::uint32_t zero_notif = oz::sys_notification_create(oz::CAP_RAM);
    std::uint32_t zero_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    static constexpr std::uint64_t ZERO_BADGE = (1ULL << 8);
    ktest_bind_sched_node_notif(zero_sched, zero_notif, ZERO_BADGE);

    std::uint32_t zero_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t zero_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    std::uint64_t zero_stack_top = 0x700010000000ULL + 16384;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, zero_stack, 0x700010000000ULL, 0x03, 16384);
    ktest_tcb_configure(zero_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(test_zero_worker_thread), zero_stack_top);

    oz::sys_tcb_bind_sched_node(zero_tcb, zero_sched);
    SchedResult zres = ktest_switch(oz::CAP_ROOT_SCHED_NODE, zero_sched);

    std::uint64_t polled_badge = 0;
    bool notif_received = (oz::sys_notification_poll(zero_notif, &polled_badge) == 0 && (polled_badge & ZERO_BADGE));
    bool budget_wakeup_ok = (!g_zero_worker_ran && zres.reason == SchedReason::TIMEOUT && notif_received);
    TEST_REPORT("KTEST", "budget == 0 Notification wakeup", budget_wakeup_ok);

    zres = ktest_switch(oz::CAP_ROOT_SCHED_NODE, zero_sched, 50000);
    bool replenish_ok = (g_zero_worker_ran &&
                         (zres.reason == SchedReason::ORPHANED));
    TEST_REPORT("KTEST", "sys_sched_node_switch quantum replenishment and execution", replenish_ok);

    // 3. Test Orthogonal BindSchedNode & CancelIPC (BindSchedNode must NOT cancel IPC)
    std::uint32_t abort_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t abort_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    std::uint64_t abort_stack_top = 0x700020000000ULL + 16384;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, abort_stack, 0x700020000000ULL, 0x03, 16384);
    ktest_tcb_configure(abort_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(test_abort_worker_thread), abort_stack_top);

    std::uint32_t ep_a0 = oz::INVALID_CAP_ID, ep_a1 = oz::INVALID_CAP_ID;
    oz::sys_endpoint_create(oz::CAP_RAM, &ep_a0, &ep_a1);
    g_abort_ep = ep_a1;

    std::uint32_t abort_sched1 = oz::sys_sched_node_create(oz::CAP_RAM);
    oz::sys_tcb_bind_sched_node(abort_tcb, abort_sched1);

    g_abort_worker_ran = false;
    g_abort_result = 0;
    res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, abort_sched1, 50000);
    bool blocked_in_ipc = (g_abort_worker_ran && res.reason == SchedReason::BLOCKED);

    std::uint32_t rescue_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    int bind_res = oz::sys_tcb_bind_sched_node(abort_tcb, rescue_sched);
    SchedResult blocked_res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, rescue_sched, 50000);
    bool preserved_ipc = (bind_res == 0 && blocked_res.reason == SchedReason::BLOCKED && g_abort_result == 0);

    int cancel_res = oz::sys_tcb_cancel_ipc(abort_tcb);
    res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, rescue_sched, 50000);
    bool abort_ipc_ok = (blocked_in_ipc && preserved_ipc && cancel_res == 0 &&
                         g_abort_result == oz::SYS_ERR_CANCELLED &&
                         (res.reason == SchedReason::ORPHANED));
    TEST_REPORT("KTEST", "Orthogonal BindSchedNode + explicit CancelIPC (SYS_ERR_CANCELLED)", abort_ipc_ok);

    oz::sys_cap_delete(ep_a0);
    oz::sys_cap_delete(ep_a1);

    // 4. Test Dead Client Silent Drop on sys_reply_recv & SchedReason::ORPHANED
    std::uint32_t orphan_srv_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t orphan_srv_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    std::uint64_t orphan_srv_stack_top = 0x700030000000ULL + 16384;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, orphan_srv_stack, 0x700030000000ULL, 0x03, 16384);
    ktest_tcb_configure(orphan_srv_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(test_orphan_server_thread), orphan_srv_stack_top);

    std::uint32_t orphan_cli_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t orphan_cli_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    std::uint64_t orphan_cli_stack_top = 0x700038000000ULL + 16384;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, orphan_cli_stack, 0x700038000000ULL, 0x03, 16384);
    ktest_tcb_configure(orphan_cli_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(test_orphan_client_thread), orphan_cli_stack_top);

    std::uint32_t ep_s = oz::INVALID_CAP_ID, ep_c = oz::INVALID_CAP_ID;
    oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
    g_dead_client_srv_ep = ep_s;
    g_dead_client_cli_ep = ep_c;

    // Start server first with a temporary sched so it enters sys_reply_recv
    std::uint32_t srv_init_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    oz::sys_tcb_bind_sched_node(orphan_srv_tcb, srv_init_sched);
    res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_init_sched, 50000);

    // Now dispatch client with client_sched
    std::uint32_t client_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    oz::sys_tcb_bind_sched_node(orphan_cli_tcb, client_sched);

    g_server_first_recv_ok = false;
    res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, client_sched, 100000);
    bool dead_client_ok = (g_server_first_recv_ok && res.reason == SchedReason::ORPHANED);
    TEST_REPORT("KTEST", "Dead Client Silent Drop & SchedReason::ORPHANED", dead_client_ok);

    oz::sys_cap_delete(ep_s);
    oz::sys_cap_delete(ep_c);

    // 5. Test Fault IPC: Page Fault Resolution
    std::uint32_t pf_pager_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t pf_pager_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    std::uint64_t pf_pager_stack_top = 0x700040000000ULL + 16384;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, pf_pager_stack, 0x700040000000ULL, 0x03, 16384);
    ktest_tcb_configure(pf_pager_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(test_pf_pager_thread), pf_pager_stack_top);

    std::uint32_t pf_client_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t pf_client_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    std::uint64_t pf_client_stack_top = 0x700048000000ULL + 16384;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, pf_client_stack, 0x700048000000ULL, 0x03, 16384);
    ktest_tcb_configure(pf_client_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(test_pf_client_thread), pf_client_stack_top);

    std::uint32_t ep_f = oz::INVALID_CAP_ID, ep_p = oz::INVALID_CAP_ID;
    oz::sys_endpoint_create(oz::CAP_RAM, &ep_f, &ep_p);
    g_pf_pager_ep = ep_p;
    g_pf_frame_cap = oz::sys_frame_alloc(oz::CAP_RAM, 1);
    oz::sys_tcb_set_fault_endpoint(pf_client_tcb, ep_f);

    // Initial switch to pager so it enters sys_reply_recv
    std::uint32_t pager_init_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    oz::sys_tcb_bind_sched_node(pf_pager_tcb, pager_init_sched);
    res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, pager_init_sched, 50000);

    // Now give client a sched and dispatch client
    std::uint32_t pf_client_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    oz::sys_tcb_bind_sched_node(pf_client_tcb, pf_client_sched);

    g_pf_resolved = false;
    g_pf_fault_addr = 0;
    g_pf_client_success = false;

    res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, pf_client_sched, 100000);
    bool pf_ok = (g_pf_resolved && g_pf_fault_addr == FAULT_TEST_VADDR && g_pf_client_success &&
                  (res.reason == SchedReason::ORPHANED));
    TEST_REPORT("KTEST", "Fault IPC Page Fault Resolution", pf_ok);

    oz::sys_cap_delete(ep_f);
    oz::sys_cap_delete(ep_p);
    oz::sys_cap_delete(g_pf_frame_cap);

    // 6. Test IRQHandler & Boot CAP_IRQ_CNODE / Notification Lifecycle (Issue 0120)
    std::uint32_t dummy_irq = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x45);
    std::uint32_t dummy_notif = oz::sys_notification_create(oz::CAP_RAM);
    int dummy_unreg_ack = oz::sys_irq_ack(dummy_irq);
    int dummy_set_n = ktest_bind_irq_notif(dummy_irq, dummy_notif, 0x45ULL);
    int dummy_cfg_ok = oz::sys_irq_configure_budget(dummy_irq, 50000, 0);
    TEST_REPORT("KTEST", "Acquire IRQHandler from CAP_IRQ_CNODE, Ack guard & configure Notification",
                dummy_irq != oz::INVALID_CAP_ID && dummy_notif != oz::INVALID_CAP_ID &&
                dummy_unreg_ack == oz::SYS_ERR_INVALID && dummy_set_n == 0 && dummy_cfg_ok == 0);

    // Configure thread with own_sched and wait on IRQ event Notification
    std::uint32_t ithread = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t istack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    std::uint64_t istack_top = 0x700050000000ULL + 16384;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, istack, 0x700050000000ULL, 0x03, 16384);
    g_test_irq_notif = dummy_notif;
    g_test_irq_cap = dummy_irq;
    g_test_irq_wait_res = -1;
    g_test_irq_wait_mask = 0;
    ktest_tcb_configure(ithread, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(test_irq_replenish_handler_entry), istack_top);

    std::uint32_t own_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    oz::sys_tcb_bind_sched_node(ithread, own_sched);

    g_irq_replenish_step = 0;
    SchedResult ires = ktest_switch(oz::CAP_ROOT_SCHED_NODE, own_sched, 50000);
    bool irq_resv_ok = (g_irq_replenish_step == 1 && ires.reason == SchedReason::BLOCKED);
    TEST_REPORT("KTEST", "Thread Notification::Wait on IRQ initial block", irq_resv_ok);

    ires = ktest_switch(oz::CAP_ROOT_SCHED_NODE, own_sched, 50000);
    bool irq_blocked_ok = (g_irq_replenish_step == 1 && ires.reason == SchedReason::BLOCKED);
    TEST_REPORT("KTEST", "Thread remains blocked until IRQ event/trigger", irq_blocked_ok);

    int trig_ret = oz::sys_irq_trigger(dummy_irq);
    ires = ktest_switch(oz::CAP_ROOT_SCHED_NODE, own_sched, 50000);
    bool irq_complete_ok = (trig_ret == 0 && g_irq_replenish_step == 3 &&
                            g_test_irq_wait_res == 0 && g_test_irq_wait_mask == 0x45ULL &&
                            ires.reason == SchedReason::ORPHANED);
    TEST_REPORT("KTEST", "Thread unblocked with event mask on IRQ Trigger", irq_complete_ok);
    oz::sys_cap_delete(dummy_irq);
    oz::sys_cap_delete(dummy_notif);
    oz::sys_cap_delete(ithread);
    oz::sys_cap_delete(own_sched);
}

REGISTER_TEST_SUITE("sched/sched_scheduling", run_sched_scheduling_tests);


// =============================================================================
// 3. Dual SchedNode & Nonblocking IPC Tests
// =============================================================================
static void run_dual_sched_nonblocking_ipc_tests() {
    oz::sys_debug_print("\n\r--- 3. Dual SchedNode & Nonblocking IPC Tests ---\n\r");

    // 1. ChannelMode combination validation & rejection
    std::uint32_t ep0 = 0, ep1 = 0;
    bool m_bb = oz::sys_endpoint_create(oz::CAP_RAM, &ep0, &ep1, oz::ChannelMode::BLOCKING, oz::ChannelMode::BLOCKING);
    if (m_bb) { oz::sys_cap_delete(ep0); oz::sys_cap_delete(ep1); }

    bool m_rb = oz::sys_endpoint_create(oz::CAP_RAM, &ep0, &ep1, static_cast<oz::ChannelMode>(1), oz::ChannelMode::BLOCKING);
    if (m_rb) { oz::sys_cap_delete(ep0); oz::sys_cap_delete(ep1); }

    bool m_sb = oz::sys_endpoint_create(oz::CAP_RAM, &ep0, &ep1, oz::ChannelMode::CALL_NONBLOCK, oz::ChannelMode::BLOCKING);
    if (m_sb) { oz::sys_cap_delete(ep0); oz::sys_cap_delete(ep1); }

    bool m_bc = oz::sys_endpoint_create(oz::CAP_RAM, &ep0, &ep1, oz::ChannelMode::BLOCKING, oz::ChannelMode::CALL_NONBLOCK);
    if (m_bc) { oz::sys_cap_delete(ep0); oz::sys_cap_delete(ep1); }

    bool m_rr = oz::sys_endpoint_create(oz::CAP_RAM, &ep0, &ep1, static_cast<oz::ChannelMode>(1), static_cast<oz::ChannelMode>(1));
    bool m_ss = oz::sys_endpoint_create(oz::CAP_RAM, &ep0, &ep1, oz::ChannelMode::CALL_NONBLOCK, oz::ChannelMode::CALL_NONBLOCK);
    bool m_inv = oz::sys_endpoint_create(oz::CAP_RAM, &ep0, &ep1, static_cast<oz::ChannelMode>(99), oz::ChannelMode::BLOCKING);

    bool mode_val_ok = (m_bb && !m_rb && m_sb && m_bc && !m_rr && !m_ss && !m_inv);
    TEST_REPORT("KTEST", "ChannelMode combination validation & rejection", mode_val_ok);

    // 2. Clean state nonblocking receive (Matrix No. 3)
    std::uint32_t nb_r0 = 0, nb_r1 = 0;
    oz::sys_endpoint_create(oz::CAP_RAM, &nb_r0, &nb_r1, oz::ChannelMode::BLOCKING, oz::ChannelMode::BLOCKING);
    oz::IPCMessage dummy_recv{};
    int nb_recv_res = oz::sys_reply_and_recv(nb_r1, nullptr, &dummy_recv, oz::IPC_FLAG_NONBLOCK);
    bool nb_recv_ok = (nb_recv_res == oz::SYS_ERR_WOULDBLOCK);
    TEST_REPORT("KTEST", "Clean state nonblocking receive (SYS_ERR_WOULDBLOCK)", nb_recv_ok);
    oz::sys_cap_delete(nb_r0);
    oz::sys_cap_delete(nb_r1);

    // 3. Nonblocking call without receiver (CALL_NONBLOCK)
    std::uint32_t nb_s0 = 0, nb_s1 = 0;
    oz::sys_endpoint_create(oz::CAP_RAM, &nb_s0, &nb_s1, oz::ChannelMode::CALL_NONBLOCK, oz::ChannelMode::BLOCKING);
    oz::IPCMessage nb_smsg{};
    oz::IPCMessage nb_srep{};
    int nb_send_res = oz::sys_call_ext(nb_s0, &nb_smsg, &nb_srep, oz::IPC_FLAG_NONBLOCK);
    bool nb_send_ok = (nb_send_res == oz::SYS_ERR_WOULDBLOCK);
    TEST_REPORT("KTEST", "Nonblocking call without receiver (SYS_ERR_WOULDBLOCK)", nb_send_ok);
    oz::sys_cap_delete(nb_s0);
    oz::sys_cap_delete(nb_s1);

    // 4. Default blocking on nonblocking endpoint without IPC_FLAG_NONBLOCK
    std::uint32_t fb_ep0 = 0, fb_ep1 = 0;
    oz::sys_endpoint_create(oz::CAP_RAM, &fb_ep0, &fb_ep1, oz::ChannelMode::BLOCKING, oz::ChannelMode::BLOCKING);
    g_forced_block_ep = fb_ep1;

    std::uint32_t fb_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t fb_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    std::uint64_t fb_stack_top = 0x700070000000ULL + 16384;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, fb_stack, 0x700070000000ULL, 0x03, 16384);
    ktest_tcb_configure(fb_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(test_forced_block_worker), fb_stack_top);

    std::uint32_t fb_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    oz::sys_tcb_bind_sched_node(fb_tcb, fb_sched);

    g_forced_block_ran = false;
    SchedResult fb_res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, fb_sched, 50000);
    bool fb_ok = (g_forced_block_ran && fb_res.reason == SchedReason::BLOCKED);
    TEST_REPORT("KTEST", "Default blocking without IPC_FLAG_NONBLOCK on nonblocking endpoint", fb_ok);

    oz::sys_cap_delete(fb_ep0);
    oz::sys_cap_delete(fb_ep1);
    oz::sys_cap_delete(fb_tcb);
    oz::sys_cap_delete(fb_sched);

    // 5. Safety guard: sys_tcb_bind_sched_node(0) rejected while holding borrowed_sched
    std::uint32_t sg_ep0 = 0, sg_ep1 = 0;
    oz::sys_endpoint_create(oz::CAP_RAM, &sg_ep0, &sg_ep1);
    g_safety_srv_ep = sg_ep1;

    std::uint32_t sg_srv_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t sg_srv_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    std::uint64_t sg_srv_stack_top = 0x700078000000ULL + 16384;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, sg_srv_stack, 0x700078000000ULL, 0x03, 16384);
    ktest_tcb_configure(sg_srv_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(test_safety_guard_worker), sg_srv_stack_top);

    std::uint32_t sg_init_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    oz::sys_tcb_bind_sched_node(sg_srv_tcb, sg_init_sched);
    ktest_switch(oz::CAP_ROOT_SCHED_NODE, sg_init_sched, 50000);
    oz::sys_tcb_unbind_sched_node(sg_srv_tcb);
    oz::sys_cap_delete(sg_init_sched);

    g_safety_cli_ep = sg_ep0;
    std::uint32_t sg_cli_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t sg_cli_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    std::uint64_t sg_cli_stack_top = 0x700080000000ULL + 16384;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, sg_cli_stack, 0x700080000000ULL, 0x03, 16384);
    ktest_tcb_configure(sg_cli_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(test_safety_guard_client), sg_cli_stack_top);

    std::uint32_t sg_cli_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    oz::sys_tcb_bind_sched_node(sg_cli_tcb, sg_cli_sched);

    g_safety_guard_exit_res = -1;
    g_safety_client_received_reply = false;
    ktest_switch(oz::CAP_ROOT_SCHED_NODE, sg_cli_sched, 100000);
    bool sg_ok = (g_safety_guard_exit_res == 0 && g_safety_client_received_reply);
    TEST_REPORT("KTEST", "Safety guard: bind_sched_node(0) preserves borrowed_sched", sg_ok);

    oz::sys_cap_delete(sg_ep0);
    oz::sys_cap_delete(sg_ep1);
    oz::sys_cap_delete(sg_srv_tcb);
    oz::sys_cap_delete(sg_cli_tcb);
    oz::sys_cap_delete(sg_cli_sched);

    // 6. Dual SchedNode RPC completion & Notification (Matrix No. 6 / Section 5.1)
    std::uint32_t nb6_s = 0, nb6_c = 0;
    oz::sys_endpoint_create(oz::CAP_RAM, &nb6_c, &nb6_s, oz::ChannelMode::BLOCKING, oz::ChannelMode::BLOCKING);
    g_nb_srv_ep = nb6_s;

    std::uint32_t nb6_srv_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t nb6_srv_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    std::uint64_t nb6_srv_stack_top = 0x700088000000ULL + 16384;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, nb6_srv_stack, 0x700088000000ULL, 0x03, 16384);
    ktest_tcb_configure(nb6_srv_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(test_nb_rpc_worker), nb6_srv_stack_top);

    std::uint32_t nb6_own_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    std::uint32_t nb6_notif = oz::sys_notification_create(oz::CAP_RAM);
    static constexpr std::uint64_t BADGE_NB6 = 0xBEEF;
    ktest_bind_sched_node_notif(nb6_own_sched, nb6_notif, BADGE_NB6);
    oz::sys_tcb_bind_sched_node(nb6_srv_tcb, nb6_own_sched);

    SchedResult nb6_init_res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, nb6_own_sched, 50000);
    bool srv_blocked = (nb6_init_res.reason == SchedReason::BLOCKED);

    g_nb_cli_ep = nb6_c;
    std::uint32_t nb6_cli_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t nb6_cli_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    std::uint64_t nb6_cli_stack_top = 0x700090000000ULL + 16384;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, nb6_cli_stack, 0x700090000000ULL, 0x03, 16384);
    ktest_tcb_configure(nb6_cli_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(test_nb_rpc_client), nb6_cli_stack_top);

    std::uint32_t nb6_cli_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    oz::sys_tcb_bind_sched_node(nb6_cli_tcb, nb6_cli_sched);

    g_nb_client_reply_ok = false;
    ktest_switch(oz::CAP_ROOT_SCHED_NODE, nb6_cli_sched, 100000);

    std::uint64_t notif_val = 0;
    bool notif_ok = (oz::sys_notification_poll(nb6_notif, &notif_val) == 0 && notif_val == BADGE_NB6);

    SchedResult nb6_srv_res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, nb6_own_sched, 50000);

    bool test6_ok = (srv_blocked && g_nb_client_reply_ok && notif_ok && (nb6_srv_res.reason == SchedReason::ORPHANED));
    TEST_REPORT("KTEST", "Dual SchedNode RPC completion Notification & resume (SYS_ERR_WOULDBLOCK)", test6_ok);

    oz::sys_cap_delete(nb6_s);
    oz::sys_cap_delete(nb6_c);
    oz::sys_cap_delete(nb6_srv_tcb);
    oz::sys_cap_delete(nb6_cli_tcb);
    oz::sys_cap_delete(nb6_own_sched);
    oz::sys_cap_delete(nb6_cli_sched);
    oz::sys_cap_delete(nb6_notif);

    // 7. Dead client with Dual SchedNode & Notification wakeup (Matrix No. 10-D / Section 5.2)
    std::uint32_t dead_s = 0, dead_c = 0;
    oz::sys_endpoint_create(oz::CAP_RAM, &dead_c, &dead_s, oz::ChannelMode::BLOCKING, oz::ChannelMode::BLOCKING);
    g_dead_cli_srv_ep = dead_s;

    std::uint32_t dead_srv_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t dead_srv_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    std::uint64_t dead_srv_stack_top = 0x700098000000ULL + 16384;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, dead_srv_stack, 0x700098000000ULL, 0x03, 16384);
    ktest_tcb_configure(dead_srv_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(test_dead_client_nb_server), dead_srv_stack_top);

    std::uint32_t dead_own_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    std::uint32_t dead_notif = oz::sys_notification_create(oz::CAP_RAM);
    static constexpr std::uint64_t BADGE_DEAD = 0xDEAD;
    ktest_bind_sched_node_notif(dead_own_sched, dead_notif, BADGE_DEAD);
    oz::sys_tcb_bind_sched_node(dead_srv_tcb, dead_own_sched);

    ktest_switch(oz::CAP_ROOT_SCHED_NODE, dead_own_sched, 50000);

    g_dead_cli_ep = dead_c;
    std::uint32_t dead_cli_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t dead_cli_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    std::uint64_t dead_cli_stack_top = 0x7000A0000000ULL + 16384;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, dead_cli_stack, 0x7000A0000000ULL, 0x03, 16384);
    ktest_tcb_configure(dead_cli_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(test_dead_client_call), dead_cli_stack_top);

    std::uint32_t dead_cli_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    oz::sys_tcb_bind_sched_node(dead_cli_tcb, dead_cli_sched);
    g_dead_cli_pause_notif = oz::sys_notification_create(oz::CAP_RAM);

    SchedResult d_res1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, dead_cli_sched, 100000);
    bool srv_paused = (d_res1.reason == SchedReason::BLOCKED);

    oz::sys_cap_revoke(dead_cli_tcb);
    oz::sys_cap_delete(dead_cli_tcb);
    ktest_notif_signal(g_dead_cli_pause_notif, 1);

    SchedResult d_res2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, dead_cli_sched);
    bool orphaned_detected = (d_res2.reason == SchedReason::ORPHANED);

    std::uint64_t dead_notif_val = 0;
    bool dead_notif_ok = (oz::sys_notification_poll(dead_notif, &dead_notif_val) == 0 && dead_notif_val == BADGE_DEAD);

    g_dead_cli_srv_ran = false;
    ktest_switch(oz::CAP_ROOT_SCHED_NODE, dead_own_sched, 50000);

    bool test7_ok = (srv_paused && orphaned_detected && dead_notif_ok && g_dead_cli_srv_ran);
    TEST_REPORT("KTEST", "Dead client ORPHANED detection & own_sched Notification recovery", test7_ok);

    oz::sys_cap_delete(g_dead_cli_pause_notif);
    g_dead_cli_pause_notif = 0;
    oz::sys_cap_delete(dead_s);
    oz::sys_cap_delete(dead_c);
    oz::sys_cap_delete(dead_srv_tcb);
    oz::sys_cap_delete(dead_own_sched);
    oz::sys_cap_delete(dead_cli_sched);
    oz::sys_cap_delete(dead_notif);

    // 8. Nested RPC (多段呼び出し / Section 2.4)
    std::uint32_t n_c_s = 0, n_c_c = 0;
    oz::sys_endpoint_create(oz::CAP_RAM, &n_c_c, &n_c_s);
    g_nested_srv_c_ep = n_c_s;
    g_nested_call_c_ep = n_c_c;

    std::uint32_t n_b_s = 0, n_b_c = 0;
    oz::sys_endpoint_create(oz::CAP_RAM, &n_b_c, &n_b_s);
    g_nested_srv_b_ep = n_b_s;
    g_nested_call_b_ep = n_b_c;

    std::uint32_t srv_c_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t srv_c_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    std::uint64_t srv_c_stack_top = 0x7000A8000000ULL + 16384;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, srv_c_stack, 0x7000A8000000ULL, 0x03, 16384);
    ktest_tcb_configure(srv_c_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(test_nested_server_c), srv_c_stack_top);

    std::uint32_t srv_c_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    oz::sys_tcb_bind_sched_node(srv_c_tcb, srv_c_sched);
    ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_c_sched, 50000);
    oz::sys_tcb_unbind_sched_node(srv_c_tcb);
    oz::sys_cap_delete(srv_c_sched);

    std::uint32_t srv_b_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t srv_b_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    std::uint64_t srv_b_stack_top = 0x7000B0000000ULL + 16384;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, srv_b_stack, 0x7000B0000000ULL, 0x03, 16384);
    ktest_tcb_configure(srv_b_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(test_nested_server_b), srv_b_stack_top);

    std::uint32_t srv_b_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    oz::sys_tcb_bind_sched_node(srv_b_tcb, srv_b_sched);
    ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_b_sched, 50000);
    oz::sys_tcb_unbind_sched_node(srv_b_tcb);
    oz::sys_cap_delete(srv_b_sched);

    std::uint32_t cli_a_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t cli_a_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    std::uint64_t cli_a_stack_top = 0x7000B8000000ULL + 16384;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, cli_a_stack, 0x7000B8000000ULL, 0x03, 16384);
    ktest_tcb_configure(cli_a_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(test_nested_client_a), cli_a_stack_top);

    std::uint32_t cli_a_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    oz::sys_tcb_bind_sched_node(cli_a_tcb, cli_a_sched);

    g_nested_client_res = 0;
    ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_a_sched, 100000);
    bool nested_ok = (g_nested_client_res == 210);
    TEST_REPORT("KTEST", "Nested RPC multi-hop sched propagation & distributed unwinding", nested_ok);

    oz::sys_cap_delete(n_c_s);
    oz::sys_cap_delete(n_c_c);
    oz::sys_cap_delete(n_b_s);
    oz::sys_cap_delete(n_b_c);
    oz::sys_cap_delete(srv_c_tcb);
    oz::sys_cap_delete(srv_b_tcb);
    oz::sys_cap_delete(cli_a_tcb);
    oz::sys_cap_delete(cli_a_sched);

    // 9. Call 先行受信 & スケジューラ協調ディスパッチ (Matrix No. 1 / Section 3.1, 4.3)
    std::uint32_t cf_s = 0, cf_c = 0;
    oz::sys_endpoint_create(oz::CAP_RAM, &cf_c, &cf_s, oz::ChannelMode::BLOCKING, oz::ChannelMode::BLOCKING);
    g_call_first_srv_ep = cf_s;
    g_call_first_cli_ep = cf_c;

    std::uint32_t cf_cli_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t cf_cli_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    std::uint64_t cf_cli_stack_top = 0x7000C0000000ULL + 16384;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, cf_cli_stack, 0x7000C0000000ULL, 0x03, 16384);
    ktest_tcb_configure(cf_cli_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(test_call_first_client), cf_cli_stack_top);

    std::uint32_t cf_cli_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    std::uint32_t cf_cli_notif = oz::sys_notification_create(oz::CAP_RAM);
    static constexpr std::uint64_t BADGE_CF_CLI = 0xCA11;
    ktest_bind_sched_node_notif(cf_cli_sched, cf_cli_notif, BADGE_CF_CLI);
    oz::sys_tcb_bind_sched_node(cf_cli_tcb, cf_cli_sched);

    // Client runs FIRST: blocks on Call 先行 (C-3)
    SchedResult c_res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, cf_cli_sched, 100000);
    bool cli_blocked = (c_res.reason == SchedReason::BLOCKED);

    std::uint32_t cf_srv_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t cf_srv_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    std::uint64_t cf_srv_stack_top = 0x7000C8000000ULL + 16384;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, cf_srv_stack, 0x7000C8000000ULL, 0x03, 16384);
    ktest_tcb_configure(cf_srv_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(test_call_first_server), cf_srv_stack_top);

    std::uint32_t cf_srv_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    oz::sys_tcb_bind_sched_node(cf_srv_tcb, cf_srv_sched);

    // Server runs on own_sched, receives message (Matrix No. 1),
    // borrows client's sched, fires client sched notification, and yields own_sched BLOCKED!
    SchedResult s_res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, cf_srv_sched, 50000);
    bool srv_yielded_blocked = (s_res.reason == SchedReason::BLOCKED);

    // Check client sched notification fired
    std::uint64_t cli_notif_val = 0;
    bool cli_notified = (oz::sys_notification_poll(cf_cli_notif, &cli_notif_val) == 0 && cli_notif_val == BADGE_CF_CLI);

    // Sched dispatches client sched (now driving server)
    SchedResult c_res2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, cf_cli_sched, 100000);
    // Server completes, direct switches to client, client gets reply and exits!
    bool cli_completed = ((c_res2.reason == SchedReason::ORPHANED) &&
                          g_call_first_cli_ok && g_call_first_srv_ran);

    bool test9_ok = (cli_blocked && srv_yielded_blocked && cli_notified && cli_completed);
    TEST_REPORT("KTEST", "Call-first receive: own_sched yield & client sched dispatch (Matrix No. 1)", test9_ok);

    oz::sys_cap_delete(cf_s);
    oz::sys_cap_delete(cf_c);
    oz::sys_cap_delete(cf_cli_tcb);
    oz::sys_cap_delete(cf_cli_sched);
    oz::sys_cap_delete(cf_cli_notif);
    oz::sys_cap_delete(cf_srv_tcb);
    oz::sys_cap_delete(cf_srv_sched);
}

REGISTER_TEST_SUITE("sched/dual_sched_nonblocking_ipc", run_dual_sched_nonblocking_ipc_tests);


// =============================================================================
// 4. Hierarchical Cartesian Scheduling Tests
// =============================================================================
static void run_hierarchical_cartesian_scheduling_tests() {
    oz::sys_debug_print("\n\r--- 4. Hierarchical Cartesian Scheduling Tests ---\n\r");

    // 1. Explicit quantum specification on sys_sched_node_switch(sched, quantum)
    std::uint32_t ex_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t ex_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    std::uint64_t ex_stack_top = 0x7000d0000000ULL + 16384;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, ex_stack, 0x7000d0000000ULL, 0x03, 16384);
    ktest_tcb_configure(ex_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(test_h_explicit_worker), ex_stack_top);
    std::uint32_t ex_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    oz::sys_tcb_bind_sched_node(ex_tcb, ex_sched);

    g_h_explicit_counter = 0;
    g_h_explicit_pause_notif = oz::sys_notification_create(oz::CAP_RAM);
    // Note: No sys_sched_inject! Direct switch with explicit quantum 50000 us
    SchedResult res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, ex_sched, 50000);
    bool step1_ok = (g_h_explicit_counter == 1 && res.reason == SchedReason::BLOCKED);

    // Signal notification and resume to complete
    ktest_notif_signal(g_h_explicit_pause_notif, 1);
    res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, ex_sched);
    bool step2_ok = (g_h_explicit_counter == 2 && (res.reason == SchedReason::ORPHANED));
    TEST_REPORT("KTEST", "Explicit quantum switch & notification resume", step1_ok && step2_ok);

    oz::sys_cap_delete(g_h_explicit_pause_notif);
    g_h_explicit_pause_notif = 0;
    oz::sys_cap_delete(ex_tcb);
    oz::sys_cap_delete(ex_sched);

    // 2. Deadlock prevention on WAIT_RETURN (SYS_ERR_DEADLK)
    std::uint32_t p_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t p_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    std::uint64_t p_stack_top = 0x7000dc000000ULL + 16384;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, p_stack, 0x7000dc000000ULL, 0x03, 16384);
    ktest_tcb_configure(p_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(test_h_deadlock_parent), p_stack_top);
    g_h_parent_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    oz::sys_tcb_bind_sched_node(p_tcb, g_h_parent_sched);

    g_h_deadlock_res = 0;
    res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, g_h_parent_sched, 100000);
    bool deadlk_ok = (g_h_deadlock_res == oz::SYS_ERR_DEADLK);
    TEST_REPORT("KTEST", "Deadlock loop prevention on WAIT_RETURN (SYS_ERR_DEADLK)", deadlk_ok);

    oz::sys_cap_delete(p_tcb);
    oz::sys_cap_delete(g_h_parent_sched);

    // 3. Hierarchical Upper Timeout & Direct Forwarding
    std::uint32_t w_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t w_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    std::uint64_t w_stack_top = 0x7000e8000000ULL + 16384;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, w_stack, 0x7000e8000000ULL, 0x03, 16384);
    ktest_tcb_configure(w_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(test_h_worker_thread), w_stack_top);
    g_h_worker_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    oz::sys_tcb_bind_sched_node(w_tcb, g_h_worker_sched);

    std::uint32_t sub_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t sub_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    std::uint64_t sub_stack_top = 0x7000e0000000ULL + 16384;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, sub_stack, 0x7000e0000000ULL, 0x03, 16384);
    ktest_tcb_configure(sub_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(test_h_subsched_thread), sub_stack_top);
    std::uint32_t sub_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    g_h_sub_sched = sub_sched;
    oz::sys_tcb_bind_sched_node(sub_tcb, sub_sched);

    g_h_worker_started = false;
    g_h_timeout_occurred = false;
    g_h_worker_resumed = false;
    g_h_subsched_finished = false;

    // Give sub-scheduler only 5000 us (5 ms). Worker has 200000 us (200 ms).
    // Sub-scheduler should expire first -> Upper Timeout!
    res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, sub_sched, 5000);
    bool upper_timeout_ok = (g_h_worker_started && !g_h_worker_resumed && res.reason == SchedReason::TIMEOUT);
    TEST_REPORT("KTEST", "Hierarchical Upper Timeout preemption (O(1) SplitAt)", upper_timeout_ok);

    // Now resume continuation with 50000 us quantum -> Direct Forwarding to Worker!
    g_h_timeout_occurred = true;
    res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, sub_sched, 50000);
    bool direct_forward_ok = (g_h_worker_resumed && g_h_subsched_finished &&
                              (res.reason == SchedReason::ORPHANED));
    TEST_REPORT("KTEST", "Continuation resumption & Direct Forwarding (ZipMerge)", direct_forward_ok);

    oz::sys_cap_delete(w_tcb);
    oz::sys_cap_delete(g_h_worker_sched);
    oz::sys_cap_delete(sub_tcb);
    oz::sys_cap_delete(sub_sched);

    // 4. Unhandled exception / crash safe unwinding (BlockedOnFault -> SchedReason::BLOCKED + FaultNotif)
    std::uint32_t cr_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t cr_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    std::uint64_t cr_stack_top = 0x7000f0000000ULL + 16384;
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, cr_stack, 0x7000f0000000ULL, 0x03, 16384);
    ktest_tcb_configure(cr_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                          reinterpret_cast<std::uint64_t>(test_h_crash_worker), cr_stack_top);
    std::uint32_t cr_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    std::uint32_t cr_fn = oz::sys_notification_create(oz::CAP_RAM);
    ktest_bind_tcb_fault_notif(cr_tcb, cr_fn, 0xF001ULL);
    oz::sys_tcb_bind_sched_node(cr_tcb, cr_sched);

    res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, cr_sched, 50000);
    std::uint64_t cr_fn_badge = 0;
    bool fault_ok = (res.reason == SchedReason::BLOCKED &&
                     oz::sys_notification_poll(cr_fn, &cr_fn_badge) == 0 &&
                     cr_fn_badge == 0xF001ULL &&
                     oz::sys_tcb_cancel_ipc(cr_tcb) == oz::SYS_ERR_INVALID_STATE);
    TEST_REPORT("KTEST", "Unhandled exception enters BlockedOnFault and signals FaultNotif", fault_ok);

    oz::sys_cap_delete(cr_fn);
    oz::sys_cap_delete(cr_tcb);
    oz::sys_cap_delete(cr_sched);

    // 5. Eliminated TCBOp::Yield (op = 14) returns SYS_ERR_INVALID
    std::int64_t yield_ret = oz::sys_invoke(oz::CAP_SELF_TCB, 14ULL);
    TEST_REPORT("KTEST", "Eliminated TCBOp::Yield (14) rejected with SYS_ERR_INVALID",
                yield_ret == oz::SYS_ERR_INVALID);
}

REGISTER_TEST_SUITE("sched/hierarchical_cartesian_scheduling", run_hierarchical_cartesian_scheduling_tests);


// =============================================================================
// 16. Single Kernel Stack & Continuation-Passing Regression Tests
// =============================================================================
static volatile std::uint32_t g_s2_notif = 0;
static volatile int g_s2_wait1_res = 0;
static volatile int g_s2_wait2_res = 0;
static volatile std::uint64_t g_s2_wait1_badge = 0;
static volatile std::uint64_t g_s2_wait2_badge = 0;

static void s2_notif_wait1_worker() {
    std::uint64_t badge = 0;
    g_s2_wait1_res = oz::sys_notification_wait(g_s2_notif, &badge);
    g_s2_wait1_badge = badge;
    worker_exit();
}

static void s2_notif_wait2_worker() {
    std::uint64_t badge = 0;
    g_s2_wait2_res = oz::sys_notification_wait(g_s2_notif, &badge);
    g_s2_wait2_badge = badge;
    worker_exit();
}

static volatile std::uint64_t g_s2_pf_fault_va = 0;
static volatile std::uint64_t g_s2_pf_post_regs[15]{};
static void s2_pf_gpr_worker() {
    std::uint64_t addr = g_s2_pf_fault_va;
    std::uint64_t r[15]{};
    std::uint64_t* out_ptr = r;
    std::uint64_t fake_rax = 0xDEAD000100000001ULL;
    // Preload distinctive bit patterns across 14 GPRs (rax intentionally looks like a valid cap)
    __asm__ volatile(
        "movq %[out_m], %%rax\n"
        "movq %[fa_m], %%rsi\n"
        "pushq %%rax\n"
        "movq %[fake_m], %%rax\n"
        "movq $0x1111222233334444, %%rbx\n"
        "movq $0x2222333344445555, %%rcx\n"
        "movq $0x3333444455556666, %%rdx\n"
        "movq $0x4444555566667777, %%rdi\n"
        "movq $0x5555666677778888, %%r8\n"
        "movq $0x6666777788889999, %%r9\n"
        "movq $0x777788889999AAAA, %%r10\n"
        "movq $0x88889999AAAABBBB, %%r11\n"
        "movq $0x9999AAAABBBBCCCC, %%r12\n"
        "movq $0xAAAABBBBCCCCDDDD, %%r13\n"
        "movq $0xBBBBCCCCDDDDEEEE, %%r14\n"
        "movq $0xCCCCDDDDEEEEFFFF, %%r15\n"
        "movl $0x12345678, (%%rsi)\n"
        "pushq %%r15\n"
        "movq 8(%%rsp), %%r15\n"
        "movq %%rax,  0(%%r15)\n"
        "movq %%rbx,  8(%%r15)\n"
        "movq %%rcx, 16(%%r15)\n"
        "movq %%rdx, 24(%%r15)\n"
        "movq %%rsi, 32(%%r15)\n"
        "movq %%rdi, 40(%%r15)\n"
        "movq %%r8,  48(%%r15)\n"
        "movq %%r9,  56(%%r15)\n"
        "movq %%r10, 64(%%r15)\n"
        "movq %%r11, 72(%%r15)\n"
        "movq %%r12, 80(%%r15)\n"
        "movq %%r13, 88(%%r15)\n"
        "movq %%r14, 96(%%r15)\n"
        "popq 104(%%r15)\n"
        "addq $8, %%rsp\n"
        :
        : [fa_m] "m"(addr), [fake_m] "m"(fake_rax), [out_m] "m"(out_ptr)
        : "rax", "rbx", "rcx", "rdx", "rsi", "rdi",
          "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15", "memory"
    );
    for (int i = 0; i < 14; ++i) {
        g_s2_pf_post_regs[i] = r[i];
    }
    worker_exit();
}

static volatile std::uint32_t g_s2_pf_pager_ep = 0;
static volatile std::uint32_t g_s2_pf_map_frame = 0;
static volatile std::uint32_t g_s2_pf_pager_recv_slot = 0;
static volatile bool g_s2_pf_pager_saw_cap = false;
static void s2_pf_gpr_pager_worker() {
    oz::IPCMessage req{};
    oz::IPCMessage rep{};
    int res = oz::sys_reply_recv(g_s2_pf_pager_ep, nullptr, &req, g_s2_pf_pager_recv_slot);
    if (res == 0) {
        g_s2_pf_pager_saw_cap = req.has_cap;
        std::uint64_t map_va = req.data[1] & ~0xFFFULL;
        oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, g_s2_pf_map_frame, map_va, oz::MapFrameFlags::WRITABLE, 4096);
        oz::sys_reply(&rep);
    }
    worker_exit();
}

static volatile bool g_s2_rflags_ok = false;
static void s2_rflags_syscall_worker() {
    std::uint64_t tid = 0;
    std::uint32_t self_tcb = current_worker_tcb_cap();
    int ret = -1;
    // Set RFLAGS.NT (bit 14 = 0x4000) and RFLAGS.DF (bit 10 = 0x400) before syscall
    __asm__ volatile(
        "pushfq\n"
        "orq $0x4400, (%%rsp)\n"
        "popfq\n"
        :
        :
        : "memory", "cc"
    );
    ret = oz::sys_tcb_get_id(self_tcb, &tid);
    __asm__ volatile("cld" ::: "cc");
    g_s2_rflags_ok = (ret == 0 && tid != 0);
    worker_exit();
}

static volatile std::uint32_t g_s2_chain_b_tcb = 0;
static volatile std::uint32_t g_s2_chain_b_sched = 0;
static volatile std::uint32_t g_s2_chain_c_sched = 0;
static volatile bool g_s2_chain_c_ran = false;
static void s2_chain_b_worker() {
    ktest_switch(g_s2_chain_b_sched, g_s2_chain_c_sched, 50000);
    worker_exit();
}

static void s2_chain_c_worker() {
    g_s2_chain_c_ran = true;
    oz::sys_cap_revoke(g_s2_chain_b_tcb);
    oz::sys_cap_delete(g_s2_chain_b_tcb);
    worker_exit();
}

static volatile std::uint32_t g_s2_self_sched_cap = 0;
static volatile int g_s2_self_sched_del_res = -1;
static void s2_self_sched_del_worker() {
    g_s2_self_sched_del_res = oz::sys_cap_delete(g_s2_self_sched_cap);
    // TCB remains alive and Runnable; exits cleanly once rebound
    worker_exit();
}

static volatile std::uint32_t g_s2_drop_cli_ep = 0;
static volatile std::uint32_t g_s2_drop_srv_ep = 0;
static volatile std::uint32_t g_s2_drop_cap = 0;
static volatile bool g_s2_drop_cli_done = false;
static void s2_drop_reply_client_worker() {
    oz::IPCMessage req{};
    oz::IPCMessage rep{};
    req.data[0] = 0x1234;
    // Call with recv_slot = 0 -> forces capability drop on server Reply
    oz::sys_call(g_s2_drop_cli_ep, &req, &rep, 0);
    g_s2_drop_cli_done = true;
    worker_exit();
}

static void s2_drop_reply_server_worker() {
    oz::IPCMessage req{};
    if (oz::sys_reply_and_recv(g_s2_drop_srv_ep, nullptr, &req, 0) == 0) {
        oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Reply, false, oz::IpcSendCapMode::COPY_DELETE),
            0, 0, 0, 0, 0, 0, oz::to_root_cptr(g_s2_drop_cap), 0);
    }
    worker_exit();
}


static void run_single_kernel_stack_tests() {
    oz::sys_debug_print("\n\r--- 16. Single Kernel Stack & Continuation-Passing Tests ---\n\r");

    auto make_worker = ktest_make_worker;

    // 1. NotifOp::Wait destruction wakeup & self-bound UAF/reentrancy safety
    {
        g_s2_notif = oz::sys_notification_create(oz::CAP_RAM);
        g_s2_wait1_res = 0;
        g_s2_wait2_res = 0;
        std::uint32_t t1 = make_worker(s2_notif_wait1_worker, 0x700400000000ULL);
        std::uint32_t t2 = make_worker(s2_notif_wait2_worker, 0x700401000000ULL);
        std::uint32_t b1 = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b2 = oz::sys_sched_node_create(oz::CAP_RAM);
        // Bind sched b1 to the SAME notification to exercise reverse-unbind-before-wake
        ktest_bind_sched_node_notif(b1, g_s2_notif, 0x1111);
        oz::sys_tcb_bind_sched_node(t1, b1);
        oz::sys_tcb_bind_sched_node(t2, b2);
        std::uint64_t dummy = 0;
        oz::sys_notification_poll(g_s2_notif, &dummy); // Clear initial Unready->Ready notification

        SchedResult r1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b1, 50000);
        SchedResult r2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b2, 50000);
        bool both_blocked = (r1.reason == SchedReason::BLOCKED && r2.reason == SchedReason::BLOCKED);

        oz::sys_cap_revoke(g_s2_notif);
        oz::sys_cap_delete(g_s2_notif);
        g_s2_notif = 0;

        SchedResult d1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b1, 50000);
        SchedResult d2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b2, 50000);

        bool cancelled_ok = (g_s2_wait1_res == oz::SYS_ERR_CANCELLED &&
                             g_s2_wait2_res == oz::SYS_ERR_CANCELLED &&
                             d1.reason == SchedReason::ORPHANED &&
                             d2.reason == SchedReason::ORPHANED);

        oz::sys_cap_delete(t1);
        oz::sys_cap_delete(t2);
        oz::sys_cap_delete(b1);
        oz::sys_cap_delete(b2);
        TEST_REPORT("KTEST", "NotifOp::Wait destruction delivers SYS_ERR_CANCELLED without UAF",
                    both_blocked && cancelled_ok);
    }

    // 2. NotifOp::Signal(notif, 0) does not wake waiting thread
    {
        g_s2_notif = oz::sys_notification_create(oz::CAP_RAM);
        g_s2_wait1_res = -1;
        g_s2_wait1_badge = 0;
        std::uint32_t t = make_worker(s2_notif_wait1_worker, 0x700402000000ULL);
        std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(t, b);

        SchedResult r1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);
        ktest_notif_signal(g_s2_notif, 0);
        SchedResult r2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);
        bool stayed_blocked = (r1.reason == SchedReason::BLOCKED &&
                               r2.reason == SchedReason::BLOCKED &&
                               g_s2_wait1_res == -1);

        ktest_notif_signal(g_s2_notif, 0x42ULL);
        SchedResult r3 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);
        bool woke_on_nonzero = (g_s2_wait1_res == 0 &&
                                g_s2_wait1_badge == 0x42ULL &&
                                r3.reason == SchedReason::ORPHANED);

        oz::sys_cap_delete(g_s2_notif);
        g_s2_notif = 0;
        oz::sys_cap_delete(t);
        oz::sys_cap_delete(b);
        TEST_REPORT("KTEST", "NotifOp::Signal(0) ignores zero badge without waking waiter",
                    stayed_blocked && woke_on_nonzero);
    }

    // 3. #PF Fault IPC GPR preservation & non-CPTR protection
    {
        constexpr std::uint64_t PF_GPR_VA = 0x650010000000ULL;
        g_s2_pf_fault_va = PF_GPR_VA;
        for (int i = 0; i < 14; ++i) g_s2_pf_post_regs[i] = 0;

        std::uint32_t ep_c = 0, ep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
        g_s2_pf_pager_ep = ep_s;
        g_s2_pf_map_frame = oz::sys_frame_alloc(oz::CAP_RAM, 1);
        g_s2_pf_pager_recv_slot = oz::g_slot_allocator.allocate_one();
        clear_slot(g_s2_pf_pager_recv_slot);
        g_s2_pf_pager_saw_cap = true;

        std::uint32_t ptcb = make_worker(s2_pf_gpr_pager_worker, 0x700403000000ULL);
        std::uint32_t pbat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(ptcb, pbat);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, pbat, 50000);

        std::uint32_t ctcb = make_worker(s2_pf_gpr_worker, 0x700404000000ULL);
        std::uint32_t cbat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_set_fault_endpoint(ctcb, ep_c);
        oz::sys_tcb_bind_sched_node(ctcb, cbat);

        SchedResult cres = ktest_switch(oz::CAP_ROOT_SCHED_NODE, cbat, 100000);
        bool gprs_ok = (g_s2_pf_post_regs[0]  == 0xDEAD000100000001ULL) &&
                       (g_s2_pf_post_regs[1]  == 0x1111222233334444ULL) &&
                       (g_s2_pf_post_regs[2]  == 0x2222333344445555ULL) &&
                       (g_s2_pf_post_regs[3]  == 0x3333444455556666ULL) &&
                       (g_s2_pf_post_regs[4]  == PF_GPR_VA) &&
                       (g_s2_pf_post_regs[5]  == 0x4444555566667777ULL) &&
                       (g_s2_pf_post_regs[6]  == 0x5555666677778888ULL) &&
                       (g_s2_pf_post_regs[7]  == 0x6666777788889999ULL) &&
                       (g_s2_pf_post_regs[8]  == 0x777788889999AAAAULL) &&
                       (g_s2_pf_post_regs[9]  == 0x88889999AAAABBBBULL) &&
                       (g_s2_pf_post_regs[10] == 0x9999AAAABBBBCCCCULL) &&
                       (g_s2_pf_post_regs[11] == 0xAAAABBBBCCCCDDDDULL) &&
                       (g_s2_pf_post_regs[12] == 0xBBBBCCCCDDDDEEEEULL) &&
                       (g_s2_pf_post_regs[13] == 0xCCCCDDDDEEEEFFFFULL);
        bool mem_ok = (*reinterpret_cast<volatile std::uint32_t*>(PF_GPR_VA) == 0x12345678U);

        oz::sys_cap_delete(ep_c);
        oz::sys_cap_delete(ep_s);
        oz::sys_cap_delete(ptcb);
        oz::sys_cap_delete(pbat);
        oz::sys_cap_delete(ctcb);
        oz::sys_cap_delete(cbat);
        oz::sys_cap_delete(g_s2_pf_map_frame);
        TEST_REPORT("KTEST", "#PF Fault IPC preserves all GPRs and ignores trap_frame CPTR bits",
                    !g_s2_pf_pager_saw_cap && gprs_ok && mem_ok && cres.reason == SchedReason::ORPHANED);
    }

    // 4. Non-current #PF Endpoint destruction -> BlockedOnFault + FaultNotif
    {
        std::uint32_t ep_c = 0, ep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
        std::uint32_t t = make_worker(sm_pf_crash_worker, 0x700405000000ULL);
        std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t fn = oz::sys_notification_create(oz::CAP_RAM);
        oz::sys_tcb_set_fault_endpoint(t, ep_c);
        ktest_bind_tcb_fault_notif(t, fn, 0xF003ULL);
        oz::sys_tcb_bind_sched_node(t, b);

        SchedResult r1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);
        std::uint64_t b_pre = 0;
        bool pre_ok = (oz::sys_notification_poll(fn, &b_pre) == oz::SYS_ERR_WOULDBLOCK);
        oz::sys_cap_revoke(ep_s);
        oz::sys_cap_delete(ep_s);
        oz::g_slot_allocator.free(ep_c);
        std::uint64_t b_post = 0;
        bool post_ok = (oz::sys_notification_poll(fn, &b_post) == 0 && b_post == 0xF003ULL);
        int cancel_after = oz::sys_tcb_cancel_ipc(t);
        SchedResult r2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);

        oz::sys_cap_delete(fn);
        oz::sys_cap_delete(t);
        oz::sys_cap_delete(b);
        TEST_REPORT("KTEST", "Endpoint destruction on #PF waiter transitions to BlockedOnFault",
                    r1.reason == SchedReason::BLOCKED &&
                    pre_ok && post_ok &&
                    cancel_after == oz::SYS_ERR_INVALID_STATE &&
                    r2.reason == SchedReason::BLOCKED);
    }

    // 5. User syscall with RFLAGS.NT=1 and DF=1 safely handled
    {
        g_s2_rflags_ok = false;
        std::uint32_t t = make_worker(s2_rflags_syscall_worker, 0x700406000000ULL);
        std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(t, b);
        SchedResult res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);

        oz::sys_cap_delete(t);
        oz::sys_cap_delete(b);
        TEST_REPORT("KTEST", "User syscall with RFLAGS.NT=1 and DF=1 sanitized safely",
                    g_s2_rflags_ok && res.reason == SchedReason::ORPHANED);
    }

    // 6. Multi-hop delegation chain A -> B -> C unwinds cleanly when middle B dies
    {
        g_s2_chain_c_ran = false;
        std::uint32_t t_c = make_worker(s2_chain_c_worker, 0x700407000000ULL);
        std::uint32_t b_c = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(t_c, b_c);
        g_s2_chain_c_sched = b_c;

        std::uint32_t t_b = make_worker(s2_chain_b_worker, 0x700408000000ULL);
        std::uint32_t b_b = oz::sys_sched_node_create(oz::CAP_RAM);
        g_s2_chain_b_sched = b_b;
        oz::sys_tcb_bind_sched_node(t_b, b_b);
        g_s2_chain_b_tcb = t_b;

        SchedResult res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_b, 100000);
        oz::sys_cap_delete(b_b);
        oz::sys_cap_delete(t_c);
        oz::sys_cap_delete(b_c);
        TEST_REPORT("KTEST", "Multi-hop A->B->C unwinds to A when middle B is destroyed",
                    g_s2_chain_c_ran && res.reason == SchedReason::ORPHANED);
    }

    // 7. Self SchedNode deletion & Reply capability drop destruction on single kernel stack
    {
        // (a) Self SchedNode deletion: worker deletes own sched cap, survives & completes when rebound
        g_s2_self_sched_del_res = -1;
        std::uint32_t t = make_worker(s2_self_sched_del_worker, 0x700409000000ULL);
        std::uint32_t b1 = oz::sys_sched_node_create(oz::CAP_RAM);
        g_s2_self_sched_cap = b1;
        oz::sys_tcb_bind_sched_node(t, b1);

        SchedResult r1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b1, 50000);
        std::uint32_t b2 = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(t, b2);
        SchedResult r2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b2, 50000);

        oz::sys_cap_delete(t);
        oz::sys_cap_delete(b2);
        bool self_sched_ok = (g_s2_self_sched_del_res == 0 &&
                              r1.reason == SchedReason::REVOKED &&
                              r2.reason == SchedReason::ORPHANED);

        // (b) Reply capability drop triggering ~TCB / ~SchedNode cleanup via deferred cdt_remove_and_reparent
        std::uint32_t ep_c = 0, ep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
        g_s2_drop_cli_ep = ep_c;
        g_s2_drop_srv_ep = ep_s;
        g_s2_drop_cli_done = false;

        std::uint32_t stcb = make_worker(s2_drop_reply_server_worker, 0x70040A000000ULL);
        std::uint32_t sbat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(stcb, sbat);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, sbat, 50000);

        std::uint32_t ctcb = make_worker(s2_drop_reply_client_worker, 0x70040B000000ULL);
        std::uint32_t cbat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(ctcb, cbat);

        // Pass the sole SchedNode cap cbat in g_s2_drop_cap -> Reply drop destroys it cleanly!
        g_s2_drop_cap = cbat;
        SchedResult dr = ktest_switch(oz::CAP_ROOT_SCHED_NODE, cbat, 100000);
        bool drop_ok = (dr.reason == SchedReason::REVOKED);

        oz::sys_cap_delete(ep_c);
        oz::sys_cap_delete(ep_s);
        oz::sys_cap_delete(stcb);
        oz::sys_cap_delete(sbat);
        oz::sys_cap_delete(ctcb);

        TEST_REPORT("KTEST", "Self SchedNode deletion & Reply cap-drop destruction handled safely",
                    self_sched_ok && drop_ok);
    }
}

REGISTER_TEST_SUITE("sched/single_kernel_stack", run_single_kernel_stack_tests);


static std::uint32_t g_ts_ep_cli = 0;
static std::uint32_t g_ts_ep_srv = 0;
static std::uint32_t g_ts_other_tcb = 0;
static std::uint32_t g_ts_borrowed_sched = 0;
static std::uint32_t g_ts_block_notif = 0;
static volatile std::int64_t g_ts_srv_bind_borrowed_res = 0;
static volatile std::int64_t g_ts_srv_self_cfg_res = 0;
static volatile bool g_ts_restarted_ok = false;

static volatile bool g_ts_spin_for_idle = false;
static volatile bool g_ts_srv_checked = false;
static void ts_srv_borrowed_worker() {
    oz::IPCMessage req{}, rep{};
    oz::sys_recv(g_ts_ep_srv, &req);
    // While running on client's borrowed_sched:
    // 1. Configure(self, ...) must still return SYS_ERR_BUSY
    std::uint32_t self_tcb = current_worker_tcb_cap();
    g_ts_srv_self_cfg_res = oz::sys_tcb_configure(
        self_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
        reinterpret_cast<std::uint64_t>(ts_srv_borrowed_worker), 0x700411004000ULL);
    // 2. BindSchedNode(other, borrowed_sched) succeeds (0) and immediately switches to other_tcb
    g_ts_srv_bind_borrowed_res = oz::sys_tcb_bind_sched_node(g_ts_other_tcb, g_ts_borrowed_sched);
    g_ts_srv_checked = true;
    while (g_ts_spin_for_idle) {
        __asm__ volatile("pause");
    }
    oz::sys_reply(&rep);
    worker_exit();
}

static void ts_cli_call_worker() {
    oz::IPCMessage req{}, rep{};
    oz::sys_call(g_ts_ep_cli, &req, &rep);
    worker_exit();
}

static void ts_atom_wait_and_sig_worker() {
    std::uint64_t badge = 0;
    oz::sys_notification_wait(g_ts_block_notif, &badge);
    ktest_notif_signal(240, 0x777);
    oz::sys_park(241);
}

static void ts_reconfig_v1_worker() {
    oz::sys_notification_wait(g_ts_block_notif, nullptr);
    worker_exit();
}

static std::uint32_t g_ts_rebind_target_tcb = 0;
static std::uint32_t g_ts_rebind_sub_sched = 0;
static volatile std::int64_t g_ts_rebind_blk_res = -1;

static void ts_rebind_empty_worker() {
    oz::sys_tcb_bind_sched_node(g_ts_rebind_target_tcb, g_ts_rebind_sub_sched);
    worker_exit();
}

static void ts_rebind_blocked_worker() {
    g_ts_rebind_blk_res = oz::sys_tcb_bind_sched_node(g_ts_rebind_target_tcb, g_ts_rebind_sub_sched);
    worker_exit();
}

static void ts_reconfig_v2_worker() {
    g_ts_restarted_ok = true;
    worker_exit();
}

void run_tcb_configure_and_bind_sched_safety_tests() {
    oz::sys_debug_print("\n\r--- 18. TCBOp::Configure Atomicity & BindSchedNode Safety Tests ---\n\r");

    // 1. Borrowed sched dynamic rebind (Issue 0112: non-self RUNNING & IDLE rebind succeed; Configure(self) still BUSY)
    {
        std::uint32_t ep_c = 0, ep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
        g_ts_ep_cli = ep_c;
        g_ts_ep_srv = ep_s;

        std::uint32_t other_tcb = ktest_make_worker(ts_reconfig_v2_worker, 0x700410000000ULL);
        std::uint32_t other2_tcb = ktest_make_worker(ts_reconfig_v2_worker, 0x700418000000ULL);
        g_ts_other_tcb = other_tcb;

        std::uint32_t srv_tcb = ktest_make_worker(ts_srv_borrowed_worker, 0x700411000000ULL);
        std::uint32_t srv_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(srv_tcb, srv_bat);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000); // srv enters Recv

        std::uint32_t cli_tcb = ktest_make_worker(ts_cli_call_worker, 0x700412000000ULL);
        std::uint32_t cli_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        g_ts_borrowed_sched = cli_bat;
        oz::sys_tcb_bind_sched_node(cli_tcb, cli_bat);

        g_ts_srv_bind_borrowed_res = -1;
        g_ts_srv_self_cfg_res = 0;
        g_ts_srv_checked = false;
        g_ts_restarted_ok = false;
        g_ts_spin_for_idle = true;
        // First switch: srv hits Configure(self)==BUSY, then BindSchedNode(other, cli_bat) switches to other_tcb
        SchedResult sw_rebind = ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_bat, 50000);
        bool running_rebind_ok = (sw_rebind.reason == SchedReason::ORPHANED &&
                                  g_ts_restarted_ok &&
                                  !g_ts_srv_checked &&
                                  g_ts_srv_self_cfg_res == oz::SYS_ERR_BUSY);

        // Rebind cli_bat back to cli_tcb so srv resumes, records BindSchedNode==0, and times out
        std::int64_t rebind_cli_res = oz::sys_tcb_bind_sched_node(cli_tcb, cli_bat);
        g_ts_restarted_ok = false;
        SchedResult sw_to = ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_bat, 10000); // times out -> cli_bat is WAIT_START while borrowed by srv
        std::int64_t idle_bind_res = oz::sys_tcb_bind_sched_node(other2_tcb, cli_bat);
        SchedResult sw_other = ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_bat, 50000);
        std::int64_t rebind_cli_res2 = oz::sys_tcb_bind_sched_node(cli_tcb, cli_bat);
        g_ts_spin_for_idle = false;
        SchedResult sw_done = ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_bat, 50000);

        oz::sys_cap_delete(cli_tcb);
        oz::sys_cap_delete(cli_bat);
        oz::sys_cap_delete(srv_tcb);
        oz::sys_cap_delete(srv_bat);
        oz::sys_cap_delete(other2_tcb);
        oz::sys_cap_delete(other_tcb);
        oz::sys_cap_delete(ep_c);
        oz::sys_cap_delete(ep_s);

        TEST_REPORT("KTEST", "Borrowed sched (non-self RUNNING & IDLE rebind succeed; Configure(self) still BUSY)",
                    running_rebind_ok &&
                    rebind_cli_res == 0 &&
                    sw_to.reason == SchedReason::TIMEOUT &&
                    g_ts_srv_checked &&
                    g_ts_srv_bind_borrowed_res == 0 &&
                    idle_bind_res == 0 &&
                    sw_other.reason == SchedReason::ORPHANED &&
                    g_ts_restarted_ok &&
                    rebind_cli_res2 == 0 &&
                    sw_done.reason == SchedReason::ORPHANED);
    }

    // 2. Rebind-and-Switch succeeds on empty-VSpace target (#PF -> BLOCKED) & unwinds Blocked target with BLOCKED
    {
        std::uint32_t uncfg_tcb = oz::sys_tcb_create(oz::CAP_RAM);
        std::uint32_t uncfg_fn = oz::sys_notification_create(oz::CAP_RAM);
        ktest_bind_tcb_fault_notif(uncfg_tcb, uncfg_fn, 0xFA03ULL);

        std::uint32_t sub_tcb = ktest_make_worker(ts_rebind_empty_worker, 0x700416000000ULL);
        std::uint32_t sub_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        g_ts_rebind_target_tcb = uncfg_tcb;
        g_ts_rebind_sub_sched = sub_bat;
        oz::sys_tcb_bind_sched_node(sub_tcb, sub_bat);
        SchedResult r_sw = ktest_switch(oz::CAP_ROOT_SCHED_NODE, sub_bat, 50000);
        std::uint64_t uncfg_fb = 0;
        bool empty_rebind_ok = (r_sw.reason == SchedReason::BLOCKED &&
                                oz::sys_notification_poll(uncfg_fn, &uncfg_fb) == 0 && uncfg_fb == 0xFA03ULL);

        g_ts_block_notif = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t blk_tcb = ktest_make_worker(ts_reconfig_v1_worker, 0x700413000000ULL);
        std::uint32_t blk_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(blk_tcb, blk_bat);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, blk_bat, 50000); // blk_tcb is now Blocked on g_ts_block_notif

        std::uint32_t blk_sw_tcb = ktest_make_worker(ts_rebind_blocked_worker, 0x700417000000ULL);
        std::uint32_t blk_sw_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        g_ts_rebind_target_tcb = blk_tcb;
        g_ts_rebind_sub_sched = blk_sw_bat;
        g_ts_rebind_blk_res = -1;
        oz::sys_tcb_bind_sched_node(blk_sw_tcb, blk_sw_bat);
        SchedResult r_blk_sw = ktest_switch(oz::CAP_ROOT_SCHED_NODE, blk_sw_bat, 50000);

        // Resume blk_sw_tcb on detached blk_bat so it stores g_ts_rebind_blk_res and exits
        oz::sys_tcb_bind_sched_node(blk_sw_tcb, blk_bat);
        SchedResult r_sw_done = ktest_switch(oz::CAP_ROOT_SCHED_NODE, blk_bat, 50000);

        // Unblock and clean up blk_tcb (now owning blk_sw_bat)
        ktest_notif_signal(g_ts_block_notif, 1);
        SchedResult r_blk_done = ktest_switch(oz::CAP_ROOT_SCHED_NODE, blk_sw_bat, 50000);

        oz::sys_cap_delete(blk_sw_tcb);
        oz::sys_cap_delete(blk_sw_bat);
        oz::sys_cap_delete(blk_tcb);
        oz::sys_cap_delete(blk_bat);
        oz::sys_cap_delete(sub_tcb);
        oz::sys_cap_delete(sub_bat);
        oz::sys_cap_delete(uncfg_fn);
        oz::sys_cap_delete(uncfg_tcb);
        oz::sys_cap_delete(g_ts_block_notif);
        g_ts_block_notif = 0;

        TEST_REPORT("KTEST", "Rebind-and-Switch on empty VSpace faults cleanly & unwinds Blocked target w/ BLOCKED",
                    empty_rebind_ok &&
                    r_blk_sw.reason == SchedReason::BLOCKED &&
                    r_sw_done.reason == SchedReason::ORPHANED &&
                    g_ts_rebind_blk_res == 0 &&
                    r_blk_done.reason == SchedReason::ORPHANED);
    }

    // 3. TCBOp::Configure atomicity (preserves original root_cslot on failure) & Blocked/Active-chain guards
    {
        g_ts_block_notif = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t sig_notif = oz::sys_notification_create(oz::CAP_RAM);

        // Create two 12-bit CNodes: cn_good has sig_notif at slot 240, cn_bad does not
        std::uint32_t cn_good = oz::sys_cnode_create(oz::CAP_RAM, 12);
        std::uint32_t cn_bad = oz::sys_cnode_create(oz::CAP_RAM, 12);
        std::uint32_t w_tcb = oz::sys_tcb_create(oz::CAP_RAM);
        oz::sys_cspace_cap_insert(cn_good, 240, sig_notif, oz::CapRights::ALL.raw(), 12);
        oz::sys_cspace_cap_insert(cn_good, 241, w_tcb, oz::CapRights::ALL.raw(), 12);
        oz::sys_cspace_cap_insert(cn_good, g_ts_block_notif, g_ts_block_notif, oz::CapRights::ALL.raw(), 12);

        std::uint32_t w_stk = oz::sys_frame_alloc(oz::CAP_RAM, 4);
        oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, w_stk, 0x700414000000ULL, 0x03, 16384);
        ktest_tcb_configure(w_tcb, cn_good, oz::CAP_SELF_VSPACE,
                            reinterpret_cast<std::uint64_t>(ts_atom_wait_and_sig_worker), 0x700414004000ULL);
        std::uint32_t w_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(w_tcb, w_bat);

        // (a) Invalid RIP must fail with SYS_ERR_INVALID and eliminated op=1 returns SYS_ERR_INVALID;
        //     original root_cslot (cn_good) MUST NOT be affected
        std::int64_t bad_rip_res = oz::sys_tcb_set_context(w_tcb, 0, 0x700414004000ULL);
        std::int64_t old_cfg_res = oz::sys_invoke(w_tcb, 1ULL); // eliminated TCBOp::Configure

        // (b) Run w_tcb until Blocked on g_ts_block_notif, then try SetCSpace/SetVSpace/SetContext -> SYS_ERR_INVALID_STATE
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, w_bat, 50000);
        std::int64_t blk_cs_res  = oz::sys_tcb_set_cspace(w_tcb, cn_bad);
        std::int64_t blk_vs_res  = oz::sys_tcb_set_vspace(w_tcb, oz::CAP_SELF_VSPACE);
        std::int64_t blk_ctx_res = oz::sys_tcb_set_context(
            w_tcb, reinterpret_cast<std::uint64_t>(ts_reconfig_v2_worker), 0x700414004000ULL);

        // Wake w_tcb and switch to it: if cn_good was preserved, it signals sig_notif with 0x777!
        ktest_notif_signal(g_ts_block_notif, 1);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, w_bat, 50000);
        std::uint64_t sig_val = 0;
        bool cslot_preserved = (oz::sys_notification_poll(sig_notif, &sig_val) == 0 && sig_val == 0x777);

        oz::sys_cap_delete(w_bat);
        oz::sys_cap_delete(w_tcb);
        oz::sys_cap_delete(cn_good);
        oz::sys_cap_delete(cn_bad);
        oz::sys_cap_delete(sig_notif);
        oz::sys_cap_delete(g_ts_block_notif);
        g_ts_block_notif = 0;

        TEST_REPORT("KTEST", "TCBOp::SetCSpace/SetVSpace/SetContext preserves root_cslot & rejects Blocked with INVALID_STATE",
                    bad_rip_res == oz::SYS_ERR_INVALID && old_cfg_res == oz::SYS_ERR_INVALID &&
                    blk_cs_res == oz::SYS_ERR_INVALID_STATE &&
                    blk_vs_res == oz::SYS_ERR_INVALID_STATE &&
                    blk_ctx_res == oz::SYS_ERR_INVALID_STATE &&
                    cslot_preserved);
    }

    // 4. Re-Configure + ResumeFault after VSpace destruction fault restarts cleanly with new rip/rsp
    {
        std::uint32_t vs1 = oz::sys_vspace_create(oz::CAP_RAM);
        std::uint32_t dummy_tcb = oz::sys_tcb_create(oz::CAP_RAM);
        std::uint32_t d_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t d_fn = oz::sys_notification_create(oz::CAP_RAM);
        ktest_bind_tcb_fault_notif(dummy_tcb, d_fn, 0xFA04ULL);
        oz::sys_tcb_bind_sched_node(dummy_tcb, d_bat);
        ktest_tcb_configure(dummy_tcb, oz::CAP_SELF_CSPACE, vs1,
                            reinterpret_cast<std::uint64_t>(ts_reconfig_v1_worker), 0x700415004000ULL);
        // Destroy vs1 -> Switch faults on empty VSpace -> BlockedOnFault
        oz::sys_cap_revoke(vs1);
        oz::sys_cap_delete(vs1);
        SchedResult pre_sw = ktest_switch(oz::CAP_ROOT_SCHED_NODE, d_bat, 50000);
        std::uint64_t d_fb = 0;
        bool fault_after_vs_del = (pre_sw.reason == SchedReason::BLOCKED &&
                                   oz::sys_notification_poll(d_fn, &d_fb) == 0 && d_fb == 0xFA04ULL);

        // Re-configure with CAP_SELF_VSPACE and ts_reconfig_v2_worker, then ResumeFault
        g_ts_restarted_ok = false;
        std::uint32_t d_stk = oz::sys_frame_alloc(oz::CAP_RAM, 4);
        oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, d_stk, 0x700415000000ULL, 0x03, 16384);
        int recfg_res = ktest_tcb_configure(dummy_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                                            reinterpret_cast<std::uint64_t>(ts_reconfig_v2_worker), 0x700415004000ULL);
        int rf_res = oz::sys_tcb_resume_fault(dummy_tcb);
        SchedResult post_sw = ktest_switch(oz::CAP_ROOT_SCHED_NODE, d_bat, 50000);

        oz::sys_cap_delete(d_fn);
        oz::sys_cap_delete(d_bat);
        oz::sys_cap_delete(dummy_tcb);

        TEST_REPORT("KTEST", "TCBOp::Configure + ResumeFault after VSpace destruction restarts cleanly",
                    fault_after_vs_del && recfg_res == 0 && rf_res == 0 &&
                    post_sw.reason == SchedReason::ORPHANED && g_ts_restarted_ok);
    }
}

REGISTER_TEST_SUITE("sched/tcb_configure_and_bind_sched_safety", run_tcb_configure_and_bind_sched_safety_tests);


static std::uint32_t g_fs_child_sched = 0;
static volatile bool g_fs_c_ran_after_b_del = false;
static volatile bool g_fs_b_entered = false;
static volatile bool g_fs_c_entered = false;
static volatile bool g_fs_c_spin = false;
static volatile SchedReason g_fs_b_sw_reason = SchedReason::ORPHANED;

static void fs_c_worker() {
    g_fs_c_entered = true;
    while (g_fs_c_spin) {
        __asm__ volatile("pause");
    }
    g_fs_c_ran_after_b_del = true;
    worker_exit();
}

static std::uint32_t g_fs_b_sched = 0;
static void fs_b_worker() {
    g_fs_b_entered = true;
    SchedResult r = ktest_switch(g_fs_b_sched, g_fs_child_sched, 50000);
    g_fs_b_sw_reason = r.reason;
    worker_exit();
}

static void fs_suicide_sched_worker() {
    oz::sys_cap_delete(g_fs_child_sched);
    worker_exit();
}

void run_frozen_subchain_lifecycle_tests() {
    oz::sys_debug_print("\n\r--- 19. Frozen Subchain (WAIT_START) Lifecycle & Unwind Tests ---\n\r");

    // 1. 3-level chain A->B->C: upper timeout on B (WAIT_START), destroy B -> C becomes IDLE and reusable
    {
        g_fs_b_entered = false;
        g_fs_c_entered = false;
        g_fs_c_ran_after_b_del = false;
        g_fs_c_spin = true;

        std::uint32_t c_tcb = ktest_make_worker(fs_c_worker, 0x700420000000ULL);
        std::uint32_t c_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(c_tcb, c_bat);
        g_fs_child_sched = c_bat;

        std::uint32_t b_tcb = ktest_make_worker(fs_b_worker, 0x700421000000ULL);
        std::uint32_t b_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        g_fs_b_sched = b_bat;
        oz::sys_tcb_bind_sched_node(b_tcb, b_bat);

        // Switch to B with short quantum (10ms) while B switches to C (50ms) -> B times out -> WAIT_START!
        SchedResult r_to = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_bat, 10000);

        // Revoke frozen root B to sever B -> C (Delete alone keeps B alive via C.caller_cslot)
        oz::sys_cap_revoke(b_bat);
        oz::sys_cap_delete(b_bat);
        oz::sys_cap_delete(b_tcb);

        // Now C must be WAIT_START and directly switchable!
        g_fs_c_spin = false;
        SchedResult r_c = ktest_switch(oz::CAP_ROOT_SCHED_NODE, c_bat, 50000);

        oz::sys_cap_delete(c_bat);
        oz::sys_cap_delete(c_tcb);

        TEST_REPORT("KTEST", "Frozen subchain root B revoke releases C to WAIT_START and reusable",
                    r_to.reason == SchedReason::TIMEOUT &&
                    g_fs_b_entered && g_fs_c_entered &&
                    r_c.reason == SchedReason::ORPHANED && g_fs_c_ran_after_b_del);
    }

    // 2. Destroy frozen tail C's SchedNode / TCB / VSpace -> A calls Switch(B) and B resumes cleanly
    {
        bool bat_del_ok = false, tcb_del_ok = false, vs_del_ok = false;

        // (a) Destroy C's SchedNode while frozen under WAIT_START B
        {
            g_fs_c_spin = true;
            std::uint32_t c_tcb = ktest_make_worker(fs_c_worker, 0x700422000000ULL);
            std::uint32_t c_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(c_tcb, c_bat);
            g_fs_child_sched = c_bat;

            std::uint32_t b_tcb = ktest_make_worker(fs_b_worker, 0x700423000000ULL);
            std::uint32_t b_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            g_fs_b_sched = b_bat;
            oz::sys_tcb_bind_sched_node(b_tcb, b_bat);

            SchedResult r_to = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_bat, 10000);
            oz::sys_cap_revoke(c_bat);
            oz::sys_cap_delete(c_bat); // destroy frozen tail C's SchedNode
            g_fs_b_sw_reason = SchedReason::TIMEOUT;
            SchedResult r_res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_bat, 50000);

            oz::sys_cap_delete(b_bat);
            oz::sys_cap_delete(b_tcb);
            oz::sys_cap_delete(c_tcb);
            bat_del_ok = (r_to.reason == SchedReason::TIMEOUT &&
                          g_fs_b_sw_reason == SchedReason::REVOKED &&
                          r_res.reason == SchedReason::ORPHANED);
        }

        // (b) Destroy C's TCB while frozen under WAIT_START B
        {
            g_fs_c_spin = true;
            std::uint32_t c_tcb = ktest_make_worker(fs_c_worker, 0x700424000000ULL);
            std::uint32_t c_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(c_tcb, c_bat);
            g_fs_child_sched = c_bat;

            std::uint32_t b_tcb = ktest_make_worker(fs_b_worker, 0x700425000000ULL);
            std::uint32_t b_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            g_fs_b_sched = b_bat;
            oz::sys_tcb_bind_sched_node(b_tcb, b_bat);

            SchedResult r_to = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_bat, 10000);
            oz::sys_cap_revoke(c_tcb);
            oz::sys_cap_delete(c_tcb); // destroy frozen tail C's TCB
            g_fs_b_sw_reason = SchedReason::TIMEOUT;
            SchedResult r_res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_bat, 50000);

            oz::sys_cap_delete(b_bat);
            oz::sys_cap_delete(b_tcb);
            oz::sys_cap_delete(c_bat);
            tcb_del_ok = (r_to.reason == SchedReason::TIMEOUT &&
                          g_fs_b_sw_reason == SchedReason::ORPHANED &&
                          r_res.reason == SchedReason::ORPHANED);
        }

        // (c) Destroy C's VSpace while frozen under WAIT_START B
        {
            g_fs_c_spin = true;
            std::uint32_t c_vs = oz::sys_vspace_create(oz::CAP_RAM);
            std::uint32_t c_tcb = oz::sys_tcb_create(oz::CAP_RAM);
            std::uint32_t c_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(c_tcb, c_bat);
            // Configure C on c_vs; C runs from shared text/stack? Wait: C needs stack mapped in c_vs!
            // Instead map a stack page in c_vs AND copy/alias code? Better: map shared code? No, just spin at user IP in c_vs?
            // Actually, ktest code is at 0x400000; easiest is to map a small code/stack page in c_vs or map CAP_SELF_VSPACE?
            // Wait: if we map a 1-page frame with `while (true);` (2 bytes: EB FE = jmp $) + any stack in c_vs, C executes EB FE in c_vs cleanly!
            std::uint32_t code_fr = oz::sys_frame_alloc(oz::CAP_RAM, 1);
            constexpr std::uint64_t TMP_CODE_VA = 0x700426000000ULL;
            oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, code_fr, TMP_CODE_VA, 0x03, 4096);
            volatile std::uint8_t* code_p = reinterpret_cast<volatile std::uint8_t*>(TMP_CODE_VA);
            code_p[0] = 0xEB; // jmp short -2
            code_p[1] = 0xFE;
            std::uint32_t code_fr_ro = oz::sys_cap_mint(code_fr, oz::CapRights::ALL.raw());
            oz::sys_vspace_map_with_pagetables(c_vs, oz::CAP_RAM, code_fr_ro, 0x00400000ULL, 0x02, 4096);
            std::uint32_t c_stk = oz::sys_frame_alloc(oz::CAP_RAM, 1);
            oz::sys_vspace_map_with_pagetables(c_vs, oz::CAP_RAM, c_stk, 0x700427000000ULL, 0x03, 4096);
            oz::sys_tcb_configure(c_tcb, oz::CAP_SELF_CSPACE, c_vs, 0x00400000ULL, 0x700427001000ULL);
            g_fs_child_sched = c_bat;

            std::uint32_t b_tcb = ktest_make_worker(fs_b_worker, 0x700428000000ULL);
            std::uint32_t b_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            g_fs_b_sched = b_bat;
            oz::sys_tcb_bind_sched_node(b_tcb, b_bat);

            SchedResult r_to = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_bat, 10000);
            oz::sys_cap_revoke(c_vs);
            oz::sys_cap_delete(c_vs); // evict C's VSpace while frozen under B
            g_fs_b_sw_reason = SchedReason::ORPHANED;
            SchedResult r_res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_bat, 50000);

            oz::sys_cap_delete(b_bat);
            oz::sys_cap_delete(b_tcb);
            oz::sys_cap_delete(c_bat);
            oz::sys_cap_delete(c_tcb);
            oz::sys_cap_delete(code_fr_ro);
            oz::sys_cap_revoke(code_fr);
            oz::sys_cap_delete(code_fr);
            vs_del_ok = (r_to.reason == SchedReason::TIMEOUT &&
                         g_fs_b_sw_reason == SchedReason::BLOCKED &&
                         r_res.reason == SchedReason::ORPHANED);
        }

        TEST_REPORT("KTEST", "Frozen tail C SchedNode/TCB/VSpace destruction unwinds safely to B",
                    bat_del_ok && tcb_del_ok && vs_del_ok);
    }

    // 3. Running child destroys its own SchedNode -> parent resumes with SchedReason::REVOKED
    {
        std::uint32_t c_tcb = ktest_make_worker(fs_suicide_sched_worker, 0x700429000000ULL);
        std::uint32_t c_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(c_tcb, c_bat);
        g_fs_child_sched = c_bat;

        SchedResult r = ktest_switch(oz::CAP_ROOT_SCHED_NODE, c_bat, 50000);
        oz::sys_cap_delete(c_tcb);

        TEST_REPORT("KTEST", "Running child SchedNode destruction returns SchedReason::REVOKED to parent",
                    r.reason == SchedReason::REVOKED);
    }
}

REGISTER_TEST_SUITE("sched/frozen_subchain_lifecycle", run_frozen_subchain_lifecycle_tests);


alignas(16) static std::uint8_t g_fpu_out_fxsave[512];
alignas(16) static std::uint8_t g_fpu_pat_a[512];
alignas(16) static std::uint8_t g_fpu_pat_b[512];
alignas(16) static std::uint8_t g_fpu_pat_c[512];
static std::uint32_t g_fpu_ep_srv = 0;
static std::uint32_t g_fpu_ep_cli = 0;
static std::uint32_t g_fpu_irq_notif = 0;
static std::uint32_t g_fpu_irq_cap = 0;
static volatile bool g_fpu_irq_handled = false;
static volatile bool g_fpu_srv_ran = false;

static void fpu_make_pattern(std::uint8_t* area, std::uint32_t mxcsr, std::uint8_t seed) {
    __builtin_memset(area, 0, 512);
    area[0] = 0x7F;
    area[1] = 0x03; // FCW = 0x037F
    area[24] = static_cast<std::uint8_t>(mxcsr & 0xFF);
    area[25] = static_cast<std::uint8_t>((mxcsr >> 8) & 0xFF);
    for (int i = 160; i < 416; ++i) {
        area[i] = static_cast<std::uint8_t>(seed ^ (i & 0xFF));
    }
}

void fpu_clean_worker_body_impl() {
    // Clobber SSE/MXCSR intentionally so SetContext re-init test verifies reset
    __asm__ volatile("fxrstor64 (%0)" :: "r"(g_fpu_pat_b));
    worker_exit();
}

__attribute__((naked)) void fpu_clean_worker_entry() {
    __asm__ volatile(
        "fxsave64 g_fpu_init_fxsave(%rip)\n"
        "jmp fpu_clean_worker_body\n"
    );
}

static void fpu_clobber_switch_worker() {
    __asm__ volatile("fxrstor64 (%0)" :: "r"(g_fpu_pat_b));
    worker_exit();
}

static void fpu_ipc_srv_worker() {
    oz::IPCMessage req{}, rep{};
    if (oz::sys_recv(g_fpu_ep_srv, &req) == 0) {
        g_fpu_srv_ran = true;
        __asm__ volatile("fxrstor64 (%0)" :: "r"(g_fpu_pat_b));
        rep.data[0] = 0x42;
        oz::sys_reply(&rep);
    }
    worker_exit();
}

static void fpu_irq_handler_worker() {
    std::uint64_t lo = 0;
    (void)oz::sys_irq_ack(g_fpu_irq_cap);
    if (oz::sys_notification_wait(g_fpu_irq_notif, &lo) == 0) {
        __asm__ volatile("fxrstor64 (%0)" :: "r"(g_fpu_pat_b));
        g_fpu_irq_handled = true;
    }
    worker_exit();
}

static void run_sse_fpu_isolation_tests() {
    oz::sys_debug_print("\n\r--- 29. Eager SSE / x87 FPU Context Isolation Tests ---\n\r");

    fpu_make_pattern(g_fpu_pat_a, 0x3F80U, 0xA5U);
    fpu_make_pattern(g_fpu_pat_b, 0x5F80U, 0x5AU);
    fpu_make_pattern(g_fpu_pat_c, 0x7F80U, 0xC3U);

    // 1. New thread & TCBOp::SetContext re-init zero-leakage (FCW=0x037F, MXCSR=0x1F80, xmm0..xmm15=0)
    {
        std::uint32_t tcb = oz::sys_tcb_create(oz::CAP_RAM);
        std::uint32_t stk = oz::sys_frame_alloc(oz::CAP_RAM, 4);
        constexpr std::uint64_t STK_VA = 0x700930000000ULL;
        oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, stk, STK_VA, oz::MapFrameFlags::WRITABLE, 16384);
        ktest_tcb_configure(tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                            reinterpret_cast<std::uint64_t>(fpu_clean_worker_entry), STK_VA + 16384 - 8);
        std::uint32_t bat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(tcb, bat);

        __builtin_memset(g_fpu_init_fxsave, 0xFF, sizeof(g_fpu_init_fxsave));
        std::uint64_t ctrl = oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY);
        std::uint64_t bat_cptr = oz::to_root_cptr(oz::CAP_ROOT_SCHED_NODE);
        std::uint64_t op = static_cast<std::uint64_t>(oz::SchedNodeOp::Switch);
        std::uint64_t callee_cptr = oz::to_root_cptr(bat);
        // Load secret pattern & dirty MXCSR right before SchedNodeOp::Switch syscall
        __asm__ volatile(
            "xor %%r10d, %%r10d\n"
            "xor %%r8d, %%r8d\n"
            "xor %%r9d, %%r9d\n"
            "mov %4, %%r12\n"
            "xor %%r13d, %%r13d\n"
            "fxrstor64 (%3)\n"
            "syscall\n"
            : "+a"(ctrl), "+D"(bat_cptr), "+S"(op)
            : "r"(g_fpu_pat_a), "r"(callee_cptr), "d"(50000ULL)
            : "rcx", "r11", "r8", "r9", "r10", "r12", "r13", "memory"
        );

        auto check_clean_fxsave = [](const std::uint8_t* fx) -> bool {
            std::uint16_t fcw = static_cast<std::uint16_t>(fx[0]) | (static_cast<std::uint16_t>(fx[1]) << 8);
            std::uint32_t mxcsr = static_cast<std::uint32_t>(fx[24]) |
                                  (static_cast<std::uint32_t>(fx[25]) << 8) |
                                  (static_cast<std::uint32_t>(fx[26]) << 16) |
                                  (static_cast<std::uint32_t>(fx[27]) << 24);
            if (fcw != 0x037FU || mxcsr != 0x1F80U) return false;
            for (int i = 160; i < 416; ++i) {
                if (fx[i] != 0) return false;
            }
            return true;
        };

        bool first_boot_clean = check_clean_fxsave(g_fpu_init_fxsave);

        // Re-init same TCB with SetContext after child dirtied its xmm/MXCSR -> must reset cleanly!
        __builtin_memset(g_fpu_init_fxsave, 0xFF, sizeof(g_fpu_init_fxsave));
        oz::sys_tcb_set_context(tcb, reinterpret_cast<std::uint64_t>(fpu_clean_worker_entry), STK_VA + 16384 - 8);
        oz::sys_tcb_bind_sched_node(tcb, bat);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, bat, 50000);
        bool reinit_clean = check_clean_fxsave(g_fpu_init_fxsave);

        oz::sys_cap_delete(bat);
        oz::sys_cap_delete(tcb);
        oz::sys_vspace_unmap_range(oz::CAP_SELF_VSPACE, STK_VA, 16384);
        oz::sys_cap_delete(stk);

        TEST_REPORT("KTEST", "Eager FPU/SSE isolation: new thread & SetContext reset (FCW=0x037F, MXCSR=0x1F80, xmm=0)",
                    first_boot_clean && reinit_clean);
    }

    // 2. Preservation across SchedNodeOp::Switch, IPC Call/Reply & IRQ preemption
    {
        auto verify_fxsave_matches = [](const std::uint8_t* got, const std::uint8_t* expected) -> bool {
            if (got[0] != expected[0] || got[1] != expected[1]) return false;
            if (got[24] != expected[24] || got[25] != expected[25] ||
                got[26] != expected[26] || got[27] != expected[27]) return false;
            for (int i = 160; i < 416; ++i) {
                if (got[i] != expected[i]) return false;
            }
            return true;
        };

        // (a) SchedNodeOp::Switch
        std::uint32_t t_sw = ktest_make_worker(fpu_clobber_switch_worker, 0x700931000000ULL);
        std::uint32_t b_sw = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(t_sw, b_sw);
        {
            __builtin_memset(g_fpu_out_fxsave, 0, sizeof(g_fpu_out_fxsave));
            std::uint64_t ctrl = oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY);
            std::uint64_t bat_cptr = oz::to_root_cptr(oz::CAP_ROOT_SCHED_NODE);
            std::uint64_t op = static_cast<std::uint64_t>(oz::SchedNodeOp::Switch);
            std::uint64_t callee_cptr = oz::to_root_cptr(b_sw);
            __asm__ volatile(
                "xor %%r10d, %%r10d\n"
                "xor %%r8d, %%r8d\n"
                "xor %%r9d, %%r9d\n"
                "mov %5, %%r12\n"
                "xor %%r13d, %%r13d\n"
                "fxrstor64 (%3)\n"
                "syscall\n"
                "fxsave64 (%4)\n"
                : "+a"(ctrl), "+D"(bat_cptr), "+S"(op)
                : "r"(g_fpu_pat_a), "r"(g_fpu_out_fxsave), "r"(callee_cptr), "d"(50000ULL)
                : "rcx", "r11", "r8", "r9", "r10", "r12", "r13", "memory"
            );
        }
        bool switch_preserved = verify_fxsave_matches(g_fpu_out_fxsave, g_fpu_pat_a);
        oz::sys_cap_delete(b_sw);
        oz::sys_cap_delete(t_sw);

        // (b) IPC Call / Reply
        oz::sys_endpoint_create(oz::CAP_RAM, &g_fpu_ep_cli, &g_fpu_ep_srv);
        g_fpu_srv_ran = false;
        std::uint32_t t_ipc = ktest_make_worker(fpu_ipc_srv_worker, 0x700932000000ULL);
        std::uint32_t b_ipc = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(t_ipc, b_ipc);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_ipc, 50000);
        {
            __builtin_memset(g_fpu_out_fxsave, 0, sizeof(g_fpu_out_fxsave));
            std::uint64_t ctrl = oz::pack_ipc_ctrl(oz::Syscall::Call);
            std::uint64_t ep_cptr = oz::to_root_cptr(g_fpu_ep_cli);
            std::uint64_t d0 = 0x11;
            __asm__ volatile(
                "xor %%r10d, %%r10d\n"
                "xor %%r8d, %%r8d\n"
                "xor %%r9d, %%r9d\n"
                "xor %%r12d, %%r12d\n"
                "xor %%r13d, %%r13d\n"
                "fxrstor64 (%3)\n"
                "syscall\n"
                "fxsave64 (%4)\n"
                : "+a"(ctrl), "+D"(ep_cptr), "+S"(d0)
                : "r"(g_fpu_pat_a), "r"(g_fpu_out_fxsave), "d"(0ULL)
                : "rcx", "r11", "r8", "r9", "r10", "r12", "r13", "memory"
            );
        }
        bool ipc_preserved = g_fpu_srv_ran && verify_fxsave_matches(g_fpu_out_fxsave, g_fpu_pat_a);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_ipc, 50000);
        oz::sys_cap_delete(b_ipc);
        oz::sys_cap_delete(t_ipc);
        oz::sys_cap_delete(g_fpu_ep_cli);
        oz::sys_cap_delete(g_fpu_ep_srv);

        // (c) IRQ preemption
        g_fpu_irq_cap = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x4F);
        g_fpu_irq_notif = oz::sys_notification_create(oz::CAP_RAM);
        g_fpu_irq_handled = false;
        std::uint32_t t_irq = ktest_make_worker(fpu_irq_handler_worker, 0x700933000000ULL);
        std::uint32_t b_irq = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(t_irq, b_irq);
        ktest_bind_irq_notif(g_fpu_irq_cap, g_fpu_irq_notif, 1ULL);
        oz::sys_irq_bind_sched_node(g_fpu_irq_cap, b_irq);
        oz::sys_irq_configure_budget(g_fpu_irq_cap, 50000, 0);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_irq, 50000);
        {
            __builtin_memset(g_fpu_out_fxsave, 0, sizeof(g_fpu_out_fxsave));
            std::uint64_t ctrl = oz::pack_ipc_ctrl(oz::Syscall::Call);
            std::uint64_t irq_cptr = oz::to_root_cptr(g_fpu_irq_cap);
            std::uint64_t trig_op = static_cast<std::uint64_t>(oz::IRQOp::Trigger);
            __asm__ volatile(
                "xor %%r10d, %%r10d\n"
                "xor %%r8d, %%r8d\n"
                "xor %%r9d, %%r9d\n"
                "xor %%r12d, %%r12d\n"
                "xor %%r13d, %%r13d\n"
                "fxrstor64 (%3)\n"
                "syscall\n"
                "fxsave64 (%4)\n"
                : "+a"(ctrl), "+D"(irq_cptr), "+S"(trig_op)
                : "r"(g_fpu_pat_c), "r"(g_fpu_out_fxsave), "d"(0ULL)
                : "rcx", "r11", "r8", "r9", "r10", "r12", "r13", "memory"
            );
        }
        bool irq_preserved = g_fpu_irq_handled && verify_fxsave_matches(g_fpu_out_fxsave, g_fpu_pat_c);
        oz::sys_irq_configure_budget(g_fpu_irq_cap, 0, 0);
        oz::sys_cap_delete(b_irq);
        oz::sys_cap_delete(t_irq);
        oz::sys_cap_delete(g_fpu_irq_notif);
        oz::sys_cap_delete(g_fpu_irq_cap);

        TEST_REPORT("KTEST", "Eager FPU/SSE preservation across SchedNodeOp::Switch, IPC Call/Reply & IRQ preemption",
                    switch_preserved && ipc_preserved && irq_preserved);
    }
}

} // namespace

extern "C" void fpu_clean_worker_body() {
    fpu_clean_worker_body_impl();
}

namespace {

REGISTER_TEST_SUITE("sched/sse_fpu_isolation", run_sse_fpu_isolation_tests);


// =============================================================================
// 38. SchedNode-Centric Unified Dispatch Exit Regression Tests
// =============================================================================
static std::uint32_t g_ude_notif = 0;
static volatile int g_ude_wait_res = -999;
static volatile std::uint64_t g_ude_wait_badge = 0;

static void ude_notif_wait_worker() {
    std::uint64_t badge = 0;
    g_ude_wait_res = oz::sys_notification_wait(g_ude_notif, &badge);
    g_ude_wait_badge = badge;
    worker_exit();
}

static std::uint32_t g_ude_fault_ep_c = 0;
static std::uint32_t g_ude_fault_ep_s = 0;
static std::uint32_t g_ude_fault_client_tcb = 0;
static volatile int g_ude_cancel_fault_res = -999;

static void ude_fault_client_worker() {
    volatile std::uint64_t* bad = reinterpret_cast<volatile std::uint64_t*>(0x555600008000ULL);
    *bad = 1;
    worker_exit();
}

static void ude_fault_pager_worker() {
    oz::IPCMessage req{};
    oz::sys_recv(g_ude_fault_ep_s, &req);
    g_ude_cancel_fault_res = oz::sys_tcb_cancel_ipc(g_ude_fault_client_tcb);
    worker_exit();
}

static std::uint32_t g_ude_chain_ep_c = 0;
static std::uint32_t g_ude_chain_ep_s = 0;
static std::uint32_t g_ude_srv_tcb = 0;
static std::uint32_t g_ude_w_bat = 0;
static volatile bool g_ude_srv_entered = false;
static volatile bool g_ude_srv_spin = true;
static volatile bool g_ude_srv_finished = false;
static volatile std::int64_t g_ude_w_bind_res = -999;

static void ude_chain_srv_worker() {
    oz::IPCMessage req{}, rep{};
    oz::sys_recv(g_ude_chain_ep_s, &req);
    g_ude_srv_entered = true;
    while (g_ude_srv_spin) {
        __asm__ volatile("pause");
    }
    g_ude_srv_finished = true;
    oz::sys_reply(&rep);
    worker_exit();
}

static void ude_chain_cli_worker() {
    oz::IPCMessage req{}, rep{};
    oz::sys_call(g_ude_chain_ep_c, &req, &rep);
    worker_exit();
}

static void ude_rebind_srv_worker() {
    g_ude_w_bind_res = oz::sys_tcb_bind_sched_node(g_ude_srv_tcb, g_ude_w_bat);
    worker_exit();
}

void run_sched_unified_dispatch_exit_tests() {
    oz::sys_debug_print("\n\r--- 38. SchedNode-Centric Unified Dispatch Exit Tests ---\n\r");

    // 1. NotifOp::Wait unified exit (block -> signal resume, block -> notif delete CANCELLED resume)
    {
        g_ude_notif = oz::sys_notification_create(oz::CAP_RAM);

        std::uint32_t t1 = ktest_make_worker(ude_notif_wait_worker, 0x700F00000000ULL);
        std::uint32_t b1 = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(t1, b1);

        g_ude_wait_res = -999;
        g_ude_wait_badge = 0;
        SchedResult r1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b1, 50000);
        ktest_notif_signal(g_ude_notif, 0xCAFE01ULL);
        SchedResult r1_res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b1, 50000);
        bool sig_ok = (r1.reason == SchedReason::BLOCKED &&
                       r1_res.reason == SchedReason::ORPHANED &&
                       g_ude_wait_res == 0 && g_ude_wait_badge == 0xCAFE01ULL);

        std::uint32_t t2 = ktest_make_worker(ude_notif_wait_worker, 0x700F01000000ULL);
        std::uint32_t b2 = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(t2, b2);

        g_ude_wait_res = -999;
        SchedResult r2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b2, 50000);
        oz::sys_cap_revoke(g_ude_notif);
        oz::sys_cap_delete(g_ude_notif);
        g_ude_notif = 0;
        SchedResult r2_res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b2, 50000);
        bool del_ok = (r2.reason == SchedReason::BLOCKED &&
                       r2_res.reason == SchedReason::ORPHANED &&
                       g_ude_wait_res == oz::SYS_ERR_CANCELLED);

        oz::sys_cap_delete(b1);
        oz::sys_cap_delete(t1);
        oz::sys_cap_delete(b2);
        oz::sys_cap_delete(t2);

        TEST_REPORT("KTEST", "UnifiedExit [1/3] NotifOp::Wait blocks & resumes on signal/delete via unified exit",
                    sig_ok && del_ok);
    }

    // 2. TCBOp::CancelIPC on BlockedOnFault caller from leaf pager unwinds with BLOCKED
    {
        oz::sys_endpoint_create(oz::CAP_RAM, &g_ude_fault_ep_c, &g_ude_fault_ep_s);
        std::uint32_t fn = oz::sys_notification_create(oz::CAP_RAM);

        std::uint32_t cli_tcb = ktest_make_worker(ude_fault_client_worker, 0x700F02000000ULL);
        std::uint32_t cli_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        g_ude_fault_client_tcb = cli_tcb;
        oz::sys_tcb_set_fault_endpoint(cli_tcb, g_ude_fault_ep_c, (1u << 14));
        ktest_bind_tcb_fault_notif(cli_tcb, fn, 0xFB01ULL);
        oz::sys_tcb_bind_sched_node(cli_tcb, cli_bat);

        std::uint32_t pager_tcb = ktest_make_worker(ude_fault_pager_worker, 0x700F03000000ULL);
        std::uint32_t pager_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(pager_tcb, pager_bat);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, pager_bat, 50000); // pager waits in Recv

        g_ude_cancel_fault_res = -999;
        SchedResult r_cli = ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_bat, 50000);
        std::uint64_t fbdg = 0;
        bool notif_ok = (oz::sys_notification_poll(fn, &fbdg) == 0 && fbdg == 0xFB01ULL);

        // Resume pager on pager_bat so it stores g_ude_cancel_fault_res and exits
        SchedResult r_pager = ktest_switch(oz::CAP_ROOT_SCHED_NODE, pager_bat, 50000);

        oz::sys_cap_delete(pager_bat);
        oz::sys_cap_delete(pager_tcb);
        oz::sys_cap_delete(cli_bat);
        oz::sys_cap_delete(cli_tcb);
        oz::sys_cap_delete(fn);
        oz::sys_cap_delete(g_ude_fault_ep_c);
        oz::sys_cap_delete(g_ude_fault_ep_s);
        g_ude_fault_ep_c = 0;
        g_ude_fault_ep_s = 0;

        TEST_REPORT("KTEST", "UnifiedExit [2/3] Leaf CancelIPC on Fault-IPC caller unwinds BlockedOnFault w/ BLOCKED",
                    r_cli.reason == SchedReason::BLOCKED &&
                    notif_ok &&
                    r_pager.reason == SchedReason::ORPHANED &&
                    g_ude_cancel_fault_res == 0);
    }

    // 3. Active-sched mismatch (BindSchedNode/Switch onto other-chain server) & target==S IDLE rebind
    {
        oz::sys_endpoint_create(oz::CAP_RAM, &g_ude_chain_ep_c, &g_ude_chain_ep_s);

        std::uint32_t srv_tcb = ktest_make_worker(ude_chain_srv_worker, 0x700F04000000ULL);
        std::uint32_t srv_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        g_ude_srv_tcb = srv_tcb;
        oz::sys_tcb_bind_sched_node(srv_tcb, srv_bat);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000); // S waits in Recv

        std::uint32_t cli_tcb = ktest_make_worker(ude_chain_cli_worker, 0x700F05000000ULL);
        std::uint32_t cli_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(cli_tcb, cli_bat);

        g_ude_srv_entered = false;
        g_ude_srv_spin = true;
        g_ude_srv_finished = false;
        SchedResult r_to = ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_bat, 10000); // C -> S times out; cli_bat IDLE, S Runnable on cli_bat

        // (3a) W rebinds its running sched w_bat onto S (whose active_sched is cli_bat != w_bat)
        std::uint32_t w_tcb = ktest_make_worker(ude_rebind_srv_worker, 0x700F06000000ULL);
        std::uint32_t w_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        g_ude_w_bat = w_bat;
        g_ude_w_bind_res = -999;
        oz::sys_tcb_bind_sched_node(w_tcb, w_bat);
        SchedResult r_w_rebind = ktest_switch(oz::CAP_ROOT_SCHED_NODE, w_bat, 50000);
        SchedResult r_w_idle_sw = ktest_switch(oz::CAP_ROOT_SCHED_NODE, w_bat, 50000);
        oz::sys_tcb_bind_sched_node(w_tcb, w_bat);
        SchedResult r_w_done = ktest_switch(oz::CAP_ROOT_SCHED_NODE, w_bat, 50000);

        // (3b) Rebind IDLE cli_bat directly to S (target_thread == S while C -> S)
        std::int64_t rebind_s_res = oz::sys_tcb_bind_sched_node(srv_tcb, cli_bat);
        SchedResult r_s_mismatch = ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_bat, 50000);
        std::int64_t cancel_c_res = oz::sys_tcb_cancel_ipc(cli_tcb);
        g_ude_srv_spin = false;
        SchedResult r_s_done = ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_bat, 50000);

        oz::sys_cap_delete(w_bat);
        oz::sys_cap_delete(w_tcb);
        oz::sys_cap_delete(cli_bat);
        oz::sys_cap_delete(cli_tcb);
        oz::sys_cap_delete(srv_bat);
        oz::sys_cap_delete(srv_tcb);
        oz::sys_cap_delete(g_ude_chain_ep_c);
        oz::sys_cap_delete(g_ude_chain_ep_s);
        g_ude_chain_ep_c = 0;
        g_ude_chain_ep_s = 0;

        TEST_REPORT("KTEST", "UnifiedExit [3/3] Active-sched mismatch (BindSchedNode/Switch) BLOCKED & target==S IDLE rebind",
                    r_to.reason == SchedReason::TIMEOUT &&
                    g_ude_srv_entered &&
                    r_w_rebind.reason == SchedReason::BLOCKED &&
                    r_w_idle_sw.reason == SchedReason::BLOCKED &&
                    r_w_done.reason == SchedReason::ORPHANED &&
                    g_ude_w_bind_res == 0 &&
                    rebind_s_res == 0 &&
                    r_s_mismatch.reason == SchedReason::BLOCKED &&
                    cancel_c_res == 0 &&
                    r_s_done.reason == SchedReason::ORPHANED &&
                    g_ude_srv_finished);
    }
}

REGISTER_TEST_SUITE("sched/sched_unified_dispatch_exit", run_sched_unified_dispatch_exit_tests);


// ===========================================================================
// Pull State Query Tests (Issue 0108)
// ===========================================================================

static void p108_busy_loop_worker() {
    while (true) {
        __asm__ volatile("pause");
    }
}

static std::uint32_t g_p108_wait_notif = 0;
static void p108_wait_notif_worker() {
    std::uint64_t lo = 0, hi = 0;
    oz::sys_notification_wait(g_p108_wait_notif, &lo, &hi);
    worker_exit();
}

static std::uint32_t g_p108_parent_sched = 0;
static std::uint32_t g_p108_child_sched = 0;
static std::uint64_t g_p108_child_time_limit = 0;
static volatile std::int64_t g_p108_parent_switch_res = -999;
static void p108_delegator_worker() {
    g_p108_parent_switch_res = oz::sys_sched_node_switch(g_p108_parent_sched, g_p108_child_sched, g_p108_child_time_limit);
    worker_exit();
}

static std::uint32_t g_p108_cli_send_ep = 0;
static volatile int g_p108_cli_call_res = -999;
static volatile std::uint64_t g_p108_cli_reply_val = 0;
static void p108_peer_closed_client_worker() {
    oz::IPCMessage req{};
    oz::IPCMessage rep{};
    req.data[0] = 0xCAFE108ULL;
    g_p108_cli_call_res = oz::sys_call_ext(g_p108_cli_send_ep, &req, &rep, 0, 0);
    g_p108_cli_reply_val = rep.data[0];
    worker_exit();
}

static std::uint32_t g_p108_srv_recv_ep = 0;
static volatile int g_p108_srv_recv_res = -999;
static volatile std::uint64_t g_p108_srv_recv_data0 = 0;
static volatile std::uint64_t g_p108_srv_recv_badge = 0;
static volatile int g_p108_srv_rr_res = -999;
static void p108_peer_closed_server_worker() {
    oz::IPCMessage req{};
    oz::IPCMessage dummy{};
    g_p108_srv_recv_res = oz::sys_recv(g_p108_srv_recv_ep, &req, oz::IPC_FLAG_NONBLOCK);
    g_p108_srv_recv_data0 = req.data[0];
    g_p108_srv_recv_badge = req.badge;
    if (g_p108_srv_recv_res == 0) {
        oz::IPCMessage rep{};
        rep.data[0] = 0xBEEF108ULL;
        g_p108_srv_rr_res = oz::sys_reply_and_recv(g_p108_srv_recv_ep, &rep, &dummy, oz::IPC_FLAG_NONBLOCK);
    }
    worker_exit();
}

static volatile std::uint64_t g_p108_pf_va = 0;
static void p108_pf_worker() {
    volatile std::uint64_t* ptr = reinterpret_cast<volatile std::uint64_t*>(g_p108_pf_va);
    *ptr = 0x108ULL;
    worker_exit();
}

static void p108_ud_worker() {
    __asm__ volatile("ud2");
    worker_exit();
}

static void p108_recovery_worker() {
    worker_exit();
}

static void run_pull_state_query_tests() {
    oz::sys_debug_print("\n\r--- [Pull State Query Tests (Issue 0108)] ---\n\r");

    // [1/5] Stateless SchedNodeOp::GetState: state/dispatch_state/remaining/has_callee/has_tcb
    {
        // Root sched reports RUNNING / Active / infinite / has_tcb
        oz::SchedNodeStateInfo root_info{};
        int r_root = oz::sys_sched_node_get_state(oz::CAP_ROOT_SCHED_NODE, &root_info);
        bool root_ok = (r_root == 0 &&
                        root_info.state == oz::SchedNodeState::RUNNING &&
                        root_info.dispatch_state == oz::SchedNodeDispatchState::Active &&
                        root_info.is_infinite &&
                        !root_info.has_callee &&
                        root_info.has_tcb &&
                        root_info.remaining_us == ~0ULL);

        // Unbound -> Ready -> TIMEOUT (idempotent stateless reads)
        std::uint32_t b_to = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::SchedNodeStateInfo b_unbound{};
        int r_unb = oz::sys_sched_node_get_state(b_to, &b_unbound);

        std::uint32_t t_to = ktest_make_worker(p108_busy_loop_worker, 0x700F20000000ULL);
        oz::sys_tcb_bind_sched_node(t_to, b_to);
        oz::SchedNodeStateInfo b_ready{};
        int r_rdy = oz::sys_sched_node_get_state(b_to, &b_ready);

        std::int64_t sw_to = oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, b_to, 5000);
        oz::SchedNodeStateInfo b_after_to1{}, b_after_to2{};
        int r_bto1 = oz::sys_sched_node_get_state(b_to, &b_after_to1);
        int r_bto2 = oz::sys_sched_node_get_state(b_to, &b_after_to2);

        bool timeout_ok = (r_unb == 0 && b_unbound.state == oz::SchedNodeState::WAIT_START &&
                           b_unbound.dispatch_state == oz::SchedNodeDispatchState::Unready &&
                           !b_unbound.has_tcb && !b_unbound.has_callee &&
                           r_rdy == 0 && b_ready.state == oz::SchedNodeState::WAIT_START &&
                           b_ready.dispatch_state == oz::SchedNodeDispatchState::Ready &&
                           b_ready.has_tcb && !b_ready.has_callee &&
                           sw_to == 0 &&
                           r_bto1 == 0 && r_bto2 == 0 &&
                           b_after_to1.state == oz::SchedNodeState::WAIT_START &&
                           b_after_to1.dispatch_state == oz::SchedNodeDispatchState::Ready &&
                           b_after_to1.remaining_us == 0 &&
                           b_after_to2.state == b_after_to1.state &&
                           b_after_to2.dispatch_state == b_after_to1.dispatch_state &&
                           b_after_to2.remaining_us == 0);

        oz::sys_cap_delete(b_to);
        oz::sys_cap_delete(t_to);

        // BLOCKED unwind & latest Ready recovery reflected
        std::uint32_t ns = 0, nr = 0;
        oz::sys_notification_create_pair(oz::CAP_RAM, &ns, &nr);
        g_p108_wait_notif = nr;
        std::uint32_t t_blk = ktest_make_worker(p108_wait_notif_worker, 0x700F21000000ULL);
        std::uint32_t b_blk = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(t_blk, b_blk);

        std::int64_t sw_blk = oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, b_blk, 50000);
        oz::SchedNodeStateInfo b_blocked{}, b_recovered{};
        oz::sys_sched_node_get_state(b_blk, &b_blocked);

        oz::sys_notification_signal(ns, 0x1ULL, 0);
        oz::sys_sched_node_get_state(b_blk, &b_recovered);

        bool blocked_ok = (sw_blk == 0 &&
                           b_blocked.state == oz::SchedNodeState::WAIT_START &&
                           b_blocked.dispatch_state == oz::SchedNodeDispatchState::Unready &&
                           b_blocked.has_tcb && b_blocked.remaining_us > 0 &&
                           b_recovered.state == oz::SchedNodeState::WAIT_START &&
                           b_recovered.dispatch_state == oz::SchedNodeDispatchState::Ready);

        // ORPHANED unwind when worker exits
        std::int64_t sw_orph = oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, b_blk, 50000);
        oz::SchedNodeStateInfo b_orph{};
        oz::sys_sched_node_get_state(b_blk, &b_orph);
        bool orphaned_ok = (sw_orph == 0 && !b_orph.has_tcb &&
                            b_orph.dispatch_state == oz::SchedNodeDispatchState::Unready &&
                            b_orph.remaining_us > 0);

        oz::sys_cap_delete(b_blk);
        oz::sys_cap_delete(t_blk);
        oz::sys_cap_delete(ns);
        oz::sys_cap_delete(nr);

        // Frozen subchain (WAIT_START): parent_b -> child_b; revoke child_b -> parent_b Doorbell fires & !has_callee
        std::uint32_t p_t = ktest_make_worker(p108_delegator_worker, 0x700F22000000ULL);
        std::uint32_t c_t = ktest_make_worker(p108_busy_loop_worker, 0x700F23000000ULL);
        std::uint32_t p_b = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t c_b = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t p_notif = oz::sys_notification_create(oz::CAP_RAM);
        ktest_bind_sched_node_notif(p_b, p_notif, 0x1080ULL);
        g_p108_parent_sched = p_b;
        g_p108_child_sched = c_b;
        g_p108_child_time_limit = 50000;
        g_p108_parent_switch_res = -999;
        oz::sys_tcb_bind_sched_node(p_t, p_b);
        oz::sys_tcb_bind_sched_node(c_t, c_b);

        std::int64_t sw_frz = oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, p_b, 5000);
        oz::SchedNodeStateInfo p_frozen{}, p_after_child_rev{};
        int r_frz = oz::sys_sched_node_get_state(p_b, &p_frozen);
        std::uint64_t dummy_p = 0;
        oz::sys_notification_poll(p_notif, &dummy_p); // drain initial Ready/timeout signal
        oz::sys_cap_revoke(c_b);
        std::uint64_t rev_sig = 0;
        int rev_poll = oz::sys_notification_poll(p_notif, &rev_sig);
        int r_after_rev = oz::sys_sched_node_get_state(p_b, &p_after_child_rev);
        std::int64_t sw_res = oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, p_b, 50000);

        bool frozen_ok = (sw_frz == 0 && sw_res == 0 && g_p108_parent_switch_res == 0 &&
                          r_frz == 0 && p_frozen.state == oz::SchedNodeState::WAIT_START &&
                          p_frozen.has_callee && p_frozen.remaining_us == 0 &&
                          rev_poll == 0 && rev_sig == 0x1080ULL &&
                          r_after_rev == 0 &&
                          p_after_child_rev.state == oz::SchedNodeState::WAIT_START &&
                          !p_after_child_rev.has_callee);

        oz::sys_cap_delete(p_notif);
        oz::sys_cap_delete(c_b);
        oz::sys_cap_delete(p_b);
        oz::sys_cap_delete(p_t);
        oz::sys_cap_delete(c_t);

        TEST_REPORT("KTEST", "Pull108 [1/5] Stateless GetState (idempotent, has_callee/has_tcb, unwind Doorbell)",
                    root_ok && timeout_ok && blocked_ok && orphaned_ok && frozen_ok);
    }

    // [2/5] SchedNodeOp::GetState: rights, reserved flag & input-cap validation
    {
        std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b_use = oz::sys_cap_mint(
            b, oz::CapRights::for_sched_node(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::SchedNode::USE).raw());
        std::uint32_t b_bn = oz::sys_cap_mint(
            b, oz::CapRights::for_sched_node(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::SchedNode::BIND_NOTIF).raw());
        std::uint32_t b_rs = oz::sys_cap_mint(
            b, oz::CapRights::for_sched_node(oz::SlotRights::ALL, oz::CommRights::NONE, oz::ObjectRights::SchedNode::READ_STATE).raw());

        oz::SchedNodeStateInfo info{};
        int e_use = oz::sys_sched_node_get_state(b_use, &info);
        int e_bn  = oz::sys_sched_node_get_state(b_bn, &info);
        int ok_rs = oz::sys_sched_node_get_state(b_rs, &info);

        auto bad_flag = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call),
            oz::to_root_cptr(b),
            static_cast<std::uint64_t>(oz::SchedNodeOp::GetState),
            0x1ULL);
        auto bad_cap = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY),
            oz::to_root_cptr(b),
            static_cast<std::uint64_t>(oz::SchedNodeOp::GetState),
            0, 0, 0, 0,
            oz::to_root_cptr(b_use));

        oz::SchedNodeStateInfo h_info{};
        auto h = oz::SchedNodeHandle::borrow_root_slot(b_rs);
        std::int64_t h_res = h.get_state(&h_info);

        oz::sys_cap_delete(b_use);
        oz::sys_cap_delete(b_bn);
        oz::sys_cap_delete(b_rs);
        oz::sys_cap_delete(b);

        TEST_REPORT("KTEST", "Pull108 [2/5] SchedNodeOp::GetState rights, reserved flag & input-cap validation",
                    e_use == oz::SYS_ERR_PERM && e_bn == oz::SYS_ERR_PERM && ok_rs == 0 &&
                    bad_flag.code == 0 && static_cast<std::int64_t>(bad_flag.rsi) == oz::SYS_ERR_INVALID &&
                    bad_cap.code == oz::SYS_ERR_INVALID &&
                    h_res == 0 && h_info.state == oz::SchedNodeState::WAIT_START);
    }

    // [3/5] RecvEndpoint: Recv(NONBLOCK) & ReplyRecv(NONBLOCK) return SYS_ERR_WOULDBLOCK without send_cap_count_ (Issue 0135)
    {
        std::uint32_t ep_recv = oz::sys_retype_recv_endpoint(oz::CAP_RAM);
        oz::IPCMessage dummy{};
        int r_fresh = oz::sys_recv(ep_recv, &dummy, oz::IPC_FLAG_NONBLOCK);

        std::uint32_t ep_send = oz::g_slot_allocator.allocate_one();
        oz::sys_recv_endpoint_create_sender(ep_recv, ep_send, oz::CapRights::ALL, 0x42ULL);
        int r_open = oz::sys_recv(ep_recv, &dummy, oz::IPC_FLAG_NONBLOCK);

        std::uint32_t ns = 0, nr = 0;
        oz::sys_notification_create_pair(oz::CAP_RAM, &ns, &nr);
        oz::sys_endpoint_bind_notification(ep_recv, ns, 0x80ULL, 0);
        oz::sys_cap_delete(ep_send);
        std::uint64_t nlo = 0;
        int n_poll = oz::sys_notification_poll(nr, &nlo); // No implicit bound_notif on send cap delete
        int r_closed = oz::sys_recv(ep_recv, &dummy, oz::IPC_FLAG_NONBLOCK);
        auto eh = oz::EndpointHandle::borrow_root_slot(ep_recv);
        auto eh_res = eh.recv(oz::CPTR_NULL, /*nonblock=*/true);

        // Queued send_waiter precedence: delete last SendEndpoint while client is blocked in Call
        std::uint32_t ep_send2 = oz::g_slot_allocator.allocate_one();
        oz::sys_recv_endpoint_create_sender(ep_recv, ep_send2, oz::CapRights::ALL, 0x99ULL);
        g_p108_cli_send_ep = ep_send2;
        g_p108_cli_call_res = -999;
        g_p108_cli_reply_val = 0;
        std::uint32_t cli_t = ktest_make_worker(p108_peer_closed_client_worker, 0x700F24000000ULL);
        std::uint32_t cli_b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(cli_t, cli_b);
        SchedResult cli_sw = ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_b, 50000);
        oz::sys_cap_delete(ep_send2);

        g_p108_srv_recv_ep = ep_recv;
        g_p108_srv_recv_res = -999;
        g_p108_srv_recv_data0 = 0;
        g_p108_srv_recv_badge = 0;
        g_p108_srv_rr_res = -999;
        std::uint32_t srv_t = ktest_make_worker(p108_peer_closed_server_worker, 0x700F29000000ULL);
        std::uint32_t srv_b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(srv_t, srv_b);
        SchedResult srv_sw = ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_b, 50000);   // Recv rendezvouses -> srv runs on cli_b, srv_b returns BLOCKED
        SchedResult cli_fin = ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_b, 50000);  // srv replies (ReplyRecv returns WOULDBLOCK), client exits on cli_b
        SchedResult srv_fin = ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_b, 50000);  // srv stores r_rr & exits

        oz::sys_cap_delete(srv_b);
        oz::sys_cap_delete(srv_t);
        oz::sys_cap_delete(cli_b);
        oz::sys_cap_delete(cli_t);
        oz::sys_cap_delete(ns);
        oz::sys_cap_delete(nr);
        oz::sys_cap_delete(ep_recv);

        TEST_REPORT("KTEST", "Pull108 [3/5] RecvEndpoint Recv/ReplyRecv(NONBLOCK) WOULDBLOCK & no count-0 notif",
                    r_fresh == oz::SYS_ERR_WOULDBLOCK &&
                    r_open == oz::SYS_ERR_WOULDBLOCK &&
                    n_poll == oz::SYS_ERR_WOULDBLOCK &&
                    r_closed == oz::SYS_ERR_WOULDBLOCK &&
                    eh_res.code == oz::SYS_ERR_WOULDBLOCK &&
                    cli_sw.reason == SchedReason::BLOCKED &&
                    srv_sw.reason == SchedReason::BLOCKED &&
                    cli_fin.reason == SchedReason::ORPHANED &&
                    srv_fin.reason == SchedReason::ORPHANED &&
                    g_p108_srv_recv_res == 0 &&
                    g_p108_srv_recv_data0 == 0xCAFE108ULL &&
                    g_p108_srv_recv_badge == 0x99ULL &&
                    g_p108_srv_rr_res == oz::make_recv_phase_error(oz::SYS_ERR_WOULDBLOCK) &&
                    oz::is_reply_completed_error(g_p108_srv_rr_res) &&
                    oz::unwrap_recv_phase_error(g_p108_srv_rr_res) == oz::SYS_ERR_WOULDBLOCK &&
                    g_p108_cli_call_res == 0 && g_p108_cli_reply_val == 0xBEEF108ULL);
    }

    // [4/5] TCBOp::GetFaultInfo: #PF, #UD, Fault IPC cancel fallback & SetContext/ResumeFault lifecycle
    {
        // (a) #PF without Fault EP
        g_p108_pf_va = 0x555600020000ULL;
        std::uint32_t t_pf = ktest_make_worker(p108_pf_worker, 0x700F25000000ULL);
        std::uint32_t b_pf = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t fns = 0, fnr = 0;
        oz::sys_notification_create_pair(oz::CAP_RAM, &fns, &fnr);
        oz::sys_tcb_set_fault_notification(t_pf, fns, 0x1081ULL, 0);
        oz::sys_tcb_bind_sched_node(t_pf, b_pf);

        SchedResult r_pf = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_pf, 50000);
        std::uint64_t flo = 0;
        int f_poll = oz::sys_notification_poll(fnr, &flo);
        oz::TcbFaultInfo fi1{}, fi2{}, fi_after_ctx{}, fi_after_res{};
        int g1 = oz::sys_tcb_get_fault_info(t_pf, &fi1);
        int g2 = oz::sys_tcb_get_fault_info(t_pf, &fi2);
        int sctx = oz::sys_tcb_set_context(
            t_pf, reinterpret_cast<std::uint64_t>(p108_recovery_worker), 0x700F25000000ULL + 16384);
        int g3 = oz::sys_tcb_get_fault_info(t_pf, &fi_after_ctx);
        int rf = oz::sys_tcb_resume_fault(t_pf);
        int g4 = oz::sys_tcb_get_fault_info(t_pf, &fi_after_res);

        bool pf_ok = (r_pf.reason == SchedReason::BLOCKED &&
                      f_poll == 0 && flo == 0x1081ULL &&
                      g1 == 0 && fi1.vector == 14 && fi1.fault_addr == g_p108_pf_va &&
                      fi1.rip != 0 && fi1.rsp != 0 && (fi1.error_code & 0x2ULL) != 0 &&
                      g2 == 0 && fi2.vector == fi1.vector && fi2.fault_addr == fi1.fault_addr &&
                      fi2.rip == fi1.rip && fi2.rsp == fi1.rsp &&
                      sctx == 0 && g3 == 0 && fi_after_ctx.vector == 14 &&
                      fi_after_ctx.fault_addr == g_p108_pf_va &&
                      rf == 0 && g4 == oz::SYS_ERR_INVALID_STATE);

        oz::sys_cap_delete(b_pf);
        oz::sys_cap_delete(t_pf);

        // (b) #UD
        std::uint32_t t_ud = ktest_make_worker(p108_ud_worker, 0x700F26000000ULL);
        std::uint32_t b_ud = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_set_fault_notification(t_ud, fns, 0x1082ULL, 0);
        oz::sys_tcb_bind_sched_node(t_ud, b_ud);
        SchedResult r_ud = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_ud, 50000);
        oz::TcbFaultInfo fi_ud{};
        int g_ud = oz::sys_tcb_get_fault_info(t_ud, &fi_ud);
        oz::sys_notification_poll(fnr, &flo);
        bool ud_ok = (r_ud.reason == SchedReason::BLOCKED &&
                      g_ud == 0 && fi_ud.vector == 6 && fi_ud.error_code == 0 &&
                      fi_ud.fault_addr == 0 && fi_ud.rip != 0 && fi_ud.rsp != 0);
        oz::sys_cap_delete(b_ud);
        oz::sys_cap_delete(t_ud);

        // (c) Fault IPC cancel fallback captures fault info
        std::uint32_t fep_c = 0, fep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &fep_c, &fep_s);
        std::uint32_t t_fc = ktest_make_worker(p108_pf_worker, 0x700F27000000ULL);
        std::uint32_t b_fc = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_set_fault_endpoint(t_fc, fep_c, oz::DEFAULT_FAULT_EP_MASK);
        oz::sys_tcb_set_fault_notification(t_fc, fns, 0x1083ULL, 0);
        oz::sys_tcb_bind_sched_node(t_fc, b_fc);
        SchedResult r_fc = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_fc, 50000);
        int g_before_cancel = oz::sys_tcb_get_fault_info(t_fc, &fi1);
        int c_res = oz::sys_tcb_cancel_ipc(t_fc);
        int fc_poll = oz::sys_notification_poll(fnr, &flo);
        oz::TcbFaultInfo fi_fc{};
        int g_fc = oz::sys_tcb_get_fault_info(t_fc, &fi_fc);
        bool fc_ok = (r_fc.reason == SchedReason::BLOCKED &&
                      g_before_cancel == oz::SYS_ERR_INVALID_STATE &&
                      c_res == 0 && fc_poll == 0 && flo == 0x1083ULL &&
                      g_fc == 0 && fi_fc.vector == 14 && fi_fc.fault_addr == g_p108_pf_va &&
                      fi_fc.rip != 0 && fi_fc.rsp != 0);

        oz::sys_cap_delete(b_fc);
        oz::sys_cap_delete(t_fc);
        oz::sys_cap_delete(fep_c);
        oz::sys_cap_delete(fep_s);
        oz::sys_cap_delete(fns);
        oz::sys_cap_delete(fnr);

        TEST_REPORT("KTEST", "Pull108 [4/5] TCBOp::GetFaultInfo #PF, #UD, Fault IPC cancel & ResumeFault lifecycle",
                    pf_ok && ud_ok && fc_ok);
    }

    // [5/5] TCBOp::GetFaultInfo: rights, state & input-cap validation
    {
        oz::TcbFaultInfo fi{};
        int e_self = oz::sys_tcb_get_fault_info(oz::CAP_SELF_TCB, &fi);

        std::uint32_t t_w = ktest_make_worker(p108_ud_worker, 0x700F28000000ULL);
        std::uint32_t b_w = oz::sys_sched_node_create(oz::CAP_RAM);
        int e_runnable = oz::sys_tcb_get_fault_info(t_w, &fi);

        oz::sys_tcb_bind_sched_node(t_w, b_w);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_w, 50000); // now BlockedOnFault

        std::uint32_t t_cfg = oz::sys_cap_mint(
            t_w, oz::CapRights::for_tcb(oz::SlotRights::ALL, oz::CommRights::NONE, oz::ObjectRights::Tcb::CONFIGURE).raw());
        std::uint32_t t_ctx = oz::sys_cap_mint(
            t_w, oz::CapRights::for_tcb(oz::SlotRights::ALL, oz::CommRights::NONE, oz::ObjectRights::Tcb::SET_CONTEXT).raw());
        std::uint32_t t_rs = oz::sys_cap_mint(
            t_w, oz::CapRights::for_tcb(oz::SlotRights::ALL, oz::CommRights::NONE, oz::ObjectRights::Tcb::READ_STATE).raw());

        int e_cfg = oz::sys_tcb_get_fault_info(t_cfg, &fi);
        int e_ctx = oz::sys_tcb_get_fault_info(t_ctx, &fi);
        int ok_rs = oz::sys_tcb_get_fault_info(t_rs, &fi);

        auto bad_cap = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY),
            oz::to_root_cptr(t_w),
            static_cast<std::uint64_t>(oz::TCBOp::GetFaultInfo),
            0, 0, 0, 0,
            oz::to_root_cptr(b_w));

        oz::TcbFaultInfo h_fi{};
        auto th = oz::TCBHandle::borrow_root_slot(t_rs);
        std::int64_t h_res = th.get_fault_info(&h_fi);

        oz::sys_cap_delete(t_cfg);
        oz::sys_cap_delete(t_ctx);
        oz::sys_cap_delete(t_rs);
        oz::sys_cap_delete(b_w);
        oz::sys_cap_delete(t_w);

        TEST_REPORT("KTEST", "Pull108 [5/5] TCBOp::GetFaultInfo rights, state & input-cap validation",
                    e_self == oz::SYS_ERR_INVALID_STATE &&
                    e_runnable == oz::SYS_ERR_INVALID_STATE &&
                    e_cfg == oz::SYS_ERR_PERM && e_ctx == oz::SYS_ERR_PERM &&
                    ok_rs == 0 && fi.vector == 6 &&
                    bad_cap.code == oz::SYS_ERR_INVALID &&
                    h_res == 0 && h_fi.vector == 6);
    }
}

REGISTER_TEST_SUITE("sched/pull_state_query", run_pull_state_query_tests);


// -----------------------------------------------------------------------------
// SchedNode 3-State (WAIT_START), CDT callee_cslot & Intermediate Revoke Tests (Issue 0110)
// -----------------------------------------------------------------------------
static std::uint32_t g_i110_b_self = 0;
static std::uint32_t g_i110_c_self = 0;
static std::uint32_t g_i110_f_self = 0;
static std::uint32_t g_i110_b_next = 0;
static std::uint32_t g_i110_c_next = 0;
static std::uint32_t g_i110_f_next = 0;
static std::uint32_t g_i110_revoke_cap = 0;
static bool          g_i110_delete_after_revoke = false;
static volatile bool g_i110_c_spin = false;
static volatile bool g_i110_c_resumed = false;
static volatile bool g_i110_d_resumed = false;
static volatile bool g_i110_b_entered = false;
static volatile bool g_i110_c_entered = false;
static volatile SchedReason g_i110_b_sw_reason = SchedReason::NONE;
static volatile SchedReason g_i110_c_sw_reason = SchedReason::NONE;

static void i110_f_worker() {
    ktest_switch(g_i110_f_self, g_i110_f_next, 50000);
    worker_exit();
}

static void i110_b_worker() {
    g_i110_b_entered = true;
    SchedResult r = ktest_switch(g_i110_b_self, g_i110_b_next, 50000);
    g_i110_b_sw_reason = r.reason;
    worker_exit();
}

static void i110_c_delegate_worker() {
    g_i110_c_entered = true;
    SchedResult r = ktest_switch(g_i110_c_self, g_i110_c_next, 50000);
    g_i110_c_sw_reason = r.reason;
    worker_exit();
}

static void i110_revoke_leaf_worker() {
    g_i110_c_entered = true;
    std::uint32_t target = g_i110_revoke_cap;
    bool do_del = g_i110_delete_after_revoke;
    if (target != 0) {
        oz::sys_cap_revoke(target);
        if (do_del) {
            oz::sys_cap_delete(target);
        }
    }
    while (g_i110_c_spin) {
        __asm__ volatile("pause");
    }
    g_i110_c_resumed = true;
    g_i110_d_resumed = true;
    worker_exit();
}

static void i110_spin_leaf_worker() {
    g_i110_c_entered = true;
    while (g_i110_c_spin) {
        __asm__ volatile("pause");
    }
    g_i110_c_resumed = true;
    worker_exit();
}

void run_sched_node_3state_and_revoke_tests() {
    oz::sys_debug_print("\n\r--- [SchedNode 3-State & Intermediate Revoke Tests (Issue 0110)] ---\n\r");

    // [1/4] Active A->B->C: revoke B's delegation cap while B survives -> A gets Doorbell, B->C stays frozen
    {
        g_i110_b_entered = false;
        g_i110_c_entered = false;
        g_i110_c_resumed = false;
        g_i110_c_spin = false;
        g_i110_b_sw_reason = SchedReason::NONE;
        g_i110_delete_after_revoke = false;

        std::uint32_t c_tcb = ktest_make_worker(i110_revoke_leaf_worker, 0x700F40000000ULL);
        std::uint32_t c_b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(c_tcb, c_b);

        std::uint32_t b_tcb = ktest_make_worker(i110_b_worker, 0x700F41000000ULL);
        std::uint32_t b_b = oz::sys_sched_node_create(oz::CAP_RAM);
        g_i110_b_self = b_b;
        oz::sys_tcb_bind_sched_node(b_tcb, b_b);
        std::uint32_t b_deleg = oz::sys_cap_mint(b_b, oz::CapRights::ALL.raw());

        std::uint32_t a_notif = oz::sys_notification_create(oz::CAP_RAM);
        ktest_bind_sched_node_notif(oz::CAP_ROOT_SCHED_NODE, a_notif, 0x1101ULL);

        g_i110_b_next = c_b;
        g_i110_revoke_cap = b_deleg;

        SchedResult r_a = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_deleg, 50000);
        std::uint64_t a_sig = 0;
        int a_poll = oz::sys_notification_poll(a_notif, &a_sig);
        ktest_bind_sched_node_notif(oz::CAP_ROOT_SCHED_NODE, 0, 0);

        oz::SchedNodeStateInfo a_info{}, b_info{}, c_info{};
        oz::sys_sched_node_get_state(oz::CAP_ROOT_SCHED_NODE, &a_info);
        oz::sys_sched_node_get_state(b_b, &b_info);
        oz::sys_sched_node_get_state(c_b, &c_info);

        // Re-switching B must Direct-Forward straight into C and unwind cleanly back to B
        SchedResult r_res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_b, 50000);

        oz::sys_cap_delete(a_notif);
        oz::sys_cap_delete(b_deleg);
        oz::sys_cap_delete(b_b);
        oz::sys_cap_delete(c_b);
        oz::sys_cap_delete(b_tcb);
        oz::sys_cap_delete(c_tcb);

        TEST_REPORT("KTEST", "Issue110 [1/4] Active A->B->C revoke B (survives): Doorbell + frozen B->C resume",
                    r_a.reason == SchedReason::REVOKED &&
                    a_poll == 0 && a_sig == 0x1101ULL &&
                    !a_info.has_callee &&
                    b_info.state == oz::SchedNodeState::WAIT_START &&
                    b_info.dispatch_state == oz::SchedNodeDispatchState::Ready &&
                    b_info.has_callee &&
                    c_info.state == oz::SchedNodeState::RUNNING &&
                    g_i110_b_entered && g_i110_c_entered && g_i110_c_resumed &&
                    g_i110_b_sw_reason == SchedReason::ORPHANED &&
                    r_res.reason == SchedReason::ORPHANED);
    }

    // [2/4] Active A->B->C: revoke & destroy B -> A gets REVOKED, C becomes independent WAIT_START & runnable
    {
        g_i110_b_entered = false;
        g_i110_c_entered = false;
        g_i110_c_resumed = false;
        g_i110_c_spin = true;
        g_i110_delete_after_revoke = false;

        std::uint32_t c_tcb = ktest_make_worker(i110_revoke_leaf_worker, 0x700F42000000ULL);
        std::uint32_t c_b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(c_tcb, c_b);

        std::uint32_t b_tcb = ktest_make_worker(i110_b_worker, 0x700F43000000ULL);
        std::uint32_t b_b = oz::sys_sched_node_create(oz::CAP_RAM);
        g_i110_b_self = b_b;
        oz::sys_tcb_bind_sched_node(b_tcb, b_b);

        g_i110_b_next = c_b;
        g_i110_revoke_cap = b_b;

        SchedResult r_a = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_b, 50000);
        // Under Issue 0136 mutual Cap links, Revoke(b_b) already severed A->B and B->C
        // and detached b_tcb.own_sched_cslot (!has_tcb && !has_callee -> ORPHANED).
        oz::sys_cap_delete(b_b);
        oz::SchedNodeStateInfo c_info{};
        oz::sys_sched_node_get_state(c_b, &c_info);

        // C is now independent WAIT_START + Ready and directly switchable from A
        g_i110_c_spin = false;
        SchedResult r_c = ktest_switch(oz::CAP_ROOT_SCHED_NODE, c_b, 50000);

        oz::sys_cap_delete(c_b);
        oz::sys_cap_delete(b_tcb);
        oz::sys_cap_delete(c_tcb);

        TEST_REPORT("KTEST", "Issue110 [2/4] Active A->B->C revoke+destroy B: B torn down & C standalone WAIT_START",
                    r_a.reason == SchedReason::ORPHANED &&
                    c_info.state == oz::SchedNodeState::WAIT_START &&
                    c_info.dispatch_state == oz::SchedNodeDispatchState::Ready &&
                    g_i110_c_resumed && r_c.reason == SchedReason::ORPHANED);
    }

    // [3/4] Active 4-level A->B->C->D: revoke & destroy B -> A gets REVOKED, C->D stays intact frozen subchain
    {
        g_i110_b_entered = false;
        g_i110_c_entered = false;
        g_i110_d_resumed = false;
        g_i110_c_spin = true;
        g_i110_c_sw_reason = SchedReason::NONE;
        g_i110_delete_after_revoke = false;

        std::uint32_t d_tcb = ktest_make_worker(i110_revoke_leaf_worker, 0x700F44000000ULL);
        std::uint32_t d_b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(d_tcb, d_b);

        std::uint32_t c_tcb = ktest_make_worker(i110_c_delegate_worker, 0x700F45000000ULL);
        std::uint32_t c_b = oz::sys_sched_node_create(oz::CAP_RAM);
        g_i110_c_self = c_b;
        oz::sys_tcb_bind_sched_node(c_tcb, c_b);

        std::uint32_t b_tcb = ktest_make_worker(i110_b_worker, 0x700F46000000ULL);
        std::uint32_t b_b = oz::sys_sched_node_create(oz::CAP_RAM);
        g_i110_b_self = b_b;
        oz::sys_tcb_bind_sched_node(b_tcb, b_b);

        g_i110_b_next = c_b;
        g_i110_c_next = d_b;
        g_i110_revoke_cap = b_b;

        SchedResult r_a = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_b, 50000);
        // Under Issue 0136 mutual Cap links, Revoke(b_b) already severed A->B and B->C
        // while keeping C->D intact as a frozen WAIT_START subchain (!has_tcb && !has_callee -> ORPHANED).
        oz::sys_cap_delete(b_b);
        oz::SchedNodeStateInfo c_info{}, d_info{};
        oz::sys_sched_node_get_state(c_b, &c_info);
        oz::sys_sched_node_get_state(d_b, &d_info);

        SchedResult r_d_deadlk = ktest_switch(oz::CAP_ROOT_SCHED_NODE, d_b, 50000);
        g_i110_c_spin = false;
        SchedResult r_c_res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, c_b, 50000);

        oz::sys_cap_delete(d_b);
        oz::sys_cap_delete(c_b);
        oz::sys_cap_delete(d_tcb);
        oz::sys_cap_delete(c_tcb);
        oz::sys_cap_delete(b_tcb);

        TEST_REPORT("KTEST", "Issue110 [3/4] Active A->B->C->D revoke+destroy B: B torn down & frozen C->D intact",
                    r_a.reason == SchedReason::ORPHANED &&
                    c_info.state == oz::SchedNodeState::WAIT_START &&
                    c_info.dispatch_state == oz::SchedNodeDispatchState::Ready &&
                    c_info.has_callee &&
                    d_info.state == oz::SchedNodeState::RUNNING &&
                    static_cast<std::int64_t>(r_d_deadlk.reason) == oz::SYS_ERR_DEADLK &&
                    g_i110_d_resumed &&
                    g_i110_c_sw_reason == SchedReason::ORPHANED &&
                    r_c_res.reason == SchedReason::ORPHANED);
    }

    // [4/4] Frozen F->B->C: revoke B while frozen (B survives) -> F standalone Doorbell, B->C frozen subchain
    {
        g_i110_b_entered = false;
        g_i110_c_entered = false;
        g_i110_c_resumed = false;
        g_i110_c_spin = true;
        g_i110_b_sw_reason = SchedReason::NONE;

        std::uint32_t c_tcb = ktest_make_worker(i110_spin_leaf_worker, 0x700F47000000ULL);
        std::uint32_t c_b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(c_tcb, c_b);

        std::uint32_t b_tcb = ktest_make_worker(i110_b_worker, 0x700F48000000ULL);
        std::uint32_t b_b = oz::sys_sched_node_create(oz::CAP_RAM);
        g_i110_b_self = b_b;
        oz::sys_tcb_bind_sched_node(b_tcb, b_b);
        std::uint32_t b_deleg = oz::sys_cap_mint(b_b, oz::CapRights::ALL.raw());

        std::uint32_t f_tcb = ktest_make_worker(i110_f_worker, 0x700F49000000ULL);
        std::uint32_t f_b = oz::sys_sched_node_create(oz::CAP_RAM);
        g_i110_f_self = f_b;
        std::uint32_t f_notif = oz::sys_notification_create(oz::CAP_RAM);
        ktest_bind_sched_node_notif(f_b, f_notif, 0x1104ULL);
        oz::sys_tcb_bind_sched_node(f_tcb, f_b);

        g_i110_f_next = b_deleg;
        g_i110_b_next = c_b;

        SchedResult r_to = ktest_switch(oz::CAP_ROOT_SCHED_NODE, f_b, 5000);
        std::uint64_t dummy_f = 0;
        oz::sys_notification_poll(f_notif, &dummy_f);
        // Revoke B's delegation cap while F->B->C is frozen
        oz::sys_cap_revoke(b_deleg);
        std::uint64_t f_sig = 0;
        int f_poll = oz::sys_notification_poll(f_notif, &f_sig);

        oz::SchedNodeStateInfo f_info{}, b_info{}, c_info{};
        oz::sys_sched_node_get_state(f_b, &f_info);
        oz::sys_sched_node_get_state(b_b, &b_info);
        oz::sys_sched_node_get_state(c_b, &c_info);

        SchedResult r_c_deadlk = ktest_switch(oz::CAP_ROOT_SCHED_NODE, c_b, 50000);
        g_i110_c_spin = false;
        SchedResult r_b_res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_b, 50000);

        oz::sys_cap_delete(f_notif);
        oz::sys_cap_delete(b_deleg);
        oz::sys_cap_delete(b_b);
        oz::sys_cap_delete(c_b);
        oz::sys_cap_delete(f_b);
        oz::sys_cap_delete(f_tcb);
        oz::sys_cap_delete(b_tcb);
        oz::sys_cap_delete(c_tcb);

        TEST_REPORT("KTEST", "Issue110 [4/4] Frozen F->B->C revoke B (survives): F Doorbell + B->C frozen",
                    r_to.reason == SchedReason::TIMEOUT &&
                    f_poll == 0 && f_sig == 0x1104ULL &&
                    f_info.state == oz::SchedNodeState::WAIT_START &&
                    !f_info.has_callee &&
                    b_info.state == oz::SchedNodeState::WAIT_START &&
                    b_info.dispatch_state == oz::SchedNodeDispatchState::Ready &&
                    b_info.has_callee &&
                    c_info.state == oz::SchedNodeState::RUNNING &&
                    static_cast<std::int64_t>(r_c_deadlk.reason) == oz::SYS_ERR_DEADLK &&
                    g_i110_c_resumed &&
                    g_i110_b_sw_reason == SchedReason::ORPHANED &&
                    r_b_res.reason == SchedReason::ORPHANED);
    }
}

REGISTER_TEST_SUITE("sched/sched_node_3state_and_revoke", run_sched_node_3state_and_revoke_tests);


// =========================================================================
// Issue 0111: A_cap.Switch(B_cap, TimeLimit) ABI & Stateless Pull Tests
// =========================================================================
static volatile bool g_i111_ran = false;
static volatile bool g_i111_spin = false;
static std::uint32_t g_i111_wait_notif = 0;
static std::uint32_t g_i111_revoke_target = 0;

static void i111_exit_worker() {
    g_i111_ran = true;
    worker_exit();
}

static void i111_spin_worker() {
    g_i111_ran = true;
    while (g_i111_spin) {
        __asm__ volatile("pause");
    }
    worker_exit();
}

static void i111_wait_notif_worker() {
    std::uint64_t lo = 0, hi = 0;
    oz::sys_notification_wait(g_i111_wait_notif, &lo, &hi);
    g_i111_ran = true;
    worker_exit();
}

static void i111_self_revoke_worker() {
    g_i111_ran = true;
    oz::sys_cap_revoke(g_i111_revoke_target);
    worker_exit();
}

static void run_sched_node_switch_abi_and_stateless_pull_tests() {
    oz::sys_debug_print("\n\r--- [SchedNode Switch ABI & Stateless Pull Tests (Issue 0111)] ---\n\r");

    // [1/4] Validation, rights, cycle/depth guards, immediate return & unified immediate unwind
    {
        std::uint32_t a = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t c = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t ntf = oz::sys_notification_create(oz::CAP_RAM);

        // CapMode::NONE -> SYS_ERR_INVALID
        auto no_cap = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call),
            oz::to_root_cptr(oz::CAP_ROOT_SCHED_NODE),
            static_cast<std::uint64_t>(oz::SchedNodeOp::Switch),
            1000);
        bool no_cap_ok = (no_cap.code == oz::SYS_ERR_INVALID);

        // Rights validation on A_cap (USE + GRANT) and B_cap (USE + DUPLICATE + GRANT)
        std::uint32_t a_no_use = oz::sys_cap_mint(
            a, oz::CapRights::for_sched_node(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::SchedNode::READ_STATE).raw());
        std::uint32_t a_no_grant = oz::sys_cap_mint(
            a, oz::CapRights::for_sched_node(oz::SlotRights::ALL, oz::CommRights::NONE, oz::ObjectRights::SchedNode::USE).raw());
        std::uint32_t b_no_use = oz::sys_cap_mint(
            b, oz::CapRights::for_sched_node(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::SchedNode::READ_STATE).raw());
        std::uint32_t b_no_dup = oz::sys_cap_mint(
            b, oz::CapRights::for_sched_node(oz::SlotRights::REVOKE, oz::CommRights::GRANT, oz::ObjectRights::SchedNode::USE).raw());
        std::uint32_t b_no_grant = oz::sys_cap_mint(
            b, oz::CapRights::for_sched_node(oz::SlotRights::ALL, oz::CommRights::NONE, oz::ObjectRights::SchedNode::USE).raw());

        bool rights_ok = (oz::sys_sched_node_switch(a_no_use, b, 1000) == oz::SYS_ERR_PERM &&
                          oz::sys_sched_node_switch(a_no_grant, b, 1000) == oz::SYS_ERR_PERM &&
                          oz::sys_sched_node_switch(a, b_no_use, 1000) == oz::SYS_ERR_PERM &&
                          oz::sys_sched_node_switch(a, b_no_dup, 1000) == oz::SYS_ERR_PERM &&
                          oz::sys_sched_node_switch(a, b_no_grant, 1000) == oz::SYS_ERR_PERM);

        // Non-SchedNode B_cap -> SYS_ERR_INVALID_TYPE
        bool type_ok = (oz::sys_sched_node_switch(a, ntf, 1000) == oz::SYS_ERR_INVALID_TYPE);

        // Self-switch -> SYS_ERR_DEADLK; pre-link a->b then duplicate a->c -> SYS_ERR_BUSY;
        // b already child of a -> DEADLK when c tries to link b; active ROOT -> DEADLK
        bool link_guard_ok = (oz::sys_sched_node_switch(a, a, 1000) == oz::SYS_ERR_DEADLK &&
                              oz::sys_sched_node_switch(a, b, 1000) == 0 &&
                              oz::sys_sched_node_switch(a, c, 1000) == oz::SYS_ERR_BUSY &&
                              oz::sys_sched_node_switch(c, b, 1000) == oz::SYS_ERR_DEADLK &&
                              oz::sys_sched_node_switch(c, oz::CAP_ROOT_SCHED_NODE, 1000) == oz::SYS_ERR_DEADLK);
        // Sever a->b via revoke(b)
        oz::sys_cap_revoke(b);

        // Depth > 32 -> SYS_ERR_DEADLK
        constexpr std::size_t DEPTH_NODES = 33;
        std::uint32_t dnodes[DEPTH_NODES]{};
        bool depth_build_ok = true;
        for (std::size_t i = 0; i < DEPTH_NODES; ++i) {
            dnodes[i] = oz::sys_sched_node_create(oz::CAP_RAM);
            if (dnodes[i] == oz::INVALID_CAP_ID) depth_build_ok = false;
        }
        // Build bottom-up chain of length 32: dnodes[1] -> dnodes[2] -> ... -> dnodes[32]
        for (std::size_t i = DEPTH_NODES - 1; i >= 2; --i) {
            if (oz::sys_sched_node_switch(dnodes[i - 1], dnodes[i], 1000) != 0) {
                depth_build_ok = false;
            }
        }
        std::int64_t depth_err = oz::sys_sched_node_switch(dnodes[0], dnodes[1], 1000);
        bool depth_ok = (depth_build_ok && depth_err == oz::SYS_ERR_DEADLK);
        for (std::size_t i = 0; i < DEPTH_NODES; ++i) {
            oz::sys_cap_revoke(dnodes[i]);
            oz::sys_cap_delete(dnodes[i]);
        }

        // Unified immediate unwind when ROOT is RUNNING and B is undispatchable
        std::uint32_t root_notif = oz::sys_notification_create(oz::CAP_RAM);
        int bind_root = ktest_bind_sched_node_notif(oz::CAP_ROOT_SCHED_NODE, root_notif, 0x1111ULL);
        std::uint64_t sig = 0;
        oz::sys_notification_poll(root_notif, &sig);

        // (a) B unbound (!has_tcb && !has_callee)
        std::int64_t sw_unb = oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);
        int poll_unb = oz::sys_notification_poll(root_notif, &sig);
        oz::SchedNodeStateInfo st_unb{};
        oz::sys_sched_node_get_state(b, &st_unb);
        bool imm_unb_ok = (sw_unb == 0 && poll_unb == 0 && sig == 0x1111ULL &&
                           !st_unb.has_tcb && !st_unb.has_callee);

        // (b) B exhausted (remaining_us == 0) with TimeLimit == 0
        g_i111_spin = true;
        std::uint32_t t_exh = ktest_make_worker(i111_spin_worker, 0x700F50000000ULL);
        oz::sys_tcb_bind_sched_node(t_exh, b);
        oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, b, 2000); // exhaust b
        oz::sys_notification_poll(root_notif, &sig); // drain timeout doorbell
        std::int64_t sw_zero = oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, b, 0);
        int poll_zero = oz::sys_notification_poll(root_notif, &sig);
        oz::SchedNodeStateInfo st_zero{};
        oz::sys_sched_node_get_state(b, &st_zero);
        bool imm_zero_ok = (sw_zero == 0 && poll_zero == 0 && sig == 0x1111ULL && st_zero.remaining_us == 0);
        oz::sys_cap_delete(t_exh);

        // (c) B blocked (has_tcb && Unready)
        std::uint32_t ns = 0, nr = 0;
        oz::sys_notification_create_pair(oz::CAP_RAM, &ns, &nr);
        g_i111_wait_notif = nr;
        std::uint32_t t_blk = ktest_make_worker(i111_wait_notif_worker, 0x700F51000000ULL);
        oz::sys_tcb_bind_sched_node(t_blk, c);
        oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, c, 50000); // blocks on nr
        oz::sys_notification_poll(root_notif, &sig); // drain blocked doorbell
        std::int64_t sw_blk = oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, c, 50000);
        int poll_blk = oz::sys_notification_poll(root_notif, &sig);
        oz::SchedNodeStateInfo st_blk{};
        oz::sys_sched_node_get_state(c, &st_blk);
        bool imm_blk_ok = (sw_blk == 0 && poll_blk == 0 && sig == 0x1111ULL &&
                           st_blk.has_tcb && st_blk.dispatch_state == oz::SchedNodeDispatchState::Unready);

        // Unbind root notification cleanly!
        int unbind_root = ktest_bind_sched_node_notif(oz::CAP_ROOT_SCHED_NODE, 0, 0);

        oz::sys_cap_delete(t_blk);
        oz::sys_cap_delete(ns);
        oz::sys_cap_delete(nr);
        oz::sys_cap_delete(root_notif);
        oz::sys_cap_delete(b_no_grant);
        oz::sys_cap_delete(b_no_dup);
        oz::sys_cap_delete(b_no_use);
        oz::sys_cap_delete(a_no_grant);
        oz::sys_cap_delete(a_no_use);
        oz::sys_cap_delete(ntf);
        oz::sys_cap_delete(c);
        oz::sys_cap_delete(b);
        oz::sys_cap_delete(a);

        TEST_REPORT("KTEST", "Issue111 [1/4] Switch validation, depth guard, immediate return & unified unwind",
                    no_cap_ok && rights_ok && type_ok && link_guard_ok && depth_ok &&
                    bind_root == 0 && unbind_root == 0 &&
                    imm_unb_ok && imm_zero_ok && imm_blk_ok);
    }

    // [2/4] WAIT_START pre-link, bottom-up 3-level chain & deferred dispatch
    {
        // (a) Single pre-link A -> B (A pure container bound to notif_a)
        g_i111_ran = false;
        std::uint32_t a = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t other = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t notif_a = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t t_b = ktest_make_worker(i111_exit_worker, 0x700F52000000ULL);
        oz::sys_tcb_bind_sched_node(t_b, b);
        ktest_bind_sched_node_notif(a, notif_a, 0x1112ULL);

        std::uint64_t sig = 0;
        bool pre_silent = (oz::sys_notification_poll(notif_a, &sig) == oz::SYS_ERR_WOULDBLOCK);
        std::int64_t pre_sw = oz::sys_sched_node_switch(a, b, 50000);
        oz::SchedNodeStateInfo a_pre{}, b_pre{};
        oz::sys_sched_node_get_state(a, &a_pre);
        oz::sys_sched_node_get_state(b, &b_pre);
        bool pre_ready_sig = (oz::sys_notification_poll(notif_a, &sig) == 0 && sig == 0x1112ULL);
        std::int64_t dup_err = oz::sys_sched_node_switch(a, other, 50000);

        std::int64_t run_sw = oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, a, 50000);
        bool post_unwind_sig = (oz::sys_notification_poll(notif_a, &sig) == 0 && sig == 0x1112ULL);
        oz::SchedNodeStateInfo a_post{};
        oz::sys_sched_node_get_state(a, &a_post);

        bool single_prelink_ok = (pre_silent && pre_sw == 0 &&
                                  a_pre.state == oz::SchedNodeState::WAIT_START &&
                                  a_pre.dispatch_state == oz::SchedNodeDispatchState::Ready &&
                                  a_pre.has_callee && !a_pre.has_tcb &&
                                  b_pre.state == oz::SchedNodeState::RUNNING &&
                                  b_pre.remaining_us == 50000 &&
                                  pre_ready_sig &&
                                  dup_err == oz::SYS_ERR_BUSY &&
                                  run_sw == 0 && g_i111_ran &&
                                  post_unwind_sig && !a_post.has_callee);

        oz::sys_cap_delete(t_b);
        oz::sys_cap_delete(notif_a);
        oz::sys_cap_delete(other);
        oz::sys_cap_delete(b);
        oz::sys_cap_delete(a);

        // (b) Bottom-up 3-level pre-link: B -> C then A -> B (A, B pure containers)
        g_i111_ran = false;
        std::uint32_t a3 = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b3 = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t c3 = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t t_c3 = ktest_make_worker(i111_exit_worker, 0x700F53000000ULL);
        oz::sys_tcb_bind_sched_node(t_c3, c3);
        bool three_ok = (oz::sys_sched_node_switch(b3, c3, 50000) == 0 &&
                         oz::sys_sched_node_switch(a3, b3, 50000) == 0 &&
                         oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, a3, 50000) == 0 &&
                         g_i111_ran);
        oz::sys_cap_delete(t_c3);
        oz::sys_cap_delete(c3);
        oz::sys_cap_delete(b3);
        oz::sys_cap_delete(a3);

        // (c) Pre-link with temporarily Unready B; waking B fires A's Ready Doorbell
        g_i111_ran = false;
        std::uint32_t ns = 0, nr = 0;
        oz::sys_notification_create_pair(oz::CAP_RAM, &ns, &nr);
        g_i111_wait_notif = nr;
        std::uint32_t au = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t bu = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t nu = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t tu = ktest_make_worker(i111_wait_notif_worker, 0x700F54000000ULL);
        oz::sys_tcb_bind_sched_node(tu, bu);
        oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, bu, 50000); // block bu on nr
        ktest_bind_sched_node_notif(au, nu, 0x1113ULL);

        std::int64_t u_pre = oz::sys_sched_node_switch(au, bu, 50000);
        oz::SchedNodeStateInfo au_st{};
        oz::sys_sched_node_get_state(au, &au_st);
        bool u_silent = (oz::sys_notification_poll(nu, &sig) == oz::SYS_ERR_WOULDBLOCK);
        oz::sys_notification_signal(ns, 0x1ULL, 0);
        bool u_wake_sig = (oz::sys_notification_poll(nu, &sig) == 0 && sig == 0x1113ULL);
        std::int64_t u_run = oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, au, 50000);
        bool unready_prelink_ok = (u_pre == 0 &&
                                   au_st.has_callee &&
                                   au_st.dispatch_state == oz::SchedNodeDispatchState::Unready &&
                                   u_silent && u_wake_sig && u_run == 0 && g_i111_ran);

        oz::sys_cap_delete(tu);
        oz::sys_cap_delete(nu);
        oz::sys_cap_delete(bu);
        oz::sys_cap_delete(au);
        oz::sys_cap_delete(ns);
        oz::sys_cap_delete(nr);

        TEST_REPORT("KTEST", "Issue111 [2/4] WAIT_START pre-link, 3-level bottom-up & deferred dispatch",
                    single_prelink_ok && three_ok && unready_prelink_ok);
    }

    // [3/4] Unwind Doorbell on pure-container delegator A for all 4 unwind causes
    {
        auto make_container_pair = [](std::uint32_t& out_a, std::uint32_t& out_notif_a) {
            out_a = oz::sys_sched_node_create(oz::CAP_RAM);
            out_notif_a = oz::sys_notification_create(oz::CAP_RAM);
            ktest_bind_sched_node_notif(out_a, out_notif_a, 0x1114ULL);
        };
        auto drain_notif = [](std::uint32_t n) {
            std::uint64_t d = 0;
            oz::sys_notification_poll(n, &d);
        };

        std::uint64_t sig = 0;

        // TIMEOUT
        bool to_ok = false;
        {
            std::uint32_t a = 0, na = 0;
            make_container_pair(a, na);
            g_i111_spin = true;
            std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t tb = ktest_make_worker(i111_spin_worker, 0x700F55000000ULL);
            oz::sys_tcb_bind_sched_node(tb, b);
            oz::sys_sched_node_switch(a, b, 3000);
            drain_notif(na);
            std::int64_t r = oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, a, 50000);
            int p = oz::sys_notification_poll(na, &sig);
            oz::SchedNodeStateInfo ast{}, bst{};
            oz::sys_sched_node_get_state(a, &ast);
            oz::sys_sched_node_get_state(b, &bst);
            to_ok = (r == 0 && p == 0 && sig == 0x1114ULL && !ast.has_callee && bst.remaining_us == 0);
            oz::sys_cap_delete(tb);
            oz::sys_cap_delete(b);
            oz::sys_cap_delete(na);
            oz::sys_cap_delete(a);
        }

        // BLOCKED
        bool blk_ok = false;
        {
            std::uint32_t a = 0, na = 0, ns = 0, nr = 0;
            make_container_pair(a, na);
            oz::sys_notification_create_pair(oz::CAP_RAM, &ns, &nr);
            g_i111_wait_notif = nr;
            std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t tb = ktest_make_worker(i111_wait_notif_worker, 0x700F56000000ULL);
            oz::sys_tcb_bind_sched_node(tb, b);
            oz::sys_sched_node_switch(a, b, 50000);
            drain_notif(na);
            std::int64_t r = oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, a, 50000);
            int p = oz::sys_notification_poll(na, &sig);
            oz::SchedNodeStateInfo ast{}, bst{};
            oz::sys_sched_node_get_state(a, &ast);
            oz::sys_sched_node_get_state(b, &bst);
            blk_ok = (r == 0 && p == 0 && sig == 0x1114ULL && !ast.has_callee &&
                      bst.has_tcb && bst.dispatch_state == oz::SchedNodeDispatchState::Unready);
            oz::sys_cap_delete(tb);
            oz::sys_cap_delete(b);
            oz::sys_cap_delete(ns);
            oz::sys_cap_delete(nr);
            oz::sys_cap_delete(na);
            oz::sys_cap_delete(a);
        }

        // ORPHANED
        bool orph_ok = false;
        {
            std::uint32_t a = 0, na = 0;
            make_container_pair(a, na);
            std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t tb = ktest_make_worker(i111_exit_worker, 0x700F57000000ULL);
            oz::sys_tcb_bind_sched_node(tb, b);
            oz::sys_sched_node_switch(a, b, 50000);
            drain_notif(na);
            std::int64_t r = oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, a, 50000);
            int p = oz::sys_notification_poll(na, &sig);
            oz::SchedNodeStateInfo ast{}, bst{};
            oz::sys_sched_node_get_state(a, &ast);
            oz::sys_sched_node_get_state(b, &bst);
            orph_ok = (r == 0 && p == 0 && sig == 0x1114ULL && !ast.has_callee && !bst.has_tcb);
            oz::sys_cap_delete(tb);
            oz::sys_cap_delete(b);
            oz::sys_cap_delete(na);
            oz::sys_cap_delete(a);
        }

        // REVOKED (active)
        bool rev_act_ok = false;
        {
            std::uint32_t a = 0, na = 0;
            make_container_pair(a, na);
            std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t b_copy = oz::sys_cap_mint(b, oz::CapRights::ALL.raw());
            std::uint32_t tb = ktest_make_worker(i111_self_revoke_worker, 0x700F58000000ULL);
            g_i111_revoke_target = b;
            oz::sys_tcb_bind_sched_node(tb, b_copy);
            oz::sys_sched_node_switch(a, b_copy, 50000);
            drain_notif(na);
            std::int64_t r = oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, a, 50000);
            int p = oz::sys_notification_poll(na, &sig);
            oz::SchedNodeStateInfo ast{};
            oz::sys_sched_node_get_state(a, &ast);
            rev_act_ok = (r == 0 && p == 0 && sig == 0x1114ULL && !ast.has_callee);
            oz::sys_cap_delete(tb);
            oz::sys_cap_delete(b);
            oz::sys_cap_delete(na);
            oz::sys_cap_delete(a);
        }

        // REVOKED (frozen)
        bool rev_frz_ok = false;
        {
            std::uint32_t a = 0, na = 0;
            make_container_pair(a, na);
            std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t b_copy = oz::sys_cap_mint(b, oz::CapRights::ALL.raw());
            std::uint32_t tb = ktest_make_worker(i111_exit_worker, 0x700F59000000ULL);
            oz::sys_tcb_bind_sched_node(tb, b_copy);
            oz::sys_sched_node_switch(a, b_copy, 50000);
            drain_notif(na);
            oz::sys_cap_revoke(b);
            int p = oz::sys_notification_poll(na, &sig);
            oz::SchedNodeStateInfo ast{};
            oz::sys_sched_node_get_state(a, &ast);
            rev_frz_ok = (p == 0 && sig == 0x1114ULL && !ast.has_callee);
            oz::sys_cap_delete(tb);
            oz::sys_cap_delete(b);
            oz::sys_cap_delete(na);
            oz::sys_cap_delete(a);
        }

        TEST_REPORT("KTEST", "Issue111 [3/4] Unwind Doorbell on pure-container A (TIMEOUT/BLOCKED/ORPHANED/REVOKED)",
                    to_ok && blk_ok && orph_ok && rev_act_ok && rev_frz_ok);
    }

    // [4/4] Stateless GetState idempotency, flag rejection, has_callee/has_tcb & SchedNodeHandle
    {
        auto a_h = oz::SchedNodeHandle::create(oz::CAP_RAM);
        auto b_h = oz::SchedNodeHandle::create(oz::CAP_RAM);
        auto root_h = oz::SchedNodeHandle::borrow_root_slot(oz::CAP_ROOT_SCHED_NODE);

        // Non-zero payload[0] rejected with SYS_ERR_INVALID
        auto bad_flag = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call),
            b_h.cptr(),
            static_cast<std::uint64_t>(oz::SchedNodeOp::GetState),
            1ULL);
        bool flag_ok = (bad_flag.code == 0 && static_cast<std::int64_t>(bad_flag.rsi) == oz::SYS_ERR_INVALID);

        // has_tcb: false -> true -> false
        oz::SchedNodeStateInfo s0{}, s1{}, s2{};
        b_h.get_state(&s0);
        std::uint32_t t = ktest_make_worker(i111_exit_worker, 0x700F5A000000ULL);
        oz::sys_tcb_bind_sched_node(t, b_h.cap());
        b_h.get_state(&s1);
        oz::sys_tcb_bind_sched_node(t, 0);
        b_h.get_state(&s2);
        bool has_tcb_ok = (!s0.has_tcb && s1.has_tcb && !s2.has_tcb);

        // has_callee: false -> true -> false via SchedNodeHandle::switch_to / get_state
        oz::SchedNodeStateInfo a0{}, a1{}, a2{};
        a_h.get_state(&a0);
        oz::sys_tcb_bind_sched_node(t, b_h.cap());
        std::int64_t h_pre = a_h.switch_to(b_h.cap(), 50000);
        a_h.get_state(&a1);
        std::int64_t h_run = root_h.switch_to(a_h.cap(), 50000);
        a_h.get_state(&a2);
        bool has_callee_ok = (!a0.has_callee && h_pre == 0 && a1.has_callee &&
                              h_run == 0 && !a2.has_callee);

        // Idempotent double GetState after ORPHANED
        oz::SchedNodeStateInfo o1{}, o2{};
        b_h.get_state(&o1);
        b_h.get_state(&o2);
        bool idem_ok = (o1.state == o2.state &&
                        o1.dispatch_state == o2.dispatch_state &&
                        o1.remaining_us == o2.remaining_us &&
                        o1.has_tcb == o2.has_tcb &&
                        o1.has_callee == o2.has_callee &&
                        !o1.has_tcb);

        oz::sys_cap_delete(t);

        TEST_REPORT("KTEST", "Issue111 [4/4] Stateless GetState idempotency, flag rejection & SchedNodeHandle",
                    flag_ok && has_tcb_ok && has_callee_ok && idem_ok);
    }
}

REGISTER_TEST_SUITE("sched/sched_node_switch_abi_and_stateless_pull", run_sched_node_switch_abi_and_stateless_pull_tests);


// =============================================================================
// 42. Issue 0112: All-State Dynamic Rebind & Unbind of TCB-Owned SchedNode
// =============================================================================
static volatile bool g_i112_r1_spin = true;
static volatile bool g_i112_r1_ok = false;
static std::uint32_t g_i112_a_cap = 0;
static std::uint32_t g_i112_b_cap = 0;
static std::uint32_t g_i112_target_tcb = 0;
static std::uint32_t g_i112_target_tcb2 = 0;
static std::uint32_t g_i112_target_sched = 0;
static volatile std::int64_t g_i112_op_ret = -999;
static volatile bool g_i112_flag1 = false;
static volatile bool g_i112_flag2 = false;
static volatile bool g_i112_flag3 = false;
static volatile bool g_i112_spin = false;
static oz::SchedNodeStateInfo g_i112_st_snap{};
static volatile std::size_t g_i112_order_len = 0;
static volatile int g_i112_order[4]{};
static std::uint32_t g_i112_ep_c = 0;
static std::uint32_t g_i112_ep_s = 0;
static std::uint32_t g_i112_irq = 0;
static std::uint32_t g_i112_irq_notif = 0;
static volatile std::int64_t g_i112_rc_ctx_wr = 0;
static volatile std::int64_t g_i112_rc_vs_wr = 0;
static volatile std::int64_t g_i112_rc_cs_wr = 0;
static volatile std::int64_t g_i112_rc_ctx_run = 0;
static volatile std::int64_t g_i112_rc_vs_run = 0;
static volatile std::int64_t g_i112_rc_cs_run = 0;

static void i112_reg_sentinel_worker() {
    std::uint64_t out_rax = 0, out_rdi = 0, out_rsi = 0;
    std::uint64_t out_rdx = 0, out_rbx = 0, out_r12 = 0;
    volatile bool* spin_ptr = &g_i112_r1_spin;
    __asm__ volatile(
        "movq $0x1111222233334444, %%rax\n\t"
        "movq $0x5555666677778888, %%rdi\n\t"
        "movq $0x9999AAAABBBBCCCC, %%rsi\n\t"
        "movq $0xDDDDEEEEFFFF0001, %%rdx\n\t"
        "movq $0x13579BDF2468ACE0, %%rbx\n\t"
        "movq $0xFEDCBA9876543210, %%r12\n\t"
        "1:\n\t"
        "cmpb $0, (%[spin])\n\t"
        "jne 1b\n\t"
        "movq %%rax, %[o_rax]\n\t"
        "movq %%rdi, %[o_rdi]\n\t"
        "movq %%rsi, %[o_rsi]\n\t"
        "movq %%rdx, %[o_rdx]\n\t"
        "movq %%rbx, %[o_rbx]\n\t"
        "movq %%r12, %[o_r12]\n\t"
        : [o_rax] "=m"(out_rax), [o_rdi] "=m"(out_rdi), [o_rsi] "=m"(out_rsi),
          [o_rdx] "=m"(out_rdx), [o_rbx] "=m"(out_rbx), [o_r12] "=m"(out_r12)
        : [spin] "r"(spin_ptr)
        : "rax", "rdi", "rsi", "rdx", "rbx", "r12", "cc", "memory");
    g_i112_r1_ok = (out_rax == 0x1111222233334444ULL &&
                    out_rdi == 0x5555666677778888ULL &&
                    out_rsi == 0x9999AAAABBBBCCCCULL &&
                    out_rdx == 0xDDDDEEEEFFFF0001ULL &&
                    out_rbx == 0x13579BDF2468ACE0ULL &&
                    out_r12 == 0xFEDCBA9876543210ULL);
    worker_exit();
}

static void i112_parent_switch_worker() {
    oz::sys_sched_node_switch(g_i112_a_cap, g_i112_b_cap, 40000);
    g_i112_flag1 = true;
    worker_exit();
}

static void i112_child_rebind_parent_worker() {
    oz::sys_sched_node_get_state(g_i112_a_cap, &g_i112_st_snap);
    g_i112_op_ret = oz::sys_tcb_bind_sched_node(g_i112_target_tcb, g_i112_a_cap);
    oz::sys_sched_node_get_state(g_i112_a_cap, &g_i112_st_snap);
    g_i112_r1_spin = false;
    worker_exit();
}

static void i112_order_1_worker() {
    std::size_t idx = g_i112_order_len;
    if (idx < 4) {
        g_i112_order[idx] = 1;
        g_i112_order_len = idx + 1;
    }
    worker_exit();
}

static void i112_order_2_worker() {
    std::size_t idx = g_i112_order_len;
    if (idx < 4) {
        g_i112_order[idx] = 2;
        g_i112_order_len = idx + 1;
    }
    worker_exit();
}

static void i112_order_3_worker() {
    std::size_t idx = g_i112_order_len;
    if (idx < 4) {
        g_i112_order[idx] = 3;
        g_i112_order_len = idx + 1;
    }
    worker_exit();
}

static void i112_flag2_worker() {
    g_i112_flag2 = true;
    worker_exit();
}

static void i112_child_rebind_root_worker() {
    oz::sys_sched_node_get_state(oz::CAP_ROOT_SCHED_NODE, &g_i112_st_snap);
    g_i112_op_ret = oz::sys_tcb_bind_sched_node(g_i112_target_tcb, oz::CAP_ROOT_SCHED_NODE);
    worker_exit();
}

static void i112_root_alt_worker() {
    g_i112_flag2 = true;
    oz::sys_tcb_bind_sched_node(oz::CAP_SELF_TCB, oz::CAP_ROOT_SCHED_NODE);
    g_i112_flag3 = true;
    worker_exit();
}

static void i112_self_to_parent_worker() {
    std::int64_t r = oz::sys_tcb_bind_sched_node(g_i112_target_tcb, g_i112_a_cap);
    g_i112_op_ret = r;
    oz::sys_sched_node_get_state(g_i112_a_cap, &g_i112_st_snap);
    g_i112_flag2 = true;
    worker_exit();
}

static void i112_reconfig_guard_worker() {
    g_i112_rc_ctx_wr = oz::sys_tcb_set_context(
        g_i112_target_tcb, reinterpret_cast<std::uint64_t>(i112_flag2_worker), 0x700F69004000ULL);
    g_i112_rc_vs_wr = oz::sys_tcb_set_vspace(g_i112_target_tcb, oz::CAP_SELF_VSPACE);
    g_i112_rc_cs_wr = oz::sys_tcb_set_cspace(g_i112_target_tcb, oz::CAP_SELF_CSPACE);
    g_i112_rc_ctx_run = oz::sys_tcb_set_context(
        g_i112_target_tcb2, reinterpret_cast<std::uint64_t>(i112_flag2_worker), 0x700F6A004000ULL);
    g_i112_rc_vs_run = oz::sys_tcb_set_vspace(g_i112_target_tcb2, oz::CAP_SELF_VSPACE);
    g_i112_rc_cs_run = oz::sys_tcb_set_cspace(g_i112_target_tcb2, oz::CAP_SELF_CSPACE);
    worker_exit();
}

static void i112_child_unbind_parent_worker() {
    g_i112_op_ret = oz::sys_tcb_bind_sched_node(g_i112_target_tcb, 0);
    oz::sys_sched_node_get_state(g_i112_a_cap, &g_i112_st_snap);
    worker_exit();
}

static void i112_cli_call_worker() {
    oz::IPCMessage req{}, rep{};
    oz::sys_call(g_i112_ep_c, &req, &rep);
    g_i112_flag1 = true;
    worker_exit();
}

static void i112_srv_rebind_cli_worker() {
    oz::IPCMessage req{}, rep{};
    if (oz::sys_recv(g_i112_ep_s, &req) == 0) {
        g_i112_op_ret = oz::sys_tcb_bind_sched_node(g_i112_target_tcb, g_i112_target_sched);
        g_i112_flag2 = true;
        oz::sys_reply(&rep);
    }
    worker_exit();
}

static void i112_srv_spin_then_reply_worker() {
    oz::IPCMessage req{}, rep{};
    if (oz::sys_recv(g_i112_ep_s, &req) == 0) {
        g_i112_flag2 = true;
        while (g_i112_spin) {
            __asm__ volatile("pause");
        }
        oz::sys_reply(&rep);
    }
    g_i112_flag3 = true;
    worker_exit();
}

static void i112_irq_trigger_worker() {
    oz::sys_irq_trigger(g_i112_irq);
    for (int i = 0; i < 200000; ++i) {
        __asm__ volatile("pause" ::: "memory");
    }
    g_i112_flag1 = true;
    worker_exit();
}

static void i112_irq_rebind_handler() {
    std::uint64_t lo = 0;
    (void)oz::sys_irq_ack(g_i112_irq);
    if (oz::sys_notification_wait(g_i112_irq_notif, &lo) == 0) {
        g_i112_op_ret = oz::sys_tcb_bind_sched_node(g_i112_target_tcb, g_i112_target_sched);
        (void)oz::sys_irq_ack(g_i112_irq);
        (void)oz::sys_notification_wait(g_i112_irq_notif, &lo);
    }
    worker_exit();
}

void run_tcb_sched_node_dynamic_rebind_tests() {
    oz::sys_debug_print("\n\r--- [TCB SchedNode All-State Dynamic Rebind Tests (Issue 0112)] ---\n\r");

    // [1/6] WAIT_RETURN dynamic rebind, register preservation & RemainingTime preservation
    {
        g_i112_r1_spin = true;
        g_i112_r1_ok = false;
        g_i112_flag1 = false;
        g_i112_op_ret = -999;
        g_i112_st_snap = oz::SchedNodeStateInfo{};

        std::uint32_t t_new = ktest_make_worker(i112_reg_sentinel_worker, 0x700F60000000ULL);
        std::uint32_t temp_b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(t_new, temp_b);
        SchedResult r_pre = ktest_switch(oz::CAP_ROOT_SCHED_NODE, temp_b, 5000);

        std::uint32_t t_a = ktest_make_worker(i112_parent_switch_worker, 0x700F61000000ULL);
        std::uint32_t t_b = ktest_make_worker(i112_child_rebind_parent_worker, 0x700F62000000ULL);
        std::uint32_t a = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
        g_i112_a_cap = a;
        g_i112_b_cap = b;
        g_i112_target_tcb = t_new;
        oz::sys_tcb_bind_sched_node(t_a, a);
        oz::sys_tcb_bind_sched_node(t_b, b);

        std::int64_t sw_res = oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, a, 80000);
        oz::SchedNodeStateInfo temp_st{}, a_post{};
        oz::sys_sched_node_get_state(temp_b, &temp_st);
        oz::sys_sched_node_get_state(a, &a_post);

        bool ok = (r_pre.reason == SchedReason::TIMEOUT &&
                   sw_res == 0 &&
                   g_i112_op_ret == 0 &&
                   g_i112_st_snap.state == oz::SchedNodeState::WAIT_RETURN &&
                   g_i112_st_snap.has_callee && g_i112_st_snap.has_tcb &&
                   g_i112_st_snap.remaining_us > 0 &&
                   g_i112_r1_ok &&
                   !g_i112_flag1 &&
                   !temp_st.has_tcb &&
                   !a_post.has_tcb && !a_post.has_callee);

        oz::sys_cap_delete(b);
        oz::sys_cap_delete(a);
        oz::sys_cap_delete(temp_b);
        oz::sys_cap_delete(t_b);
        oz::sys_cap_delete(t_a);
        oz::sys_cap_delete(t_new);

        TEST_REPORT("KTEST", "Issue112 [1/6] WAIT_RETURN rebind preserves registers & RemainingTime", ok);
    }

    // [2/6] Frozen WAIT_START subchain rebind (tail, mid, root), Doorbell & unbind/rebind
    {
        g_i112_order_len = 0;
        for (int i = 0; i < 4; ++i) g_i112_order[i] = 0;
        std::uint32_t f_root = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t f_mid = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t f_tail = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t notif_f = oz::sys_notification_create(oz::CAP_RAM);
        oz::sys_sched_node_switch(f_mid, f_tail, 50000);
        oz::sys_sched_node_switch(f_root, f_mid, 50000);
        ktest_bind_sched_node_notif(f_root, notif_f, 0x1122ULL);

        std::uint64_t sig = 0;
        bool pre_silent = (oz::sys_notification_poll(notif_f, &sig) == oz::SYS_ERR_WOULDBLOCK);

        std::uint32_t t_tail = ktest_make_worker(i112_order_1_worker, 0x700F63000000ULL);
        std::uint32_t t_mid = ktest_make_worker(i112_order_2_worker, 0x700F64000000ULL);
        std::uint32_t t_root = ktest_make_worker(i112_order_3_worker, 0x700F65000000ULL);

        int b_tail = oz::sys_tcb_bind_sched_node(t_tail, f_tail);
        bool tail_sig = (oz::sys_notification_poll(notif_f, &sig) == 0 && sig == 0x1122ULL);
        int b_mid = oz::sys_tcb_bind_sched_node(t_mid, f_mid);
        int b_root = oz::sys_tcb_bind_sched_node(t_root, f_root);
        oz::SchedNodeStateInfo fr_st{}, fm_st{};
        oz::sys_sched_node_get_state(f_root, &fr_st);
        oz::sys_sched_node_get_state(f_mid, &fm_st);

        std::int64_t run_res = oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, f_root, 100000);
        bool order_ok = (g_i112_order_len == 3 &&
                         g_i112_order[0] == 1 && g_i112_order[1] == 2 && g_i112_order[2] == 3);

        // Unbind & rebind frozen tail
        g_i112_flag2 = false;
        std::uint32_t f2_root = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t f2_tail = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t notif_f2 = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t t_tail2 = ktest_make_worker(i112_order_1_worker, 0x700F66000000ULL);
        std::uint32_t t_tail3 = ktest_make_worker(i112_flag2_worker, 0x700F67000000ULL);
        oz::sys_tcb_bind_sched_node(t_tail2, f2_tail);
        oz::sys_sched_node_switch(f2_root, f2_tail, 50000);
        ktest_bind_sched_node_notif(f2_root, notif_f2, 0x1123ULL);
        oz::sys_notification_poll(notif_f2, &sig);

        int unb_tail = oz::sys_tcb_bind_sched_node(t_tail2, 0);
        oz::SchedNodeStateInfo f2_unb{}, f2_t_unb{};
        oz::sys_sched_node_get_state(f2_root, &f2_unb);
        oz::sys_sched_node_get_state(f2_tail, &f2_t_unb);
        bool unb_silent = (oz::sys_notification_poll(notif_f2, &sig) == oz::SYS_ERR_WOULDBLOCK);
        int reb_tail = oz::sys_tcb_bind_sched_node(t_tail3, f2_tail);
        bool reb_sig = (oz::sys_notification_poll(notif_f2, &sig) == 0 && sig == 0x1123ULL);
        std::int64_t run2 = oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, f2_root, 50000);

        oz::sys_cap_delete(t_tail3);
        oz::sys_cap_delete(t_tail2);
        oz::sys_cap_delete(notif_f2);
        oz::sys_cap_delete(f2_tail);
        oz::sys_cap_delete(f2_root);
        oz::sys_cap_delete(t_root);
        oz::sys_cap_delete(t_mid);
        oz::sys_cap_delete(t_tail);
        oz::sys_cap_delete(notif_f);
        oz::sys_cap_delete(f_tail);
        oz::sys_cap_delete(f_mid);
        oz::sys_cap_delete(f_root);

        TEST_REPORT("KTEST", "Issue112 [2/6] Frozen WAIT_START subchain rebind, Doorbell & unbind/rebind",
                    pre_silent && b_tail == 0 && tail_sig && b_mid == 0 && b_root == 0 &&
                    fr_st.has_callee && fm_st.has_callee && fr_st.has_tcb && fm_st.has_tcb &&
                    run_res == 0 && order_ok &&
                    unb_tail == 0 && f2_unb.has_callee &&
                    f2_unb.dispatch_state == oz::SchedNodeDispatchState::Unready &&
                    !f2_t_unb.has_tcb && unb_silent && reb_tail == 0 && reb_sig &&
                    run2 == 0 && g_i112_flag2);
    }

    // [3/6] Root SchedNode WAIT_RETURN/RUNNING rebind, running-to-parent rebind & reconfig guards
    {
        // 3a. Root WAIT_RETURN -> root_alt_tcb -> RUNNING Root back to ktest
        g_i112_flag2 = false;
        g_i112_flag3 = false;
        g_i112_op_ret = -999;
        g_i112_st_snap = oz::SchedNodeStateInfo{};
        std::uint32_t root_alt = ktest_make_worker(i112_root_alt_worker, 0x700F68000000ULL);
        std::uint32_t child_tcb = ktest_make_worker(i112_child_rebind_root_worker, 0x700F69000000ULL);
        std::uint32_t child_b = oz::sys_sched_node_create(oz::CAP_RAM);
        g_i112_target_tcb = root_alt;
        oz::sys_tcb_bind_sched_node(child_tcb, child_b);
        std::int64_t r3a = oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, child_b, 50000);
        bool ok_3a = (r3a == 0 &&
                      g_i112_st_snap.state == oz::SchedNodeState::WAIT_RETURN &&
                      g_i112_op_ret == 0 &&
                      g_i112_flag2 && !g_i112_flag3);
        oz::sys_cap_delete(child_b);
        oz::sys_cap_delete(child_tcb);
        oz::sys_cap_delete(root_alt);

        // 3b. Running child rebinding itself to its own WAIT_RETURN parent
        g_i112_flag1 = false;
        g_i112_flag2 = false;
        g_i112_op_ret = -999;
        g_i112_st_snap = oz::SchedNodeStateInfo{};
        std::uint32_t t_a = ktest_make_worker(i112_parent_switch_worker, 0x700F6A000000ULL);
        std::uint32_t t_b = ktest_make_worker(i112_self_to_parent_worker, 0x700F6B000000ULL);
        std::uint32_t a = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
        g_i112_a_cap = a;
        g_i112_b_cap = b;
        g_i112_target_tcb = t_b;
        oz::sys_tcb_bind_sched_node(t_a, a);
        oz::sys_tcb_bind_sched_node(t_b, b);
        std::int64_t r3b = oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, a, 50000);
        bool ok_3b = (r3b == 0 &&
                      g_i112_op_ret == 0 &&
                      g_i112_st_snap.state == oz::SchedNodeState::RUNNING &&
                      g_i112_flag2 && !g_i112_flag1);
        oz::sys_cap_delete(b);
        oz::sys_cap_delete(a);
        oz::sys_cap_delete(t_b);
        oz::sys_cap_delete(t_a);

        // 3c. SetContext / SetVSpace / SetCSpace on WAIT_RETURN & RUNNING threads still return SYS_ERR_BUSY
        g_i112_rc_ctx_wr = 0;
        g_i112_rc_vs_wr = 0;
        g_i112_rc_cs_wr = 0;
        g_i112_rc_ctx_run = 0;
        g_i112_rc_vs_run = 0;
        g_i112_rc_cs_run = 0;
        std::uint32_t t_wr = ktest_make_worker(i112_parent_switch_worker, 0x700F6C000000ULL);
        std::uint32_t t_run = ktest_make_worker(i112_reconfig_guard_worker, 0x700F6D000000ULL);
        std::uint32_t a_wr = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b_wr = oz::sys_sched_node_create(oz::CAP_RAM);
        g_i112_a_cap = a_wr;
        g_i112_b_cap = b_wr;
        g_i112_target_tcb = t_wr;
        g_i112_target_tcb2 = t_run;
        oz::sys_tcb_bind_sched_node(t_wr, a_wr);
        oz::sys_tcb_bind_sched_node(t_run, b_wr);
        oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, a_wr, 50000);
        bool ok_3c = (g_i112_rc_ctx_wr == oz::SYS_ERR_BUSY &&
                      g_i112_rc_vs_wr == oz::SYS_ERR_BUSY &&
                      g_i112_rc_cs_wr == oz::SYS_ERR_BUSY &&
                      g_i112_rc_ctx_run == oz::SYS_ERR_BUSY &&
                      g_i112_rc_vs_run == oz::SYS_ERR_BUSY &&
                      g_i112_rc_cs_run == oz::SYS_ERR_BUSY);
        oz::sys_cap_delete(b_wr);
        oz::sys_cap_delete(a_wr);
        oz::sys_cap_delete(t_run);
        oz::sys_cap_delete(t_wr);

        TEST_REPORT("KTEST", "Issue112 [3/6] Root rebind, running-to-parent rebind & reconfig BUSY guards",
                    ok_3a && ok_3b && ok_3c);
    }

    // [4/6] WAIT_RETURN & non-self RUNNING unbind (CAP_NULL) and safe unwind
    {
        // 4a. WAIT_RETURN unbind
        g_i112_flag1 = false;
        g_i112_op_ret = -999;
        g_i112_st_snap = oz::SchedNodeStateInfo{};
        std::uint32_t t_a = ktest_make_worker(i112_parent_switch_worker, 0x700F6E000000ULL);
        std::uint32_t t_b = ktest_make_worker(i112_child_unbind_parent_worker, 0x700F6F000000ULL);
        std::uint32_t a = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t notif_a = oz::sys_notification_create(oz::CAP_RAM);
        g_i112_a_cap = a;
        g_i112_b_cap = b;
        g_i112_target_tcb = t_a;
        oz::sys_tcb_bind_sched_node(t_a, a);
        oz::sys_tcb_bind_sched_node(t_b, b);
        ktest_bind_sched_node_notif(a, notif_a, 0x1124ULL);
        std::uint64_t sig = 0;
        oz::sys_notification_poll(notif_a, &sig);

        std::int64_t r4a = oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, a, 50000);
        int poll_a = oz::sys_notification_poll(notif_a, &sig);
        oz::SchedNodeStateInfo a_post{};
        oz::sys_sched_node_get_state(a, &a_post);
        bool ok_4a = (r4a == 0 && g_i112_op_ret == 0 &&
                      g_i112_st_snap.state == oz::SchedNodeState::WAIT_RETURN &&
                      !g_i112_st_snap.has_tcb && g_i112_st_snap.has_callee &&
                      !g_i112_flag1 && poll_a == 0 && sig == 0x1124ULL &&
                      !a_post.has_tcb && !a_post.has_callee);
        oz::sys_cap_delete(notif_a);
        oz::sys_cap_delete(b);
        oz::sys_cap_delete(a);
        oz::sys_cap_delete(t_b);
        oz::sys_cap_delete(t_a);

        // 4b. Non-self RUNNING unbind (borrowed call-chain root)
        oz::sys_endpoint_create(oz::CAP_RAM, &g_i112_ep_c, &g_i112_ep_s);
        g_i112_flag1 = false;
        g_i112_flag2 = false;
        g_i112_op_ret = -999;
        g_i112_target_sched = 0;
        std::uint32_t s_tcb = ktest_make_worker(i112_srv_rebind_cli_worker, 0x700F70000000ULL);
        std::uint32_t c_tcb = ktest_make_worker(i112_cli_call_worker, 0x700F71000000ULL);
        std::uint32_t b_s = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b_c = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b_c2 = oz::sys_sched_node_create(oz::CAP_RAM);
        g_i112_target_tcb = c_tcb;
        oz::sys_tcb_bind_sched_node(s_tcb, b_s);
        oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, b_s, 50000); // s waits in Recv
        oz::sys_tcb_bind_sched_node(c_tcb, b_c);
        SchedResult r4b_unb = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_c, 50000);
        bool mid_flag2_false = !g_i112_flag2;
        int reb_c2 = oz::sys_tcb_bind_sched_node(c_tcb, b_c2);
        SchedResult r4b_fin = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_c2, 50000);
        bool ok_4b = (r4b_unb.reason == SchedReason::ORPHANED &&
                      mid_flag2_false && reb_c2 == 0 &&
                      r4b_fin.reason == SchedReason::ORPHANED &&
                      g_i112_op_ret == 0 && g_i112_flag2 && g_i112_flag1);
        oz::sys_cap_delete(b_c2);
        oz::sys_cap_delete(b_c);
        oz::sys_cap_delete(b_s);
        oz::sys_cap_delete(c_tcb);
        oz::sys_cap_delete(s_tcb);
        oz::sys_cap_delete(g_i112_ep_s);
        oz::sys_cap_delete(g_i112_ep_c);

        TEST_REPORT("KTEST", "Issue112 [4/6] WAIT_RETURN & non-self RUNNING unbind unwind safely",
                    ok_4a && ok_4b);
    }

    // [5/6] IPC Call Chain root rebind, WAIT_RETURN active-sched mismatch guard & dormant own_sched fix
    {
        // 5a. Call chain root rebind from RUNNING B_c to WAIT_START B_new (fires Doorbell)
        oz::sys_endpoint_create(oz::CAP_RAM, &g_i112_ep_c, &g_i112_ep_s);
        g_i112_flag1 = false;
        g_i112_flag2 = false;
        g_i112_op_ret = -999;
        std::uint32_t s_tcb = ktest_make_worker(i112_srv_rebind_cli_worker, 0x700F72000000ULL);
        std::uint32_t c_tcb = ktest_make_worker(i112_cli_call_worker, 0x700F73000000ULL);
        std::uint32_t b_s = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b_c = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b_new = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t n_new = oz::sys_notification_create(oz::CAP_RAM);
        ktest_bind_sched_node_notif(b_new, n_new, 0x1125ULL);
        std::uint64_t sig = 0;
        bool n_pre_silent = (oz::sys_notification_poll(n_new, &sig) == oz::SYS_ERR_WOULDBLOCK);
        g_i112_target_tcb = c_tcb;
        g_i112_target_sched = b_new;
        oz::sys_tcb_bind_sched_node(s_tcb, b_s);
        oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, b_s, 50000);
        oz::sys_tcb_bind_sched_node(c_tcb, b_c);
        SchedResult r5a_1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_c, 50000);
        bool n_fired = (oz::sys_notification_poll(n_new, &sig) == 0 && sig == 0x1125ULL);
        oz::SchedNodeStateInfo bn_st{};
        oz::sys_sched_node_get_state(b_new, &bn_st);
        SchedResult r5a_2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_new, 50000);
        bool ok_5a = (n_pre_silent && r5a_1.reason == SchedReason::ORPHANED &&
                      n_fired && bn_st.has_tcb &&
                      r5a_2.reason == SchedReason::ORPHANED &&
                      g_i112_op_ret == 0 && g_i112_flag2 && g_i112_flag1);
        oz::sys_cap_delete(n_new);
        oz::sys_cap_delete(b_new);
        oz::sys_cap_delete(b_c);
        oz::sys_cap_delete(b_s);
        oz::sys_cap_delete(c_tcb);
        oz::sys_cap_delete(s_tcb);
        oz::sys_cap_delete(g_i112_ep_s);
        oz::sys_cap_delete(g_i112_ep_c);

        // 5b. WAIT_RETURN active-sched mismatch guard (S active on B_c, bound onto WAIT_RETURN A)
        oz::sys_endpoint_create(oz::CAP_RAM, &g_i112_ep_c, &g_i112_ep_s);
        g_i112_flag1 = false;
        g_i112_flag2 = false;
        g_i112_flag3 = false;
        g_i112_spin = true;
        g_i112_op_ret = -999;
        std::uint32_t s5b = ktest_make_worker(i112_srv_spin_then_reply_worker, 0x700F74000000ULL);
        std::uint32_t c5b = ktest_make_worker(i112_cli_call_worker, 0x700F75000000ULL);
        std::uint32_t b_s5b = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b_c5b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(s5b, b_s5b);
        oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, b_s5b, 50000);
        oz::sys_tcb_bind_sched_node(c5b, b_c5b);
        SchedResult r5b_to = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_c5b, 10000); // C->S paused on b_c5b

        std::uint32_t ta5b = ktest_make_worker(i112_parent_switch_worker, 0x700F76000000ULL);
        std::uint32_t tb5b = ktest_make_worker(i112_child_rebind_parent_worker, 0x700F77000000ULL);
        std::uint32_t a5b = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b5b = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t na5b = oz::sys_notification_create(oz::CAP_RAM);
        g_i112_a_cap = a5b;
        g_i112_b_cap = b5b;
        g_i112_target_tcb = s5b;
        oz::sys_tcb_bind_sched_node(ta5b, a5b);
        oz::sys_tcb_bind_sched_node(tb5b, b5b);
        ktest_bind_sched_node_notif(a5b, na5b, 0x1126ULL);
        oz::sys_notification_poll(na5b, &sig);

        oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, a5b, 50000);
        oz::SchedNodeStateInfo a5b_mid{};
        oz::sys_sched_node_get_state(a5b, &a5b_mid);
        oz::sys_notification_poll(na5b, &sig); // drain unwind doorbell
        bool mismatch_skipped = (r5b_to.reason == SchedReason::TIMEOUT &&
                                 g_i112_flag2 && g_i112_op_ret == 0 &&
                                 !g_i112_flag1 && !g_i112_flag3 &&
                                 a5b_mid.state == oz::SchedNodeState::WAIT_START &&
                                 a5b_mid.has_tcb &&
                                 a5b_mid.dispatch_state == oz::SchedNodeDispatchState::Unready);
        g_i112_spin = false;
        SchedResult r5b_c = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_c5b, 50000);
        bool a5b_ready_sig = (oz::sys_notification_poll(na5b, &sig) == 0 && sig == 0x1126ULL);
        SchedResult r5b_a = ktest_switch(oz::CAP_ROOT_SCHED_NODE, a5b, 50000);
        bool ok_5b = (mismatch_skipped && r5b_c.reason == SchedReason::ORPHANED &&
                      g_i112_flag1 && a5b_ready_sig &&
                      r5b_a.reason == SchedReason::ORPHANED && g_i112_flag3);

        oz::sys_cap_delete(na5b);
        oz::sys_cap_delete(b5b);
        oz::sys_cap_delete(a5b);
        oz::sys_cap_delete(tb5b);
        oz::sys_cap_delete(ta5b);
        oz::sys_cap_delete(b_c5b);
        oz::sys_cap_delete(b_s5b);
        oz::sys_cap_delete(c5b);
        oz::sys_cap_delete(s5b);
        oz::sys_cap_delete(g_i112_ep_s);
        oz::sys_cap_delete(g_i112_ep_c);

        // 5c. Dual-ownership regression: S owns dormant B_s while callee of C; rebinding B_s to X detaches S
        oz::sys_endpoint_create(oz::CAP_RAM, &g_i112_ep_c, &g_i112_ep_s);
        g_i112_flag1 = false;
        g_i112_flag2 = false;
        g_i112_flag3 = false;
        g_i112_spin = true;
        std::uint32_t s5c = ktest_make_worker(i112_srv_spin_then_reply_worker, 0x700F78000000ULL);
        std::uint32_t c5c = ktest_make_worker(i112_cli_call_worker, 0x700F79000000ULL);
        std::uint32_t x5c = ktest_make_worker(i112_flag2_worker, 0x700F7A000000ULL);
        std::uint32_t b_s5c = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b_c5c = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(s5c, b_s5c);
        oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, b_s5c, 50000);
        oz::sys_tcb_bind_sched_node(c5c, b_c5c);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_c5c, 10000); // C->S paused; b_s5c dormant on S (S->call_root == C)
        int bx = oz::sys_tcb_bind_sched_node(x5c, b_s5c);
        g_i112_flag2 = false;
        int unb_s = oz::sys_tcb_bind_sched_node(s5c, 0);
        oz::SchedNodeStateInfo bs_st{};
        oz::sys_sched_node_get_state(b_s5c, &bs_st);
        SchedResult r5c_x = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_s5c, 50000);
        g_i112_spin = false;
        SchedResult r5c_fin = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_c5c, 50000);
        bool ok_5c = (bx == 0 && unb_s == 0 && bs_st.has_tcb &&
                      r5c_x.reason == SchedReason::ORPHANED && g_i112_flag2 &&
                      r5c_fin.reason == SchedReason::ORPHANED && g_i112_flag1 && !g_i112_flag3);

        oz::sys_cap_delete(b_c5c);
        oz::sys_cap_delete(b_s5c);
        oz::sys_cap_delete(x5c);
        oz::sys_cap_delete(c5c);
        oz::sys_cap_delete(s5c);
        oz::sys_cap_delete(g_i112_ep_s);
        oz::sys_cap_delete(g_i112_ep_c);

        TEST_REPORT("KTEST", "Issue112 [5/6] Call-chain rebind, WAIT_RETURN mismatch guard & dormant own_sched fix",
                    ok_5a && ok_5b && ok_5c);
    }

    // [6/6] Paused-domain IRQ dynamic rebind/unbind & self-rebind safety
    {
        auto run_irq_case = [&](std::uint8_t vec, int mode) -> bool {
            std::uint32_t irq = oz::sys_irq_get(oz::CAP_IRQ_CNODE, vec);
            std::uint32_t ev_n = oz::sys_notification_create(oz::CAP_RAM);
            g_i112_irq = irq;
            g_i112_irq_notif = ev_n;
            g_i112_flag1 = false;
            g_i112_flag2 = false;
            g_i112_op_ret = -999;

            std::uint32_t t1 = ktest_make_worker(i112_irq_trigger_worker, 0x700F7B000000ULL);
            std::uint32_t t2 = ktest_make_worker(i112_flag2_worker, 0x700F7C000000ULL);
            std::uint32_t h_tcb = ktest_make_worker(i112_irq_rebind_handler, 0x700F7D000000ULL);
            std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t b_h = oz::sys_sched_node_create(oz::CAP_RAM);

            oz::sys_tcb_bind_sched_node(h_tcb, b_h);
            ktest_bind_irq_notif(irq, ev_n, 1ULL);
            oz::sys_irq_bind_sched_node(irq, b_h);
            oz::sys_irq_configure_budget(irq, 50000, 0);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_h, 50000); // h calls Ack and waits on ev_n

            if (mode == 0) {
                g_i112_target_tcb = t2;
                g_i112_target_sched = b;
            } else if (mode == 1) {
                g_i112_target_tcb = t1;
                g_i112_target_sched = 0;
            } else {
                g_i112_target_tcb = h_tcb;
                g_i112_target_sched = b;
            }

            oz::sys_tcb_bind_sched_node(t1, b);
            std::int64_t sw = oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);
            oz::SchedNodeStateInfo b_st{};
            oz::sys_sched_node_get_state(b, &b_st);

            bool ok = false;
            if (mode == 0) {
                ok = (sw == 0 && g_i112_op_ret == 0 && g_i112_flag2 && !g_i112_flag1 && !b_st.has_tcb);
            } else if (mode == 1) {
                ok = (sw == 0 && g_i112_op_ret == 0 && !g_i112_flag1 && !b_st.has_tcb);
            } else {
                ok = (sw == 0 && g_i112_op_ret == 0 && !g_i112_flag1 &&
                      b_st.has_tcb && b_st.dispatch_state == oz::SchedNodeDispatchState::Unready);
            }

            oz::sys_irq_configure_budget(irq, 0, 0);
            oz::sys_cap_delete(b_h);
            oz::sys_cap_delete(b);
            oz::sys_cap_delete(h_tcb);
            oz::sys_cap_delete(t2);
            oz::sys_cap_delete(t1);
            oz::sys_cap_delete(ev_n);
            oz::sys_cap_delete(irq);
            return ok;
        };

        bool ok_6a = run_irq_case(0xA0, 0);
        bool ok_6b = run_irq_case(0xA1, 1);
        bool ok_6c = run_irq_case(0xA2, 2);

        TEST_REPORT("KTEST", "Issue112 [6/6] Paused-domain IRQ rebind/unbind & self-rebind safety",
                    ok_6a && ok_6b && ok_6c);
    }
}

REGISTER_TEST_SUITE("sched/tcb_sched_node_dynamic_rebind", run_tcb_sched_node_dynamic_rebind_tests);

// =============================================================================
// 43. Issue 0136: SchedNode Mutual Cap Delegation Link
// =============================================================================
static volatile bool g_i136_b_ran = false;

static void i136_b_worker() {
    g_i136_b_ran = true;
    worker_exit();
}

static void run_sched_node_mutual_delegation_link_tests() {
    oz::sys_debug_print("\n\r--- [SchedNode Mutual Cap Delegation Link Tests (Issue 0136)] ---\n\r");

    // [1/3] Deleting all user Caps to frozen root A does NOT release B or fire B's Ready notif
    {
        g_i136_b_ran = false;
        std::uint32_t a = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t b_link = oz::sys_cap_mint(b, oz::CapRights::ALL.raw());
        std::uint32_t t_b = ktest_make_worker(i136_b_worker, 0x700F80000000ULL);
        std::uint32_t nb = oz::sys_notification_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(t_b, b);
        ktest_bind_sched_node_notif(b, nb, 0x1361ULL);

        std::int64_t sw_pre = oz::sys_sched_node_switch(a, b_link, 50000);
        std::uint64_t sig = 0;
        oz::sys_notification_poll(nb, &sig);

        int del_a = oz::sys_cap_delete(a);
        oz::SchedNodeStateInfo b_after_del{};
        int st_ok = oz::sys_sched_node_get_state(b, &b_after_del);
        int poll_silent = oz::sys_notification_poll(nb, &sig);
        std::int64_t sw_b_deadlk = oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);

        // Revoke b_link -> severs A <-> B while keeping t_b bound to b; transitions B to WAIT_START and fires Ready notif
        int rev_b = oz::sys_cap_revoke(b_link);
        oz::SchedNodeStateInfo b_after_rev{};
        oz::sys_sched_node_get_state(b, &b_after_rev);
        int poll_fired = oz::sys_notification_poll(nb, &sig);
        std::int64_t sw_b_ok = oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);

        oz::sys_cap_delete(nb);
        oz::sys_cap_delete(t_b);
        oz::sys_cap_delete(b_link);
        oz::sys_cap_delete(b);

        TEST_REPORT("KTEST", "Issue136 [1/3] Delete(A) preserves frozen A->B without Ready notif; Revoke(B) releases B",
                    sw_pre == 0 && del_a == 0 && st_ok == 0 &&
                    b_after_del.state == oz::SchedNodeState::RUNNING &&
                    poll_silent == oz::SYS_ERR_WOULDBLOCK &&
                    sw_b_deadlk == oz::SYS_ERR_DEADLK &&
                    rev_b == 0 &&
                    b_after_rev.state == oz::SchedNodeState::WAIT_START &&
                    poll_fired == 0 && sig == 0x1361ULL &&
                    sw_b_ok == 0 && g_i136_b_ran);
    }

    // [2/3] Bidirectional Revoke on derived Caps (A_orig / B_orig)
    {
        bool dir_ok[2]{false, false};
        for (int dir = 0; dir < 2; ++dir) {
            g_i136_b_ran = false;
            std::uint32_t a_orig = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t b_orig = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t a_child = oz::sys_cap_mint(a_orig, oz::CapRights::ALL.raw());
            std::uint32_t b_child = oz::sys_cap_mint(b_orig, oz::CapRights::ALL.raw());
            std::uint32_t b_tcb_cap = oz::sys_cap_mint(b_orig, oz::CapRights::ALL.raw());
            std::uint32_t a_link_cap = oz::sys_cap_mint(a_child, oz::CapRights::ALL.raw());
            std::uint32_t b_link_cap = oz::sys_cap_mint(b_child, oz::CapRights::ALL.raw());
            std::uint32_t t_b = ktest_make_worker(i136_b_worker, 0x700F81000000ULL + (static_cast<std::uint64_t>(dir) << 20));
            std::uint32_t na = oz::sys_notification_create(oz::CAP_RAM);
            std::uint32_t nb = oz::sys_notification_create(oz::CAP_RAM);

            oz::sys_tcb_bind_sched_node(t_b, b_tcb_cap);
            ktest_bind_sched_node_notif(a_orig, na, 0x1362ULL);
            ktest_bind_sched_node_notif(b_orig, nb, 0x1363ULL);

            std::int64_t sw_pre = oz::sys_sched_node_switch(a_link_cap, b_link_cap, 50000);
            std::uint64_t sig_a = 0, sig_b = 0;
            oz::sys_notification_poll(na, &sig_a);
            oz::sys_notification_poll(nb, &sig_b);

            int rev = (dir == 0) ? oz::sys_cap_revoke(a_child) : oz::sys_cap_revoke(b_child);
            oz::SchedNodeStateInfo a_st{}, b_st{};
            oz::sys_sched_node_get_state(a_orig, &a_st);
            oz::sys_sched_node_get_state(b_orig, &b_st);
            int pa = oz::sys_notification_poll(na, &sig_a);
            int pb = oz::sys_notification_poll(nb, &sig_b);
            std::int64_t sw_b = oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, b_orig, 50000);

            dir_ok[dir] = (sw_pre == 0 && rev == 0 &&
                           !a_st.has_callee && a_st.state == oz::SchedNodeState::WAIT_START &&
                           b_st.state == oz::SchedNodeState::WAIT_START &&
                           pa == 0 && sig_a == 0x1362ULL &&
                           pb == 0 && sig_b == 0x1363ULL &&
                           sw_b == 0 && g_i136_b_ran);

            oz::sys_cap_delete(nb);
            oz::sys_cap_delete(na);
            oz::sys_cap_delete(t_b);
            oz::sys_cap_delete(b_link_cap);
            oz::sys_cap_delete(a_link_cap);
            oz::sys_cap_delete(b_tcb_cap);
            oz::sys_cap_delete(b_child);
            oz::sys_cap_delete(a_child);
            oz::sys_cap_delete(b_orig);
            oz::sys_cap_delete(a_orig);
        }

        TEST_REPORT("KTEST", "Issue136 [2/3] Bidirectional Revoke(A_orig / B_orig) severs A<->B cleanly",
                    dir_ok[0] && dir_ok[1]);
    }

    // [3/3] 3-level frozen chain A->B->C on a single RamObject slice reclaimed cleanly by RamObject::reset()
    {
        bool ok_live = false;
        bool ok_deleted = false;
        for (int mode = 0; mode < 2; ++mode) {
            std::uint32_t ram_slice = oz::sys_ram_slice(oz::CAP_RAM, 4);
            std::uint32_t a = oz::sys_sched_node_create(ram_slice);
            std::uint32_t b = oz::sys_sched_node_create(ram_slice);
            std::uint32_t c = oz::sys_sched_node_create(ram_slice);

            std::int64_t sw1 = oz::sys_sched_node_switch(b, c, 20000);
            std::int64_t sw2 = oz::sys_sched_node_switch(a, b, 20000);

            if (mode == 1) {
                oz::sys_cap_delete(a);
                oz::sys_cap_delete(b);
                oz::sys_cap_delete(c);
            }

            int rst = oz::sys_ram_reset(ram_slice);
            std::uint64_t tot = 0, rem = 0, rem_p = 0;
            int info = oz::sys_ram_get_info(ram_slice, &tot, &rem, &rem_p);
            bool ok = (sw1 == 0 && sw2 == 0 && rst == 0 && info == 0 && tot > 0 && rem == tot);
            if (mode == 0) {
                ok_live = ok;
                oz::sys_cap_delete(c);
                oz::sys_cap_delete(b);
                oz::sys_cap_delete(a);
            } else {
                ok_deleted = ok;
            }
            oz::sys_cap_delete(ram_slice);
        }

        TEST_REPORT("KTEST", "Issue136 [3/3] Same-RamObject 3-level chain bulk reset() reclaims 100% without leak",
                    ok_live && ok_deleted);
    }
}

REGISTER_TEST_SUITE("sched/sched_node_mutual_delegation_link", run_sched_node_mutual_delegation_link_tests);

// =============================================================================
// 44. Issue 0137: SchedNode <-> TCB Mutual Cap Binding
// =============================================================================
static volatile bool g_i137_ran = false;
static std::uint32_t g_i137_wait_notif = 0;
static std::uint32_t g_i137_ep_srv = 0;
static std::uint32_t g_i137_ep_cli = 0;
static std::uint32_t g_i137_revoke_cap = 0;
static volatile int  g_i137_revoke_ret = -1;

static void i137_spin_worker() {
    g_i137_ran = true;
    std::uint64_t val = 0;
    oz::sys_notification_wait(g_i137_wait_notif, &val);
    worker_exit();
}

static void i137_wait_worker() {
    std::uint64_t val = 0;
    oz::sys_notification_wait(g_i137_wait_notif, &val);
    g_i137_ran = true;
    worker_exit();
}

static void i137_cc_srv_worker() {
    oz::IPCMessage req{}, rep{};
    if (oz::sys_reply_and_recv(g_i137_ep_srv, nullptr, &req) == 0) {
        if (g_i137_revoke_cap != 0) {
            g_i137_revoke_ret = oz::sys_cap_revoke(g_i137_revoke_cap);
        } else {
            std::uint64_t val = 0;
            oz::sys_notification_wait(g_i137_wait_notif, &val);
        }
        rep.data[0] = 0x137;
        oz::sys_reply(&rep);
    }
    worker_exit();
}

static void i137_cc_cli_worker() {
    oz::IPCMessage req{}, rep{};
    req.data[0] = 1;
    oz::sys_call_ext(g_i137_ep_cli, &req, &rep);
    worker_exit();
}

static void run_sched_node_tcb_mutual_binding_tests() {
    oz::sys_debug_print("\n\r--- [SchedNode <-> TCB Mutual Cap Binding Tests (Issue 0137)] ---\n\r");

    // [1/4] Delete(T) while S<->T bound keeps S Ready & T runnable; Revoke(S) severs binding
    {
        g_i137_ran = false;
        std::uint32_t hold_n = oz::sys_notification_create(oz::CAP_RAM);
        g_i137_wait_notif = hold_n;
        std::uint32_t s = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t t = ktest_make_worker(i137_spin_worker, 0x700F90000000ULL);
        oz::sys_tcb_bind_sched_node(t, s);

        int del_t = oz::sys_cap_delete(t);
        oz::SchedNodeStateInfo st_after_del{};
        int get_ok = oz::sys_sched_node_get_state(s, &st_after_del);
        SchedResult sw_alive = ktest_switch(oz::CAP_ROOT_SCHED_NODE, s, 50000);

        int rev_s = oz::sys_cap_revoke(s);
        oz::SchedNodeStateInfo st_after_rev{};
        oz::sys_sched_node_get_state(s, &st_after_rev);
        SchedResult sw_dead = ktest_switch(oz::CAP_ROOT_SCHED_NODE, s, 50000);

        oz::sys_cap_delete(s);
        oz::sys_cap_delete(hold_n);

        TEST_REPORT("KTEST", "Issue137 [1/4] Delete(T) keeps S Ready & T runnable; Revoke(S) severs binding",
                    del_t == 0 && get_ok == 0 &&
                    st_after_del.has_tcb &&
                    st_after_del.dispatch_state == oz::SchedNodeDispatchState::Ready &&
                    sw_alive.reason == SchedReason::BLOCKED && g_i137_ran &&
                    rev_s == 0 && !st_after_rev.has_tcb &&
                    sw_dead.reason == SchedReason::ORPHANED);
    }

    // [2/4] Delete(standalone S) keeps bound_notif_cslot alive on T wakeup; Revoke(T) releases S
    {
        g_i137_ran = false;
        std::uint32_t wake_n = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t ready_n = oz::sys_notification_create(oz::CAP_RAM);
        g_i137_wait_notif = wake_n;

        std::uint32_t s = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t t = ktest_make_worker(i137_wait_worker, 0x700F91000000ULL);
        oz::sys_tcb_bind_sched_node(t, s);
        ktest_bind_sched_node_notif(s, ready_n, 0x1372ULL);

        SchedResult sw_blk = ktest_switch(oz::CAP_ROOT_SCHED_NODE, s, 50000);
        std::uint64_t sig = 0;
        oz::sys_notification_poll(ready_n, &sig);

        int del_s = oz::sys_cap_delete(s);
        ktest_notif_signal(wake_n, 1ULL);
        int poll_ok = oz::sys_notification_poll(ready_n, &sig);

        int rev_t = oz::sys_cap_revoke(t);
        oz::sys_cap_delete(t);
        oz::sys_cap_delete(ready_n);
        oz::sys_cap_delete(wake_n);

        TEST_REPORT("KTEST", "Issue137 [2/4] Delete(S) preserves bound_notif_cslot Ready signal on T wakeup",
                    sw_blk.reason == SchedReason::BLOCKED &&
                    del_s == 0 &&
                    poll_ok == 0 && sig == 0x1372ULL &&
                    rev_t == 0);
    }

    // [3/4] Bidirectional Revoke(S_orig / T_orig) including IPC Call Chain root C -> S1
    {
        bool dir_ok[2]{false, false};
        for (int dir = 0; dir < 2; ++dir) {
            std::uint32_t ep_c = 0, ep_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
            std::uint32_t hold_n = oz::sys_notification_create(oz::CAP_RAM);
            g_i137_ep_cli = ep_c;
            g_i137_ep_srv = ep_s;
            g_i137_wait_notif = hold_n;
            g_i137_revoke_cap = 0;
            g_i137_revoke_ret = -1;

            std::uint32_t s_orig = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t c_orig = ktest_make_worker(i137_cc_cli_worker, 0x700F92000000ULL + (static_cast<std::uint64_t>(dir) << 20));
            std::uint32_t s1_tcb = ktest_make_worker(i137_cc_srv_worker, 0x700F93000000ULL + (static_cast<std::uint64_t>(dir) << 20));
            std::uint32_t s1_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t s_child = oz::sys_cap_mint(s_orig, oz::CapRights::ALL.raw());
            std::uint32_t c_child = oz::sys_cap_mint(c_orig, oz::CapRights::ALL.raw());

            oz::sys_tcb_bind_sched_node(s1_tcb, s1_bat);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, s1_bat, 50000); // S1 waits on ep_s

            oz::sys_tcb_bind_sched_node(c_child, s_child);
            SchedResult sw_cc = ktest_switch(oz::CAP_ROOT_SCHED_NODE, s_orig, 50000); // C -> S1, S1 blocks on hold_n

            int rev = (dir == 0) ? oz::sys_cap_revoke(s_orig) : oz::sys_cap_revoke(c_orig);
            oz::SchedNodeStateInfo st{};
            oz::sys_sched_node_get_state(s_orig, &st);
            SchedResult sw_after = ktest_switch(oz::CAP_ROOT_SCHED_NODE, s_orig, 50000);

            dir_ok[dir] = (sw_cc.reason == SchedReason::BLOCKED &&
                           rev == 0 && !st.has_tcb &&
                           sw_after.reason == SchedReason::ORPHANED);

            oz::sys_tcb_cancel_ipc(c_orig);
            ktest_notif_signal(hold_n, 1ULL);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, s1_bat, 50000);

            oz::sys_cap_delete(c_child);
            oz::sys_cap_delete(s_child);
            oz::sys_cap_delete(s1_bat);
            oz::sys_cap_delete(s1_tcb);
            oz::sys_cap_delete(c_orig);
            oz::sys_cap_delete(s_orig);
            oz::sys_cap_delete(hold_n);
            oz::sys_cap_delete(ep_c);
            oz::sys_cap_delete(ep_s);
        }

        // Also test active Call Chain revocation: S1 revokes root C while running on b_c
        bool active_ok = false;
        {
            std::uint32_t ep_c = 0, ep_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
            g_i137_ep_cli = ep_c;
            g_i137_ep_srv = ep_s;
            g_i137_revoke_ret = -1;

            std::uint32_t b_c = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t c_orig = ktest_make_worker(i137_cc_cli_worker, 0x700F94000000ULL);
            std::uint32_t s1_tcb = ktest_make_worker(i137_cc_srv_worker, 0x700F95000000ULL);
            std::uint32_t s1_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t c_child = oz::sys_cap_mint(c_orig, oz::CapRights::ALL.raw());

            g_i137_revoke_cap = c_orig;
            oz::sys_tcb_bind_sched_node(s1_tcb, s1_bat);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, s1_bat, 50000);
            oz::sys_tcb_bind_sched_node(c_child, b_c);

            SchedResult sw_act = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_c, 50000);
            oz::SchedNodeStateInfo st{};
            oz::sys_sched_node_get_state(b_c, &st);
            oz::sys_tcb_cancel_ipc(c_orig); // Cut C->S1 so S1 promotes to s1_bat and completes user store
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, s1_bat, 50000);
            active_ok = (g_i137_revoke_ret == 0 &&
                         sw_act.reason == SchedReason::ORPHANED &&
                         !st.has_tcb);
            g_i137_revoke_cap = 0;

            oz::sys_cap_delete(c_child);
            oz::sys_cap_delete(s1_bat);
            oz::sys_cap_delete(s1_tcb);
            oz::sys_cap_delete(c_orig);
            oz::sys_cap_delete(b_c);
            oz::sys_cap_delete(ep_c);
            oz::sys_cap_delete(ep_s);
        }

        TEST_REPORT("KTEST", "Issue137 [3/4] Bidirectional Revoke(S_orig / T_orig) incl. IPC Call Chain root",
                    dir_ok[0] && dir_ok[1] && active_ok);
    }

    // [4/4] Same RamObject slice holding A->B->C delegation chain AND T_A<->A, T_B<->B, T_C<->C
    {
        bool ok_live = false;
        bool ok_deleted = false;
        for (int mode = 0; mode < 2; ++mode) {
            std::uint32_t ram_slice = oz::sys_ram_slice(oz::CAP_RAM, 16);
            std::uint32_t a = oz::sys_sched_node_create(ram_slice);
            std::uint32_t b = oz::sys_sched_node_create(ram_slice);
            std::uint32_t c = oz::sys_sched_node_create(ram_slice);
            std::uint32_t ta = oz::sys_tcb_create(ram_slice);
            std::uint32_t tb = oz::sys_tcb_create(ram_slice);
            std::uint32_t tc = oz::sys_tcb_create(ram_slice);

            int ba = oz::sys_tcb_bind_sched_node(ta, a);
            int bb = oz::sys_tcb_bind_sched_node(tb, b);
            int bc = oz::sys_tcb_bind_sched_node(tc, c);
            std::int64_t sw1 = oz::sys_sched_node_switch(b, c, 20000);
            std::int64_t sw2 = oz::sys_sched_node_switch(a, b, 20000);

            if (mode == 1) {
                oz::sys_cap_delete(a);
                oz::sys_cap_delete(b);
                oz::sys_cap_delete(c);
                oz::sys_cap_delete(ta);
                oz::sys_cap_delete(tb);
                oz::sys_cap_delete(tc);
            }

            int rst = oz::sys_ram_reset(ram_slice);
            std::uint64_t tot = 0, rem = 0, rem_p = 0;
            int info = oz::sys_ram_get_info(ram_slice, &tot, &rem, &rem_p);
            bool ok = (ba == 0 && bb == 0 && bc == 0 &&
                       sw1 == 0 && sw2 == 0 &&
                       rst == 0 && info == 0 && tot > 0 && rem == tot);
            if (mode == 0) {
                ok_live = ok;
                oz::sys_cap_delete(tc);
                oz::sys_cap_delete(tb);
                oz::sys_cap_delete(ta);
                oz::sys_cap_delete(c);
                oz::sys_cap_delete(b);
                oz::sys_cap_delete(a);
            } else {
                ok_deleted = ok;
            }
            oz::sys_cap_delete(ram_slice);
        }

        TEST_REPORT("KTEST", "Issue137 [4/4] Same-RamObject A->B->C + T_A/T_B/T_C bulk reset() reclaims 100%",
                    ok_live && ok_deleted);
    }
}

REGISTER_TEST_SUITE("sched/sched_node_tcb_mutual_binding", run_sched_node_tcb_mutual_binding_tests);

} // namespace
} // namespace oz::ktest
