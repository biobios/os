#pragma once

#include <oz/Result.hpp>
#include <oz/SyscallNumbers.hpp>
#include <oz/CapabilityTypes.hpp>
#include <oz/Cptr.hpp>
#include "syscall.hpp"
#include "cap_handle.hpp"
#include "cspace_allocator.hpp"
#include "vspace_manager.hpp"
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <type_traits>
#include <atomic>
#include <utility>

namespace oz::legacy_ipc {

// 低レベル IPC 実行ヘルパー (9レジスタ統合プリミティブ)
using IpcRegisterState = oz::IpcRegs;

inline void sys_invoke_ipc_regs(IpcRegisterState* state) {
    oz::sys_raw_ipc(state);
}

// ============================================================================
// パターン A: 同期・型安全 RPC (Control Plane)
// ============================================================================

// 1. 標準 RPC 用リクエスト / レスポンス
template <typename CmdType, typename Payload = void>
struct Request {
    static_assert(sizeof(Payload) <= 40, "Payload must fit within 40 bytes register transfer (data[1..5])");
    static_assert(__is_trivially_copyable(Payload), "Payload must be trivially copyable for register transfer");
    CmdType cmd{};
    Payload payload{};
    std::uint64_t  send_cptr{CPTR_NULL};               // 転送元 64bit CPTR (CPTR_NULL ならなし)
    IpcSendCapMode cap_mode{IpcSendCapMode::NONE};

    Request& with_cap(std::uint64_t cptr, bool copy_revoke = false) {
        send_cptr = cptr;
        cap_mode = (cptr != CPTR_NULL)
            ? (copy_revoke ? IpcSendCapMode::COPY_REVOKE : IpcSendCapMode::COPY)
            : IpcSendCapMode::NONE;
        return *this;
    }
};

template <typename CmdType>
struct Request<CmdType, void> {
    CmdType cmd{};
    std::uint64_t  send_cptr{CPTR_NULL};
    IpcSendCapMode cap_mode{IpcSendCapMode::NONE};

