#include "ktest_helpers.hpp"

namespace oz::ktest {
namespace {


// -----------------------------------------------------------------------------
// IRQHandler Notification + V_IRQ -> SchedNode Delegation Tests (Issue 0120)
// -----------------------------------------------------------------------------
static std::uint32_t g_vi_irq_cap = 0;
static std::uint32_t g_vi_irq_notif = 0;
static std::uint32_t g_vi_notif = 0;
static std::uint32_t g_vi_block_notif = 0;
static std::uint32_t g_vi_target_irq_for_revoke = 0;
static std::uint32_t g_vi_target_s_for_revoke = 0;

static volatile int g_vi_fast_count = 0;
static volatile bool g_vi_spin_entered = false;
static volatile bool g_vi_spin_stop = false;
static volatile int g_vi_spin_post_ack = 0;
static volatile std::uint64_t g_vi_last_mask_lo = 0;
static volatile int g_vi_gap_step = 0;
static volatile int g_vi_gap_second_wait_res = -1;
static volatile std::uint64_t g_vi_gap_second_lo = 0;
static volatile bool g_vi_revoke_done = false;
static volatile int g_vi_revoke_res = -1;
static volatile bool g_vi_sub_t_blocked = false;
static volatile bool g_vi_sub_s_resumed = false;
static volatile bool g_vi_sub_s_stop = false;

static void vi_fast_handler() {
    std::uint64_t lo = 0;
    (void)oz::sys_irq_ack(g_vi_irq_cap);
    while (oz::sys_notification_wait(g_vi_irq_notif, &lo) == 0) {
        g_vi_last_mask_lo = lo;
        g_vi_fast_count = g_vi_fast_count + 1;
        ktest_notif_signal(g_vi_notif, static_cast<std::uint64_t>(g_vi_fast_count));
        (void)oz::sys_irq_ack(g_vi_irq_cap);
    }
    worker_exit();
}

static void vi_spin_handler() {
    std::uint64_t lo = 0;
    (void)oz::sys_irq_ack(g_vi_irq_cap);
    if (oz::sys_notification_wait(g_vi_irq_notif, &lo) == 0) {
        g_vi_spin_entered = true;
        while (!g_vi_spin_stop) {
            __asm__ volatile("pause");
        }
        (void)oz::sys_irq_ack(g_vi_irq_cap);
        g_vi_spin_post_ack = g_vi_spin_post_ack + 1;
    }
    worker_exit();
}

static void vi_gap_handler() {
    std::uint64_t lo = 0;
    (void)oz::sys_irq_ack(g_vi_irq_cap);
    if (oz::sys_notification_wait(g_vi_irq_notif, &lo) == 0) {
        g_vi_gap_step = 1;
        // Ack BEFORE calling Wait, then trigger a second IRQ in the Ack->Wait gap
        (void)oz::sys_irq_ack(g_vi_irq_cap);
        (void)oz::sys_irq_trigger(g_vi_irq_cap);
        std::uint64_t lo2 = 0;
        g_vi_gap_second_wait_res = oz::sys_notification_wait(g_vi_irq_notif, &lo2);
        g_vi_gap_second_lo = lo2;
        g_vi_gap_step = 2;
    }
    worker_exit();
}

static void vi_base_share_handler() {
    std::uint64_t lo = 0;
    (void)oz::sys_irq_ack(g_vi_irq_cap);
    // Spin on Base Domain while triggering IRQ once -> must NOT push V_IRQ while S is active
    g_vi_spin_entered = true;
    (void)oz::sys_irq_trigger(g_vi_irq_cap);
    for (int i = 0; i < 50000; ++i) {
        __asm__ volatile("pause");
    }
    // Wait consumes accumulated bit immediately without blocking
    if (oz::sys_notification_wait(g_vi_irq_notif, &lo) == 0) {
        g_vi_last_mask_lo = lo;
        g_vi_fast_count = g_vi_fast_count + 1;
        (void)oz::sys_irq_ack(g_vi_irq_cap);
    }
    // Now enter Wait and block (S becomes WAIT_START), next IRQ launches V_IRQ -> S
    if (oz::sys_notification_wait(g_vi_irq_notif, &lo) == 0) {
        g_vi_fast_count = g_vi_fast_count + 1;
        (void)oz::sys_irq_ack(g_vi_irq_cap);
    }
    worker_exit();
}

static void vi_subchain_s_worker() {
    while (!g_vi_sub_s_stop) {
        if (g_vi_sub_t_blocked) {
            g_vi_sub_s_resumed = true;
        }
        __asm__ volatile("pause");
    }
    worker_exit();
}

static void vi_subchain_t_worker() {
    std::uint64_t lo = 0;
    g_vi_sub_t_blocked = true;
    (void)oz::sys_notification_wait(g_vi_block_notif, &lo);
    g_vi_sub_t_blocked = false;
    while (!g_vi_sub_s_stop) {
        __asm__ volatile("pause");
    }
    worker_exit();
}

static void vi_nested_revoke_outer_worker() {
    std::uint64_t lo = 0;
    (void)oz::sys_irq_ack(g_vi_irq_cap);
    if (oz::sys_notification_wait(g_vi_irq_notif, &lo) == 0) {
        g_vi_spin_entered = true;
        // Trigger inner IRQ while running inside outer IRQ domain -> pauses outer IRQ domain!
        (void)oz::sys_irq_trigger(g_vi_target_irq_for_revoke);
        while (!g_vi_spin_stop) {
            __asm__ volatile("pause");
        }
    }
    worker_exit();
}

static void vi_nested_revoke_inner_worker() {
    std::uint64_t lo = 0;
    (void)oz::sys_irq_ack(g_vi_target_irq_for_revoke);
    if (oz::sys_notification_wait(g_vi_block_notif, &lo) == 0) {
        g_vi_revoke_res = oz::sys_cap_revoke(g_vi_target_s_for_revoke);
        g_vi_revoke_done = true;
    }
    worker_exit();
}

void run_irq_virtual_sched_tests() {
    oz::sys_debug_print("\n\r--- 21. IRQ Notification + V_IRQ -> SchedNode Tests (Issue 0120) ---\n\r");

    // 1. Rights separation (including BIND_SCHED_NODE, ACK, SetBudgetNotif) & Ack requires registration
    {
        std::uint32_t irq = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x4A);
        std::uint32_t ev_n = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t sn = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t irq_ack_only = oz::sys_cap_mint(
            irq, oz::CapRights::for_irq_handler(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::IRQHandler::ACK).raw());
        std::uint32_t irq_no_ack = oz::sys_cap_mint(
            irq, oz::CapRights::for_irq_handler(
                oz::SlotRights::ALL, oz::CommRights::GRANT,
                oz::ObjectRights::IRQHandler::CONFIGURE_BUDGET | oz::ObjectRights::IRQHandler::SET_NOTIFICATION |
                oz::ObjectRights::IRQHandler::BIND_SCHED_NODE | oz::ObjectRights::IRQHandler::TRIGGER).raw());
        std::uint32_t irq_no_bind = oz::sys_cap_mint(
            irq, oz::CapRights::for_irq_handler(
                oz::SlotRights::ALL, oz::CommRights::GRANT,
                oz::ObjectRights::IRQHandler::CONFIGURE_BUDGET | oz::ObjectRights::IRQHandler::SET_NOTIFICATION |
                oz::ObjectRights::IRQHandler::ACK).raw());
        std::uint32_t sn_no_use = oz::sys_cap_mint(
            sn, oz::CapRights::for_sched_node(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::SchedNode::READ_STATE).raw());

        int unreg_ack = oz::sys_irq_ack(irq_ack_only);
        int bind_denied_irq = oz::sys_irq_bind_sched_node(irq_no_bind, sn);
        int bind_denied_sn = oz::sys_irq_bind_sched_node(irq, sn_no_use);
        int bnotif_denied = oz::sys_irq_set_budget_notif(irq_ack_only, ev_n, 1);
        int bind_ok = oz::sys_irq_bind_sched_node(irq, sn);
        int ack_denied = oz::sys_irq_ack(irq_no_ack);
        int ack_ok = oz::sys_irq_ack(irq_ack_only);

        oz::sys_cap_delete(sn_no_use);
        oz::sys_cap_delete(irq_no_bind);
        oz::sys_cap_delete(irq_no_ack);
        oz::sys_cap_delete(irq_ack_only);
        oz::sys_cap_delete(sn);
        oz::sys_cap_delete(ev_n);
        oz::sys_cap_delete(irq);

        TEST_REPORT("KTEST", "IRQ rights separation (BIND_SCHED_NODE/ACK/SetBudgetNotif/SchedNode::USE)",
                    unreg_ack == oz::SYS_ERR_INVALID && bind_denied_irq == oz::SYS_ERR_PERM &&
                    bind_denied_sn == oz::SYS_ERR_PERM && bnotif_denied == oz::SYS_ERR_PERM &&
                    bind_ok == 0 && ack_denied == oz::SYS_ERR_PERM && ack_ok == 0);
    }

    // 2. Fast Path Notification + V_IRQ -> S roundtrip, explicit Ack, and Deferred Doorbell suppression
    {
        std::uint32_t irq = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x4B);
        std::uint32_t ev_n = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t s_doorbell = oz::sys_notification_create(oz::CAP_RAM);
        g_vi_irq_cap = irq;
        g_vi_irq_notif = ev_n;
        g_vi_notif = oz::sys_notification_create(oz::CAP_RAM);
        g_vi_fast_count = 0;

        std::uint32_t h_tcb = ktest_make_worker(vi_fast_handler, 0x700450000000ULL);
        std::uint32_t b_h = oz::sys_sched_node_create(oz::CAP_RAM);
        ktest_bind_sched_node_notif(b_h, s_doorbell, 0xD001ULL);
        oz::sys_tcb_bind_sched_node(h_tcb, b_h);
        std::uint64_t drain = 0;
        oz::sys_notification_poll(s_doorbell, &drain);

        ktest_bind_irq_notif(irq, ev_n, 0x4B01ULL);
        oz::sys_irq_bind_sched_node(irq, b_h);
        oz::sys_irq_configure_budget(irq, 50000, 0);

        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_h, 50000); // H calls Ack and enters Wait(ev_n)
        oz::sys_notification_poll(s_doorbell, &drain);

        oz::sys_irq_trigger(irq);
        for (int i = 0; i < 1000 && g_vi_fast_count < 1; ++i) {
            __asm__ volatile("pause");
        }
        std::uint64_t db_after1 = 0;
        bool doorbell_suppressed = (oz::sys_notification_poll(s_doorbell, &db_after1) == oz::SYS_ERR_WOULDBLOCK);

        oz::sys_irq_trigger(irq);
        for (int i = 0; i < 1000 && g_vi_fast_count < 2; ++i) {
            __asm__ volatile("pause");
        }
        std::uint64_t badge = 0;
        bool sig_ok = (oz::sys_notification_poll(g_vi_notif, &badge) == 0 && (badge & 2));

        oz::sys_irq_configure_budget(irq, 0, 0);
        oz::sys_cap_delete(h_tcb);
        oz::sys_cap_delete(b_h);
        oz::sys_cap_delete(s_doorbell);
        oz::sys_cap_delete(g_vi_notif);
        oz::sys_cap_delete(ev_n);
        oz::sys_cap_delete(irq);

