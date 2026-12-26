#pragma once

#include "cap_handle_base.hpp"
#include "detail/invoke_helpers.hpp"
#include <cstdint>

namespace oz {

// ============================================================================
// EndpointHandle
// ============================================================================

class EndpointHandle : public CapHandleMixin<EndpointHandle> {
private:
    static void populate_recv_msg(const SysInvokeResult& res, IPCMessage* recv_msg,
                                  std::uint32_t effective_slot) noexcept {
        if (!recv_msg) return;
        recv_msg->data[0] = res.rsi;
        recv_msg->data[1] = res.rdx;
        recv_msg->data[2] = res.r10;
        recv_msg->data[3] = res.r8;
        recv_msg->data[4] = res.r9;
        recv_msg->badge = res.badge;
        recv_msg->has_cap = res.has_cap;
        recv_msg->transferred_cap = res.has_cap ? effective_slot : 0;
    }

public:
    using CapHandleMixin<EndpointHandle>::CapHandleMixin;

    static bool create_pair(EndpointHandle& ep0, EndpointHandle& ep1,
                            std::uint32_t ram_cap = CAP_RAM,
                            ChannelMode mode0 = ChannelMode::BLOCKING,
                            ChannelMode mode1 = ChannelMode::BLOCKING) {
        std::uint32_t c0 = 0, c1 = 0;
        if (!sys_endpoint_create(ram_cap, &c0, &c1, mode0, mode1)) {
            return false;
        }
        ep0 = EndpointHandle(encode_cptr(c0, 12), true);
        ep1 = EndpointHandle(encode_cptr(c1, 12), true);
        return true;
    }

    SysInvokeResult call(std::uint64_t d0 = 0, std::uint64_t d1 = 0, std::uint64_t d2 = 0, std::uint64_t d3 = 0, std::uint64_t d4 = 0,
                         std::uint64_t send_cptr = CPTR_NULL, std::uint64_t recv_cptr = CPTR_NULL,
                         IpcSendCapMode cap_mode = IpcSendCapMode::NONE,
                         bool nonblock = false) const {
        if (!is_valid()) return SysInvokeResult{static_cast<std::int64_t>(SYS_ERR_INVALID_CPTR)};
        if (cap_mode == IpcSendCapMode::NONE && send_cptr != CPTR_NULL) {
            cap_mode = IpcSendCapMode::COPY;
        }
        std::uint64_t s_cptr = (cap_mode != IpcSendCapMode::NONE && send_cptr != CPTR_NULL) ? to_root_cptr(send_cptr) : send_cptr;
        std::uint64_t r_cptr = (recv_cptr != CPTR_NULL) ? to_root_cptr(recv_cptr) : CPTR_NULL;
        std::uint64_t ctrl_rax = pack_ipc_ctrl(Syscall::Call, nonblock, cap_mode);
        return sys_invoke_ipc(ctrl_rax, cptr_, d0, d1, d2, d3, d4, s_cptr, r_cptr);
    }

    SysInvokeResult reply_recv(std::uint64_t d0 = 0, std::uint64_t d1 = 0, std::uint64_t d2 = 0, std::uint64_t d3 = 0, std::uint64_t d4 = 0,
                               std::uint64_t send_cptr = CPTR_NULL, std::uint64_t recv_cptr = CPTR_NULL,
                               IpcSendCapMode cap_mode = IpcSendCapMode::NONE,
                               bool nonblock = false) const {
        if (!is_valid()) return SysInvokeResult{static_cast<std::int64_t>(SYS_ERR_INVALID_CPTR)};
        if (cap_mode == IpcSendCapMode::NONE && send_cptr != CPTR_NULL) {
            cap_mode = IpcSendCapMode::COPY;
        }
        std::uint64_t s_cptr = (cap_mode != IpcSendCapMode::NONE && send_cptr != CPTR_NULL) ? to_root_cptr(send_cptr) : send_cptr;
        std::uint64_t r_cptr = (recv_cptr != CPTR_NULL) ? to_root_cptr(recv_cptr) : CPTR_NULL;
        std::uint64_t ctrl_rax = pack_ipc_ctrl(Syscall::ReplyRecv, nonblock, cap_mode);
        return sys_invoke_ipc(ctrl_rax, cptr_, d0, d1, d2, d3, d4, s_cptr, r_cptr);
    }