    Request& with_cap(std::uint64_t cptr, bool copy_revoke = false) {
        send_cptr = cptr;
        cap_mode = (cptr != CPTR_NULL)
            ? (copy_revoke ? IpcSendCapMode::COPY_REVOKE : IpcSendCapMode::COPY)
            : IpcSendCapMode::NONE;
        return *this;
    }
};

template <typename StatusType, typename Payload = void>
struct Response {
    static_assert(sizeof(Payload) <= 40, "Payload must fit within 40 bytes register transfer (data[1..5])");
    static_assert(__is_trivially_copyable(Payload), "Payload must be trivially copyable for register transfer");
    StatusType status{};
    Payload payload{};
    CapHandle received_cap{};     // 受信した Capability (受領なしの場合は無効)
    std::uint64_t badge{0};       // 送信元の認証バッジ
};

template <typename StatusType>
struct Response<StatusType, void> {
    StatusType status{};
    CapHandle received_cap{};
    std::uint64_t badge{0};
};

// 2. 最大 48 バイトフルレジスタ転送用メッセージ (Cap添付時は 40 バイトまで)
template <typename T>
struct RawMessage {
    static_assert(sizeof(T) <= 48, "Raw message must fit within 48 bytes register transfer (data[0..5])");
    static_assert(__is_trivially_copyable(T), "Raw message must be trivially copyable");
    T data{};
    std::uint64_t  send_cptr{CPTR_NULL};
    IpcSendCapMode cap_mode{IpcSendCapMode::NONE};
    std::uint64_t  badge{0};
};

namespace detail {

template <typename ReqType>
inline bool populate_call_state(
    IpcRegisterState& state,
    const EndpointHandle& dest_ep,
    const ReqType& req,
    std::uint64_t recv_cptr)
{
    IpcSendCapMode eff_mode = req.cap_mode;
    if (eff_mode == IpcSendCapMode::NONE && req.send_cptr != CPTR_NULL) {
        eff_mode = IpcSendCapMode::COPY;
    }
    state.rax = pack_ipc_ctrl(Syscall::Call, false, eff_mode);
    state.rdi = to_root_cptr(dest_ep.cptr());
    state.rsi = static_cast<std::uint64_t>(req.cmd);
    state.r13 = recv_cptr;

    if constexpr (requires { req.payload; }) {
        if (eff_mode != IpcSendCapMode::NONE && sizeof(req.payload) > 32) {
            return false;
        }
        std::uint64_t words[5]{0, 0, 0, 0, 0};
        std::memcpy(words, &req.payload, sizeof(req.payload));
        state.rdx = words[0];
        state.r10 = words[1];
        state.r8  = words[2];
        state.r9  = words[3];
        state.r12 = (eff_mode != IpcSendCapMode::NONE)
            ? ((req.send_cptr != CPTR_NULL) ? to_root_cptr(req.send_cptr) : CPTR_NULL)
            : words[4];
    } else {
        state.r12 = (eff_mode != IpcSendCapMode::NONE && req.send_cptr != CPTR_NULL)
            ? to_root_cptr(req.send_cptr)
            : CPTR_NULL;
    }
    return true;
}

} // namespace detail

// 通常の同期 RPC (Capability 授受なし: 高速パス)
template <typename CmdType, typename ReqPayload, typename StatusType = std::uint64_t, typename RespPayload = void>
inline Result<Response<StatusType, RespPayload>> call(
    const EndpointHandle& dest_ep,
    const Request<CmdType, ReqPayload>& req) {

    if (!dest_ep.is_valid()) {
        return OzError::InvalidCptr;
    }

    IpcRegisterState state{};
    if (!detail::populate_call_state(state, dest_ep, req, CPTR_NULL)) {
        return OzError::BufferTooSmall;
    }

    sys_invoke_ipc_regs(&state);

    if (static_cast<std::int64_t>(state.rax) < 0) {
        return to_oz_error(static_cast<std::int64_t>(state.rax));
    }

    Response<StatusType, RespPayload> resp{};
    resp.status = static_cast<StatusType>(state.rsi);
    if constexpr (!std::is_void_v<RespPayload>) {
        std::uint64_t words[5]{state.rdx, state.r10, state.r8, state.r9, state.r12};
        std::memcpy(&resp.payload, words, sizeof(RespPayload));
    }
    resp.badge = state.rdi;
    return resp;
}

// 応答で Capability (GRANT) の受領を期待する RPC
template <typename CmdType, typename ReqPayload, typename StatusType = std::uint64_t, typename RespPayload = void>
inline Result<Response<StatusType, RespPayload>> call_recv_cap(
    const EndpointHandle& dest_ep,
    const Request<CmdType, ReqPayload>& req) {

    if (!dest_ep.is_valid()) {
        return OzError::InvalidCptr;
    }

    // 1. Root CNode から受信用スロットを 1 つ動的に払い出す
    std::uint32_t recv_slot = g_slot_allocator.allocate_one();
    if (recv_slot == CSpaceSlotAllocator::INVALID_SLOT) {
        return OzError::OutOfSlots;
    }

    IpcRegisterState state{};
    if (!detail::populate_call_state(state, dest_ep, req, encode_cptr(recv_slot, 12))) {
        g_slot_allocator.free(recv_slot);
        return OzError::BufferTooSmall;
    }

    sys_invoke_ipc_regs(&state);

    if (static_cast<std::int64_t>(state.rax) < 0) {
        g_slot_allocator.free(recv_slot);
        return to_oz_error(static_cast<std::int64_t>(state.rax));
    }

    Response<StatusType, RespPayload> resp{};
    resp.status = static_cast<StatusType>(state.rsi);
    if constexpr (!std::is_void_v<RespPayload>) {
        std::uint64_t words[5]{state.rdx, state.r10, state.r8, state.r9, state.r12};
        std::memcpy(&resp.payload, words, sizeof(RespPayload));
    }
    resp.badge = state.rdi;

    bool cap_granted = (state.rax & IPC_FLAG_ATTACH_CAP) != 0;
    if (cap_granted) {
        resp.received_cap = CapHandle::own_root_slot(recv_slot);
    } else {
        g_slot_allocator.free(recv_slot);
    }

    return resp;
}

// サーバー側 RPC ループ (ReplyRecv / Responder) & Fault IPC
struct ServerContext {
    std::uint64_t  badge{0};
    std::uint64_t  cmd{0};
    std::uint64_t  data[5]{0}; // rdx, r10, r8, r9, r12 (40バイト; Cap受信時 data[4] == 0)
    CapHandle      received_cap{};

