#include "control.hpp"
#include "dispatcher.hpp"
#include <oz/CapabilityTypes.hpp>
#include <oz/kproto/cnode.hpp>
#include <oz/kproto/cpu.hpp>
#include <oz/kproto/notif.hpp>
#include <oz/kproto/sched.hpp>
#include <oz/kproto/tcb.hpp>
#include <oz/proc_env/proc_env.hpp>
#include <oz/rt/root_cspace.hpp>
#include <oz/sched/protocol.hpp>
#include <cstdint>
#include <utility>

namespace oz::sched {
namespace {

sys::CPtr g_ctrl_ep{sys::CPTR_NULL};

constexpr std::uint32_t MAX_RETIRE_SPIN = 100000;
constexpr std::uint64_t USER_ADDR_MIN = 0x10000ULL;
constexpr std::uint64_t USER_ADDR_LIMIT = 0x0000800000000000ULL;

[[nodiscard]] ipc::ReplyMessage status_reply(OzError err) noexcept {
    const StatusResp resp{
        .status = static_cast<std::int32_t>(err),
        .reserved = 0,
    };
    return ipc::ReplyMessage::from_payload(resp);
}

[[nodiscard]] bool is_valid_cpu_id(std::uint32_t cpu_id) noexcept {
    return cpu_id < MAX_CPUS && g_cpus[cpu_id].has_core_cap;
}

[[nodiscard]] bool validate_cap_type_and_rights(sys::CPtr cap,
                                                CapType expected_type,
                                                CapRights required_rights) noexcept {
    if (cap.is_null()) {
        return false;
    }
    auto info_res = kproto::cnode::identify(sys::CPTR_ROOT, cap);
    if (!info_res.is_ok()) {
        return false;
    }
    const CapInfo& info = info_res.value();
    if (static_cast<CapType>(info.type) != expected_type) {
        return false;
    }
    const CapRights actual = CapRights::from_raw(info.rights);
    return required_rights.is_subset_of(actual);
}

[[nodiscard]] bool ensure_retire_ring_space(CpuContext& cpu, sys::CPtr old_cptr) noexcept {
    if (!cpu.started.load(std::impl::memory_order_acquire)) {
        return true;
    }
    const bool is_self_cpu = (current_lapic_id() == static_cast<std::uint8_t>(cpu.apic_id));
    if (is_self_cpu) {
        auto st_res = kproto::sched::get_state(old_cptr);
        const bool is_self_sched =
            st_res.is_ok() && st_res.value().dispatch_state == SchedNodeDispatchState::Active;
        if (!is_self_sched) {
            // Immediate retirement on self CPU for an inactive role uses zero ring slots.
            return true;
        }
        return cpu.retire_ring.has_space();
    }

    for (std::uint32_t i = 0; i < MAX_RETIRE_SPIN; ++i) {
        if (cpu.retire_ring.has_space()) {
            return true;
        }
        if (cpu.doorbell_send_cptr.is_valid()) {
            (void)kproto::notif::signal(cpu.doorbell_send_cptr, DOORBELL_BIT_CTRL_WAKE, 0);
        }
        __asm__ volatile("pause" ::: "memory");
    }
    return false;
}

void retire_old_role_cap(CpuContext& cpu, sys::CPtr old_cptr) noexcept {
    if (old_cptr.is_null()) {
        return;
    }

    (void)kproto::sched::unbind_notification(old_cptr);

    if (!cpu.started.load(std::impl::memory_order_acquire)) {
        (void)kproto::cnode::revoke(sys::CPTR_ROOT, old_cptr);
        (void)rt::RootCSpace::delete_cptr(old_cptr);
        return;
    }

    const bool is_self_cpu = (current_lapic_id() == static_cast<std::uint8_t>(cpu.apic_id));
    if (is_self_cpu) {
        auto st_res = kproto::sched::get_state(old_cptr);
        const bool is_self_sched =
            st_res.is_ok() && st_res.value().dispatch_state == SchedNodeDispatchState::Active;
        if (!is_self_sched) {
            (void)kproto::cnode::revoke(sys::CPTR_ROOT, old_cptr);
            (void)rt::RootCSpace::delete_cptr(old_cptr);
            return;
        }
        // Self-unbind: defer revoke/delete until after ReplyRecv returns control to dispatcher.
        (void)cpu.retire_ring.try_push(old_cptr, /*needs_revoke=*/true);
        if (cpu.doorbell_send_cptr.is_valid()) {
            (void)kproto::notif::signal(cpu.doorbell_send_cptr, DOORBELL_BIT_CTRL_WAKE, 0);
        }
        return;
    }

    // Remote CPU emergency cutoff: revoke & clear kernel CSlot immediately so the remote CPU
    // unwinds now and cannot re-enter old_cptr; defer bitmap slot release to the remote loop.
    (void)kproto::cnode::revoke(sys::CPTR_ROOT, old_cptr);
    (void)kproto::cnode::delete_slot(sys::CPTR_ROOT, old_cptr);
    (void)cpu.retire_ring.try_push(old_cptr, /*needs_revoke=*/false);
    if (cpu.doorbell_send_cptr.is_valid()) {
        (void)kproto::notif::signal(cpu.doorbell_send_cptr, DOORBELL_BIT_CTRL_WAKE, 0);
    }
}

[[nodiscard]] ipc::ReplyMessage handle_query_cpu_count(std::uint64_t perms) noexcept {
    if ((perms & badge::PERM_QUERY) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    const QueryCpuCountResp resp{
        .status = static_cast<std::int32_t>(OzError::Success),
        .cpu_count = g_cpu_count,
        .bsp_cpu_id = g_bsp_cpu_id,
        .reserved = 0,
        .online_ap_mask = build_online_cpu_mask(),
    };
    return ipc::ReplyMessage::from_payload(resp);
}

[[nodiscard]] ipc::ReplyMessage handle_query_role_state(std::uint64_t perms,
                                                        const ipc::IncomingMessage& req) noexcept {
    if ((perms & badge::PERM_QUERY) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    const auto payload = req.unpack<QueryRoleStateReq>();
    if (!is_valid_cpu_id(payload.cpu_id) || !is_valid_role(payload.role)) {
        return status_reply(OzError::InvalidArgument);
    }

    const RoleSlot& slot = g_cpus[payload.cpu_id].roles[payload.role];
    const std::uint64_t raw = slot.published_cptr.load(std::impl::memory_order_acquire);
    std::uint32_t dispatch_state = static_cast<std::uint32_t>(SchedNodeDispatchState::Unready);
    if (raw != 0) {
        dispatch_state = slot.last_dispatch_state.load(std::impl::memory_order_relaxed);
        auto st_res = kproto::sched::get_state(sys::CPtr{raw});
        if (st_res.is_ok()) {
            dispatch_state = static_cast<std::uint32_t>(st_res.value().dispatch_state);
        }
    }

    const QueryRoleStateResp resp{
        .status = static_cast<std::int32_t>(OzError::Success),
        .bound = (raw != 0) ? 1U : 0U,
        .dispatch_state = dispatch_state,
        .reserved = 0,
        .time_limit_us = slot.time_limit_us.load(std::impl::memory_order_relaxed),
        .dispatch_count = slot.dispatch_count.load(std::impl::memory_order_relaxed),
        .timeout_count = slot.timeout_count.load(std::impl::memory_order_relaxed),
    };
    return ipc::ReplyMessage::from_payload(resp);
}

[[nodiscard]] ipc::ReplyMessage handle_bind_role_node(std::uint64_t perms,
                                                      ipc::IncomingMessage& req) noexcept {
    if (!req.has_cap()) {
        return status_reply(OzError::InvalidArgument);
    }
    const auto payload_res = req.try_unpack<BindRoleNodeReq>();
    if (!payload_res.is_ok()) {
        return status_reply(payload_res.error());
    }
    const BindRoleNodeReq& payload = payload_res.value();
    if (!is_valid_cpu_id(payload.cpu_id) || !is_valid_role(payload.role)) {
        return status_reply(OzError::InvalidArgument);
    }
    const auto role = static_cast<Role>(payload.role);
    if ((perms & badge::perm_for_role(role)) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    if (payload.time_limit_us > MAX_TIME_LIMIT_US) {
        return status_reply(OzError::InvalidArgument);
    }

    const CapRights required = CapRights::for_sched_node(
        SlotRights::DUPLICATE | SlotRights::REVOKE,
        CommRights::GRANT,
        ObjectRights::SchedNode::USE | ObjectRights::SchedNode::BIND_NOTIF |
            ObjectRights::SchedNode::READ_STATE);
    if (!validate_cap_type_and_rights(req.received_cap.cptr(), CapType::SchedNode, required)) {
        return status_reply(OzError::InvalidArgument);
    }

    auto st_res = kproto::sched::get_state(req.received_cap.cptr());
    if (!st_res.is_ok() || st_res.value().dispatch_state == SchedNodeDispatchState::Active) {
        return status_reply(OzError::AlreadyExists);
    }

    CpuContext& cpu = g_cpus[payload.cpu_id];
    RoleSlot& slot = cpu.roles[payload.role];

    const std::uint64_t existing_raw = slot.published_cptr.load(std::impl::memory_order_relaxed);
    if (existing_raw != 0 && !ensure_retire_ring_space(cpu, sys::CPtr{existing_raw})) {
        return status_reply(OzError::WouldBlock);
    }

    if (cpu.doorbell_send_cptr.is_valid()) {
        const auto bind_res = kproto::sched::bind_notification(
            req.received_cap.cptr(), cpu.doorbell_send_cptr, role_doorbell_bit(role));
        if (!bind_res.is_ok()) {
            return status_reply(bind_res.error());
        }
    }

    const std::uint64_t effective_limit =
        (payload.time_limit_us == 0) ? default_time_limit_us(role) : payload.time_limit_us;
    const sys::CPtr new_cptr = req.received_cap.release();

    slot.time_limit_us.store(effective_limit, std::impl::memory_order_relaxed);
    const std::uint64_t old_raw =
        slot.published_cptr.exchange(new_cptr.raw, std::impl::memory_order_acq_rel);
    slot.published_gen.fetch_add(1, std::impl::memory_order_release);

    if (old_raw != 0) {
        retire_old_role_cap(cpu, sys::CPtr{old_raw});
    }
    if (cpu.doorbell_send_cptr.is_valid()) {
        (void)kproto::notif::signal(cpu.doorbell_send_cptr, DOORBELL_BIT_CTRL_WAKE, 0);
    }
    return status_reply(OzError::Success);
}

[[nodiscard]] ipc::ReplyMessage handle_unbind_role_node(std::uint64_t perms,
                                                        const ipc::IncomingMessage& req) noexcept {
    const auto payload = req.unpack<UnbindRoleNodeReq>();
    if (!is_valid_cpu_id(payload.cpu_id) || !is_valid_role(payload.role)) {
        return status_reply(OzError::InvalidArgument);
    }
    const auto role = static_cast<Role>(payload.role);
    if ((perms & badge::perm_for_role(role)) == 0) {
        return status_reply(OzError::PermissionDenied);
    }

    CpuContext& cpu = g_cpus[payload.cpu_id];
    RoleSlot& slot = cpu.roles[payload.role];

    const std::uint64_t existing_raw = slot.published_cptr.load(std::impl::memory_order_acquire);
    if (existing_raw == 0) {
        return status_reply(OzError::Success);
    }
    if (!ensure_retire_ring_space(cpu, sys::CPtr{existing_raw})) {
        return status_reply(OzError::WouldBlock);
    }

    const std::uint64_t old_raw =
        slot.published_cptr.exchange(0, std::impl::memory_order_acq_rel);
    slot.published_gen.fetch_add(1, std::impl::memory_order_release);
    slot.last_dispatch_state.store(
        static_cast<std::uint32_t>(SchedNodeDispatchState::Unready),
        std::impl::memory_order_relaxed);
    slot.consecutive_timeouts.store(0, std::impl::memory_order_relaxed);

    if (old_raw != 0) {
        retire_old_role_cap(cpu, sys::CPtr{old_raw});
    }
    return status_reply(OzError::Success);
}

[[nodiscard]] ipc::ReplyMessage handle_update_time_limit(std::uint64_t perms,
                                                         const ipc::IncomingMessage& req) noexcept {
    const auto payload = req.unpack<UpdateRoleTimeLimitReq>();
    if (!is_valid_cpu_id(payload.cpu_id) || !is_valid_role(payload.role)) {
        return status_reply(OzError::InvalidArgument);
    }
    const auto role = static_cast<Role>(payload.role);
    if ((perms & badge::perm_for_role(role)) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    if (payload.time_limit_us == 0 || payload.time_limit_us > MAX_TIME_LIMIT_US) {
        return status_reply(OzError::InvalidArgument);
    }

    RoleSlot& slot = g_cpus[payload.cpu_id].roles[payload.role];
    if (slot.published_cptr.load(std::impl::memory_order_acquire) == 0) {
        return status_reply(OzError::NotFound);
    }
    slot.time_limit_us.store(payload.time_limit_us, std::impl::memory_order_release);
    return status_reply(OzError::Success);
}

[[nodiscard]] ipc::ReplyMessage handle_ap_register_tcb(std::uint64_t perms,
                                                       ipc::IncomingMessage& req) noexcept {
    if ((perms & badge::PERM_START_AP) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    if (!req.has_cap()) {
        return status_reply(OzError::InvalidArgument);
    }
    const auto payload_res = req.try_unpack<ApRegisterCapReq>();
    if (!payload_res.is_ok()) {
        return status_reply(payload_res.error());
    }
    const std::uint32_t cpu_id = payload_res.value().cpu_id;
    if (!is_valid_cpu_id(cpu_id) || cpu_id == g_bsp_cpu_id) {
        return status_reply(OzError::InvalidArgument);
    }
    if (g_cpus[cpu_id].started.load(std::impl::memory_order_acquire)) {
        return status_reply(OzError::AlreadyExists);
    }

    const CapRights required = CapRights::for_tcb(
        SlotRights::DUPLICATE,
        CommRights::GRANT,
        ObjectRights::Tcb::CONFIGURE | ObjectRights::Tcb::SET_CONTEXT |
            ObjectRights::Tcb::BIND_SCHED_NODE);
    if (!validate_cap_type_and_rights(req.received_cap.cptr(), CapType::TCB, required)) {
        return status_reply(OzError::InvalidArgument);
    }

    g_ap_staging[cpu_id].tcb = std::move(req.received_cap);
    return status_reply(OzError::Success);
}

[[nodiscard]] ipc::ReplyMessage handle_ap_register_base_sched(std::uint64_t perms,
                                                              ipc::IncomingMessage& req) noexcept {
    if ((perms & badge::PERM_START_AP) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    if (!req.has_cap()) {
        return status_reply(OzError::InvalidArgument);
    }
    const auto payload_res = req.try_unpack<ApRegisterCapReq>();
    if (!payload_res.is_ok()) {
        return status_reply(payload_res.error());
    }
    const std::uint32_t cpu_id = payload_res.value().cpu_id;
    if (!is_valid_cpu_id(cpu_id) || cpu_id == g_bsp_cpu_id) {
        return status_reply(OzError::InvalidArgument);
    }
    if (g_cpus[cpu_id].started.load(std::impl::memory_order_acquire)) {
        return status_reply(OzError::AlreadyExists);
    }

    const CapRights required = CapRights::for_sched_node(
        SlotRights::DUPLICATE,
        CommRights::GRANT,
        ObjectRights::SchedNode::USE | ObjectRights::SchedNode::READ_STATE);
    if (!validate_cap_type_and_rights(req.received_cap.cptr(), CapType::SchedNode, required)) {
        return status_reply(OzError::InvalidArgument);
    }

    g_ap_staging[cpu_id].base_sched = std::move(req.received_cap);
    return status_reply(OzError::Success);
}

[[nodiscard]] ipc::ReplyMessage handle_start_ap(std::uint64_t perms,
                                                ipc::IncomingMessage& req) noexcept {
    if ((perms & badge::PERM_START_AP) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    if (!req.has_cap()) {
        return status_reply(OzError::InvalidArgument);
    }
    const auto payload_res = req.try_unpack<StartApReq>();
    if (!payload_res.is_ok()) {
        return status_reply(payload_res.error());
    }
    const StartApReq& payload = payload_res.value();
    const std::uint32_t cpu_id = payload.cpu_id;
    if (!is_valid_cpu_id(cpu_id) || cpu_id == g_bsp_cpu_id) {
        return status_reply(OzError::InvalidArgument);
    }

    CpuContext& cpu = g_cpus[cpu_id];
    if (cpu.started.load(std::impl::memory_order_acquire)) {
        return status_reply(OzError::AlreadyExists);
    }

    ApStaging& staged = g_ap_staging[cpu_id];
    if (!staged.tcb.is_valid() || !staged.base_sched.is_valid()) {
        return status_reply(OzError::InvalidArgument);
    }

    const CapRights doorbell_req = CapRights::for_recv_notification(
        SlotRights::DUPLICATE,
        CommRights::GRANT,
        ObjectRights::RecvNotification::WAIT | ObjectRights::RecvNotification::CREATE_SEND);
    if (!validate_cap_type_and_rights(
            req.received_cap.cptr(), CapType::RecvNotification, doorbell_req)) {
        return status_reply(OzError::InvalidArgument);
    }

    std::uint64_t sp = 0;
    if (payload.stack_top == 0) {
        sp = reinterpret_cast<std::uint64_t>(&g_ap_stacks[cpu_id][AP_STACK_SIZE]) - 8;
    } else {
        if (payload.stack_top < USER_ADDR_MIN ||
            payload.stack_top >= USER_ADDR_LIMIT ||
            (payload.stack_top & 0x7ULL) != 0) {
            return status_reply(OzError::InvalidArgument);
        }
        sp = (payload.stack_top & ~std::uint64_t{15}) - 8;
    }
    *reinterpret_cast<std::uint64_t*>(sp) = static_cast<std::uint64_t>(cpu_id);

    auto send_slot_res = rt::RootCSpace::alloc();
    if (!send_slot_res.is_ok()) {
        return status_reply(send_slot_res.error());
    }
    rt::OwnedCPtr doorbell_send = std::move(send_slot_res.value());
    const CapRights send_rights =
        CapRights::for_send_notification(SlotRights::DUPLICATE, CommRights::GRANT);
    if (auto r = kproto::notif::create_send_notification(
            req.received_cap.cptr(), doorbell_send.cptr(), send_rights);
        !r.is_ok()) {
        return status_reply(r.error());
    }

    const sys::CPtr self_cnode = proc_env::find(proc_env::names::SELF_CNODE);
    const sys::CPtr self_vspace = proc_env::find(proc_env::names::SELF_VSPACE);
    if (self_cnode.is_null() || self_vspace.is_null()) {
        return status_reply(OzError::InvalidCptr);
    }

    if (auto r = kproto::tcb::set_cspace(staged.tcb.cptr(), self_cnode); !r.is_ok()) {
        return status_reply(r.error());
    }
    if (auto r = kproto::tcb::set_vspace(staged.tcb.cptr(), self_vspace); !r.is_ok()) {
        return status_reply(r.error());
    }
    if (auto r = kproto::tcb::set_context(
            staged.tcb.cptr(),
            reinterpret_cast<std::uint64_t>(&ap_dispatcher_trampoline),
            sp);
        !r.is_ok()) {
        return status_reply(r.error());
    }
    if (auto r = kproto::tcb::bind_sched_node(staged.tcb.cptr(), staged.base_sched.cptr());
        !r.is_ok()) {
        return status_reply(r.error());
    }

    // Bind notifications on any roles registered before StartAp.
    std::uint32_t prebound_mask = 0;
    for (std::size_t r = 0; r < ROLE_COUNT; ++r) {
        const std::uint64_t raw = cpu.roles[r].published_cptr.load(std::impl::memory_order_relaxed);
        if (raw != 0) {
            if (auto br = kproto::sched::bind_notification(
                    sys::CPtr{raw},
                    doorbell_send.cptr(),
                    role_doorbell_bit(static_cast<Role>(r)));
                !br.is_ok()) {
                for (std::size_t undo = 0; undo < r; ++undo) {
                    if ((prebound_mask & (1U << undo)) != 0) {
                        const std::uint64_t u_raw =
                            cpu.roles[undo].published_cptr.load(std::impl::memory_order_relaxed);
                        (void)kproto::sched::unbind_notification(sys::CPtr{u_raw});
                    }
                }
                (void)kproto::tcb::unbind_sched_node(staged.tcb.cptr());
                return status_reply(br.error());
            }
            prebound_mask |= (1U << r);
        }
    }

    cpu.base_sched_cptr = staged.base_sched.cptr();
    cpu.doorbell_recv_cptr = req.received_cap.cptr();
    cpu.doorbell_send_cptr = doorbell_send.cptr();
    cpu.started.store(true, std::impl::memory_order_release);

    if (auto r = kproto::cpu::bind_base_sched(cpu.cpu_core_cptr, cpu.base_sched_cptr);
        !r.is_ok()) {
        cpu.started.store(false, std::impl::memory_order_release);
        cpu.base_sched_cptr = sys::CPTR_NULL;
        cpu.doorbell_recv_cptr = sys::CPTR_NULL;
        cpu.doorbell_send_cptr = sys::CPTR_NULL;
        for (std::size_t undo = 0; undo < ROLE_COUNT; ++undo) {
            if ((prebound_mask & (1U << undo)) != 0) {
                const std::uint64_t u_raw =
                    cpu.roles[undo].published_cptr.load(std::impl::memory_order_relaxed);
                (void)kproto::sched::unbind_notification(sys::CPtr{u_raw});
            }
        }
        (void)kproto::tcb::unbind_sched_node(staged.tcb.cptr());
        return status_reply(r.error());
    }

    ApPermanentCaps& perm = g_ap_caps[cpu_id];
    perm.tcb = std::move(staged.tcb);
    perm.base_sched = std::move(staged.base_sched);
    perm.doorbell_recv = std::move(req.received_cap);
    perm.doorbell_send = std::move(doorbell_send);
    return status_reply(OzError::Success);
}

} // namespace

void set_ctrl_endpoint(sys::CPtr ep) noexcept {
    g_ctrl_ep = ep;
}

ipc::ReplyMessage handle_control_ipc(ipc::IncomingMessage& req) noexcept {
    bool badge_valid = false;
    const std::uint64_t perms = badge::effective_perms(req.badge, badge_valid);
    if (!badge_valid) {
        return status_reply(OzError::PermissionDenied);
    }

    const auto op = static_cast<Op>(req.data[0] & 0xFFFFFFFFULL);
    switch (op) {
        case Op::QueryCpuCount:
            return handle_query_cpu_count(perms);
        case Op::QueryRoleState:
            return handle_query_role_state(perms, req);
        case Op::BindRoleNode:
            return handle_bind_role_node(perms, req);
        case Op::UnbindRoleNode:
            return handle_unbind_role_node(perms, req);
        case Op::UpdateRoleTimeLimit:
            return handle_update_time_limit(perms, req);
        case Op::ApRegisterTcb:
            return handle_ap_register_tcb(perms, req);
        case Op::ApRegisterBaseSched:
            return handle_ap_register_base_sched(perms, req);
        case Op::StartAp:
            return handle_start_ap(perms, req);
        default:
            return status_reply(OzError::InvalidArgument);
    }
}

extern "C" [[noreturn]] void _oz_sched_ctrl_worker_entry() noexcept {
    while (true) {
        (void)ipc::ServerLoop(g_ctrl_ep, /*accept_cap=*/true).run(handle_control_ipc);
        __asm__ volatile("pause" ::: "memory");
    }
}

[[gnu::naked]] void ctrl_worker_trampoline() noexcept {
    __asm__ volatile(
        "andq $-16, %%rsp\n"
        "call _oz_sched_ctrl_worker_entry\n"
        "1:\n"
        "pause\n"
        "jmp 1b\n"
        ::: "memory"
    );
}

} // namespace oz::sched
