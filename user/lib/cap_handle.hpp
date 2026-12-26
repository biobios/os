#pragma once

#include <oz/SyscallNumbers.hpp>
#include <oz/ErrorCodes.hpp>
#include <oz/CapabilityTypes.hpp>
#include <oz/Cptr.hpp>
#include <oz/IPCProtocol.hpp>
#include <oz/SchedTypes.hpp>
#include <oz/Result.hpp>
#include "syscall.hpp"
#include "cap_handle_base.hpp"
#include "sub_cspace.hpp"
#include "cspace_allocator.hpp"
#include <cstdint>
#include <cstddef>
#include <utility>

namespace oz {

// ============================================================================
// EndpointHandle
// ============================================================================

class EndpointHandle : public CapHandleMixin<EndpointHandle> {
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
                         IpcSendCapMode cap_mode = IpcSendCapMode::NONE) const {
        if (!is_valid()) return SysInvokeResult{static_cast<std::int64_t>(SYS_ERR_INVALID_CPTR)};
        if (cap_mode == IpcSendCapMode::NONE && send_cptr != CPTR_NULL) {
            cap_mode = IpcSendCapMode::COPY;
        }
        std::uint64_t s_cptr = (cap_mode != IpcSendCapMode::NONE && send_cptr != CPTR_NULL) ? to_root_cptr(send_cptr) : send_cptr;
        std::uint64_t r_cptr = (recv_cptr != CPTR_NULL) ? to_root_cptr(recv_cptr) : CPTR_NULL;
        std::uint64_t ctrl_rax = pack_ipc_ctrl(Syscall::Call, false, cap_mode);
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
                          std::uint64_t send_cptr = CPTR_NULL, IpcSendCapMode cap_mode = IpcSendCapMode::NONE) const {
        if (cap_mode == IpcSendCapMode::NONE && send_cptr != CPTR_NULL) {
            cap_mode = IpcSendCapMode::COPY;
        }
        std::uint64_t s_cptr = (cap_mode != IpcSendCapMode::NONE && send_cptr != CPTR_NULL) ? to_root_cptr(send_cptr) : send_cptr;
        std::uint64_t ctrl_rax = pack_ipc_ctrl(Syscall::Reply, false, cap_mode);
        return sys_invoke_ipc(ctrl_rax, 0, d0, d1, d2, d3, d4, s_cptr, 0);
    }

    bool call_msg(const IPCMessage* send_msg, IPCMessage* recv_msg, std::uint32_t recv_slot = 0) const {
        if (!is_valid()) return false;
        std::uint32_t effective_slot = (recv_slot == IPC_RECV_SLOT_NONE) ? 0 : recv_slot;
        bool has_send_cap = (send_msg && send_msg->has_cap);
        IpcSendCapMode cap_mode = has_send_cap ? IpcSendCapMode::COPY : IpcSendCapMode::NONE;
        std::uint64_t send_cptr = (has_send_cap && send_msg->transferred_cap != 0)
            ? encode_cptr(send_msg->transferred_cap, 12)
            : CPTR_NULL;
        std::uint64_t recv_cptr = (effective_slot != 0)
            ? encode_cptr(effective_slot, 12)
            : CPTR_NULL;
        SysInvokeResult res = sys_invoke_ipc(
            pack_ipc_ctrl(Syscall::Call, false, cap_mode),
            cptr_,
            send_msg ? send_msg->data[0] : 0,
            send_msg ? send_msg->data[1] : 0,
            send_msg ? send_msg->data[2] : 0,
            send_msg ? send_msg->data[3] : 0,
            send_msg ? send_msg->data[4] : 0,
            send_cptr, recv_cptr);
        if (res.code == 0) {
            if (recv_msg) {
                recv_msg->data[0] = res.rsi;
                recv_msg->data[1] = res.rdx;
                recv_msg->data[2] = res.r10;
                recv_msg->data[3] = res.r8;
                recv_msg->data[4] = res.r9;
                recv_msg->badge = res.badge;
                recv_msg->has_cap = res.has_cap;
                recv_msg->transferred_cap = res.has_cap ? effective_slot : 0;
            }
            return true;
        }
        return false;
    }