    SysInvokeResult recv(std::uint64_t recv_cptr = CPTR_NULL, bool nonblock = false) const {
        if (!is_valid()) return SysInvokeResult{static_cast<std::int64_t>(SYS_ERR_INVALID_CPTR)};
        std::uint64_t r_cptr = (recv_cptr != CPTR_NULL) ? to_root_cptr(recv_cptr) : CPTR_NULL;
        std::uint64_t ctrl_rax = pack_ipc_ctrl(Syscall::Recv, nonblock);
        return sys_invoke_ipc(ctrl_rax, cptr_, 0, 0, 0, 0, 0, 0, r_cptr);
    }

    SysInvokeResult reply(std::uint64_t d0 = 0, std::uint64_t d1 = 0, std::uint64_t d2 = 0, std::uint64_t d3 = 0, std::uint64_t d4 = 0,
                          std::uint64_t send_cptr = CPTR_NULL, IpcSendCapMode cap_mode = IpcSendCapMode::NONE,
                          bool nonblock = false) const {
        if (cap_mode == IpcSendCapMode::NONE && send_cptr != CPTR_NULL) {
            cap_mode = IpcSendCapMode::COPY;
        }
        std::uint64_t s_cptr = (cap_mode != IpcSendCapMode::NONE && send_cptr != CPTR_NULL) ? to_root_cptr(send_cptr) : send_cptr;
        std::uint64_t ctrl_rax = pack_ipc_ctrl(Syscall::Reply, nonblock, cap_mode);
        return sys_invoke_ipc(ctrl_rax, 0, d0, d1, d2, d3, d4, s_cptr, 0);
    }

    int call_msg_ext(const IPCMessage* send_msg, IPCMessage* recv_msg, std::uint32_t flags = 0, std::uint32_t recv_slot = 0) const {
        if (!is_valid()) return SYS_ERR_INVALID_CPTR;
        std::uint32_t effective_slot = (recv_slot == IPC_RECV_SLOT_NONE) ? 0 : recv_slot;
        bool has_send_cap = (send_msg && send_msg->has_cap);
        IpcSendCapMode cap_mode = has_send_cap ? IpcSendCapMode::COPY : IpcSendCapMode::NONE;
        std::uint64_t send_cptr = (has_send_cap && send_msg->transferred_cap != 0)
            ? detail::root_slot_cptr(send_msg->transferred_cap)
            : CPTR_NULL;
        std::uint64_t recv_cptr = (effective_slot != 0)
            ? detail::root_slot_cptr(effective_slot)
            : CPTR_NULL;
        bool nonblock = (flags & IPC_FLAG_NONBLOCK) != 0;
        SysInvokeResult res = call(
            send_msg ? send_msg->data[0] : 0,
            send_msg ? send_msg->data[1] : 0,
            send_msg ? send_msg->data[2] : 0,
            send_msg ? send_msg->data[3] : 0,
            send_msg ? send_msg->data[4] : 0,
            send_cptr, recv_cptr, cap_mode, nonblock);
        if (res.code == 0) {
            populate_recv_msg(res, recv_msg, effective_slot);
            return 0;
        }
        return static_cast<int>(res.code);
    }

    bool call_msg(const IPCMessage* send_msg, IPCMessage* recv_msg, std::uint32_t recv_slot = 0) const {
        return call_msg_ext(send_msg, recv_msg, 0, recv_slot) == 0;
    }