        TEST_REPORT("KTEST", "IRQ Fast Path V_IRQ->S roundtrip, explicit Ack & Doorbell suppression",
                    g_vi_fast_count == 2 && sig_ok && doorbell_suppressed);
    }

    // 3. Two-stage time limit: per_irq_limit_us demotion (V_IRQ > 0) vs cumulative exhaustion (expired == V_IRQ)
    {
        // 3a: per_irq_limit_us (2000us) < cumulative budget (50000us)
        std::uint32_t irq = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x4C);
        std::uint32_t ev_n = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t b_notif = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t s_notif = oz::sys_notification_create(oz::CAP_RAM);
        g_vi_irq_cap = irq;
        g_vi_irq_notif = ev_n;
        g_vi_spin_entered = false;
        g_vi_spin_stop = false;
        g_vi_spin_post_ack = 0;

        std::uint32_t h_tcb = ktest_make_worker(vi_spin_handler, 0x700451000000ULL);
        std::uint32_t b_h = oz::sys_sched_node_create(oz::CAP_RAM);
        ktest_bind_sched_node_notif(b_h, s_notif, 0xC101ULL);
        oz::sys_tcb_bind_sched_node(h_tcb, b_h);

        ktest_bind_irq_notif(irq, ev_n, 0x4C01ULL);
        ktest_bind_irq_budget_notif(irq, b_notif, 0xB101ULL);
        oz::sys_irq_bind_sched_node(irq, b_h);
        oz::sys_irq_configure_budget(irq, 50000, 2000);

        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_h, 50000);
        std::uint64_t drain = 0;
        oz::sys_notification_poll(s_notif, &drain);

        oz::sys_irq_trigger(irq);
        std::uint64_t s_bdg = 0, b_bdg = 0;
        for (int i = 0; i < 500000; ++i) {
            if (oz::sys_notification_poll(s_notif, &s_bdg) == 0) break;
            __asm__ volatile("pause");
        }
        bool budget_not_exhausted = (oz::sys_notification_poll(b_notif, &b_bdg) == oz::SYS_ERR_WOULDBLOCK);
        // Base Domain resumes demoted S to finish & Ack
        g_vi_spin_stop = true;
        SchedResult r_fin = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_h, 50000);
        bool demote_ok = (g_vi_spin_entered && s_bdg == 0xC101ULL && budget_not_exhausted &&
                          g_vi_spin_post_ack == 1 && r_fin.reason == SchedReason::ORPHANED);

        oz::sys_cap_delete(h_tcb);
        oz::sys_cap_delete(b_h);
        oz::sys_cap_delete(s_notif);
        oz::sys_cap_delete(b_notif);
        oz::sys_cap_delete(ev_n);
        oz::sys_cap_delete(irq);

        // 3b: cumulative exhaustion (per_irq_limit_us == 0 and per_irq_limit_us >= budget)
        auto run_exhaust_case = [](std::uint8_t vec, std::uint64_t budget, std::uint64_t per_limit) -> bool {
            std::uint32_t iq = oz::sys_irq_get(oz::CAP_IRQ_CNODE, vec);
            std::uint32_t en = oz::sys_notification_create(oz::CAP_RAM);
            std::uint32_t bn = oz::sys_notification_create(oz::CAP_RAM);
            std::uint32_t sn = oz::sys_notification_create(oz::CAP_RAM);
            g_vi_irq_cap = iq;
            g_vi_irq_notif = en;
            g_vi_spin_entered = false;
            g_vi_spin_stop = false;
            g_vi_spin_post_ack = 0;

            std::uint32_t ht = ktest_make_worker(vi_spin_handler, 0x700452000000ULL);
            std::uint32_t bh = oz::sys_sched_node_create(oz::CAP_RAM);
            ktest_bind_sched_node_notif(bh, sn, 0xC202ULL);
            oz::sys_tcb_bind_sched_node(ht, bh);

            ktest_bind_irq_notif(iq, en, 0x4D01ULL);
            ktest_bind_irq_budget_notif(iq, bn, 0xB202ULL);
            oz::sys_irq_bind_sched_node(iq, bh);
            oz::sys_irq_configure_budget(iq, budget, per_limit);

            ktest_switch(oz::CAP_ROOT_SCHED_NODE, bh, 50000);
            std::uint64_t dr = 0;
            oz::sys_notification_poll(sn, &dr);

            oz::sys_irq_trigger(iq);
            std::uint64_t bb = 0, sb = 0;
            for (int i = 0; i < 500000; ++i) {
                if (oz::sys_notification_poll(bn, &bb) == 0) break;
                __asm__ volatile("pause");
            }
            bool s_ready_notif = (oz::sys_notification_poll(sn, &sb) == 0 && sb == 0xC202ULL);
            // Trigger while masked must NOT deliver
            oz::sys_irq_trigger(iq);
            std::uint64_t en_lo = 0;
            bool stayed_masked = (oz::sys_notification_poll(en, &en_lo) == oz::SYS_ERR_WOULDBLOCK);

            g_vi_spin_stop = true;
            SchedResult rf = ktest_switch(oz::CAP_ROOT_SCHED_NODE, bh, 50000);

            oz::sys_cap_delete(ht);
            oz::sys_cap_delete(bh);
            oz::sys_cap_delete(sn);
            oz::sys_cap_delete(bn);
            oz::sys_cap_delete(en);
            oz::sys_cap_delete(iq);
            return g_vi_spin_entered && bb == 0xB202ULL && s_ready_notif &&
                   stayed_masked && g_vi_spin_post_ack == 1 && rf.reason == SchedReason::ORPHANED;
        };

        bool ex0_ok = run_exhaust_case(0x4D, 3000, 0);
        bool ex_ge_ok = run_exhaust_case(0x4E, 3000, 8000);

        TEST_REPORT("KTEST", "IRQ 2-stage limit: per_irq_limit demotion & cumulative V_IRQ exhaustion (0/>=)",
                    demote_ok && ex0_ok && ex_ge_ok);
    }

    // 4. Base Domain sharing, multi-IRQHandler duplicate registration & Ack->Wait gap re-interrupt
    {
        // 4a: Base Domain sharing
        std::uint32_t irq_sh = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x36);
        std::uint32_t en_sh = oz::sys_notification_create(oz::CAP_RAM);
        g_vi_irq_cap = irq_sh;
        g_vi_irq_notif = en_sh;
        g_vi_spin_entered = false;
        g_vi_fast_count = 0;
        g_vi_last_mask_lo = 0;

        std::uint32_t sh_tcb = ktest_make_worker(vi_base_share_handler, 0x700453000000ULL);
        std::uint32_t sh_b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(sh_tcb, sh_b);
        ktest_bind_irq_notif(irq_sh, en_sh, 0x101ULL);
        oz::sys_irq_bind_sched_node(irq_sh, sh_b);
        oz::sys_irq_configure_budget(irq_sh, 50000, 0);
        SchedResult r_sh = ktest_switch(oz::CAP_ROOT_SCHED_NODE, sh_b, 50000);
        bool share_first = (r_sh.reason == SchedReason::BLOCKED && g_vi_fast_count == 1 && g_vi_last_mask_lo == 0x101ULL);
        oz::sys_irq_trigger(irq_sh);
        bool share_second = (g_vi_fast_count == 2);
        oz::sys_cap_delete(sh_tcb);
        oz::sys_cap_delete(sh_b);
        oz::sys_cap_delete(en_sh);
        oz::sys_cap_delete(irq_sh);

        // 4b: Duplicate registration of same S on two IRQHandlers
        std::uint32_t irq_a = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x37);
        std::uint32_t irq_b = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x38);
        std::uint32_t en_dup = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t s_dup = oz::sys_sched_node_create(oz::CAP_RAM);
        ktest_bind_irq_notif(irq_a, en_dup, 0x1ULL);
        ktest_bind_irq_notif(irq_b, en_dup, 0x2ULL);
        int bind_a = oz::sys_irq_bind_sched_node(irq_a, s_dup);
        int bind_b = oz::sys_irq_bind_sched_node(irq_b, s_dup);
        oz::sys_irq_configure_budget(irq_a, 50000, 0);
        oz::sys_irq_configure_budget(irq_b, 50000, 0);
        oz::sys_irq_ack(irq_a);
        oz::sys_irq_ack(irq_b);
        oz::sys_irq_trigger(irq_a);
        oz::sys_irq_trigger(irq_b);
        std::uint64_t dup_lo = 0;
        bool dup_ok = (bind_a == 0 && bind_b == 0 &&
                       oz::sys_notification_poll(en_dup, &dup_lo) == 0 && dup_lo == 0x3ULL);
        oz::sys_cap_delete(s_dup);
        oz::sys_cap_delete(en_dup);
        oz::sys_cap_delete(irq_b);
        oz::sys_cap_delete(irq_a);

        // 4c: Ack -> Wait gap re-interrupt (No Lost Wakeup)
        std::uint32_t irq_gap = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x39);
        std::uint32_t en_gap = oz::sys_notification_create(oz::CAP_RAM);
        g_vi_irq_cap = irq_gap;
        g_vi_irq_notif = en_gap;
        g_vi_gap_step = 0;
        g_vi_gap_second_wait_res = -1;
        g_vi_gap_second_lo = 0;
        std::uint32_t gap_tcb = ktest_make_worker(vi_gap_handler, 0x700454000000ULL);
        std::uint32_t gap_b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(gap_tcb, gap_b);
        ktest_bind_irq_notif(irq_gap, en_gap, 0x99ULL);
        oz::sys_irq_bind_sched_node(irq_gap, gap_b);
        oz::sys_irq_configure_budget(irq_gap, 50000, 0);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, gap_b, 50000);
        oz::sys_irq_trigger(irq_gap);
        bool gap_ok = (g_vi_gap_step == 2 && g_vi_gap_second_wait_res == 0 && g_vi_gap_second_lo == 0x99ULL);
        oz::sys_cap_delete(gap_tcb);
        oz::sys_cap_delete(gap_b);
        oz::sys_cap_delete(en_gap);
        oz::sys_cap_delete(irq_gap);

        TEST_REPORT("KTEST", "IRQ Base Domain sharing, duplicate SchedNode binding & Ack->Wait no lost wakeup",
                    share_first && share_second && dup_ok && gap_ok);
    }

    // 5. Frozen subchain dispatch (V_IRQ -> S -> T), S revocation & Deferred Doorbell for S2 != S
    {
        // 5a: Frozen subchain V_IRQ -> S -> T via spliceFrozenSubchain, T blocks -> resumes S inside IRQ domain
        std::uint32_t irq_sub = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x3A);
        std::uint32_t en_sub = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t t_blk_n = oz::sys_notification_create(oz::CAP_RAM);
        g_vi_irq_notif = en_sub;
        g_vi_block_notif = t_blk_n;
        g_vi_sub_t_blocked = false;
        g_vi_sub_s_resumed = false;
        g_vi_sub_s_stop = false;

        std::uint32_t s_tcb = ktest_make_worker(vi_subchain_s_worker, 0x700455000000ULL);
        std::uint32_t t_tcb = ktest_make_worker(vi_subchain_t_worker, 0x700456000000ULL);
        std::uint32_t s_b = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t t_b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(s_tcb, s_b);
        oz::sys_tcb_bind_sched_node(t_tcb, t_b);

        // Build frozen subchain S -> T
        oz::sys_sched_node_switch(s_b, t_b, 20000);
        ktest_bind_irq_notif(irq_sub, en_sub, 0x77ULL);
        oz::sys_irq_bind_sched_node(irq_sub, s_b);
        oz::sys_irq_configure_budget(irq_sub, 50000, 2000);
        oz::sys_irq_ack(irq_sub);

        oz::sys_irq_trigger(irq_sub);
        // S -> T is launched; T blocks on t_blk_n -> unwinds back to S inside IRQ domain -> S sets g_vi_sub_s_resumed!
        for (int i = 0; i < 500000 && !g_vi_sub_s_resumed; ++i) {
            __asm__ volatile("pause");
        }
        bool sub_ok = (g_vi_sub_t_blocked && g_vi_sub_s_resumed);
        g_vi_sub_s_stop = true;
        ktest_notif_signal(t_blk_n, 1ULL);
        oz::sys_cap_revoke(s_b);
        oz::sys_cap_delete(t_b);
        oz::sys_cap_delete(s_b);
        oz::sys_cap_delete(t_tcb);
        oz::sys_cap_delete(s_tcb);
        oz::sys_cap_delete(t_blk_n);
        oz::sys_cap_delete(en_sub);
        oz::sys_cap_delete(irq_sub);

        // 5b: Revoke S while V_IRQ -> S is paused under nested IRQ2
        std::uint32_t irq_outer = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x3B);
        std::uint32_t irq_inner = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x3C);
        std::uint32_t en_out = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t en_in = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t s_out = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t s_in = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t s_out_db = oz::sys_notification_create(oz::CAP_RAM);
        g_vi_target_irq_for_revoke = irq_inner;
        g_vi_target_s_for_revoke = s_out;
        g_vi_block_notif = en_in;
        g_vi_revoke_done = false;
        g_vi_revoke_res = -1;

        std::uint32_t in_tcb = ktest_make_worker(vi_nested_revoke_inner_worker, 0x700457000000ULL);
        oz::sys_tcb_bind_sched_node(in_tcb, s_in);
        ktest_bind_irq_notif(irq_inner, en_in, 0x22ULL);
        oz::sys_irq_bind_sched_node(irq_inner, s_in);
        oz::sys_irq_configure_budget(irq_inner, 50000, 0);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, s_in, 50000);

        ktest_bind_sched_node_notif(s_out, s_out_db, 0xE123ULL);
        std::uint64_t dr = 0;
        oz::sys_notification_poll(s_out_db, &dr);

        std::uint32_t out_tcb = ktest_make_worker(vi_nested_revoke_outer_worker, 0x700458000000ULL);
        g_vi_irq_cap = irq_outer;
        g_vi_irq_notif = en_out;
        g_vi_spin_entered = false;
        g_vi_spin_stop = false;
        oz::sys_tcb_bind_sched_node(out_tcb, s_out);
        ktest_bind_irq_notif(irq_outer, en_out, 0x11ULL);
        oz::sys_irq_bind_sched_node(irq_outer, s_out);
        oz::sys_irq_configure_budget(irq_outer, 50000, 20000);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, s_out, 50000);
        oz::sys_notification_poll(s_out_db, &dr);

        // Trigger outer -> outer triggers inner -> inner revokes s_out while outer IRQ domain is paused!
        oz::sys_irq_trigger(irq_outer);
        std::uint64_t out_db_bdg = 0;
        bool revoke_ok = (g_vi_spin_entered && g_vi_revoke_done && g_vi_revoke_res == 0 &&
                          oz::sys_notification_poll(s_out_db, &out_db_bdg) == 0 && out_db_bdg == 0xE123ULL);
        g_vi_spin_stop = true;
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, s_out, 50000);

        oz::sys_cap_delete(out_tcb);
        oz::sys_cap_delete(in_tcb);
        oz::sys_cap_delete(s_out_db);
        oz::sys_cap_delete(s_out);
        oz::sys_cap_delete(s_in);
        oz::sys_cap_delete(en_out);
        oz::sys_cap_delete(en_in);
        oz::sys_cap_delete(irq_outer);
        oz::sys_cap_delete(irq_inner);

        // 5c: Deferred Doorbell still fires when woken waiter belongs to S2 != S
        std::uint32_t irq_dd = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x3D);
        std::uint32_t en_dd = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t s2_db = oz::sys_notification_create(oz::CAP_RAM);
        g_vi_irq_cap = irq_dd;
        g_vi_irq_notif = en_dd;
        g_vi_fast_count = 0;

        std::uint32_t s2_tcb = ktest_make_worker(vi_gap_handler, 0x700459000000ULL);
        std::uint32_t s2_b = oz::sys_sched_node_create(oz::CAP_RAM);
        ktest_bind_sched_node_notif(s2_b, s2_db, 0xD222ULL);
        oz::sys_tcb_bind_sched_node(s2_tcb, s2_b);

        std::uint32_t s1_tcb = ktest_make_worker(vi_spin_handler, 0x70045A000000ULL);
        std::uint32_t s1_b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(s1_tcb, s1_b);
        ktest_bind_irq_notif(irq_dd, en_dd, 0x3DULL);
        oz::sys_irq_bind_sched_node(irq_dd, s1_b);
        oz::sys_irq_configure_budget(irq_dd, 50000, 0);

        ktest_switch(oz::CAP_ROOT_SCHED_NODE, s2_b, 50000); // s2 waits on en_dd
        oz::sys_notification_poll(s2_db, &dr);
        oz::sys_irq_trigger(irq_dd); // wakes s2 (NOT s1) -> s2's Doorbell MUST fire
        std::uint64_t s2_bdg = 0;
        bool s2_db_fired = (oz::sys_notification_poll(s2_db, &s2_bdg) == 0 && s2_bdg == 0xD222ULL);

        oz::sys_cap_delete(s2_tcb);
        oz::sys_cap_delete(s2_b);
        oz::sys_cap_delete(s1_tcb);
        oz::sys_cap_delete(s1_b);
        oz::sys_cap_delete(s2_db);
        oz::sys_cap_delete(en_dd);
        oz::sys_cap_delete(irq_dd);

        TEST_REPORT("KTEST", "IRQ frozen subchain, S revocation & Deferred Doorbell for S2 != S",
                    sub_ok && revoke_ok && s2_db_fired);
    }

    // 6. Minted Notification Cap with IRQOp::SetBudgetNotif emits exact mint badge
    {
        std::uint32_t irq = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x4F);
        std::uint32_t notif = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t ev_n = oz::sys_notification_create(oz::CAP_RAM);
        static constexpr std::uint64_t MINT_BADGE = (1ULL << 5);
        std::uint32_t minted_notif = oz::sys_notification_create_sender(
            notif, oz::CapRights::for_send_notification(oz::SlotRights::ALL, oz::CommRights::ALL), MINT_BADGE, 0);
        oz::sys_irq_set_budget_notif(irq, minted_notif, 0xDEADBEEFULL);
        ktest_bind_irq_notif(irq, ev_n, 1ULL);

        g_vi_irq_cap = irq;
        g_vi_irq_notif = ev_n;
        g_vi_spin_entered = false;
        g_vi_spin_stop = false;
        std::uint32_t h_tcb = ktest_make_worker(vi_spin_handler, 0x70045B000000ULL);
        std::uint32_t b_h = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(h_tcb, b_h);
        oz::sys_irq_bind_sched_node(irq, b_h);
        oz::sys_irq_configure_budget(irq, 4000, 0);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_h, 50000);

        oz::sys_irq_trigger(irq);
        std::uint64_t ex_badge = 0;
        for (int i = 0; i < 500000; ++i) {
            if (oz::sys_notification_poll(notif, &ex_badge) == 0) {
                break;
            }
            __asm__ volatile("pause");
        }
        bool mint_badge_exact = (g_vi_spin_entered && ex_badge == MINT_BADGE);

        g_vi_spin_stop = true;
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_h, 50000);
        oz::sys_cap_delete(h_tcb);
        oz::sys_cap_delete(b_h);
        oz::sys_cap_delete(minted_notif);
        oz::sys_cap_delete(ev_n);
        oz::sys_cap_delete(notif);
        oz::sys_cap_delete(irq);

        TEST_REPORT("KTEST", "IRQ SetBudgetNotif with Minted Cap emits exact mint badge",
                    mint_badge_exact);
    }
}

