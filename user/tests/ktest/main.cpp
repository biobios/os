#define OZ_TESTING_KERNEL_CNODE 1
#include "syscall.hpp"
#include "ioas_manager.hpp"
#include "core/cap/CNode.hpp"
#include "sub_cspace.hpp"
#include "vspace_manager.hpp"
#include "heap_provider.hpp"
#include "ipc.hpp"
#include "io.hpp"
#include <oz/Result.hpp>
#include <new>
#include "../common/test_harness.hpp"

namespace oz {
[[noreturn]] void kernel_panic(const char* msg) {
    oz::sys_debug_print("[KTEST PANIC] ");
    oz::sys_debug_print(msg);
    oz::sys_debug_print("\n\r");
    oz::sys_exit(1);
    for (;;) {}
}
void RefTraits<CNode>::add_ref(CNode* ptr) { if (ptr) ptr->add_ref(); }
void RefTraits<CNode>::release(CNode* ptr) { if (ptr) (void)ptr->release_ref(); }
void RefTraits<PciDeviceEntry>::add_ref(PciDeviceEntry*) {}
void RefTraits<PciDeviceEntry>::release(PciDeviceEntry*) {}
void cdt_insert_child(CdtRoot* /*parent*/, CdtLink* /*child*/) {}
void cdt_insert_child(CdtNode* /*parent*/, CdtLink* /*child*/) {}
void cdt_remove_and_reparent(CdtLink* target) {
    if (target && !target->is_internal_cdt_node()) {
        auto* node = reinterpret_cast<CdtNode*>(target);
        void* raw = reinterpret_cast<std::uint8_t*>(node) + 32;
        if (target->type() == CapType::CNode) {
            std::destroy_at(reinterpret_cast<CNodeData*>(raw));
        } else if (target->type() == CapType::Frame) {
            std::destroy_at(reinterpret_cast<FrameData*>(raw));
        }
        __builtin_memset(raw, 0, 32);
        node->reset_node();
    }
}
}

[[maybe_unused]] static void print_hex(std::uint64_t val) {
    char buf[17];
    for (int i = 15; i >= 0; --i) {
        int nibble = static_cast<int>((val >> (i * 4)) & 0xF);
        buf[15 - i] = static_cast<char>((nibble < 10) ? ('0' + nibble) : ('A' + nibble - 10));
    }
    buf[16] = '\0';
    oz::sys_debug_print(buf);
}

static void clear_slot(std::uint32_t slot) {
    oz::sys_cap_delete(slot);
}

// Helper wrappers for tests that exercise non-Notification features using a RecvNotification slot as a doorbell.
// Temporary SendNotification caps are deleted immediately; CDT reparents any internal binding CSlot under recv_notif.
static int ktest_notif_signal(std::uint32_t recv_notif, std::uint64_t lo, std::uint64_t hi = 0) {
    oz::CapInfo info{};
    if (oz::sys_cap_identify(recv_notif, &info) != 0) return oz::SYS_ERR_INVALID_CPTR;
    if (info.type == static_cast<std::uint8_t>(oz::CapType::SendNotification)) {
        return oz::sys_notification_signal(recv_notif, lo, hi);
    }
    if (info.type != static_cast<std::uint8_t>(oz::CapType::RecvNotification)) {
        return oz::SYS_ERR_INVALID_TYPE;
    }
    std::uint32_t send_cap = oz::sys_notification_create_sender(recv_notif);
    if (send_cap == oz::INVALID_CAP_ID) return oz::SYS_ERR_PERM;
    int res = oz::sys_notification_signal(send_cap, lo, hi);
    oz::sys_cap_delete(send_cap);
    return res;
}

static int ktest_bind_ep_notif(std::uint32_t ep, std::uint32_t recv_notif, std::uint64_t lo, std::uint64_t hi = 0) {
    if (recv_notif == 0 || recv_notif == oz::INVALID_CAP_ID) {
        return oz::sys_endpoint_bind_notification(ep, 0, 0, 0);
    }
    oz::CapInfo info{};
    if (oz::sys_cap_identify(recv_notif, &info) != 0) return oz::SYS_ERR_INVALID_CPTR;
    if (info.type == static_cast<std::uint8_t>(oz::CapType::SendNotification)) {
        return oz::sys_endpoint_bind_notification(ep, recv_notif, lo, hi);
    }
    if (info.type != static_cast<std::uint8_t>(oz::CapType::RecvNotification)) {
        return oz::SYS_ERR_INVALID_TYPE;
    }
    std::uint32_t send_cap = oz::sys_notification_create_sender(recv_notif);
    if (send_cap == oz::INVALID_CAP_ID) return oz::SYS_ERR_PERM;
    int res = oz::sys_endpoint_bind_notification(ep, send_cap, lo, hi);
    oz::sys_cap_delete(send_cap);
    return res;
}


// Local ktest helper for stateless Switch + Pull GetState compatibility.
enum class SchedReason : std::uint64_t {
    NONE      = 0,
    TIMEOUT   = 1,
    BLOCKED   = 3,
    PREEMPTED = 5,
    ORPHANED  = 7,
    REVOKED   = 8
};

struct SchedResult {
    SchedReason   reason{SchedReason::NONE};
    std::uint64_t detail{0};
};

static inline SchedResult ktest_switch(std::uint32_t caller_cap, std::uint32_t callee_cap, std::uint64_t time_limit_us = 0) {
    std::int64_t sw = oz::sys_sched_node_switch(caller_cap, callee_cap, time_limit_us);
    if (sw != 0) {
        return SchedResult{static_cast<SchedReason>(sw), 0};
    }
    oz::SchedNodeStateInfo st{};
    int sr = oz::sys_sched_node_get_state(callee_cap, &st);
    if (sr == oz::SYS_ERR_INVALID_CPTR || sr == oz::SYS_ERR_INVALID_TYPE) {
        return SchedResult{SchedReason::REVOKED, 0};
    }
    if (sr != 0) {
        return SchedResult{static_cast<SchedReason>(sr), 0};
    }
    if (st.remaining_us == 0) {
        return SchedResult{SchedReason::TIMEOUT, 0};
    }
    if (!st.has_tcb && !st.has_callee) {
        return SchedResult{SchedReason::ORPHANED, 0};
    }
    if (st.dispatch_state == oz::SchedNodeDispatchState::Unready) {
        return SchedResult{SchedReason::BLOCKED, 0};
    }
    return SchedResult{SchedReason::REVOKED, 0};
}

static int ktest_bind_sched_node_notif(std::uint32_t sched, std::uint32_t recv_notif, std::uint64_t lo, std::uint64_t hi = 0) {
    if (recv_notif == 0 || recv_notif == oz::INVALID_CAP_ID) {
        return oz::sys_sched_node_bind_notification(sched, 0, 0, 0);
    }
    oz::CapInfo info{};
    if (oz::sys_cap_identify(recv_notif, &info) != 0) return oz::SYS_ERR_INVALID_CPTR;
    if (info.type == static_cast<std::uint8_t>(oz::CapType::SendNotification)) {
        return oz::sys_sched_node_bind_notification(sched, recv_notif, lo, hi);
    }
    if (info.type != static_cast<std::uint8_t>(oz::CapType::RecvNotification)) {
        return oz::SYS_ERR_INVALID_TYPE;
    }
    std::uint32_t send_cap = oz::sys_notification_create_sender(recv_notif);
    if (send_cap == oz::INVALID_CAP_ID) return oz::SYS_ERR_PERM;
    int res = oz::sys_sched_node_bind_notification(sched, send_cap, lo, hi);
    oz::sys_cap_delete(send_cap);
    return res;
}

static int ktest_bind_tcb_fault_notif(std::uint32_t tcb, std::uint32_t recv_notif, std::uint64_t lo, std::uint64_t hi = 0) {
    if (recv_notif == 0 || recv_notif == oz::INVALID_CAP_ID) {
        return oz::sys_tcb_set_fault_notification(tcb, 0, 0, 0);
    }
    oz::CapInfo info{};
    if (oz::sys_cap_identify(recv_notif, &info) != 0) return oz::SYS_ERR_INVALID_CPTR;
    if (info.type == static_cast<std::uint8_t>(oz::CapType::SendNotification)) {
        return oz::sys_tcb_set_fault_notification(tcb, recv_notif, lo, hi);
    }
    if (info.type != static_cast<std::uint8_t>(oz::CapType::RecvNotification)) {
        return oz::SYS_ERR_INVALID_TYPE;
    }
    std::uint32_t send_cap = oz::sys_notification_create_sender(recv_notif);
    if (send_cap == oz::INVALID_CAP_ID) return oz::SYS_ERR_PERM;
    int res = oz::sys_tcb_set_fault_notification(tcb, send_cap, lo, hi);
    oz::sys_cap_delete(send_cap);
    return res;
}

static int ktest_bind_irq_notif(std::uint32_t irq, std::uint32_t recv_notif, std::uint64_t lo, std::uint64_t hi = 0) {
    if (recv_notif == 0 || recv_notif == oz::INVALID_CAP_ID) {
        return oz::sys_irq_set_notification(irq, 0, 0, 0);
    }
    oz::CapInfo info{};
    if (oz::sys_cap_identify(recv_notif, &info) != 0) return oz::SYS_ERR_INVALID_CPTR;
    if (info.type == static_cast<std::uint8_t>(oz::CapType::SendNotification)) {
        return oz::sys_irq_set_notification(irq, recv_notif, lo, hi);
    }
    if (info.type != static_cast<std::uint8_t>(oz::CapType::RecvNotification)) {
        return oz::SYS_ERR_INVALID_TYPE;
    }
    std::uint32_t send_cap = oz::sys_notification_create_sender(recv_notif);
    if (send_cap == oz::INVALID_CAP_ID) return oz::SYS_ERR_PERM;
    int res = oz::sys_irq_set_notification(irq, send_cap, lo, hi);
    oz::sys_cap_delete(send_cap);
    return res;
}

