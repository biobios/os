#pragma once

#include <oz/SyscallNumbers.hpp>
#include <oz/ErrorCodes.hpp>
#include <oz/CapabilityTypes.hpp>
#include <oz/Cptr.hpp>
#include <oz/IPCProtocol.hpp>
#include <oz/SchedTypes.hpp>
#include <oz/Result.hpp>
#include "cspace_allocator.hpp"
#include <cstdint>
#include <cstddef>
#include <utility>

namespace oz {

// ============================================================================
// Base Capability Handle (RAII / Non-owning capability reference)
// ============================================================================

class CapHandle {
protected:
    std::uint64_t cptr_{0};       // 正規化された自己終了型 cptr (または生スロット番号)
    bool          owning_{false}; // 所有権フラグ (true の場合デストラクタで削除 & スロット返却)

public:
    constexpr CapHandle() = default;
    constexpr explicit CapHandle(std::uint64_t cptr, bool owning = false)
        : cptr_(cptr), owning_(owning) {}

    virtual ~CapHandle() {
        reset();
    }

    // 所有権ファクトリ (正規化 cptr を受領)
    static CapHandle borrow(std::uint64_t cptr) noexcept {
        return CapHandle(cptr, false);
    }
    static CapHandle own(std::uint64_t cptr) noexcept {
        return CapHandle(cptr, true);
    }

    // Root CNode スロットインデックス (0..4095, depth=12) からのヘルパーファクトリ
    static CapHandle borrow_root_slot(std::uint32_t slot) noexcept {
        return CapHandle(encode_cptr(slot, 12), false);
    }
    static CapHandle own_root_slot(std::uint32_t slot) noexcept {
        return CapHandle(encode_cptr(slot, 12), true);
    }

    // コピー禁止 (一意所有権)
    CapHandle(const CapHandle&) = delete;
    CapHandle& operator=(const CapHandle&) = delete;

    // ムーブセマンティクス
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
        return cptr_ != CPTR_NULL && cptr_ != INVALID_CAP_ID;
    }
    bool is_owning() const noexcept { return owning_; }
    explicit operator bool() const noexcept { return is_valid(); }

    std::uint64_t cptr() const noexcept { return cptr_; }
    std::uint32_t cap() const noexcept {
        if (cptr_ < CSpaceSlotAllocator::MAX_SLOTS) return static_cast<std::uint32_t>(cptr_);
        DecodedCptr dec = decode_cptr(cptr_);
        if (dec.is_valid) return static_cast<std::uint32_t>(dec.address);
        return static_cast<std::uint32_t>(cptr_);
    }

    std::uint64_t release() noexcept {
        owning_ = false;
        std::uint64_t res = cptr_;
        cptr_ = 0;
        return res;
    }

    void reset(std::uint64_t new_cptr = 0, bool new_owning = false) noexcept {
        if (this->cptr_ == new_cptr) {
            this->owning_ = new_owning;
            return;
        }
        if (owning_ && is_valid() && cptr_ != CPTR_ROOT) {
            std::uint64_t norm_cptr = to_root_cptr(cptr_);
            DecodedCptr decoded = decode_cptr(norm_cptr);

            // 1. システム予約領域 (スロット 0..249: CAP_SELF_VSPACE, UNTYPED 等) に対する誤削除を防止
            bool is_reserved = (decoded.is_valid && decoded.depth == 12 &&
                                decoded.address < CSpaceSlotAllocator::DYNAMIC_START);
            if (!is_reserved) {
                sys_invoke(CPTR_ROOT, static_cast<std::uint64_t>(CNodeOp::Delete), norm_cptr);
            }

            // 2. Root CNode (depth == 12) の動的払い出しスロット領域 (250..4095) であればビットマップへ返却
            if (decoded.is_valid && decoded.depth == 12) {
                if (decoded.address >= CSpaceSlotAllocator::DYNAMIC_START &&
                    decoded.address < CSpaceSlotAllocator::MAX_SLOTS) {
                    g_slot_allocator.free(static_cast<std::uint32_t>(decoded.address));
                }
            }
        }
        cptr_ = new_cptr;
        owning_ = new_owning;
    }
};

