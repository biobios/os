#pragma once

#include <oz/Result.hpp>
#include <oz/SyscallNumbers.hpp>
#include <oz/rt/owned_cptr.hpp>
#include <oz/rt/root_cspace.hpp>
#include <oz/sys/cptr.hpp>
#include <oz/sys/ipc.hpp>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <utility>

namespace oz::ipc {

inline constexpr std::size_t MAX_INLINE_WORDS = 6;
inline constexpr std::size_t MAX_INLINE_BYTES = MAX_INLINE_WORDS * sizeof(std::uint64_t);
inline constexpr std::size_t MAX_CAP_INLINE_WORDS = 5;
inline constexpr std::size_t MAX_CAP_INLINE_BYTES = MAX_CAP_INLINE_WORDS * sizeof(std::uint64_t);

template <typename T>
concept InlinePayload = !std::is_void_v<T> && __is_trivially_copyable(T) &&
                        (sizeof(T) <= MAX_INLINE_BYTES);

template <typename T>
concept CapInlinePayload = !std::is_void_v<T> && __is_trivially_copyable(T) &&
                           (sizeof(T) <= MAX_CAP_INLINE_BYTES);

// ============================================================================
// Protocol-agnostic pack / unpack helpers (no forced header or badge layout)
// ============================================================================

template <InlinePayload T>
[[nodiscard]] inline sys::Message pack(const T& payload) noexcept {
    sys::Message msg{};
    std::memcpy(msg.data, &payload, sizeof(T));
    return msg;
}

template <CapInlinePayload T>
[[nodiscard]] inline sys::Message pack_with_cap(
    const T& payload,
    sys::CPtr send_cap,
    IpcSendCapMode cap_mode = IpcSendCapMode::COPY) noexcept {
    sys::Message msg{};
    std::memcpy(msg.data, &payload, sizeof(T));
    msg.send_cap = send_cap;
    msg.cap_mode = cap_mode;
    return msg;
}

[[nodiscard]] inline sys::Message pack_cap_only(
    sys::CPtr send_cap,
    IpcSendCapMode cap_mode = IpcSendCapMode::COPY) noexcept {
    sys::Message msg{};
    msg.send_cap = send_cap;
    msg.cap_mode = cap_mode;
    return msg;
}

template <InlinePayload T>
    requires std::default_initializable<T>
[[nodiscard]] inline T unpack(const std::uint64_t (&words)[MAX_INLINE_WORDS]) noexcept {
    T out{};
    std::memcpy(&out, words, sizeof(T));
    return out;
}

template <InlinePayload T>
    requires std::default_initializable<T>
[[nodiscard]] inline T unpack(const sys::Message& msg) noexcept {
    return unpack<T>(msg.data);
}

template <InlinePayload T>
    requires std::default_initializable<T>
[[nodiscard]] inline T unpack(const sys::Reply& reply) noexcept {
    return unpack<T>(reply.data);
}

template <InlinePayload T>
    requires std::default_initializable<T>
[[nodiscard]] inline T unpack(const sys::Incoming& inc) noexcept {
    return unpack<T>(inc.data);
}

template <InlinePayload T>
    requires std::default_initializable<T>
[[nodiscard]] inline Result<T> try_unpack(const sys::Reply& reply) noexcept {
    if (reply.has_cap && sizeof(T) > MAX_CAP_INLINE_BYTES) {
        return OzError::BufferTooSmall;
    }
    return unpack<T>(reply.data);
}

template <InlinePayload T>
    requires std::default_initializable<T>
[[nodiscard]] inline Result<T> try_unpack(const sys::Incoming& inc) noexcept {
    if (inc.has_cap && sizeof(T) > MAX_CAP_INLINE_BYTES) {
        return OzError::BufferTooSmall;
    }
    return unpack<T>(inc.data);
}

template <InlinePayload T>
    requires std::default_initializable<T>
[[nodiscard]] inline Result<T> try_unpack(const sys::Message& msg) noexcept {
    if (msg.cap_mode != IpcSendCapMode::NONE && sizeof(T) > MAX_CAP_INLINE_BYTES) {
        return OzError::BufferTooSmall;
    }
    return unpack<T>(msg.data);
}

// ============================================================================
// Thin RAII client call helpers
// ============================================================================

struct CallReply {
    std::uint64_t data[MAX_INLINE_WORDS]{0, 0, 0, 0, 0, 0};
    rt::OwnedCPtr received_cap{};

