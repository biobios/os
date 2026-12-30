#pragma once

#include <oz/ipc/codec.hpp>
#include <concepts>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <utility>

namespace oz::ipc {

struct IncomingMessage {
    std::uint64_t badge{0};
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
static_assert(sizeof(IncomingMessage) == 64);

struct ReplyMessage {
    sys::Message  msg{};
    rt::OwnedCPtr owned_cap{};
    bool          stop_loop{false};

    [[nodiscard]] static ReplyMessage empty(bool stop = false) noexcept {
        ReplyMessage r{};
        r.stop_loop = stop;
        return r;
    }

    [[nodiscard]] static ReplyMessage from_message(const sys::Message& m,
                                                   bool stop = false) noexcept {
        ReplyMessage r{};
        r.msg = m;
        r.stop_loop = stop;
        return r;
    }

    template <InlinePayload T>
    [[nodiscard]] static ReplyMessage from_payload(const T& payload,
                                                   bool stop = false) noexcept {
        ReplyMessage r{};
        r.msg = pack(payload);
        r.stop_loop = stop;
        return r;
    }

    template <CapInlinePayload T>
    [[nodiscard]] static ReplyMessage with_borrowed_cap(
        const T& payload,
        sys::CPtr cap,
        IpcSendCapMode mode = IpcSendCapMode::COPY,
        bool stop = false) noexcept {
        ReplyMessage r{};
        r.msg = pack_with_cap(payload, cap, mode);
        r.stop_loop = stop;
        return r;
    }

    template <CapInlinePayload T>
    [[nodiscard]] static ReplyMessage with_owned_cap(
        const T& payload,
        rt::OwnedCPtr cap,
        IpcSendCapMode mode = IpcSendCapMode::COPY_DELETE,
        bool stop = false) noexcept {
        ReplyMessage r{};
        r.msg = pack_with_cap(payload, cap.cptr(), mode);
        r.owned_cap = std::move(cap);
        r.stop_loop = stop;
        return r;
    }

    [[nodiscard]] static ReplyMessage cap_only_borrowed(
        sys::CPtr cap,
        IpcSendCapMode mode = IpcSendCapMode::COPY,
        bool stop = false) noexcept {
        ReplyMessage r{};
        r.msg = pack_cap_only(cap, mode);
        r.stop_loop = stop;
        return r;
    }

    [[nodiscard]] static ReplyMessage cap_only_owned(
        rt::OwnedCPtr cap,
        IpcSendCapMode mode = IpcSendCapMode::COPY_DELETE,
        bool stop = false) noexcept {
        ReplyMessage r{};
        r.msg = pack_cap_only(cap.cptr(), mode);
        r.owned_cap = std::move(cap);
        r.stop_loop = stop;
        return r;
    }
};

namespace detail {

struct RecvSlotHolder {
    rt::OwnedCPtr slot{};

    [[nodiscard]] Result<sys::CPtr> ensure() noexcept {
        if (!slot.is_valid()) {
            auto alloc_res = rt::RootCSpace::alloc();
            if (!alloc_res.is_ok()) {
                return alloc_res.error();
            }
            slot = std::move(alloc_res.value());
        }
        return slot.cptr();
    }

    [[nodiscard]] rt::OwnedCPtr take() noexcept {
        rt::OwnedCPtr out{};
        out.swap(slot);
        return out;
    }

    void abandon_occupied() noexcept {
        (void)slot.release();
    }
};

[[nodiscard]] inline sys::Message make_safe_error_reply(const sys::Message& fallback) noexcept {
    sys::Message safe = fallback;
    safe.send_cap = sys::CPTR_NULL;
    safe.cap_mode = IpcSendCapMode::NONE;
    return safe;
}

} // namespace detail

// ============================================================================
// Standalone single-step helpers (for Notification-multiplexed event loops)
// ============================================================================

[[nodiscard]] inline Result<IncomingMessage> recv(sys::CPtr ep,
                                                  bool accept_cap = false,
                                                  bool nonblock = false) noexcept {
    if (ep.is_null()) {
        return OzError::InvalidCptr;
    }

    if (!accept_cap) {
        auto res = sys::recv(ep, sys::CPTR_NULL, nonblock);
        if (!res.is_ok()) {
            return res.error();
        }
        IncomingMessage out{};
        out.badge = res.value().badge;
        std::memcpy(out.data, res.value().data, sizeof(out.data));
        return out;
    }

    detail::RecvSlotHolder holder{};
    while (true) {
        auto slot_res = holder.ensure();
        if (!slot_res.is_ok()) {
            return slot_res.error();
        }
        auto res = sys::recv(ep, slot_res.value(), nonblock);
        if (!res.is_ok()) {
            if (res.error() == OzError::AlreadyExists) {
                holder.abandon_occupied();
                continue;
            }
            return res.error();
        }
        IncomingMessage out{};
        out.badge = res.value().badge;
        std::memcpy(out.data, res.value().data, sizeof(out.data));
        if (res.value().has_cap) {
            out.received_cap = holder.take();
        }
        return out;
    }
}

[[nodiscard]] inline Result<void> reply(const sys::Message& msg) noexcept {
    return sys::reply(msg);
}

[[nodiscard]] inline Result<void> reply(ReplyMessage&& reply_msg) noexcept {
    auto res = sys::reply(reply_msg.msg);
    reply_msg.owned_cap.reset();
    return res;
}

// ============================================================================
// Minimal RAII recv-slot-managed server dispatch loop
// ============================================================================

class ServerLoop {
public:
    explicit ServerLoop(sys::CPtr ep, bool accept_cap = false) noexcept
        : ep_(ep), accept_cap_(accept_cap) {}

