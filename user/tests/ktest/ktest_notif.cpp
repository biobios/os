#include "ktest_helpers.hpp"

namespace oz::ktest {
namespace {


// =============================================================================
// 39. Issue 0107: Recv/SendNotification Separation, 128-bit Mask, Hop Limit, Cycle & CancelIPC
// =============================================================================
static std::uint32_t g_n107_wait_notif = 0;
static volatile int g_n107_wait_res = -999;
static volatile std::uint64_t g_n107_wait_lo = 0;
static volatile std::uint64_t g_n107_wait_hi = 0;

static void n107_wait_worker() {
    std::uint64_t lo = 0, hi = 0;
    g_n107_wait_res = oz::sys_notification_wait(g_n107_wait_notif, &lo, &hi);
    g_n107_wait_lo = lo;
    g_n107_wait_hi = hi;
    worker_exit();
}

static void run_notification_redesign_tests() {
    oz::sys_debug_print("\n\r--- 39. Notification Redesign (Recv/Send, 128-bit, CancelIPC) Tests ---\n\r");

    // [1/5] Type separation, rights checks, DeriveSendNotification & BindSchedNotif eliminated
    {
        std::uint32_t r = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t s_unmasked = oz::sys_notification_create_sender(r);
        std::uint32_t s_masked = oz::sys_notification_create_sender(
            r, oz::CapRights::for_send_notification(oz::SlotRights::ALL, oz::CommRights::ALL), 0x11ULL, 0x22ULL);

        // RecvNotification rejects Signal & binding as target
        int r_sig = oz::sys_notification_signal(r, 1, 0);
        std::uint32_t r2 = oz::sys_notification_create(oz::CAP_RAM);
        int r_bp = oz::sys_notification_bind_parent(r2, r, 1, 0);

        // SendNotification rejects Wait / Poll / BindParent / UnbindParent / CreateSendNotification
        std::uint64_t dummy_lo = 0, dummy_hi = 0;
        int s_wait = oz::sys_notification_wait(s_unmasked, &dummy_lo, &dummy_hi);
        int s_poll = oz::sys_notification_poll(s_unmasked, &dummy_lo, &dummy_hi);
        int s_bp = oz::sys_notification_bind_parent(s_unmasked, s_masked, 1, 0);
        int s_ubp = oz::sys_notification_unbind_parent(s_unmasked);
        std::uint32_t tmp_slot = oz::g_slot_allocator.allocate_one();
        int s_cs = oz::sys_recv_notification_create_sender(s_unmasked, tmp_slot);

        // RecvNotification rights checks (WAIT, CREATE_SEND, BIND_PARENT)
        std::uint32_t r_wait_only = oz::sys_cap_mint(
            r, oz::CapRights::for_recv_notification(oz::SlotRights::ALL, oz::CommRights::ALL, oz::ObjectRights::RecvNotification::WAIT).raw());
        std::uint32_t r_cs_only = oz::sys_cap_mint(
            r, oz::CapRights::for_recv_notification(oz::SlotRights::ALL, oz::CommRights::ALL, oz::ObjectRights::RecvNotification::CREATE_SEND).raw());
        std::uint32_t r_bp_only = oz::sys_cap_mint(
            r, oz::CapRights::for_recv_notification(oz::SlotRights::ALL, oz::CommRights::ALL, oz::ObjectRights::RecvNotification::BIND_PARENT).raw());
        int no_cs_perm = oz::sys_notification_create_sender_in(
            r_wait_only, oz::CAP_SELF_CSPACE, tmp_slot, oz::CapRights::for_send_notification(oz::SlotRights::ALL, oz::CommRights::ALL).raw());
        oz::g_slot_allocator.free(tmp_slot);
        int no_bp_perm = oz::sys_notification_bind_parent(r_wait_only, s_unmasked, 1, 0);
        int no_wait_perm = oz::sys_notification_poll(r_cs_only, &dummy_lo, &dummy_hi);
        int bp_ok = oz::sys_notification_bind_parent(r_bp_only, s_masked, 0, 0);
        int ubp_ok = oz::sys_notification_unbind_parent(r_bp_only);

        // DeriveSendNotification: RecvNotification authority can assign a new mask even on masked parent;
        // revoking parent_send revokes the derived child. Without RecvNotification authority,
        // SendNotificationOp::Derive (GENERIC_OP_DERIVE) and CNodeOp::Mint reject overwriting a masked cap.
        std::uint32_t ds1 = oz::g_slot_allocator.allocate_one();
        int ds1_res = oz::sys_recv_notification_derive_sender(
            r, s_unmasked, ds1, oz::CapRights::for_send_notification(oz::SlotRights::ALL, oz::CommRights::ALL), 0x40ULL, 0x80ULL);
        std::uint32_t ds2 = oz::g_slot_allocator.allocate_one();
        int ds2_res = oz::sys_recv_notification_derive_sender(
            r, s_masked, ds2, oz::CapRights::for_send_notification(oz::SlotRights::ALL, oz::CommRights::ALL), 0x1ULL, 0x0ULL);
        oz::sys_notification_signal(ds2, 0, 0);
        std::uint64_t ds2_lo = 0, ds2_hi = 0;
        int ds2_poll = oz::sys_notification_poll(r, &ds2_lo, &ds2_hi);
        int ds2_revoke = oz::sys_cap_revoke(s_masked);
        int ds2_sig_after = oz::sys_notification_signal(ds2, 0, 0);
        std::uint32_t ds3 = oz::g_slot_allocator.allocate_one();
        int derive_overwrite = oz::sys_cap_derive(
            s_masked, s_masked, ds3, oz::CapRights::for_send_notification(oz::SlotRights::ALL, oz::CommRights::ALL).raw(), 0x1ULL, 0x0ULL);
        int mint_overwrite = oz::sys_cap_mint(
            oz::CAP_SELF_CSPACE, ds3, s_masked, oz::CapRights::for_send_notification(oz::SlotRights::ALL, oz::CommRights::ALL).raw(), 0x1ULL, 12, 0x0ULL);
        int mint_128 = oz::sys_cap_mint(
            oz::CAP_SELF_CSPACE, ds3, s_unmasked, oz::CapRights::for_send_notification(oz::SlotRights::ALL, oz::CommRights::ALL).raw(), 0x01ULL, 12, (1ULL << 63));
        oz::sys_notification_signal(ds3, 0, 0);
        std::uint64_t m_lo = 0, m_hi = 0;
        oz::sys_notification_poll(r, &m_lo, &m_hi);

        // Eliminated TCBOp::BindSchedNotif (op 6) returns SYS_ERR_INVALID
        std::uint32_t tcb = oz::sys_tcb_create(oz::CAP_RAM);
        auto old_bsn = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY),
            oz::to_root_cptr(tcb), 6ULL, 1ULL, 0, 0, 0, oz::to_root_cptr(s_unmasked), 0);
        bool bsn_gone = (old_bsn.code == oz::SYS_ERR_INVALID);

