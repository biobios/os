#include "ktest_helpers.hpp"
#include "ipc.hpp"
#include <oz/BootInfo.hpp>
#include <oz/ELF.hpp>

namespace oz::ktest {
namespace {


// =============================================================================
// 0. CapHandle RAII Unit Tests
// =============================================================================
static void run_cap_handle_raii_tests() {
    oz::sys_debug_print("\n\r--- 0. CapHandle RAII Unit Tests ---\n\r");

    // 1. Default & non-owning construction
    {
        oz::CapHandle def_handle;
        bool def_ok = (!def_handle.is_valid() && !def_handle && def_handle.cptr() == 0 && def_handle.cap() == 0);

        std::uint32_t notif_raw = oz::sys_notification_create(oz::CAP_RAM);
        {
            oz::RecvNotificationHandle non_owning(notif_raw, false);
            // Destructor runs without deleting notif_raw
        }
        CapInfo info{};
        bool survive_ok = (oz::sys_cap_identify(notif_raw, &info) == 0);
        oz::sys_cap_delete(notif_raw);

        TEST_REPORT("KTEST", "CapHandle default & non-owning semantics", def_ok && survive_ok);
    }

    // 2. Owning destructor cleanup
    {
        std::uint32_t notif_raw = oz::sys_notification_create(oz::CAP_RAM);
        {
            oz::RecvNotificationHandle owning(notif_raw, true);
            // Destructor deletes notif_raw
        }
        CapInfo info{};
        bool deleted_ok = (oz::sys_cap_identify(notif_raw, &info) != 0);
        TEST_REPORT("KTEST", "CapHandle owning RAII destructor cleanup", deleted_ok);
    }

    // 3. Move construction & source invalidation
    {
        std::uint32_t notif_raw = oz::sys_notification_create(oz::CAP_RAM);
        oz::RecvNotificationHandle h1(notif_raw, true);
        oz::RecvNotificationHandle h2(static_cast<oz::RecvNotificationHandle&&>(h1));

        bool move_ok = (!h1.is_valid() && h1.cptr() == 0 && h2.is_valid() && h2.cptr() == notif_raw);
        h2.reset();
        CapInfo info{};
        bool deleted_ok = (oz::sys_cap_identify(notif_raw, &info) != 0);

        TEST_REPORT("KTEST", "CapHandle move construction & source invalidation", move_ok && deleted_ok);
    }

    // 4. Move assignment & overwritten resource cleanup
    {
        std::uint32_t notif_old = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t notif_new = oz::sys_notification_create(oz::CAP_RAM);

        oz::RecvNotificationHandle h_dest(notif_old, true);
        {
            oz::RecvNotificationHandle h_src(notif_new, true);
            h_dest = static_cast<oz::RecvNotificationHandle&&>(h_src);
        }
        CapInfo info_old{}, info_new{};
        bool old_deleted = (oz::sys_cap_identify(notif_old, &info_old) != 0);
        bool new_alive = (oz::sys_cap_identify(notif_new, &info_new) == 0 && h_dest.cptr() == notif_new);

        h_dest.reset();
        bool new_deleted = (oz::sys_cap_identify(notif_new, &info_new) != 0);

        TEST_REPORT("KTEST", "CapHandle move assignment & overwritten resource cleanup", old_deleted && new_alive && new_deleted);
    }

    // 5. Self move-assignment protection
    {
        std::uint32_t notif_raw = oz::sys_notification_create(oz::CAP_RAM);
        oz::RecvNotificationHandle h(notif_raw, true);
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wself-move"
        h = static_cast<oz::RecvNotificationHandle&&>(h);
#pragma GCC diagnostic pop

        CapInfo info{};
        bool still_valid = (h.cptr() == notif_raw && oz::sys_cap_identify(notif_raw, &info) == 0);
        h.reset();

        TEST_REPORT("KTEST", "CapHandle self move-assignment protection", still_valid);
    }

    // 6. Release semantics
    {
        std::uint32_t notif_raw = oz::sys_notification_create(oz::CAP_RAM);
        std::uint64_t released_cptr = 0;
        {
            oz::RecvNotificationHandle h(notif_raw, true);
            released_cptr = h.release();
        }
        CapInfo info{};
        bool released_ok = (released_cptr == notif_raw && oz::sys_cap_identify(notif_raw, &info) == 0);
        oz::sys_cap_delete(notif_raw);

        TEST_REPORT("KTEST", "CapHandle release ownership semantics", released_ok);
    }

    // 7. Reset self-assignment protection
    {
        std::uint32_t notif_raw = oz::sys_notification_create(oz::CAP_RAM);
        oz::RecvNotificationHandle h(notif_raw, true);
        h.reset(notif_raw, true); // Self-reset with same cptr

        CapInfo info{};
        bool preserved = (h.cptr() == notif_raw && oz::sys_cap_identify(notif_raw, &info) == 0);
        h.reset(0);
        bool deleted = (oz::sys_cap_identify(notif_raw, &info) != 0);

        TEST_REPORT("KTEST", "CapHandle reset self-assignment protection", preserved && deleted);
    }

    // 8. Non-polymorphic 16-byte layout & value-type move upcast cleanup
    {
        static_assert(sizeof(oz::CapHandle) == 16, "CapHandle must be 16 bytes without vptr");
        static_assert(!__is_polymorphic(oz::CapHandle), "CapHandle must be non-polymorphic");
        static_assert(sizeof(oz::RecvNotificationHandle) == sizeof(oz::CapHandle));
        static_assert(sizeof(oz::RecvEndpointHandle) == sizeof(oz::CapHandle));
        static_assert(sizeof(oz::VSpaceHandle) == sizeof(oz::CapHandle));

        std::uint32_t notif_raw = oz::sys_notification_create(oz::CAP_RAM);
        {
            oz::RecvNotificationHandle derived(notif_raw, true);
            oz::CapHandle base_handle(static_cast<oz::CapHandle&&>(derived));
            (void)base_handle;
        }

        CapInfo info{};
        bool deleted_ok = (oz::sys_cap_identify(notif_raw, &info) != 0);
        TEST_REPORT("KTEST", "CapHandle non-virtual 16B layout & move upcast cleanup", deleted_ok);
    }

    // 9. High 64-bit cptr safety (allocator guard)
    {
        oz::CapHandle high_handle(0x100000000ULL, true);
        high_handle.reset();
        TEST_REPORT("KTEST", "CapHandle 64-bit cptr allocator guard", true);
    }

    // 10. Typed handle operations (RecvNotificationHandle::create, SendNotificationHandle::signal, poll)
    {
        auto notif = oz::RecvNotificationHandle::create();
        bool created_ok = notif.is_valid();
        std::uint32_t snd_slot = oz::sys_notification_create_sender(notif.cap());
        oz::SendNotificationHandle sender = oz::SendNotificationHandle::own_root_slot(snd_slot);
        std::int64_t sig_ret = sender.signal(0x999, 0x888);
        std::uint64_t lo = 0, hi = 0;
        std::int64_t poll_ret = notif.poll(&lo, &hi);
        bool ops_ok = (sig_ret == 0 && poll_ret == 0 && lo == 0x999 && hi == 0x888);

        TEST_REPORT("KTEST", "CapHandle typed wrapper functionality", created_ok && ops_ok);
    }

    // 11. root_slot() / cap() depth-12 guard against multi-level CPtr truncation
    {
        oz::CapHandle null_h{};
        oz::CapHandle raw_h = oz::CapHandle::borrow(42);
        oz::CapHandle root_h = oz::CapHandle::borrow_root_slot(300);
        oz::CapHandle multi_h = oz::CapHandle::borrow(oz::encode_cptr(0x12345ULL, 20));
        bool guard_ok = (null_h.root_slot() == 0 && null_h.cap() == 0) &&
                        (raw_h.root_slot() == 42 && raw_h.cap() == 42) &&
                        (root_h.root_slot() == 300 && root_h.cap() == 300) &&
                        (multi_h.root_slot() == oz::INVALID_CAP_ID && multi_h.cap() == oz::INVALID_CAP_ID);
        TEST_REPORT("KTEST", "CapHandle root_slot/cap multi-level CPtr guard", guard_ok);
    }

    // 12. ServerContext::get_payload<T>() returns trivially-copyable value via memcpy
    {
        oz::ipc::ServerContext ctx{};
        oz::ipc::PageFaultMessage expected{0xDEAD0000ULL, 0x06ULL, 0x401234ULL, 0x7000FFF0ULL};
        std::memcpy(ctx.data, &expected, sizeof(expected));
        auto got = ctx.get_payload<oz::ipc::PageFaultMessage>();
        bool payload_ok = (got.fault_vaddr == expected.fault_vaddr &&
                           got.error_code == expected.error_code &&
                           got.fault_rip == expected.fault_rip &&
                           got.fault_rsp == expected.fault_rsp);
        TEST_REPORT("KTEST", "ServerContext::get_payload value-copy integrity", payload_ok);
    }
}

REGISTER_TEST_SUITE("cap/cap_handle_raii", run_cap_handle_raii_tests);


// =============================================================================
// 1. Capability Semantics Tests
// =============================================================================
static void run_capability_semantics_tests() {
    oz::sys_debug_print("\n\r--- 1. Capability Semantics Tests ---\n\r");

    // Test Relocation semantics (Copy + Delete, and removed Move/Mutate/Swap opcodes return SYS_ERR_INVALID)
    std::uint32_t t_ep0 = 0, t_ep1 = 0;
    if (oz::sys_endpoint_create(oz::CAP_RAM, &t_ep0, &t_ep1)) {
        if (oz::sys_cap_copy(50, t_ep0, static_cast<std::uint32_t>(oz::CapRights::ALL.raw())) == 0 &&
            oz::sys_cap_delete(t_ep0) == 0) {
            bool source_invalidated = (oz::sys_cap_delete(t_ep0) != 0);
            bool dest_deleted = (oz::sys_cap_delete(50) == 0);
            std::int64_t mv_err = oz::sys_invoke(oz::CPTR_ROOT, 3ULL, oz::to_root_cptr(50), oz::to_root_cptr(t_ep1));
            std::int64_t mu_err = oz::sys_invoke(oz::CPTR_ROOT, 4ULL, oz::to_root_cptr(50), oz::to_root_cptr(t_ep1), 0);
            std::int64_t sw_err = oz::sys_invoke(oz::CPTR_ROOT, 7ULL, oz::to_root_cptr(50), oz::to_root_cptr(t_ep1));
            bool ops_removed = (mv_err == oz::SYS_ERR_INVALID && mu_err == oz::SYS_ERR_INVALID && sw_err == oz::SYS_ERR_INVALID);
            TEST_REPORT("KTEST", "Capability Copy+Delete relocation & Move/Mutate/Swap abolished",
                        source_invalidated && dest_deleted && ops_removed);
        } else {
            TEST_REPORT("KTEST", "Capability Copy+Delete relocation & Move/Mutate/Swap abolished", false);
        }
        oz::sys_cap_delete(t_ep1);
    } else {
        TEST_REPORT("KTEST", "Capability Copy+Delete relocation (channel create)", false);
    }

    // Test IOPort duplication (now DUPLICATE-capable) & non-DUPLICATE rejection
    {
        std::uint32_t io_dup = oz::sys_cap_mint(oz::CAP_ROOT_IOPORT, static_cast<std::uint32_t>(oz::CapRights::ALL));
        bool io_dup_ok = (io_dup != oz::INVALID_CAP_ID);
        if (io_dup_ok) oz::sys_cap_delete(io_dup);

        auto no_dup_r = oz::CapRights::for_frame(oz::SlotRights::REVOKE, oz::CommRights::NONE,
                                                 oz::ObjectRights::Memory::READ);
        std::uint32_t f_tmp = oz::sys_frame_alloc(oz::CAP_RAM, 1);
        std::uint32_t f_nodup = oz::sys_cap_mint(f_tmp, static_cast<std::uint32_t>(no_dup_r.raw()));
        std::uint32_t dup_reject = (f_nodup != oz::INVALID_CAP_ID)
            ? oz::sys_cap_mint(f_nodup, static_cast<std::uint32_t>(oz::CapRights::ALL))
            : oz::INVALID_CAP_ID;
        bool non_dup_rejected = (f_nodup != oz::INVALID_CAP_ID && dup_reject == oz::INVALID_CAP_ID);
        if (dup_reject != oz::INVALID_CAP_ID) oz::sys_cap_delete(dup_reject);
        if (f_nodup != oz::INVALID_CAP_ID) oz::sys_cap_delete(f_nodup);
        if (f_tmp != oz::INVALID_CAP_ID) oz::sys_cap_delete(f_tmp);

        TEST_REPORT("KTEST", "IOPort DUPLICATE support & non-DUPLICATE mint rejection", io_dup_ok && non_dup_rejected);
    }

    // Test C++ RAII LinearCap
    {
        std::uint32_t r_ep0 = 0, r_ep1 = 0;
        if (oz::sys_endpoint_create(oz::CAP_RAM, &r_ep0, &r_ep1)) {
            oz::LinearCap<> linear1(r_ep0);
            oz::LinearCap<> linear2 = static_cast<oz::LinearCap<>&&>(linear1);
            if (!linear1.isValid() && linear2.isValid()) {
                bool moved = linear2.moveTo(51);
                TEST_REPORT("KTEST", "C++ LinearCap RAII move", moved);
            } else {
                TEST_REPORT("KTEST", "C++ LinearCap RAII move", false);
            }
            oz::sys_cap_delete(r_ep1);
        }
    }
    // linear2 went out of scope, slot 51 should be deleted automatically
    TEST_REPORT("KTEST", "C++ LinearCap RAII destructor cleanup", oz::sys_cap_delete(51) != 0);

    // Test ScopedCap reset & double free prevention
    {
        std::uint32_t r_ep0 = 0, r_ep1 = 0;
        if (oz::sys_endpoint_create(oz::CAP_RAM, &r_ep0, &r_ep1)) {
            oz::ScopedCap<> scoped(r_ep0);
            scoped.reset();
            TEST_REPORT("KTEST", "ScopedCap reset idempotency & double free prevention", !scoped.isValid() && oz::sys_cap_delete(r_ep0) != 0);
            oz::sys_cap_delete(r_ep1);
        }
    }

    // Test Notification Object & Bound Notification
    std::uint32_t notif_cap = oz::sys_notification_create(oz::CAP_RAM);
    if (notif_cap != oz::INVALID_CAP_ID) {
        TEST_REPORT("KTEST", "Notification creation", true);

        // Test manual signal and poll
        ktest_notif_signal(notif_cap, 0x42);
        std::uint64_t polled_bits = 0;
        bool sig_poll_ok = (oz::sys_notification_poll(notif_cap, &polled_bits) == 0 && polled_bits == 0x42);
        TEST_REPORT("KTEST", "Notification signal & poll", sig_poll_ok);

        // Test Bound Notification with Channel (deleting client cap must NOT fire bound_notif; Issue 0135)
        std::uint32_t b_ep0 = 0, b_ep1 = 0;
        if (oz::sys_endpoint_create(oz::CAP_RAM, &b_ep0, &b_ep1)) {
            if (ktest_bind_ep_notif(b_ep1, notif_cap, 0x100) == 0) {
                oz::sys_cap_delete(b_ep0);

                std::uint64_t close_bits = 0;
                bool no_implicit_notif = (oz::sys_notification_poll(notif_cap, &close_bits) == oz::SYS_ERR_WOULDBLOCK);
                TEST_REPORT("KTEST", "Bound Notification does NOT fire on client cap Delete", no_implicit_notif);
            } else {
                TEST_REPORT("KTEST", "Bound Notification binding", false);
            }
            oz::sys_cap_delete(b_ep1);
        }
        oz::sys_cap_delete(notif_cap);
    } else {
        TEST_REPORT("KTEST", "Notification creation", false);
    }

    // Test Rights and Boundary Checks
    {
        // 1. Delete on invalid slot must fail
        bool del_inv = (oz::sys_cap_delete(99999) != 0);
        TEST_REPORT("KTEST", "sys_cap_delete on non-existent slot rejected", del_inv);

        // 2. Privilege escalation prevention on mint & SendEndpoint message without WRITE
        std::uint32_t ro_ep0 = 0, ro_ep1 = 0;
        if (oz::sys_endpoint_create(oz::CAP_RAM, &ro_ep0, &ro_ep1,
                                   oz::ChannelMode::CALL_NONBLOCK, oz::ChannelMode::BLOCKING)) {
            std::uint32_t ro_cap = oz::sys_cap_mint(ro_ep0, oz::CapRights::for_endpoint(oz::SlotRights::NONE, oz::CommRights::NONE).raw());
            if (ro_cap != oz::INVALID_CAP_ID) {
                std::uint32_t escalated = oz::sys_cap_mint(ro_cap, static_cast<std::uint32_t>(oz::CapRights::ALL));
                TEST_REPORT("KTEST", "Cap privilege escalation rejected on mint", escalated == oz::INVALID_CAP_ID);
                if (escalated != oz::INVALID_CAP_ID) {
                    oz::sys_cap_delete(escalated);
                }
                // Message-only Call on SendEndpoint without WRITE/GRANT proceeds past permission check (WOULDBLOCK)
                std::uint64_t msg_rax = oz::pack_ipc_ctrl(oz::Syscall::Call, true);
                auto msg_res = oz::sys_invoke_ipc(msg_rax, ro_cap, 1, 2, 3, 4, 5);
                bool msg_allowed = (msg_res.code == oz::SYS_ERR_WOULDBLOCK);
                TEST_REPORT("KTEST", "SendEndpoint Call without WRITE/GRANT allows message-only Call", msg_allowed);

                oz::sys_cap_delete(ro_cap);
            }
            oz::sys_cap_delete(ro_ep0);
            oz::sys_cap_delete(ro_ep1);
        }

        // 3. sys_cap_revoke preserves caller's slot while revoking copies
        std::uint32_t orig_notif = oz::sys_notification_create(oz::CAP_RAM);
        if (orig_notif != oz::INVALID_CAP_ID) {
            std::uint32_t copied_notif = oz::sys_cap_mint(orig_notif, static_cast<std::uint32_t>(oz::CapRights::ALL));
            if (copied_notif != oz::INVALID_CAP_ID) {
                int revoke_res = oz::sys_cap_revoke(orig_notif);

                // orig_notif should still be valid
                int sig_res = ktest_notif_signal(orig_notif, 0xAA);
                std::uint64_t val = 0;
                int poll_res = oz::sys_notification_poll(orig_notif, &val);
                bool orig_valid = (revoke_res == 0 && sig_res == 0 && poll_res == 0 && val == 0xAA);

                // copied_notif should be invalidated
                bool copied_invalid = (ktest_notif_signal(copied_notif, 0xBB) != 0) &&
                                      (oz::sys_cap_delete(copied_notif) != 0);

                // orig_notif deletion should succeed
                bool orig_del_ok = (oz::sys_cap_delete(orig_notif) == 0);

                TEST_REPORT("KTEST", "sys_cap_revoke preserves caller and revokes copies",
                            orig_valid && copied_invalid && orig_del_ok);
            } else {
                TEST_REPORT("KTEST", "sys_cap_revoke preserves caller and revokes copies", false);
                oz::sys_cap_delete(orig_notif);
            }
        } else {
            TEST_REPORT("KTEST", "sys_cap_revoke preserves caller and revokes copies", false);
        }
    }

    // 8. Unified receiver.derive Architecture & 3-Tier Rights Framework Tests
    // (a) Pattern A: CNode derive (CNodeOp::Derive) & RecvEndpoint create/derive sender
    {
        std::uint32_t ep0 = oz::g_slot_allocator.allocate_one();
        std::uint32_t ep1 = oz::g_slot_allocator.allocate_one();
        clear_slot(ep0);
        clear_slot(ep1);
        if (oz::sys_endpoint_create(oz::CAP_RAM, oz::CAP_SELF_CSPACE, ep0, oz::CAP_SELF_CSPACE, ep1) == 0) {
            std::uint32_t ep_derived = oz::g_slot_allocator.allocate_one();
            clear_slot(ep_derived);

            // Derive ep_derived with reduced rights (transparent badge copy)
            oz::CapRights send_rights = oz::CapRights::for_endpoint(
                oz::SlotRights::DUPLICATE | oz::SlotRights::REVOKE, oz::CommRights::GRANT);
            int derive_res = oz::sys_cnode_derive(ep0, ep_derived, static_cast<std::uint32_t>(send_rights));
            bool derive_ok = (derive_res == 0);

            // Create badged send endpoint from recv endpoint ep1
            std::uint32_t ep_badged = oz::g_slot_allocator.allocate_one();
            clear_slot(ep_badged);
            int create_sender_res = oz::sys_recv_endpoint_create_sender(ep1, ep_badged, send_rights, 0xbeef);
            bool create_sender_ok = (create_sender_res == 0);

            // Derive send endpoint with sub-badge from ep_badged
            std::uint32_t ep_subbadged = oz::g_slot_allocator.allocate_one();
            clear_slot(ep_subbadged);
            int derive_sender_res = oz::sys_recv_endpoint_derive_sender(ep1, ep_badged, ep_subbadged, send_rights, 0xbeef01);
            bool derive_sender_ok = (derive_sender_res == 0);

            // Clean up
            oz::sys_cap_delete(ep_subbadged);
            oz::sys_cap_delete(ep_badged);
            oz::sys_cap_delete(ep_derived);
            oz::sys_cap_delete(ep0);
            oz::sys_cap_delete(ep1);

            TEST_REPORT("KTEST", "Derive Pattern A: CNode derive & RecvEndpoint create/derive sender",
                        derive_ok && create_sender_ok && derive_sender_ok);
        } else {
            TEST_REPORT("KTEST", "Derive Pattern A: CNode derive & RecvEndpoint create/derive sender", false);
        }
    }

    // (b) Pattern B: Object derive (FrameOp::Derive) with Authority & Lifecycle separation
    {
        std::uint32_t f1 = oz::sys_frame_alloc(oz::CAP_RAM, 1);
        std::uint32_t f2 = oz::sys_frame_alloc(oz::CAP_RAM, 1);
        if (f1 != oz::INVALID_CAP_ID && f2 != oz::INVALID_CAP_ID) {
            std::uint32_t f1_ro = oz::g_slot_allocator.allocate_one();
            clear_slot(f1_ro);

            // Valid Pattern B: receiver is f1, parent is f1, rights reduced to READ
            auto ro_rights = oz::CapRights::for_frame(oz::SlotRights::ALL, oz::CommRights::ALL, oz::ObjectRights::Memory::READ);
            int res_valid = oz::sys_cap_derive(f1, f1, f1_ro, static_cast<std::uint32_t>(ro_rights));
            bool valid_ok = (res_valid == 0);
            bool phys_match = (oz::sys_frame_phys_addr(f1_ro) == oz::sys_frame_phys_addr(f1));

            // Invalid Pattern B: receiver is f1, parent is f2 (different kernel objects) -> rejected
            std::uint32_t f_mismatch = oz::g_slot_allocator.allocate_one();
            clear_slot(f_mismatch);
            int res_mismatch = oz::sys_cap_derive(f1, f2, f_mismatch, static_cast<std::uint32_t>(ro_rights));
            bool mismatch_rejected = (res_mismatch != 0);

            oz::sys_cap_delete(f_mismatch);
            oz::sys_cap_delete(f1_ro);
            oz::sys_cap_delete(f1);
            oz::sys_cap_delete(f2);

            TEST_REPORT("KTEST", "Derive Pattern B: Object derive Authority/Lifecycle separation",
                        valid_ok && phys_match && mismatch_rejected);
        } else {
            TEST_REPORT("KTEST", "Derive Pattern B: Object derive Authority/Lifecycle separation", false);
        }
    }

    // (c) RAM Derive with rights attenuation (drop ObjectRights::Ram::RESET)
    {
        std::uint32_t ram_slice = oz::sys_ram_slice(oz::CAP_RAM, 4);
        std::uint32_t ram_ro_slot = oz::g_slot_allocator.allocate_one();
        clear_slot(ram_ro_slot);
        auto no_reset = oz::CapRights::for_ram(
            oz::SlotRights::ALL, oz::CommRights::ALL,
            oz::ObjectRights::Ram::RETYPE | oz::ObjectRights::Ram::SLICE);
        int ram_derive = (ram_slice != oz::INVALID_CAP_ID)
            ? oz::sys_cap_derive(ram_slice, ram_slice, ram_ro_slot, static_cast<std::uint32_t>(no_reset.raw()))
            : -1;
        int reset_denied = (ram_derive == 0) ? oz::sys_ram_reset(ram_ro_slot) : 0;
        std::uint32_t f_from_ro = (ram_derive == 0) ? oz::sys_frame_alloc(ram_ro_slot, 1) : oz::INVALID_CAP_ID;
        bool ok = (ram_derive == 0 && reset_denied == oz::SYS_ERR_PERM && f_from_ro != oz::INVALID_CAP_ID);
        if (f_from_ro != oz::INVALID_CAP_ID) oz::sys_cap_delete(f_from_ro);
        oz::sys_cap_delete(ram_ro_slot);
        if (ram_slice != oz::INVALID_CAP_ID) oz::sys_cap_delete(ram_slice);
        TEST_REPORT("KTEST", "Derive: RAM rights attenuation (RETYPE works, RESET denied)", ok);
    }

    // (c2) RamOp::Retype grants SlotRights::REVOKE on fresh objects while preserving CommRights
    //      attenuation and keeping RamOp::Slice non-escalating.
    {
        std::uint32_t ram_parent = oz::sys_ram_slice(oz::CAP_RAM, 8);
        std::uint32_t ram_restricted = oz::g_slot_allocator.allocate_one();
        clear_slot(ram_restricted);
        auto restricted_rights = oz::CapRights::for_ram(
            oz::SlotRights::DUPLICATE,
            oz::CommRights::GRANT,
            oz::ObjectRights::Ram::RETYPE | oz::ObjectRights::Ram::SLICE);
        int derive_res = (ram_parent != oz::INVALID_CAP_ID)
            ? oz::sys_cap_derive(ram_parent, ram_parent, ram_restricted,
                                 static_cast<std::uint32_t>(restricted_rights.raw()))
            : -1;

        std::uint32_t sliced_child = (derive_res == 0) ? oz::sys_ram_slice(ram_restricted, 1) : oz::INVALID_CAP_ID;
        CapInfo sliced_info{};
        bool slice_no_escalation = false;
        if (sliced_child != oz::INVALID_CAP_ID && oz::sys_cap_identify(sliced_child, &sliced_info) == 0) {
            auto sr = oz::CapRights::from_raw(sliced_info.rights);
            slice_no_escalation = !sr.has(oz::SlotRights::REVOKE) &&
                                  !sr.has_object(oz::ObjectRights::Ram::RESET) &&
                                  sr.has(oz::SlotRights::DUPLICATE) &&
                                  sr.has(oz::CommRights::GRANT) &&
                                  !sr.has(oz::CommRights::GRANT_REPLY);
        }

        std::uint32_t recv_ep = (derive_res == 0)
            ? oz::sys_ram_retype(ram_restricted, oz::CapType::RecvEndpoint, 0)
            : oz::INVALID_CAP_ID;
        CapInfo recv_info{};
        std::uint32_t send_ep = oz::g_slot_allocator.allocate_one();
        clear_slot(send_ep);
        bool recv_ok = false;
        if (recv_ep != oz::INVALID_CAP_ID && oz::sys_cap_identify(recv_ep, &recv_info) == 0) {
            auto rr = oz::CapRights::from_raw(recv_info.rights);
            auto send_rights = oz::CapRights::for_endpoint(
                oz::SlotRights::DUPLICATE | oz::SlotRights::REVOKE, oz::CommRights::GRANT);
            recv_ok = rr.has(oz::SlotRights::REVOKE) &&
                      rr.has(oz::SlotRights::DUPLICATE) &&
                      rr.has(oz::CommRights::GRANT) &&
                      !rr.has(oz::CommRights::GRANT_REPLY) &&
                      (oz::sys_recv_endpoint_create_sender(recv_ep, send_ep, send_rights, 0x42) == 0);
        }

        std::uint32_t sched_node = (derive_res == 0)
            ? oz::sys_ram_retype(ram_restricted, oz::CapType::SchedNode, 0)
            : oz::INVALID_CAP_ID;
        CapInfo sched_info{};
        bool sched_ok = false;
        if (sched_node != oz::INVALID_CAP_ID && oz::sys_cap_identify(sched_node, &sched_info) == 0) {
            auto snr = oz::CapRights::from_raw(sched_info.rights);
            sched_ok = snr.has(oz::SlotRights::REVOKE) &&
                       snr.has(oz::SlotRights::DUPLICATE) &&
                       snr.has(oz::CommRights::GRANT) &&
                       !snr.has(oz::CommRights::GRANT_REPLY);
        }

        oz::sys_cap_delete(send_ep);
        if (recv_ep != oz::INVALID_CAP_ID) oz::sys_cap_delete(recv_ep);
        if (sched_node != oz::INVALID_CAP_ID) oz::sys_cap_delete(sched_node);
        if (sliced_child != oz::INVALID_CAP_ID) oz::sys_cap_delete(sliced_child);
        oz::sys_cap_delete(ram_restricted);
        if (ram_parent != oz::INVALID_CAP_ID) oz::sys_cap_delete(ram_parent);

        TEST_REPORT("KTEST",
                    "Retype: Fresh objects gain SlotRights::REVOKE while preserving CommRights and Slice non-escalation",
                    derive_res == 0 && slice_no_escalation && recv_ok && sched_ok);
    }

    // (d) Badge rejection on non-badge object (Frame)
    {
        std::uint32_t f = oz::sys_frame_alloc(oz::CAP_RAM, 1);
        if (f != oz::INVALID_CAP_ID) {
            std::uint32_t f_badge = oz::g_slot_allocator.allocate_one();
            clear_slot(f_badge);
            int badge_res = oz::sys_cap_derive(f, f, f_badge, static_cast<std::uint32_t>(oz::CapRights::ALL), 0x1234);
            TEST_REPORT("KTEST", "Derive: Badge rejected on non-badge object", badge_res != 0);
            oz::sys_cap_delete(f_badge);
            oz::sys_cap_delete(f);
        } else {
            TEST_REPORT("KTEST", "Derive: Badge rejected on non-badge object", false);
        }
    }

    // (e) Leaf capability derivation rejection (lacking DUPLICATE)
    {
        std::uint32_t f = oz::sys_frame_alloc(oz::CAP_RAM, 1);
        if (f != oz::INVALID_CAP_ID) {
            std::uint32_t f_leaf = oz::g_slot_allocator.allocate_one();
            clear_slot(f_leaf);

            // Derive leaf cap: SlotRights has REVOKE, but NOT DUPLICATE
            auto leaf_rights = oz::CapRights::for_frame(oz::SlotRights::REVOKE,
                                                        oz::CommRights::ALL,
                                                        oz::ObjectRights::Memory::ALL);
            int leaf_res = oz::sys_cap_derive(f, f, f_leaf, static_cast<std::uint32_t>(leaf_rights));
            bool leaf_created = (leaf_res == 0);

            // Attempting to derive from f_leaf must be rejected
            std::uint32_t f_from_leaf = oz::g_slot_allocator.allocate_one();
            clear_slot(f_from_leaf);
            int derive_leaf_res = oz::sys_cap_derive(f_leaf, f_leaf, f_from_leaf, static_cast<std::uint32_t>(leaf_rights));
            bool derive_leaf_rejected = (derive_leaf_res != 0);

            oz::sys_cap_delete(f_from_leaf);
            oz::sys_cap_delete(f_leaf);
            oz::sys_cap_delete(f);

            TEST_REPORT("KTEST", "Derive: Leaf capability derivation rejection",
                        leaf_created && derive_leaf_rejected);
        } else {
            TEST_REPORT("KTEST", "Derive: Leaf capability derivation rejection", false);
        }
    }
}

REGISTER_TEST_SUITE("cap/capability_semantics", run_capability_semantics_tests);


// =============================================================================
// 5. Capability Lifecycle New Spec Tests (Phase 6)
// =============================================================================
static volatile bool g_lazy_ipc_cancelled = false;
static std::uint32_t g_lazy_ipc_ep = 0;
static std::uint32_t g_lazy_transferred_cap = 0;

static void test_lazy_ipc_sender_thread() {
    oz::IPCMessage req{};
    oz::IPCMessage rep{};
    req.data[0] = 0x8888;
    req.has_cap = true;
    req.transferred_cap = g_lazy_transferred_cap;
    bool call_ok = oz::sys_call(g_lazy_ipc_ep, &req, &rep);
    if (!call_ok) {
        g_lazy_ipc_cancelled = true;
    }
    while (true) {
        __asm__ volatile("pause");
    }
}

static volatile bool g_self_destruct_ran = false;
static volatile bool g_self_destruct_cspace_survived = false;
static void test_self_destruct_thread() {
    g_self_destruct_ran = true;
    // 1. Delete own CSpaceCap: thread should survive and continue execution in user mode
    int del_res = oz::sys_cap_delete(oz::CAP_SELF_CSPACE);
    // After CSpaceCap is deleted, further cap syscalls return error because slot is null!
    int res = oz::sys_cap_delete(oz::CAP_SELF_CSPACE);
    if (del_res == 0 && res != 0) {
        g_self_destruct_cspace_survived = true;
    }
    oz::sys_sched_node_exit(0);
}

static volatile bool g_tcb_destruct_ran = false;
static std::uint32_t g_tcb_self_destruct_ut = 0;
static void test_tcb_self_destruct_thread() {
    g_tcb_destruct_ran = true;
    // Reset the RAM containing our own TCB!
    oz::sys_ram_reset(g_tcb_self_destruct_ut);
    // Should never reach here because TCB was destroyed and abandonCurrentContextTo executed!
    while (true) {
        __asm__ volatile("pause");
    }
}

static volatile bool g_drop_server_ran = false;
static oz::IPCMessage g_drop_server_recv_msg{};
static std::uint32_t g_drop_server_ep = 0;
static void test_drop_on_fail_server_thread() {
    g_drop_server_ran = true;
    // IPC_RECV_SLOT_NONE で受信待機（受取先スロット未指定 / 拒否）
    oz::sys_reply_and_recv(g_drop_server_ep, nullptr, &g_drop_server_recv_msg, 0, oz::IPC_RECV_SLOT_NONE);
    // クライアントへ返信
    oz::IPCMessage rep{};
    rep.data[0] = 0xABCD;
    oz::sys_reply_and_recv(0, &rep, nullptr);
    while (true) {
        __asm__ volatile("pause");
    }
}

static std::uint32_t g_4b_irq_notif = 0;
static std::uint32_t g_4b_last_irq_cap = 0;
static std::uint32_t g_4b_sched_irq_cap = 0;
static volatile bool g_4b_entered = false;
static volatile bool g_4b_survived_irq_del = false;
static volatile bool g_4b_after_del = false;
static volatile int g_4b_del_res = -1;

static void irq_refcount_4b_worker() {
    std::uint64_t lo = 0;
    if (oz::sys_notification_wait(g_4b_irq_notif, &lo) == 0 && lo == 0x11ULL) {
        g_4b_entered = true;
        // Deleting IRQHandler cap must NOT pop the active IRQ domain (Issue 0135)
        int del_irq = oz::sys_cap_delete(g_4b_last_irq_cap);
        g_4b_survived_irq_del = (del_irq == 0);
        // Revoking the bound SchedNode cap pops V_IRQ -> h_sched cleanly
        g_4b_del_res = oz::sys_cap_revoke(g_4b_sched_irq_cap);
        g_4b_after_del = true;
    }
    worker_exit();
}

static void run_capability_lifecycle_new_spec_tests() {
    oz::sys_debug_print("\n\r--- 5. Capability Lifecycle New Spec Tests (Phase 6) ---\n\r");

    // 1. Hierarchical CDT & Reparenting
    {
        std::uint32_t ut_child = oz::sys_ram_slice(oz::CAP_RAM, 16);
        if (ut_child != oz::INVALID_CAP_ID) {
            std::uint32_t notif_child = oz::sys_notification_create(ut_child);
            if (notif_child != oz::INVALID_CAP_ID) {
                std::uint32_t notif_copy = oz::sys_cap_mint(notif_child, static_cast<std::uint32_t>(oz::CapRights::ALL));
                if (notif_copy != oz::INVALID_CAP_ID) {
                    // Delete intermediate node (notif_child)
                    // notif_copy should be reparented to ut_child's slab/ram tree and remain functional
                    int del_res = oz::sys_cap_delete(notif_child);
                    ktest_notif_signal(notif_copy, 0x123);
                    std::uint64_t polled = 0;
                    int poll_res = oz::sys_notification_poll(notif_copy, &polled);
                    bool reparent_ok = (del_res == 0 && poll_res == 0 && polled == 0x123);

                    // Reset root RAM of subtree (ut_child) -> notif_copy must be pruned
                    oz::sys_ram_reset(ut_child);
                    bool pruned_ok = (ktest_notif_signal(notif_copy, 0x456) != 0);

                    TEST_REPORT("KTEST", "Hierarchical CDT reparenting & subtree reset", reparent_ok && pruned_ok);
                } else {
                    TEST_REPORT("KTEST", "Hierarchical CDT reparenting & subtree reset", false);
                    oz::sys_cap_delete(notif_child);
                }
            } else {
                TEST_REPORT("KTEST", "Hierarchical CDT reparenting & subtree reset", false);
            }
            oz::sys_cap_delete(ut_child);
        } else {
            TEST_REPORT("KTEST", "Hierarchical CDT reparenting & subtree reset", false);
        }
    }

    // 2. RAM Linear Allocation & Explicit Reset
    {
        std::uint32_t u_test = oz::sys_ram_slice(oz::CAP_RAM, 16);
        if (u_test != oz::INVALID_CAP_ID) {
            std::uint64_t tot_b = 0, rem_b = 0, rem_p = 0;
            int info1_ok = oz::sys_ram_get_info(u_test, &tot_b, &rem_b, &rem_p);

            // RAM handles are copyable/derivable now
            std::uint32_t dup = oz::sys_cap_mint(u_test, static_cast<std::uint32_t>(oz::CapRights::ALL));
            bool copy_ok = (dup != oz::INVALID_CAP_ID);
            if (copy_ok) oz::sys_cap_delete(dup);

            // Allocate 16 pages of frames (64KB total)
            std::uint32_t frames[16];
            bool alloc_ok = true;
            for (int i = 0; i < 16; ++i) {
                frames[i] = oz::sys_frame_alloc(u_test, 1);
                if (frames[i] == oz::INVALID_CAP_ID) {
                    alloc_ok = false;
                }
            }
            std::uint64_t rem_full_b = 999, rem_full_p = 999;
            oz::sys_ram_get_info(u_test, nullptr, &rem_full_b, &rem_full_p);

            // 17th allocation must fail
            std::uint32_t overflow_frame = oz::sys_frame_alloc(u_test, 1);
            bool overflow_ok = (overflow_frame == oz::INVALID_CAP_ID);

            // Deleting individual frames keeps bump watermark until explicit RAM::Reset
            for (int i = 0; i < 16; ++i) {
                if (frames[i] != oz::INVALID_CAP_ID) {
                    oz::sys_cap_delete(frames[i]);
                }
            }
            bool no_auto_reset = (oz::sys_frame_alloc(u_test, 1) == oz::INVALID_CAP_ID);

            // Explicit RAM::Reset restores full capacity
            int reset_res = oz::sys_ram_reset(u_test);
            std::uint64_t rem_after_b = 0, rem_after_p = 0;
            oz::sys_ram_get_info(u_test, nullptr, &rem_after_b, &rem_after_p);

            std::uint32_t re_frame = oz::sys_frame_alloc(u_test, 1);
            bool recovered_ok = (re_frame != oz::INVALID_CAP_ID);
            if (re_frame != oz::INVALID_CAP_ID) {
                oz::sys_cap_delete(re_frame);
            }

            TEST_REPORT("KTEST", "RAM linear allocation, GetInfo & explicit Reset",
                        info1_ok == 0 && tot_b == 16uz * 4096 && rem_b == 16uz * 4096 && rem_p == 16 &&
                        copy_ok && alloc_ok &&
                        rem_full_b == 0 && rem_full_p == 0 && overflow_ok && no_auto_reset &&
                        reset_res == 0 && rem_after_b == 16uz * 4096 && rem_after_p == 16 &&
                        recovered_ok);
            oz::sys_cap_delete(u_test);
        } else {
            TEST_REPORT("KTEST", "RAM linear allocation, GetInfo & explicit Reset", false);
        }
    }

    // 3. Frame Mapping Lifecycle: Copy+Delete preserves mapping; Unmap / Revoke unmaps
    {
        std::uint32_t f = oz::sys_frame_alloc(oz::CAP_RAM, 1);
        std::uint32_t f_copy = (f != oz::INVALID_CAP_ID)
            ? oz::sys_cap_mint(f, static_cast<std::uint32_t>(oz::CapRights::ALL))
            : oz::INVALID_CAP_ID;
        if (f != oz::INVALID_CAP_ID && f_copy != oz::INVALID_CAP_ID) {
            constexpr std::uint64_t TEST_VA = 0x600050000000ULL;
            int map_res = oz::sys_vspace_map_with_pagetables(
                oz::CAP_SELF_VSPACE, oz::CAP_RAM, f, TEST_VA, 0x01, 4096);
            if (map_res == 0) {
                *reinterpret_cast<volatile std::uint64_t*>(TEST_VA) = 0xDEADBEEFCAFEBABEULL;
                bool read_ok = (*reinterpret_cast<volatile std::uint64_t*>(TEST_VA) == 0xDEADBEEFCAFEBABEULL);

                // Delete f after mapping -> shadow slot reparents, mapping MUST remain active!
                int del_res = oz::sys_cap_delete(f);
                bool persisted_after_del = (*reinterpret_cast<volatile std::uint64_t*>(TEST_VA) == 0xDEADBEEFCAFEBABEULL);

                // Explicit unmap works without original slot ID; second unmap fails
                int unmap1 = oz::sys_vspace_unmap(oz::CAP_SELF_VSPACE, TEST_VA);
                int unmap2 = oz::sys_vspace_unmap(oz::CAP_SELF_VSPACE, TEST_VA);

                // Remap via f_copy then Revoke(f_copy) -> automatically unmaps shadow slot!
                int map_res2 = oz::sys_vspace_map_with_pagetables(
                    oz::CAP_SELF_VSPACE, oz::CAP_RAM, f_copy, TEST_VA, 0x01, 4096);
                int rev_res = oz::sys_cap_revoke(f_copy);
                int unmap_after_rev = oz::sys_vspace_unmap(oz::CAP_SELF_VSPACE, TEST_VA);
                oz::sys_cap_delete(f_copy);

                TEST_REPORT("KTEST", "Frame mapping preserved on Copy+Delete, cleared on Unmap/Revoke",
                            read_ok && del_res == 0 && persisted_after_del &&
                            unmap1 == 0 && unmap2 != 0 && map_res2 == 0 && rev_res == 0 && unmap_after_rev != 0);
            } else {
                TEST_REPORT("KTEST", "Frame mapping preserved on Copy+Delete, cleared on Unmap/Revoke", false);
                oz::sys_cap_delete(f_copy);
                oz::sys_cap_delete(f);
            }
        } else {
            TEST_REPORT("KTEST", "Frame mapping preserved on Copy+Delete, cleared on Unmap/Revoke", false);
            if (f_copy != oz::INVALID_CAP_ID) oz::sys_cap_delete(f_copy);
            if (f != oz::INVALID_CAP_ID) oz::sys_cap_delete(f);
        }
    }

    // 4. Inline Caps & CSpace Teardown
    {
        std::uint32_t cs = oz::sys_cspace_create(oz::CAP_RAM);
        if (cs != oz::INVALID_CAP_ID) {
            // Create child IOPort inside child CSpace (Copy + Delete relocation)
            std::uint32_t io_child = oz::sys_ioport_create(oz::CAP_ROOT_IOPORT, oz::CAP_RAM, 0x3F8, 8);
            bool io_created = (io_child != oz::INVALID_CAP_ID);
            if (io_created) {
                oz::sys_cspace_cap_insert(cs, 10, io_child, static_cast<std::uint32_t>(oz::CapRights::ALL.raw()));
                oz::sys_cap_delete(io_child);
            }

            // Copy IRQHandler for vector 0x48 inside child CSpace (Copy + Delete relocation)
            std::uint32_t irq_h = ktest_get_bsp_irq(0x48);
            bool irq_created = (irq_h != oz::INVALID_CAP_ID);
            if (irq_created) {
                oz::sys_cspace_cap_insert(cs, 11, irq_h, static_cast<std::uint32_t>(oz::CapRights::ALL.raw()));
                oz::sys_cap_delete(irq_h);
            }

            // Tear down entire child CSpace: must reverse-unbind and free without panic or leak
            int cs_del = oz::sys_cap_delete(cs);

            // Verify BSP CpuCore still provides vector 0x48 and can create/configure again cleanly
            std::uint32_t irq_h2 = ktest_get_bsp_irq(0x48);
            bool irq_recreated = (irq_h2 != oz::INVALID_CAP_ID);
            if (irq_recreated) {
                oz::sys_cap_delete(irq_h2);
            }

            TEST_REPORT("KTEST", "Inline caps & CSpace teardown reverse cleanup",
                        io_created && irq_created && cs_del == 0 && irq_recreated);
        } else {
            TEST_REPORT("KTEST", "Inline caps & CSpace teardown reverse cleanup", false);
        }
    }

    // 4b. IRQHandler Delete does not pop active IRQ domain; Revoke of bound SchedNode cap pops cleanly (Issue 0135)
    {
        std::uint32_t irq_h1 = ktest_get_bsp_irq(0x49);
        std::uint32_t irq_h2 = oz::g_slot_allocator.allocate_one();
        std::uint32_t tmp_slot = oz::g_slot_allocator.allocate_one();
        std::uint32_t test_n = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t budget_n = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t h_doorbell = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t h_sched = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t h_sched_irq = oz::sys_cap_mint(h_sched, oz::CapRights::ALL.raw());
        std::uint32_t h_tcb = oz::sys_tcb_create(oz::CAP_RAM);
        std::uint32_t h_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
        oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, h_stack, 0x700F80000000ULL, 0x03, 16384);
        ktest_tcb_configure(h_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                            reinterpret_cast<std::uint64_t>(irq_refcount_4b_worker), 0x700F80000000ULL + 16384);
        g_4b_irq_notif = test_n;
        g_4b_last_irq_cap = oz::INVALID_CAP_ID;
        g_4b_sched_irq_cap = h_sched_irq;
        g_4b_entered = false;
        g_4b_survived_irq_del = false;
        g_4b_after_del = false;
        g_4b_del_res = -1;

        int cfg1 = (irq_h1 != oz::INVALID_CAP_ID) ? oz::sys_irq_configure_budget(irq_h1, 50000, 0) : -1;
        bool created = (irq_h1 != oz::INVALID_CAP_ID && cfg1 == 0 && irq_h2 != oz::INVALID_CAP_ID &&
                        tmp_slot != oz::INVALID_CAP_ID && test_n != oz::INVALID_CAP_ID &&
                        budget_n != oz::INVALID_CAP_ID && h_doorbell != oz::INVALID_CAP_ID &&
                        h_sched != oz::INVALID_CAP_ID && h_sched_irq != oz::INVALID_CAP_ID &&
                        h_tcb != oz::INVALID_CAP_ID);
        bool copied = created && (oz::sys_cap_copy(irq_h2, irq_h1, oz::CapRights::ALL.raw()) == 0);
        int del1 = copied ? oz::sys_cap_delete(irq_h1) : -1;

        int set_notif_alive = ktest_bind_irq_notif(irq_h2, test_n, 0x11ULL);
        int set_budget_alive = ktest_bind_irq_budget_notif(irq_h2, budget_n, 0x55ULL);
        int bind_h_db = ktest_bind_sched_node_notif(h_sched, h_doorbell, 0xDB01ULL);
        int bind_h_tcb = oz::sys_tcb_bind_sched_node(h_tcb, h_sched);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, h_sched, 50000); // h_tcb blocks on test_n
        int bind_sched_alive = oz::sys_irq_bind_sched_node(irq_h2, h_sched_irq);
        int ack_alive = oz::sys_irq_ack(irq_h2);