static int ktest_bind_irq_budget_notif(std::uint32_t irq, std::uint32_t recv_notif, std::uint64_t lo, std::uint64_t hi = 0) {
    if (recv_notif == 0 || recv_notif == oz::INVALID_CAP_ID) {
        return oz::sys_irq_set_budget_notif(irq, 0, 0, 0);
    }
    oz::CapInfo info{};
    if (oz::sys_cap_identify(recv_notif, &info) != 0) return oz::SYS_ERR_INVALID_CPTR;
    if (info.type == static_cast<std::uint8_t>(oz::CapType::SendNotification)) {
        return oz::sys_irq_set_budget_notif(irq, recv_notif, lo, hi);
    }
    if (info.type != static_cast<std::uint8_t>(oz::CapType::RecvNotification)) {
        return oz::SYS_ERR_INVALID_TYPE;
    }
    std::uint32_t send_cap = oz::sys_notification_create_sender(recv_notif);
    if (send_cap == oz::INVALID_CAP_ID) return oz::SYS_ERR_PERM;
    int res = oz::sys_irq_set_budget_notif(irq, send_cap, lo, hi);
    oz::sys_cap_delete(send_cap);
    return res;
}

static int ktest_bind_iommu_fault_notif(std::uint32_t grp, std::uint32_t recv_notif, std::uint64_t lo, std::uint64_t hi = 0) {
    if (recv_notif == 0 || recv_notif == oz::INVALID_CAP_ID) {
        return oz::sys_iommu_group_set_fault_notification(grp, 0, 0, 0);
    }
    oz::CapInfo info{};
    if (oz::sys_cap_identify(recv_notif, &info) != 0) return oz::SYS_ERR_INVALID_CPTR;
    if (info.type == static_cast<std::uint8_t>(oz::CapType::SendNotification)) {
        return oz::sys_iommu_group_set_fault_notification(grp, recv_notif, lo, hi);
    }
    if (info.type != static_cast<std::uint8_t>(oz::CapType::RecvNotification)) {
        return oz::SYS_ERR_INVALID_TYPE;
    }
    std::uint32_t send_cap = oz::sys_notification_create_sender(recv_notif);
    if (send_cap == oz::INVALID_CAP_ID) return oz::SYS_ERR_PERM;
    int res = oz::sys_iommu_group_set_fault_notification(grp, send_cap, lo, hi);
    oz::sys_cap_delete(send_cap);
    return res;
}

namespace oz::ktest {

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

    // 8. Base class pointer polymorphic deletion
    {
        std::uint32_t notif_raw = oz::sys_notification_create(oz::CAP_RAM);
        oz::CapHandle* base_ptr = new oz::RecvNotificationHandle(notif_raw, true);
        delete base_ptr; // Must invoke virtual ~CapHandle()

        CapInfo info{};
        bool deleted_ok = (oz::sys_cap_identify(notif_raw, &info) != 0);
        TEST_REPORT("KTEST", "CapHandle base class pointer polymorphic deletion", deleted_ok);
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
}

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

        // Test Bound Notification with Channel
        std::uint32_t b_ep0 = 0, b_ep1 = 0;
        if (oz::sys_endpoint_create(oz::CAP_RAM, &b_ep0, &b_ep1)) {
            if (ktest_bind_ep_notif(b_ep1, notif_cap, 0x100) == 0) {
                oz::sys_cap_delete(b_ep0);

                std::uint64_t close_bits = 0;
                bool client_disc_ok = (oz::sys_notification_poll(notif_cap, &close_bits) == 0 && (close_bits & 0x100));
                TEST_REPORT("KTEST", "Bound Notification on client disconnect", client_disc_ok);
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

// =============================================================================
// 2. SchedNode Scheduling Context Tests
// =============================================================================
struct KtestWorkerSlot {
    std::uint32_t tcb_cap;
    std::uint64_t stack_low;
    std::uint64_t stack_high;
};
static constexpr std::size_t MAX_KTEST_WORKERS = 256;
static KtestWorkerSlot g_ktest_workers[MAX_KTEST_WORKERS]{};
static std::size_t g_ktest_worker_count = 0;

static void register_ktest_worker(std::uint32_t tcb_cap, std::uint64_t stack_top, std::uint64_t stack_size = 16384) {
    std::uint64_t low = stack_top - stack_size;
    for (std::size_t i = 0; i < g_ktest_worker_count; ++i) {
        if (g_ktest_workers[i].tcb_cap == tcb_cap ||
            (g_ktest_workers[i].stack_low == low && g_ktest_workers[i].stack_high == stack_top)) {
            g_ktest_workers[i].tcb_cap = tcb_cap;
            g_ktest_workers[i].stack_low = low;
            g_ktest_workers[i].stack_high = stack_top;
            return;
        }
    }
    if (g_ktest_worker_count < MAX_KTEST_WORKERS) {
        g_ktest_workers[g_ktest_worker_count++] = {tcb_cap, low, stack_top};
    }
}

static int ktest_tcb_configure(std::uint32_t tcb_cap, std::uint32_t cspace_cap, std::uint32_t vspace_cap,
                               std::uint64_t rip, std::uint64_t stack_top, std::uint64_t stack_size = 16384) {
    if (cspace_cap == oz::CAP_SELF_CSPACE) {
        register_ktest_worker(tcb_cap, stack_top, stack_size);
    }
    return oz::sys_tcb_configure(tcb_cap, cspace_cap, vspace_cap, rip, stack_top);
}

static std::uint32_t current_worker_tcb_cap() {
    std::uint64_t rsp = 0;
    __asm__ volatile("mov %%rsp, %0" : "=r"(rsp));
    for (std::size_t i = 0; i < g_ktest_worker_count; ++i) {
        if (rsp >= g_ktest_workers[i].stack_low && rsp <= g_ktest_workers[i].stack_high) {
            return g_ktest_workers[i].tcb_cap;
        }
    }
    return oz::CAP_SELF_TCB;
}

[[noreturn]] static void worker_exit(int = 0) {
    oz::sys_park(current_worker_tcb_cap());
    __builtin_unreachable();
}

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
static volatile bool g_4b_entered = false;
static volatile bool g_4b_after_del = false;
static volatile int g_4b_del_res = -1;

static void irq_refcount_4b_worker() {
    std::uint64_t lo = 0;
    if (oz::sys_notification_wait(g_4b_irq_notif, &lo) == 0 && lo == 0x11ULL) {
        g_4b_entered = true;
        g_4b_del_res = oz::sys_cap_delete(g_4b_last_irq_cap);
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
            std::uint32_t irq_h = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x48);
            bool irq_created = (irq_h != oz::INVALID_CAP_ID);
            if (irq_created) {
                oz::sys_cspace_cap_insert(cs, 11, irq_h, static_cast<std::uint32_t>(oz::CapRights::ALL.raw()));
                oz::sys_cap_delete(irq_h);
            }

            // Tear down entire child CSpace: must reverse-unbind and free without panic or leak
            int cs_del = oz::sys_cap_delete(cs);

            // Verify CAP_IRQ_CNODE still holds vector 0x48 and can copy/configure again cleanly
            std::uint32_t irq_h2 = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x48);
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

    // 4b. IRQHandler cap_ref_count_ preserves registration until final cap is deleted
    {
        std::uint32_t irq_h1 = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x49);
        std::uint32_t irq_h2 = oz::g_slot_allocator.allocate_one();
        std::uint32_t tmp_slot = oz::g_slot_allocator.allocate_one();
        std::uint32_t test_n = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t budget_n = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t h_doorbell = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t h_sched = oz::sys_sched_node_create(oz::CAP_RAM);
        std::uint32_t h_tcb = oz::sys_tcb_create(oz::CAP_RAM);
        std::uint32_t h_stack = oz::sys_frame_alloc(oz::CAP_RAM, 4);
        oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, h_stack, 0x700F80000000ULL, 0x03, 16384);
        ktest_tcb_configure(h_tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                            reinterpret_cast<std::uint64_t>(irq_refcount_4b_worker), 0x700F80000000ULL + 16384);
        g_4b_irq_notif = test_n;
        g_4b_last_irq_cap = oz::INVALID_CAP_ID;
        g_4b_entered = false;
        g_4b_after_del = false;
        g_4b_del_res = -1;

        int cfg1 = (irq_h1 != oz::INVALID_CAP_ID) ? oz::sys_irq_configure_budget(irq_h1, 50000, 0) : -1;
        bool created = (irq_h1 != oz::INVALID_CAP_ID && cfg1 == 0 && irq_h2 != oz::INVALID_CAP_ID &&
                        tmp_slot != oz::INVALID_CAP_ID && test_n != oz::INVALID_CAP_ID &&
                        budget_n != oz::INVALID_CAP_ID && h_doorbell != oz::INVALID_CAP_ID &&
                        h_sched != oz::INVALID_CAP_ID && h_tcb != oz::INVALID_CAP_ID);
        bool copied = created && (oz::sys_cap_copy(irq_h2, irq_h1, oz::CapRights::ALL.raw()) == 0);
        int del1 = copied ? oz::sys_cap_delete(irq_h1) : -1;

        // While CAP_IRQ_CNODE[0x49] and irq_h2 remain, registration stays alive
        int set_notif_alive = ktest_bind_irq_notif(irq_h2, test_n, 0x11ULL);
        int set_budget_alive = ktest_bind_irq_budget_notif(irq_h2, budget_n, 0x55ULL);
        int bind_h_db = ktest_bind_sched_node_notif(h_sched, h_doorbell, 0xDB01ULL);
        int bind_h_tcb = oz::sys_tcb_bind_sched_node(h_tcb, h_sched);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, h_sched, 50000); // h_tcb blocks on test_n
        int bind_sched_alive = oz::sys_irq_bind_sched_node(irq_h2, h_sched);
        int ack_alive = oz::sys_irq_ack(irq_h2);