REGISTER_TEST_SUITE("fault_irq/irq_virtual_sched", run_irq_virtual_sched_tests);


// Local copy of fault pager worker for FHR tests
static std::uint32_t g_fhr_cdt_fault_ep_srv = 0;
static volatile std::int64_t g_fhr_cdt_fault_recv_res = -1;
static volatile std::uint64_t g_fhr_cdt_fault_recv_badge = 0;
static volatile std::uint64_t g_fhr_cdt_fault_recv_vec = 0;

static void fhr_cdt_fault_pager_worker() {
    oz::SysInvokeResult r = oz::sys_invoke_ipc(
        oz::pack_ipc_ctrl(oz::Syscall::ReplyRecv),
        oz::to_root_cptr(g_fhr_cdt_fault_ep_srv));
    g_fhr_cdt_fault_recv_res = r.code;
    g_fhr_cdt_fault_recv_badge = r.badge;
    g_fhr_cdt_fault_recv_vec = r.rsi;
    while (true) {
        __asm__ volatile("pause" ::: "memory");
    }
}


// =============================================================================
// 31. Fault Handling Redesign Tests (BlockedOnFault, FaultNotif, ResumeFault)
// =============================================================================

static volatile std::uint64_t g_fhr_pf_va = 0x555600001000ULL;
static volatile std::uint64_t g_fhr_seen_vec[4]{};
static volatile std::uint64_t g_fhr_seen_vaddr[4]{};
static volatile int g_fhr_pager_count = 0;
static std::uint32_t g_fhr_pager_ep_s = 0;
static std::uint32_t g_fhr_pager_frame = 0;
static std::uint32_t g_fhr_park_notif = 0;
static volatile std::uint64_t g_fhr_map_va = 0;
static volatile bool g_fhr_step1_done = false;
static volatile bool g_fhr_recovered = false;

static void fhr_pf_only_worker() {
    volatile std::uint64_t* p = reinterpret_cast<volatile std::uint64_t*>(g_fhr_pf_va);
    *p = 0x11223344ULL;
    g_fhr_step1_done = true;
    worker_exit();
}

static void fhr_ud_only_worker() {
    __asm__ volatile("ud2");
    worker_exit();
}

static void fhr_pf_then_ud_worker() {
    volatile std::uint64_t* p = reinterpret_cast<volatile std::uint64_t*>(g_fhr_pf_va);
    *p = 0x55667788ULL;
    g_fhr_step1_done = true;
    __asm__ volatile("ud2");
    worker_exit();
}

static void fhr_recovery_target_entry() {
    g_fhr_recovered = true;
    worker_exit();
}

static void fhr_direct_pager_worker() {
    oz::SysInvokeResult r = oz::sys_invoke_ipc(
        oz::pack_ipc_ctrl(oz::Syscall::Recv),
        oz::to_root_cptr(g_fhr_pager_ep_s));
    while (r.code == 0 && g_fhr_pager_count < 2) {
        int idx = g_fhr_pager_count;
        g_fhr_pager_count = idx + 1;
        g_fhr_seen_vec[idx] = r.rsi;
        g_fhr_seen_vaddr[idx] = r.rdx;
        if (r.rsi == 14) {
            oz::sys_vspace_map_with_pagetables(
                oz::CAP_SELF_VSPACE, oz::CAP_RAM, g_fhr_pager_frame,
                g_fhr_map_va, 0x03, 4096);
            r = oz::sys_invoke_ipc(
                oz::pack_ipc_ctrl(oz::Syscall::ReplyRecv),
                oz::to_root_cptr(g_fhr_pager_ep_s));
        } else {
            break;
        }
    }
    std::uint64_t dummy = 0;
    oz::sys_notification_wait(g_fhr_park_notif, &dummy);
    worker_exit();
}

static void fhr_delayed_pager_worker() {
    // Wait once for delayed #PF
    oz::SysInvokeResult r1 = oz::sys_invoke_ipc(
        oz::pack_ipc_ctrl(oz::Syscall::Recv),
        oz::to_root_cptr(g_fhr_pager_ep_s));
    if (r1.code == 0) {
        g_fhr_seen_vec[0] = r1.rsi;
        g_fhr_seen_vaddr[0] = r1.rdx;
        if (r1.rsi == 14) {
            oz::sys_vspace_map_with_pagetables(
                oz::CAP_SELF_VSPACE, oz::CAP_RAM, g_fhr_pager_frame,
                g_fhr_map_va, 0x03, 4096);
        }
        // Reply only (not ReplyRecv) so worker proceeds to #UD while pager is NOT waiting
        oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Reply), 0);
    }
    // Wait again for delayed #UD
    oz::SysInvokeResult r2 = oz::sys_invoke_ipc(
        oz::pack_ipc_ctrl(oz::Syscall::Recv),
        oz::to_root_cptr(g_fhr_pager_ep_s));
    if (r2.code == 0) {
        g_fhr_seen_vec[1] = r2.rsi;
        g_fhr_seen_vaddr[1] = r2.rdx;
    }
    std::uint64_t dummy = 0;
    oz::sys_notification_wait(g_fhr_park_notif, &dummy);
    worker_exit();
}

static std::uint32_t g_fhr_chain_ep_c = 0;
static std::uint32_t g_fhr_chain_ep_s = 0;
static volatile std::int64_t g_fhr_chain_cli_res = -1;
static volatile std::uint64_t g_fhr_chain_cli_val = 0;
static volatile bool g_fhr_chain_srv_ud = false;

static void fhr_chain_cli_worker() {
    oz::IPCMessage req{}, rep{};
    req.data[0] = 0xAA01ULL;
    g_fhr_chain_cli_res = oz::sys_call_ext(g_fhr_chain_ep_c, &req, &rep, 0, 0);
    g_fhr_chain_cli_val = rep.data[0];
    worker_exit();
}

static void fhr_chain_srv_worker() {
    oz::IPCMessage req{}, rep{};
    if (oz::sys_recv(g_fhr_chain_ep_s, &req) == 0) {
        if (g_fhr_chain_srv_ud) {
            __asm__ volatile("ud2");
        } else {
            volatile std::uint64_t* p = reinterpret_cast<volatile std::uint64_t*>(g_fhr_pf_va);
            *p = 0xCAFE1234ULL;
            rep.data[0] = 0xCAFEBABEULL;
            oz::sys_reply(&rep);
        }
    }
    worker_exit();
}

static std::uint32_t g_fhr_irq_cap = 0;
static std::uint32_t g_fhr_irq_notif = 0;
static volatile int g_fhr_irq_count = 0;
static volatile bool g_fhr_irq_ud_mode = false;
static volatile bool g_fhr_irq_stop = false;

static void fhr_irq_handler_worker() {
    std::uint64_t lo = 0;
    (void)oz::sys_irq_ack(g_fhr_irq_cap);
    int rr = oz::sys_notification_wait(g_fhr_irq_notif, &lo);
    while (rr == 0 && !g_fhr_irq_stop) {
        if (g_fhr_irq_ud_mode) {
            __asm__ volatile("ud2");
        } else {
            volatile std::uint64_t* p = reinterpret_cast<volatile std::uint64_t*>(g_fhr_pf_va);
            *p = 0x99887766ULL;
            g_fhr_irq_count = g_fhr_irq_count + 1;
            if (g_fhr_irq_count >= 2) {
                break;
            }
            (void)oz::sys_irq_ack(g_fhr_irq_cap);
            rr = oz::sys_notification_wait(g_fhr_irq_notif, &lo);
        }
    }
    worker_exit();
}

static void fhr_irq_healthy_worker() {
    std::uint64_t lo = 0;
    (void)oz::sys_irq_ack(g_fhr_irq_cap);
    if (oz::sys_notification_wait(g_fhr_irq_notif, &lo) == 0) {
        g_fhr_irq_count = g_fhr_irq_count + 1;
    }
    worker_exit();
}

static std::uint32_t g_fhr_loan_ep_s = 0;
static std::uint32_t g_fhr_loan_target_tcb = 0;
static volatile int g_fhr_loan_bind_res = -1;

