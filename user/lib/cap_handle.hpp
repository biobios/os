#pragma once

#include <oz/SyscallNumbers.hpp>
#include <oz/ErrorCodes.hpp>
#include <oz/CapabilityTypes.hpp>
#include <oz/Cptr.hpp>
#include <oz/IPCProtocol.hpp>
#include <oz/SchedTypes.hpp>
#include "cspace_allocator.hpp"
#include <cstdint>
#include <cstddef>

namespace oz {

// ============================================================================
// Base Capability Handle (RAII / Non-owning capability reference)
// ============================================================================

class CapHandle {
protected:
    std::uint64_t cptr_{0};
    bool owning_{false};

public:
    constexpr CapHandle() = default;
    constexpr explicit CapHandle(std::uint64_t cptr, bool owning = false)
        : cptr_(cptr), owning_(owning) {}

    virtual ~CapHandle() {
        reset();
    }

    CapHandle(const CapHandle&) = delete;
    CapHandle& operator=(const CapHandle&) = delete;

    CapHandle(CapHandle&& other) noexcept
        : cptr_(other.cptr_), owning_(other.owning_) {
        other.cptr_ = 0;
        other.owning_ = false;
    }

    CapHandle& operator=(CapHandle&& other) noexcept {
        if (this != &other) {
            reset();
            cptr_ = other.cptr_;
            owning_ = other.owning_;
            other.cptr_ = 0;
            other.owning_ = false;
        }
        return *this;
    }

    bool is_valid() const noexcept {
        return cptr_ != 0 && cptr_ != INVALID_CAP_ID;
    }

    explicit operator bool() const noexcept {
        return is_valid();
    }

    std::uint64_t cptr() const noexcept { return cptr_; }
    std::uint32_t cap() const noexcept { return static_cast<std::uint32_t>(cptr_); }

    std::uint64_t release() noexcept {
        owning_ = false;
        std::uint64_t res = cptr_;
        cptr_ = 0;
        return res;
    }

    void reset(std::uint64_t new_cptr = 0, bool owning = false) noexcept {
        if (this->cptr_ == new_cptr) {
            owning_ = owning;
            return;
        }
        if (owning_ && is_valid() && cptr_ != CPTR_ROOT) {
            if (cptr_ < CSpaceSlotAllocator::MAX_SLOTS) {
                sys_cap_delete(static_cast<std::uint32_t>(cptr_));
            } else {
                sys_invoke(CPTR_ROOT, static_cast<std::uint64_t>(CNodeOp::Delete), cptr_);
            }
        }
        cptr_ = new_cptr;
        owning_ = owning;
    }
};

// ============================================================================
// CNode: Capability Tree Node Handle
// ============================================================================

class CNodeHandle : public CapHandle {
public:
    constexpr CNodeHandle() = default;
    constexpr explicit CNodeHandle(std::uint64_t cptr, bool owning = false)
        : CapHandle(cptr, owning) {}

    static CNodeHandle from(std::uint64_t cptr) {
        return CNodeHandle(cptr, false);
    }

    static CNodeHandle root() {
        return CNodeHandle(CPTR_ROOT, false);
    }

    static CNodeHandle create(std::uint8_t size_bits, std::uint32_t untyped_cap = CAP_UNTYPED) {
        std::uint32_t slot = sys_cnode_create(untyped_cap, size_bits);
        return CNodeHandle(slot, true);
    }

    std::int64_t copy(std::uint64_t dest_cptr, std::uint64_t src_cptr, std::uint32_t rights) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(CNodeOp::Copy), dest_cptr, src_cptr, rights);
    }

    std::int64_t mint(std::uint64_t dest_cptr, std::uint64_t src_cptr, std::uint32_t rights, std::uint64_t badge = 0) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(CNodeOp::Mint), dest_cptr, src_cptr, rights, badge);
    }

    std::int64_t move(std::uint64_t dest_cptr, std::uint64_t src_cptr) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(CNodeOp::Move), dest_cptr, src_cptr);
    }

    std::int64_t mutate(std::uint64_t dest_cptr, std::uint64_t src_cptr, std::uint64_t badge) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(CNodeOp::Mutate), dest_cptr, src_cptr, badge);
    }

    std::int64_t delete_slot(std::uint64_t target_cptr) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(CNodeOp::Delete), target_cptr);
    }

    std::int64_t revoke(std::uint64_t target_cptr) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(CNodeOp::Revoke), target_cptr);
    }

    std::int64_t swap(std::uint64_t cptr_a, std::uint64_t cptr_b) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(CNodeOp::Swap), cptr_a, cptr_b);
    }

    std::int64_t set_guard(std::uint64_t target_cptr, std::uint64_t guard_val, std::uint64_t guard_size) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(CNodeOp::SetGuard), target_cptr, guard_val, guard_size);
    }
};