static_assert(sizeof(CapHandle) == 24, "CapHandle size must match vptr + 16 bytes payload");

} // namespace oz

#include "sub_cspace.hpp"

namespace oz {

template <std::size_t Slots>
inline void BitmapSlotStrategy<Slots>::free_slot(const CapHandle& cnode, std::uint32_t slot, std::uint8_t sub_depth) noexcept {
    if (slot < Slots) {
        if (cnode.is_valid()) {
            sys_invoke(cnode.cptr(), static_cast<std::uint64_t>(CNodeOp::Delete), encode_cptr(slot, sub_depth));
        }
        bitmap_[slot / 64] &= ~(1ULL << (slot % 64));
    }
}

template <CSpaceSlotStrategy Strategy>
inline SubCSpace<Strategy>::~SubCSpace() {
    cnode_cap_.reset();
}

// ============================================================================
// EndpointHandle / ChannelEndpoint
// ============================================================================

class EndpointHandle : public CapHandle {
public:
    using CapHandle::CapHandle;
    explicit EndpointHandle(CapHandle&& h) noexcept : CapHandle(std::move(h)) {}
    static EndpointHandle borrow(std::uint64_t cptr) noexcept { return EndpointHandle(cptr, false); }
    static EndpointHandle own(std::uint64_t cptr) noexcept { return EndpointHandle(cptr, true); }

    static EndpointHandle borrow_root_slot(std::uint32_t slot) noexcept {
        return EndpointHandle(encode_cptr(slot, 12), false);
    }
    static EndpointHandle own_root_slot(std::uint32_t slot) noexcept {
        return EndpointHandle(encode_cptr(slot, 12), true);
    }

    static EndpointHandle from(std::uint64_t cptr) { return EndpointHandle(cptr, false); }

