#include "syscall.hpp"
#include "loader.hpp"
#include "../common/test_harness.hpp"
#include "../../src/common/ipc/Protocol.hpp"
#include <oz/BootInfo.hpp>

namespace oz::stest {

static constexpr std::uint64_t BOOTINFO_VADDR = 0x600000000000ULL;
static constexpr std::uint64_t INITRD_VADDR   = 0x500000000000ULL;

// =============================================================================
// 1. Radix-128 Multi-stage Notification Tests
// =============================================================================
static void run_radix64_notification_tests() {
    oz::sys_debug_print("\n\r--- 1. Radix-128 Multi-stage Notification Tests ---\n\r");

    // 1.1 Zero mask rejection, multi-bit & 128-bit masks allowed
    std::uint32_t root_s = 0, root_r = 0;
    std::uint32_t child_s = 0, child_r = 0;
    oz::sys_notification_create_pair(oz::CAP_RAM, &root_s, &root_r);
    oz::sys_notification_create_pair(oz::CAP_RAM, &child_s, &child_r);

    int b_res = oz::sys_notification_bind_parent(child_r, root_s, 0, 0);
    TEST_REPORT("STEST", "Zero 128-bit mask rejected on BindParent", b_res == oz::SYS_ERR_INVALID);

    b_res = oz::sys_notification_bind_parent(child_r, root_s, 3, (1ULL << 5));
    TEST_REPORT("STEST", "Non-one-hot 128-bit mask allowed on BindParent", b_res == 0);

    // 1.2 Cycles are allowed and terminate naturally on Signal (rising-edge)
    int cyc_self = oz::sys_notification_bind_parent(root_r, root_s, 1ULL << 0, 0);
    TEST_REPORT("STEST", "Self-cycle binding allowed", cyc_self == 0);
    oz::sys_notification_signal(root_s, 1ULL << 2, 1ULL << 7);
    std::uint64_t r_lo = 0, r_hi = 0;
    oz::sys_notification_poll(root_r, &r_lo, &r_hi);
    TEST_REPORT("STEST", "Self-cycle signal terminates naturally", r_lo == ((1ULL << 2) | (1ULL << 0)) && r_hi == (1ULL << 7));
    oz::sys_notification_unbind_parent(root_r);

    int cyc_direct = oz::sys_notification_bind_parent(root_r, child_s, 1ULL << 2, 1ULL << 3);
    TEST_REPORT("STEST", "Direct cycle A->B->A binding allowed", cyc_direct == 0);
    oz::sys_notification_signal(child_s, 1ULL << 4, 0);
    std::uint64_t p_lo = 0, p_hi = 0;
    oz::sys_notification_poll(root_r, &p_lo, &p_hi);
    TEST_REPORT("STEST", "Direct cycle propagates once and stops", p_lo == 3 && p_hi == (1ULL << 5));
    std::uint64_t c_lo = 0, c_hi = 0;
    oz::sys_notification_poll(child_r, &c_lo, &c_hi);
    oz::sys_notification_unbind_parent(root_r);

    // 1.3 Deep chain (> 4 levels) allowed and stops at MAX_NOTIF_PROPAGATION_HOPS (16)
    constexpr std::size_t CHAIN_LEN = 18;
    std::uint32_t chain_s[CHAIN_LEN]{};
    std::uint32_t chain_r[CHAIN_LEN]{};
    for (std::size_t i = 0; i < CHAIN_LEN; ++i) {
        oz::sys_notification_create_pair(oz::CAP_RAM, &chain_s[i], &chain_r[i]);
    }
    bool chain_bind_ok = true;
    for (std::size_t i = 0; i + 1 < CHAIN_LEN; ++i) {
        if (oz::sys_notification_bind_parent(chain_r[i], chain_s[i + 1], 1ULL << (i % 64), 1ULL << ((i + 1) % 64)) != 0) {
            chain_bind_ok = false;
        }
    }
    TEST_REPORT("STEST", "Deep notification chain (>4 levels) binding succeeded", chain_bind_ok);
    oz::sys_notification_signal(chain_s[0], 1ULL, 0ULL);
    std::uint64_t h16_lo = 0, h16_hi = 0, h17_lo = 0, h17_hi = 0;
    int h16_res = oz::sys_notification_poll(chain_r[16], &h16_lo, &h16_hi);
    int h17_res = oz::sys_notification_poll(chain_r[17], &h17_lo, &h17_hi);
    TEST_REPORT("STEST", "Propagation stops at hop limit 16",
                h16_res == 0 && (h16_lo | h16_hi) != 0 && h17_res == oz::SYS_ERR_WOULDBLOCK);

    // 1.4 Unbinding
    int unbind_res = oz::sys_notification_unbind_parent(chain_r[0]);
    TEST_REPORT("STEST", "sys_notification_unbind_parent succeeded", unbind_res == 0);

    // 1.5 Edge-Triggered Cascading & Shortcut Optimization (128-bit)
    std::uint32_t edge_ps = 0, edge_pr = 0;
    std::uint32_t edge_cs = 0, edge_cr = 0;
    oz::sys_notification_create_pair(oz::CAP_RAM, &edge_ps, &edge_pr);
    oz::sys_notification_create_pair(oz::CAP_RAM, &edge_cs, &edge_cr);
    oz::sys_notification_bind_parent(edge_cr, edge_ps, 1ULL << 10, 1ULL << 20);

    oz::sys_notification_signal(edge_cs, 1ULL << 2, 0);
    std::uint64_t ep_lo = 0, ep_hi = 0;
    oz::sys_notification_poll(edge_pr, &ep_lo, &ep_hi);
    TEST_REPORT("STEST", "Edge-triggered cascading (0 -> non-zero signalled parent 128-bit)",
                ep_lo == (1ULL << 10) && ep_hi == (1ULL << 20));

    // Shortcut: already non-zero
    oz::sys_notification_signal(edge_cs, 0, 1ULL << 3);
    ep_lo = ep_hi = 0;
    oz::sys_notification_poll(edge_pr, &ep_lo, &ep_hi);
    TEST_REPORT("STEST", "Shortcut optimization (no cascade when child already non-zero)",
                ep_lo == 0 && ep_hi == 0);

    // Poll clear and signal again
    std::uint64_t ec_lo = 0, ec_hi = 0;
    oz::sys_notification_poll(edge_cr, &ec_lo, &ec_hi);
    oz::sys_notification_signal(edge_cs, 1ULL << 4, 0);
    ep_lo = ep_hi = 0;
    oz::sys_notification_poll(edge_pr, &ep_lo, &ep_hi);
    TEST_REPORT("STEST", "Rising edge after clear cascaded to parent again",
                ep_lo == (1ULL << 10) && ep_hi == (1ULL << 20) &&
                ec_lo == (1ULL << 2) && ec_hi == (1ULL << 3));

    // Cleanup
    for (std::size_t i = 0; i < CHAIN_LEN; ++i) {
        oz::sys_notification_unbind_parent(chain_r[i]);
        oz::sys_cap_delete(chain_s[i]);
        oz::sys_cap_delete(chain_r[i]);
    }
    oz::sys_notification_unbind_parent(child_r);
    oz::sys_cap_delete(root_s);
    oz::sys_cap_delete(root_r);
    oz::sys_cap_delete(child_s);
    oz::sys_cap_delete(child_r);
    oz::sys_cap_delete(edge_ps);
    oz::sys_cap_delete(edge_pr);
    oz::sys_cap_delete(edge_cs);
    oz::sys_cap_delete(edge_cr);
}

// =============================================================================
// 2. User-space Scheduler Daemon Integration Tests
// =============================================================================
static void run_sched_daemon_tests(const std::uint8_t* initrd_ptr, std::uint64_t initrd_size) {
    oz::sys_debug_print("\n\r--- 2. Scheduler Daemon Integration Tests ---\n\r");

    oz::loader::TarFile sched_file = oz::loader::tar_find_file(initrd_ptr, initrd_size, "sched");
    if (!sched_file.data) {
        TEST_REPORT("STEST", "Find sched binary in initrd", false);
        return;
    }
    TEST_REPORT("STEST", "Find sched binary in initrd", true);

    auto sched_proc = oz::loader::spawn_process(oz::CAP_RAM, oz::CAP_SELF_VSPACE, sched_file.data, sched_file.size);
    if (!sched_proc.success) {
        TEST_REPORT("STEST", "Spawn sched daemon process", false);
        return;
    }
    TEST_REPORT("STEST", "Spawn sched daemon process", true);

    std::uint32_t sched_send = 0;
    std::uint32_t sched_recv = 0;
    oz::sys_endpoint_create(oz::CAP_RAM, &sched_send, &sched_recv);
    std::uint32_t sched_notif = oz::sys_notification_create(oz::CAP_RAM);
    std::uint32_t sched_notif_send = oz::sys_notification_create_sender(sched_notif);

    static constexpr std::uint64_t BADGE_SCHED_IPC = 1ULL << 63;
    oz::sys_endpoint_bind_notification(sched_recv, sched_notif_send, BADGE_SCHED_IPC);
    oz::sys_cap_delete(sched_notif_send);

    // Slot 2: sched IPC recv, Slot 3: sched notif, Slot 240: RAM
    oz::sys_cspace_cap_insert(sched_proc.cspace_cap, 2, sched_recv, oz::CapRights::for_recv_endpoint(oz::SlotRights::NONE, oz::CommRights::GRANT_REPLY, oz::ObjectRights::RecvEndpoint::RECV).raw());
    oz::sys_cspace_cap_insert(sched_proc.cspace_cap, 3, sched_notif, static_cast<std::uint32_t>(oz::CapRights::ALL));
    std::uint32_t child_ut = oz::sys_ram_slice(oz::CAP_RAM, (1024 * 1024) / 4096);
    oz::sys_cspace_cap_insert(sched_proc.cspace_cap, oz::CAP_RAM, child_ut, static_cast<std::uint32_t>(oz::CapRights::ALL.raw()));
    oz::sys_cap_delete(child_ut);

    std::uint32_t sched_sched = oz::sys_sched_node_create(oz::CAP_RAM);
    oz::sys_tcb_bind_sched_node(sched_proc.tcb_cap, sched_sched);
    auto self_sched_rights = oz::CapRights::for_sched_node(
        oz::SlotRights::DUPLICATE, oz::CommRights::GRANT,
        oz::ObjectRights::SchedNode::USE | oz::ObjectRights::SchedNode::READ_STATE).raw();
    oz::sys_cspace_cap_insert(sched_proc.cspace_cap, oz::CAP_ROOT_SCHED_NODE, sched_sched, self_sched_rights);
    oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, sched_sched, 100000);

