#pragma once

#include "cap_handle_base.hpp"
#include "detail/invoke_helpers.hpp"
#include <cstddef>
#include <cstdint>

namespace oz {

// ============================================================================
// CNodeHandle / CNode
// ============================================================================

class CNodeHandle : public CapHandleMixin<CNodeHandle> {
public:
    using CapHandleMixin<CNodeHandle>::CapHandleMixin;
    static CNodeHandle root() { return CNodeHandle(CPTR_ROOT, false); }

    static CNodeHandle create(std::uint8_t size_bits, std::uint32_t ram_cap = CAP_RAM) {
        std::uint32_t slot = sys_cnode_create(ram_cap, size_bits);
        if (slot == INVALID_CAP_ID) return CNodeHandle{};
        return CNodeHandle(encode_cptr(slot, 12), true);
    }

    std::int64_t copy(std::uint64_t dest_cptr, std::uint64_t src_cptr, std::uint32_t rights) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(CNodeOp::Copy), dest_cptr, src_cptr, rights);
    }

    std::int64_t mint(std::uint64_t dest_cptr, std::uint64_t src_cptr, std::uint32_t rights, std::uint64_t badge = 0) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(CNodeOp::Mint), dest_cptr, src_cptr, rights, badge);
    }

    std::int64_t delete_slot(std::uint64_t target_cptr) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(CNodeOp::Delete), target_cptr);
    }

    std::int64_t revoke(std::uint64_t target_cptr) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(CNodeOp::Revoke), target_cptr);
    }

    std::int64_t set_guard(std::uint64_t target_cptr, std::uint64_t guard_val, std::uint64_t guard_size) const {
        return sys_invoke(cptr_, static_cast<std::uint64_t>(CNodeOp::SetGuard), target_cptr, guard_val, guard_size);
    }

    std::int64_t derive_slot(std::uint64_t src_cptr, std::uint64_t dest_cptr, std::uint32_t rights) const {
        return detail::invoke_derive_out(cptr_,
                                         static_cast<std::uint64_t>(CNodeOp::Derive),
                                         dest_cptr,
                                         src_cptr,
                                         rights);
    }

    std::int64_t identify(std::uint64_t target_cptr, CapInfo* info) const {
        return sys_cnode_identify_cptr(cptr_, target_cptr, info);
    }

    std::int64_t write(const char* buf, std::size_t len) const {
        return sys_cnode_write_cptr(cptr_, buf, len);
    }

    std::int64_t write(const char* str) const {
        if (!str) return 0;
        std::size_t len = 0;
        while (str[len] != '\0') ++len;
        return write(str, len);
    }
};
static_assert(sizeof(CNodeHandle) == sizeof(CapHandle), "Derived handle must not add members");

using CNode = CNodeHandle;

} // namespace oz