        oz::sys_cap_delete(tcb);
        oz::sys_cap_delete(ds3);
        oz::sys_cap_delete(ds2);
        oz::sys_cap_delete(ds1);
        oz::sys_cap_delete(r_bp_only);
        oz::sys_cap_delete(r_cs_only);
        oz::sys_cap_delete(r_wait_only);
        oz::sys_cap_delete(r2);
        oz::sys_cap_delete(s_masked);
        oz::sys_cap_delete(s_unmasked);
        oz::sys_cap_delete(r);

        TEST_REPORT("KTEST", "Notif107 [1/5] Type separation, rights, DeriveSendNotification & BindSchedNotif removed",
                    r_sig == oz::SYS_ERR_INVALID && r_bp == oz::SYS_ERR_INVALID_TYPE &&
                    s_wait == oz::SYS_ERR_INVALID && s_poll == oz::SYS_ERR_INVALID &&
                    s_bp == oz::SYS_ERR_INVALID && s_ubp == oz::SYS_ERR_INVALID &&
                    s_cs == oz::SYS_ERR_INVALID &&
                    no_cs_perm == oz::SYS_ERR_PERM && no_bp_perm == oz::SYS_ERR_PERM &&
                    no_wait_perm == oz::SYS_ERR_PERM && bp_ok == 0 && ubp_ok == 0 &&
                    ds1_res == 0 && ds2_res == 0 && ds2_poll == 0 && ds2_lo == 0x1ULL && ds2_hi == 0 &&
                    ds2_revoke == 0 && ds2_sig_after != 0 &&
                    derive_overwrite == oz::SYS_ERR_INVALID &&
                    mint_overwrite == oz::SYS_ERR_PERM && mint_128 == 0 &&
                    m_lo == 0x01ULL && m_hi == (1ULL << 63) && bsn_gone);
    }