#if !defined(OZ_TESTING_KERNEL_CNODE) && !defined(OZ_KERNEL_CNODE_DEFINED)
using CNode = CNodeHandle;
#endif

// ============================================================================
// TCB: Thread Control Block Handle
// ============================================================================

class TCB : public CapHandle {
public:
    constexpr TCB() = default;
    constexpr explicit TCB(std::uint64_t cptr, bool owning = false)
        : CapHandle(cptr, owning) {}

    static TCB from(std::uint64_t cptr) {
        return TCB(cptr, false);
    }

    static TCB create(std::uint32_t untyped_cap = CAP_UNTYPED) {
        std::uint32_t slot = sys_untyped_retype(untyped_cap, static_cast<std::uint32_t>(ObjectType::TCB), 0);
        return TCB(slot, true);
    }

    std::int64_t configure(std::uint64_t cspace_cptr, std::uint64_t vspace_cptr, std::uint64_t rip, std::uint64_t user_rsp) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(TCBOp::Configure), to_root_cptr(cspace_cptr), to_root_cptr(vspace_cptr), rip, user_rsp);
    }

    std::int64_t resume() const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(TCBOp::Resume));
    }

    std::int64_t suspend() const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(TCBOp::Suspend));
    }

    std::int64_t set_fault_ep(std::uint64_t ep_cptr) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(TCBOp::SetFaultEp), ep_cptr ? to_root_cptr(ep_cptr) : 0);
    }

    std::int64_t bind_exit_notification(std::uint64_t notif_cptr, std::uint64_t badge) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(TCBOp::BindExitNotif), notif_cptr ? to_root_cptr(notif_cptr) : 0, badge);
    }

    std::int64_t bind_sched_notification(std::uint64_t notif_cptr, std::uint64_t badge) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(TCBOp::BindSchedNotif), notif_cptr ? to_root_cptr(notif_cptr) : 0, badge);
    }

    std::int64_t set_channel_mode(std::uint64_t ep_cptr, ChannelMode mode) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(TCBOp::SetChannelMode), to_root_cptr(ep_cptr), static_cast<std::uint64_t>(mode));
    }

    std::int64_t bind_channel_notification(std::uint64_t ep_cptr, std::uint64_t notif_cptr, std::uint64_t badge) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(TCBOp::BindChannelNotif), to_root_cptr(ep_cptr), notif_cptr ? to_root_cptr(notif_cptr) : 0, badge);
    }

    std::int64_t set_ipc_windows(std::uint64_t send_cnode_cptr, std::uint64_t recv_cnode_cptr, std::uint32_t flags = TCB_SET_SEND_WINDOW | TCB_SET_RECV_WINDOW) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(TCBOp::SetIpcWindows) | flags, send_cnode_cptr, recv_cnode_cptr);
    }

    std::int64_t cancel_ipc() const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(TCBOp::CancelIPC));
    }

    std::int64_t get_cpu_time(std::uint64_t* out_cycles) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(TCBOp::GetCPUTime), reinterpret_cast<std::uint64_t>(out_cycles));
    }
};

// ============================================================================
// Notification: Asynchronous Notification Handle
// ============================================================================

class Notification : public CapHandle {
public:
    constexpr Notification() = default;
    constexpr explicit Notification(std::uint64_t cptr, bool owning = false)
        : CapHandle(cptr, owning) {}

    static Notification from(std::uint64_t cptr) {
        return Notification(cptr, false);
    }

    static Notification create(std::uint32_t untyped_cap = CAP_UNTYPED) {
        std::uint32_t slot = sys_notification_create(untyped_cap);
        return Notification(slot, true);
    }

    std::int64_t signal(std::uint64_t badge) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(NotifOp::Signal), badge);
    }

    std::int64_t wait(std::uint64_t* out_badge = nullptr) const {
        auto res = sys_invoke_ipc(static_cast<std::uint64_t>(Syscall::Invoke), cptr_, static_cast<std::uint64_t>(NotifOp::Wait));
        if (res.code == 0 && out_badge) {
            *out_badge = res.rdx;
        } else if (out_badge) {
            *out_badge = 0;
        }
        return res.code;
    }

    std::int64_t poll(std::uint64_t* out_badge = nullptr) const {
        auto res = sys_invoke_ipc(static_cast<std::uint64_t>(Syscall::Invoke), cptr_, static_cast<std::uint64_t>(NotifOp::Poll));
        if (res.code == 0 && out_badge) {
            *out_badge = res.rdx;
        } else if (out_badge) {
            *out_badge = 0;
        }
        return res.code;
    }

    std::int64_t bind_parent(std::uint64_t parent_notif_cptr, std::uint64_t badge) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(NotifOp::BindParent), parent_notif_cptr ? to_root_cptr(parent_notif_cptr) : 0, badge);
    }

    std::int64_t unbind_parent() const {
        return sys_notification_unbind_parent(static_cast<std::uint32_t>(cptr_));
    }
};