    int reply_recv_msg(const IPCMessage* reply_msg, IPCMessage* recv_msg, std::uint32_t flags = 0, std::uint32_t recv_slot = 0) const {
        std::uint32_t effective_slot = (recv_slot == IPC_RECV_SLOT_NONE) ? 0 : recv_slot;
        bool has_reply_cap = (reply_msg && reply_msg->has_cap);
        bool copy_delete = (flags & IPC_FLAG_CAP_COPY_DELETE) != 0;
        IpcSendCapMode cap_mode = has_reply_cap
            ? (copy_delete ? IpcSendCapMode::COPY_DELETE : IpcSendCapMode::COPY)
            : IpcSendCapMode::NONE;
        std::uint64_t send_cptr = (has_reply_cap && reply_msg->transferred_cap != 0)
            ? detail::root_slot_cptr(reply_msg->transferred_cap)
            : CPTR_NULL;
        std::uint64_t recv_cptr = (recv_msg != nullptr && effective_slot != 0)
            ? detail::root_slot_cptr(effective_slot)
            : CPTR_NULL;
        bool nonblock = (flags & IPC_FLAG_NONBLOCK) != 0;
        SysInvokeResult res{};
        if (reply_msg != nullptr && recv_msg != nullptr) {
            res = reply_recv(reply_msg->data[0], reply_msg->data[1], reply_msg->data[2],
                             reply_msg->data[3], reply_msg->data[4],
                             send_cptr, recv_cptr, cap_mode, nonblock);
        } else if (reply_msg != nullptr) {
            res = reply(reply_msg->data[0], reply_msg->data[1], reply_msg->data[2],
                        reply_msg->data[3], reply_msg->data[4],
                        send_cptr, cap_mode, nonblock);
        } else {
            res = recv(recv_cptr, nonblock);
        }
        if (res.code == 0) {
            populate_recv_msg(res, recv_msg, effective_slot);
            return 0;
        }
        return static_cast<int>(res.code);
    }
};
static_assert(sizeof(EndpointHandle) == sizeof(CapHandle), "Derived handle must not add members");

// ============================================================================
// RecvNotificationHandle / SendNotificationHandle
// ============================================================================

class SendNotificationHandle : public CapHandleMixin<SendNotificationHandle> {
public:
    using CapHandleMixin<SendNotificationHandle>::CapHandleMixin;

    std::int64_t signal(std::uint64_t mask_lo = 0, std::uint64_t mask_hi = 0) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(SendNotificationOp::Signal), mask_lo, mask_hi);
    }
};
static_assert(sizeof(SendNotificationHandle) == sizeof(CapHandle), "Derived handle must not add members");

class RecvNotificationHandle : public CapHandleMixin<RecvNotificationHandle> {
private:
    std::int64_t wait_or_poll(RecvNotificationOp op, std::uint64_t* out_lo, std::uint64_t* out_hi) const {
        auto res = detail::invoke_call(cptr_, static_cast<std::uint64_t>(op));
        if (res.code == 0 && res.rsi == 0) {
            if (out_lo) *out_lo = res.rdx;
            if (out_hi) *out_hi = res.r10;
            return 0;
        }
        if (out_lo) *out_lo = 0;
        if (out_hi) *out_hi = 0;
        return detail::unpack_status(res);
    }

public:
    using CapHandleMixin<RecvNotificationHandle>::CapHandleMixin;
    static RecvNotificationHandle create(std::uint32_t ram_cap = CAP_RAM) {
        std::uint32_t slot = sys_notification_create(ram_cap);
        if (slot == INVALID_CAP_ID) return RecvNotificationHandle{};
        return RecvNotificationHandle(encode_cptr(slot, 12), true);
    }

    Result<NotifMask> wait_128() const {
        std::uint64_t lo = 0;
        std::uint64_t hi = 0;
        std::int64_t st = wait_or_poll(RecvNotificationOp::Wait, &lo, &hi);
        if (st == 0) {
            return NotifMask{lo, hi};
        }
        return to_oz_error(st);
    }

    Result<NotifMask> poll_128() const {
        std::uint64_t lo = 0;
        std::uint64_t hi = 0;
        std::int64_t st = wait_or_poll(RecvNotificationOp::Poll, &lo, &hi);
        if (st == 0) {
            return NotifMask{lo, hi};
        }
        return to_oz_error(st);
    }

    Result<std::uint64_t> wait() const {
        auto r = wait_128();
        if (!r.is_ok()) return r.error();
        return r.value().lo;
    }

    Result<std::uint64_t> poll() const {
        auto r = poll_128();
        if (!r.is_ok()) return r.error();
        return r.value().lo;
    }

    std::int64_t wait(std::uint64_t* out_lo, std::uint64_t* out_hi = nullptr) const {
        return wait_or_poll(RecvNotificationOp::Wait, out_lo, out_hi);
    }

    std::int64_t poll(std::uint64_t* out_lo, std::uint64_t* out_hi = nullptr) const {
        return wait_or_poll(RecvNotificationOp::Poll, out_lo, out_hi);
    }