    [[nodiscard]] sys::CPtr endpoint() const noexcept { return ep_; }
    [[nodiscard]] bool accepts_cap() const noexcept { return accept_cap_; }

    template <typename Handler>
    [[nodiscard]] OzError run(Handler&& handler) noexcept {
        return run(std::forward<Handler>(handler),
                   [](OzError, const sys::Message&) noexcept { return sys::Message{}; });
    }

    template <typename Handler, typename ReplyErrorHandler>
    [[nodiscard]] OzError run(Handler&& handler, ReplyErrorHandler&& on_reply_error) noexcept {
        if (ep_.is_null()) {
            return OzError::InvalidCptr;
        }

        detail::RecvSlotHolder recv_holder{};
        auto ensure_recv = [&]() noexcept -> Result<sys::CPtr> {
            if (!accept_cap_) {
                return sys::CPTR_NULL;
            }
            return recv_holder.ensure();
        };

        auto do_recv = [&]() noexcept -> Result<sys::Incoming> {
            while (true) {
                auto slot_res = ensure_recv();
                if (!slot_res.is_ok()) {
                    return slot_res.error();
                }
                auto res = sys::recv(ep_, slot_res.value(), false);
                if (!res.is_ok() && accept_cap_ && res.error() == OzError::AlreadyExists) {
                    recv_holder.abandon_occupied();
                    continue;
                }
                return res;
            }
        };

        auto finish_reply_only = [&](ReplyMessage& act) noexcept -> OzError {
            auto rep_res = sys::reply(act.msg);
            if (!rep_res.is_ok()) {
                const OzError err = rep_res.error();
                const sys::Message fb = detail::make_safe_error_reply(on_reply_error(err, act.msg));
                act.owned_cap.reset();
                (void)sys::reply(fb);
                return err;
            }
            act.owned_cap.reset();
            return OzError::Success;
        };

        Result<sys::Incoming> inc_res = do_recv();
        if (!inc_res.is_ok()) {
            return inc_res.error();
        }

        while (true) {
            ReplyMessage reply_action{};
            {
                const sys::Incoming& raw = inc_res.value();
                IncomingMessage req{};
                req.badge = raw.badge;
                std::memcpy(req.data, raw.data, sizeof(req.data));
                if (accept_cap_ && raw.has_cap) {
                    req.received_cap = recv_holder.take();
                }

                using HandlerRet = std::decay_t<decltype(handler(req))>;
                if constexpr (std::is_same_v<HandlerRet, sys::Message>) {
                    reply_action = ReplyMessage::from_message(handler(req));
                } else {
                    reply_action = handler(req);
                }
            } // Destroy req (and any unconsumed received_cap) before allocating next recv slot.

            if (reply_action.stop_loop) {
                return finish_reply_only(reply_action);
            }

            auto slot_res = ensure_recv();
            if (!slot_res.is_ok()) {
                // Release current client's SchedNode before returning slot exhaustion error.
                (void)finish_reply_only(reply_action);
                return slot_res.error();
            }

            bool reply_done = false;
            inc_res = sys::reply_recv(ep_, reply_action.msg, slot_res.value(), false, &reply_done);
            if (inc_res.is_ok()) {
                reply_action.owned_cap.reset();
                continue;
            }

            if (!reply_done) {
                // Phase 1 failure: client is still blocked and its SchedNode is still held.
                const sys::Message fb = detail::make_safe_error_reply(
                    on_reply_error(inc_res.error(), reply_action.msg));
                reply_action.owned_cap.reset();
                bool fb_reply_done = false;
                inc_res = sys::reply_recv(ep_, fb, slot_res.value(), false, &fb_reply_done);
                if (inc_res.is_ok()) {
                    continue;
                }
                if (!fb_reply_done) {
                    return inc_res.error();
                }
            } else {
                reply_action.owned_cap.reset();
            }

            // Phase 2 failure: current client has already been released.
            if (accept_cap_ && inc_res.error() == OzError::AlreadyExists) {
                recv_holder.abandon_occupied();
                inc_res = do_recv();
                if (inc_res.is_ok()) {
                    continue;
                }
            }
            return inc_res.error();
        }
    }

private:
    sys::CPtr ep_{sys::CPTR_NULL};
    bool      accept_cap_{false};
};

} // namespace oz::ipc