    template <typename T>
    T get_payload() const noexcept {
        static_assert(sizeof(T) <= sizeof(data), "Payload exceeds 40 bytes");
        static_assert(__is_trivially_copyable(T), "Payload must be trivially copyable");
        T out{};
        std::memcpy(&out, data, sizeof(T));
        return out;
    }
};

// Fault IPC 受信ペイロード (ServerContext::data[0..3] に対応)
// ※ ServerContext::cmd (rsi) には例外ベクタ vec (14:#PF, 13:#GP, 6:#UD 等) が格納される
struct PageFaultMessage {
    std::uint64_t fault_vaddr; // CR2: #PF の仮想アドレス (非 #PF 例外時は 0)
    std::uint64_t error_code;  // CPU 例外 Error Code
    std::uint64_t fault_rip;   // RIP: フォールトを引き起こした命令アドレス
    std::uint64_t fault_rsp;   // RSP: フォールト発生時のスタックポインタ
};

struct ServerReply {
    std::uint64_t  send_cptr{CPTR_NULL};
    IpcSendCapMode cap_mode{IpcSendCapMode::NONE};
    std::uint8_t   payload_bytes{0};
    std::uint64_t  data[6]{0}; // rsi, rdx, r10, r8, r9, r12

    ServerReply& with_cap(std::uint64_t cptr, bool copy_delete = false) {
        send_cptr = cptr;
        cap_mode = (cptr != CPTR_NULL)
            ? (copy_delete ? IpcSendCapMode::COPY_DELETE : IpcSendCapMode::COPY)
            : IpcSendCapMode::NONE;
        return *this;
    }

    template <typename T>
    static ServerReply from_raw(const T& val, std::uint64_t send_cptr = CPTR_NULL,
                                IpcSendCapMode mode = IpcSendCapMode::NONE) {
        static_assert(sizeof(T) <= 48, "Reply data exceeds 48 bytes register transfer");
        static_assert(__is_trivially_copyable(T), "Reply data must be trivially copyable");
        ServerReply r{};
        if (mode == IpcSendCapMode::NONE && send_cptr != CPTR_NULL) {
            mode = IpcSendCapMode::COPY;
        }
        r.send_cptr = send_cptr;
        r.cap_mode  = mode;
        r.payload_bytes = static_cast<std::uint8_t>(sizeof(T));
        std::memcpy(r.data, &val, sizeof(T));
        return r;
    }

    template <typename StatusType, typename Payload = void>
    static ServerReply from_response(StatusType status, const Payload& payload,
                                     std::uint64_t send_cptr = CPTR_NULL,
                                     IpcSendCapMode mode = IpcSendCapMode::NONE) {
        static_assert(sizeof(Payload) <= 40, "Response payload exceeds 40 bytes (data[1..5])");
        static_assert(__is_trivially_copyable(Payload), "Payload must be trivially copyable");
        ServerReply r{};
        if (mode == IpcSendCapMode::NONE && send_cptr != CPTR_NULL) {
            mode = IpcSendCapMode::COPY;
        }
        r.send_cptr = send_cptr;
        r.cap_mode  = mode;
        r.payload_bytes = static_cast<std::uint8_t>(8 + sizeof(Payload));
        r.data[0] = static_cast<std::uint64_t>(status);
        std::memcpy(&r.data[1], &payload, sizeof(Payload));
        return r;
    }