    // Test thread registration IPC
    std::uint32_t dummy_tcb = oz::sys_tcb_create(oz::CAP_RAM);
    constexpr std::uint32_t COPY_SLOT = 500;
    oz::sys_cap_copy(COPY_SLOT, dummy_tcb, static_cast<std::uint32_t>(oz::CapRights::ALL));

    oz::IPCMessage reg_msg{};
    reg_msg.data[0] = static_cast<std::uint64_t>(oz::ipc::SchedCmd::REGISTER_THREAD);
    reg_msg.data[1] = 2; // Priority
    reg_msg.transferred_cap = COPY_SLOT;
    reg_msg.has_cap = true;

    oz::IPCMessage reg_resp{};
    bool reg_ok = oz::sys_call(sched_send, &reg_msg, &reg_resp) && (reg_resp.data[0] == 0);
    TEST_REPORT("STEST", "Register thread with Sched Daemon (IPC REGISTER_THREAD)", reg_ok);
}

} // namespace oz::stest

extern "C" void _start() {
    oz::sys_debug_print("\n\r========================================================\n\r");
    oz::sys_debug_print(" [OZ_OS] Scheduler & Notification Test Runner (stest)\n\r");
    oz::sys_debug_print("========================================================\n\r");

    if (oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, oz::CAP_BOOTINFO, oz::stest::BOOTINFO_VADDR, 0x00, 4096) != 0) {
        oz::test::report("STEST", "Map BootInfo", false);
        oz::test::exit_qemu();
    }
    const volatile auto* boot_info = reinterpret_cast<const volatile oz::BootInfo*>(oz::stest::BOOTINFO_VADDR);
    std::uint64_t initrd_size = boot_info->initrd_size;

    if (initrd_size > 0) {
        oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, oz::CAP_INITRD, oz::stest::INITRD_VADDR, 0x00, initrd_size);
    }
    const std::uint8_t* initrd_ptr = reinterpret_cast<const std::uint8_t*>(oz::stest::INITRD_VADDR + boot_info->initrd_offset);

    oz::stest::run_radix64_notification_tests();
    oz::stest::run_sched_daemon_tests(initrd_ptr, initrd_size);

    oz::test::print_summary("STEST");
    oz::test::exit_qemu();
}