        // Relocate boot cap out of CAP_IRQ_CNODE[0x49] via Copy+Delete so deleting irq_h2 + tmp_slot hits refcount == 0
        int copied_boot = static_cast<int>(oz::sys_invoke(
            oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Copy),
            oz::to_root_cptr(tmp_slot), oz::compose_cptr(oz::CAP_IRQ_CNODE, 0x49, 8),
            static_cast<std::uint64_t>(oz::CapRights::ALL.raw())));
        int del_boot = static_cast<int>(oz::sys_invoke(
            oz::CPTR_ROOT, static_cast<std::uint64_t>(oz::CNodeOp::Delete),
            oz::compose_cptr(oz::CAP_IRQ_CNODE, 0x49, 8)));
        int moved = (copied_boot == 0 && del_boot == 0) ? 0 : -1;
        int del2 = oz::sys_cap_delete(irq_h2);

        // tmp_slot still holds final reference -> budget update & trigger still launch V_IRQ -> h_sched
        int upd_last = oz::sys_irq_configure_budget(tmp_slot, 60000, 0);
        g_4b_last_irq_cap = tmp_slot;
        oz::sys_irq_trigger(tmp_slot);

        // Deleting final cap inside the active IRQ domain must pop V_IRQ -> h_sched
        // and reset virtual_sched.bound_notif_cslot before sched_cslot (no budget_n signal).
        bool entered_and_popped = (g_4b_entered && !g_4b_after_del);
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

        oz::g_slot_allocator.free(tmp_slot);
        oz::g_slot_allocator.free(irq_h2);
        oz::sys_cap_delete(h_tcb);
        oz::sys_cap_delete(h_sched);
        oz::sys_cap_delete(h_doorbell);
        oz::sys_cap_delete(budget_n);
        oz::sys_cap_delete(test_n);
        TEST_REPORT("KTEST", "IRQHandler cap_ref_count_ preserves registration until last delete",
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

// =============================================================================
// 7. CNode & Self-Delimiting cptr Addressing Tests (Step 1)
// =============================================================================
alignas(32) static std::uint8_t s_cnode_hdr1[sizeof(CNode)];
alignas(64) static std::uint8_t s_cnode_slots1_buf[16 * sizeof(CapSlot)];
alignas(32) static std::uint8_t s_cnode_hdr2[sizeof(CNode)];
alignas(64) static std::uint8_t s_cnode_slots2_buf[8 * sizeof(CapSlot)];

static RefPtr<CNode> make_test_cnode1(std::uint8_t size_bits) {
    return make_ref_at<CNode>(s_cnode_hdr1, size_bits, reinterpret_cast<CapSlot*>(s_cnode_slots1_buf));
}
static RefPtr<CNode> make_test_cnode2(std::uint8_t size_bits) {
    return make_ref_at<CNode>(s_cnode_hdr2, size_bits, reinterpret_cast<CapSlot*>(s_cnode_slots2_buf));
}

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

    // 3. CNode object layout and slot access
    {
        RefPtr<CNode> cnode = make_test_cnode1(4);

        bool align_ok = (sizeof(CNode) == 32);
        bool meta_ok = (cnode->size_bits() == 4 && cnode->slot_count() == 16);
        bool slot0_ok = (cnode->getSlot(0) != nullptr && cnode->getSlot(0)->is_null());
        bool slot15_ok = (cnode->getSlot(15) != nullptr && cnode->getSlot(15)->is_null());
        bool slot16_null = (cnode->getSlot(16) == nullptr);

        TEST_REPORT("KTEST", "CNode object layout and slot access",
                    align_ok && meta_ok && slot0_ok && slot15_ok && slot16_null);
    }

    // 4. resolve_cslot CPTR_ROOT bypass (defaults to CapRights::NONE, explicit when provided)
    {
        RefPtr<CNode> cnode = make_test_cnode1(4);

        CapSlot root_slot;
        root_slot.emplace_data<CNodeData>(nullptr, CapRights::ALL, std::move(cnode));

        ResolvedSlot res_def = resolve_cslot(root_slot, CPTR_ROOT);
        ResolvedSlot res_exp = resolve_cslot(root_slot, CPTR_ROOT, CapRights::ALL);
        bool bypass_ok = (res_def.error == 0 && res_def.parent_cnode == nullptr &&
                          res_def.slot == &root_slot && res_def.parent_rights == CapRights::NONE &&
                          res_exp.error == 0 && res_exp.parent_cnode == nullptr &&
                          res_exp.slot == &root_slot && res_exp.parent_rights == CapRights::ALL);

        TEST_REPORT("KTEST", "resolve_cslot CPTR_ROOT bypass", bypass_ok);
    }

    // 5. resolve_cslot single-level lookup
    {
        RefPtr<CNode> cnode_ref = make_test_cnode1(4);
        CNode* cnode = cnode_ref.get();

        CapSlot root_slot;
        root_slot.emplace_data<CNodeData>(nullptr, CapRights::ALL, std::move(cnode_ref));

        CapSlot* s5 = cnode->getSlot(5);
        s5->emplace_data<FrameData>(
            nullptr,
            CapRights::for_frame(SlotRights::NONE, CommRights::NONE,
                                 ObjectRights::Memory::READ | ObjectRights::Memory::WRITE),
            0x10000u, 1u);

        std::uint64_t cptr = encode_cptr(5, 4);
        ResolvedSlot res = resolve_cslot(root_slot, cptr);
        bool lookup_ok = (res.error == 0 && res.parent_cnode == cnode &&
                          res.slot == s5 && res.slot->type() == CapType::Frame);

        // Invalid depth (< radix)
        ResolvedSlot res_bad_depth = resolve_cslot(root_slot, encode_cptr(5, 3));
        bool bad_depth_ok = (res_bad_depth.error == SYS_ERR_INVALID_CPTR);

        TEST_REPORT("KTEST", "resolve_cslot single-level lookup", lookup_ok && bad_depth_ok);
    }

    // 6. resolve_cslot multi-level lookup with Guard (Path compression)
    {
        RefPtr<CNode> root_cnode_ref = make_test_cnode1(4); // Radix 4 (16 slots)
        RefPtr<CNode> child_cnode_ref = make_test_cnode2(3); // Radix 3 (8 slots)
        CNode* root_cnode = root_cnode_ref.get();
        CNode* child_cnode = child_cnode_ref.get();

        CapSlot root_slot;
        root_slot.emplace_data<CNodeData>(nullptr, CapRights::ALL, std::move(root_cnode_ref));

        // Put child CNode at slot 2 of root CNode with Guard: val=5 (0b101), len=3
        CapSlot* s2 = root_cnode->getSlot(2);
        s2->emplace_data<CNodeData>(
            nullptr,
            CapRights::for_cnode(SlotRights::NONE, CommRights::NONE,
                                 ObjectRights::CNode::LOOKUP | ObjectRights::CNode::INSERT),
            std::move(child_cnode_ref), 0b101ULL, static_cast<std::uint8_t>(3));

        // Put Frame cap at slot 6 of child CNode
        CapSlot* child_s6 = child_cnode->getSlot(6);
        child_s6->emplace_data<FrameData>(
            nullptr,
            CapRights::for_frame(SlotRights::NONE, CommRights::NONE,
                                 ObjectRights::Memory::READ | ObjectRights::Memory::WRITE),
            0x20000u, 1u);

        // Construct cptr:
        // Root index = 2 (4 bits: 0b0010)
        // Guard = 5 (3 bits: 0b101)
        // Child index = 6 (3 bits: 0b110)
        // Total depth = 4 + 3 + 3 = 10 bits
        // Address = (2 << 6) | (5 << 3) | 6 = 128 + 40 + 6 = 174 (0xAE)
        std::uint64_t cptr = encode_cptr(174, 10);
        ResolvedSlot res = resolve_cslot(root_slot, cptr);

        bool multi_ok = (res.error == 0 && res.parent_cnode == child_cnode &&
                         res.slot == child_s6 && res.slot->type() == CapType::Frame &&
                         res.parent_rights == CapRights::for_cnode(SlotRights::NONE, CommRights::NONE,
                                                                   ObjectRights::CNode::LOOKUP | ObjectRights::CNode::INSERT));

        TEST_REPORT("KTEST", "resolve_cslot multi-level guard path compression", multi_ok);
    }

    // 7. resolve_cslot guard mismatch rejection
    {
        RefPtr<CNode> root_cnode_ref = make_test_cnode1(4);
        RefPtr<CNode> child_cnode_ref = make_test_cnode2(3);
        CNode* root_cnode = root_cnode_ref.get();

        CapSlot root_slot;
        root_slot.emplace_data<CNodeData>(nullptr, CapRights::ALL, std::move(root_cnode_ref));

        CapSlot* s2 = root_cnode->getSlot(2);
        s2->emplace_data<CNodeData>(
            nullptr,
            CapRights::for_cnode(SlotRights::NONE, CommRights::NONE,
                                 ObjectRights::CNode::LOOKUP | ObjectRights::CNode::INSERT),
            std::move(child_cnode_ref), 0b101ULL, static_cast<std::uint8_t>(3));

        // Address with wrong guard 0b000 instead of 0b101
        // (2 << 6) | (0 << 3) | 6 = 134
        std::uint64_t bad_guard_cptr = encode_cptr(134, 10);
        ResolvedSlot res = resolve_cslot(root_slot, bad_guard_cptr);

        bool mismatch_ok = (res.error == SYS_ERR_LOOKUP_GUARD_MISMATCH);

        TEST_REPORT("KTEST", "resolve_cslot guard mismatch rejection", mismatch_ok);
    }

    // 8. resolve_cslot intermediate validation & permissions
    {
        RefPtr<CNode> root_cnode_ref = make_test_cnode1(4);
        RefPtr<CNode> child_cnode_ref = make_test_cnode2(3);
        CNode* root_cnode = root_cnode_ref.get();

        CapSlot root_slot;
        root_slot.emplace_data<CNodeData>(nullptr, CapRights::ALL, std::move(root_cnode_ref));

        // Slot 5 is a Frame (not a CNode)
        CapSlot* s5 = root_cnode->getSlot(5);
        s5->emplace_data<FrameData>(nullptr, CapRights::ALL, 0x30000u, 1u);

        // Traversal requiring further steps through slot 5
        std::uint64_t cptr_not_cnode = encode_cptr((5 << 3) | 1, 7);
        ResolvedSlot res_not_cnode = resolve_cslot(root_slot, cptr_not_cnode);
        bool not_cnode_ok = (res_not_cnode.error == SYS_ERR_LOOKUP_NOT_CNODE);

        // Slot 3 is a CNode without READ right
        CapSlot* s3 = root_cnode->getSlot(3);
        s3->emplace_data<CNodeData>(nullptr, CapRights::NONE, std::move(child_cnode_ref));

        std::uint64_t cptr_no_read = encode_cptr((3 << 3) | 1, 7);
        ResolvedSlot res_no_read = resolve_cslot(root_slot, cptr_no_read);
        bool no_read_ok = (res_no_read.error == SYS_ERR_PERM);

        TEST_REPORT("KTEST", "resolve_cslot intermediate validation & permissions",
                    not_cnode_ok && no_read_ok);
    }
}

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
    // Deleting server endpoint closes the channel peer
    oz::sys_cap_delete(ep_proxy_srv);
    std::int64_t dead_res = oz::sys_invoke(v_tcb, static_cast<std::uint64_t>(oz::TCBOp::SetContext), 0x10, 0x20, 0x30, 0x40);
    bool dead_handled = (dead_res == oz::SYS_ERR_INVALID);
    TEST_REPORT("KTEST", "Transparent Proxy: Server teardown unblocking & error propagation", dead_handled);

    oz::sys_cap_revoke(srv_stack);
    oz::sys_cap_delete(srv_stack);
    oz::sys_cap_delete(real_tcb);
    oz::sys_cap_delete(v_tcb);
    oz::sys_cap_delete(srv_sched);
    oz::sys_cap_delete(srv_tcb);
}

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