    int reply_recv_msg(const IPCMessage* reply_msg, IPCMessage* recv_msg, std::uint32_t flags = 0, std::uint32_t recv_slot = 0) const {
        std::uint32_t effective_slot = (recv_slot == IPC_RECV_SLOT_NONE) ? 0 : recv_slot;
        bool has_reply_cap = (reply_msg && reply_msg->has_cap);
        bool copy_delete = (flags & IPC_FLAG_CAP_COPY_DELETE) != 0;
        IpcSendCapMode cap_mode = has_reply_cap
            ? (copy_delete ? IpcSendCapMode::COPY_DELETE : IpcSendCapMode::COPY)
            : IpcSendCapMode::NONE;
        std::uint64_t send_cptr = (has_reply_cap && reply_msg->transferred_cap != 0)
            ? encode_cptr(reply_msg->transferred_cap, 12)
            : CPTR_NULL;
        Syscall sys_num = (reply_msg != nullptr && recv_msg != nullptr)
            ? Syscall::ReplyRecv
            : (reply_msg != nullptr ? Syscall::Reply : Syscall::Recv);
        if (sys_num != Syscall::Reply && !is_valid()) return SYS_ERR_INVALID_CPTR;
        std::uint64_t target_ep = (sys_num == Syscall::Reply) ? CPTR_NULL : cptr_;
        std::uint64_t recv_cptr = (recv_msg != nullptr && effective_slot != 0)
            ? encode_cptr(effective_slot, 12)
            : CPTR_NULL;
        bool nonblock = (flags & IPC_FLAG_NONBLOCK) != 0;
        SysInvokeResult res = sys_invoke_ipc(
            pack_ipc_ctrl(sys_num, nonblock, cap_mode),
            target_ep,
            reply_msg ? reply_msg->data[0] : 0,
            reply_msg ? reply_msg->data[1] : 0,
            reply_msg ? reply_msg->data[2] : 0,
            reply_msg ? reply_msg->data[3] : 0,
            reply_msg ? reply_msg->data[4] : 0,
            send_cptr, recv_cptr);
        if (res.code == 0) {
            if (recv_msg) {
                recv_msg->data[0] = res.rsi;
                recv_msg->data[1] = res.rdx;
                recv_msg->data[2] = res.r10;
                recv_msg->data[3] = res.r8;
                recv_msg->data[4] = res.r9;
                recv_msg->badge = res.badge;
                recv_msg->has_cap = res.has_cap;
                recv_msg->transferred_cap = res.has_cap ? effective_slot : 0;
            }
            return 0;
        }
        return static_cast<int>(res.code);
    }
};
static_assert(sizeof(EndpointHandle) == sizeof(CapHandle), "Derived handle must not add members");

// ============================================================================
// RamHandle
// ============================================================================

class RamHandle : public CapHandleMixin<RamHandle> {
public:
    using CapHandleMixin<RamHandle>::CapHandleMixin;
    static RamHandle root_ram() { return RamHandle(encode_cptr(CAP_RAM, 12), false); }

    std::int64_t retype(CapType type, std::uint64_t arg, std::uint64_t target_slot_cptr) const {
        std::uint64_t dest = (target_slot_cptr != CPTR_NULL) ? to_root_cptr(target_slot_cptr) : CPTR_NULL;
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                                  cptr_,
                                  static_cast<std::uint64_t>(RamOp::Retype),
                                  static_cast<std::uint64_t>(type),
                                  arg,
                                  0, 0, 0,
                                  dest);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    Result<CapHandle> retype(CapType type, std::uint64_t arg) {
        if (!is_valid()) return OzError::InvalidCptr;
        std::uint32_t slot = g_slot_allocator.allocate_one();
        if (slot == CSpaceSlotAllocator::INVALID_SLOT) {
            return OzError::OutOfSlots;
        }
        std::uint64_t target_cptr = encode_cptr(slot, 12);
        std::int64_t res = retype(type, arg, target_cptr);
        if (res != 0) {
            g_slot_allocator.free(slot);
            return to_oz_error(res);
        }
        return CapHandle::own_root_slot(slot);
    }

    std::int64_t slice(std::uint64_t page_count, std::uint64_t target_slot_cptr) const {
        std::uint64_t dest = (target_slot_cptr != CPTR_NULL) ? to_root_cptr(target_slot_cptr) : CPTR_NULL;
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                                  cptr_,
                                  static_cast<std::uint64_t>(RamOp::Slice),
                                  page_count,
                                  0, 0, 0, 0,
                                  dest);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    Result<RamHandle> slice(std::uint64_t page_count) {
        if (!is_valid()) return OzError::InvalidCptr;
        std::uint32_t slot = g_slot_allocator.allocate_one();
        if (slot == CSpaceSlotAllocator::INVALID_SLOT) {
            return OzError::OutOfSlots;
        }
        std::uint64_t target_cptr = encode_cptr(slot, 12);
        std::int64_t res = slice(page_count, target_cptr);
        if (res != 0) {
            g_slot_allocator.free(slot);
            return to_oz_error(res);
        }
        return RamHandle::own_root_slot(slot);
    }