        // Copy irq_h2 to tmp_slot and delete irq_h2
        int moved = oz::sys_cap_copy(tmp_slot, irq_h2, oz::CapRights::ALL.raw());
        int del2 = oz::sys_cap_delete(irq_h2);

        int upd_last = oz::sys_irq_configure_budget(tmp_slot, 60000, 0);
        g_4b_last_irq_cap = tmp_slot;
        oz::sys_irq_trigger(tmp_slot);

        // Deleting tmp_slot inside active IRQ domain succeeds without popping V_IRQ -> h_sched;
        // then revoking h_sched_irq pops V_IRQ -> h_sched cleanly.
        bool entered_and_popped = (g_4b_entered && g_4b_survived_irq_del && !g_4b_after_del);
        oz::SchedNodeStateInfo hs_st{};
        int hs_st_rc = oz::sys_sched_node_get_state(h_sched, &hs_st);
        bool hs_ready = (hs_st_rc == 0 &&
                         hs_st.state == oz::SchedNodeState::WAIT_START &&
                         hs_st.dispatch_state == oz::SchedNodeDispatchState::Ready);
        std::uint64_t b_lo = 0;
        int b_poll = oz::sys_notification_poll(budget_n, &b_lo);
        std::uint64_t db_lo = 0;
        int db_poll = oz::sys_notification_poll(h_doorbell, &db_lo);

