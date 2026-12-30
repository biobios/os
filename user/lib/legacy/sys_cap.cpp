#include "syscall.hpp"
#include "detail/invoke_helpers.hpp"
#include "handle/cnode_handle.hpp"

namespace oz {

std::int64_t sys_cnode_identify_cptr(std::uint64_t cnode_cptr, std::uint64_t target_cptr, CapInfo* info) {
    auto res = detail::invoke_call(cnode_cptr,
                                   static_cast<std::uint64_t>(CNodeOp::Identify),
                                   target_cptr);
    std::int64_t st = detail::unpack_status(res);
    if (st != 0) return st;
    if (info) {
        info->type      = static_cast<std::uint8_t>(res.rdx & 0xFFULL);
        info->level     = static_cast<std::uint8_t>((res.rdx >> 8) & 0xFFULL);
        info->is_mapped = static_cast<std::uint8_t>((res.rdx >> 16) & 0xFFULL);
        info->padding   = 0;
        info->rights    = static_cast<std::uint32_t>((res.rdx >> 32) & 0xFFFFFFFFULL);
        info->size      = res.r10;
    }
    return 0;
}

std::int64_t sys_cnode_write_cptr(std::uint64_t cnode_cptr, const char* buf, std::size_t len) {
    if (!buf || len == 0) {
        return detail::invoke_status(cnode_cptr, static_cast<std::uint64_t>(CNodeOp::Write), 0);
    }
    std::size_t offset = 0;
    while (offset < len) {
        std::size_t chunk = (len - offset > 32) ? 32 : (len - offset);
        std::uint64_t w[4] = {0, 0, 0, 0};
        for (std::size_t i = 0; i < chunk; ++i) {
            std::uint64_t byte = static_cast<std::uint8_t>(buf[offset + i]);
            w[i / 8] |= (byte << ((i % 8) * 8));
        }
        auto res = detail::invoke_call(cnode_cptr,
                                       static_cast<std::uint64_t>(CNodeOp::Write),
                                       chunk,
                                       w[0], w[1], w[2], w[3],
                                       0);
        std::int64_t st = detail::unpack_status(res);
        if (st < 0) return st;
        offset += chunk;
    }
    return 0;
}

extern "C" {

std::size_t sys_write(const char* str) {
    if (!str) return 0;
    sys_debug_print(str);
    return 0;
}

int sys_cap_identify(std::uint32_t cap_id, CapInfo* info) {
    return static_cast<int>(sys_cnode_identify_cptr(CPTR_ROOT, detail::root_slot_cptr(cap_id), info));
}

int sys_debug_write(const char* buf, std::size_t len) {
    if (!buf || len == 0) return 0;
    return static_cast<int>(sys_cnode_write_cptr(CPTR_ROOT, buf, len));
}

void sys_debug_print(const char* str) {
    if (!str) return;
    std::size_t len = 0;
    while (str[len] != '\0') ++len;
    sys_debug_write(str, len);
}

int sys_cap_mint(std::uint32_t target_cspace, std::uint32_t target_slot, std::uint32_t src_cap, std::uint32_t new_rights, std::uint64_t badge, std::uint8_t child_size_bits, std::uint64_t badge_hi) {
    std::uint64_t dest_cptr = detail::make_target_cptr(target_cspace, target_slot, child_size_bits);
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID;
    return static_cast<int>(sys_invoke(CPTR_ROOT, static_cast<std::uint64_t>(CNodeOp::Mint), dest_cptr, detail::root_slot_cptr(src_cap), new_rights, badge, badge_hi));
}

int sys_cap_revoke(std::uint32_t cap_id) {
    return static_cast<int>(CNodeHandle::root().revoke(detail::root_slot_cptr(cap_id)));
}

int sys_cap_delete(std::uint32_t cap_id) {
    int res = static_cast<int>(CNodeHandle::root().delete_slot(detail::root_slot_cptr(cap_id)));
    if (res == 0 && cap_id < CSpaceSlotAllocator::MAX_SLOTS) {
        g_slot_allocator.free(cap_id);
    }
    return res;
}

int sys_cnode_derive(std::uint32_t cnode, std::uint32_t src_cap, std::uint32_t dest_slot, std::uint32_t rights) {
    std::uint64_t cn_cptr = (cnode == 0 || cnode == CAP_SELF_CSPACE) ? CPTR_ROOT : detail::root_slot_cptr(cnode);
    return static_cast<int>(CNodeHandle::borrow(cn_cptr).derive_slot(
        detail::root_slot_cptr(src_cap), detail::root_slot_cptr(dest_slot), rights));
}

int sys_cap_derive(std::uint32_t receiver, std::uint32_t parent_cap, std::uint32_t dest_slot, std::uint32_t rights, std::uint64_t badge, std::uint64_t badge_hi) {
    bool is_self = (parent_cap == 0 || parent_cap == receiver);
    IpcSendCapMode mode = is_self ? IpcSendCapMode::NONE : IpcSendCapMode::COPY_REVOKE;
    std::uint64_t send_cptr = is_self ? 0 : detail::root_slot_cptr(parent_cap);
    return static_cast<int>(detail::invoke_derive_out(detail::root_slot_cptr(receiver),
                                                      static_cast<std::uint64_t>(GENERIC_OP_DERIVE),
                                                      detail::root_slot_cptr(dest_slot),
                                                      rights,
                                                      badge,
                                                      badge_hi, 0,
                                                      send_cptr,
                                                      mode));
}

int sys_cspace_cap_insert(std::uint32_t cspace_cap, std::uint32_t target_slot,
                          std::uint32_t src_cap, std::uint32_t rights, std::uint8_t child_size_bits) {
    std::uint64_t dest_cptr = detail::make_target_cptr(cspace_cap, target_slot, child_size_bits);
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID;
    return static_cast<int>(CNodeHandle::root().copy(dest_cptr, detail::root_slot_cptr(src_cap), rights));
}

int sys_cap_copy(std::uint32_t dest_slot, std::uint32_t src_slot, std::uint32_t rights) {
    return static_cast<int>(CNodeHandle::root().copy(detail::root_slot_cptr(dest_slot), detail::root_slot_cptr(src_slot), rights));
}

} // extern "C"

} // namespace oz