    template <typename StatusType>
    static ServerReply from_response(StatusType status, std::uint64_t send_cptr = CPTR_NULL,
                                     IpcSendCapMode mode = IpcSendCapMode::NONE) {
        ServerReply r{};
        if (mode == IpcSendCapMode::NONE && send_cptr != CPTR_NULL) {
            mode = IpcSendCapMode::COPY;
        }
        r.send_cptr = send_cptr;
        r.cap_mode  = mode;
        r.payload_bytes = 8;
        r.data[0] = static_cast<std::uint64_t>(status);
        return r;
    }
};

class ServerLoop {
private:
    EndpointHandle ep_;
    bool           accept_cap_{false};

    struct RecvSlotGuard {
        std::uint32_t slot{CSpaceSlotAllocator::INVALID_SLOT};
        ~RecvSlotGuard() {
            if (slot != CSpaceSlotAllocator::INVALID_SLOT) {
                g_slot_allocator.free(slot);
                slot = CSpaceSlotAllocator::INVALID_SLOT;
            }
        }
    };

public:
    explicit ServerLoop(EndpointHandle ep, bool accept_cap = false)
        : ep_(std::move(ep)), accept_cap_(accept_cap) {}

    template <typename Handler>
    OzError run(Handler&& handler) {
        if (!ep_.is_valid()) return OzError::InvalidCptr;

        IpcRegisterState state{};
        RecvSlotGuard slot_guard{};
        std::uint64_t recv_cptr = CPTR_NULL;

        if (accept_cap_) {
            slot_guard.slot = g_slot_allocator.allocate_one();
            if (slot_guard.slot == CSpaceSlotAllocator::INVALID_SLOT) return OzError::OutOfSlots;
            recv_cptr = encode_cptr(slot_guard.slot, 12);
        }

        auto setup_recv = [&]() {
            state = IpcRegisterState{};
            state.rax = pack_ipc_ctrl(Syscall::Recv);
            state.rdi = to_root_cptr(ep_.cptr());
            state.r13 = recv_cptr;
        };

        setup_recv();
        bool in_reply_recv = false;

        while (true) {
            sys_invoke_ipc_regs(&state);
            if (static_cast<std::int64_t>(state.rax) < 0) {
                std::int64_t raw_err = static_cast<std::int64_t>(state.rax);
                if (!in_reply_recv || is_reply_completed_error(raw_err)) {
                    // Phase 2 failure (or standalone Recv): SchedNode already returned; recover occupied recv slot only
                    int unwrapped = unwrap_recv_phase_error(raw_err);
                    auto err = to_oz_error(unwrapped);
                    if (accept_cap_ && (unwrapped == SYS_ERR_BUSY || unwrapped == SYS_ERR_INVALID_CPTR)) {
                        // Do not free() occupied slot so allocator advances to a clean slot
                        slot_guard.slot = g_slot_allocator.allocate_one();
                        if (slot_guard.slot == CSpaceSlotAllocator::INVALID_SLOT) {
                            return OzError::OutOfSlots;
                        }
                        recv_cptr = encode_cptr(slot_guard.slot, 12);
                        setup_recv();
                        in_reply_recv = false;
                        continue;
                    }
                    return err;
                }
                // Phase 1 failure: borrowed SchedNode still held; retry ReplyRecv without cap to release client
                state = IpcRegisterState{};
                state.rax = pack_ipc_ctrl(Syscall::ReplyRecv, false, IpcSendCapMode::NONE);
                state.rdi = to_root_cptr(ep_.cptr());
                state.rsi = static_cast<std::uint64_t>(raw_err);
                state.r13 = recv_cptr;
                in_reply_recv = false; // If next fails, avoid infinite Phase 1 retry loop
                continue;
            }

            ServerContext ctx{};
            ctx.cmd = state.rsi;
            ctx.data[0] = state.rdx;
            ctx.data[1] = state.r10;
            ctx.data[2] = state.r8;
            ctx.data[3] = state.r9;
            ctx.data[4] = state.r12;
            ctx.badge = state.rdi;

            if (accept_cap_) {
                if ((state.rax & IPC_FLAG_ATTACH_CAP) != 0) {
                    ctx.received_cap = CapHandle::own_root_slot(slot_guard.slot);
                    slot_guard.slot = CSpaceSlotAllocator::INVALID_SLOT;
                }
                if (slot_guard.slot == CSpaceSlotAllocator::INVALID_SLOT) {
                    slot_guard.slot = g_slot_allocator.allocate_one();
                    if (slot_guard.slot == CSpaceSlotAllocator::INVALID_SLOT) {
                        return OzError::OutOfSlots;
                    }
                    recv_cptr = encode_cptr(slot_guard.slot, 12);
                }
            }

            ServerReply reply_msg = handler(ctx);

            IpcSendCapMode eff_mode = reply_msg.cap_mode;
            if (eff_mode == IpcSendCapMode::NONE && reply_msg.send_cptr != CPTR_NULL) {
                eff_mode = IpcSendCapMode::COPY;
            }
            if (eff_mode != IpcSendCapMode::NONE && reply_msg.payload_bytes > 40) {
                IpcRegisterState err_reply{};
                err_reply.rax = pack_ipc_ctrl(Syscall::Reply, false, IpcSendCapMode::NONE);
                err_reply.rsi = static_cast<std::uint64_t>(SYS_ERR_INVALID);
                sys_invoke_ipc_regs(&err_reply);
                return OzError::BufferTooSmall;
            }
            state.rax = pack_ipc_ctrl(Syscall::ReplyRecv, false, eff_mode);
            state.rdi = to_root_cptr(ep_.cptr());
            state.rsi = reply_msg.data[0];
            state.rdx = reply_msg.data[1];
            state.r10 = reply_msg.data[2];
            state.r8  = reply_msg.data[3];
            state.r9  = reply_msg.data[4];
            state.r12 = (eff_mode != IpcSendCapMode::NONE)
                ? ((reply_msg.send_cptr != CPTR_NULL) ? to_root_cptr(reply_msg.send_cptr) : CPTR_NULL)
                : reply_msg.data[5];
            state.r13 = recv_cptr;
            in_reply_recv = true;
        }
    }
};

// ============================================================================
// パターン B: 共有バッファ型バルク転送 (High-throughput Bulk I/O)
// ============================================================================

class SharedBufferSession {
private:
    CapHandle    buffer_cap_{}; // 単一 Frame または Frame 群を格納した Sub-CNode
    void*        vaddr_{nullptr};
    std::size_t  size_bytes_{0};
    std::size_t  page_count_{0};
    bool         is_bundle_{false};

public:
    SharedBufferSession() = default;
    ~SharedBufferSession() {
        release();
    }