        // Resume h_sched so h_tcb completes g_4b_del_res store and exits cleanly
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, h_sched, 50000);
        bool resumed_ok = (g_4b_del_res == 0 && g_4b_after_del);

        // Explicitly unbind and mask vector 0x49 so subsequent suites see clean state
        std::uint32_t irq_cleanup = ktest_get_bsp_irq(0x49);
        if (irq_cleanup != oz::INVALID_CAP_ID) {
            oz::sys_irq_set_notification(irq_cleanup, 0, 0, 0);
            oz::sys_irq_set_budget_notif(irq_cleanup, 0, 0, 0);
            oz::sys_irq_bind_sched_node(irq_cleanup, 0);
            oz::sys_irq_configure_budget(irq_cleanup, 0, 0);
            oz::sys_cap_delete(irq_cleanup);
        }

        oz::g_slot_allocator.free(tmp_slot);
        oz::g_slot_allocator.free(irq_h2);
        oz::sys_cap_delete(h_tcb);
        oz::sys_cap_delete(h_sched_irq);
        oz::sys_cap_delete(h_sched);
        oz::sys_cap_delete(h_doorbell);
        oz::sys_cap_delete(budget_n);
        oz::sys_cap_delete(test_n);
        TEST_REPORT("KTEST", "IRQHandler Delete keeps active domain; bound SchedNode Revoke pops cleanly",
                    created && copied && del1 == 0 && set_notif_alive == 0 &&
                    set_budget_alive == 0 && bind_h_db == 0 && bind_h_tcb == 0 &&
                    bind_sched_alive == 0 && ack_alive == 0 && moved == 0 && del2 == 0 &&
                    upd_last == 0 && entered_and_popped && hs_ready &&
                    b_poll == oz::SYS_ERR_WOULDBLOCK && db_poll == 0 && db_lo == 0xDB01ULL &&
                    resumed_ok);
    }

    // 5. IPC Lazy Move on Cancel
    {
        std::uint32_t lep0 = 0, lep1 = 0;
        if (oz::sys_endpoint_create(oz::CAP_RAM, &lep0, &lep1)) {
            g_lazy_ipc_ep = lep0;
            g_lazy_transferred_cap = oz::sys_notification_create(oz::CAP_RAM);

            std::uint32_t sender_tcb = oz::sys_tcb_create(oz::CAP_RAM);
            std::uint32_t sender_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
            std::uint64_t sender_stack_top = 0x700070000000ULL + 16384;
            oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, sender_stack, 0x700070000000ULL, 0x03, 16384);
            ktest_tcb_configure(sender_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                                  reinterpret_cast<std::uint64_t>(test_lazy_ipc_sender_thread), sender_stack_top);
            std::uint32_t sender_sched = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(sender_tcb, sender_sched);

            // Switch to sender: sender calls sys_call with transferred cap and blocks because lep1 has no receiver
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, sender_sched, 50000);

            // Cancel sender's IPC while blocked
            oz::sys_tcb_cancel_ipc(sender_tcb);

            // Switch back to sender so sys_call unblocks with error
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, sender_sched);

            // Verify: transferred cap is still in CSpace and functional!
            ktest_notif_signal(g_lazy_transferred_cap, 0x777);
            std::uint64_t polled_lazy = 0;
            bool cap_intact = (oz::sys_notification_poll(g_lazy_transferred_cap, &polled_lazy) == 0 && polled_lazy == 0x777);

            TEST_REPORT("KTEST", "IPC lazy capability transfer preserved on cancel",
                        g_lazy_ipc_cancelled && cap_intact);

            oz::sys_cap_delete(g_lazy_transferred_cap);
            oz::sys_cap_delete(sender_tcb);
            oz::sys_cap_delete(sender_sched);
            oz::sys_vspace_unmap(oz::CAP_SELF_VSPACE, sender_stack);
            oz::sys_cap_delete(sender_stack);
            oz::sys_cap_delete(lep0);
            oz::sys_cap_delete(lep1);
        } else {
            TEST_REPORT("KTEST", "IPC lazy capability transfer preserved on cancel", false);
        }
    }

    // 6. Self-destruction Graceful Transition
    {
        g_self_destruct_ran = false;
        g_self_destruct_cspace_survived = false;
        std::uint32_t sd_cs = oz::sys_cspace_create(oz::CAP_RAM);
        std::uint32_t sd_tcb = oz::sys_tcb_create(oz::CAP_RAM);
        std::uint32_t sd_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
        std::uint64_t sd_stack_top = 0x700080000000ULL + 16384;
        oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, sd_stack, 0x700080000000ULL, 0x03, 16384);

        // Put sd_cs into its own CSpace at CAP_SELF_CSPACE (245)
        oz::sys_cspace_cap_insert(sd_cs, oz::CAP_SELF_CSPACE, sd_cs, static_cast<std::uint32_t>(oz::CapRights::ALL));
        oz::sys_cspace_cap_insert(sd_cs, oz::CAP_SELF_TCB, sd_tcb, static_cast<std::uint32_t>(oz::CapRights::ALL));

        ktest_tcb_configure(sd_tcb, sd_cs, oz::CAP_SELF_VSPACE,
                              reinterpret_cast<std::uint64_t>(test_self_destruct_thread), sd_stack_top);
        std::uint32_t sd_sched = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(sd_tcb, sd_sched);

        // Switch to self-destruct thread
        auto switch_res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, sd_sched, 50000);

        bool cspace_destruct_ok = g_self_destruct_ran && g_self_destruct_cspace_survived &&
                                  (switch_res.reason == SchedReason::ORPHANED);

        oz::sys_cap_delete(sd_tcb);
        oz::sys_cap_delete(sd_sched);
        oz::sys_cap_delete(sd_cs);
        oz::sys_vspace_unmap(oz::CAP_SELF_VSPACE, 0x700080000000ULL);
        oz::sys_cap_delete(sd_stack);

        // Now test TCB self-destruction via abandonCurrentContextTo
        g_tcb_destruct_ran = false;
        std::uint32_t ut_tcb = oz::sys_ram_slice(oz::CAP_RAM, 16);
        std::uint32_t tcb2 = oz::sys_tcb_create(ut_tcb);
        std::uint32_t b2 = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t stack2 = oz::sys_frame_alloc(oz::CAP_RAM, 4);
        std::uint64_t stack2_top = 0x700088000000ULL + 16384;
        oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, stack2, 0x700088000000ULL, 0x03, 16384);

        g_tcb_self_destruct_ut = ut_tcb;
        ktest_tcb_configure(tcb2, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                              reinterpret_cast<std::uint64_t>(test_tcb_self_destruct_thread), stack2_top);
        oz::sys_tcb_bind_sched_node(tcb2, b2);

        auto switch2_res = ktest_switch(oz::CAP_ROOT_SCHED_NODE, b2, 50000);
        bool tcb_destruct_ok = g_tcb_destruct_ran && (switch2_res.reason != SchedReason::NONE);

        // RAM should have been reset when test_tcb_self_destruct_thread called sys_ram_reset
        std::uint32_t re_alloc_frame = oz::sys_frame_alloc(ut_tcb, 1);
        bool ut_reset_ok = (re_alloc_frame != oz::INVALID_CAP_ID);
        if (re_alloc_frame != oz::INVALID_CAP_ID) {
            oz::sys_cap_delete(re_alloc_frame);
        }

        oz::sys_cap_delete(b2);
        oz::sys_vspace_unmap_range(oz::CAP_SELF_VSPACE, 0x700088000000ULL, 16384);
        oz::sys_cap_delete(stack2);
        oz::sys_cap_delete(ut_tcb);

        TEST_REPORT("KTEST", "Self-destruction graceful transition & context abandonment",
                    cspace_destruct_ok && tcb_destruct_ok && ut_reset_ok);
    }

    // 7. IPC Capability Drop-on-Fail (Invalid/Zero Slot drops cap but delivers message)
    {
        g_drop_server_ran = false;
        g_drop_server_recv_msg = {};
        std::uint32_t dep0 = 0, dep1 = 0;
        if (oz::sys_endpoint_create(oz::CAP_RAM, &dep0, &dep1)) {
            g_drop_server_ep = dep1;
            std::uint32_t notif_cap = oz::sys_notification_create(oz::CAP_RAM);

            std::uint32_t s_tcb = oz::sys_tcb_create(oz::CAP_RAM);
            std::uint32_t s_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
            constexpr std::uint64_t S_STACK_VA = 0x700090000000ULL;
            oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, s_stack, S_STACK_VA, 0x03, 16384);
            ktest_tcb_configure(s_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                                  reinterpret_cast<std::uint64_t>(test_drop_on_fail_server_thread), S_STACK_VA + 16384);
            std::uint32_t s_sched = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(s_tcb, s_sched);

            // Switch to server: server enters sys_reply_and_recv with recv_slot = 0
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, s_sched, 50000);

            // Client sends message with has_cap = true
            oz::IPCMessage send_msg{};
            send_msg.data[0] = 0x1234;
            send_msg.has_cap = true;
            send_msg.transferred_cap = notif_cap;
            oz::IPCMessage recv_rep{};

            bool call_res = oz::sys_call(dep0, &send_msg, &recv_rep);

            // Verify (Milestone 10 Data-Only Spec):
            // 1. sys_call succeeds delivering data-only (receiver refused cap via IPC_RECV_SLOT_NONE)
            bool data_only_ok = (call_res &&
                                 g_drop_server_recv_msg.data[0] == 0x1234 &&
                                 !g_drop_server_recv_msg.has_cap &&
                                 recv_rep.data[0] == 0xABCD);
            // 2. Sender cap was NOT destroyed in CSpace and is preserved (delete succeeds)
            int del_after_drop = oz::sys_cap_delete(notif_cap);
            bool cap_survived = (del_after_drop == 0);

            TEST_REPORT("KTEST", "IPC drop capability on slot failure but deliver message",
                        data_only_ok && cap_survived);

            oz::sys_cap_delete(s_tcb);
            oz::sys_cap_delete(s_sched);
            oz::sys_vspace_unmap(oz::CAP_SELF_VSPACE, S_STACK_VA);
            oz::sys_cap_delete(s_stack);
            oz::sys_cap_delete(dep0);
            oz::sys_cap_delete(dep1);
        } else {
            TEST_REPORT("KTEST", "IPC drop capability on slot failure but deliver message", false);
        }
    }

    // 8. IPC transfer slot 0 protection (transferred_cap=0 does not destroy CAP_SELF_VSPACE)
    {
        std::uint32_t ep0 = 0, ep1 = 0;
        if (oz::sys_endpoint_create(oz::CAP_RAM, &ep0, &ep1)) {
            oz::IPCMessage send_msg{};
            send_msg.has_cap = true;
            send_msg.transferred_cap = 0; // slot 0
            oz::IPCMessage recv_rep{};
            bool call_res = oz::sys_call(ep0, &send_msg, &recv_rep);
            oz::CapInfo info{};
            bool vspace_intact = (oz::sys_cap_identify(oz::CAP_SELF_VSPACE, &info) == 0 && info.type != 0);
            TEST_REPORT("KTEST", "IPC transfer slot 0 protection (CAP_SELF_VSPACE preserved)", !call_res && vspace_intact);
            oz::sys_cap_delete(ep0);
            oz::sys_cap_delete(ep1);
        } else {
            TEST_REPORT("KTEST", "IPC transfer slot 0 protection (CAP_SELF_VSPACE preserved)", false);
        }
    }

    // 9. IPC transfer non-DUPLICATE cap rejected without deleting source cap
    {
        std::uint32_t ep0 = 0, ep1 = 0;
        if (oz::sys_endpoint_create(oz::CAP_RAM, &ep0, &ep1)) {
            std::uint32_t notif_cap = oz::sys_notification_create(oz::CAP_RAM);
            // Mint with READ | REVOKE (no DUPLICATE)
            std::uint32_t no_dup = oz::sys_cap_mint(notif_cap, oz::CapRights::for_recv_notification(oz::SlotRights::REVOKE, oz::CommRights::NONE, oz::ObjectRights::RecvNotification::WAIT).raw());
            if (no_dup != oz::INVALID_CAP_ID) {
                oz::IPCMessage send_msg{};
                send_msg.has_cap = true;
                send_msg.transferred_cap = no_dup;
                oz::IPCMessage recv_rep{};
                bool call_res = oz::sys_call(ep0, &send_msg, &recv_rep);
                // Cap must still exist
                bool cap_survived = (oz::sys_cap_delete(no_dup) == 0);
                TEST_REPORT("KTEST", "IPC non-DUPLICATE cap transfer rejected and source preserved", !call_res && cap_survived);
            } else {
                TEST_REPORT("KTEST", "IPC non-DUPLICATE cap transfer rejected and source preserved", false);
            }
            oz::sys_cap_delete(notif_cap);
            oz::sys_cap_delete(ep0);
            oz::sys_cap_delete(ep1);
        } else {
            TEST_REPORT("KTEST", "IPC non-DUPLICATE cap transfer rejected and source preserved", false);
        }
    }

    // 10. User-space CSpaceSlotAllocator protects reserved slots (0..249)
    {
        bool reserved_protected = true;
        for (int i = 0; i < 10; ++i) {
            std::uint32_t s = oz::g_slot_allocator.allocate_one();
            if (s < 250) {
                reserved_protected = false;
            }
            oz::g_slot_allocator.free(s);
        }
        TEST_REPORT("KTEST", "User-space slot allocator protects reserved system slots (< 250)", reserved_protected);
    }

    // 11. Abolished syscall 5 returns SYS_ERR_INVALID
    {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        std::int64_t sys5_res = static_cast<std::int64_t>(oz::syscall(5, 0, 0, 0, 0, 0, 0));
#pragma clang diagnostic pop
        TEST_REPORT("KTEST", "Abolished syscall 5 returns SYS_ERR_INVALID", sys5_res == oz::SYS_ERR_INVALID);
    }
}