    std::int64_t create_send_notification(std::uint64_t dest_cptr,
                                          CapRights requested_rights = CapRights::for_send_notification(SlotRights::ALL, CommRights::ALL),
                                          std::uint64_t mask_lo = 0, std::uint64_t mask_hi = 0) const {
        return detail::invoke_derive_out(cptr_,
                                         static_cast<std::uint64_t>(RecvNotificationOp::CreateSendNotification),
                                         dest_cptr,
                                         requested_rights.raw(),
                                         mask_lo,
                                         mask_hi);
    }

    std::int64_t derive_send_notification(std::uint64_t parent_send_cptr, std::uint64_t dest_cptr,
                                          CapRights requested_rights = CapRights::for_send_notification(SlotRights::ALL, CommRights::ALL),
                                          std::uint64_t mask_lo = 0, std::uint64_t mask_hi = 0) const {
        if (parent_send_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
        return detail::invoke_derive_out(cptr_,
                                         static_cast<std::uint64_t>(RecvNotificationOp::DeriveSendNotification),
                                         dest_cptr,
                                         requested_rights.raw(),
                                         mask_lo,
                                         mask_hi,
                                         0,
                                         parent_send_cptr,
                                         IpcSendCapMode::COPY_REVOKE);
    }

    std::int64_t bind_parent(std::uint64_t parent_send_cptr, std::uint64_t mask_lo, std::uint64_t mask_hi = 0) const {
        if (parent_send_cptr == CPTR_NULL || parent_send_cptr == INVALID_CAP_ID) {
            return SYS_ERR_INVALID_CPTR;
        }
        return detail::invoke_send_cap(cptr_,
                                       static_cast<std::uint64_t>(RecvNotificationOp::BindParent),
                                       parent_send_cptr,
                                       mask_lo,
                                       mask_hi);
    }

    std::int64_t unbind_parent() const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(RecvNotificationOp::UnbindParent));
    }
};
static_assert(sizeof(RecvNotificationHandle) == sizeof(CapHandle), "Derived handle must not add members");

// ============================================================================
// RecvEndpointHandle
// ============================================================================

class RecvEndpointHandle : public CapHandleMixin<RecvEndpointHandle, EndpointHandle> {
public:
    using CapHandleMixin<RecvEndpointHandle, EndpointHandle>::CapHandleMixin;

    std::int64_t create_send_endpoint(std::uint64_t dest_cptr, CapRights requested_rights = CapRights::ALL,
                                      std::uint64_t badge = 0, std::uint64_t mode = 0) const {
        return detail::invoke_derive_out(cptr_,
                                         static_cast<std::uint64_t>(RecvEndpointOp::CreateSendEndpoint),
                                         dest_cptr,
                                         requested_rights.raw(),
                                         badge,
                                         mode);
    }

    std::int64_t derive_send_endpoint(std::uint64_t parent_send_ep_cptr, std::uint64_t dest_cptr,
                                      CapRights requested_rights = CapRights::ALL, std::uint64_t badge = 0) const {
        if (parent_send_ep_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
        return detail::invoke_derive_out(cptr_,
                                         static_cast<std::uint64_t>(RecvEndpointOp::DeriveSendEndpoint),
                                         dest_cptr,
                                         requested_rights.raw(),
                                         badge,
                                         0,
                                         0,
                                         parent_send_ep_cptr,
                                         IpcSendCapMode::COPY_REVOKE);
    }

    std::int64_t bind_notification(std::uint64_t notif_cptr, std::uint64_t mask_lo = 0, std::uint64_t mask_hi = 0) const {
        if (notif_cptr == CPTR_NULL || notif_cptr == INVALID_CAP_ID) {
            return unbind_notification();
        }
        return detail::invoke_send_cap(cptr_,
                                       static_cast<std::uint64_t>(RecvEndpointOp::BindNotification),
                                       notif_cptr,
                                       mask_lo,
                                       mask_hi);
    }

    std::int64_t unbind_notification() const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(RecvEndpointOp::UnbindNotification));
    }
};
static_assert(sizeof(RecvEndpointHandle) == sizeof(CapHandle), "Derived handle must not add members");

} // namespace oz
