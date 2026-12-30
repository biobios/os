#include "syscall.hpp"
#include "detail/invoke_helpers.hpp"
#include "handle/ipc_handle.hpp"

namespace oz {

namespace {

inline bool is_valid_endpoint_pair(ChannelMode m0, ChannelMode m1) {
    auto is_valid_mode = [](ChannelMode m) {
        return m == ChannelMode::BLOCKING || m == ChannelMode::CALL_NONBLOCK;
    };
    if (!is_valid_mode(m0) || !is_valid_mode(m1)) return false;
    if (m0 == ChannelMode::CALL_NONBLOCK && m1 == ChannelMode::CALL_NONBLOCK) return false;
    return true;
}

} // namespace

int sys_recv_endpoint_create_sender(std::uint64_t recv_ep_cptr, std::uint64_t dest_cptr,
                                    CapRights requested_rights, std::uint64_t badge, std::uint64_t mode) {
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
    return static_cast<int>(RecvEndpointHandle::borrow(to_root_cptr(recv_ep_cptr))
                                .create_send_endpoint(dest_cptr, requested_rights, badge, mode));
}

int sys_recv_endpoint_derive_sender(std::uint64_t recv_ep_cptr, std::uint64_t parent_send_ep_cptr,
                                    std::uint64_t dest_cptr, CapRights requested_rights, std::uint64_t badge) {
    if (parent_send_ep_cptr == CPTR_NULL || dest_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
    return static_cast<int>(RecvEndpointHandle::borrow(to_root_cptr(recv_ep_cptr))
                                .derive_send_endpoint(parent_send_ep_cptr, dest_cptr, requested_rights, badge));
}

int sys_recv_endpoint_unbind_notification(std::uint64_t recv_ep_cptr) {
    return static_cast<int>(RecvEndpointHandle::borrow(to_root_cptr(recv_ep_cptr)).unbind_notification());
}

int sys_recv_endpoint_bind_notification(std::uint64_t recv_ep_cptr, std::uint64_t send_notif_cptr,
                                        std::uint64_t mask_lo, std::uint64_t mask_hi) {
    return static_cast<int>(RecvEndpointHandle::borrow(to_root_cptr(recv_ep_cptr))
                                .bind_notification(send_notif_cptr, mask_lo, mask_hi));
}

int sys_recv_notification_create_sender(std::uint64_t recv_notif_cptr, std::uint64_t dest_cptr,
                                        CapRights requested_rights, std::uint64_t mask_lo, std::uint64_t mask_hi) {
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
    return static_cast<int>(RecvNotificationHandle::borrow(to_root_cptr(recv_notif_cptr))
                                .create_send_notification(dest_cptr, requested_rights, mask_lo, mask_hi));
}

int sys_recv_notification_derive_sender(std::uint64_t recv_notif_cptr, std::uint64_t parent_send_cptr,
                                        std::uint64_t dest_cptr, CapRights requested_rights,
                                        std::uint64_t mask_lo, std::uint64_t mask_hi) {
    if (parent_send_cptr == CPTR_NULL || dest_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
    return static_cast<int>(RecvNotificationHandle::borrow(to_root_cptr(recv_notif_cptr))
                                .derive_send_notification(parent_send_cptr, dest_cptr, requested_rights, mask_lo, mask_hi));
}

extern "C" {

int sys_endpoint_create(std::uint32_t ram_cap,
                        std::uint32_t target_cs0, std::uint32_t slot0,
                        std::uint32_t target_cs1, std::uint32_t slot1,
                        ChannelMode mode0, ChannelMode mode1) {
    if (!is_valid_endpoint_pair(mode0, mode1)) return -1;
    (void)mode1;
    // slot0: sender, slot1: receiver
    int res = sys_ram_retype(ram_cap, CapType::RecvEndpoint, 0, target_cs1, slot1);
    if (res != 0) return res;

    std::uint64_t recv_cptr = detail::make_target_cptr(target_cs1, slot1, 12);
    std::uint64_t dest_cptr = detail::make_target_cptr(target_cs0, slot0, 12);

    return sys_recv_endpoint_create_sender(recv_cptr, dest_cptr, CapRights::ALL, 0, static_cast<std::uint64_t>(mode0));
}

bool sys_call(std::uint32_t cap_id, const IPCMessage* send_msg, IPCMessage* recv_msg, std::uint32_t recv_slot) {
    return sys_call_ext(cap_id, send_msg, recv_msg, 0, recv_slot) == 0;
}

bool sys_call_recv_cap(std::uint32_t cap_id, const IPCMessage* send_msg, IPCMessage* recv_msg, std::uint32_t* out_slot) {
    std::uint32_t slot = g_slot_allocator.allocate_one();
    if (slot == INVALID_CAP_ID) return false;

    int ret = sys_call_ext(cap_id, send_msg, recv_msg, 0, slot);
    if (ret == 0) {
        if (recv_msg && recv_msg->has_cap) {
            recv_msg->transferred_cap = slot;
            if (out_slot) *out_slot = slot;
        } else {
            g_slot_allocator.free(slot);
            if (recv_msg) recv_msg->transferred_cap = 0;
            if (out_slot) *out_slot = 0;
        }
        return true;
    }

    g_slot_allocator.free(slot);
    if (recv_msg) recv_msg->transferred_cap = 0;
    if (out_slot) *out_slot = 0;
    return false;
}

int sys_call_ext(std::uint32_t cap_id, const IPCMessage* send_msg, IPCMessage* recv_msg, std::uint32_t flags, std::uint32_t recv_slot) {
    return EndpointHandle::borrow(detail::root_slot_cptr(cap_id)).call_msg_ext(send_msg, recv_msg, flags, recv_slot);
}

int sys_reply_and_recv(std::uint32_t ep_cap, const IPCMessage* reply_msg, IPCMessage* recv_msg, std::uint32_t flags, std::uint32_t recv_slot) {
    return EndpointHandle::borrow(detail::root_slot_cptr(ep_cap)).reply_recv_msg(reply_msg, recv_msg, flags, recv_slot);
}

int sys_reply_recv(std::uint32_t ep_cap, const IPCMessage* reply_msg, IPCMessage* recv_msg, std::uint32_t recv_slot) {
    return sys_reply_and_recv(ep_cap, reply_msg, recv_msg, 0, recv_slot);
}

int sys_notification_signal(std::uint32_t send_notif_cap, std::uint64_t mask_lo, std::uint64_t mask_hi) {
    return static_cast<int>(SendNotificationHandle::borrow(detail::root_slot_cptr(send_notif_cap)).signal(mask_lo, mask_hi));
}

int sys_notification_wait(std::uint32_t recv_notif_cap, std::uint64_t* out_lo, std::uint64_t* out_hi) {
    return static_cast<int>(RecvNotificationHandle::borrow(detail::root_slot_cptr(recv_notif_cap)).wait(out_lo, out_hi));
}

int sys_endpoint_bind_notification(std::uint32_t ep_cap, std::uint32_t send_notif_cap, std::uint64_t mask_lo, std::uint64_t mask_hi) {
    return static_cast<int>(RecvEndpointHandle::borrow(detail::root_slot_cptr(ep_cap))
                                .bind_notification(detail::optional_slot_cptr(send_notif_cap), mask_lo, mask_hi));
}

int sys_notification_poll(std::uint32_t recv_notif_cap, std::uint64_t* out_lo, std::uint64_t* out_hi) {
    return static_cast<int>(RecvNotificationHandle::borrow(detail::root_slot_cptr(recv_notif_cap)).poll(out_lo, out_hi));
}

int sys_notification_bind_parent(std::uint32_t child_recv_notif_cap, std::uint32_t parent_send_notif_cap, std::uint64_t mask_lo, std::uint64_t mask_hi) {
    if (parent_send_notif_cap == 0 || parent_send_notif_cap == INVALID_CAP_ID) {
        return SYS_ERR_INVALID_CPTR;
    }
    return static_cast<int>(RecvNotificationHandle::borrow(detail::root_slot_cptr(child_recv_notif_cap))
                                .bind_parent(detail::root_slot_cptr(parent_send_notif_cap), mask_lo, mask_hi));
}

int sys_notification_unbind_parent(std::uint32_t child_recv_notif_cap) {
    return static_cast<int>(RecvNotificationHandle::borrow(detail::root_slot_cptr(child_recv_notif_cap)).unbind_parent());
}

int sys_notification_create_sender_in(std::uint32_t recv_notif_cap, std::uint32_t target_cspace, std::uint32_t target_slot,
                                      std::uint32_t requested_rights, std::uint64_t mask_lo, std::uint64_t mask_hi,
                                      std::uint8_t child_size_bits) {
    std::uint64_t dest_cptr = detail::make_target_cptr(target_cspace, target_slot, child_size_bits);
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
    return sys_recv_notification_create_sender(
        detail::root_slot_cptr(recv_notif_cap), dest_cptr, CapRights::from_raw(requested_rights), mask_lo, mask_hi);
}

} // extern "C"

} // namespace oz