static void fhr_loan_srv_worker() {
    std::uint32_t rslot = oz::g_slot_allocator.allocate_one();
    oz::IPCMessage req{}, rep{};
    int rr = oz::sys_reply_and_recv(g_fhr_loan_ep_s, nullptr, &req, 0, rslot);
    if (rr == 0) {
        g_fhr_loan_bind_res = ktest_bind_tcb_fault_notif(g_fhr_loan_target_tcb, rslot, req.data[0]);
        rep.data[0] = static_cast<std::uint64_t>(static_cast<std::int64_t>(g_fhr_loan_bind_res));
        oz::sys_reply(&rep);
    }
    oz::g_slot_allocator.free(rslot);
    worker_exit();
}

static void run_fault_handling_redesign_tests() {
    oz::sys_debug_print("\n\r--- 31. Fault Handling Redesign Tests ---\n\r");

    // Test 1: Unhandled #PF & #UD -> BlockedOnFault + FaultNotif + ResumeFault re-faults
    {
        bool pf_ok = false, ud_ok = false;
        {
            g_fhr_pf_va = 0x555600001000ULL;
            g_fhr_step1_done = false;
            std::uint32_t t = ktest_make_worker(fhr_pf_only_worker, 0x700A00000000ULL);
            std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t fn = oz::sys_notification_create(oz::CAP_RAM);
            std::uint32_t bn = oz::sys_notification_create(oz::CAP_RAM);
            ktest_bind_tcb_fault_notif(t, fn, 0xA101ULL);
            ktest_bind_sched_node_notif(b, bn, 0xB101ULL);
            oz::sys_tcb_bind_sched_node(t, b);

            SchedResult r1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);
            std::uint64_t bdg = 0;
            bool p1 = (oz::sys_notification_poll(fn, &bdg) == 0 && bdg == 0xA101ULL);
            int cancel1 = oz::sys_tcb_cancel_ipc(t);
            SchedResult r2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);
            bool no_resig = (oz::sys_notification_poll(fn, &bdg) == oz::SYS_ERR_WOULDBLOCK);

            std::uint64_t bnb = 0;
            oz::sys_notification_poll(bn, &bnb); // drain any initial
            int res_ret = oz::sys_tcb_resume_fault(t);
            bool bn_fired = (oz::sys_notification_poll(bn, &bnb) == 0 && bnb == 0xB101ULL);
            SchedResult r3 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);
            bool refaulted = (oz::sys_notification_poll(fn, &bdg) == 0 && bdg == 0xA101ULL);

            pf_ok = (r1.reason == SchedReason::BLOCKED && p1 &&
                     cancel1 == oz::SYS_ERR_INVALID_STATE &&
                     r2.reason == SchedReason::BLOCKED && no_resig &&
                     res_ret == 0 && bn_fired &&
                     r3.reason == SchedReason::BLOCKED && refaulted && !g_fhr_step1_done);

            oz::sys_cap_delete(bn);
            oz::sys_cap_delete(fn);
            oz::sys_cap_delete(b);
            oz::sys_cap_delete(t);
        }
        {
            std::uint32_t t = ktest_make_worker(fhr_ud_only_worker, 0x700A01000000ULL);
            std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t fn = oz::sys_notification_create(oz::CAP_RAM);
            std::uint32_t bn = oz::sys_notification_create(oz::CAP_RAM);
            ktest_bind_tcb_fault_notif(t, fn, 0xA102ULL);
            ktest_bind_sched_node_notif(b, bn, 0xB102ULL);
            oz::sys_tcb_bind_sched_node(t, b);

            SchedResult r1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);
            std::uint64_t bdg = 0;
            bool p1 = (oz::sys_notification_poll(fn, &bdg) == 0 && bdg == 0xA102ULL);
            std::uint64_t bnb = 0;
            oz::sys_notification_poll(bn, &bnb);
            int res_ret = oz::sys_tcb_resume_fault(t);
            bool bn_fired = (oz::sys_notification_poll(bn, &bnb) == 0 && bnb == 0xB102ULL);
            SchedResult r2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);
            bool refaulted = (oz::sys_notification_poll(fn, &bdg) == 0 && bdg == 0xA102ULL);

            ud_ok = (r1.reason == SchedReason::BLOCKED && p1 &&
                     res_ret == 0 && bn_fired &&
                     r2.reason == SchedReason::BLOCKED && refaulted);

            oz::sys_cap_delete(bn);
            oz::sys_cap_delete(fn);
            oz::sys_cap_delete(b);
            oz::sys_cap_delete(t);
        }
        TEST_REPORT("KTEST", "FHR [1/8] Unhandled #PF/#UD -> BlockedOnFault + FaultNotif + ResumeFault re-fault",
                    pf_ok && ud_ok);
    }

    // Test 2: SetFaultEp exception_mask routing, data[0]==vec (direct & delayed), non-#PF data[1]==0, out-of-mask fallback
    {
        bool direct_ok = false, delayed_ok = false, fallback_ok = false;
        g_fhr_park_notif = oz::sys_notification_create(oz::CAP_RAM);
        // (a) Direct handoff with mask (1<<6) | (1<<14)
        {
            std::uint32_t f_c = 0, f_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &f_c, &f_s);
            g_fhr_pager_ep_s = f_s;
            g_fhr_pager_frame = oz::sys_frame_alloc(oz::CAP_RAM, 1);
            g_fhr_pf_va = 0x555600002000ULL;
            g_fhr_map_va = 0x555600002000ULL;
            g_fhr_pager_count = 0;
            g_fhr_seen_vec[0] = 0;
            g_fhr_seen_vec[1] = 0;
            g_fhr_seen_vaddr[0] = 0xDEADULL;
            g_fhr_seen_vaddr[1] = 0xDEADULL;
            g_fhr_step1_done = false;

            std::uint32_t pg_t = ktest_make_worker(fhr_direct_pager_worker, 0x700A02000000ULL);
            std::uint32_t pg_b = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(pg_t, pg_b);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, pg_b, 50000); // Pager waiting in Recv

            std::uint32_t w_t = ktest_make_worker(fhr_pf_then_ud_worker, 0x700A03000000ULL);
            std::uint32_t w_b = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t w_fn = oz::sys_notification_create(oz::CAP_RAM);
            oz::sys_tcb_set_fault_endpoint(w_t, f_c, (1u << 6) | (1u << 14));
            ktest_bind_tcb_fault_notif(w_t, w_fn, 0xA201ULL);
            oz::sys_tcb_bind_sched_node(w_t, w_b);
            SchedResult wr = ktest_switch(oz::CAP_ROOT_SCHED_NODE, w_b, 50000);
            std::uint64_t bdg = 0;
            direct_ok = (wr.reason == SchedReason::BLOCKED &&
                         g_fhr_step1_done &&
                         g_fhr_pager_count == 2 &&
                         g_fhr_seen_vec[0] == 14 && g_fhr_seen_vaddr[0] == 0x555600002000ULL &&
                         g_fhr_seen_vec[1] == 6  && g_fhr_seen_vaddr[1] == 0 &&
                         oz::sys_notification_poll(w_fn, &bdg) == oz::SYS_ERR_WOULDBLOCK);

            oz::sys_cap_delete(w_fn);
            oz::sys_cap_delete(w_b);
            oz::sys_cap_delete(w_t);
            oz::sys_cap_delete(pg_b);
            oz::sys_cap_delete(pg_t);
            oz::sys_vspace_unmap(oz::CAP_SELF_VSPACE, 0x555600002000ULL);
            oz::sys_cap_delete(g_fhr_pager_frame);
            oz::sys_cap_delete(f_c);
            oz::sys_cap_delete(f_s);
        }
        // (b) Delayed recv with mask (1<<6) | (1<<14)
        {
            std::uint32_t f_c = 0, f_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &f_c, &f_s);
            g_fhr_pager_ep_s = f_s;
            g_fhr_pager_frame = oz::sys_frame_alloc(oz::CAP_RAM, 1);
            g_fhr_pf_va = 0x555600003000ULL;
            g_fhr_map_va = 0x555600003000ULL;
            g_fhr_seen_vec[0] = 0;
            g_fhr_seen_vec[1] = 0;
            g_fhr_seen_vaddr[0] = 0xDEADULL;
            g_fhr_seen_vaddr[1] = 0xDEADULL;
            g_fhr_step1_done = false;

            std::uint32_t w_t = ktest_make_worker(fhr_pf_then_ud_worker, 0x700A04000000ULL);
            std::uint32_t w_b = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t pg_t = ktest_make_worker(fhr_delayed_pager_worker, 0x700A05000000ULL);
            std::uint32_t pg_b = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_set_fault_endpoint(w_t, f_c, (1u << 6) | (1u << 14));
            oz::sys_tcb_bind_sched_node(w_t, w_b);
            oz::sys_tcb_bind_sched_node(pg_t, pg_b);

            SchedResult r_w1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, w_b, 50000); // #PF blocks in send_waiter
            SchedResult r_p1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, pg_b, 50000); // Pager Recv (#PF) -> moves to w_b
            SchedResult r_w2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, w_b, 50000); // Pager Reply -> worker hits #UD & blocks in send_waiter
            SchedResult r_p2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, pg_b, 50000); // Pager delayed Recv (#UD) -> moves to w_b
            SchedResult r_w3 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, w_b, 50000); // Pager records #UD payload & parks

            delayed_ok = (r_w1.reason == SchedReason::BLOCKED &&
                          r_p1.reason == SchedReason::BLOCKED &&
                          r_w2.reason == SchedReason::BLOCKED &&
                          r_p2.reason == SchedReason::BLOCKED &&
                          r_w3.reason == SchedReason::BLOCKED &&
                          g_fhr_step1_done &&
                          g_fhr_seen_vec[0] == 14 && g_fhr_seen_vaddr[0] == 0x555600003000ULL &&
                          g_fhr_seen_vec[1] == 6  && g_fhr_seen_vaddr[1] == 0);

            oz::sys_cap_delete(w_b);
            oz::sys_cap_delete(w_t);
            oz::sys_cap_delete(pg_b);
            oz::sys_cap_delete(pg_t);
            oz::sys_vspace_unmap(oz::CAP_SELF_VSPACE, 0x555600003000ULL);
            oz::sys_cap_delete(g_fhr_pager_frame);
            oz::sys_cap_delete(f_c);
            oz::sys_cap_delete(f_s);
        }
        // (c) Out-of-mask fallback (#UD with default mask=0 or explicit 1<<14)
        {
            std::uint32_t f_c = 0, f_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &f_c, &f_s);
            std::uint32_t t = ktest_make_worker(fhr_ud_only_worker, 0x700A06000000ULL);
            std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t fn = oz::sys_notification_create(oz::CAP_RAM);
            oz::sys_tcb_set_fault_endpoint(t, f_c, 0); // default #PF only
            ktest_bind_tcb_fault_notif(t, fn, 0xA203ULL);
            oz::sys_tcb_bind_sched_node(t, b);

            SchedResult r = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);
            std::uint64_t bdg = 0;
            oz::IPCMessage rx{};
            fallback_ok = (r.reason == SchedReason::BLOCKED &&
                           oz::sys_notification_poll(fn, &bdg) == 0 && bdg == 0xA203ULL &&
                           oz::sys_recv(f_s, &rx, oz::IPC_FLAG_NONBLOCK) == oz::SYS_ERR_WOULDBLOCK);

            oz::sys_cap_delete(fn);
            oz::sys_cap_delete(b);
            oz::sys_cap_delete(t);
            oz::sys_cap_delete(f_c);
            oz::sys_cap_delete(f_s);
        }
        oz::sys_cap_delete(g_fhr_park_notif);
        g_fhr_park_notif = 0;
        TEST_REPORT("KTEST", "FHR [2/8] SetFaultEp mask routing, data[0]==vec & out-of-mask fallback",
                    direct_ok && delayed_ok && fallback_ok);
    }

    // Test 3: Argument & rights validation for SetFaultEp, SetFaultNotif, ResumeFault
    {
        std::uint32_t t = oz::sys_tcb_create(oz::CAP_RAM);
        std::uint32_t ep_c = 0, ep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
        std::uint32_t n = oz::sys_notification_create(oz::CAP_RAM);

        // SetFaultEp upper 32-bit non-zero & excluded vectors (2, 8, 18)
        auto res_hi = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY),
            oz::to_root_cptr(t), static_cast<std::uint64_t>(oz::TCBOp::SetFaultEp),
            0x100000000ULL, 0, 0, 0, oz::to_root_cptr(ep_c), 0);
        int res_nmi = oz::sys_tcb_set_fault_endpoint(t, ep_c, (1u << 2));
        int res_df  = oz::sys_tcb_set_fault_endpoint(t, ep_c, (1u << 8));
        int res_mc  = oz::sys_tcb_set_fault_endpoint(t, ep_c, (1u << 18));
        // Unbind with dirty rdx succeeds
        auto res_unbind_dirty = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::NONE),
            oz::to_root_cptr(t), static_cast<std::uint64_t>(oz::TCBOp::SetFaultEp),
            0x123456789ULL, 0, 0, 0, 0, 0);

        std::uint32_t t_nocfg = oz::sys_cap_mint(
            t, oz::CapRights::for_tcb(oz::SlotRights::ALL, oz::CommRights::ALL, oz::ObjectRights::Tcb::SET_CONTEXT).raw());
        std::uint32_t t_noset = oz::sys_cap_mint(
            t, oz::CapRights::for_tcb(oz::SlotRights::ALL, oz::CommRights::ALL, oz::ObjectRights::Tcb::CONFIGURE).raw());
        std::uint32_t n_mint_badge = oz::sys_notification_create_sender(
            n, oz::CapRights::for_send_notification(oz::SlotRights::ALL, oz::CommRights::ALL), 0xBEEFULL, 0);

        int fep_perm = oz::sys_tcb_set_fault_endpoint(t_nocfg, ep_c, (1u << 14));
        std::uint32_t n_send = oz::sys_notification_create_sender(n);
        int fn_zero  = oz::sys_tcb_set_fault_notification(t, n_send, 0);
        int fn_type  = oz::sys_tcb_set_fault_notification(t, ep_c, 0x11);
        int fn_nperm = oz::sys_tcb_set_fault_notification(t, n, 0x11); // RecvNotification rejected
        int fn_tperm = oz::sys_tcb_set_fault_notification(t_nocfg, n_send, 0x11);
        int fn_mint0 = oz::sys_tcb_set_fault_notification(t, n_mint_badge, 0); // uses pre-masked 0xBEEF

        // ResumeFault checks
        int rf_perm   = oz::sys_tcb_resume_fault(t_noset);
        int rf_self   = oz::sys_tcb_resume_fault(oz::CAP_SELF_TCB);
        auto rf_capm  = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY),
            oz::to_root_cptr(t), static_cast<std::uint64_t>(oz::TCBOp::ResumeFault),
            0, 0, 0, 0, oz::to_root_cptr(n), 0);

        // Runnable & BlockedOnCall rejection + minted badge override check
        std::uint32_t tw = ktest_make_worker(fhr_ud_only_worker, 0x700A07000000ULL);
        int rf_runnable = oz::sys_tcb_resume_fault(tw);
        oz::sys_tcb_set_fault_notification(tw, n_mint_badge, 0x1111ULL);
        std::uint32_t wb = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(tw, wb);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb, 50000);
        std::uint64_t got_badge = 0;
        bool mint_override_ok = (oz::sys_notification_poll(n, &got_badge) == 0 && got_badge == 0xBEEFULL);

        oz::sys_cap_delete(wb);
        oz::sys_cap_delete(tw);
        oz::sys_cap_delete(n_mint_badge);
        oz::sys_cap_delete(n_send);
        oz::sys_cap_delete(t_noset);
        oz::sys_cap_delete(t_nocfg);
        oz::sys_cap_delete(n);
        oz::sys_cap_delete(ep_c);
        oz::sys_cap_delete(ep_s);
        oz::sys_cap_delete(t);

        bool val_ok = (static_cast<std::int64_t>(res_hi.rsi) == oz::SYS_ERR_INVALID &&
                       res_nmi == oz::SYS_ERR_INVALID &&
                       res_df == oz::SYS_ERR_INVALID &&
                       res_mc == oz::SYS_ERR_INVALID &&
                       res_unbind_dirty.code == 0 && static_cast<std::int64_t>(res_unbind_dirty.rsi) == 0 &&
                       fep_perm == oz::SYS_ERR_PERM &&
                       fn_zero == oz::SYS_ERR_INVALID &&
                       fn_type == oz::SYS_ERR_INVALID_TYPE &&
                       fn_nperm == oz::SYS_ERR_INVALID_TYPE &&
                       fn_tperm == oz::SYS_ERR_PERM &&
                       fn_mint0 == 0 &&
                       rf_perm == oz::SYS_ERR_PERM &&
                       rf_self == oz::SYS_ERR_BUSY &&
                       rf_capm.code == oz::SYS_ERR_INVALID &&
                       rf_runnable == oz::SYS_ERR_INVALID_STATE &&
                       mint_override_ok);
        TEST_REPORT("KTEST", "FHR [3/8] SetFaultEp/SetFaultNotif/ResumeFault validation & rights", val_ok);
    }

    // Test 4: Late-attach SetFaultNotif level notification & SetFaultNotif CDT binding
    {
        bool late_ok = false, cdt_ok = false;
        // (a) Late-attach level notification
        {
            std::uint32_t t = ktest_make_worker(fhr_ud_only_worker, 0x700A08000000ULL);
            std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(t, b);
            SchedResult r = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);
            std::uint32_t fn = oz::sys_notification_create(oz::CAP_RAM);
            int bind_res = ktest_bind_tcb_fault_notif(t, fn, 0x4444ULL);
            std::uint64_t bdg = 0;
            late_ok = (r.reason == SchedReason::BLOCKED && bind_res == 0 &&
                       oz::sys_notification_poll(fn, &bdg) == 0 && bdg == 0x4444ULL);
            oz::sys_cap_delete(fn);
            oz::sys_cap_delete(b);
            oz::sys_cap_delete(t);
        }
        // (b) SetFaultNotif CDT binding (CopyRevoke, Revoke, Delete reparent)
        {
            std::uint32_t fn = oz::sys_notification_create(oz::CAP_RAM);
            std::uint32_t l_ep_c = 0, l_ep_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &l_ep_c, &l_ep_s);
            g_fhr_loan_ep_s = l_ep_s;
            g_fhr_loan_bind_res = -1;

            std::uint32_t t1 = ktest_make_worker(fhr_ud_only_worker, 0x700A09000000ULL);
            std::uint32_t b1 = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(t1, b1);
            g_fhr_loan_target_tcb = t1;

            std::uint32_t ls_t = ktest_make_worker(fhr_loan_srv_worker, 0x700A0A000000ULL);
            std::uint32_t ls_b = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(ls_t, ls_b);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, ls_b, 50000);

            oz::SysInvokeResult lcall_res = oz::sys_invoke_ipc(
                oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY_REVOKE),
                oz::to_root_cptr(l_ep_c),
                0x4501ULL, 0x4501ULL, 0, 0, 0,
                oz::to_root_cptr(fn), 0);
            int lcall = static_cast<int>(lcall_res.code);
            // After Reply, CopyRevoke revoked rslot -> fault_notif_cslot cleared
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, b1, 50000);
            std::uint64_t bdg = 0;
            bool cr_ok = (lcall == 0 && g_fhr_loan_bind_res == 0 &&
                          oz::sys_notification_poll(fn, &bdg) == oz::SYS_ERR_WOULDBLOCK);

            // Revoke on minted fn child unbinds immediately
            std::uint32_t fn_child = oz::sys_notification_create_sender(
                fn, oz::CapRights::for_send_notification(oz::SlotRights::ALL, oz::CommRights::ALL), 0x4502ULL, 0);
            oz::sys_tcb_set_fault_notification(t1, fn_child, 0x4502ULL);
            oz::sys_notification_poll(fn, &bdg); // drain level signal from t1 already BlockedOnFault
            oz::sys_cap_revoke(fn);
            oz::sys_tcb_resume_fault(t1);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, b1, 50000);
            bool rev_ok = (oz::sys_notification_poll(fn, &bdg) == oz::SYS_ERR_WOULDBLOCK);

            // Delete reparent preserves delivery to fn
            std::uint32_t fn_tmp = oz::sys_notification_create_sender(
                fn, oz::CapRights::for_send_notification(oz::SlotRights::ALL, oz::CommRights::ALL), 0x4503ULL, 0);
            oz::sys_tcb_set_fault_notification(t1, fn_tmp, 0x4503ULL);
            oz::sys_notification_poll(fn, &bdg); // drain level signal
            oz::sys_cap_delete(fn_tmp);
            oz::sys_tcb_resume_fault(t1);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, b1, 50000);
            bool del_ok = (oz::sys_notification_poll(fn, &bdg) == 0 && bdg == 0x4503ULL);

            cdt_ok = (cr_ok && rev_ok && del_ok);

            oz::sys_cap_delete(fn_child);
            oz::sys_cap_delete(ls_b);
            oz::sys_cap_delete(ls_t);
            oz::sys_cap_delete(l_ep_c);
            oz::sys_cap_delete(l_ep_s);
            oz::sys_cap_delete(b1);
            oz::sys_cap_delete(t1);
            oz::sys_cap_delete(fn);
        }
        TEST_REPORT("KTEST", "FHR [4/8] Late-attach SetFaultNotif level signal & CDT binding",
                    late_ok && cdt_ok);
    }

    // Test 5: BlockedOnFault recovery via VSpace fix + ResumeFault, and SetVSpace + SetContext
    {
        bool resume_ok = false, setctx_ok = false;
        // (a) VSpace map + ResumeFault
        {
            g_fhr_pf_va = 0x555600004000ULL;
            g_fhr_step1_done = false;
            std::uint32_t fr = oz::sys_frame_alloc(oz::CAP_RAM, 1);
            std::uint32_t t = ktest_make_worker(fhr_pf_only_worker, 0x700A0B000000ULL);
            std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t fn = oz::sys_notification_create(oz::CAP_RAM);
            std::uint32_t bn = oz::sys_notification_create(oz::CAP_RAM);
            ktest_bind_tcb_fault_notif(t, fn, 0xA501ULL);
            oz::sys_tcb_bind_sched_node(t, b);

            SchedResult r1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);
            std::uint64_t bdg = 0;
            bool faulted = (r1.reason == SchedReason::BLOCKED &&
                            oz::sys_notification_poll(fn, &bdg) == 0 && bdg == 0xA501ULL);

            oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, fr, 0x555600004000ULL, 0x03, 4096);
            ktest_bind_sched_node_notif(b, bn, 0xB501ULL);
            int rf = oz::sys_tcb_resume_fault(t);
            std::uint64_t bnb = 0;
            bool bn_ok = (oz::sys_notification_poll(bn, &bnb) == 0 && bnb == 0xB501ULL);
            SchedResult r2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);
            resume_ok = (faulted && rf == 0 && bn_ok &&
                         r2.reason == SchedReason::ORPHANED && g_fhr_step1_done);

            oz::sys_vspace_unmap(oz::CAP_SELF_VSPACE, 0x555600004000ULL);
            oz::sys_cap_delete(fr);
            oz::sys_cap_delete(bn);
            oz::sys_cap_delete(fn);
            oz::sys_cap_delete(b);
            oz::sys_cap_delete(t);
        }
        // (b) SetVSpace & SetContext keep BlockedOnFault, then ResumeFault resumes & signals bound_notif
        {
            g_fhr_recovered = false;
            std::uint32_t t = ktest_make_worker(fhr_ud_only_worker, 0x700A0C000000ULL);
            std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t fn = oz::sys_notification_create(oz::CAP_RAM);
            std::uint32_t bn = oz::sys_notification_create(oz::CAP_RAM);
            ktest_bind_tcb_fault_notif(t, fn, 0xA502ULL);
            oz::sys_tcb_bind_sched_node(t, b);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);

            ktest_bind_sched_node_notif(b, bn, 0xB502ULL);
            int svs = oz::sys_tcb_set_vspace(t, oz::CAP_SELF_VSPACE);
            std::uint64_t bnb = 0;
            bool vs_unready = (oz::sys_notification_poll(bn, &bnb) == oz::SYS_ERR_WOULDBLOCK);
            SchedResult r_vs_still = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);
            int sctx = oz::sys_tcb_set_context(
                t, reinterpret_cast<std::uint64_t>(fhr_recovery_target_entry), 0x700A0C000000ULL + 16384);
            bool ctx_unready = (oz::sys_notification_poll(bn, &bnb) == oz::SYS_ERR_WOULDBLOCK);
            SchedResult r_ctx_still = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);
            int rf_b = oz::sys_tcb_resume_fault(t);
            bool rf_notified = (oz::sys_notification_poll(bn, &bnb) == 0 && bnb == 0xB502ULL);
            SchedResult r_fin = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);
            setctx_ok = (svs == 0 && vs_unready &&
                         r_vs_still.reason == SchedReason::BLOCKED &&
                         sctx == 0 && ctx_unready &&
                         r_ctx_still.reason == SchedReason::BLOCKED &&
                         rf_b == 0 && rf_notified &&
                         r_fin.reason == SchedReason::ORPHANED && g_fhr_recovered);

            oz::sys_cap_delete(bn);
            oz::sys_cap_delete(fn);
            oz::sys_cap_delete(b);
            oz::sys_cap_delete(t);
        }
        TEST_REPORT("KTEST", "FHR [5/8] BlockedOnFault recovery via ResumeFault & SetVSpace+SetContext",
                    resume_ok && setctx_ok);
    }

    // Test 6: Call chain A -> S C1 recovery & TCB destruction CANCELLED unwind
    {
        bool c1_recover_ok = false, c1_kill_ok = false;
        // (a) C1 recovery
        {
            std::uint32_t ep_c = 0, ep_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
            g_fhr_chain_ep_c = ep_c;
            g_fhr_chain_ep_s = ep_s;
            g_fhr_chain_srv_ud = false;
            g_fhr_chain_cli_res = -1;
            g_fhr_chain_cli_val = 0;
            g_fhr_pf_va = 0x555600005000ULL;
            std::uint32_t fr = oz::sys_frame_alloc(oz::CAP_RAM, 1);

            std::uint32_t s_t = ktest_make_worker(fhr_chain_srv_worker, 0x700A0D000000ULL);
            std::uint32_t s_b = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t s_fn = oz::sys_notification_create(oz::CAP_RAM);
            ktest_bind_tcb_fault_notif(s_t, s_fn, 0xA601ULL);
            oz::sys_tcb_bind_sched_node(s_t, s_b);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, s_b, 50000);

            std::uint32_t a_t = ktest_make_worker(fhr_chain_cli_worker, 0x700A0E000000ULL);
            std::uint32_t a_b = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t a_bn = oz::sys_notification_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(a_t, a_b);

            SchedResult r1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, a_b, 50000);
            std::uint64_t bdg = 0;
            bool faulted = (r1.reason == SchedReason::BLOCKED &&
                            oz::sys_notification_poll(s_fn, &bdg) == 0 && bdg == 0xA601ULL);

            oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, fr, 0x555600005000ULL, 0x03, 4096);
            ktest_bind_sched_node_notif(a_b, a_bn, 0xB601ULL);
            int rf = oz::sys_tcb_resume_fault(s_t);
            std::uint64_t abnb = 0;
            bool ab_ok = (oz::sys_notification_poll(a_bn, &abnb) == 0 && abnb == 0xB601ULL);
            SchedResult r2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, a_b, 50000);
            c1_recover_ok = (faulted && rf == 0 && ab_ok &&
                             r2.reason == SchedReason::ORPHANED &&
                             g_fhr_chain_cli_res == 0 && g_fhr_chain_cli_val == 0xCAFEBABEULL);

            oz::sys_vspace_unmap(oz::CAP_SELF_VSPACE, 0x555600005000ULL);
            oz::sys_cap_delete(fr);
            oz::sys_cap_delete(a_bn);
            oz::sys_cap_delete(a_b);
            oz::sys_cap_delete(a_t);
            oz::sys_cap_delete(s_fn);
            oz::sys_cap_delete(s_b);
            oz::sys_cap_delete(s_t);
            oz::sys_cap_delete(ep_c);
            oz::sys_cap_delete(ep_s);
        }
        // (b) Unrecoverable S TCB delete -> A receives SYS_ERR_CANCELLED
        {
            std::uint32_t ep_c = 0, ep_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
            g_fhr_chain_ep_c = ep_c;
            g_fhr_chain_ep_s = ep_s;
            g_fhr_chain_srv_ud = true;
            g_fhr_chain_cli_res = 0;

            std::uint32_t s_t = ktest_make_worker(fhr_chain_srv_worker, 0x700A0F000000ULL);
            std::uint32_t s_b = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t s_fn = oz::sys_notification_create(oz::CAP_RAM);
            ktest_bind_tcb_fault_notif(s_t, s_fn, 0xA602ULL);
            oz::sys_tcb_bind_sched_node(s_t, s_b);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, s_b, 50000);

            std::uint32_t a_t = ktest_make_worker(fhr_chain_cli_worker, 0x700A10000000ULL);
            std::uint32_t a_b = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t a_bn = oz::sys_notification_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(a_t, a_b);

            SchedResult r1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, a_b, 50000);
            std::uint64_t bdg = 0;
            bool faulted = (r1.reason == SchedReason::BLOCKED &&
                            oz::sys_notification_poll(s_fn, &bdg) == 0 && bdg == 0xA602ULL);

            ktest_bind_sched_node_notif(a_b, a_bn, 0xB602ULL);
            oz::sys_cap_revoke(s_t);
            oz::sys_cap_delete(s_t); // destroy S while BlockedOnFault in A -> S
            std::uint64_t abnb = 0;
            bool ab_ok = (oz::sys_notification_poll(a_bn, &abnb) == 0 && abnb == 0xB602ULL);
            SchedResult r2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, a_b, 50000);
            c1_kill_ok = (faulted && ab_ok &&
                          r2.reason == SchedReason::ORPHANED &&
                          g_fhr_chain_cli_res == oz::SYS_ERR_CANCELLED);

            oz::sys_cap_delete(a_bn);
            oz::sys_cap_delete(a_b);
            oz::sys_cap_delete(a_t);
            oz::sys_cap_delete(s_fn);
            oz::sys_cap_delete(s_b);
            oz::sys_cap_delete(ep_c);
            oz::sys_cap_delete(ep_s);
        }
        TEST_REPORT("KTEST", "FHR [6/8] Call chain A -> S C1 ResumeFault recovery & TCB-delete CANCELLED",
                    c1_recover_ok && c1_kill_ok);
    }

    // Test 7: Direct IRQ handler demotion + ResumeFault/Ack recovery + TCB delete restart
    {
        bool irq_recover_ok = false, irq_restart_ok = false;
        // (a) Direct IRQ handler #PF demotion, ResumeFault -> Ack -> second IRQ delivery
        {
            std::uint32_t irq = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x60);
            std::uint32_t ev_n = oz::sys_notification_create(oz::CAP_RAM);
            g_fhr_irq_cap = irq;
            g_fhr_irq_notif = ev_n;
            g_fhr_pf_va = 0x555600006000ULL;
            g_fhr_irq_count = 0;
            g_fhr_irq_ud_mode = false;
            g_fhr_irq_stop = false;
            std::uint32_t fr = oz::sys_frame_alloc(oz::CAP_RAM, 1);

            std::uint32_t h_t = ktest_make_worker(fhr_irq_handler_worker, 0x700A11000000ULL);
            std::uint32_t h_b = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t h_fn = oz::sys_notification_create(oz::CAP_RAM);
            std::uint32_t h_bn = oz::sys_notification_create(oz::CAP_RAM);
            ktest_bind_tcb_fault_notif(h_t, h_fn, 0xA701ULL);
            oz::sys_tcb_bind_sched_node(h_t, h_b);
            ktest_bind_irq_notif(irq, ev_n, 1ULL);
            oz::sys_irq_bind_sched_node(irq, h_b);
            oz::sys_irq_configure_budget(irq, 50000, 0);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, h_b, 50000);

            oz::sys_irq_trigger(irq);
            std::uint64_t bdg = 0;
            bool faulted = (oz::sys_notification_poll(h_fn, &bdg) == 0 && bdg == 0xA701ULL);
            oz::sys_irq_trigger(irq); // masked while BlockedOnFault
            bool stayed_masked = (oz::sys_notification_poll(h_fn, &bdg) == oz::SYS_ERR_WOULDBLOCK);

            oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, fr, 0x555600006000ULL, 0x03, 4096);
            ktest_bind_sched_node_notif(h_b, h_bn, 0xB701ULL);
            int rf = oz::sys_tcb_resume_fault(h_t);
            std::uint64_t hbnb = 0;
            bool bn_ok = (oz::sys_notification_poll(h_bn, &hbnb) == 0 && hbnb == 0xB701ULL);
            SchedResult r_res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, h_b, 50000); // completes 1st IRQ, Ack & Wait
            bool first_done = (r_res.reason == SchedReason::BLOCKED && g_fhr_irq_count == 1);

            oz::sys_irq_trigger(irq); // 2nd IRQ now unmasked and delivered!
            irq_recover_ok = (faulted && stayed_masked && rf == 0 &&
                              bn_ok && first_done && g_fhr_irq_count == 2);

            oz::sys_irq_configure_budget(irq, 0, 0);
            oz::sys_vspace_unmap(oz::CAP_SELF_VSPACE, 0x555600006000ULL);
            oz::sys_cap_delete(fr);
            oz::sys_cap_delete(h_bn);
            oz::sys_cap_delete(h_fn);
            oz::sys_cap_delete(h_b);
            oz::sys_cap_delete(h_t);
            oz::sys_cap_delete(ev_n);
            oz::sys_cap_delete(irq);
        }
        // (b) Direct IRQ handler #UD TCB delete & ConfigureBudget/Ack restart
        {
            std::uint32_t irq = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x61);
            std::uint32_t ev_n = oz::sys_notification_create(oz::CAP_RAM);
            g_fhr_irq_cap = irq;
            g_fhr_irq_notif = ev_n;
            g_fhr_irq_count = 0;
            g_fhr_irq_ud_mode = true;

            std::uint32_t h_t = ktest_make_worker(fhr_irq_handler_worker, 0x700A12000000ULL);
            std::uint32_t h_b = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t h_fn = oz::sys_notification_create(oz::CAP_RAM);
            ktest_bind_tcb_fault_notif(h_t, h_fn, 0xA702ULL);
            oz::sys_tcb_bind_sched_node(h_t, h_b);
            ktest_bind_irq_notif(irq, ev_n, 1ULL);
            oz::sys_irq_bind_sched_node(irq, h_b);
            oz::sys_irq_configure_budget(irq, 50000, 0);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, h_b, 50000);

            oz::sys_irq_trigger(irq);
            std::uint64_t bdg = 0;
            bool faulted = (oz::sys_notification_poll(h_fn, &bdg) == 0 && bdg == 0xA702ULL);

            oz::sys_cap_delete(h_t);
            oz::sys_cap_delete(h_b);
            oz::sys_cap_delete(h_fn);

            int stop_res = oz::sys_irq_configure_budget(irq, 0, 0);
            int re_res = oz::sys_irq_configure_budget(irq, 50000, 0);
            std::uint32_t h2_t = ktest_make_worker(fhr_irq_healthy_worker, 0x700A13000000ULL);
            std::uint32_t h2_b = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(h2_t, h2_b);
            oz::sys_irq_bind_sched_node(irq, h2_b);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, h2_b, 50000);

            oz::sys_irq_trigger(irq);
            irq_restart_ok = (faulted && stop_res == 0 && re_res == 0 &&
                              g_fhr_irq_count == 1);

            oz::sys_irq_configure_budget(irq, 0, 0);
            oz::sys_cap_delete(h2_b);
            oz::sys_cap_delete(h2_t);
            oz::sys_cap_delete(ev_n);
            oz::sys_cap_delete(irq);
        }
        TEST_REPORT("KTEST", "FHR [7/8] IRQ handler fault demotion, ResumeFault+Ack & restart",
                    irq_recover_ok && irq_restart_ok);
    }

    // Test 8: Fault IPC interruption immediate fallback (CancelIPC, Revoke while waiting/Runnable, EP destroy, Pager death)
    {
        bool cancel_ok = false, revoke_wait_ok = false, revoke_run_ok = false, ep_del_ok = false, pager_del_ok = false;
        // (a) CancelIPC while waiting in send_waiter
        {
            std::uint32_t f_c = 0, f_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &f_c, &f_s);
            g_fhr_pf_va = 0x555600007000ULL;
            std::uint32_t t = ktest_make_worker(fhr_pf_only_worker, 0x700A14000000ULL);
            std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t fn = oz::sys_notification_create(oz::CAP_RAM);
            oz::sys_tcb_set_fault_endpoint(t, f_c, (1u << 14));
            ktest_bind_tcb_fault_notif(t, fn, 0xA801ULL);
            oz::sys_tcb_bind_sched_node(t, b);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);
            std::uint64_t bdg = 0;
            bool pre = (oz::sys_notification_poll(fn, &bdg) == oz::SYS_ERR_WOULDBLOCK);
            int c_res = oz::sys_tcb_cancel_ipc(t);
            cancel_ok = (pre && c_res == 0 && oz::sys_notification_poll(fn, &bdg) == 0 && bdg == 0xA801ULL);
            oz::sys_cap_delete(fn); oz::sys_cap_delete(b); oz::sys_cap_delete(t);
            oz::sys_cap_delete(f_c); oz::sys_cap_delete(f_s);
        }
        // (b1) Revoke fault_ep while waiting in send_waiter
        {
            std::uint32_t f_c = 0, f_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &f_c, &f_s);
            std::uint32_t f_mint = oz::sys_cap_mint(f_c, oz::CapRights::ALL.raw(), 0x11);
            g_fhr_pf_va = 0x555600007000ULL;
            std::uint32_t t = ktest_make_worker(fhr_pf_only_worker, 0x700A15000000ULL);
            std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t fn = oz::sys_notification_create(oz::CAP_RAM);
            oz::sys_tcb_set_fault_endpoint(t, f_mint, (1u << 14));
            ktest_bind_tcb_fault_notif(t, fn, 0xA802ULL);
            oz::sys_tcb_bind_sched_node(t, b);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);
            std::uint64_t bdg = 0;
            bool pre = (oz::sys_notification_poll(fn, &bdg) == oz::SYS_ERR_WOULDBLOCK);
            oz::sys_cap_revoke(f_c);
            revoke_wait_ok = (pre && oz::sys_notification_poll(fn, &bdg) == 0 && bdg == 0xA802ULL);
            oz::sys_cap_delete(f_mint);
            oz::sys_cap_delete(fn); oz::sys_cap_delete(b); oz::sys_cap_delete(t);
            oz::sys_cap_delete(f_c); oz::sys_cap_delete(f_s);
        }
        // (b2) Revoke fault_ep while Runnable clears fault_ep_mask
        {
            std::uint32_t f_c = 0, f_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &f_c, &f_s);
            std::uint32_t f_mint = oz::sys_cap_mint(f_c, oz::CapRights::ALL.raw(), 0x22);
            g_fhr_pf_va = 0x555600007000ULL;
            std::uint32_t t = ktest_make_worker(fhr_pf_only_worker, 0x700A16000000ULL);
            std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t fn = oz::sys_notification_create(oz::CAP_RAM);
            oz::sys_tcb_set_fault_endpoint(t, f_mint, (1u << 14));
            ktest_bind_tcb_fault_notif(t, fn, 0xA803ULL);
            oz::sys_cap_revoke(f_c); // while Runnable
            oz::sys_tcb_bind_sched_node(t, b);
            SchedResult r = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);
            std::uint64_t bdg = 0;
            revoke_run_ok = (r.reason == SchedReason::BLOCKED &&
                             oz::sys_notification_poll(fn, &bdg) == 0 && bdg == 0xA803ULL);
            oz::sys_cap_delete(f_mint);
            oz::sys_cap_delete(fn); oz::sys_cap_delete(b); oz::sys_cap_delete(t);
            oz::sys_cap_delete(f_c); oz::sys_cap_delete(f_s);
        }
        // (c) Endpoint destruction while waiting in send_waiter
        {
            std::uint32_t f_c = 0, f_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &f_c, &f_s);
            g_fhr_pf_va = 0x555600007000ULL;
            std::uint32_t t = ktest_make_worker(fhr_pf_only_worker, 0x700A17000000ULL);
            std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t fn = oz::sys_notification_create(oz::CAP_RAM);
            oz::sys_tcb_set_fault_endpoint(t, f_c, (1u << 14));
            ktest_bind_tcb_fault_notif(t, fn, 0xA804ULL);
            oz::sys_tcb_bind_sched_node(t, b);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);
            oz::sys_cap_revoke(f_s);
            oz::sys_cap_delete(f_s);
            oz::g_slot_allocator.free(f_c);
            std::uint64_t bdg = 0;
            ep_del_ok = (oz::sys_notification_poll(fn, &bdg) == 0 && bdg == 0xA804ULL);
            oz::sys_cap_delete(fn); oz::sys_cap_delete(b); oz::sys_cap_delete(t);
        }
        // (d) Pager TCB destruction during Fault IPC handoff (pager blocks after receiving #PF, then deleted)
        {
            std::uint32_t f_c = 0, f_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &f_c, &f_s);
            g_fhr_cdt_fault_ep_srv = f_s;
            g_fhr_pf_va = 0x555600007000ULL;

            std::uint32_t pg_t = ktest_make_worker(fhr_cdt_fault_pager_worker, 0x700A18000000ULL);
            std::uint32_t pg_b = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(pg_t, pg_b);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, pg_b, 50000); // Pager waiting in ReplyRecv on f_s

            std::uint32_t t = ktest_make_worker(fhr_pf_only_worker, 0x700A19000000ULL);
            std::uint32_t b = oz::sys_sched_node_create(oz::CAP_RAM);
            std::uint32_t fn = oz::sys_notification_create(oz::CAP_RAM);
            oz::sys_tcb_set_fault_endpoint(t, f_c, (1u << 14));
            ktest_bind_tcb_fault_notif(t, fn, 0xA805ULL);
            oz::sys_tcb_bind_sched_node(t, b);

            SchedResult r1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b, 2000); // Pager spins holding t's Fault IPC -> TIMEOUT
            std::uint64_t bdg = 0;
            bool pre = (r1.reason == SchedReason::TIMEOUT &&
                        oz::sys_notification_poll(fn, &bdg) == oz::SYS_ERR_WOULDBLOCK);
            oz::sys_cap_revoke(pg_t);
            oz::sys_cap_delete(pg_t); // destroy Pager while t's call chain is frozen under b!
            SchedResult r2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b, 50000);
            pager_del_ok = (pre && r2.reason == SchedReason::BLOCKED &&
                            oz::sys_notification_poll(fn, &bdg) == 0 && bdg == 0xA805ULL);

            oz::sys_cap_delete(fn); oz::sys_cap_delete(b); oz::sys_cap_delete(t);
            oz::sys_cap_delete(pg_b);
            oz::sys_cap_delete(f_c); oz::sys_cap_delete(f_s);
        }
        TEST_REPORT("KTEST", "FHR [8/8] Fault IPC interruption fallback (Cancel/Revoke/EP/PagerDelete)",
                    cancel_ok && revoke_wait_ok && revoke_run_ok && ep_del_ok && pager_del_ok);
    }
}