    std::int64_t reset_ram() const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(RamOp::Reset));
    }

    Result<CapHandle> retype_cnode(std::uint8_t size_bits) {
        return retype(CapType::CNode, size_bits);
    }
};
static_assert(sizeof(RamHandle) == sizeof(CapHandle), "Derived handle must not add members");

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
public:
    using CapHandleMixin<RecvNotificationHandle>::CapHandleMixin;
    static RecvNotificationHandle create(std::uint32_t ram_cap = CAP_RAM) {
        std::uint32_t slot = sys_notification_create(ram_cap);
        if (slot == INVALID_CAP_ID) return RecvNotificationHandle{};
        return RecvNotificationHandle(encode_cptr(slot, 12), true);
    }

    Result<NotifMask> wait_128() const {
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call), cptr_, static_cast<std::uint64_t>(RecvNotificationOp::Wait));
        if (res.code == 0 && res.rsi == 0) {
            return NotifMask{res.rdx, res.r10};
        }
        return to_oz_error(res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi));
    }

    Result<NotifMask> poll_128() const {
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call), cptr_, static_cast<std::uint64_t>(RecvNotificationOp::Poll));
        if (res.code == 0 && res.rsi == 0) {
            return NotifMask{res.rdx, res.r10};
        }
        return to_oz_error(res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi));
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
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call), cptr_, static_cast<std::uint64_t>(RecvNotificationOp::Wait));
        if (res.code == 0 && res.rsi == 0) {
            if (out_lo) *out_lo = res.rdx;
            if (out_hi) *out_hi = res.r10;
            return 0;
        }
        if (out_lo) *out_lo = 0;
        if (out_hi) *out_hi = 0;
        return (res.code < 0) ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    std::int64_t poll(std::uint64_t* out_lo, std::uint64_t* out_hi = nullptr) const {
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call), cptr_, static_cast<std::uint64_t>(RecvNotificationOp::Poll));
        if (res.code == 0 && res.rsi == 0) {
            if (out_lo) *out_lo = res.rdx;
            if (out_hi) *out_hi = res.r10;
            return 0;
        }
        if (out_lo) *out_lo = 0;
        if (out_hi) *out_hi = 0;
        return (res.code < 0) ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    std::int64_t create_send_notification(std::uint64_t dest_cptr,
                                          CapRights requested_rights = CapRights::for_send_notification(SlotRights::ALL, CommRights::ALL),
                                          std::uint64_t mask_lo = 0, std::uint64_t mask_hi = 0) const {
        std::uint64_t dest = (dest_cptr != CPTR_NULL) ? to_root_cptr(dest_cptr) : CPTR_NULL;
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                                  cptr_,
                                  static_cast<std::uint64_t>(RecvNotificationOp::CreateSendNotification),
                                  requested_rights.raw(),
                                  mask_lo,
                                  mask_hi,
                                  0, 0,
                                  dest);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    std::int64_t derive_send_notification(std::uint64_t parent_send_cptr, std::uint64_t dest_cptr,
                                          CapRights requested_rights = CapRights::for_send_notification(SlotRights::ALL, CommRights::ALL),
                                          std::uint64_t mask_lo = 0, std::uint64_t mask_hi = 0) const {
        if (parent_send_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
        std::uint64_t dest = (dest_cptr != CPTR_NULL) ? to_root_cptr(dest_cptr) : CPTR_NULL;
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, IpcSendCapMode::COPY_REVOKE),
                                  cptr_,
                                  static_cast<std::uint64_t>(RecvNotificationOp::DeriveSendNotification),
                                  requested_rights.raw(),
                                  mask_lo,
                                  mask_hi,
                                  0,
                                  to_root_cptr(parent_send_cptr),
                                  dest);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    std::int64_t bind_parent(std::uint64_t parent_send_cptr, std::uint64_t mask_lo, std::uint64_t mask_hi = 0) const {
        if (parent_send_cptr == CPTR_NULL || parent_send_cptr == INVALID_CAP_ID) {
            return SYS_ERR_INVALID_CPTR;
        }
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, IpcSendCapMode::COPY),
                                  cptr_,
                                  static_cast<std::uint64_t>(RecvNotificationOp::BindParent),
                                  mask_lo,
                                  mask_hi, 0, 0,
                                  to_root_cptr(parent_send_cptr),
                                  0);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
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
        std::uint64_t dest = (dest_cptr != CPTR_NULL) ? to_root_cptr(dest_cptr) : CPTR_NULL;
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                                  cptr_,
                                  static_cast<std::uint64_t>(RecvEndpointOp::CreateSendEndpoint),
                                  requested_rights.raw(),
                                  badge,
                                  mode,
                                  0, 0,
                                  dest);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    std::int64_t derive_send_endpoint(std::uint64_t parent_send_ep_cptr, std::uint64_t dest_cptr,
                                      CapRights requested_rights = CapRights::ALL, std::uint64_t badge = 0) const {
        if (parent_send_ep_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
        std::uint64_t dest = (dest_cptr != CPTR_NULL) ? to_root_cptr(dest_cptr) : CPTR_NULL;
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, IpcSendCapMode::COPY_REVOKE),
                                  cptr_,
                                  static_cast<std::uint64_t>(RecvEndpointOp::DeriveSendEndpoint),
                                  requested_rights.raw(),
                                  badge,
                                  0, 0,
                                  to_root_cptr(parent_send_ep_cptr),
                                  dest);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    std::int64_t bind_notification(std::uint64_t notif_cptr, std::uint64_t mask_lo = 0, std::uint64_t mask_hi = 0) const {
        if (notif_cptr == CPTR_NULL || notif_cptr == INVALID_CAP_ID) {
            return unbind_notification();
        }
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, IpcSendCapMode::COPY),
                                  cptr_,
                                  static_cast<std::uint64_t>(RecvEndpointOp::BindNotification),
                                  mask_lo,
                                  mask_hi, 0, 0,
                                  to_root_cptr(notif_cptr),
                                  0);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    std::int64_t unbind_notification() const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(RecvEndpointOp::UnbindNotification));
    }
};
static_assert(sizeof(RecvEndpointHandle) == sizeof(CapHandle), "Derived handle must not add members");