// ============================================================================
// ChannelEndpoint: Synchronous / Asynchronous IPC Port Handle
// ============================================================================

class ChannelEndpoint : public CapHandle {
public:
    constexpr ChannelEndpoint() = default;
    constexpr explicit ChannelEndpoint(std::uint64_t cptr, bool owning = false)
        : CapHandle(cptr, owning) {}

    static ChannelEndpoint from(std::uint64_t cptr) {
        return ChannelEndpoint(cptr, false);
    }

    static bool create_pair(ChannelEndpoint& ep0, ChannelEndpoint& ep1,
                            std::uint32_t untyped_cap = CAP_UNTYPED,
                            ChannelMode mode0 = ChannelMode::BLOCKING,
                            ChannelMode mode1 = ChannelMode::BLOCKING) {
        std::uint32_t c0 = 0, c1 = 0;
        if (!sys_channel_create(untyped_cap, &c0, &c1, mode0, mode1)) {
            return false;
        }
        ep0 = ChannelEndpoint(c0, true);
        ep1 = ChannelEndpoint(c1, true);
        return true;
    }

    SysInvokeResult call(std::uint64_t d0 = 0, std::uint64_t d1 = 0, std::uint64_t d2 = 0, std::uint64_t d3 = 0,
                         std::uint16_t send_cptr16 = 0, std::uint16_t recv_cptr16 = 0) const {
        std::uint64_t packed_rax = pack_ipc_rax(send_cptr16, recv_cptr16, static_cast<std::uint64_t>(Syscall::Invoke));
        std::uint64_t rsi = static_cast<std::uint64_t>(EndpointOp::Call);
        return sys_invoke_ipc(packed_rax, cptr_, rsi, d0, d1, d2, d3);
    }

    SysInvokeResult reply_recv(std::uint64_t d0 = 0, std::uint64_t d1 = 0, std::uint64_t d2 = 0, std::uint64_t d3 = 0,
                              std::uint16_t send_cptr16 = 0, std::uint16_t recv_cptr16 = 0) const {
        std::uint64_t packed_rax = pack_ipc_rax(send_cptr16, recv_cptr16, static_cast<std::uint64_t>(Syscall::Invoke));
        std::uint64_t rsi = static_cast<std::uint64_t>(EndpointOp::ReplyRecv);
        return sys_invoke_ipc(packed_rax, cptr_, rsi, d0, d1, d2, d3);
    }

    SysInvokeResult send(std::uint64_t d0 = 0, std::uint64_t d1 = 0, std::uint64_t d2 = 0, std::uint64_t d3 = 0,
                         std::uint16_t send_cptr16 = 0) const {
        std::uint64_t packed_rax = pack_ipc_rax(send_cptr16, 0, static_cast<std::uint64_t>(Syscall::Invoke));
        std::uint64_t rsi = static_cast<std::uint64_t>(EndpointOp::Send);
        return sys_invoke_ipc(packed_rax, cptr_, rsi, d0, d1, d2, d3);
    }

    SysInvokeResult recv(std::uint16_t recv_cptr16 = 0) const {
        std::uint64_t packed_rax = pack_ipc_rax(0, recv_cptr16, static_cast<std::uint64_t>(Syscall::Invoke));
        std::uint64_t rsi = static_cast<std::uint64_t>(EndpointOp::Recv);
        return sys_invoke_ipc(packed_rax, cptr_, rsi);
    }

    SysInvokeResult reply(std::uint64_t d0 = 0, std::uint64_t d1 = 0, std::uint64_t d2 = 0, std::uint64_t d3 = 0,
                          std::uint16_t send_cptr16 = 0) const {
        std::uint64_t packed_rax = pack_ipc_rax(send_cptr16, 0, static_cast<std::uint64_t>(Syscall::Invoke));
        std::uint64_t rsi = static_cast<std::uint64_t>(EndpointOp::Reply);
        return sys_invoke_ipc(packed_rax, cptr_, rsi, d0, d1, d2, d3);
    }

