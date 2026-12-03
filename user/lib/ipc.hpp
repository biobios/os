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

namespace oz::ipc {

// 低レベル IPC 実行ヘルパー (レジスタ完結インラインアセンブリラッパー)
struct alignas(8) IpcRegisterState {
    std::uint64_t rax;
    std::uint64_t rdi;
    std::uint64_t rsi;
    std::uint64_t rdx;
    std::uint64_t r10;
    std::uint64_t r8;
    std::uint64_t r9;
};
static_assert(sizeof(IpcRegisterState) == 56, "IpcRegisterState must be packed 7 words (56 bytes)");

inline void sys_invoke_ipc_regs(IpcRegisterState* state) {
    register std::uint64_t r_rax __asm__("rax") = state->rax;
    register std::uint64_t r_rdi __asm__("rdi") = state->rdi;
    register std::uint64_t r_rsi __asm__("rsi") = state->rsi;
    register std::uint64_t r_rdx __asm__("rdx") = state->rdx;
    register std::uint64_t r_r10 __asm__("r10") = state->r10;
    register std::uint64_t r_r8  __asm__("r8")  = state->r8;
    register std::uint64_t r_r9  __asm__("r9")  = state->r9;

    __asm__ volatile (
        "syscall"
        : "+a"(r_rax), "+D"(r_rdi), "+S"(r_rsi), "+d"(r_rdx), "+r"(r_r10), "+r"(r_r8), "+r"(r_r9)
        :
        : "rcx", "r11", "memory"
    );

    state->rax = r_rax;
    state->rdi = r_rdi;
    state->rsi = r_rsi;
    state->rdx = r_rdx;
    state->r10 = r_r10;
    state->r8  = r_r8;
    state->r9  = r_r9;
}

// ============================================================================
// パターン A: 同期・型安全 RPC (Control Plane)
// ============================================================================

// 1. 標準 RPC 用リクエスト / レスポンス
template <typename CmdType, typename Payload = void>
struct Request {
    static_assert(sizeof(Payload) <= 32, "Payload must fit within 32 bytes register transfer (data[1..4])");
    static_assert(__is_trivially_copyable(Payload), "Payload must be trivially copyable for register transfer");
    CmdType cmd{};
    Payload payload{};
    std::uint32_t send_compact_cptr{0}; // 転送する Compact Capability (0 の場合はなし)
};

template <typename CmdType>
struct Request<CmdType, void> {
    CmdType cmd{};
    std::uint32_t send_compact_cptr{0};
};

template <typename StatusType, typename Payload = void>
struct Response {
    static_assert(sizeof(Payload) <= 32, "Payload must fit within 32 bytes register transfer (data[1..4])");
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

// 2. 40 バイトフルレジスタ転送用メッセージ
template <typename T>
struct RawMessage {
    static_assert(sizeof(T) <= 40, "Raw message must fit within 40 bytes register transfer (data[0..4])");
    static_assert(__is_trivially_copyable(T), "Raw message must be trivially copyable");
    T data{};
    std::uint32_t send_compact_cptr{0};
    std::uint64_t badge{0};
};

// 通常の同期 RPC (Capability 授受なし: 高速パス)
template <typename CmdType, typename ReqPayload, typename StatusType = std::uint64_t, typename RespPayload = void>
inline Result<Response<StatusType, RespPayload>> call(
    const EndpointHandle& dest_ep,
    const Request<CmdType, ReqPayload>& req) {

    if (!dest_ep.is_valid()) {
        return OzError::InvalidCptr;
    }

    IpcRegisterState state{};
    std::uint32_t send_cptr30 = (req.send_compact_cptr != 0) ? normalize_to_compact30(req.send_compact_cptr) : COMPACT30_CPTR_NULL;
    state.rax = pack_ipc_rax(send_cptr30, 0, Syscall::Call, false);
    state.rdi = to_root_cptr(dest_ep.cptr());
    state.rsi = static_cast<std::uint64_t>(req.cmd);
    if constexpr (!std::is_void_v<ReqPayload>) {
        std::memcpy(&state.rdx, &req.payload, sizeof(ReqPayload));
    }

    sys_invoke_ipc_regs(&state);

    if (static_cast<std::int64_t>(state.rax) < 0) {
        return to_oz_error(static_cast<std::int64_t>(state.rax));
    }

    Response<StatusType, RespPayload> resp{};
    resp.status = static_cast<StatusType>(state.rsi);
    if constexpr (!std::is_void_v<RespPayload>) {
        std::memcpy(&resp.payload, &state.rdx, sizeof(RespPayload));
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
    std::uint32_t send_cptr30 = (req.send_compact_cptr != 0) ? normalize_to_compact30(req.send_compact_cptr) : COMPACT30_CPTR_NULL;
    state.rax = pack_ipc_rax(send_cptr30, normalize_to_compact30(recv_slot), Syscall::Call, false);
    state.rdi = to_root_cptr(dest_ep.cptr());
    state.rsi = static_cast<std::uint64_t>(req.cmd);
    if constexpr (!std::is_void_v<ReqPayload>) {
        std::memcpy(&state.rdx, &req.payload, sizeof(ReqPayload));
    }

    sys_invoke_ipc_regs(&state);

    if (static_cast<std::int64_t>(state.rax) < 0) {
        g_slot_allocator.free(recv_slot);
        return to_oz_error(static_cast<std::int64_t>(state.rax));
    }

    Response<StatusType, RespPayload> resp{};
    resp.status = static_cast<StatusType>(state.rsi);
    if constexpr (!std::is_void_v<RespPayload>) {
        std::memcpy(&resp.payload, &state.rdx, sizeof(RespPayload));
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
    std::uint64_t  data[4]{0}; // rdx, r10, r8, r9 (32バイト)
    CapHandle      received_cap{};

    template <typename T>
    const T& get_payload() const {
        static_assert(sizeof(T) <= 32, "Payload exceeds 32 bytes");
        return *reinterpret_cast<const T*>(data);
    }
};

struct PageFaultMessage {
    std::uint64_t fault_vaddr; // CR2: フォールトが発生した仮想アドレス
    std::uint64_t error_code;  // #PF Error Code
    std::uint64_t fault_rip;   // RIP: フォールトを引き起こした命令アドレス
    std::uint64_t fault_rsp;   // RSP: フォールト発生時のスタックポインタ
};

struct ServerReply {
    std::uint32_t send_compact_cptr{0};
    std::uint64_t data[5]{0}; // rsi, rdx, r10, r8, r9

    template <typename T>
    static ServerReply from_raw(const T& val, std::uint32_t send_cptr = 0) {
        static_assert(sizeof(T) <= 40, "Reply data exceeds 40 bytes register transfer");
        static_assert(__is_trivially_copyable(T), "Reply data must be trivially copyable");
        ServerReply r{};
        r.send_compact_cptr = send_cptr;
        std::memcpy(r.data, &val, sizeof(T));
        return r;
    }

    template <typename StatusType, typename Payload = void>
    static ServerReply from_response(StatusType status, const Payload& payload, std::uint32_t send_cptr = 0) {
        static_assert(sizeof(Payload) <= 32, "Response payload exceeds 32 bytes (data[1..4])");
        static_assert(__is_trivially_copyable(Payload), "Payload must be trivially copyable");
        ServerReply r{};
        r.send_compact_cptr = send_cptr;
        r.data[0] = static_cast<std::uint64_t>(status);
        std::memcpy(&r.data[1], &payload, sizeof(Payload));
        return r;
    }

    template <typename StatusType>
    static ServerReply from_response(StatusType status, std::uint32_t send_cptr = 0) {
        ServerReply r{};
        r.send_compact_cptr = send_cptr;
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
        std::uint32_t recv_cptr30 = 0;

        if (accept_cap_) {
            slot_guard.slot = g_slot_allocator.allocate_one();
            if (slot_guard.slot == CSpaceSlotAllocator::INVALID_SLOT) return OzError::OutOfSlots;
            recv_cptr30 = normalize_to_compact30(slot_guard.slot);
        }

        // 初回は受信のみ (Syscall::Recv)
        state.rax = pack_ipc_rax(0, recv_cptr30, Syscall::Recv, false);
        state.rdi = to_root_cptr(ep_.cptr());

        while (true) {
            sys_invoke_ipc_regs(&state);
            if (static_cast<std::int64_t>(state.rax) < 0) {
                auto err = to_oz_error(static_cast<std::int64_t>(state.rax));
                if (err == OzError::InvalidArgument || err == OzError::PermissionDenied) {
                    state.rax = pack_ipc_rax(0, recv_cptr30, Syscall::Recv, false);
                    state.rdi = to_root_cptr(ep_.cptr());
                    continue;
                }
                return err;
            }

            ServerContext ctx{};
            ctx.cmd = state.rsi;
            std::memcpy(ctx.data, &state.rdx, sizeof(ctx.data));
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
                    recv_cptr30 = normalize_to_compact30(slot_guard.slot);
                }
            }

            ServerReply reply_msg = handler(ctx);

            std::uint32_t reply_send_cptr30 = (reply_msg.send_compact_cptr != 0)
                ? normalize_to_compact30(reply_msg.send_compact_cptr)
                : COMPACT30_CPTR_NULL;
            state.rax = pack_ipc_rax(reply_send_cptr30, recv_cptr30, Syscall::ReplyRecv, false);
            state.rdi = to_root_cptr(ep_.cptr());
            state.rsi = reply_msg.data[0];
            state.rdx = reply_msg.data[1];
            state.r10 = reply_msg.data[2];
            state.r8  = reply_msg.data[3];
            state.r9  = reply_msg.data[4];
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

    Result<void> create(UntypedHandle& untyped, std::uint64_t target_vaddr, std::size_t size_bytes = 4096) {
        release();

        if (!untyped.is_valid()) {
            return OzError::InvalidCptr;
        }

        size_bytes_ = size_bytes;
        page_count_ = (size_bytes + 4095) / 4096;

        if (page_count_ <= 1) {
            auto retype_res = untyped.retype(ObjectType::Frame, 4096);
            if (!retype_res.is_ok()) return retype_res.error();
            buffer_cap_ = std::move(retype_res.value());
            is_bundle_ = false;

            FrameHandle frame = FrameHandle::borrow(buffer_cap_.cptr());
            auto map_res = VSpaceManager::map_frame(target_vaddr, frame, PTE_USER_RW, &untyped);
            if (!map_res.is_ok()) {
                buffer_cap_.reset();
                return map_res.error();
            }
        } else {
            is_bundle_ = true;
            std::uint8_t radix_k = 0;
            while ((1ULL << radix_k) < page_count_) radix_k++;
            if (radix_k < 3) radix_k = 3;

            auto cnode_res = untyped.retype(ObjectType::CNode, radix_k);
            if (!cnode_res.is_ok()) return cnode_res.error();
            buffer_cap_ = std::move(cnode_res.value());

            for (std::size_t i = 0; i < page_count_; ++i) {
                auto f_res = untyped.retype_into_cnode(buffer_cap_, static_cast<std::uint32_t>(i), ObjectType::Frame, 4096, radix_k);
                if (!f_res.is_ok()) {
                    release();
                    return f_res.error();
                }
                FrameHandle f_handle = FrameHandle::borrow(f_res.value());
                auto map_res = VSpaceManager::map_frame(target_vaddr + i * 4096, f_handle, PTE_USER_RW, &untyped);
                if (!map_res.is_ok()) {
                    release();
                    return map_res.error();
                }
            }
        }

        vaddr_ = reinterpret_cast<void*>(target_vaddr);
        return OzError::Success;
    }

    std::uint32_t get_compact_cptr() const {
        if (!buffer_cap_.is_valid()) return 0;
        DecodedCptr decoded = decode_cptr(buffer_cap_.cptr());
        if (decoded.depth > 29) return 0;
        return encode_compact30_cptr(static_cast<std::uint32_t>(decoded.address), decoded.depth);
    }

    void*        get_ptr() const { return vaddr_; }
    std::size_t  get_size() const { return size_bytes_; }
    std::size_t  get_page_count() const { return page_count_; }
    bool         is_bundle() const { return is_bundle_; }

    void release() {
        if (vaddr_ != nullptr && buffer_cap_.is_valid()) {
            if (!is_bundle_) {
                FrameHandle frame = FrameHandle::borrow(buffer_cap_.cptr());
                VSpaceManager::unmap_frame(frame);
            } else {
                DecodedCptr root_dec = decode_cptr(buffer_cap_.cptr());
                std::uint8_t sub_depth = 0;
                while ((1ULL << sub_depth) < page_count_) sub_depth++;
                if (sub_depth < 3) sub_depth = 3;

                for (std::size_t i = 0; i < page_count_; ++i) {
                    std::uint64_t frame_cptr = encode_cptr((root_dec.address << sub_depth) | i, root_dec.depth + sub_depth);
                    FrameHandle f_handle = FrameHandle::borrow(frame_cptr);
                    VSpaceManager::unmap_frame(f_handle);
                }
            }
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

    Result<void> attach(CapHandle cap, std::uint64_t target_vaddr, std::size_t size_bytes, bool is_bundle) {
        release();
        if (!cap.is_valid()) return OzError::InvalidCptr;

        buffer_cap_ = std::move(cap);
        size_bytes_ = size_bytes;
        page_count_ = (size_bytes + 4095) / 4096;
        is_bundle_ = is_bundle;

        if (!is_bundle_) {
            FrameHandle frame = FrameHandle::borrow(buffer_cap_.cptr());
            auto res = VSpaceManager::map_frame(target_vaddr, frame, PTE_USER_RW);
            if (!res.is_ok()) {
                buffer_cap_.reset();
                return res.error();
            }
        } else {
            DecodedCptr root_dec = decode_cptr(buffer_cap_.cptr());
            std::uint8_t sub_depth = 0;
            while ((1ULL << sub_depth) < page_count_) sub_depth++;
            if (sub_depth < 3) sub_depth = 3;

            for (std::size_t i = 0; i < page_count_; ++i) {
                std::uint64_t frame_cptr = encode_cptr((root_dec.address << sub_depth) | i, root_dec.depth + sub_depth);
                FrameHandle f_handle = FrameHandle::borrow(frame_cptr);
                auto res = VSpaceManager::map_frame(target_vaddr + i * 4096, f_handle, PTE_USER_RW);
                if (!res.is_ok()) {
                    release();
                    return res.error();
                }
            }
        }

        vaddr_ = reinterpret_cast<void*>(target_vaddr);
        return OzError::Success;
    }

    void*        get_ptr() const { return vaddr_; }
    std::size_t  get_size() const { return size_bytes_; }
    bool         is_valid() const { return vaddr_ != nullptr; }

    void release() {
        if (vaddr_ != nullptr && buffer_cap_.is_valid()) {
            if (!is_bundle_) {
                FrameHandle frame = FrameHandle::borrow(buffer_cap_.cptr());
                VSpaceManager::unmap_frame(frame);
            } else {
                DecodedCptr root_dec = decode_cptr(buffer_cap_.cptr());
                std::uint8_t sub_depth = 0;
                while ((1ULL << sub_depth) < page_count_) sub_depth++;
                if (sub_depth < 3) sub_depth = 3;

                for (std::size_t i = 0; i < page_count_; ++i) {
                    std::uint64_t frame_cptr = encode_cptr((root_dec.address << sub_depth) | i, root_dec.depth + sub_depth);
                    FrameHandle f_handle = FrameHandle::borrow(frame_cptr);
                    VSpaceManager::unmap_frame(f_handle);
                }
            }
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
                sys_invoke(notif_cptr_, static_cast<std::uint64_t>(NotifOp::Signal), 1);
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
            NotificationHandle notif = NotificationHandle::borrow(notif_cptr_);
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

} // namespace oz::ipc
