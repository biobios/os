#pragma once

#include <oz/ipc/ipc.hpp>
#include <oz/sys/cptr.hpp>

namespace oz::sched {

inline constexpr std::size_t CTRL_WORKER_STACK_SIZE = 16384;

void set_ctrl_endpoint(sys::CPtr ep) noexcept;
void ctrl_worker_trampoline() noexcept;
[[nodiscard]] ipc::ReplyMessage handle_control_ipc(ipc::IncomingMessage& req) noexcept;

} // namespace oz::sched