    static bool create_pair(EndpointHandle& ep0, EndpointHandle& ep1,
                            std::uint32_t untyped_cap = CAP_UNTYPED,
                            ChannelMode mode0 = ChannelMode::BLOCKING,
                            ChannelMode mode1 = ChannelMode::BLOCKING) {
        std::uint32_t c0 = 0, c1 = 0;
        if (!sys_channel_create(untyped_cap, &c0, &c1, mode0, mode1)) {
            return false;
        }
        ep0 = EndpointHandle(encode_cptr(c0, 12), true);
        ep1 = EndpointHandle(encode_cptr(c1, 12), true);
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
static_assert(sizeof(EndpointHandle) == sizeof(CapHandle), "Derived handle must not add members");

using ChannelEndpoint = EndpointHandle;

// ============================================================================
// UntypedHandle / UntypedMemory
// ============================================================================

class UntypedHandle : public CapHandle {
public:
    using CapHandle::CapHandle;
    explicit UntypedHandle(CapHandle&& h) noexcept : CapHandle(std::move(h)) {}
    static UntypedHandle borrow(std::uint64_t cptr) noexcept { return UntypedHandle(cptr, false); }
    static UntypedHandle own(std::uint64_t cptr) noexcept { return UntypedHandle(cptr, true); }

    static UntypedHandle borrow_root_slot(std::uint32_t slot) noexcept {
        return UntypedHandle(encode_cptr(slot, 12), false);
    }
    static UntypedHandle own_root_slot(std::uint32_t slot) noexcept {
        return UntypedHandle(encode_cptr(slot, 12), true);
    }

    static UntypedHandle from(std::uint64_t cptr) { return UntypedHandle(cptr, false); }
    static UntypedHandle root_untyped() { return UntypedHandle(encode_cptr(CAP_UNTYPED, 12), false); }

    // 汎用 Retype (CNode の場合は size_or_bits = size_bits, Frame の場合はバイト数 4096)
    Result<CapHandle> retype(ObjectType type, std::size_t size_or_bits) {
        if (!is_valid()) return OzError::InvalidCptr;
        std::uint32_t slot = g_slot_allocator.allocate_one();
        if (slot == CSpaceSlotAllocator::INVALID_SLOT) {
            return OzError::OutOfSlots;
        }
        std::uint64_t target_cptr = encode_cptr(slot, 12);
        std::int64_t res = sys_invoke(cptr_, static_cast<std::uint64_t>(UntypedOp::Retype),
                                      static_cast<std::uint64_t>(type), size_or_bits, target_cptr);
        if (res != 0) {
            g_slot_allocator.free(slot);
            return to_oz_error(res);
        }
        return CapHandle::own_root_slot(slot);
    }

    Result<CapHandle> retype_cnode(std::uint8_t size_bits) {
        return retype(ObjectType::CNode, size_bits);
    }

    Result<std::uint64_t> retype_into_cnode(
        const CapHandle& dest_cnode,
        std::uint32_t dest_slot,
        ObjectType type,
        std::size_t size_or_bits,
        std::uint8_t sub_depth = 0) {
        if (!is_valid() || !dest_cnode.is_valid()) return OzError::InvalidCptr;

        DecodedCptr dec = decode_cptr(dest_cnode.cptr());
        std::uint64_t dest_packed = (dest_cnode.cptr() << 32) | dest_slot;
        std::int64_t res = sys_invoke(cptr_, static_cast<std::uint64_t>(UntypedOp::RetypeBulk),
                                      static_cast<std::uint64_t>(type), size_or_bits, dest_packed, 1);
        if (res != 0) {
            return to_oz_error(res);
        }

        // Sub-CNode 内の完全 cptr を算出
        // dec.depth は通常 12 (Root CNode 直下)
        // sub_depth が指定されていない場合のみ dest_slot から推測 (最低 3)
        if (sub_depth == 0) {
            sub_depth = 3;
            while ((1ULL << sub_depth) <= dest_slot && sub_depth < 16) {
                sub_depth++;
            }
        }
        return encode_cptr((dec.address << sub_depth) | dest_slot, dec.depth + sub_depth);
    }

    std::int64_t retype(ObjectType type, std::uint64_t size_bits, std::uint64_t target_slot_cptr) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(UntypedOp::Retype), static_cast<std::uint64_t>(type), size_bits, to_root_cptr(target_slot_cptr));
    }

    std::int64_t retype_bulk(ObjectType type, std::uint64_t size_or_arg, std::uint64_t dest_cnode_cptr, std::size_t count) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(UntypedOp::RetypeBulk), static_cast<std::uint64_t>(type), size_or_arg, dest_cnode_cptr, count);
    }
};
static_assert(sizeof(UntypedHandle) == sizeof(CapHandle), "Derived handle must not add members");

using UntypedMemory = UntypedHandle;

// ============================================================================
// NotificationHandle / Notification
// ============================================================================

class NotificationHandle : public CapHandle {
public:
    using CapHandle::CapHandle;
    explicit NotificationHandle(CapHandle&& h) noexcept : CapHandle(std::move(h)) {}
    static NotificationHandle borrow(std::uint64_t cptr) noexcept { return NotificationHandle(cptr, false); }
    static NotificationHandle own(std::uint64_t cptr) noexcept { return NotificationHandle(cptr, true); }

    static NotificationHandle borrow_root_slot(std::uint32_t slot) noexcept {
        return NotificationHandle(encode_cptr(slot, 12), false);
    }
    static NotificationHandle own_root_slot(std::uint32_t slot) noexcept {
        return NotificationHandle(encode_cptr(slot, 12), true);
    }

    static NotificationHandle from(std::uint64_t cptr) { return NotificationHandle(cptr, false); }
    static NotificationHandle create(std::uint32_t untyped_cap = CAP_UNTYPED) {
        std::uint32_t slot = sys_notification_create(untyped_cap);
        return NotificationHandle(encode_cptr(slot, 12), true);
    }