    bool call_msg(const IPCMessage* send_msg, IPCMessage* recv_msg, std::uint32_t recv_slot = 0) const {
        return sys_call(cap(), send_msg, recv_msg, recv_slot);
    }

    int reply_recv_msg(const IPCMessage* reply_msg, IPCMessage* recv_msg, std::uint32_t flags = 0, std::uint32_t recv_slot = 0) const {
        return sys_reply_and_recv(cap(), reply_msg, recv_msg, flags, recv_slot);
    }
};

// ============================================================================
// Baton: Scheduling Context Handle
// ============================================================================

class Baton : public CapHandle {
public:
    constexpr Baton() = default;
    constexpr explicit Baton(std::uint64_t cptr, bool owning = false)
        : CapHandle(cptr, owning) {}

    static Baton from(std::uint64_t cptr) {
        return Baton(cptr, false);
    }

    static Baton create(std::uint32_t untyped_cap = CAP_UNTYPED) {
        std::uint32_t slot = sys_untyped_retype(untyped_cap, static_cast<std::uint32_t>(ObjectType::Baton), 0);
        return Baton(slot, true);
    }

    SchedResult switch_to(std::uint64_t quantum_us = 0) const {
        return sys_baton_switch(cap(), quantum_us);
    }

    std::int64_t inject(std::uint64_t budget_us) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(BatonOp::Inject), budget_us);
    }

    std::int64_t set_budget(std::uint64_t budget_us) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(BatonOp::SetBudget), budget_us);
    }

    std::int64_t bind_notification(std::uint64_t notif_cptr, std::uint64_t badge) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(BatonOp::BindNotif), notif_cptr ? to_root_cptr(notif_cptr) : 0, badge);
    }
};

// ============================================================================
// PageTable: Page Table / VSpace Capability Handle
// ============================================================================

class PageTable : public CapHandle {
public:
    constexpr PageTable() = default;
    constexpr explicit PageTable(std::uint64_t cptr, bool owning = false)
        : CapHandle(cptr, owning) {}

    static PageTable from(std::uint64_t cptr) {
        return PageTable(cptr, false);
    }

    static PageTable self_vspace() {
        return PageTable(CAP_SELF_VSPACE, false);
    }

    std::int64_t map_frame(std::uint64_t vaddr_or_index, std::uint64_t frame_cptr, std::uint64_t flags) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(PTOp::MapFrame), to_root_cptr(frame_cptr), vaddr_or_index, flags);
    }

    std::int64_t map_child(std::uint64_t vaddr_or_index, std::uint64_t child_pt_cptr) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(PTOp::MapChild), to_root_cptr(child_pt_cptr), vaddr_or_index);
    }

    std::int64_t unmap(std::uint64_t mapped_cptr) const {
        return sys_cap_unmap(static_cast<std::uint32_t>(mapped_cptr));
    }
};

// ============================================================================
// IRQHandler: Interrupt Request Handler Handle
// ============================================================================

class IRQHandler : public CapHandle {
public:
    constexpr IRQHandler() = default;
    constexpr explicit IRQHandler(std::uint64_t cptr, bool owning = false)
        : CapHandle(cptr, owning) {}

    static IRQHandler from(std::uint64_t cptr) {
        return IRQHandler(cptr, false);
    }

    std::int64_t set_notification(std::uint64_t notif_cptr, std::uint64_t badge) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(IRQOp::SetNotification), notif_cptr ? to_root_cptr(notif_cptr) : 0, badge);
    }

    std::int64_t acknowledge() const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(IRQOp::Ack));
    }
};

// ============================================================================
// UntypedMemory: Untyped Memory Region Handle
// ============================================================================

class UntypedMemory : public CapHandle {
public:
    constexpr UntypedMemory() = default;
    constexpr explicit UntypedMemory(std::uint64_t cptr, bool owning = false)
        : CapHandle(cptr, owning) {}

    static UntypedMemory from(std::uint64_t cptr) {
        return UntypedMemory(cptr, false);
    }

    static UntypedMemory root_untyped() {
        return UntypedMemory(CAP_UNTYPED, false);
    }

    std::int64_t retype(ObjectType type, std::uint64_t size_bits, std::uint64_t target_slot_cptr) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(UntypedOp::Retype), static_cast<std::uint64_t>(type), size_bits, to_root_cptr(target_slot_cptr));
    }

    std::int64_t retype_bulk(ObjectType type, std::uint64_t size_or_arg, std::uint64_t dest_cnode_cptr, std::size_t count) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(UntypedOp::RetypeBulk), static_cast<std::uint64_t>(type), size_or_arg, dest_cnode_cptr, count);
    }
};

} // namespace oz