REGISTER_TEST_SUITE("fault_irq/fault_handling_redesign", run_fault_handling_redesign_tests);


// =============================================================================
// 33. IRQ SchedNode Domain Unification Tests
// =============================================================================
static std::uint32_t g_idu_irq_cap = 0;
static std::uint32_t g_idu_irq_notif = 0;
static std::uint32_t g_idu_irq2_cap = 0;
static std::uint32_t g_idu_irq2_notif = 0;
static std::uint32_t g_idu_s1_send = 0;
static std::uint32_t g_idu_s1_recv = 0;
static std::uint32_t g_idu_target_tcb = 0;
static std::uint32_t g_idu_target_sched = 0;
static std::uint32_t g_idu_cancel_target_tcb = 0;

static volatile bool g_idu_stop = false;
static volatile int g_idu_s1_calls = 0;
static volatile int g_idu_h_bind_ret = -1;
static volatile int g_idu_h_call_ret = 0;
static volatile int g_idu_s1_cancel_ret = -1;
static volatile int g_idu_del_ret = -1;
static volatile int g_idu_h1_count = 0;
static volatile int g_idu_h2_count = 0;
static volatile std::uint64_t g_idu_work_iters = 0;
static volatile bool g_idu_work_trigger_irq = false;

static void idu_spin_s1_worker() {
    oz::IPCMessage req{}, rep{};
    if (oz::sys_recv(g_idu_s1_recv, &req) == 0) {
        while (!g_idu_stop) {
            g_idu_s1_calls = g_idu_s1_calls + 1;
            for (int i = 0; i < 150000; ++i) {
                __asm__ volatile("" ::: "memory");
            }
            rep.data[0] = req.data[0] + 1;
            if (oz::sys_reply_and_recv(g_idu_s1_recv, &rep, &req) != 0) {
                break;
            }
        }
    }
    worker_exit();
}