// ============================================================================
// FrameHandle
// ============================================================================

class FrameHandle : public CapHandleMixin<FrameHandle> {
public:
    using CapHandleMixin<FrameHandle>::CapHandleMixin;

    std::int64_t derive_subframe(std::uint64_t offset_pages, std::uint64_t count_pages,
                                 std::uint32_t req_rights, std::uint64_t dest_cptr) const {
        std::uint64_t dest = (dest_cptr != CPTR_NULL) ? to_root_cptr(dest_cptr) : CPTR_NULL;
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                                  cptr_,
                                  static_cast<std::uint64_t>(FrameOp::DeriveSubFrame),
                                  offset_pages,
                                  count_pages,
                                  req_rights,
                                  0, 0,
                                  dest);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }
};
static_assert(sizeof(FrameHandle) == sizeof(CapHandle), "Derived handle must not add members");

// ============================================================================
// PageTableHandle / PageTable
// ============================================================================

class PageTableHandle : public CapHandleMixin<PageTableHandle> {
public:
    using CapHandleMixin<PageTableHandle>::CapHandleMixin;
    static PageTableHandle self_vspace() { return PageTableHandle(encode_cptr(CAP_SELF_VSPACE, 12), false); }

    std::int64_t map_frame(std::uint64_t index, std::uint64_t frame_cptr, std::uint64_t flags, std::uint64_t page_offset = 0) const {
        if (frame_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, IpcSendCapMode::COPY),
                                  cptr_,
                                  static_cast<std::uint64_t>(PTOp::MapFrame),
                                  index,
                                  page_offset,
                                  flags,
                                  0,
                                  to_root_cptr(frame_cptr),
                                  0);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    std::int64_t map_child(std::uint64_t index, std::uint64_t child_pt_cptr) const {
        if (child_pt_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, IpcSendCapMode::COPY),
                                  cptr_,
                                  static_cast<std::uint64_t>(PTOp::MapTable),
                                  index,
                                  0, 0, 0,
                                  to_root_cptr(child_pt_cptr),
                                  0);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    Result<void> map_frame(std::uint16_t index, const FrameHandle& frame, std::uint64_t flags, std::uint64_t page_offset = 0) {
        if (!is_valid() || !frame.is_valid()) return OzError::InvalidCptr;
        std::int64_t res = map_frame(static_cast<std::uint64_t>(index), frame.cptr(), flags, page_offset);
        return res == 0 ? Result<void>() : to_oz_error(res);
    }

    Result<void> map_child(std::uint16_t index, const PageTableHandle& child) {
        if (!is_valid() || !child.is_valid()) return OzError::InvalidCptr;
        std::int64_t res = map_child(static_cast<std::uint64_t>(index), child.cptr());
        return res == 0 ? Result<void>() : to_oz_error(res);
    }

    std::int64_t unmap(std::uint64_t index) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(PTOp::Unmap), index);
    }
};
static_assert(sizeof(PageTableHandle) == sizeof(CapHandle), "Derived handle must not add members");

using PageTable = PageTableHandle;

// ============================================================================
// IOPageTableHandle / IOPageTable
// ============================================================================

class IOPageTableHandle : public CapHandleMixin<IOPageTableHandle> {
public:
    using CapHandleMixin<IOPageTableHandle>::CapHandleMixin;

    std::int64_t map_frame(std::uint64_t index, std::uint64_t frame_cptr, std::uint64_t io_flags, std::uint64_t page_offset = 0) const {
        if (frame_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, IpcSendCapMode::COPY),
                                  cptr_,
                                  static_cast<std::uint64_t>(IOPTOp::MapFrame),
                                  index,
                                  page_offset,
                                  io_flags,
                                  0,
                                  to_root_cptr(frame_cptr),
                                  0);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    std::int64_t map_child(std::uint64_t index, std::uint64_t child_iopt_cptr) const {
        if (child_iopt_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, IpcSendCapMode::COPY),
                                  cptr_,
                                  static_cast<std::uint64_t>(IOPTOp::MapTable),
                                  index,
                                  0, 0, 0,
                                  to_root_cptr(child_iopt_cptr),
                                  0);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    std::int64_t unmap(std::uint64_t index) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(IOPTOp::Unmap), index);
    }
};
static_assert(sizeof(IOPageTableHandle) == sizeof(CapHandle), "Derived handle must not add members");