    std::int64_t signal(std::uint64_t badge = 0) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(NotifOp::Signal), badge);
    }

    Result<std::uint64_t> wait() const {
        auto res = sys_invoke_ipc(static_cast<std::uint64_t>(Syscall::Invoke), cptr_, static_cast<std::uint64_t>(NotifOp::Wait));
        if (res.code == 0) {
            return res.rdx;
        }
        return to_oz_error(res.code);
    }

    Result<std::uint64_t> poll() const {
        auto res = sys_invoke_ipc(static_cast<std::uint64_t>(Syscall::Invoke), cptr_, static_cast<std::uint64_t>(NotifOp::Poll));
        if (res.code == 0) {
            return res.rdx;
        }
        return to_oz_error(res.code);
    }

    std::int64_t wait(std::uint64_t* out_badge) const {
        auto res = wait();
        if (res.is_ok()) {
            if (out_badge) *out_badge = res.value();
            return 0;
        }
        if (out_badge) *out_badge = 0;
        return static_cast<std::int64_t>(res.error());
    }

    std::int64_t poll(std::uint64_t* out_badge) const {
        auto res = poll();
        if (res.is_ok()) {
            if (out_badge) *out_badge = res.value();
            return 0;
        }
        if (out_badge) *out_badge = 0;
        return static_cast<std::int64_t>(res.error());
    }

    std::int64_t bind_parent(std::uint64_t parent_notif_cptr, std::uint64_t badge) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(NotifOp::BindParent), parent_notif_cptr ? to_root_cptr(parent_notif_cptr) : 0, badge);
    }

    std::int64_t unbind_parent() const {
        return sys_notification_unbind_parent(static_cast<std::uint32_t>(cap()));
    }
};
static_assert(sizeof(NotificationHandle) == sizeof(CapHandle), "Derived handle must not add members");

using Notification = NotificationHandle;

// ============================================================================
// FrameHandle
// ============================================================================

class FrameHandle : public CapHandle {
public:
    using CapHandle::CapHandle;
    explicit FrameHandle(CapHandle&& h) noexcept : CapHandle(std::move(h)) {}
    static FrameHandle borrow(std::uint64_t cptr) noexcept { return FrameHandle(cptr, false); }
    static FrameHandle own(std::uint64_t cptr) noexcept { return FrameHandle(cptr, true); }

    static FrameHandle borrow_root_slot(std::uint32_t slot) noexcept {
        return FrameHandle(encode_cptr(slot, 12), false);
    }
    static FrameHandle own_root_slot(std::uint32_t slot) noexcept {
        return FrameHandle(encode_cptr(slot, 12), true);
    }
};
static_assert(sizeof(FrameHandle) == sizeof(CapHandle), "Derived handle must not add members");

// ============================================================================
// PageTableHandle / PageTable
// ============================================================================

class PageTableHandle : public CapHandle {
public:
    using CapHandle::CapHandle;
    explicit PageTableHandle(CapHandle&& h) noexcept : CapHandle(std::move(h)) {}
    static PageTableHandle borrow(std::uint64_t cptr) noexcept { return PageTableHandle(cptr, false); }
    static PageTableHandle own(std::uint64_t cptr) noexcept { return PageTableHandle(cptr, true); }

    static PageTableHandle borrow_root_slot(std::uint32_t slot) noexcept {
        return PageTableHandle(encode_cptr(slot, 12), false);
    }
    static PageTableHandle own_root_slot(std::uint32_t slot) noexcept {
        return PageTableHandle(encode_cptr(slot, 12), true);
    }

    static PageTableHandle from(std::uint64_t cptr) { return PageTableHandle(cptr, false); }
    static PageTableHandle self_vspace() { return PageTableHandle(encode_cptr(CAP_SELF_VSPACE, 12), false); }

    Result<void> map_frame(std::uint16_t index, const FrameHandle& frame, std::uint64_t flags) {
        if (!is_valid() || !frame.is_valid()) return OzError::InvalidCptr;
        int res = static_cast<int>(sys_invoke(cptr_, static_cast<std::uint64_t>(PTOp::MapFrame), frame.cptr(), index, flags));
        return res == 0 ? Result<void>() : OzError::SystemError;
    }