    // [2/5] 128-bit mask accumulation, {0,0} no-op, and 128-bit propagation across Endpoint/SchedNode/BindParent
    {
        std::uint32_t s = 0, r = 0;
        oz::sys_notification_create_pair(oz::CAP_RAM, &s, &r);
        oz::sys_notification_signal(s, 0, 0);
        std::uint64_t lo = 0, hi = 0;
        int empty_poll = oz::sys_notification_poll(r, &lo, &hi);

        oz::sys_notification_signal(s, (1ULL << 0) | (1ULL << 63), 0);
        oz::sys_notification_signal(s, 0, (1ULL << 0) | (1ULL << 63));
        int ok_poll = oz::sys_notification_poll(r, &lo, &hi);
        bool accum_ok = (empty_poll == oz::SYS_ERR_WOULDBLOCK && ok_poll == 0 &&
                         lo == ((1ULL << 0) | (1ULL << 63)) && hi == ((1ULL << 0) | (1ULL << 63)));

        std::uint32_t btn = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t w = ktest_make_worker(cdt_spin_worker, 0x700F10000000ULL);
        oz::sys_sched_node_bind_notification(btn, s, 0xAAAA0001ULL, 0xBBBB0002ULL);
        oz::sys_tcb_bind_sched_node(w, btn);
        lo = hi = 0;
        int bp_poll = oz::sys_notification_poll(r, &lo, &hi);
        bool sched_128_ok = (bp_poll == 0 && lo == 0xAAAA0001ULL && hi == 0xBBBB0002ULL);

        oz::sys_cap_delete(btn);
        oz::sys_cap_delete(w);
        oz::sys_cap_delete(s);
        oz::sys_cap_delete(r);

        TEST_REPORT("KTEST", "Notif107 [2/5] 128-bit mask accumulation, zero no-op & SchedNode 128-bit signal",
                    accum_ok && sched_128_ok);
    }

    // [3/5] Deleting last RecvNotification preserves waiters; explicit Revoke/RamReset cancels (Issue 0135)
    {
        std::uint32_t s = 0, r = 0;
        oz::sys_notification_create_pair(oz::CAP_RAM, &s, &r);
        g_n107_wait_notif = r;
        g_n107_wait_res = -999;
        g_n107_wait_lo = 0;
        g_n107_wait_hi = 0;
        std::uint32_t wt = ktest_make_worker(n107_wait_worker, 0x700F11000000ULL);
        std::uint32_t wb = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(wt, wb);
        SchedResult r_blk = ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb, 50000);