static void idu_fast_call_loop_handler() {
    std::uint64_t lo = 0;
    oz::IPCMessage creq{}, crep{};
    (void)oz::sys_irq_ack(g_idu_irq_cap);
    if (oz::sys_notification_wait(g_idu_irq_notif, &lo) == 0) {
        while (!g_idu_stop) {
            creq.data[0] = 42;
            if (!oz::sys_call(g_idu_s1_send, &creq, &crep)) {
                break;
            }
        }
    }
    worker_exit();
}

static void idu_child_spin_worker() {
    while (!g_idu_stop) {
        __asm__ volatile("pause");
    }
    worker_exit();
}

static void idu_s1_cancel_h_worker() {
    oz::IPCMessage req{};
    if (oz::sys_recv(g_idu_s1_recv, &req) == 0) {
        g_idu_s1_cancel_ret = oz::sys_tcb_cancel_ipc(g_idu_cancel_target_tcb);
    }
    worker_exit();
}

static void idu_bind_and_cancel_handler() {
    std::uint64_t lo = 0;
    (void)oz::sys_irq_ack(g_idu_irq_cap);
    if (oz::sys_notification_wait(g_idu_irq_notif, &lo) == 0) {
        g_idu_h_bind_ret = oz::sys_tcb_bind_sched_node(g_idu_target_tcb, g_idu_target_sched);
        g_idu_h_call_ret = static_cast<int>(oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call), g_idu_s1_send).code);
    }
    worker_exit();
}