    SharedBufferSession(const SharedBufferSession&) = delete;
    SharedBufferSession& operator=(const SharedBufferSession&) = delete;
    SharedBufferSession(SharedBufferSession&& other) noexcept = default;
    SharedBufferSession& operator=(SharedBufferSession&& other) noexcept = default;

    Result<void> create(RamHandle& ram, std::uint64_t target_vaddr, std::size_t size_bytes = 4096) {
        release();

        if (!ram.is_valid()) {
            return OzError::InvalidCptr;
        }

        size_bytes_ = size_bytes;
        page_count_ = (size_bytes + 4095) / 4096;
        if (page_count_ == 0) page_count_ = 1;

        auto retype_res = ram.retype(CapType::Frame, page_count_);
        if (!retype_res.is_ok()) return retype_res.error();
        buffer_cap_ = std::move(retype_res.value());
        is_bundle_ = false;

        int map_res = sys_vspace_map_with_pagetables_cptr(
            CAP_SELF_VSPACE,
            ram.cptr(),
            buffer_cap_.cptr(),
            target_vaddr,
            PTE_USER_RW,
            page_count_ * 4096
        );
        if (map_res != 0) {
            buffer_cap_.reset();
            return OzError::SystemError;
        }

        vaddr_ = reinterpret_cast<void*>(target_vaddr);
        return OzError::Success;
    }