static void sm_pf_crash_worker() {
    *reinterpret_cast<volatile int*>(0xdead0000ULL) = 1;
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
        std::uint32_t w_tcb = make_worker(test_h_worker_thread, 0x700310000000ULL);
        g_h_worker_sched = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(w_tcb, g_h_worker_sched);

        std::uint32_t sub_tcb = make_worker(test_h_subsched_thread, 0x700311000000ULL);
        std::uint32_t sub_sched = oz::sys_sched_node_create(oz::CAP_RAM);
        g_h_sub_sched = sub_sched;
        oz::sys_tcb_bind_sched_node(sub_tcb, sub_sched);

        g_h_worker_started = false;
        g_h_timeout_occurred = false;
        g_h_worker_resumed = false;
        g_h_subsched_finished = false;

        SchedResult ures = ktest_switch(oz::CAP_ROOT_SCHED_NODE, sub_sched, 5000);
        SchedResult direct_child = ktest_switch(oz::CAP_ROOT_SCHED_NODE, g_h_worker_sched, 50000);
        bool deadlk_rejected = (ures.reason == SchedReason::TIMEOUT &&
                                static_cast<std::int64_t>(direct_child.reason) == oz::SYS_ERR_DEADLK);

        g_h_timeout_occurred = true;
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, sub_sched, 50000);

        oz::sys_cap_delete(w_tcb);
        oz::sys_cap_delete(g_h_worker_sched);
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

static std::uint32_t ktest_make_worker(void (*entry)(), std::uint64_t stack_va) {
    std::uint32_t tcb = oz::sys_tcb_create(oz::CAP_RAM);
    std::uint32_t stk = oz::sys_frame_alloc(oz::CAP_RAM, 4);
    oz::sys_vspace_map_with_pagetables(oz::CAP_SELF_VSPACE, oz::CAP_RAM, stk, stack_va, 0x03, 16384);
    ktest_tcb_configure(tcb, oz::CAP_SELF_CSPACE, oz::CAP_SELF_VSPACE,
                        reinterpret_cast<std::uint64_t>(entry), stack_va + 16384);
    return tcb;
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
        oz::sys_cap_delete(ep_s);
        oz::sys_cap_delete(ep_c);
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

        // Destroy frozen root B while C is inside frozen subchain
        oz::sys_cap_delete(b_bat);
        oz::sys_cap_delete(b_tcb);

        // Now C must be IDLE and directly switchable!
        g_fs_c_spin = false;
        SchedResult r_c = ktest_switch(oz::CAP_ROOT_SCHED_NODE, c_bat, 50000);

        oz::sys_cap_delete(c_bat);
        oz::sys_cap_delete(c_tcb);

        TEST_REPORT("KTEST", "Frozen subchain root B destruction releases C to IDLE and reusable",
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
        int ret = oz::sys_cap_delete(g_cc_c_tcb);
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
        std::uint32_t c_tcb  = ktest_make_worker(cc_roundtrip_c,  0x700442000000ULL);
        g_cc_c_tcb = c_tcb;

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
                oz::sys_cap_delete(ep_s);
                oz::sys_cap_delete(ep_c);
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
            oz::sys_cap_delete(ep_s1); // on_recv_cap_destroyed -> recv_cap_count_ == 0
            bool r_clean = verify_slot_clean(r_slot, sample);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, b1, 50000);
            std::int64_t r1_code = g_ph_worker_res;
            oz::sys_cap_delete(ep_c1);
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
            oz::sys_cap_delete(ep_s2); // wakes send_waiter & clears Placeholder
            bool s_clean = verify_slot_clean(r_slot2, sample);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, b2, 50000);
            oz::sys_cap_delete(ep_c2);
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

            auto r = oz::sys_invoke_ipc(oz::pack_ipc_ctrl(oz::Syscall::Call), ep_c, 1, 0, 0, 0, 0, 0, 0);
            oz::CapInfo chk{};
            srv_self_del_ok = (r.code == 0 && r.rsi == 0xDEAD5E1FULL &&
                               oz::sys_cap_identify(srv_tcb, &chk) != 0);

            oz::g_slot_allocator.free(srv_tcb);
            oz::sys_cap_delete(srv_bat);
            oz::sys_cap_delete(ep_c);
            oz::sys_cap_delete(ep_s);
        }

        // (4b) Client sole TCB destroyed via Reply(CopyDelete) (IPC_RECV_SLOT_NONE -> ~TCB in Step 4/5)
        bool cli_del_pin_ok = false;
        {
            std::uint32_t ep_c = 0, ep_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &ep_c, &ep_s);
            std::uint32_t srv_tcb = ktest_make_worker(ct_delete_client_server_worker, 0x700709000000ULL);
            std::uint32_t srv_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(srv_tcb, srv_bat);
            g_ct_ep_srv = ep_s;
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);

            std::uint32_t cli_tcb = ktest_make_worker(ct_client_call_refuse_cap_worker, 0x70070A000000ULL);
            std::uint32_t cli_bat = oz::sys_sched_node_create(oz::CAP_RAM);
            oz::sys_tcb_bind_sched_node(cli_tcb, cli_bat);
            g_ct_ep_cli = ep_c;
            g_ct_send_cptr = oz::to_root_cptr(cli_tcb);
            g_ct_recv_cptr = 0; // Refuses cap -> CopyDelete deletes sole cli_tcb cap!
            g_ct_ok = false;

            SchedResult cres = ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_bat, 50000);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);

            oz::CapInfo chk{};
            bool id_gone = (oz::sys_cap_identify(cli_tcb, &chk) != 0);
            cli_del_pin_ok = (cres.reason == SchedReason::ORPHANED && g_ct_ok && id_gone);

            oz::g_slot_allocator.free(cli_tcb);
            oz::sys_cap_delete(cli_bat);
            oz::sys_cap_delete(srv_bat);
            oz::sys_cap_delete(srv_tcb);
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
            oz::sys_cap_delete(srv_tcb); // Kills server mid-Call -> teardown_call_chain_on_death cleans client's CopyRevoke!
            bool revoked_on_death = (oz::sys_cap_identify(stash, &chk) != 0 &&
                                     oz::sys_cap_identify(srv_recv, &chk) != 0 &&
                                     oz::sys_cap_identify(cli_recv, &chk) != 0 &&
                                     oz::sys_cap_identify(src_n, &chk) == 0);
            ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_bat, 50000);

            srv_die_revoke_ok = (stashed_during_call && revoked_on_death && g_ct_res == oz::SYS_ERR_CANCELLED);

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
        oz::sys_cap_delete(hep_s); // Wake ServerLoop out of next Recv cleanly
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
        oz::sys_cap_delete(hep_c);

        TEST_REPORT("KTEST", "IRQHandler Call/Reply preservation & oz::ipc::with_cap(copy_revoke/copy_delete)",
                    irq_ok && hl_ok);
    }
}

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

        oz::sys_cap_delete(ep_srv);
        oz::sys_cap_delete(ep_cli);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_bat, 50000);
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
        oz::sys_cap_delete(hw_tcb);
        oz::sys_cap_delete(hw_s); // cancels send_waiter & drops last ref to hw_tcb cleanly
        SchedResult hw_sw = ktest_switch(oz::CAP_ROOT_SCHED_NODE, hw_bat, 50000);
        oz::sys_cap_delete(hw_c);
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

        // High-5: TCBOp::SetFaultEp accepts SendEndpoint only (rejects RecvEndpoint)
        // and dead fault_ep (is_server_alive() == false) falls back to BlockedOnFault + FaultNotif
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
        bool h5_fn_ok = (oz::sys_notification_poll(h5_fn, &h5_badge) == 0 && h5_badge == 0x4505ULL &&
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
        oz::sys_cap_delete(sl_ep_s);
        ktest_switch(oz::CAP_ROOT_SCHED_NODE, sl_srv_b, 50000); // wakes ServerLoop cleanly on EP death
        bool m8_ok = (bad_err != oz::OzError::Success && g_cr_reg_5_sl_empty_cap_seen &&
                      g_cr_reg_5_sl_err != oz::OzError::Success);
        oz::sys_cap_delete(peek_slot);
        oz::g_slot_allocator.free(peek_slot);
        oz::sys_cap_delete(sl_ep_c);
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
}