        oz::sys_cap_delete(r); // Deleting last RecvNotification must NOT cancel waiter
        SchedResult r_still = ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb, 50000);
        int sig_after = oz::sys_notification_signal(s, 0xDEADULL, 0xBEEFULL);
        SchedResult r_woke = ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb, 50000);

        oz::sys_cap_delete(s);
        oz::sys_cap_delete(wb);
        oz::sys_cap_delete(wt);

        // Explicit RamObject::reset() cancels waiter via BoundNotifWaiterData revocation
        std::uint32_t sub_ram = oz::sys_ram_slice(oz::CAP_RAM, 4);
        std::uint32_t s2 = 0, r2 = 0;
        oz::sys_notification_create_pair(sub_ram, &s2, &r2);
        g_n107_wait_notif = r2;
        g_n107_wait_res = -999;
        std::uint32_t wt2 = ktest_make_worker(n107_wait_worker, 0x700F11800000ULL);
        std::uint32_t wb2 = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(wt2, wb2);
        SchedResult r2_blk = ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb2, 50000);

        oz::sys_ram_reset(sub_ram);
        SchedResult r2_woke = ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb2, 50000);

        oz::g_slot_allocator.free(r2);
        oz::g_slot_allocator.free(s2);
        oz::sys_cap_revoke(wb2);
        oz::sys_cap_delete(wb2);
        oz::sys_cap_delete(wt2);
        oz::sys_cap_delete(sub_ram);

        TEST_REPORT("KTEST", "Notif107 [3/5] RecvNotification Delete preserves waiters; RamReset cancels",
                    r_blk.reason == SchedReason::BLOCKED &&
                    r_still.reason == SchedReason::BLOCKED &&
                    sig_after == 0 &&
                    r_woke.reason == SchedReason::ORPHANED &&
                    g_n107_wait_res == oz::SYS_ERR_CANCELLED &&
                    r2_blk.reason == SchedReason::BLOCKED &&
                    r2_woke.reason == SchedReason::ORPHANED);
    }

    // [4/5] Propagation hop limit (16) and cyclic binding termination
    {
        constexpr std::size_t N = 18;
        std::uint32_t cs[N]{}, cr[N]{};
        for (std::size_t i = 0; i < N; ++i) {
            oz::sys_notification_create_pair(oz::CAP_RAM, &cs[i], &cr[i]);
        }
        for (std::size_t i = 0; i + 1 < N; ++i) {
            oz::sys_notification_bind_parent(cr[i], cs[i + 1], 1ULL << (i % 64), 1ULL << ((i + 1) % 64));
        }
        oz::sys_notification_signal(cs[0], 1ULL, 0ULL);
        std::uint64_t lo16 = 0, hi16 = 0, lo17 = 0, hi17 = 0;
        int p16 = oz::sys_notification_poll(cr[16], &lo16, &hi16);
        int p17 = oz::sys_notification_poll(cr[17], &lo17, &hi17);
        for (std::size_t i = 0; i < N; ++i) {
            oz::sys_notification_unbind_parent(cr[i]);
            oz::sys_cap_delete(cs[i]);
            oz::sys_cap_delete(cr[i]);
        }

        std::uint32_t sa = 0, ra = 0, sb = 0, rb = 0;
        oz::sys_notification_create_pair(oz::CAP_RAM, &sa, &ra);
        oz::sys_notification_create_pair(oz::CAP_RAM, &sb, &rb);
        int cyc1 = oz::sys_notification_bind_parent(ra, sb, 0, 1ULL << 1);
        int cyc2 = oz::sys_notification_bind_parent(rb, sa, 1ULL << 2, 0);
        oz::sys_notification_signal(sa, 1ULL << 5, 0);
        std::uint64_t alo = 0, ahi = 0, blo = 0, bhi = 0;
        int pa = oz::sys_notification_poll(ra, &alo, &ahi);
        int pb = oz::sys_notification_poll(rb, &blo, &bhi);
        oz::sys_notification_unbind_parent(ra);
        oz::sys_notification_unbind_parent(rb);
        oz::sys_cap_delete(sa);
        oz::sys_cap_delete(ra);
        oz::sys_cap_delete(sb);
        oz::sys_cap_delete(rb);

        TEST_REPORT("KTEST", "Notif107 [4/5] Propagation hop limit (16) and cyclic binding natural stop",
                    p16 == 0 && (lo16 | hi16) != 0 && p17 == oz::SYS_ERR_WOULDBLOCK &&
                    cyc1 == 0 && cyc2 == 0 && pa == 0 && alo == ((1ULL << 5) | (1ULL << 2)) && ahi == 0 &&
                    pb == 0 && blo == 0 && bhi == (1ULL << 1));
    }

    // [5/5] TCBOp::CancelIPC on BlockedOnNotif + Thread destruction O(1) detach
    {
        std::uint32_t s = 0, r = 0, bn_s = 0, bn_r = 0;
        oz::sys_notification_create_pair(oz::CAP_RAM, &s, &r);
        oz::sys_notification_create_pair(oz::CAP_RAM, &bn_s, &bn_r);

        g_n107_wait_notif = r;
        g_n107_wait_res = -999;
        g_n107_wait_lo = 0xDEAD;
        g_n107_wait_hi = 0xBEEF;
        std::uint32_t wt = ktest_make_worker(n107_wait_worker, 0x700F12000000ULL);
        std::uint32_t wb = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_sched_node_bind_notification(wb, bn_s, 0x77ULL, 0);
        oz::sys_tcb_bind_sched_node(wt, wb);
        std::uint64_t drain = 0;
        oz::sys_notification_poll(bn_r, &drain);

        SchedResult r_blk = ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb, 50000);
        int cancel_res = oz::sys_tcb_cancel_ipc(wt);
        std::uint64_t bn_lo = 0;
        int bn_poll = oz::sys_notification_poll(bn_r, &bn_lo);
        SchedResult r_woke = ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb, 50000);

        // Cancelled waiter must be detached from waiter queue: subsequent signal stays buffered
        oz::sys_notification_signal(s, 0x1234ULL, 0x5678ULL);
        std::uint64_t rem_lo = 0, rem_hi = 0;
        int rem_poll = oz::sys_notification_poll(r, &rem_lo, &rem_hi);

        // Thread destroyed while BlockedOnNotif detaches cleanly in O(1)
        g_n107_wait_notif = r;
        std::uint32_t wt2 = ktest_make_worker(n107_wait_worker, 0x700F13000000ULL);
        std::uint32_t wb2 = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(wt2, wb2);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb2, 50000);
        oz::sys_cap_revoke(wb2);
        oz::sys_cap_delete(wb2);
        oz::sys_cap_delete(wt2);
        oz::sys_notification_signal(s, 0x99ULL, 0xAAULL);
        std::uint64_t d_lo = 0, d_hi = 0;
        int d_poll = oz::sys_notification_poll(r, &d_lo, &d_hi);

        oz::sys_cap_delete(wb);
        oz::sys_cap_delete(wt);
        oz::sys_cap_delete(bn_s);
        oz::sys_cap_delete(bn_r);
        oz::sys_cap_delete(s);
        oz::sys_cap_delete(r);

        TEST_REPORT("KTEST", "Notif107 [5/5] TCBOp::CancelIPC on BlockedOnNotif & O(1) thread death detach",
                    r_blk.reason == SchedReason::BLOCKED && cancel_res == 0 &&
                    bn_poll == 0 && bn_lo == 0x77ULL &&
                    r_woke.reason == SchedReason::ORPHANED &&
                    g_n107_wait_res == oz::SYS_ERR_CANCELLED &&
                    g_n107_wait_lo == 0 && g_n107_wait_hi == 0 &&
                    rem_poll == 0 && rem_lo == 0x1234ULL && rem_hi == 0x5678ULL &&
                    d_poll == 0 && d_lo == 0x99ULL && d_hi == 0xAAULL);
    }
}

