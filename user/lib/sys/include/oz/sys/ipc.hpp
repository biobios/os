#pragma once

#include <oz/Result.hpp>
#include <oz/SyscallNumbers.hpp>
#include <oz/sys/cptr.hpp>
#include <cstdint>

namespace oz::sys {

struct Message {
    std::uint64_t  data[6]{0, 0, 0, 0, 0, 0};
    CPtr           send_cap{CPTR_NULL};
    IpcSendCapMode cap_mode{IpcSendCapMode::NONE};
};

struct Reply {
    std::uint64_t data[6]{0, 0, 0, 0, 0, 0};
    bool          has_cap{false};
};

struct Incoming {
    std::uint64_t badge{0};
    std::uint64_t data[6]{0, 0, 0, 0, 0, 0};
    bool          has_cap{false};
};

[[nodiscard]] Result<Reply> call(CPtr target,
                                 const Message& msg,
                                 CPtr recv_slot = CPTR_NULL,
                                 bool nonblock = false) noexcept;

[[nodiscard]] Result<Incoming> recv(CPtr ep,
                                    CPtr recv_slot = CPTR_NULL,
                                    bool nonblock = false) noexcept;

[[nodiscard]] Result<void> reply(const Message& msg) noexcept;

[[nodiscard]] Result<Incoming> reply_recv(CPtr ep,
                                          const Message& reply_msg,
                                          CPtr recv_slot = CPTR_NULL,
                                          bool nonblock = false,
                                          bool* out_reply_completed = nullptr) noexcept;

} // namespace oz::sys
