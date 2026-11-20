#pragma once

#include "core/CNode.hpp"
#include "core/syscall/SyscallDispatch.hpp"
#include "utils/utils.hpp"
#include <cstdint>

namespace oz {

inline int test_cnode_and_slotref_algorithms() {
    // 1. Basic CNode sizing and alignment
    static_assert(sizeof(CNode) == 64, "CNode must be exactly 64 bytes");
    static_assert(alignof(CNode) == 64, "CNode must be 64-byte aligned");

    // 2. cptr encoding/decoding
    if (encode_cptr(0, 0) != CPTR_ROOT) return 1;
    auto dec_root = decode_cptr(CPTR_ROOT);
    if (!dec_root.is_valid || !dec_root.is_root || dec_root.depth != 0) return 2;

    std::uint64_t cptr_1 = encode_cptr(10, 4);
    auto dec_1 = decode_cptr(cptr_1);
    if (!dec_1.is_valid || dec_1.is_root || dec_1.depth != 4 || dec_1.address != 10) return 3;

    // 3. SyscallArgExtractor with SlotRef
    alignas(64) std::uint8_t root_cnode_buf[sizeof(CNode) + 16 * sizeof(Capability)];
    CNode* root_cnode = new (root_cnode_buf) CNode(4);

    Capability root_slot;
    init_cnode_slot(&root_slot, root_cnode, CapRights::READ | CapRights::WRITE);

    // Initialize slot 7 in root_cnode
    Capability* s7 = root_cnode->getSlot(7);
    init_frame_slot(s7, 0x50000000, CapRights::READ | CapRights::WRITE);

    std::uint64_t target_cptr = encode_cptr(7, 4);

    // Extraction with matching rights
    auto res_ok = SyscallArgExtractor<SlotRef<CapRights::READ, CapRights::WRITE>>::extract(root_slot, target_cptr);
    if (!res_ok.ok()) return 4;
    if (res_ok.value->parent() != root_cnode || res_ok.value->slot() != s7) return 5;

    // Extraction with required parent right missing
    auto res_bad_parent = SyscallArgExtractor<SlotRef<CapRights::READ, CapRights::REVOKE>>::extract(root_slot, target_cptr);
    if (res_bad_parent.ok() || res_bad_parent.error != SYS_ERR_PERM) return 6;

    // Extraction with required slot right missing
    auto res_bad_slot = SyscallArgExtractor<SlotRef<CapRights::DUPLICATE, CapRights::WRITE>>::extract(root_slot, target_cptr);
    if (res_bad_slot.ok() || res_bad_slot.error != SYS_ERR_PERM) return 7;

    return 0;
}

} // namespace oz