REGISTER_TEST_SUITE("cap/capability_lifecycle_new_spec", run_capability_lifecycle_new_spec_tests);


static std::uint32_t g_spm_ep_srv = 0;
static std::uint32_t g_spm_ep_cli = 0;
static std::uint32_t g_spm_recv_slot = 0;
static volatile std::int64_t g_spm_worker_res = 0;
static volatile bool g_spm_got_cap = false;

static void spm_cptr_root_srv_worker() {
    std::uint32_t recv_s = g_spm_recv_slot;
    oz::IPCMessage req{};
    if (oz::sys_recv(g_spm_ep_srv, &req, 0, recv_s) == 0) {
        g_spm_got_cap = req.has_cap;
        oz::CapInfo info{};
        if (req.has_cap && oz::sys_cap_identify(recv_s, &info) == 0 &&
            info.type == static_cast<std::uint8_t>(oz::CapType::CNode)) {
            g_spm_worker_res = 1;
        }
        if (req.has_cap) {
            oz::sys_cap_delete(recv_s);
        }
        auto rep_res = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Reply, false, oz::IpcSendCapMode::COPY),
            0, 0x77, 0, 0, 0, 0, oz::CPTR_ROOT, 0);
        (void)rep_res;
    }
    worker_exit();
}

static void spm_cptr_root_cli_nodup_worker() {
    auto res = oz::sys_invoke_ipc(
        oz::pack_ipc_ctrl(oz::Syscall::Call, true, oz::IpcSendCapMode::COPY),
        g_spm_ep_cli, 1, 0, 0, 0, 0, oz::CPTR_ROOT, 0);
    g_spm_worker_res = res.code;
    oz::sys_invoke(oz::encode_cptr(oz::CAP_SELF_TCB, 12),
                   static_cast<std::uint64_t>(oz::TCBOp::BindSchedNode));
    while (true) {
        __asm__ volatile("pause");
    }
}