REGISTER_TEST_SUITE("notif/notification_redesign", run_notification_redesign_tests);

// =============================================================================
// Issue 0134: Notification Waiter Cap Retention & Revoke Auto-Cancel Tests
// =============================================================================

static void run_notif_waiter_cap_retention_tests() {
    oz::sys_debug_print("\n\r--- Notification Waiter Cap Retention & Revoke Auto-Cancel (Issue 0134) Tests ---\n\r");

    auto copy_cap = [](std::uint32_t src) -> std::uint32_t {
        std::uint32_t dst = oz::g_slot_allocator.allocate_one();
        clear_slot(dst);
        int rc = oz::sys_cap_copy(dst, src, oz::CapRights::ALL.raw());
        return (rc == 0) ? dst : oz::INVALID_CAP_ID;
    };

    // [1/3] Revoke child or parent RecvNotification cancels BlockedOnNotif with SYS_ERR_CANCELLED
    {
        bool ok = true;
        for (int mode = 0; mode < 2; ++mode) {
            std::uint32_t s = 0, r = 0;
            oz::sys_notification_create_pair(oz::CAP_RAM, &s, &r);
            std::uint32_t r_child = copy_cap(r);

            g_n107_wait_notif = r_child;
            g_n107_wait_res = -999;
            g_n107_wait_lo = 0xDEAD;
            g_n107_wait_hi = 0xBEEF;
            std::uint32_t wt = ktest_make_worker(n107_wait_worker, 0x701010000000ULL + static_cast<std::uint64_t>(mode) * 0x1000000ULL);
            std::uint32_t wb = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(wt, wb);
            SchedResult r_blk = ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb, 50000);

            int rev_rc = oz::sys_cap_revoke(mode == 0 ? r_child : r);
            SchedResult r_woke = ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb, 50000);

            // Subsequent signal must stay buffered (waiter detached from queue);
            // when mode == 1, revoking parent `r` also revoked its child `s`.
            int sig_rc = oz::sys_notification_signal(s, 0x1357ULL, 0x2468ULL);
            std::uint64_t lo = 0, hi = 0;
            int poll_rc = oz::sys_notification_poll(r, &lo, &hi);
            bool after_ok = (mode == 0)
                ? (sig_rc == 0 && poll_rc == 0 && lo == 0x1357ULL && hi == 0x2468ULL)
                : (sig_rc == oz::SYS_ERR_INVALID_CPTR && poll_rc == oz::SYS_ERR_WOULDBLOCK);

            oz::sys_cap_delete(wb);
            oz::sys_cap_delete(wt);
            oz::sys_cap_delete(r_child);
            oz::sys_cap_delete(s);
            oz::sys_cap_delete(r);

            ok = ok && r_blk.reason == SchedReason::BLOCKED && rev_rc == 0 &&
                 r_woke.reason == SchedReason::ORPHANED &&
                 g_n107_wait_res == oz::SYS_ERR_CANCELLED &&
                 g_n107_wait_lo == 0 && g_n107_wait_hi == 0 &&
                 after_ok;
        }
        TEST_REPORT("KTEST", "NotifWaiterCap [1/3] BlockedOnNotif revoked via child/parent cancels with SYS_ERR_CANCELLED", ok);
    }

    // [2/3] Delete parent keeps wait alive; ancestor Revoke cancels reparented waiter
    {
        std::uint32_t s = 0, r = 0;
        oz::sys_notification_create_pair(oz::CAP_RAM, &s, &r);
        std::uint32_t r_child = copy_cap(r);

        g_n107_wait_notif = r_child;
        g_n107_wait_res = -999;
        g_n107_wait_lo = 0;
        g_n107_wait_hi = 0;
        std::uint32_t wt = ktest_make_worker(n107_wait_worker, 0x701012000000ULL);
        std::uint32_t wb = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(wt, wb);
        SchedResult r_blk = ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb, 50000);

        oz::sys_cap_delete(r_child);
        SchedResult r_still = ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb, 50000);
        oz::sys_notification_signal(s, 0x1111ULL, 0x2222ULL);
        SchedResult r_done = ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb, 50000);

        oz::sys_cap_delete(wb);
        oz::sys_cap_delete(wt);
        oz::sys_cap_delete(s);
        oz::sys_cap_delete(r);

        bool cont_ok = (r_blk.reason == SchedReason::BLOCKED &&
                        r_still.reason == SchedReason::BLOCKED &&
                        r_done.reason == SchedReason::ORPHANED &&
                        g_n107_wait_res == 0 &&
                        g_n107_wait_lo == 0x1111ULL && g_n107_wait_hi == 0x2222ULL);

        std::uint32_t s2 = 0, r2 = 0;
        oz::sys_notification_create_pair(oz::CAP_RAM, &s2, &r2);
        std::uint32_t r2_child = copy_cap(r2);
        g_n107_wait_notif = r2_child;
        g_n107_wait_res = -999;
        std::uint32_t wt2 = ktest_make_worker(n107_wait_worker, 0x701013000000ULL);
        std::uint32_t wb2 = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(wt2, wb2);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb2, 50000);
        oz::sys_cap_delete(r2_child);
        int rev_anc = oz::sys_cap_revoke(r2);
        SchedResult r_woke2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb2, 50000);

        oz::sys_cap_revoke(wb2);
        oz::sys_cap_delete(wb2);
        oz::sys_cap_delete(wt2);
        oz::sys_cap_delete(s2);
        oz::sys_cap_delete(r2);

        TEST_REPORT("KTEST", "NotifWaiterCap [2/3] BlockedOnNotif survives parent Delete and cancels on ancestor Revoke",
                    cont_ok && rev_anc == 0 && r_woke2.reason == SchedReason::ORPHANED &&
                    g_n107_wait_res == oz::SYS_ERR_CANCELLED);
    }

    // [3/3] No leak after signal wake & TCBOp::CancelIPC + clean Notification/RamObject teardown
    {
        std::uint32_t test_ram = oz::sys_ram_slice(oz::CAP_RAM, 4);
        std::uint32_t r = oz::sys_notification_create(test_ram);
        std::uint32_t s = oz::sys_notification_create_sender(r);
        std::uint32_t r_child = copy_cap(r);

        std::uint32_t s2 = 0, r2 = 0;
        oz::sys_notification_create_pair(oz::CAP_RAM, &s2, &r2);

        // Wait -> signal wake
        std::uint32_t wt1 = ktest_make_worker(n107_wait_worker, 0x701014000000ULL);
        std::uint32_t wb1 = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(wt1, wb1);
        g_n107_wait_notif = r_child;
        g_n107_wait_res = -999;
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb1, 50000);
        oz::sys_notification_signal(s, 0x42ULL, 0ULL);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb1, 50000);
        oz::sys_cap_delete(wb1);
        oz::sys_cap_delete(wt1);

        // Wait -> CancelIPC
        std::uint32_t wt2 = ktest_make_worker(n107_wait_worker, 0x701015000000ULL);
        std::uint32_t wb2 = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(wt2, wb2);
        g_n107_wait_notif = r_child;
        g_n107_wait_res = -999;
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb2, 50000);
        int cancel_rc = oz::sys_tcb_cancel_ipc(wt2);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb2, 50000);
        oz::sys_cap_revoke(wb2);
        oz::sys_cap_delete(wb2);
        oz::sys_cap_delete(wt2);

        // Park wt3 on r2 and verify revoking old r_child doesn't interfere
        std::uint32_t wt3 = ktest_make_worker(n107_wait_worker, 0x701016000000ULL);
        std::uint32_t wb3 = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(wt3, wb3);
        g_n107_wait_notif = r2;
        g_n107_wait_res = -999;
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb3, 50000);
        oz::sys_cap_revoke(r_child);
        SchedResult r2_still = ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb3, 50000);
        oz::sys_notification_signal(s2, 0x99ULL, 0x88ULL);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb3, 50000);

        oz::sys_cap_delete(wb3);
        oz::sys_cap_delete(wt3);
        oz::sys_cap_delete(s2);
        oz::sys_cap_delete(r2);
        oz::sys_cap_delete(r_child);
        oz::sys_cap_delete(s);
        oz::sys_cap_delete(r);
        oz::sys_cap_delete(test_ram);

        TEST_REPORT("KTEST", "NotifWaiterCap [3/3] No leak after signal/CancelIPC and clean Notification/RamObject teardown",
                    cancel_rc == 0 && r2_still.reason == SchedReason::BLOCKED &&
                    g_n107_wait_res == 0 && g_n107_wait_lo == 0x99ULL && g_n107_wait_hi == 0x88ULL);
    }
}

REGISTER_TEST_SUITE("notif/waiter_cap_retention", run_notif_waiter_cap_retention_tests);

} // namespace
} // namespace oz::ktest