static void idu_nested_outer_handler() {
    std::uint64_t lo = 0;
    (void)oz::sys_irq_ack(g_idu_irq_cap);
    if (oz::sys_notification_wait(g_idu_irq_notif, &lo) == 0) {
        oz::sys_irq_trigger(g_idu_irq2_cap);
        g_idu_h1_count = g_idu_h1_count + 1;
    }
    worker_exit();
}

static void idu_nested_inner_handler() {
    std::uint64_t lo = 0;
    (void)oz::sys_irq_ack(g_idu_irq2_cap);
    if (oz::sys_notification_wait(g_idu_irq2_notif, &lo) == 0) {
        g_idu_h2_count = g_idu_h2_count + 1;
    }
    worker_exit();
}

static void idu_paused_trigger_worker() {
    oz::sys_irq_trigger(g_idu_irq_cap);
    while (!g_idu_stop) {
        __asm__ volatile("pause");
    }
    worker_exit();
}

static volatile bool g_idu_revoke_target = false;

static void idu_kill_paused_target_handler() {
    std::uint64_t lo = 0;
    (void)oz::sys_irq_ack(g_idu_irq_cap);
    while (oz::sys_notification_wait(g_idu_irq_notif, &lo) == 0 && !g_idu_stop) {
        if (g_idu_revoke_target) {
            int r1 = oz::sys_cap_revoke(g_idu_target_tcb);
            int r2 = oz::sys_cap_delete(g_idu_target_tcb);
            g_idu_del_ret = (r1 == 0 && r2 == 0) ? 0 : -1;
        } else {
            g_idu_del_ret = oz::sys_cap_delete(g_idu_target_tcb);
        }
        (void)oz::sys_irq_ack(g_idu_irq_cap);
    }
    worker_exit();
}

static void idu_kill_outer_h1_inner_handler() {
    std::uint64_t lo = 0;
    (void)oz::sys_irq_ack(g_idu_irq2_cap);
    if (oz::sys_notification_wait(g_idu_irq2_notif, &lo) == 0) {
        int r1 = oz::sys_cap_revoke(g_idu_target_tcb);
        int r2 = oz::sys_cap_delete(g_idu_target_tcb);
        g_idu_del_ret = (r1 == 0 && r2 == 0) ? 0 : -1;
    }
    worker_exit();
}

static void idu_heavy_irq_handler() {
    std::uint64_t lo = 0;
    (void)oz::sys_irq_ack(g_idu_irq_cap);
    while (oz::sys_notification_wait(g_idu_irq_notif, &lo) == 0 && !g_idu_stop) {
        g_idu_h1_count = g_idu_h1_count + 1;
        for (int i = 0; i < 400000; ++i) {
            __asm__ volatile("" ::: "memory");
        }
        (void)oz::sys_irq_ack(g_idu_irq_cap);
    }
    worker_exit();
}

static void idu_timed_work_worker() {
    int trig_count = 0;
    while (true) {
        std::uint64_t iters = g_idu_work_iters + 1;
        g_idu_work_iters = iters;
        if (g_idu_work_trigger_irq && trig_count < 15 && (iters % 20) == 10) {
            ++trig_count;
            oz::sys_irq_trigger(g_idu_irq_cap);
        }
    }
}