extern "C" {
alignas(16) std::uint8_t g_fpu_init_fxsave[512];
}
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

extern "C" void fpu_clean_worker_body() {
    // Clobber SSE/MXCSR intentionally so SetContext re-init test verifies reset
    __asm__ volatile("fxrstor64 (%0)" :: "r"(g_fpu_pat_b));
    worker_exit();
}

__attribute__((naked)) static void fpu_clean_worker_entry() {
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

static void cdt_spin_worker() {
    while (true) {
        __asm__ volatile("pause" ::: "memory");
    }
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
        oz::sys_cap_delete(n1); // recv_cap_count_ == 0 -> wakes w1 with CANCELLED immediately!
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
        oz::sys_cap_delete(n2); // recv_cap_count_ == 0 -> wakes w2 with CANCELLED!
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
        std::uint32_t irq = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 240);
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
            oz::sys_cap_delete(f_s);
            oz::sys_cap_delete(f_c);
            std::uint64_t bdg = 0;
            ep_del_ok = (oz::sys_notification_poll(fn, &bdg) == 0 && bdg == 0xA804ULL);
            oz::sys_cap_delete(fn); oz::sys_cap_delete(b); oz::sys_cap_delete(t);
        }
        // (d) Pager TCB destruction during Fault IPC handoff (pager blocks after receiving #PF, then deleted)
        {
            std::uint32_t f_c = 0, f_s = 0;
            oz::sys_endpoint_create(oz::CAP_RAM, &f_c, &f_s);
            g_cdt_fault_ep_srv = f_s;
            g_fhr_pf_va = 0x555600007000ULL;

            std::uint32_t pg_t = ktest_make_worker(cdt_fault_pager_worker, 0x700A18000000ULL);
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
        g_idu_del_ret = oz::sys_cap_delete(g_idu_target_tcb);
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
        g_idu_revoke_target = false;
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
        std::uint64_t after_badge = 0;
        oz::sys_notification_poll(sentinel_notif, &after_badge);

        oz::sys_ram_reset(ram);
        oz::sys_cap_delete(ram);
        oz::sys_cap_delete(sentinel_notif);

        TEST_REPORT("KTEST", "O(1) Delete [1/3] 300-deep serial CNode chain single sys_cap_delete",
                    chain_ok && before_badge == 0 && del_res == 0 && after_badge == 0x1111);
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
                    reset_chain_ok && reset_res == 0 && reset_badge == 0x2222 &&
                    head_after != 0 && rem_p == 32 &&
                    cdt_ok && rev_res == 0 && mid_badge == 0 &&
                    id_root == 0 && id_leaf != 0 && end_badge == 0x3333);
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
                    self_badge == 0x4444 && rem_p == 16);
    }
}