static void run_strict_permission_model_tests() {
    oz::sys_debug_print("\n\r--- 28. ObjectRights & Strict Permission Model Tests ---\n\r");

    // 1. ObjectRights::PageTable::{MAP, UNMAP, BIND_VSPACE} separation
    {
        std::uint32_t vs = oz::sys_vspace_create(oz::CAP_RAM);
        std::uint32_t pd = oz::sys_pagetable_alloc(oz::CAP_RAM, 2);
        std::uint32_t pt = oz::sys_pagetable_alloc(oz::CAP_RAM, 1);
        std::uint32_t fr = oz::sys_frame_alloc(oz::CAP_RAM, 1);
        std::uint32_t t  = oz::sys_tcb_create(oz::CAP_RAM);

        std::uint32_t pt_map_only = oz::sys_cap_mint(pt,
            oz::CapRights::for_pagetable(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::PageTable::MAP).raw());
        std::uint32_t pt_unmap_only = oz::sys_cap_mint(pt,
            oz::CapRights::for_pagetable(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::PageTable::UNMAP).raw());
        std::uint32_t vs_bind_only = oz::sys_cap_mint(vs,
            oz::CapRights::for_pagetable(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::PageTable::BIND_VSPACE).raw());
        std::uint32_t vs_map_only = oz::sys_cap_mint(vs,
            oz::CapRights::for_pagetable(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::PageTable::MAP).raw());
        std::uint32_t pd_map_only = oz::sys_cap_mint(pd,
            oz::CapRights::for_pagetable(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::PageTable::MAP).raw());

        int mf_ok      = oz::sys_pagetable_map_frame(pt_map_only, 0, fr, 0);
        int unmap_deny = oz::sys_pt_unmap(pt_map_only, 0);
        int mt_ok      = oz::sys_pagetable_map(pd_map_only, 0, pt_map_only);
        int mt_deny_p  = oz::sys_pagetable_map(pt_unmap_only, 0, pt_map_only); // parent lacks MAP
        int mt_deny_c  = oz::sys_pagetable_map(pd_map_only, 1, pt_unmap_only); // child lacks MAP
        int unmap_ok   = oz::sys_pt_unmap(pt_unmap_only, 0);
        int mf_deny    = oz::sys_pagetable_map_frame(pt_unmap_only, 0, fr, 0);

        int sv_deny    = oz::sys_tcb_set_vspace(t, vs_map_only);
        int sv_ok      = oz::sys_tcb_set_vspace(t, vs_bind_only);
        int vs_mt_deny = oz::sys_pagetable_map(vs_bind_only, 0, pd_map_only);

        oz::sys_cap_delete(t);
        oz::sys_cap_delete(pd_map_only);
        oz::sys_cap_delete(vs_map_only);
        oz::sys_cap_delete(vs_bind_only);
        oz::sys_cap_delete(pt_unmap_only);
        oz::sys_cap_delete(pt_map_only);
        oz::sys_cap_delete(fr);
        oz::sys_cap_delete(pt);
        oz::sys_cap_delete(pd);
        oz::sys_cap_delete(vs);

        TEST_REPORT("KTEST", "ObjectRights::PageTable {MAP, UNMAP, BIND_VSPACE} strict separation",
                    mf_ok == 0 && unmap_deny == oz::SYS_ERR_PERM && mt_ok == 0 &&
                    mt_deny_p == oz::SYS_ERR_PERM && mt_deny_c == oz::SYS_ERR_PERM &&
                    unmap_ok == 0 && mf_deny == oz::SYS_ERR_PERM &&
                    sv_deny == oz::SYS_ERR_PERM && sv_ok == 0 && vs_mt_deny == oz::SYS_ERR_PERM);
    }

    // 2. ObjectRights::Tcb & ObjectRights::SchedNode fine-grained separation
    {
        std::uint32_t t   = oz::sys_tcb_create(oz::CAP_RAM);
        std::uint32_t vs  = oz::sys_vspace_create(oz::CAP_RAM);
        std::uint32_t bat = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t ntf = oz::sys_notification_create(oz::CAP_RAM);

        std::uint32_t t_cfg  = oz::sys_cap_mint(t, oz::CapRights::for_tcb(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::Tcb::CONFIGURE).raw());
        std::uint32_t t_ctx  = oz::sys_cap_mint(t, oz::CapRights::for_tcb(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::Tcb::SET_CONTEXT).raw());
        std::uint32_t t_bb   = oz::sys_cap_mint(t, oz::CapRights::for_tcb(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::Tcb::BIND_SCHED_NODE).raw());
        std::uint32_t t_can  = oz::sys_cap_mint(t, oz::CapRights::for_tcb(oz::SlotRights::ALL, oz::CommRights::NONE, oz::ObjectRights::Tcb::CANCEL_IPC).raw());
        std::uint32_t t_read = oz::sys_cap_mint(t, oz::CapRights::for_tcb(oz::SlotRights::ALL, oz::CommRights::NONE, oz::ObjectRights::Tcb::READ_STATE).raw());

        std::uint32_t b_use = oz::sys_cap_mint(bat, oz::CapRights::for_sched_node(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::SchedNode::USE).raw());
        std::uint32_t b_bn  = oz::sys_cap_mint(bat, oz::CapRights::for_sched_node(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::SchedNode::BIND_NOTIF).raw());

        std::uint64_t tid = 0, cpu = 0;
        bool tcb_ok = (oz::sys_tcb_set_vspace(t_cfg, vs) == 0 &&
                       oz::sys_tcb_set_cspace(t_cfg, oz::CAP_SELF_CSPACE) == 0 &&
                       oz::sys_tcb_set_context(t_cfg, 0x400000ULL, 0x700920001000ULL) == oz::SYS_ERR_PERM &&
                       oz::sys_tcb_bind_sched_node(t_cfg, b_use) == oz::SYS_ERR_PERM &&
                       oz::sys_tcb_get_id(t_cfg, &tid) == oz::SYS_ERR_PERM &&
                       oz::sys_tcb_set_context(t_ctx, 0x400000ULL, 0x700920001000ULL) == 0 &&
                       oz::sys_tcb_set_vspace(t_ctx, vs) == oz::SYS_ERR_PERM &&
                       oz::sys_tcb_bind_sched_node(t_bb, b_bn) == oz::SYS_ERR_PERM &&
                       oz::sys_tcb_bind_sched_node(t_bb, b_use) == 0 &&
                       oz::sys_tcb_bind_sched_node(t_bb, 0) == 0 &&
                       oz::sys_tcb_cancel_ipc(t_bb) == oz::SYS_ERR_PERM &&
                       oz::sys_tcb_cancel_ipc(t_can) == oz::SYS_ERR_INVALID_STATE &&
                       oz::sys_tcb_get_id(t_can, &tid) == oz::SYS_ERR_PERM &&
                       oz::sys_tcb_get_id(t_read, &tid) == 0 && tid != 0 &&
                       oz::sys_tcb_get_cpu_time(t_read, &cpu) == 0 &&
                       oz::sys_tcb_cancel_ipc(t_read) == oz::SYS_ERR_PERM);

        std::int64_t sw_use_ret = oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, b_use, 100);
        oz::SchedNodeStateInfo sw_use_st{};
        int sw_use_gs = oz::sys_sched_node_get_state(bat, &sw_use_st);
        std::int64_t sw_bn_ret = oz::sys_sched_node_switch(oz::CAP_ROOT_SCHED_NODE, b_bn, 100);
        bool sched_ok = (sw_use_ret == 0 && sw_use_gs == 0 &&
                         !sw_use_st.has_tcb && !sw_use_st.has_callee &&
                         sw_bn_ret == oz::SYS_ERR_PERM &&
                         ktest_bind_sched_node_notif(b_use, ntf, 1) == oz::SYS_ERR_PERM &&
                         ktest_bind_sched_node_notif(b_bn, ntf, 1) == 0 &&
                         ktest_bind_sched_node_notif(b_bn, 0, 0) == 0);

        oz::sys_cap_delete(b_bn);
        oz::sys_cap_delete(b_use);
        oz::sys_cap_delete(t_read);
        oz::sys_cap_delete(t_can);
        oz::sys_cap_delete(t_bb);
        oz::sys_cap_delete(t_ctx);
        oz::sys_cap_delete(t_cfg);
        oz::sys_cap_delete(ntf);
        oz::sys_cap_delete(bat);
        oz::sys_cap_delete(vs);
        oz::sys_cap_delete(t);

        TEST_REPORT("KTEST", "ObjectRights::{Tcb, SchedNode} fine-grained permission enforcement",
                    tcb_ok && sched_ok);
    }

    // 3. CPTR_ROOT IPC Call(Copy)/Reply(Copy) allowed; !DUPLICATE root_cslot & Reply(CopyDelete, CPTR_ROOT) rejected
    {
        std::uint32_t ep_c = 0, ep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
        std::uint32_t srv_recv = oz::g_slot_allocator.allocate_one();
        std::uint32_t cli_recv = oz::g_slot_allocator.allocate_one();
        clear_slot(srv_recv);
        clear_slot(cli_recv);

        g_spm_ep_srv = ep_s;
        g_spm_recv_slot = srv_recv;
        g_spm_worker_res = 0;
        g_spm_got_cap = false;

        std::uint32_t srv_t = ktest_make_worker(spm_cptr_root_srv_worker, 0x700921000000ULL);
        std::uint32_t srv_b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(srv_t, srv_b);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_b, 50000);

        auto call_res = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY),
            oz::to_root_cptr(ep_c), 1, 0, 0, 0, 0,
            oz::CPTR_ROOT, oz::to_root_cptr(cli_recv));
        oz::CapInfo cli_id{};
        bool reply_root_ok = (call_res.code == 0 && call_res.has_cap && call_res.rsi == 0x77 &&
                              oz::sys_cap_identify(cli_recv, &cli_id) == 0 &&
                              cli_id.type == static_cast<std::uint8_t>(oz::CapType::CNode));
        if (call_res.has_cap) oz::sys_cap_delete(cli_recv);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_b, 50000);

        bool call_root_ok = (g_spm_got_cap && g_spm_worker_res == 1);

        // Child with !GRANT root_cslot (constructed via SetCSpace rights_mask) cannot transfer CPTR_ROOT via IPC Copy
        // (!DUPLICATE and !GRANT CNodes are directly rejected at Tier-1; SetCSpace rights_mask escalation/bad-upper-bits rejected at Tier-2)
        std::uint32_t child_cn = oz::sys_cnode_create(oz::CAP_RAM, 12);
        oz::sys_cspace_cap_insert(child_cn, 1, ep_c, oz::CapRights::ALL.raw(), 12);
        std::uint32_t nodup_t = ktest_make_worker(spm_cptr_root_cli_nodup_worker, 0x700922000000ULL);
        oz::sys_cspace_cap_insert(child_cn, oz::CAP_SELF_TCB, nodup_t, oz::CapRights::ALL.raw(), 12);
        std::uint32_t child_cn_nodup = oz::sys_cap_mint(child_cn,
            oz::CapRights::for_cnode(oz::SlotRights::NONE, oz::CommRights::ALL, oz::ObjectRights::CNode::ALL).raw());
        int set_nodup_err = oz::sys_tcb_set_cspace(nodup_t, child_cn_nodup);
        std::uint32_t child_cn_nogrant = oz::sys_cap_mint(child_cn,
            oz::CapRights::for_cnode(oz::SlotRights::DUPLICATE, oz::CommRights::NONE, oz::ObjectRights::CNode::ALL).raw());
        auto set_nogrant_direct = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY),
            oz::to_root_cptr(nodup_t),
            static_cast<std::uint64_t>(oz::TCBOp::SetCSpace),
            0, 0, 0, 0,
            oz::to_root_cptr(child_cn_nogrant), 0);

        std::uint32_t child_cn_grant_only = oz::sys_cap_mint(child_cn,
            oz::CapRights::for_cnode(oz::SlotRights::DUPLICATE, oz::CommRights::GRANT, oz::ObjectRights::CNode::ALL).raw());
        int set_escalate_err = oz::sys_tcb_set_cspace(nodup_t, child_cn_grant_only, oz::CapRights::ALL.raw());
        oz::sys_cap_delete(child_cn_grant_only);

        auto set_bad_mask = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY),
            oz::to_root_cptr(nodup_t),
            static_cast<std::uint64_t>(oz::TCBOp::SetCSpace),
            (1ULL << 32), 0, 0, 0,
            oz::to_root_cptr(child_cn), 0);

        std::uint32_t rights_without_grant = oz::CapRights::for_cnode(
            oz::SlotRights::DUPLICATE, oz::CommRights::NONE, oz::ObjectRights::CNode::ALL).raw();
        int set_nogrant_ok = oz::sys_tcb_set_cspace(nodup_t, child_cn, rights_without_grant);
        std::uint32_t nodup_b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(nodup_t, nodup_b);
        g_spm_ep_cli = oz::encode_cptr(1, 12);
        g_spm_worker_res = 0;
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, nodup_b, 50000);
        bool nogrant_rejected = (set_nodup_err == oz::SYS_ERR_PERM &&
                                 set_nogrant_direct.code == oz::SYS_ERR_PERM &&
                                 set_escalate_err == oz::SYS_ERR_PERM &&
                                 set_bad_mask.code == 0 &&
                                 static_cast<std::int64_t>(set_bad_mask.rsi) == oz::SYS_ERR_INVALID &&
                                 set_nogrant_ok == 0 &&
                                 g_spm_worker_res == oz::SYS_ERR_PERM);

        oz::sys_cap_delete(nodup_b);
        oz::sys_cap_delete(nodup_t);
        oz::sys_cap_delete(child_cn_nogrant);
        oz::sys_cap_delete(child_cn_nodup);
        oz::sys_cap_delete(child_cn);
        oz::sys_cap_delete(srv_b);
        oz::sys_cap_delete(srv_t);
        oz::g_slot_allocator.free(cli_recv);
        oz::g_slot_allocator.free(srv_recv);
        oz::sys_cap_delete(ep_c);
        oz::sys_cap_delete(ep_s);

        TEST_REPORT("KTEST", "CPTR_ROOT IPC Call/Reply(Copy) permitted & !GRANT root_cslot blocked",
                    call_root_ok && reply_root_ok && nogrant_rejected);
    }

    // 4. map_frame strict SYS_ERR_PERM on WRITABLE/EXECUTABLE escalation + SetGuard(64) rejected
    {
        std::uint32_t pt = oz::sys_pagetable_alloc(oz::CAP_RAM, 1);
        std::uint32_t fr = oz::sys_frame_alloc(oz::CAP_RAM, 1);
        std::uint32_t fr_ro = oz::sys_cap_mint(fr,
            oz::CapRights::for_frame(oz::SlotRights::ALL, oz::CommRights::GRANT,
                oz::ObjectRights::Memory::READ | oz::ObjectRights::Memory::CACHED).raw());
        std::uint32_t fr_rw_nx = oz::sys_cap_mint(fr,
            oz::CapRights::for_frame(oz::SlotRights::ALL, oz::CommRights::GRANT,
                oz::ObjectRights::Memory::READ | oz::ObjectRights::Memory::WRITE | oz::ObjectRights::Memory::CACHED).raw());

        int r_ro_w  = oz::sys_pagetable_map_frame(pt, 0, fr_ro, oz::MapFrameFlags::WRITABLE);
        int r_ro_x  = oz::sys_pagetable_map_frame(pt, 0, fr_ro, oz::MapFrameFlags::EXECUTABLE);
        int r_ro_ok = oz::sys_pagetable_map_frame(pt, 0, fr_ro, oz::MapFrameFlags::NONE);
        int r_nx_x  = oz::sys_pagetable_map_frame(pt, 1, fr_rw_nx, oz::MapFrameFlags::WRITABLE | oz::MapFrameFlags::EXECUTABLE);
        int r_rw_ok = oz::sys_pagetable_map_frame(pt, 1, fr_rw_nx, oz::MapFrameFlags::WRITABLE);

        std::uint32_t cn = oz::sys_cnode_create(oz::CAP_RAM, 4);
        std::int64_t guard64 = oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::SetGuard),
                                              oz::to_root_cptr(cn), 0, 64);
        std::int64_t guard63 = oz::sys_invoke(oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::SetGuard),
                                              oz::to_root_cptr(cn), 0, 63);

        oz::sys_cap_delete(cn);
        oz::sys_cap_delete(fr_rw_nx);
        oz::sys_cap_delete(fr_ro);
        oz::sys_cap_delete(fr);
        oz::sys_cap_delete(pt);

        TEST_REPORT("KTEST", "map_frame strict WRITABLE/EXECUTABLE SYS_ERR_PERM & SetGuard(64) rejected",
                    r_ro_w == oz::SYS_ERR_PERM && r_ro_x == oz::SYS_ERR_PERM && r_ro_ok == 0 &&
                    r_nx_x == oz::SYS_ERR_PERM && r_rw_ok == 0 &&
                    guard64 == oz::SYS_ERR_INVALID && guard63 == 0);
    }

    // 5. ABI layout, ObjectRights::*::ALL exact masks, to_oz_error mapping, and is_internal_cap_type
    {
        static_assert(static_cast<std::uint16_t>(oz::ObjectRights::Memory::ALL) == 0x003F);
        static_assert(static_cast<std::uint16_t>(oz::ObjectRights::PageTable::ALL) == 0x0007);
        static_assert(static_cast<std::uint16_t>(oz::ObjectRights::IOPageTable::ALL) == 0x0007);
        static_assert(static_cast<std::uint16_t>(oz::ObjectRights::Tcb::ALL) == 0x001F);
        static_assert(static_cast<std::uint16_t>(oz::ObjectRights::CNode::ALL) == 0x000F);
        static_assert(static_cast<std::uint16_t>(oz::ObjectRights::Ram::ALL) == 0x0007);
        static_assert(static_cast<std::uint16_t>(oz::ObjectRights::IOPort::ALL) == 0x0003);
        static_assert(static_cast<std::uint16_t>(oz::ObjectRights::SchedNode::ALL) == 0x000D);
        static_assert((static_cast<std::uint16_t>(oz::ObjectRights::SchedNode::ALL) & (1u << 1)) == 0);
        static_assert(static_cast<std::uint16_t>(oz::ObjectRights::RecvNotification::ALL) == 0x0007);
        static_assert(static_cast<std::uint16_t>(oz::ObjectRights::IRQHandler::ALL) == 0x003F);
        static_assert(static_cast<std::uint16_t>(oz::ObjectRights::RecvEndpoint::ALL) == 0x0007);
        static_assert(static_cast<std::uint16_t>(oz::ObjectRights::IommuGroup::ALL) == 0x0007);
        static_assert(static_cast<std::uint16_t>(oz::ObjectRights::Device::ALL) == 0x003F);

        static_assert(sizeof(oz::RecvEndpointOp) == sizeof(std::uint32_t));
        static_assert(oz::elf::EI_NIDENT == 16);
        static_assert(__is_trivially_copyable(oz::CapInfo) && sizeof(oz::CapInfo) == 16);
        static_assert(__is_trivially_copyable(oz::TcbFaultInfo) && sizeof(oz::TcbFaultInfo) == 40);
        static_assert(__is_trivially_copyable(oz::BootInfo) && sizeof(oz::BootInfo) == 48);

        auto check_err_map = [](int err, oz::OzError expected) -> bool {
            return oz::to_oz_error(err) == expected &&
                   oz::to_oz_error(oz::make_recv_phase_error(err)) == expected;
        };
        bool err_map_ok =
            (oz::to_oz_error(0) == oz::OzError::Success) &&
            check_err_map(oz::SYS_ERR_INVALID, oz::OzError::InvalidArgument) &&
            check_err_map(oz::SYS_ERR_WOULDBLOCK, oz::OzError::WouldBlock) &&
            check_err_map(oz::SYS_ERR_CANCELLED, oz::OzError::ChannelClosed) &&
            check_err_map(oz::SYS_ERR_DEADLK, oz::OzError::Deadlock) &&
            check_err_map(oz::SYS_ERR_INVALID_TYPE, oz::OzError::InvalidArgument) &&
            check_err_map(oz::SYS_ERR_BUSY, oz::OzError::AlreadyExists) &&
            check_err_map(oz::SYS_ERR_INVALID_STATE, oz::OzError::InvalidArgument) &&
            check_err_map(oz::SYS_ERR_PERM, oz::OzError::PermissionDenied) &&
            check_err_map(oz::SYS_ERR_NO_MEMORY, oz::OzError::OutOfMemory) &&
            check_err_map(oz::SYS_ERR_INVALID_CPTR, oz::OzError::InvalidCptr) &&
            check_err_map(oz::SYS_ERR_LOOKUP_GUARD_MISMATCH, oz::OzError::InvalidCptr) &&
            check_err_map(oz::SYS_ERR_LOOKUP_NOT_CNODE, oz::OzError::InvalidCptr) &&
            check_err_map(oz::SYS_ERR_NO_SLOTS, oz::OzError::OutOfSlots) &&
            check_err_map(oz::SYS_ERR_NOT_SUPPORTED, oz::OzError::NotSupported) &&
            check_err_map(oz::SYS_ERR_PEER_CLOSED, oz::OzError::ChannelClosed) &&
            check_err_map(-99, oz::OzError::SystemError);

        bool internal_ok =
            !oz::is_internal_cap_type(oz::CapType::Null) &&
            !oz::is_internal_cap_type(oz::CapType::Ram) &&
            !oz::is_internal_cap_type(oz::CapType::Frame) &&
            !oz::is_internal_cap_type(oz::CapType::TCB) &&
            !oz::is_internal_cap_type(oz::CapType::SendEndpoint) &&
            !oz::is_internal_cap_type(oz::CapType::SendNotification) &&
            !oz::is_internal_cap_type(oz::CapType::Device) &&
            oz::is_internal_cap_type(oz::CapType::Placeholder) &&
            oz::is_internal_cap_type(oz::CapType::BoundThreadVSpace) &&
            oz::is_internal_cap_type(oz::CapType::BoundSchedTcb) &&
            oz::is_internal_cap_type(oz::CapType::PtTableShadow) &&
            oz::is_internal_cap_type(oz::CapType::RamRoot) &&
            oz::is_internal_cap_type(oz::CapType::IoPtShadow) &&
            oz::is_internal_cap_type(oz::CapType::PtFrameShadow) &&
            oz::is_internal_cap_type(oz::CapType::CdtRoot) &&
            oz::is_internal_cap_type(static_cast<oz::CapType>(0xFF));

        std::uint32_t ram_copy_slot = oz::g_slot_allocator.allocate_one();
        clear_slot(ram_copy_slot);
        std::uint32_t ram_all_raw = oz::CapRights::for_ram(
            oz::SlotRights::ALL, oz::CommRights::ALL, oz::ObjectRights::Ram::ALL).raw();
        std::uint32_t ram_bad_bit3 = oz::CapRights::from_parts(
            oz::SlotRights::ALL, oz::CommRights::ALL, static_cast<std::uint16_t>(1u << 3)).raw();
        std::uint32_t ram_bad_bit15 = oz::CapRights::from_parts(
            oz::SlotRights::ALL, oz::CommRights::ALL, static_cast<std::uint16_t>(1u << 15)).raw();
        int copy_bad3 = oz::sys_cap_copy(ram_copy_slot, oz::CAP_RAM, ram_bad_bit3);
        int copy_bad15 = oz::sys_cap_copy(ram_copy_slot, oz::CAP_RAM, ram_bad_bit15);
        int copy_ok = oz::sys_cap_copy(ram_copy_slot, oz::CAP_RAM, ram_all_raw);
        if (copy_ok == 0) {
            oz::sys_cap_delete(ram_copy_slot);
        }
        oz::g_slot_allocator.free(ram_copy_slot);

        TEST_REPORT("KTEST", "ABI static asserts, ObjectRights::ALL masks, to_oz_error, and is_internal_cap_type",
                    err_map_ok && internal_ok && copy_bad3 != 0 && copy_bad15 != 0 && copy_ok == 0);
    }
}