    std::uint64_t get_cptr() const {
        return buffer_cap_.is_valid() ? buffer_cap_.cptr() : CPTR_NULL;
    }

    void*        get_ptr() const { return vaddr_; }
    std::size_t  get_size() const { return size_bytes_; }
    std::size_t  get_page_count() const { return page_count_; }
    bool         is_bundle() const { return is_bundle_; }

    void release() {
        if (vaddr_ != nullptr && buffer_cap_.is_valid()) {
            sys_vspace_unmap_range(CAP_SELF_VSPACE, reinterpret_cast<std::uint64_t>(vaddr_), page_count_ * 4096);
        }
        buffer_cap_.reset();
        vaddr_ = nullptr;
        size_bytes_ = 0;
        page_count_ = 0;
        is_bundle_ = false;
    }
};

class BorrowedSharedBufferSession {
private:
    CapHandle    buffer_cap_{};
    void*        vaddr_{nullptr};
    std::size_t  size_bytes_{0};
    std::size_t  page_count_{0};
    bool         is_bundle_{false};

public:
    BorrowedSharedBufferSession() = default;
    ~BorrowedSharedBufferSession() {
        release();
    }

    BorrowedSharedBufferSession(const BorrowedSharedBufferSession&) = delete;
    BorrowedSharedBufferSession& operator=(const BorrowedSharedBufferSession&) = delete;
    BorrowedSharedBufferSession(BorrowedSharedBufferSession&&) noexcept = default;
    BorrowedSharedBufferSession& operator=(BorrowedSharedBufferSession&&) noexcept = default;

    Result<void> attach(CapHandle cap, std::uint64_t target_vaddr, std::size_t size_bytes, bool is_bundle = false) {
        release();
        if (!cap.is_valid()) return OzError::InvalidCptr;

        buffer_cap_ = std::move(cap);
        size_bytes_ = size_bytes;
        page_count_ = (size_bytes + 4095) / 4096;
        if (page_count_ == 0) page_count_ = 1;
        is_bundle_ = is_bundle;

        int map_res = sys_vspace_map_with_pagetables_cptr(
            CAP_SELF_VSPACE,
            encode_cptr(CAP_RAM, 12),
            buffer_cap_.cptr(),
            target_vaddr,
            PTE_USER_RW,
            page_count_ * 4096
        );
        if (map_res != 0) {
            buffer_cap_.reset();
            return OzError::SystemError;
        }

        vaddr_ = reinterpret_cast<void*>(target_vaddr);
        return OzError::Success;
    }

    void*        get_ptr() const { return vaddr_; }
    std::size_t  get_size() const { return size_bytes_; }
    bool         is_valid() const { return vaddr_ != nullptr; }

    void release() {
        if (vaddr_ != nullptr && buffer_cap_.is_valid()) {
            sys_vspace_unmap_range(CAP_SELF_VSPACE, reinterpret_cast<std::uint64_t>(vaddr_), page_count_ * 4096);
        }
        buffer_cap_.reset();
        vaddr_ = nullptr;
        size_bytes_ = 0;
        page_count_ = 0;
        is_bundle_ = false;
    }
};

// ============================================================================
// パターン C: 非同期ストリーム & イベントリング (Realtime Events)
// ============================================================================

enum class NotifyMode {
    Always,       // 毎回の push で常に Signal 送信
    OnEmptyOnly,  // キューが空の状態から 1 件目を投入した時のみ Signal
    None,         // 通知なし (ポーリング専用)
};

template <typename T, std::size_t Capacity>
struct SpscRingStorage {
    static_assert((Capacity & (Capacity - 1)) == 0, "Capacity must be power of 2");
    static_assert(std::atomic<std::uint32_t>::is_always_lock_free, "std::atomic<uint32_t> must be lock-free");