using IOPageTable = IOPageTableHandle;

// ============================================================================
// VSpaceHandle
// ============================================================================

class VSpaceHandle : public CapHandleMixin<VSpaceHandle, PageTableHandle> {
public:
    using CapHandleMixin<VSpaceHandle, PageTableHandle>::CapHandleMixin;
    explicit VSpaceHandle(PageTableHandle&& h) noexcept : CapHandleMixin(static_cast<CapHandle&&>(h)) {}
    static VSpaceHandle self_vspace() noexcept { return VSpaceHandle(encode_cptr(CAP_SELF_VSPACE, 12), false); }
};
static_assert(sizeof(VSpaceHandle) == sizeof(CapHandle), "Derived handle must not add members");

// ============================================================================
// TCBHandle / TCB
// ============================================================================

class TCBHandle : public CapHandleMixin<TCBHandle> {
public:
    using CapHandleMixin<TCBHandle>::CapHandleMixin;
    static TCBHandle create(std::uint32_t ram_cap = CAP_RAM) {
        std::uint32_t slot = sys_tcb_create(ram_cap);
        if (slot == INVALID_CAP_ID) return TCBHandle{};
        return TCBHandle(encode_cptr(slot, 12), true);
    }

    std::int64_t set_cspace(std::uint64_t cspace_cptr, std::uint32_t rights_mask = 0) const {
        std::uint64_t cs = (cspace_cptr == 0 || cspace_cptr == CAP_SELF_CSPACE || cspace_cptr == CPTR_ROOT)
                             ? to_root_cptr(CAP_SELF_CSPACE)
                             : to_root_cptr(cspace_cptr);
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, IpcSendCapMode::COPY),
                                  cptr_,
                                  static_cast<std::uint64_t>(TCBOp::SetCSpace),
                                  static_cast<std::uint64_t>(rights_mask), 0, 0, 0,
                                  cs,
                                  0);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    std::int64_t set_vspace(std::uint64_t vspace_cptr) const {
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, IpcSendCapMode::COPY),
                                  cptr_,
                                  static_cast<std::uint64_t>(TCBOp::SetVSpace),
                                  0, 0, 0, 0,
                                  to_root_cptr(vspace_cptr),
                                  0);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    std::int64_t set_context(std::uint64_t rip, std::uint64_t user_rsp) const {
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                                  cptr_,
                                  static_cast<std::uint64_t>(TCBOp::SetContext),
                                  rip,
                                  user_rsp);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    std::int64_t configure(std::uint64_t cspace_cptr, std::uint64_t vspace_cptr, std::uint64_t rip, std::uint64_t user_rsp) const {
        std::int64_t err = set_cspace(cspace_cptr);
        if (err != 0) return err;
        err = set_vspace(vspace_cptr);
        if (err != 0) return err;
        return set_context(rip, user_rsp);
    }

    std::int64_t set_fault_ep(std::uint64_t ep_cptr, std::uint32_t exception_mask = 0) const {
        bool bind = (ep_cptr != 0 && ep_cptr != INVALID_CAP_ID);
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, bind ? IpcSendCapMode::COPY : IpcSendCapMode::NONE),
                                  cptr_,
                                  static_cast<std::uint64_t>(TCBOp::SetFaultEp),
                                  static_cast<std::uint64_t>(exception_mask),
                                  0, 0, 0,
                                  bind ? to_root_cptr(ep_cptr) : 0,
                                  0);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    Result<void> set_fault_handler(const EndpointHandle& fault_ep, std::uint32_t exception_mask = 0) {
        if (!is_valid() || !fault_ep.is_valid()) return OzError::InvalidCptr;
        std::int64_t res = set_fault_ep(fault_ep.cptr(), exception_mask);
        return res == 0 ? Result<void>() : to_oz_error(res);
    }

    std::int64_t set_fault_notification(std::uint64_t notif_cptr, std::uint64_t mask_lo, std::uint64_t mask_hi = 0) const {
        bool bind = (notif_cptr != 0 && notif_cptr != INVALID_CAP_ID);
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, bind ? IpcSendCapMode::COPY : IpcSendCapMode::NONE),
                                  cptr_,
                                  static_cast<std::uint64_t>(TCBOp::SetFaultNotif),
                                  mask_lo,
                                  mask_hi, 0, 0,
                                  bind ? to_root_cptr(notif_cptr) : 0,
                                  0);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    std::int64_t resume_fault() const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(TCBOp::ResumeFault));
    }

    std::int64_t get_fault_info(TcbFaultInfo* out_info) const {
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                                  cptr_,
                                  static_cast<std::uint64_t>(TCBOp::GetFaultInfo));
        if (res.code < 0) return res.code;
        if (static_cast<std::int64_t>(res.rsi) != 0) return static_cast<std::int64_t>(res.rsi);
        if (out_info) {
            out_info->vector     = res.rdx;
            out_info->error_code = res.r10;
            out_info->fault_addr = res.r8;
            out_info->rip        = res.r9;
            out_info->rsp        = res.r12;
        }
        return 0;
    }

    std::int64_t bind_sched_node(std::uint64_t sched_cptr) const {
        bool bind = (sched_cptr != 0 && sched_cptr != INVALID_CAP_ID);
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, bind ? IpcSendCapMode::COPY : IpcSendCapMode::NONE),
                                  cptr_,
                                  static_cast<std::uint64_t>(TCBOp::BindSchedNode),
                                  0, 0, 0, 0,
                                  bind ? to_root_cptr(sched_cptr) : 0,
                                  0);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    std::int64_t cancel_ipc() const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(TCBOp::CancelIPC));
    }

    std::int64_t get_cpu_time(std::uint64_t* out_cycles) const {
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                                  cptr_,
                                  static_cast<std::uint64_t>(TCBOp::GetCPUTime));
        if (res.code < 0) return res.code;
        if (static_cast<std::int64_t>(res.rsi) != 0) return static_cast<std::int64_t>(res.rsi);
        if (out_cycles) *out_cycles = res.rdx;
        return 0;
    }

    std::int64_t get_id(std::uint64_t* out_id) const {
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                                  cptr_,
                                  static_cast<std::uint64_t>(TCBOp::GetId));
        if (res.code < 0) return res.code;
        if (static_cast<std::int64_t>(res.rsi) != 0) return static_cast<std::int64_t>(res.rsi);
        if (out_id) *out_id = res.rdx;
        return 0;
    }
};
static_assert(sizeof(TCBHandle) == sizeof(CapHandle), "Derived handle must not add members");