REGISTER_TEST_SUITE("cap/strict_permission_model", run_strict_permission_model_tests);


// =========================================================================
// 30. CDT Internal Binding CSlot Regression Tests (All 8 Bindings)
// =========================================================================
static std::uint32_t g_cdt_srv_ep = 0;
static std::uint32_t g_cdt_target_obj = 0;
static std::uint64_t g_cdt_extra_arg = 0;
static volatile int g_cdt_srv_bind_res = -1;
static volatile int g_cdt_srv_mid_check = 0;
static volatile int g_cdt_waiter_res = 0;

static void cdt_loan_server_worker() {
    std::uint32_t rslot = oz::g_slot_allocator.allocate_one();
    oz::IPCMessage req{};
    int rr = oz::sys_reply_and_recv(g_cdt_srv_ep, nullptr, &req, 0, rslot);
    while (rr == 0) {
        std::uint64_t mode = req.data[0];
        if (mode == 99) {
            // Shutdown server
            oz::sys_cap_delete(rslot);
            oz::g_slot_allocator.free(rslot);
            oz::IPCMessage rep{};
            oz::sys_reply(&rep);
            break;
        }
        int bres = -1;
        int mchk = -1;
        switch (mode) {
            case 1: // SetVSpace: bind rslot then switch to target sched to verify live execution
                bres = oz::sys_tcb_set_vspace(g_cdt_target_obj, rslot);
                if (bres == 0) {
                    SchedResult sw = ktest_switch(oz::CAP_ROOT_SCHED_NODE, static_cast<std::uint32_t>(g_cdt_extra_arg), 2000);
                    mchk = static_cast<int>(sw.reason);
                }
                break;
            case 2: // SetFaultEp
                bres = oz::sys_tcb_set_fault_endpoint(g_cdt_target_obj, rslot);
                break;
            case 3: // SetFaultNotif (replaced eliminated BindSchedNotif)
                bres = oz::sys_tcb_set_fault_notification(g_cdt_target_obj, rslot, g_cdt_extra_arg);
                break;
            case 4: // BindSchedNode
                bres = oz::sys_tcb_bind_sched_node(g_cdt_target_obj, rslot);
                break;
            case 5: // RecvNotificationOp::BindParent
                bres = oz::sys_notification_bind_parent(g_cdt_target_obj, rslot, g_cdt_extra_arg);
                if (bres == 0) {
                    mchk = ktest_notif_signal(g_cdt_target_obj, 0x01);
                }
                break;
            case 6: // RecvEndpointOp::BindNotification
                bres = oz::sys_endpoint_bind_notification(g_cdt_target_obj, rslot, g_cdt_extra_arg);
                break;
            case 7: // SchedNodeOp::BindNotif
                bres = oz::sys_sched_node_bind_notification(g_cdt_target_obj, rslot, g_cdt_extra_arg);
                break;
            case 8: // IRQOp::SetNotification
                bres = oz::sys_irq_set_notification(g_cdt_target_obj, rslot, g_cdt_extra_arg);
                if (bres == 0) {
                    mchk = oz::sys_irq_trigger(g_cdt_target_obj);
                }
                break;
            default:
                break;
        }
        g_cdt_srv_bind_res = bres;
        g_cdt_srv_mid_check = mchk;

        // Reply -> COPY_REVOKE in client's ipc_send_slot auto-revokes rslot before Phase 2 reuses rslot
        oz::IPCMessage rep{};
        rep.data[0] = static_cast<std::uint64_t>(static_cast<std::int64_t>(bres));
        rr = oz::sys_reply_and_recv(g_cdt_srv_ep, &rep, &req, 0, rslot);
    }
    if (rr != 0) {
        oz::g_slot_allocator.free(rslot);
    }
    worker_exit();
}