    Result<void> map_child(std::uint16_t index, const PageTableHandle& child) {
        if (!is_valid() || !child.is_valid()) return OzError::InvalidCptr;
        int res = static_cast<int>(sys_invoke(cptr_, static_cast<std::uint64_t>(PTOp::MapChild), child.cptr(), index));
        return res == 0 ? Result<void>() : OzError::SystemError;
    }

    Result<void> unmap(const CapHandle& mapped_cap) {
        if (!is_valid() || !mapped_cap.is_valid()) return OzError::InvalidCptr;
        int res = static_cast<int>(sys_invoke(cptr_, static_cast<std::uint64_t>(PTOp::Unmap), mapped_cap.cptr()));
        return res == 0 ? Result<void>() : OzError::SystemError;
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
static_assert(sizeof(PageTableHandle) == sizeof(CapHandle), "Derived handle must not add members");

using PageTable = PageTableHandle;

// ============================================================================
// VSpaceHandle
// ============================================================================

class VSpaceHandle : public CapHandle {
public:
    using CapHandle::CapHandle;
    explicit VSpaceHandle(CapHandle&& h) noexcept : CapHandle(std::move(h)) {}
    static VSpaceHandle borrow(std::uint64_t cptr) noexcept { return VSpaceHandle(cptr, false); }
    static VSpaceHandle own(std::uint64_t cptr) noexcept { return VSpaceHandle(cptr, true); }

    static VSpaceHandle borrow_root_slot(std::uint32_t slot) noexcept {
        return VSpaceHandle(encode_cptr(slot, 12), false);
    }
    static VSpaceHandle own_root_slot(std::uint32_t slot) noexcept {
        return VSpaceHandle(encode_cptr(slot, 12), true);
    }
};
static_assert(sizeof(VSpaceHandle) == sizeof(CapHandle), "Derived handle must not add members");

// ============================================================================
// TCBHandle / TCB
// ============================================================================

class TCBHandle : public CapHandle {
public:
    using CapHandle::CapHandle;
    explicit TCBHandle(CapHandle&& h) noexcept : CapHandle(std::move(h)) {}
    static TCBHandle borrow(std::uint64_t cptr) noexcept { return TCBHandle(cptr, false); }
    static TCBHandle own(std::uint64_t cptr) noexcept { return TCBHandle(cptr, true); }

    static TCBHandle borrow_root_slot(std::uint32_t slot) noexcept {
        return TCBHandle(encode_cptr(slot, 12), false);
    }
    static TCBHandle own_root_slot(std::uint32_t slot) noexcept {
        return TCBHandle(encode_cptr(slot, 12), true);
    }

    static TCBHandle from(std::uint64_t cptr) { return TCBHandle(cptr, false); }
    static TCBHandle create(std::uint32_t untyped_cap = CAP_UNTYPED) {
        std::uint32_t slot = sys_untyped_retype(untyped_cap, static_cast<std::uint32_t>(ObjectType::TCB), 0);
        return TCBHandle(encode_cptr(slot, 12), true);
    }

    Result<void> set_fault_handler(const EndpointHandle& fault_ep) {
        if (!is_valid() || !fault_ep.is_valid()) return OzError::InvalidCptr;
        int res = static_cast<int>(sys_invoke(cptr_, static_cast<std::uint64_t>(TCBOp::SetFaultEp), fault_ep.cptr()));
        return res == 0 ? Result<void>() : OzError::SystemError;
    }

    Result<void> resume() {
        if (!is_valid()) return OzError::InvalidCptr;
        int res = static_cast<int>(sys_invoke(cptr_, static_cast<std::uint64_t>(TCBOp::Resume)));
        return res == 0 ? Result<void>() : OzError::SystemError;
    }

    Result<void> suspend() {
        if (!is_valid()) return OzError::InvalidCptr;
        int res = static_cast<int>(sys_invoke(cptr_, static_cast<std::uint64_t>(TCBOp::Suspend)));
        return res == 0 ? Result<void>() : OzError::SystemError;
    }

    std::int64_t configure(std::uint64_t cspace_cptr, std::uint64_t vspace_cptr, std::uint64_t rip, std::uint64_t user_rsp) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(TCBOp::Configure), to_root_cptr(cspace_cptr), to_root_cptr(vspace_cptr), rip, user_rsp);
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
static_assert(sizeof(TCBHandle) == sizeof(CapHandle), "Derived handle must not add members");

using TCB = TCBHandle;

// ============================================================================
// BatonHandle / Baton
// ============================================================================

class BatonHandle : public CapHandle {
public:
    using CapHandle::CapHandle;
    explicit BatonHandle(CapHandle&& h) noexcept : CapHandle(std::move(h)) {}
    static BatonHandle borrow(std::uint64_t cptr) noexcept { return BatonHandle(cptr, false); }
    static BatonHandle own(std::uint64_t cptr) noexcept { return BatonHandle(cptr, true); }

    static BatonHandle borrow_root_slot(std::uint32_t slot) noexcept {
        return BatonHandle(encode_cptr(slot, 12), false);
    }
    static BatonHandle own_root_slot(std::uint32_t slot) noexcept {
        return BatonHandle(encode_cptr(slot, 12), true);
    }

    static BatonHandle from(std::uint64_t cptr) { return BatonHandle(cptr, false); }
    static BatonHandle create(std::uint32_t untyped_cap = CAP_UNTYPED) {
        std::uint32_t slot = sys_untyped_retype(untyped_cap, static_cast<std::uint32_t>(ObjectType::Baton), 0);
        return BatonHandle(encode_cptr(slot, 12), true);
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
static_assert(sizeof(BatonHandle) == sizeof(CapHandle), "Derived handle must not add members");

using Baton = BatonHandle;

// ============================================================================
// CNodeHandle / CNode
// ============================================================================

class CNodeHandle : public CapHandle {
public:
    using CapHandle::CapHandle;
    explicit CNodeHandle(CapHandle&& h) noexcept : CapHandle(std::move(h)) {}
    static CNodeHandle borrow(std::uint64_t cptr) noexcept { return CNodeHandle(cptr, false); }
    static CNodeHandle own(std::uint64_t cptr) noexcept { return CNodeHandle(cptr, true); }

    static CNodeHandle borrow_root_slot(std::uint32_t slot) noexcept {
        return CNodeHandle(encode_cptr(slot, 12), false);
    }
    static CNodeHandle own_root_slot(std::uint32_t slot) noexcept {
        return CNodeHandle(encode_cptr(slot, 12), true);
    }

    static CNodeHandle from(std::uint64_t cptr) { return CNodeHandle(cptr, false); }
    static CNodeHandle root() { return CNodeHandle(CPTR_ROOT, false); }

    static CNodeHandle create(std::uint8_t size_bits, std::uint32_t untyped_cap = CAP_UNTYPED) {
        std::uint32_t slot = sys_cnode_create(untyped_cap, size_bits);
        return CNodeHandle(encode_cptr(slot, 12), true);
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
static_assert(sizeof(CNodeHandle) == sizeof(CapHandle), "Derived handle must not add members");

#if !defined(OZ_TESTING_KERNEL_CNODE) && !defined(OZ_KERNEL_CNODE_DEFINED)
using CNode = CNodeHandle;
#endif

// ============================================================================
// IRQHandler
// ============================================================================

class IRQHandler : public CapHandle {
public:
    using CapHandle::CapHandle;
    static IRQHandler from(std::uint64_t cptr) { return IRQHandler(cptr, false); }

    std::int64_t set_notification(std::uint64_t notif_cptr, std::uint64_t badge) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(IRQOp::SetNotification), notif_cptr ? to_root_cptr(notif_cptr) : 0, badge);
    }

    std::int64_t acknowledge() const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(IRQOp::Ack));
    }
};
static_assert(sizeof(IRQHandler) == sizeof(CapHandle), "Derived handle must not add members");

} // namespace oz