using TCB = TCBHandle;

// ============================================================================
// SchedNodeHandle / SchedNode
// ============================================================================

class SchedNodeHandle : public CapHandleMixin<SchedNodeHandle> {
public:
    using CapHandleMixin<SchedNodeHandle>::CapHandleMixin;
    static SchedNodeHandle create(std::uint32_t ram_cap = CAP_RAM) {
        std::uint32_t slot = sys_sched_node_create(ram_cap);
        if (slot == INVALID_CAP_ID) return SchedNodeHandle{};
        return SchedNodeHandle(encode_cptr(slot, 12), true);
    }

    std::int64_t switch_to(std::uint64_t callee_cptr, std::uint64_t time_limit_us = 0) const {
        if (callee_cptr == CPTR_NULL || callee_cptr == INVALID_CAP_ID) {
            return SYS_ERR_INVALID_CPTR;
        }
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, IpcSendCapMode::COPY),
                                  cptr_,
                                  static_cast<std::uint64_t>(SchedNodeOp::Switch),
                                  time_limit_us,
                                  0, 0, 0,
                                  to_root_cptr(callee_cptr),
                                  0);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    std::int64_t bind_notification(std::uint64_t notif_cptr, std::uint64_t mask_lo, std::uint64_t mask_hi = 0) const {
        bool bind = (notif_cptr != 0 && notif_cptr != INVALID_CAP_ID);
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, bind ? IpcSendCapMode::COPY : IpcSendCapMode::NONE),
                                  cptr_,
                                  static_cast<std::uint64_t>(SchedNodeOp::BindNotif),
                                  mask_lo,
                                  mask_hi, 0, 0,
                                  bind ? to_root_cptr(notif_cptr) : 0,
                                  0);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    std::int64_t get_state(SchedNodeStateInfo* out_info) const {
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                                  cptr_,
                                  static_cast<std::uint64_t>(SchedNodeOp::GetState),
                                  0);
        if (res.code < 0) return res.code;
        if (static_cast<std::int64_t>(res.rsi) != 0) return static_cast<std::int64_t>(res.rsi);
        if (out_info) {
            out_info->state          = unpack_sched_node_state(res.rdx);
            out_info->dispatch_state = unpack_sched_node_dispatch_state(res.rdx);
            out_info->is_infinite    = unpack_sched_node_is_infinite(res.rdx);
            out_info->has_callee     = unpack_sched_node_has_callee(res.rdx);
            out_info->has_tcb        = unpack_sched_node_has_tcb(res.rdx);
            out_info->remaining_us   = res.r10;
        }
        return 0;
    }
};
static_assert(sizeof(SchedNodeHandle) == sizeof(CapHandle), "Derived handle must not add members");