static void cdt_notif_waiter_worker() {
    std::uint64_t badge = 0;
    g_cdt_waiter_res = oz::sys_notification_wait(g_cdt_target_obj, &badge);
    worker_exit();
}

static std::uint32_t g_cdt_fault_ep_srv = 0;
static volatile std::int64_t g_cdt_fault_recv_res = -1;
static volatile std::uint64_t g_cdt_fault_recv_badge = 0;
static volatile std::uint64_t g_cdt_fault_recv_vec = 0;

static void cdt_fault_pager_worker() {
    oz::SysInvokeResult r = oz::sys_invoke_ipc(
        oz::pack_ipc_ctrl(oz::Syscall::ReplyRecv),
        oz::to_root_cptr(g_cdt_fault_ep_srv));
    g_cdt_fault_recv_res = r.code;
    g_cdt_fault_recv_badge = r.badge;
    g_cdt_fault_recv_vec = r.rsi;
    while (true) {
        __asm__ volatile("pause" ::: "memory");
    }
}

static void cdt_fault_worker() {
    volatile std::uint64_t* bad = reinterpret_cast<volatile std::uint64_t*>(0x000012340000ULL);
    *bad = 0xDEADULL;
    worker_exit();
}


static void cdt_blocking_sender_worker() {
    oz::IPCMessage msg{};
    oz::IPCMessage rep{};
    oz::sys_call(g_cdt_target_obj, &msg, &rep);
    worker_exit();
}