void run_iommu_and_device_capability_tests() {
    oz::sys_debug_print("\n\r--- 35. IOMMU, IOPageTable, DeviceControl, IommuGroup & Device Tests ---\n\r");

    // [1/9] IOPageTable Retype & Non-retypeable Device Types
    {
        std::uint32_t io_ram = oz::sys_ram_slice(oz::CAP_RAM, 64);
        std::uint32_t root_iopt = oz::sys_io_pagetable_alloc(io_ram, 0);
        std::uint32_t l1_iopt   = oz::sys_io_pagetable_alloc(io_ram, 1);
        std::uint32_t bad_l0    = oz::sys_io_pagetable_alloc(io_ram, 99);

        oz::CapInfo root_info{};
        int id_res = oz::sys_cap_identify(root_iopt, &root_info);

        std::uint32_t tmp_slot = oz::g_slot_allocator.allocate_one();
        int r_dc  = oz::sys_ram_retype(io_ram, oz::ObjectType::DeviceControl, 0, oz::CAP_SELF_CSPACE, tmp_slot);
        int r_grp = oz::sys_ram_retype(io_ram, oz::ObjectType::IommuGroup, 0, oz::CAP_SELF_CSPACE, tmp_slot);
        int r_dev = oz::sys_ram_retype(io_ram, oz::ObjectType::Device, 0, oz::CAP_SELF_CSPACE, tmp_slot);
        oz::g_slot_allocator.free(tmp_slot);

        bool ok = (io_ram != oz::INVALID_CAP_ID) &&
                  (root_iopt != oz::INVALID_CAP_ID) &&
                  (l1_iopt != oz::INVALID_CAP_ID) &&
                  (bad_l0 == oz::INVALID_CAP_ID) &&
                  (id_res == 0 && root_info.type == static_cast<std::uint8_t>(oz::CapType::IOPageTable) && root_info.level >= 3) &&
                  (r_dc == oz::SYS_ERR_INVALID_TYPE && r_grp == oz::SYS_ERR_INVALID_TYPE && r_dev == oz::SYS_ERR_INVALID_TYPE);

        if (l1_iopt != oz::INVALID_CAP_ID) oz::sys_cap_delete(l1_iopt);
        if (root_iopt != oz::INVALID_CAP_ID) oz::sys_cap_delete(root_iopt);
        if (io_ram != oz::INVALID_CAP_ID) oz::sys_cap_delete(io_ram);
        TEST_REPORT("KTEST", "IOMMU [1/9] IOPageTable Retype & DeviceControl/Group/Device Retype rejected", ok);
    }

    // [2/9] IOPTOp::{MapTable, MapFrame, Unmap}, IoMapFrameFlags, FRAME_FLAG_IS_DEVICE rejection, CDT auto-unmap
    {
        std::uint32_t io_ram = oz::sys_ram_slice(oz::CAP_RAM, 64);
        std::uint32_t l2 = oz::sys_io_pagetable_alloc(io_ram, 2);
        std::uint32_t l1 = oz::sys_io_pagetable_alloc(io_ram, 1);
        std::uint32_t fr_rw = oz::sys_frame_alloc(io_ram, 2);

        // Create Read-Only and Write-Only frames
        oz::CapRights ro_r = oz::CapRights::for_frame(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::Memory::READ);
        oz::CapRights wo_r = oz::CapRights::for_frame(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::Memory::WRITE);
        std::uint32_t fr_ro = oz::sys_cap_mint(fr_rw, ro_r.raw());
        std::uint32_t fr_wo = oz::sys_cap_mint(fr_rw, wo_r.raw());

        // Map l1 into l2 at slot 511 (verifies full 512-entry range)
        int map_tbl_ok = oz::sys_iopt_map_table(l2, 511, l1);
        int map_tbl_dup = oz::sys_iopt_map_table(l2, 511, l1); // SYS_ERR_BUSY

        // Map Read-Only & Write-Only independently
        int map_ro_ok  = oz::sys_iopt_map_frame(l1, 0, fr_ro, oz::IoMapFrameFlags::READ);
        int map_ro_bad = oz::sys_iopt_map_frame(l1, 1, fr_ro, oz::IoMapFrameFlags::WRITE); // SYS_ERR_PERM
        int map_wo_ok  = oz::sys_iopt_map_frame(l1, 2, fr_wo, oz::IoMapFrameFlags::WRITE);
        int map_zero   = oz::sys_iopt_map_frame(l1, 3, fr_rw, oz::IoMapFrameFlags::NONE);  // SYS_ERR_INVALID
        int map_dev_fb = oz::sys_iopt_map_frame(l1, 4, oz::CAP_FRAMEBUFFER, oz::IoMapFrameFlags::READ); // SYS_ERR_PERM

        // Rights check on IOPageTable (UNMAP-only cannot map, MAP-only cannot unmap)
        oz::CapRights map_only_r = oz::CapRights::for_io_pagetable(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::IOPageTable::MAP);
        oz::CapRights unmap_only_r = oz::CapRights::for_io_pagetable(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::IOPageTable::UNMAP);
        std::uint32_t l1_map_only = oz::sys_cap_mint(l1, map_only_r.raw());
        std::uint32_t l1_unmap_only = oz::sys_cap_mint(l1, unmap_only_r.raw());
        int perm_unmap_denied = oz::sys_iopt_unmap(l1_map_only, 0);
        int perm_map_denied = oz::sys_iopt_map_frame(l1_unmap_only, 5, fr_rw, oz::IoMapFrameFlags::READ);
        int unmap_ok = oz::sys_iopt_unmap(l1_unmap_only, 0);

        // CDT revoke on fr_wo auto-unmaps slot 2 -> remapping slot 2 succeeds
        oz::sys_cap_revoke(fr_wo);
        oz::sys_cap_delete(fr_wo);
        int remap_after_revoke = oz::sys_iopt_map_frame(l1, 2, fr_rw, oz::IoMapFrameFlags::READ | oz::IoMapFrameFlags::WRITE, 1);

        bool ok = (map_tbl_ok == 0 && map_tbl_dup == oz::SYS_ERR_BUSY) &&
                  (map_ro_ok == 0 && map_ro_bad == oz::SYS_ERR_PERM) &&
                  (map_wo_ok == 0 && map_zero == oz::SYS_ERR_INVALID && map_dev_fb == oz::SYS_ERR_PERM) &&
                  (perm_unmap_denied == oz::SYS_ERR_PERM && perm_map_denied == oz::SYS_ERR_PERM && unmap_ok == 0) &&
                  (remap_after_revoke == 0);

        oz::sys_cap_delete(l1_unmap_only);
        oz::sys_cap_delete(l1_map_only);
        oz::sys_cap_delete(fr_ro);
        oz::sys_cap_delete(fr_rw);
        oz::sys_cap_delete(l1);
        oz::sys_cap_delete(l2);
        oz::sys_cap_delete(io_ram);
        TEST_REPORT("KTEST", "IOMMU [2/9] IOPTOp MapTable/MapFrame(RO/WO/Device)/Unmap & CDT auto-unmap", ok);
    }

    // Locate AHCI (01:06:01) & another group for BindIOAS/Device tests
    std::uint32_t gcnt = 0;
    std::uint8_t pt_levels = 0;
    bool iommu_on = false;
    int gc_res = oz::sys_device_control_get_group_count(oz::CAP_DEVICE_CONTROL, &gcnt, &pt_levels, &iommu_on);

    std::uint32_t ahci_gid = 0xFFFFFFFFU, ahci_sbdf = 0, other_gid = 0xFFFFFFFFU;
    for (std::uint32_t g = 0; g < gcnt; ++g) {
        std::uint32_t dcnt = 0;
        if (oz::sys_device_control_get_group_device_count(oz::CAP_DEVICE_CONTROL, g, &dcnt) != 0 || dcnt == 0) continue;
        bool is_ahci_grp = false;
        for (std::uint32_t i = 0; i < dcnt; ++i) {
            std::uint32_t sbdf = 0, vd = 0, cls = 0;
            if (oz::sys_device_control_get_group_device_info(oz::CAP_DEVICE_CONTROL, g, i, &sbdf, &vd, &cls) == 0) {
                if (cls == 0x010601U) {
                    ahci_gid = g;
                    ahci_sbdf = sbdf;
                    is_ahci_grp = true;
                }
            }
        }
        if (!is_ahci_grp && other_gid == 0xFFFFFFFFU) {
            other_gid = g;
        }
    }

    TEST_REPORT("KTEST", "IOMMU [3/9] DeviceControl enumeration & VT-d active",
                gc_res == 0 && gcnt >= 2 && pt_levels >= 3 && iommu_on && ahci_gid != 0xFFFFFFFFU && other_gid != 0xFFFFFFFFU);

    // [4/9] IommuGroupOp::{BindIOAS, UnbindIOAS}: non-root rejected, duplicate SYS_ERR_BUSY, shared IOAS, CDT revoke auto-unbind
    {
        std::uint32_t io_ram = oz::sys_ram_slice(oz::CAP_RAM, 64);
        std::uint32_t root_iopt = oz::sys_io_pagetable_alloc(io_ram, 0);
        std::uint32_t l1_iopt   = oz::sys_io_pagetable_alloc(io_ram, 1);

        std::uint32_t grp1 = oz::g_slot_allocator.allocate_one();
        std::uint32_t grp2 = oz::g_slot_allocator.allocate_one();
        int cg1 = oz::sys_device_control_create_group(oz::CAP_DEVICE_CONTROL, ahci_gid, oz::CAP_SELF_CSPACE, grp1);
        int cg2 = oz::sys_device_control_create_group(oz::CAP_DEVICE_CONTROL, other_gid, oz::CAP_SELF_CSPACE, grp2);

        int bind_l1_err  = oz::sys_iommu_group_bind_ioas(grp1, l1_iopt);          // SYS_ERR_INVALID (non-root)
        int bind_ok1     = oz::sys_iommu_group_bind_ioas(grp1, root_iopt);        // 0
        int bind_busy    = oz::sys_iommu_group_bind_ioas(grp1, root_iopt);        // SYS_ERR_BUSY
        int bind_shared2 = oz::sys_iommu_group_bind_ioas(grp2, root_iopt);        // 0 (shared IOAS)
        int unbind1      = oz::sys_iommu_group_unbind_ioas(grp1);                 // 0
        int rebind1      = oz::sys_iommu_group_bind_ioas(grp1, root_iopt);        // 0

        // Revoking root_iopt auto-unbinds BOTH grp1 and grp2!
        oz::sys_cap_revoke(root_iopt);
        oz::sys_cap_delete(root_iopt);
        int unbind_after_revoke = oz::sys_iommu_group_unbind_ioas(grp1); // SYS_ERR_INVALID_STATE

        bool ok = (cg1 == 0 && cg2 == 0) &&
                  (bind_l1_err == oz::SYS_ERR_INVALID) &&
                  (bind_ok1 == 0 && bind_busy == oz::SYS_ERR_BUSY) &&
                  (bind_shared2 == 0 && unbind1 == 0 && rebind1 == 0) &&
                  (unbind_after_revoke == oz::SYS_ERR_INVALID_STATE);

        oz::sys_cap_delete(grp2);
        oz::sys_cap_delete(grp1);
        oz::sys_cap_delete(l1_iopt);
        oz::sys_cap_delete(io_ram);
        TEST_REPORT("KTEST", "IOMMU [4/9] IommuGroup BindIOAS/UnbindIOAS/Share/Busy & CDT revoke auto-unbind", ok);
    }

    // [5/9] DeviceOp::SetBusMaster requires bound IOAS & clears on IOAS revoke
    {
        std::uint32_t io_ram = oz::sys_ram_slice(oz::CAP_RAM, 32);
        std::uint32_t root_iopt = oz::sys_io_pagetable_alloc(io_ram, 0);
        std::uint32_t grp = oz::g_slot_allocator.allocate_one();
        std::uint32_t dev = oz::g_slot_allocator.allocate_one();
        oz::sys_device_control_create_group(oz::CAP_DEVICE_CONTROL, ahci_gid, oz::CAP_SELF_CSPACE, grp);
        oz::sys_iommu_group_create_device(grp, ahci_sbdf, oz::CAP_SELF_CSPACE, dev);

        int bme_unbound = oz::sys_device_set_bus_master(dev, true); // SYS_ERR_INVALID_STATE
        int bind_ok = oz::sys_iommu_group_bind_ioas(grp, root_iopt);
        int bme_bound = oz::sys_device_set_bus_master(dev, true);   // 0
        std::uint32_t cmd_on = 0;
        oz::sys_device_read_config(dev, 0x04, 2, &cmd_on);

        // Delete root_iopt -> Binding CSlot auto-releases -> BME cleared synchronously!
        oz::sys_cap_revoke(root_iopt);
        oz::sys_cap_delete(root_iopt);
        std::uint32_t cmd_off = 0;
        oz::sys_device_read_config(dev, 0x04, 2, &cmd_off);
        int bme_re_err = oz::sys_device_set_bus_master(dev, true); // SYS_ERR_INVALID_STATE

        bool ok = (bme_unbound == oz::SYS_ERR_INVALID_STATE) &&
                  (bind_ok == 0 && bme_bound == 0 && (cmd_on & 0x4U) != 0) &&
                  ((cmd_off & 0x4U) == 0 && bme_re_err == oz::SYS_ERR_INVALID_STATE);

        oz::sys_cap_delete(dev);
        oz::sys_cap_delete(grp);
        oz::sys_cap_delete(io_ram);
        TEST_REPORT("KTEST", "IOMMU [5/9] Device SetBusMaster IOAS guard & crash/revoke immediate BME stop", ok);
    }

    // [6/9] Delete NEVER triggers Revoke: Group delete keeps Device alive; Device delete reparents BAR Frame
    {
        std::uint32_t io_ram = oz::sys_ram_slice(oz::CAP_RAM, 32);
        std::uint32_t root_iopt = oz::sys_io_pagetable_alloc(io_ram, 0);
        std::uint32_t grp = oz::g_slot_allocator.allocate_one();
        std::uint32_t dev = oz::g_slot_allocator.allocate_one();
        std::uint32_t bar = oz::g_slot_allocator.allocate_one();

        oz::sys_device_control_create_group(oz::CAP_DEVICE_CONTROL, ahci_gid, oz::CAP_SELF_CSPACE, grp);
        oz::sys_iommu_group_bind_ioas(grp, root_iopt);
        oz::sys_iommu_group_create_device(grp, ahci_sbdf, oz::CAP_SELF_CSPACE, dev);
        int bar_ok = oz::sys_device_derive_bar_frame(dev, 5, oz::CAP_SELF_CSPACE, bar);

        // Delete IommuGroup Cap: Device Cap reparents to DeviceControl, IommuGroupEntry ref_count > 0 so IOAS stays bound!
        oz::sys_cap_delete(grp);
        int bme_after_grp_del = oz::sys_device_set_bus_master(dev, true);

        // Delete Device Cap: BAR Frame Cap reparents to DeviceControl (NOT revoked!), while BME drops to 0
        oz::sys_cap_delete(dev);
        std::uint64_t bar_sz = oz::sys_frame_size(bar);

        // Explicit Revoke on DeviceControl reclaims reparented BAR Frame Cap
        oz::sys_cap_revoke(oz::CAP_DEVICE_CONTROL);
        std::uint64_t bar_sz_after_rev = oz::sys_frame_size(bar);
        oz::g_slot_allocator.free(bar);

        oz::sys_cap_delete(root_iopt);
        oz::sys_cap_delete(io_ram);
        TEST_REPORT("KTEST", "IOMMU [6/9] Delete never triggers Revoke (3-tier parent ref & BAR Frame reparent/revoke)",
                    bar_ok == 0 && bme_after_grp_del == 0 && bar_sz >= 4096 && bar_sz_after_rev == 0);
    }

    // [7/9] Device Config Whitelist (ext space & BME & BAR write denied) + BAR Frame rejected by IOPTOp::MapFrame
    {
        std::uint32_t io_ram = oz::sys_ram_slice(oz::CAP_RAM, 32);
        std::uint32_t l1_iopt = oz::sys_io_pagetable_alloc(io_ram, 1);
        std::uint32_t grp = oz::g_slot_allocator.allocate_one();
        std::uint32_t dev = oz::g_slot_allocator.allocate_one();
        std::uint32_t bar = oz::g_slot_allocator.allocate_one();

        oz::sys_device_control_create_group(oz::CAP_DEVICE_CONTROL, ahci_gid, oz::CAP_SELF_CSPACE, grp);
        oz::sys_iommu_group_create_device(grp, ahci_sbdf, oz::CAP_SELF_CSPACE, dev);
        oz::sys_device_derive_bar_frame(dev, 5, oz::CAP_SELF_CSPACE, bar);

        std::uint32_t vid = 0;
        int rc_ok = oz::sys_device_read_config(dev, 0x00, 2, &vid);
        int wc_ext = oz::sys_device_write_config(dev, 0x100, 4, 0);     // SYS_ERR_PERM
        int wc_bar = oz::sys_device_write_config(dev, 0x24, 4, 0);      // SYS_ERR_PERM
        std::uint32_t cur_cmd = 0;
        oz::sys_device_read_config(dev, 0x04, 2, &cur_cmd);
        int wc_bme = oz::sys_device_write_config(dev, 0x04, 2, cur_cmd | 0x4U); // SYS_ERR_PERM
        int wc_intx = oz::sys_device_write_config(dev, 0x04, 2, cur_cmd | (1U << 10)); // 0 (INTx disable allowed)
        oz::sys_device_write_config(dev, 0x04, 2, cur_cmd);

        int map_bar_to_ioas = oz::sys_iopt_map_frame(l1_iopt, 0, bar, oz::IoMapFrameFlags::READ | oz::IoMapFrameFlags::WRITE);

        oz::sys_cap_delete(bar);
        oz::sys_cap_delete(dev);
        oz::sys_cap_delete(grp);
        oz::sys_cap_delete(l1_iopt);
        oz::sys_cap_delete(io_ram);

        TEST_REPORT("KTEST", "IOMMU [7/9] Device WriteConfig strict whitelist & BAR Frame denied in IOAS",
                    rc_ok == 0 && vid == 0x8086U && wc_ext == oz::SYS_ERR_PERM &&
                    wc_bar == oz::SYS_ERR_PERM && wc_bme == oz::SYS_ERR_PERM &&
                    wc_intx == 0 && map_bar_to_ioas == oz::SYS_ERR_PERM);
    }

    // [8/9] CAP_ROOT_IOPORT / CAP_ROOT_IOPORT_HIGH exclude 0xCF8..0xCFF
    {
        std::uint32_t s_low = oz::g_slot_allocator.allocate_one();
        std::uint32_t s_high = oz::g_slot_allocator.allocate_one();
        int c_cf8_low  = oz::sys_ioport_create(oz::CAP_ROOT_IOPORT, 0xCF8, 8, oz::CAP_SELF_CSPACE, s_low);
        int c_cf8_high = oz::sys_ioport_create(oz::CAP_ROOT_IOPORT_HIGH, 0xCF8, 8, oz::CAP_SELF_CSPACE, s_high);
        int w_cf8_low  = oz::sys_ioport_write(oz::CAP_ROOT_IOPORT, 0xCF8, 0, 4);
        int w_cf8_high = oz::sys_ioport_write(oz::CAP_ROOT_IOPORT_HIGH, 0xCFC, 0, 4);
        int c_high_ok  = oz::sys_ioport_create(oz::CAP_ROOT_IOPORT_HIGH, 0x1000, 4, oz::CAP_SELF_CSPACE, s_high);
        if (c_high_ok == 0) oz::sys_cap_delete(s_high);
        oz::g_slot_allocator.free(s_high);
        oz::g_slot_allocator.free(s_low);

        TEST_REPORT("KTEST", "IOMMU [8/9] PCI config ports 0xCF8..0xCFF excluded from IOPort caps",
                    c_cf8_low == oz::SYS_ERR_INVALID && c_cf8_high == oz::SYS_ERR_INVALID &&
                    w_cf8_low == oz::SYS_ERR_INVALID && w_cf8_high == oz::SYS_ERR_INVALID && c_high_ok == 0);
    }

    // [9/9] FaultNotification, ConfigureMsi + IRQHandler binding, and GENERIC_OP_DERIVE on new Cap types
    {
        std::uint32_t io_ram = oz::sys_ram_slice(oz::CAP_RAM, 32);
        std::uint32_t iopt = oz::sys_io_pagetable_alloc(io_ram, 0);
        std::uint32_t notif = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t irq = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x55);

        std::uint32_t grp = oz::g_slot_allocator.allocate_one();
        std::uint32_t dev = oz::g_slot_allocator.allocate_one();
        oz::sys_device_control_create_group(oz::CAP_DEVICE_CONTROL, ahci_gid, oz::CAP_SELF_CSPACE, grp);
        oz::sys_iommu_group_create_device(grp, ahci_sbdf, oz::CAP_SELF_CSPACE, dev);

        int fn_ok = ktest_bind_iommu_fault_notif(grp, notif, 0xABCD);
        std::uint64_t faddr = 0, finfo = 0;
        int gf_ok = oz::sys_iommu_group_get_last_fault(grp, &faddr, &finfo);
        int fn_clr = ktest_bind_iommu_fault_notif(grp, 0, 0);

        int msi_ok = oz::sys_device_configure_msi(dev, 0, irq);
        // Revoking irq automatically cleans up Device's bound IRQ & IRTE
        oz::sys_cap_revoke(irq);
        int msi_clr = oz::sys_device_configure_msi(dev, 0, 0);

        // GENERIC_OP_DERIVE attenuation on all 4 new Cap types
        std::uint32_t d_iopt = oz::g_slot_allocator.allocate_one();
        std::uint32_t d_dc   = oz::g_slot_allocator.allocate_one();
        std::uint32_t d_grp  = oz::g_slot_allocator.allocate_one();
        std::uint32_t d_dev  = oz::g_slot_allocator.allocate_one();
        int drv1 = oz::sys_cap_derive(iopt, d_iopt, oz::CapRights::for_io_pagetable(oz::SlotRights::NONE, oz::CommRights::NONE, oz::ObjectRights::IOPageTable::MAP).raw());
        int drv2 = oz::sys_cap_derive(oz::CAP_DEVICE_CONTROL, d_dc, oz::CapRights::for_device_control(oz::SlotRights::NONE, oz::CommRights::NONE).raw());
        int drv3 = oz::sys_cap_derive(grp, d_grp, oz::CapRights::for_iommu_group(oz::SlotRights::NONE, oz::CommRights::NONE, oz::ObjectRights::IommuGroup::BIND_IOAS).raw());
        int drv4 = oz::sys_cap_derive(dev, d_dev, oz::CapRights::for_device(oz::SlotRights::NONE, oz::CommRights::NONE, oz::ObjectRights::Device::CONFIG_READ).raw());

        // Attenuated Device Cap denies BUS_MASTER
        int denied_bme = oz::sys_device_set_bus_master(d_dev, true);
        // Attenuated IommuGroup Cap denies CREATE_DEVICE
        std::uint32_t tmp = oz::g_slot_allocator.allocate_one();
        int denied_cdev = oz::sys_iommu_group_create_device(d_grp, ahci_sbdf, oz::CAP_SELF_CSPACE, tmp);
        oz::g_slot_allocator.free(tmp);

        oz::sys_cap_delete(d_dev);
        oz::sys_cap_delete(d_grp);
        oz::sys_cap_delete(d_dc);
        oz::sys_cap_delete(d_iopt);
        oz::sys_cap_delete(dev);
        oz::sys_cap_delete(grp);
        oz::sys_cap_delete(irq);
        oz::sys_cap_delete(notif);
        oz::sys_cap_delete(iopt);
        oz::sys_cap_delete(io_ram);

        TEST_REPORT("KTEST", "IOMMU [9/9] FaultNotif, ConfigureMsi+IRTE revoke cleanup & Derive attenuation",
                    fn_ok == 0 && gf_ok == 0 && finfo == 0 && fn_clr == 0 &&
                    msi_ok == 0 && msi_clr == 0 &&
                    drv1 == 0 && drv2 == 0 && drv3 == 0 && drv4 == 0 &&
                    denied_bme == oz::SYS_ERR_PERM && denied_cdev == oz::SYS_ERR_PERM);
    }
}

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
            oz::sys_cap_delete(g_h2_lo_tcb);  // kill H_lo while irq_lo domain is paused
        } else if (g_h2_hi_action == 2) {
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

    // [3/5] RecvNotification extinction (recv_cap_count_ == 0) while SendNotification survives
    {
        std::uint32_t s = 0, r = 0;
        oz::sys_notification_create_pair(oz::CAP_RAM, &s, &r);
        g_n107_wait_notif = r;
        g_n107_wait_res = -999;
        std::uint32_t wt = ktest_make_worker(n107_wait_worker, 0x700F11000000ULL);
        std::uint32_t wb = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(wt, wb);
        SchedResult r_blk = ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb, 50000);

        oz::sys_cap_delete(r); // Last RecvNotification gone while `s` still holds ref_count_
        SchedResult r_woke = ktest_switch(oz::CAP_ROOT_SCHED_NODE, wb, 50000);
        int sig_after = oz::sys_notification_signal(s, 0xDEADULL, 0xBEEFULL);

        oz::sys_cap_delete(s);
        oz::sys_cap_delete(wb);
        oz::sys_cap_delete(wt);

        TEST_REPORT("KTEST", "Notif107 [3/5] Last RecvNotification delete cancels waiters while SendNotification lives",
                    r_blk.reason == SchedReason::BLOCKED &&
                    r_woke.reason == SchedReason::ORPHANED &&
                    g_n107_wait_res == oz::SYS_ERR_CANCELLED && sig_after == 0);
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

    // [3/5] RecvEndpoint: Recv(NONBLOCK) & ReplyRecv(NONBLOCK) SYS_ERR_PEER_CLOSED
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
        int n_poll = oz::sys_notification_poll(nr, &nlo);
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
        oz::sys_cap_delete(ep_send2); // send_cap_count_ == 0 while client is queued!

        g_p108_srv_recv_ep = ep_recv;
        g_p108_srv_recv_res = -999;
        g_p108_srv_recv_data0 = 0;
        g_p108_srv_recv_badge = 0;
        g_p108_srv_rr_res = -999;
        std::uint32_t srv_t = ktest_make_worker(p108_peer_closed_server_worker, 0x700F29000000ULL);
        std::uint32_t srv_b = oz::sys_sched_node_create(oz::CAP_RAM);
        oz::sys_tcb_bind_sched_node(srv_t, srv_b);
        SchedResult srv_sw = ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_b, 50000);   // Recv rendezvouses -> srv runs on cli_b, srv_b returns BLOCKED
        SchedResult cli_fin = ktest_switch(oz::CAP_ROOT_SCHED_NODE, cli_b, 50000);  // srv replies (ReplyRecv returns PEER_CLOSED), client exits on cli_b
        SchedResult srv_fin = ktest_switch(oz::CAP_ROOT_SCHED_NODE, srv_b, 50000);  // srv stores r_rr & exits

        oz::sys_cap_delete(srv_b);
        oz::sys_cap_delete(srv_t);
        oz::sys_cap_delete(cli_b);
        oz::sys_cap_delete(cli_t);
        oz::sys_cap_delete(ns);
        oz::sys_cap_delete(nr);
        oz::sys_cap_delete(ep_recv);

        TEST_REPORT("KTEST", "Pull108 [3/5] RecvEndpoint Recv/ReplyRecv(NONBLOCK) SYS_ERR_PEER_CLOSED",
                    r_fresh == oz::SYS_ERR_PEER_CLOSED &&
                    r_open == oz::SYS_ERR_WOULDBLOCK &&
                    n_poll == 0 && nlo == 0x80ULL &&
                    r_closed == oz::SYS_ERR_PEER_CLOSED &&
                    eh_res.code == oz::SYS_ERR_PEER_CLOSED &&
                    cli_sw.reason == SchedReason::BLOCKED &&
                    srv_sw.reason == SchedReason::BLOCKED &&
                    cli_fin.reason == SchedReason::ORPHANED &&
                    srv_fin.reason == SchedReason::ORPHANED &&
                    g_p108_srv_recv_res == 0 &&
                    g_p108_srv_recv_data0 == 0xCAFE108ULL &&
                    g_p108_srv_recv_badge == 0x99ULL &&
                    g_p108_srv_rr_res == oz::make_recv_phase_error(oz::SYS_ERR_PEER_CLOSED) &&
                    oz::is_reply_completed_error(g_p108_srv_rr_res) &&
                    oz::unwrap_recv_phase_error(g_p108_srv_rr_res) == oz::SYS_ERR_PEER_CLOSED &&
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
        // Deleting B after revoke triggers ~SchedNode() on B, releasing B->C so C becomes standalone WAIT_START
        oz::sys_cap_delete(b_b);
        oz::SchedNodeStateInfo c_info{};
        oz::sys_sched_node_get_state(c_b, &c_info);

        // C is now independent WAIT_START + Ready and directly switchable from A
        g_i110_c_spin = false;
        SchedResult r_c = ktest_switch(oz::CAP_ROOT_SCHED_NODE, c_b, 50000);

        oz::sys_cap_delete(c_b);
        oz::sys_cap_delete(b_tcb);
        oz::sys_cap_delete(c_tcb);

        TEST_REPORT("KTEST", "Issue110 [2/4] Active A->B->C revoke+destroy B: REVOKED + C standalone WAIT_START",
                    r_a.reason == SchedReason::REVOKED &&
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
        // Destroy B after revoke -> C->D remains intact as a frozen WAIT_START subchain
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

        TEST_REPORT("KTEST", "Issue110 [3/4] Active A->B->C->D revoke+destroy B: REVOKED + frozen C->D intact",
                    r_a.reason == SchedReason::REVOKED &&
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

} // namespace oz::ktest

extern "C" void _start() {
    oz::g_slot_allocator.reset();
    oz::init_default_heap_provider(nullptr);
    oz::sys_debug_print("\n\r========================================================\n\r");
    oz::sys_debug_print(" [OZ_OS] Standalone Kernel Test Runner (ktest)\n\r");
    oz::sys_debug_print("========================================================\n\r");

    oz::ktest::run_cap_handle_raii_tests();
    oz::ktest::run_capability_semantics_tests();
    oz::ktest::run_sched_scheduling_tests();
    oz::ktest::run_dual_sched_nonblocking_ipc_tests();
    oz::ktest::run_hierarchical_cartesian_scheduling_tests();
    oz::ktest::run_capability_lifecycle_new_spec_tests();
    oz::ktest::run_hierarchical_pagetable_tests();
    oz::ktest::run_cnode_and_cptr_tests();
    oz::ktest::run_invocation_pipeline_tests();
    oz::ktest::run_step3_ipc_tests();
    oz::ktest::run_transparent_interception_tests();
    oz::ktest::run_tier0_libozrt_tests();
    oz::ktest::run_tier0_libozipc_tests();
    oz::ktest::run_cnode_receiver_scope_and_hierarchy_tests();
    oz::ktest::run_state_machine_and_replyrecv_tests();
    oz::ktest::run_single_kernel_stack_tests();
    oz::ktest::run_cnode_and_endpoint_rights_tests();
    oz::ktest::run_tcb_configure_and_bind_sched_safety_tests();
    oz::ktest::run_frozen_subchain_lifecycle_tests();
    oz::ktest::run_ipc_call_chain_tests();
    oz::ktest::run_irq_virtual_sched_tests();
    oz::ktest::run_ram_slab_shadow_pt_tests();
    oz::ktest::run_ipc_64bit_cptr_abi_tests();
    oz::ktest::run_ipc_recv_placeholder_tests();
    oz::ktest::run_ipc_cap_transfer_semantics_tests();
    oz::ktest::run_kernel_invocation_unification_tests();
    oz::ktest::run_code_review_regression_tests();
    oz::ktest::run_strict_permission_model_tests();
    oz::ktest::run_sse_fpu_isolation_tests();
    oz::ktest::run_cdt_binding_cslot_tests();
    oz::ktest::run_fault_handling_redesign_tests();
    oz::ktest::run_empty_vspace_execution_tests();
    oz::ktest::run_irq_sched_domain_unification_tests();
    oz::ktest::run_o1_revoke_and_deep_cnode_tests();
    oz::ktest::run_iommu_and_device_capability_tests();
    oz::ktest::run_hardening_regression_tests();
    oz::ktest::run_hardening_suite2_regression_tests();
    oz::ktest::run_sched_unified_dispatch_exit_tests();
    oz::ktest::run_notification_redesign_tests();
    oz::ktest::run_pull_state_query_tests();
    oz::ktest::run_sched_node_3state_and_revoke_tests();
    oz::ktest::run_sched_node_switch_abi_and_stateless_pull_tests();
    oz::ktest::run_tcb_sched_node_dynamic_rebind_tests();

    oz::test::print_summary("KTEST");
    oz::test::exit_qemu();
}