using SchedNode = SchedNodeHandle;

// ============================================================================
// CNodeHandle / CNode
// ============================================================================

class CNodeHandle : public CapHandleMixin<CNodeHandle> {
public:
    using CapHandleMixin<CNodeHandle>::CapHandleMixin;
    static CNodeHandle root() { return CNodeHandle(CPTR_ROOT, false); }

    static CNodeHandle create(std::uint8_t size_bits, std::uint32_t ram_cap = CAP_RAM) {
        std::uint32_t slot = sys_cnode_create(ram_cap, size_bits);
        if (slot == INVALID_CAP_ID) return CNodeHandle{};
        return CNodeHandle(encode_cptr(slot, 12), true);
    }

    std::int64_t copy(std::uint64_t dest_cptr, std::uint64_t src_cptr, std::uint32_t rights) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(CNodeOp::Copy), dest_cptr, src_cptr, rights);
    }

    std::int64_t mint(std::uint64_t dest_cptr, std::uint64_t src_cptr, std::uint32_t rights, std::uint64_t badge = 0) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(CNodeOp::Mint), dest_cptr, src_cptr, rights, badge);
    }

    std::int64_t delete_slot(std::uint64_t target_cptr) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(CNodeOp::Delete), target_cptr);
    }

    std::int64_t revoke(std::uint64_t target_cptr) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(CNodeOp::Revoke), target_cptr);
    }

    std::int64_t set_guard(std::uint64_t target_cptr, std::uint64_t guard_val, std::uint64_t guard_size) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(CNodeOp::SetGuard), target_cptr, guard_val, guard_size);
    }

    std::int64_t derive_slot(std::uint64_t src_cptr, std::uint64_t dest_cptr, std::uint32_t rights) const {
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                                  cptr_,
                                  static_cast<std::uint64_t>(CNodeOp::Derive),
                                  src_cptr,
                                  rights,
                                  0, 0, 0,
                                  (dest_cptr != CPTR_NULL) ? to_root_cptr(dest_cptr) : CPTR_NULL);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    std::int64_t identify(std::uint64_t target_cptr, CapInfo* info) const {
        return sys_cnode_identify_cptr(cptr_, target_cptr, info);
    }

    std::int64_t write(const char* buf, std::size_t len) const {
        return sys_cnode_write_cptr(cptr_, buf, len);
    }

    std::int64_t write(const char* str) const {
        if (!str) return 0;
        std::size_t len = 0;
        while (str[len] != '\0') ++len;
        return write(str, len);
    }
};
static_assert(sizeof(CNodeHandle) == sizeof(CapHandle), "Derived handle must not add members");

using CNode = CNodeHandle;

// ============================================================================
// IRQHandler
// ============================================================================

class IRQHandler : public CapHandleMixin<IRQHandler> {
public:
    using CapHandleMixin<IRQHandler>::CapHandleMixin;

    std::int64_t set_notification(std::uint64_t notif_cptr, std::uint64_t mask_lo, std::uint64_t mask_hi = 0) const {
        bool bind = (notif_cptr != 0 && notif_cptr != INVALID_CAP_ID);
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, bind ? IpcSendCapMode::COPY : IpcSendCapMode::NONE),
                                  cptr_,
                                  static_cast<std::uint64_t>(IRQOp::SetNotification),
                                  mask_lo,
                                  mask_hi, 0, 0,
                                  bind ? to_root_cptr(notif_cptr) : 0,
                                  0);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    std::int64_t set_budget_notif(std::uint64_t notif_cptr, std::uint64_t mask_lo, std::uint64_t mask_hi = 0) const {
        bool bind = (notif_cptr != 0 && notif_cptr != INVALID_CAP_ID);
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, bind ? IpcSendCapMode::COPY : IpcSendCapMode::NONE),
                                  cptr_,
                                  static_cast<std::uint64_t>(IRQOp::SetBudgetNotif),
                                  mask_lo,
                                  mask_hi, 0, 0,
                                  bind ? to_root_cptr(notif_cptr) : 0,
                                  0);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    std::int64_t bind_sched_node(std::uint64_t sched_cptr) const {
        bool bind = (sched_cptr != 0 && sched_cptr != INVALID_CAP_ID);
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, bind ? IpcSendCapMode::COPY : IpcSendCapMode::NONE),
                                  cptr_,
                                  static_cast<std::uint64_t>(IRQOp::BindSchedNode),
                                  0, 0, 0, 0,
                                  bind ? to_root_cptr(sched_cptr) : 0,
                                  0);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    std::int64_t configure_budget(std::uint64_t budget_us, std::uint64_t per_irq_limit_us = 0) const {
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                                  cptr_,
                                  static_cast<std::uint64_t>(IRQOp::ConfigureBudget),
                                  budget_us,
                                  per_irq_limit_us,
                                  0, 0, 0,
                                  0);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    std::int64_t ack() const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(IRQOp::Ack));
    }

    std::int64_t trigger() const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(IRQOp::Trigger));
    }
};
static_assert(sizeof(IRQHandler) == sizeof(CapHandle), "Derived handle must not add members");