static void run_cdt_binding_cslot_tests() {
    oz::sys_debug_print("\n\r--- 30. CDT Internal Binding CSlot Regression Tests ---\n\r");

    std::uint32_t srv_c = 0, srv_s = 0;
    oz::sys_endpoint_create(oz::CAP_RAM, &srv_c, &srv_s);
    g_cdt_srv_ep = srv_s;
    std::uint32_t srv_tcb = ktest_make_worker(cdt_loan_server_worker, 0x700940000000ULL);
    std::uint32_t srv_bat = oz::sys_sched_node_create(oz::CAP_RAM);
    oz::sys_tcb_bind_sched_node(srv_tcb, srv_bat);
    ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000); // parks server in ReplyAndRecv

    auto loan_call = [&](std::uint64_t mode, std::uint32_t cap) -> int {
        g_cdt_srv_bind_res = -1;
        g_cdt_srv_mid_check = -1;
        oz::SysInvokeResult res = oz::sys_invoke_ipc(
            oz::pack_ipc_ctrl(oz::Syscall::Call, false, oz::IpcSendCapMode::COPY_REVOKE),
            oz::to_root_cptr(srv_c),
            mode, 0, 0, 0, 0,
            oz::to_root_cptr(cap),
            0);
        return static_cast<int>(res.code);
    };

    // (1) TCBOp::SetVSpace: Call(COPY_REVOKE), Revoke, Delete reparent
    {
        std::uint32_t tcb = oz::sys_tcb_create(oz::CAP_RAM);
        oz::sys_tcb_set_cspace(tcb, oz::CAP_SELF_CSPACE);
        oz::sys_tcb_set_context(tcb, 0x00400000ULL, 0x700941001000ULL);
        std::uint32_t tfn = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t tbat = oz::sys_sched_node_create(oz::CAP_RAM);
        ktest_bind_tcb_fault_notif(tcb, tfn, 0xCD11ULL);
        oz::sys_tcb_bind_sched_node(tcb, tbat);

        std::uint32_t vs = oz::sys_vspace_create(oz::CAP_RAM);
        std::uint32_t code_fr = oz::sys_frame_alloc(oz::CAP_RAM, 1);
        constexpr std::uint64_t TMP_CDT_VA = 0x700941400000ULL;
        oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, code_fr, TMP_CDT_VA, 0x03, 4096);
        volatile std::uint8_t* p_cdt = reinterpret_cast<volatile std::uint8_t*>(TMP_CDT_VA);
        p_cdt[0] = 0xEB; p_cdt[1] = 0xFE; // jmp $
        oz::sys_vspace_unmap(oz::CAP_SELF_VSPACE, TMP_CDT_VA);
        oz::sys_vspace_map_with_pagetables(vs, oz::CAP_RAM, code_fr, 0x00400000ULL, 0x02, 4096);

        g_cdt_target_obj = tcb;
        g_cdt_extra_arg = tbat;
        int cr = loan_call(1, vs);
        std::uint64_t fb = 0;
        bool mid_silent = (oz::sys_notification_poll(tfn, &fb) == oz::SYS_ERR_WOULDBLOCK);
        SchedResult after_reply_sw = ktest_switch(oz::CAP_ROOT_SCHED_NODE, tbat, 50000);
        bool copy_revoke_ok = (cr == 0 && g_cdt_srv_bind_res == 0 &&
                               g_cdt_srv_mid_check == static_cast<int>(SchedReason::TIMEOUT) &&
                               mid_silent &&
                               after_reply_sw.reason == SchedReason::BLOCKED &&
                               oz::sys_notification_poll(tfn, &fb) == 0 && fb == 0xCD11ULL);

        int b2 = oz::sys_tcb_set_vspace(tcb, vs);
        int rf2 = oz::sys_tcb_resume_fault(tcb);
        SchedResult sw2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, tbat, 2000);
        bool pre_rev_ok = (sw2.reason == SchedReason::TIMEOUT &&
                           oz::sys_notification_poll(tfn, &fb) == oz::SYS_ERR_WOULDBLOCK);
        oz::sys_cap_revoke(vs);
        SchedResult after_rev_sw = ktest_switch(oz::CAP_ROOT_SCHED_NODE, tbat, 50000);
        bool revoke_ok = (b2 == 0 && rf2 == 0 && pre_rev_ok &&
                          after_rev_sw.reason == SchedReason::BLOCKED &&
                          oz::sys_notification_poll(tfn, &fb) == 0 && fb == 0xCD11ULL);

        std::uint32_t vs_child = oz::sys_cap_mint(vs, oz::CapRights::ALL.raw());
        int b3 = oz::sys_tcb_set_vspace(tcb, vs_child);
        int rf3 = oz::sys_tcb_resume_fault(tcb);
        oz::sys_cap_delete(vs_child); // reparented to vs, binding preserved
        SchedResult sw3 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, tbat, 2000);
        bool del_child_ok = (sw3.reason == SchedReason::TIMEOUT &&
                             oz::sys_notification_poll(tfn, &fb) == oz::SYS_ERR_WOULDBLOCK);
        oz::sys_cap_delete(vs); // reparented to Ram, binding still preserved
        SchedResult sw4 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, tbat, 2000);
        bool del_parent_ok = (sw4.reason == SchedReason::TIMEOUT &&
                              oz::sys_notification_poll(tfn, &fb) == oz::SYS_ERR_WOULDBLOCK);
        oz::sys_cap_delete(tbat);
        oz::sys_cap_delete(tcb);
        oz::sys_cap_delete(tfn);
        oz::sys_cap_revoke(code_fr);
        oz::sys_cap_delete(code_fr);
        bool delete_reparent_ok = (b3 == 0 && rf3 == 0 && del_child_ok && del_parent_ok);

        TEST_REPORT("KTEST", "CDT Binding [1/8] TCBOp::SetVSpace (CopyRevoke/Revoke/Delete reparent)",
                    copy_revoke_ok && revoke_ok && delete_reparent_ok);
    }

    // (2) TCBOp::SetFaultEp: Call(COPY_REVOKE), Revoke, Delete reparent
    {
        std::uint32_t fep_c = 0, fep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &fep_c, &fep_s);
        std::uint32_t ft_fn = oz::sys_notification_create(oz::CAP_RAM);

        // (a) CopyRevoke auto-unbinds before #PF runs
        std::uint32_t ft1 = ktest_make_worker(cdt_fault_worker, 0x700942000000ULL);
        std::uint32_t fb1 = oz::sys_sched_node_create(oz::CAP_RAM);
        ktest_bind_tcb_fault_notif(ft1, ft_fn, 0xCD01ULL);
        oz::sys_tcb_bind_sched_node(ft1, fb1);
        g_cdt_target_obj = ft1;
        int cr = loan_call(2, fep_c);
        SchedResult r1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, fb1, 50000);
        std::uint64_t b_cd1 = 0;
        bool copy_revoke_ok = (cr == 0 && g_cdt_srv_bind_res == 0 &&
                               r1.reason == SchedReason::BLOCKED &&
                               oz::sys_notification_poll(ft_fn, &b_cd1) == 0 &&
                               b_cd1 == 0xCD01ULL &&
                               oz::sys_tcb_cancel_ipc(ft1) == oz::SYS_ERR_INVALID_STATE);
        oz::sys_cap_delete(fb1);
        oz::sys_cap_delete(ft1);

        // (b) CNodeOp::Revoke on minted fault ep unbinds immediately
        std::uint32_t ft2 = ktest_make_worker(cdt_fault_worker, 0x700943000000ULL);
        std::uint32_t fb2 = oz::sys_sched_node_create(oz::CAP_RAM);
        ktest_bind_tcb_fault_notif(ft2, ft_fn, 0xCD02ULL);
        oz::sys_tcb_bind_sched_node(ft2, fb2);
        std::uint32_t fep_mint = oz::sys_cap_mint(fep_c, oz::CapRights::ALL.raw(), 0xFACE);
        oz::sys_tcb_set_fault_endpoint(ft2, fep_mint);
        oz::sys_cap_revoke(fep_c);
        SchedResult r2 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, fb2, 50000);
        std::uint64_t b_cd2 = 0;
        bool revoke_ok = (r2.reason == SchedReason::BLOCKED &&
                          oz::sys_notification_poll(ft_fn, &b_cd2) == 0 &&
                          b_cd2 == 0xCD02ULL &&
                          oz::sys_tcb_cancel_ipc(ft2) == oz::SYS_ERR_INVALID_STATE);
        oz::sys_cap_delete(fep_mint);
        oz::sys_cap_delete(fb2);
        oz::sys_cap_delete(ft2);

        // (c) Delete reparent preserves fault delivery to fep_s
        g_cdt_fault_ep_srv = fep_s;
        g_cdt_fault_recv_res = -1;
        g_cdt_fault_recv_badge = 0;
        g_cdt_fault_recv_vec = 0;
        std::uint32_t pg_tcb = ktest_make_worker(cdt_fault_pager_worker, 0x700944800000ULL);
        std::uint32_t pg_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(pg_tcb, pg_bat);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, pg_bat, 50000); // Pager blocks waiting on fep_s

        std::uint32_t ft3 = ktest_make_worker(cdt_fault_worker, 0x700944000000ULL);
        std::uint32_t fb3 = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(ft3, fb3);
        std::uint32_t fep_tmp = oz::sys_cap_mint(fep_c, oz::CapRights::ALL.raw(), 0xBADC);
        oz::sys_tcb_set_fault_endpoint(ft3, fep_tmp);
        oz::sys_cap_delete(fep_tmp); // fault_ep_cslot reparented to fep_c, kept alive
        SchedResult r3 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, fb3, 2000);
        bool delete_reparent_ok = (r3.reason == SchedReason::TIMEOUT &&
                                   g_cdt_fault_recv_res == 0 &&
                                   g_cdt_fault_recv_badge == 0xBADCULL &&
                                   g_cdt_fault_recv_vec == 14);
        oz::sys_cap_delete(pg_bat);
        oz::sys_cap_delete(pg_tcb);
        oz::sys_cap_delete(fb3);
        oz::sys_cap_delete(ft3);
        oz::sys_cap_delete(ft_fn);
        oz::sys_cap_delete(fep_c);
        oz::sys_cap_delete(fep_s);

        TEST_REPORT("KTEST", "CDT Binding [2/8] TCBOp::SetFaultEp (CopyRevoke/Revoke/Delete reparent)",
                    copy_revoke_ok && revoke_ok && delete_reparent_ok);
    }

    // (3) TCBOp::SetFaultNotif: Call(COPY_REVOKE), Revoke, Delete reparent
    {
        // (a) CopyRevoke: once Reply finishes and root RecvNotification is deleted, waiter wakes with CANCELLED
        std::uint32_t n1 = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t n1_send = oz::sys_notification_create_sender(n1);
        std::uint32_t n1_wait = oz::sys_cap_mint(n1, oz::CapRights::ALL.raw());
        std::uint32_t w_tcb = ktest_make_worker(cdt_notif_waiter_worker, 0x700945000000ULL);
        std::uint32_t w_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(w_tcb, w_bat);
        g_cdt_target_obj = n1_wait;
        g_cdt_waiter_res = 0;
        SchedResult sw1 = ktest_switch(oz::CAP_ROOT_SCHED_NODE, w_bat, 50000);
        oz::sys_cap_delete(n1_wait);

        std::uint32_t target_tcb = oz::sys_tcb_create(oz::CAP_RAM);
        g_cdt_target_obj = target_tcb;
        g_cdt_extra_arg = 0x55;
        int cr = loan_call(3, n1_send);
        oz::sys_cap_delete(n1_send);
        oz::sys_cap_revoke(n1); // Revokes BoundNotifWaiterData -> wakes w1 with CANCELLED
        oz::sys_cap_delete(n1);
        SchedResult sw1_end = ktest_switch(oz::CAP_ROOT_SCHED_NODE, w_bat, 50000);
        bool copy_revoke_ok = (sw1.reason == SchedReason::BLOCKED &&
                               cr == 0 && g_cdt_srv_bind_res == 0 &&
                               sw1_end.reason == SchedReason::ORPHANED &&
                               g_cdt_waiter_res == oz::SYS_ERR_CANCELLED);
        oz::sys_cap_delete(target_tcb);
        oz::sys_cap_delete(w_bat);
        oz::sys_cap_delete(w_tcb);

        // (b) CNodeOp::Revoke + (c) Delete reparent on SendNotification child
        std::uint32_t n2 = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t n2_send = oz::sys_notification_create_sender(n2);
        std::uint32_t n2_child = oz::sys_cap_mint(n2_send, oz::CapRights::for_send_notification(oz::SlotRights::ALL, oz::CommRights::ALL).raw(), 0x77);
        std::uint32_t w2_tcb = ktest_make_worker(cdt_notif_waiter_worker, 0x700946000000ULL);
        std::uint32_t w2_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(w2_tcb, w2_bat);
        g_cdt_target_obj = n2;
        g_cdt_waiter_res = 0;
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, w2_bat, 50000);

        std::uint32_t t2 = oz::sys_tcb_create(oz::CAP_RAM);
        ktest_bind_tcb_fault_notif(t2, n2_child, 0);
        oz::sys_cap_revoke(n2_send); // revokes n2_child and t2->fault_notif_cslot
        ktest_bind_tcb_fault_notif(t2, n2_send, 0x88);
        oz::sys_cap_delete(n2_send); // reparents fault_notif_cslot under n2
        SchedResult sw2_mid = ktest_switch(oz::CAP_ROOT_SCHED_NODE, w2_bat, 50000);
        bool alive_after_delete = (sw2_mid.reason == SchedReason::BLOCKED && g_cdt_waiter_res == 0);
        oz::sys_cap_revoke(n2); // Revokes BoundNotifWaiterData -> wakes w2 with CANCELLED
        oz::sys_cap_delete(n2);
        SchedResult sw2_end = ktest_switch(oz::CAP_ROOT_SCHED_NODE, w2_bat, 50000);
        bool woke_after_recv_delete = (sw2_end.reason == SchedReason::ORPHANED &&
                                       g_cdt_waiter_res == oz::SYS_ERR_CANCELLED);
        oz::sys_cap_delete(t2);
        oz::sys_cap_delete(n2_child);
        oz::sys_cap_delete(w2_bat);
        oz::sys_cap_delete(w2_tcb);

        TEST_REPORT("KTEST", "CDT Binding [3/8] TCBOp::SetFaultNotif (CopyRevoke/Revoke/Delete reparent)",
                    copy_revoke_ok && alive_after_delete && woke_after_recv_delete);
    }

    // (4) TCBOp::BindSchedNode: Call(COPY_REVOKE), Revoke, Delete reparent
    {
        std::uint32_t tcb = ktest_make_worker(cdt_spin_worker, 0x700947000000ULL);
        std::uint32_t bat = oz::sys_sched_node_create(oz::CAP_RAM);
        g_cdt_target_obj = tcb;
        int cr = loan_call(4, bat);
        SchedResult sw_after_reply = ktest_switch(oz::CAP_ROOT_SCHED_NODE, bat, 10000);
        bool copy_revoke_ok = (cr == 0 && g_cdt_srv_bind_res == 0 &&
                               sw_after_reply.reason == SchedReason::ORPHANED);

        std::uint32_t bat_child = oz::sys_cap_mint(bat, oz::CapRights::ALL.raw());
        oz::sys_tcb_bind_sched_node(tcb, bat_child);
        SchedResult sw_bound = ktest_switch(oz::CAP_ROOT_SCHED_NODE, bat, 2000);
        oz::sys_cap_revoke(bat);
        SchedResult sw_revoked = ktest_switch(oz::CAP_ROOT_SCHED_NODE, bat, 2000);
        bool revoke_ok = (sw_bound.reason == SchedReason::TIMEOUT &&
                          sw_revoked.reason == SchedReason::ORPHANED);

        std::uint32_t bat_child2 = oz::sys_cap_mint(bat, oz::CapRights::ALL.raw());
        oz::sys_tcb_bind_sched_node(tcb, bat_child2);
        oz::sys_cap_delete(bat_child2); // reparented to bat, binding stays!
        SchedResult sw_reparented = ktest_switch(oz::CAP_ROOT_SCHED_NODE, bat, 2000);
        bool delete_reparent_ok = (sw_reparented.reason == SchedReason::TIMEOUT);

        oz::sys_cap_delete(bat_child);
        oz::sys_cap_revoke(bat);
        oz::sys_cap_delete(bat);
        oz::sys_cap_delete(tcb);

        TEST_REPORT("KTEST", "CDT Binding [4/8] TCBOp::BindSchedNode (CopyRevoke/Revoke/Delete reparent)",
                    copy_revoke_ok && revoke_ok && delete_reparent_ok);
    }

    // (5) RecvNotificationOp::BindParent: Call(COPY_REVOKE), Revoke, Delete reparent
    {
        std::uint32_t parent_n = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t parent_s = oz::sys_notification_create_sender(parent_n);
        std::uint32_t child_n = oz::sys_notification_create(oz::CAP_RAM);
        g_cdt_target_obj = child_n;
        g_cdt_extra_arg = 0x10;
        int cr = loan_call(5, parent_s);
        std::uint64_t b_loan = 0;
        int p1 = oz::sys_notification_poll(parent_n, &b_loan);
        ktest_notif_signal(child_n, 0x01); // parent must already be unbound after Reply!
        std::uint64_t b_after = 0;
        int p2 = oz::sys_notification_poll(parent_n, &b_after);
        std::uint64_t dummy = 0;
        oz::sys_notification_poll(child_n, &dummy);
        bool copy_revoke_ok = (cr == 0 && g_cdt_srv_bind_res == 0 && g_cdt_srv_mid_check == 0 &&
                               p1 == 0 && b_loan == 0x10 && p2 == oz::SYS_ERR_WOULDBLOCK);

        std::uint32_t p_child = oz::sys_notification_create_sender(parent_n);
        oz::sys_notification_bind_parent(child_n, p_child, 0x20);
        oz::sys_cap_revoke(parent_n);
        ktest_notif_signal(child_n, 0x01);
        int p3 = oz::sys_notification_poll(parent_n, &b_after);
        oz::sys_notification_poll(child_n, &dummy);
        bool revoke_ok = (p3 == oz::SYS_ERR_WOULDBLOCK);

        std::uint32_t p_child2 = oz::sys_notification_create_sender(parent_n);
        oz::sys_notification_bind_parent(child_n, p_child2, 0x40);
        oz::sys_cap_delete(p_child2);
        ktest_notif_signal(child_n, 0x01);
        std::uint64_t b_del = 0;
        int p4 = oz::sys_notification_poll(parent_n, &b_del);
        bool delete_reparent_ok = (p4 == 0 && b_del == 0x40);

        oz::sys_cap_delete(p_child);
        oz::sys_cap_delete(child_n);
        oz::sys_cap_delete(parent_s);
        oz::sys_cap_delete(parent_n);

        TEST_REPORT("KTEST", "CDT Binding [5/8] RecvNotificationOp::BindParent (CopyRevoke/Revoke/Delete reparent)",
                    copy_revoke_ok && revoke_ok && delete_reparent_ok);
    }

    // (6) RecvEndpointOp::BindNotification: Call(COPY_REVOKE), Revoke, Delete reparent
    {
        std::uint32_t ep_c = 0, ep_s = 0;
        oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
        std::uint32_t n = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t ns = oz::sys_notification_create_sender(n);

        g_cdt_target_obj = ep_s;
        g_cdt_extra_arg = 0x111;
        int cr = loan_call(6, ns);
        // Trigger a blocking Call on ep_c -> since bound_notif_cslot was auto-revoked, n must NOT signal!
        g_cdt_target_obj = ep_c;
        std::uint32_t sc_tcb = ktest_make_worker(cdt_blocking_sender_worker, 0x700948000000ULL);
        std::uint32_t sc_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(sc_tcb, sc_bat);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, sc_bat, 50000);
        std::uint64_t badge = 0;
        int poll_after_reply = oz::sys_notification_poll(n, &badge);
        bool copy_revoke_ok = (cr == 0 && g_cdt_srv_bind_res == 0 &&
                               poll_after_reply == oz::SYS_ERR_WOULDBLOCK);
        oz::sys_cap_revoke(sc_bat);
        oz::sys_cap_delete(sc_bat);
        oz::sys_cap_delete(sc_tcb);

        std::uint32_t n_child = oz::sys_notification_create_sender(n);
        oz::sys_endpoint_bind_notification(ep_s, n_child, 0x222);
        oz::sys_cap_revoke(n);
        std::uint32_t sc2_tcb = ktest_make_worker(cdt_blocking_sender_worker, 0x700949000000ULL);
        std::uint32_t sc2_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(sc2_tcb, sc2_bat);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, sc2_bat, 50000);
        int poll_after_rev = oz::sys_notification_poll(n, &badge);
        bool revoke_ok = (poll_after_rev == oz::SYS_ERR_WOULDBLOCK);
        oz::sys_cap_revoke(sc2_bat);
        oz::sys_cap_delete(sc2_bat);
        oz::sys_cap_delete(sc2_tcb);

        std::uint32_t n_child2 = oz::sys_notification_create_sender(n);
        oz::sys_endpoint_bind_notification(ep_s, n_child2, 0x444);
        oz::sys_cap_delete(n_child2);
        std::uint32_t sc3_tcb = ktest_make_worker(cdt_blocking_sender_worker, 0x70094A000000ULL);
        std::uint32_t sc3_bat = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(sc3_tcb, sc3_bat);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, sc3_bat, 50000);
        int poll_after_del = oz::sys_notification_poll(n, &badge);
        bool delete_reparent_ok = (poll_after_del == 0 && badge == 0x444);
        oz::sys_cap_delete(n_child);
        oz::sys_cap_revoke(sc3_bat);
        oz::sys_cap_delete(sc3_bat);
        oz::sys_cap_delete(sc3_tcb);
        oz::sys_cap_delete(ns);
        oz::sys_cap_delete(n);
        oz::sys_cap_delete(ep_c);
        oz::sys_cap_delete(ep_s);

        TEST_REPORT("KTEST", "CDT Binding [6/8] RecvEndpointOp::BindNotification (CopyRevoke/Revoke/Delete reparent)",
                    copy_revoke_ok && revoke_ok && delete_reparent_ok);
    }

    // (7) SchedNodeOp::BindNotif: Call(COPY_REVOKE), Revoke, Delete reparent
    {
        std::uint32_t bat = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t tcb = ktest_make_worker(cdt_spin_worker, 0x70094B000000ULL);
        std::uint32_t n = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t ns = oz::sys_notification_create_sender(n);

        g_cdt_target_obj = bat;
        g_cdt_extra_arg = 0x11;
        int cr = loan_call(7, ns);
        // Reply auto-revoked bat->bound_notif_cslot; BindSchedNode transitions Unready->Ready but does NOT signal unbound n
        oz::sys_tcb_bind_sched_node(tcb, bat);
        std::uint64_t badge = 0;
        int poll_after_reply = oz::sys_notification_poll(n, &badge);
        oz::sys_tcb_bind_sched_node(tcb, 0);
        bool copy_revoke_ok = (cr == 0 && g_cdt_srv_bind_res == 0 &&
                               poll_after_reply == oz::SYS_ERR_WOULDBLOCK);

        std::uint32_t n_child = oz::sys_notification_create_sender(n);
        oz::sys_sched_node_bind_notification(bat, n_child, 0x22);
        oz::sys_cap_revoke(n);
        oz::sys_tcb_bind_sched_node(tcb, bat);
        int poll_after_rev = oz::sys_notification_poll(n, &badge);
        oz::sys_tcb_bind_sched_node(tcb, 0);
        bool revoke_ok = (poll_after_rev == oz::SYS_ERR_WOULDBLOCK);

        std::uint32_t n_child2 = oz::sys_notification_create_sender(n);
        oz::sys_sched_node_bind_notification(bat, n_child2, 0x44);
        oz::sys_cap_delete(n_child2);
        oz::sys_tcb_bind_sched_node(tcb, bat);
        int poll_after_del = oz::sys_notification_poll(n, &badge);
        bool delete_reparent_ok = (poll_after_del == 0 && badge == 0x44);

        oz::sys_cap_delete(n_child);

        oz::sys_cap_delete(bat);
        oz::sys_cap_delete(tcb);
        oz::sys_cap_delete(ns);
        oz::sys_cap_delete(n);

        TEST_REPORT("KTEST", "CDT Binding [7/8] SchedNodeOp::BindNotif (CopyRevoke/Revoke/Delete reparent)",
                    copy_revoke_ok && revoke_ok && delete_reparent_ok);
    }

    // (8) IRQOp::SetNotification: Call(COPY_REVOKE), Revoke, Delete reparent
    {
        std::uint32_t irq = ktest_get_bsp_irq(240);
        std::uint32_t n = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t ns = oz::sys_notification_create_sender(n);

        auto fire_irq_and_check = [&](bool trigger_in_caller) -> bool {
            oz::sys_irq_configure_budget(irq, 50000, 0);
            oz::sys_irq_ack(irq);
            int trig_res = trigger_in_caller ? oz::sys_irq_trigger(irq) : loan_call(8, ns);
            return trig_res == 0;
        };

        // (a) CopyRevoke: server binds rslot to irq and triggers BEFORE Reply, then Replies (auto-revoking irq_notif_cslot).
        g_cdt_target_obj = irq;
        g_cdt_extra_arg = 0x101;
        oz::sys_irq_configure_budget(irq, 50000, 0);
        oz::sys_irq_ack(irq);
        int cr = loan_call(8, ns);
        std::uint64_t b1 = 0;
        int p1 = oz::sys_notification_poll(n, &b1);

        // Now after Reply (irq_notif_cslot auto-revoked), triggering MUST NOT signal n!
        bool fired_after_reply = fire_irq_and_check(true);
        std::uint64_t b2 = 0;
        int p2 = oz::sys_notification_poll(n, &b2);
        bool copy_revoke_ok = (irq != oz::INVALID_CAP_ID && cr == 0 && g_cdt_srv_bind_res == 0 &&
                               g_cdt_srv_mid_check == 0 && p1 == 0 && b1 == 0x101 &&
                               fired_after_reply && p2 == oz::SYS_ERR_WOULDBLOCK);

        // (b) CNodeOp::Revoke on n revokes n_child and irq->irq_notif_cslot
        std::uint32_t n_child = oz::sys_notification_create_sender(n);
        oz::sys_irq_set_notification(irq, n_child, 0x202);
        oz::sys_cap_revoke(n);
        bool fired_after_rev = fire_irq_and_check(true);
        int p3 = oz::sys_notification_poll(n, &b2);
        bool revoke_ok = (fired_after_rev && p3 == oz::SYS_ERR_WOULDBLOCK);

        // (c) Delete(n_child2) reparents irq->irq_notif_cslot and preserves signal 0x404
        std::uint32_t n_child2 = oz::sys_notification_create_sender(n);
        oz::sys_irq_set_notification(irq, n_child2, 0x404);
        oz::sys_cap_delete(n_child2);
        bool fired_after_del = fire_irq_and_check(true);
        std::uint64_t b4 = 0;
        int p4 = oz::sys_notification_poll(n, &b4);
        bool delete_reparent_ok = (fired_after_del && p4 == 0 && b4 == 0x404);

        oz::sys_cap_delete(n_child);
        oz::sys_cap_delete(irq);
        oz::sys_cap_delete(ns);
        oz::sys_cap_delete(n);

        TEST_REPORT("KTEST", "CDT Binding [8/8] IRQOp::SetNotification (CopyRevoke/Revoke/Delete reparent)",
                    copy_revoke_ok && revoke_ok && delete_reparent_ok);
    }

    // Shutdown loan server cleanly
    {
        oz::IPCMessage msg{}, rep{};
        msg.data[0] = 99;
        oz::sys_call(srv_c, &msg, &rep);
    }
    oz::sys_cap_delete(srv_bat);
    oz::sys_cap_delete(srv_tcb);
    oz::sys_cap_delete(srv_c);
    oz::sys_cap_delete(srv_s);
}

REGISTER_TEST_SUITE("cap/cdt_binding_cslot", run_cdt_binding_cslot_tests);

} // namespace
} // namespace oz::ktest