    alignas(64) std::atomic<std::uint32_t> head{0};
    alignas(64) std::atomic<std::uint32_t> tail{0};
    alignas(64) T buffer[Capacity];
};

template <typename T, std::size_t Capacity>
class SpscRingBuffer {
private:
    SpscRingStorage<T, Capacity>* storage_{nullptr};
    std::uint64_t notif_cptr_{0};

public:
    constexpr SpscRingBuffer() = default;
    explicit SpscRingBuffer(SpscRingStorage<T, Capacity>* storage, std::uint64_t notif_cptr = 0)
        : storage_(storage), notif_cptr_(notif_cptr) {}

    void bind_storage(SpscRingStorage<T, Capacity>* storage) { storage_ = storage; }
    void bind_notification(std::uint64_t notif_cptr) { notif_cptr_ = notif_cptr; }

    bool empty() const {
        if (!storage_) return true;
        return storage_->head.load(std::impl::memory_order::relaxed) == storage_->tail.load(std::impl::memory_order::relaxed);
    }

    bool full() const {
        if (!storage_) return true;
        std::uint32_t h = storage_->head.load(std::impl::memory_order::relaxed);
        std::uint32_t t = storage_->tail.load(std::impl::memory_order::relaxed);
        return (h - t) >= Capacity;
    }

    std::size_t size() const {
        if (!storage_) return 0;
        std::uint32_t h = storage_->head.load(std::impl::memory_order::relaxed);
        std::uint32_t t = storage_->tail.load(std::impl::memory_order::relaxed);
        return static_cast<std::size_t>(h - t);
    }

    constexpr std::size_t capacity() const { return Capacity; }

    Result<void> push(const T& item, NotifyMode mode = NotifyMode::OnEmptyOnly) {
        if (!storage_) return OzError::InvalidArgument;
        std::uint32_t current_head = storage_->head.load(std::impl::memory_order::relaxed);
        std::uint32_t current_tail = storage_->tail.load(std::impl::memory_order::acquire);
        
        if (current_head - current_tail >= Capacity) {
            return OzError::BufferTooSmall;
        }

        bool was_empty = (current_head == current_tail);
        storage_->buffer[current_head & (Capacity - 1)] = item;
        storage_->head.store(current_head + 1, std::impl::memory_order::release);

        if (notif_cptr_ != 0 && mode != NotifyMode::None) {
            bool should_notify = (mode == NotifyMode::Always) || was_empty;
            if (!should_notify && mode == NotifyMode::OnEmptyOnly) {
                std::uint32_t new_tail = storage_->tail.load(std::impl::memory_order::acquire);
                if (new_tail == current_head) {
                    should_notify = true;
                }
            }
            if (should_notify) {
                sys_invoke(notif_cptr_, static_cast<std::uint64_t>(SendNotificationOp::Signal), 1);
            }
        }
        return OzError::Success;
    }

    Result<T> pop() {
        if (!storage_) return OzError::InvalidArgument;
        std::uint32_t current_tail = storage_->tail.load(std::impl::memory_order::relaxed);
        std::uint32_t current_head = storage_->head.load(std::impl::memory_order::acquire);
        
        if (current_tail == current_head) {
            return OzError::NotFound;
        }
        T item = storage_->buffer[current_tail & (Capacity - 1)];
        storage_->tail.store(current_tail + 1, std::impl::memory_order::release);
        return item;
    }

    Result<T> pop_wait(std::uint64_t* out_badge = nullptr) {
        while (true) {
            auto res = pop();
            if (res.is_ok()) {
                return res;
            }
            if (notif_cptr_ == 0) {
                return OzError::InvalidCptr;
            }
            RecvNotificationHandle notif = RecvNotificationHandle::borrow(notif_cptr_);
            auto wait_res = notif.wait();
            if (!wait_res.is_ok()) {
                return wait_res.error();
            }
            if (out_badge) {
                *out_badge = wait_res.value();
            }
        }
    }
};

} // namespace oz::legacy_ipc

namespace oz::ipc {
using namespace oz::legacy_ipc;
} // namespace oz::ipc