static void run_irq_sched_domain_unification_tests() {
    oz::sys_debug_print("\n\r--- 33. IRQ SchedNode Domain Unification Tests ---\n\r");

    // 1. IRQ Fast Path Call/Reply budget accounting (no budget evasion across Fast Path)
    {
        std::uint32_t irq = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x70);
        std::uint32_t ev_n = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t exhaust_n = oz::sys_notification_create(oz::CAP_RAM);
        g_idu_irq_cap = irq;
        g_idu_irq_notif = ev_n;
        ktest_bind_irq_notif(irq, ev_n, 1ULL);
        ktest_bind_irq_budget_notif(irq, exhaust_n, 0xBD01ULL);
        oz::sys_irq_configure_budget(irq, 4000, 0);
        oz::sys_endpoint_create(oz::CAP_RAM, &g_idu_s1_send, &g_idu_s1_recv);

        g_idu_stop = false;
        g_idu_s1_calls = 0;

        std::uint32_t s1_tcb = ktest_make_worker(idu_spin_s1_worker, 0x700C00000000ULL);
        std::uint32_t b_s1 = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(s1_tcb, b_s1);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_s1, 50000);

        std::uint32_t h_tcb = ktest_make_worker(idu_fast_call_loop_handler, 0x700C01000000ULL);
        std::uint32_t b_h = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(h_tcb, b_h);
        oz::sys_irq_bind_sched_node(irq, b_h);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_h, 50000);

        oz::sys_irq_trigger(irq);
        std::uint64_t badge = 0;
        for (int i = 0; i < 500000; ++i) {
            if (oz::sys_notification_poll(exhaust_n, &badge) == 0) {
                break;
            }
            __asm__ volatile("pause");
        }

        g_idu_stop = true;
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_h, 50000);
        oz::sys_cap_delete(g_idu_s1_recv);
        oz::sys_cap_delete(g_idu_s1_send);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_s1, 50000);
        oz::sys_cap_delete(s1_tcb);
        oz::sys_cap_delete(h_tcb);
        oz::sys_cap_delete(b_s1);
        oz::sys_cap_delete(b_h);
        oz::sys_cap_delete(exhaust_n);
        oz::sys_cap_delete(ev_n);
        oz::sys_cap_delete(irq);

        TEST_REPORT("KTEST", "IDU [1/7] IRQ Fast Path Call/Reply charges V_IRQ budget accurately",
                    g_idu_s1_calls > 0 && badge == 0xBD01ULL);
    }

    // 2-4 removed: V_IRQ -> B delegation is abolished (Issue 0111)

    // 5. IRQ TCBOp::BindSchedNode & V_IRQ -> H -> S1 TCBOp::CancelIPC(H)
    {
        std::uint32_t irq = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x76);
        std::uint32_t ev_n = oz::sys_notification_create(oz::CAP_RAM);
        g_idu_irq_cap = irq;
        g_idu_irq_notif = ev_n;
        ktest_bind_irq_notif(irq, ev_n, 1ULL);
        oz::sys_irq_configure_budget(irq, 50000, 0);
        oz::sys_endpoint_create(oz::CAP_RAM, &g_idu_s1_send, &g_idu_s1_recv);

        g_idu_h_bind_ret = -1;
        g_idu_h_call_ret = 0;
        g_idu_s1_cancel_ret = -1;

        std::uint32_t dummy_tcb = ktest_make_worker(idu_child_spin_worker, 0x700C0E000000ULL);
        std::uint32_t dummy_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        g_idu_target_tcb = dummy_tcb;
        g_idu_target_sched = dummy_bat;

        std::uint32_t s1_tcb = ktest_make_worker(idu_s1_cancel_h_worker, 0x700C0F000000ULL);
        std::uint32_t b_s1 = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(s1_tcb, b_s1);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_s1, 50000);

        std::uint32_t h_tcb = ktest_make_worker(idu_bind_and_cancel_handler, 0x700C10000000ULL);
        g_idu_cancel_target_tcb = h_tcb;
        std::uint32_t b_h = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(h_tcb, b_h);
        oz::sys_irq_bind_sched_node(irq, b_h);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_h, 50000);

        oz::sys_irq_trigger(irq);
        SchedResult r_s1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_s1, 50000);
        bool ok_5 = (g_idu_h_bind_ret == 0 &&
                     g_idu_s1_cancel_ret == 0 &&
                     g_idu_h_call_ret == oz::SYS_ERR_CANCELLED &&
                     r_s1.reason == SchedReason::ORPHANED);

        oz::sys_irq_configure_budget(irq, 0, 0);
        oz::sys_cap_delete(dummy_tcb);
        oz::sys_cap_delete(dummy_bat);
        oz::sys_cap_delete(s1_tcb);
        oz::sys_cap_delete(b_s1);
        oz::sys_cap_delete(h_tcb);
        oz::sys_cap_delete(b_h);
        oz::sys_cap_delete(g_idu_s1_recv);
        oz::sys_cap_delete(g_idu_s1_send);
        oz::sys_cap_delete(ev_n);
        oz::sys_cap_delete(irq);

        TEST_REPORT("KTEST", "IDU [5/7] IRQ TCBOp::BindSchedNode & V_IRQ->H->S1 CancelIPC(H)", ok_5);
    }

    // 6. Nested IRQ & paused-domain Thread / SchedNode / outer-IRQ-H1 destruction
    {
        // 6a. Nested IRQ: H1 triggers irq2 -> H2 completes -> returns to H1 -> returns to ktest
        std::uint32_t irq1 = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x77);
        std::uint32_t irq2 = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x78);
        std::uint32_t en1 = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t en2 = oz::sys_notification_create(oz::CAP_RAM);
        g_idu_irq_cap = irq1;
        g_idu_irq_notif = en1;
        g_idu_irq2_cap = irq2;
        g_idu_irq2_notif = en2;
        ktest_bind_irq_notif(irq1, en1, 1ULL);
        ktest_bind_irq_notif(irq2, en2, 1ULL);
        oz::sys_irq_configure_budget(irq1, 50000, 0);
        oz::sys_irq_configure_budget(irq2, 50000, 0);
        g_idu_h1_count = 0;
        g_idu_h2_count = 0;

        std::uint32_t h2_tcb = ktest_make_worker(idu_nested_inner_handler, 0x700C11000000ULL);
        std::uint32_t b_h2 = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(h2_tcb, b_h2);
        oz::sys_irq_bind_sched_node(irq2, b_h2);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_h2, 50000);

        std::uint32_t h1_tcb = ktest_make_worker(idu_nested_outer_handler, 0x700C12000000ULL);
        std::uint32_t b_h1 = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(h1_tcb, b_h1);
        oz::sys_irq_bind_sched_node(irq1, b_h1);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_h1, 50000);

        oz::sys_irq_trigger(irq1);
        bool ok_6a = (g_idu_h1_count == 1 && g_idu_h2_count == 1);

        oz::sys_irq_configure_budget(irq2, 0, 0);
        oz::sys_irq_configure_budget(irq1, 0, 0);
        oz::sys_cap_delete(h2_tcb);
        oz::sys_cap_delete(h1_tcb);
        oz::sys_cap_delete(b_h2);
        oz::sys_cap_delete(b_h1);
        oz::sys_cap_delete(en2);
        oz::sys_cap_delete(en1);
        oz::sys_cap_delete(irq2);
        oz::sys_cap_delete(irq1);

        // 6b. Paused-domain Thread & SchedNode destruction by IRQ handler
        std::uint32_t irq_d = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x79);
        std::uint32_t en_d = oz::sys_notification_create(oz::CAP_RAM);
        g_idu_irq_cap = irq_d;
        g_idu_irq_notif = en_d;
        ktest_bind_irq_notif(irq_d, en_d, 1ULL);
        oz::sys_irq_configure_budget(irq_d, 50000, 0);
        g_idu_stop = false;

        std::uint32_t hd_tcb = ktest_make_worker(idu_kill_paused_target_handler, 0x700C13000000ULL);
        std::uint32_t b_hd = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(hd_tcb, b_hd);
        oz::sys_irq_bind_sched_node(irq_d, b_hd);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_hd, 50000);

        // Destroy paused worker's TCB
        std::uint32_t w1_tcb = ktest_make_worker(idu_paused_trigger_worker, 0x700C14000000ULL);
        std::uint32_t b_w1 = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(w1_tcb, b_w1);
        g_idu_revoke_target = true;
        g_idu_target_tcb = w1_tcb;
        g_idu_del_ret = -1;
        SchedResult r_w1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_w1, 50000);
        bool ok_6b_tcb = (g_idu_del_ret == 0 && r_w1.reason == SchedReason::ORPHANED);
        oz::sys_cap_delete(b_w1);

        // Destroy paused worker's SchedNode
        std::uint32_t w2_tcb = ktest_make_worker(idu_paused_trigger_worker, 0x700C15000000ULL);
        std::uint32_t b_w2 = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(w2_tcb, b_w2);
        g_idu_revoke_target = true;
        g_idu_target_tcb = b_w2;
        g_idu_del_ret = -1;
        SchedResult r_w2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_w2, 50000);
        g_idu_revoke_target = false;
        bool ok_6b_bat = (g_idu_del_ret == 0 && r_w2.reason == SchedReason::REVOKED);
        oz::sys_cap_delete(w2_tcb);

        g_idu_stop = true;
        oz::sys_irq_configure_budget(irq_d, 0, 0);
        oz::sys_cap_delete(hd_tcb);
        oz::sys_cap_delete(b_hd);
        oz::sys_cap_delete(en_d);
        oz::sys_cap_delete(irq_d);

        // 6c. Nested IRQ2 deletes paused outer IRQ1 handler H1's TCB
        std::uint32_t irq_o = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x77);
        std::uint32_t irq_i = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x7A);
        std::uint32_t en_o = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t en_i = oz::sys_notification_create(oz::CAP_RAM);
        g_idu_irq_cap = irq_o;
        g_idu_irq_notif = en_o;
        g_idu_irq2_cap = irq_i;
        g_idu_irq2_notif = en_i;
        ktest_bind_irq_notif(irq_o, en_o, 1ULL);
        ktest_bind_irq_notif(irq_i, en_i, 1ULL);
        oz::sys_irq_configure_budget(irq_o, 50000, 0);
        oz::sys_irq_configure_budget(irq_i, 50000, 0);
        g_idu_h1_count = 0;
        g_idu_del_ret = -1;

        std::uint32_t ho_tcb = ktest_make_worker(idu_nested_outer_handler, 0x700C16000000ULL);
        std::uint32_t b_ho = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(ho_tcb, b_ho);
        oz::sys_irq_bind_sched_node(irq_o, b_ho);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_ho, 50000);
        g_idu_target_tcb = ho_tcb;

        std::uint32_t hi_tcb = ktest_make_worker(idu_kill_outer_h1_inner_handler, 0x700C17000000ULL);
        std::uint32_t b_hi = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(hi_tcb, b_hi);
        oz::sys_irq_bind_sched_node(irq_i, b_hi);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_hi, 50000);

        oz::sys_irq_trigger(irq_o);
        bool ok_6c = (g_idu_del_ret == 0 && g_idu_h1_count == 0);

        oz::sys_irq_configure_budget(irq_i, 0, 0);
        oz::sys_irq_configure_budget(irq_o, 0, 0);
        oz::sys_cap_delete(hi_tcb);
        oz::sys_cap_delete(b_hi);
        oz::sys_cap_delete(b_ho);
        oz::sys_cap_delete(en_i);
        oz::sys_cap_delete(en_o);
        oz::sys_cap_delete(irq_i);
        oz::sys_cap_delete(irq_o);

        TEST_REPORT("KTEST", "IDU [6/7] Nested IRQ & paused-domain Thread/SchedNode/outer-H1 destruction",
                    ok_6a && ok_6b_tcb && ok_6b_bat && ok_6c);
    }

    // 7. High-frequency IRQ No Time Theft
    {
        std::uint32_t irq = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x7B);
        std::uint32_t ev_n = oz::sys_notification_create(oz::CAP_RAM);
        g_idu_irq_cap = irq;
        g_idu_irq_notif = ev_n;
        ktest_bind_irq_notif(irq, ev_n, 1ULL);
        oz::sys_irq_configure_budget(irq, 250000, 0);
        g_idu_stop = false;
        g_idu_h1_count = 0;

        std::uint32_t h_tcb = ktest_make_worker(idu_heavy_irq_handler, 0x700C18000000ULL);
        std::uint32_t b_h = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(h_tcb, b_h);
        oz::sys_irq_bind_sched_node(irq, b_h);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_h, 50000);

        std::uint32_t w_tcb = ktest_make_worker(idu_timed_work_worker, 0x700C19000000ULL);
        std::uint32_t b_w = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(w_tcb, b_w);

        // Baseline: 8000us without IRQs
        g_idu_work_iters = 0;
        g_idu_work_trigger_irq = false;
        SchedResult r_base = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_w, 8000);
        std::uint64_t tsc_base = 0;
        oz::sys_tcb_get_cpu_time(w_tcb, &tsc_base);

        // With 15 heavy IRQs inside an 8000us slice
        g_idu_work_iters = 0;
        g_idu_work_trigger_irq = true;
        SchedResult r_irq = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b_w, 8000);
        std::uint64_t tsc_after = 0, h_tsc = 0;
        oz::sys_tcb_get_cpu_time(w_tcb, &tsc_after);
        oz::sys_tcb_get_cpu_time(h_tcb, &h_tsc);
        std::uint64_t w_tsc_with_irq = (tsc_after >= tsc_base) ? (tsc_after - tsc_base) : 0;

        bool no_time_theft = (r_base.reason == SchedReason::TIMEOUT &&
                              r_irq.reason == SchedReason::TIMEOUT &&
                              g_idu_h1_count == 15 &&
                              tsc_base > 0 && h_tsc > 0 &&
                              w_tsc_with_irq * 10 >= tsc_base * 6 &&
                              w_tsc_with_irq * 10 <= tsc_base * 15);

        g_idu_stop = true;
        oz::sys_irq_configure_budget(irq, 0, 0);
        oz::sys_cap_delete(w_tcb);
        oz::sys_cap_delete(h_tcb);
        oz::sys_cap_delete(b_w);
        oz::sys_cap_delete(b_h);
        oz::sys_cap_delete(ev_n);
        oz::sys_cap_delete(irq);

        TEST_REPORT("KTEST", "IDU [7/7] High-frequency IRQ No Time Theft & accurate CPU accounting",
                    no_time_theft);
    }
}

REGISTER_TEST_SUITE("fault_irq/irq_sched_domain_unification", run_irq_sched_domain_unification_tests);

} // namespace
} // namespace oz::ktest
