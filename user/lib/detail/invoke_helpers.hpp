#pragma once

#include <oz/Result.hpp>
#include "syscall.hpp"
#include <cstdint>
#include <utility>

namespace oz::detail {

inline constexpr std::uint64_t root_slot_cptr(std::uint32_t slot) noexcept {
    if (slot == INVALID_CAP_ID) return CPTR_NULL;
    if (slot < (1U << 12)) return encode_cptr(slot, 12);
    return static_cast<std::uint64_t>(slot);
}

inline constexpr std::uint64_t optional_slot_cptr(std::uint32_t slot) noexcept {
    if (slot == 0 || slot == INVALID_CAP_ID) return CPTR_NULL;
    return root_slot_cptr(slot);
}

inline constexpr std::uint64_t frame_cap_to_cptr(std::uint64_t cap) noexcept {
    if (cap == INVALID_CAP_ID) return CPTR_NULL;
    if (cap < (1ULL << 12)) return encode_cptr(cap, 12);
    return cap;
}

inline constexpr std::uint64_t make_target_cptr(std::uint32_t target_cspace,
                                                std::uint32_t target_slot,
                                                std::uint8_t child_size_bits = 12) noexcept {
    if (target_cspace == 0 || target_cspace == CAP_SELF_CSPACE) {
        return root_slot_cptr(target_slot);
    }
    return compose_cptr(root_slot_cptr(target_cspace), target_slot, child_size_bits);
}

inline constexpr std::int64_t unpack_status(const SysInvokeResult& res) noexcept {
    return res.code < 0 ? res.code : static_cast<std::int64_t>(res.rsi);
}

inline constexpr Result<void> to_result(std::int64_t status) noexcept {
    return status == 0 ? Result<void>() : to_oz_error(status);
}

inline SysInvokeResult invoke_call(std::uint64_t target_cptr, std::uint64_t op,
                                   std::uint64_t a0 = 0, std::uint64_t a1 = 0,
                                   std::uint64_t a2 = 0, std::uint64_t a3 = 0,
                                   std::uint64_t a4_or_src = 0, std::uint64_t dest = 0,
                                   IpcSendCapMode mode = IpcSendCapMode::NONE) noexcept {
    return sys_invoke_ipc(pack_ipc_ctrl(Syscall::Call, false, mode),
                          target_cptr, op, a0, a1, a2, a3, a4_or_src, dest);
}

inline std::int64_t invoke_status(std::uint64_t target_cptr, std::uint64_t op,
                                  std::uint64_t a0 = 0, std::uint64_t a1 = 0,
                                  std::uint64_t a2 = 0, std::uint64_t a3 = 0) noexcept {
    return unpack_status(invoke_call(target_cptr, op, a0, a1, a2, a3));
}

inline std::int64_t invoke_send_cap(std::uint64_t target_cptr, std::uint64_t op,
                                    std::uint64_t cap_cptr,
                                    std::uint64_t a0 = 0, std::uint64_t a1 = 0,
                                    std::uint64_t a2 = 0, std::uint64_t a3 = 0,
                                    IpcSendCapMode mode = IpcSendCapMode::COPY) noexcept {
    return unpack_status(invoke_call(target_cptr, op, a0, a1, a2, a3,
                                     to_root_cptr(cap_cptr), 0, mode));
}

inline std::int64_t invoke_bind_cap(std::uint64_t target_cptr, std::uint64_t op,
                                    std::uint64_t cap_cptr,
                                    std::uint64_t a0 = 0, std::uint64_t a1 = 0,
                                    std::uint64_t a2 = 0, std::uint64_t a3 = 0) noexcept {
    bool bind = (cap_cptr != CPTR_NULL && cap_cptr != INVALID_CAP_ID);
    auto mode = bind ? IpcSendCapMode::COPY : IpcSendCapMode::NONE;
    return unpack_status(invoke_call(target_cptr, op, a0, a1, a2, a3,
                                     bind ? to_root_cptr(cap_cptr) : 0, 0, mode));
}

inline std::int64_t invoke_derive_out(std::uint64_t target_cptr, std::uint64_t op,
                                      std::uint64_t dest_cptr,
                                      std::uint64_t a0 = 0, std::uint64_t a1 = 0,
                                      std::uint64_t a2 = 0, std::uint64_t a3 = 0,
                                      std::uint64_t src_cptr = 0,
                                      IpcSendCapMode mode = IpcSendCapMode::NONE) noexcept {
    std::uint64_t norm_src = (src_cptr != CPTR_NULL) ? to_root_cptr(src_cptr) : CPTR_NULL;
    std::uint64_t norm_dest = (dest_cptr != CPTR_NULL) ? to_root_cptr(dest_cptr) : CPTR_NULL;
    return unpack_status(invoke_call(target_cptr, op, a0, a1, a2, a3, norm_src, norm_dest, mode));
}

inline Result<void> invoke_result(std::uint64_t target_cptr, std::uint64_t op,
                                  std::uint64_t a0 = 0, std::uint64_t a1 = 0,
                                  std::uint64_t a2 = 0, std::uint64_t a3 = 0) noexcept {
    return to_result(invoke_status(target_cptr, op, a0, a1, a2, a3));
}

template <typename HandleT, typename Fn>
inline Result<HandleT> alloc_root_handle(Fn&& invoke_fn) {
    std::uint32_t slot = g_slot_allocator.allocate_one();
    if (slot == CSpaceSlotAllocator::INVALID_SLOT) {
        return OzError::OutOfSlots;
    }
    std::int64_t res = std::forward<Fn>(invoke_fn)(encode_cptr(slot, 12));
    if (res != 0) {
        g_slot_allocator.free(slot);
        return to_oz_error(res);
    }
    return HandleT::own_root_slot(slot);
}

} // namespace oz::detail