    [[nodiscard]] bool has_cap() const noexcept { return received_cap.is_valid(); }

    template <InlinePayload T>
        requires std::default_initializable<T>
    [[nodiscard]] T unpack() const noexcept {
        return oz::ipc::unpack<T>(data);
    }

    template <InlinePayload T>
        requires std::default_initializable<T>
    [[nodiscard]] Result<T> try_unpack() const noexcept {
        if (has_cap() && sizeof(T) > MAX_CAP_INLINE_BYTES) {
            return OzError::BufferTooSmall;
        }
        return oz::ipc::unpack<T>(data);
    }
};
static_assert(sizeof(CallReply) == 56);

template <InlinePayload Resp>
    requires std::default_initializable<Resp>
struct TypedCallReply {
    rt::OwnedCPtr received_cap{};
    Resp          payload{};

    [[nodiscard]] bool has_cap() const noexcept { return received_cap.is_valid(); }
};

[[nodiscard]] inline Result<sys::Reply> call(sys::CPtr target,
                                             const sys::Message& msg,
                                             bool nonblock = false) noexcept {
    return sys::call(target, msg, sys::CPTR_NULL, nonblock);
}

template <InlinePayload Resp>
    requires std::default_initializable<Resp>
[[nodiscard]] inline Result<Resp> call(sys::CPtr target,
                                       const sys::Message& msg,
                                       bool nonblock = false) noexcept {
    auto rep = sys::call(target, msg, sys::CPTR_NULL, nonblock);
    if (!rep.is_ok()) {
        return rep.error();
    }
    return try_unpack<Resp>(rep.value());
}

[[nodiscard]] inline Result<CallReply> call_recv_cap(sys::CPtr target,
                                                     const sys::Message& msg,
                                                     bool nonblock = false) noexcept {
    if (target.is_null()) {
        return OzError::InvalidCptr;
    }

    auto slot_res = rt::RootCSpace::alloc();
    if (!slot_res.is_ok()) {
        return slot_res.error();
    }

    rt::OwnedCPtr recv_slot = std::move(slot_res.value());
    auto rep = sys::call(target, msg, recv_slot.cptr(), nonblock);
    if (!rep.is_ok()) {
        if (rep.error() == OzError::AlreadyExists) {
            // Preserve unexpectedly occupied foreign slot rather than deleting it.
            (void)recv_slot.release();
        }
        return rep.error();
    }

    CallReply out{};
    std::memcpy(out.data, rep.value().data, sizeof(out.data));
    if (rep.value().has_cap) {
        out.received_cap = std::move(recv_slot);
    }
    return out;
}

template <InlinePayload Resp>
    requires std::default_initializable<Resp>
[[nodiscard]] inline Result<TypedCallReply<Resp>> call_recv_cap(sys::CPtr target,
                                                                const sys::Message& msg,
                                                                bool nonblock = false) noexcept {
    auto raw_res = call_recv_cap(target, msg, nonblock);
    if (!raw_res.is_ok()) {
        return raw_res.error();
    }

    CallReply raw = std::move(raw_res.value());
    auto unpacked = raw.try_unpack<Resp>();
    if (!unpacked.is_ok()) {
        return unpacked.error();
    }

    return TypedCallReply<Resp>{
        .received_cap = std::move(raw.received_cap),
        .payload      = unpacked.value(),
    };
}

} // namespace oz::ipc