// ============================================================================
// IOPortHandle
// ============================================================================

class IOPortHandle : public CapHandleMixin<IOPortHandle> {
public:
    using CapHandleMixin<IOPortHandle>::CapHandleMixin;

    std::int64_t create(std::uint16_t base_port, std::uint32_t port_count, std::uint64_t dest_cptr) const {
        std::uint64_t dest = (dest_cptr != CPTR_NULL) ? to_root_cptr(dest_cptr) : CPTR_NULL;
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                                  cptr_,
                                  static_cast<std::uint64_t>(IOPortOp::Create),
                                  base_port,
                                  port_count,
                                  0, 0, 0,
                                  dest);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    std::int64_t out(std::uint16_t port, std::uint32_t width, std::uint64_t value) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(IOPortOp::Out), port, width, value);
    }
};
static_assert(sizeof(IOPortHandle) == sizeof(CapHandle), "Derived handle must not add members");

// ============================================================================
// DeviceControlHandle / IommuGroupHandle / DeviceHandle
// ============================================================================

class DeviceControlHandle : public CapHandleMixin<DeviceControlHandle> {
public:
    using CapHandleMixin<DeviceControlHandle>::CapHandleMixin;

    std::int64_t create_group(std::uint32_t group_id, std::uint64_t dest_cptr) const {
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                                  cptr_,
                                  static_cast<std::uint64_t>(DeviceControlOp::CreateGroup),
                                  group_id,
                                  0, 0, 0, 0,
                                  to_root_cptr(dest_cptr));
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }
};
static_assert(sizeof(DeviceControlHandle) == sizeof(CapHandle));

class IommuGroupHandle : public CapHandleMixin<IommuGroupHandle> {
public:
    using CapHandleMixin<IommuGroupHandle>::CapHandleMixin;

    std::int64_t bind_ioas(std::uint64_t root_iopt_cptr) const {
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, IpcSendCapMode::COPY),
                                  cptr_,
                                  static_cast<std::uint64_t>(IommuGroupOp::BindIOAS),
                                  0, 0, 0, 0,
                                  to_root_cptr(root_iopt_cptr),
                                  0);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    std::int64_t unbind_ioas() const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(IommuGroupOp::UnbindIOAS));
    }

    std::int64_t create_device(std::uint32_t segment_bdf, std::uint64_t dest_cptr) const {
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                                  cptr_,
                                  static_cast<std::uint64_t>(IommuGroupOp::CreateDevice),
                                  segment_bdf,
                                  0, 0, 0, 0,
                                  to_root_cptr(dest_cptr));
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    std::int64_t set_fault_notification(std::uint64_t notif_cptr, std::uint64_t mask_lo, std::uint64_t mask_hi = 0) const {
        bool bind = (notif_cptr != 0 && notif_cptr != INVALID_CAP_ID);
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, bind ? IpcSendCapMode::COPY : IpcSendCapMode::NONE),
                                  cptr_,
                                  static_cast<std::uint64_t>(IommuGroupOp::SetFaultNotification),
                                  mask_lo,
                                  mask_hi, 0, 0,
                                  bind ? to_root_cptr(notif_cptr) : 0,
                                  0);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }
};
static_assert(sizeof(IommuGroupHandle) == sizeof(CapHandle));

class DeviceHandle : public CapHandleMixin<DeviceHandle> {
public:
    using CapHandleMixin<DeviceHandle>::CapHandleMixin;

    std::int64_t set_bus_master(bool enable) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(DeviceOp::SetBusMaster), enable ? 1ULL : 0ULL);
    }

    std::int64_t derive_bar_frame(std::uint32_t bar_idx, std::uint64_t dest_cptr) const {
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call),
                                  cptr_,
                                  static_cast<std::uint64_t>(DeviceOp::DeriveBarFrame),
                                  bar_idx,
                                  0, 0, 0, 0,
                                  to_root_cptr(dest_cptr));
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }

    std::int64_t configure_msi(std::uint32_t msi_index, std::uint64_t irq_cptr) const {
        bool bind = (irq_cptr != 0 && irq_cptr != INVALID_CAP_ID);
        auto res = sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, bind ? IpcSendCapMode::COPY : IpcSendCapMode::NONE),
                                  cptr_,
                                  static_cast<std::uint64_t>(DeviceOp::ConfigureMsi),
                                  msi_index,
                                  0, 0, 0,
                                  bind ? to_root_cptr(irq_cptr) : 0,
                                  0);
        return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
    }
};
static_assert(sizeof(DeviceHandle) == sizeof(CapHandle));

} // namespace oz
