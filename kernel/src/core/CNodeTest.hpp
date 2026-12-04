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

    // 2b. compose_cptr unit tests
    // - base_cptr == CPTR_ROOT
    std::uint64_t comp_root = compose_cptr(CPTR_ROOT, 5, 12);
    if (comp_root != encode_cptr(5, 12)) return 31;

    // - base_cptr == raw slot index
    std::uint64_t comp_raw = compose_cptr(10, 7, 4, 12);
    auto dec_raw = decode_cptr(comp_raw);
    if (!dec_raw.is_valid || dec_raw.depth != 16 || dec_raw.address != ((10ULL << 4) | 7ULL)) return 32;

    // - 3-level chained compose_cptr
    std::uint64_t comp_3lvl = compose_cptr(comp_raw, 3, 3);
    auto dec_3lvl = decode_cptr(comp_3lvl);
    if (!dec_3lvl.is_valid || dec_3lvl.depth != 19 || dec_3lvl.address != (((10ULL << 4) | 7ULL) << 3 | 3ULL)) return 33;

    // - CPTR_NULL argument returns CPTR_NULL
    if (compose_cptr(CPTR_NULL, 5, 12) != CPTR_NULL) return 34;

    // - slot out of bounds returns CPTR_NULL
    if (compose_cptr(10, 16, 4) != CPTR_NULL) return 35; // 16 >= (1 << 4)
    if (compose_cptr(CPTR_ROOT, 4096, 12) != CPTR_NULL) return 36; // 4096 >= (1 << 12)

    // - invalid child_size_bits (0 or > 62)
    if (compose_cptr(10, 0, 0) != CPTR_NULL) return 37;
    if (compose_cptr(10, 0, 63) != CPTR_NULL) return 38;

    // - depth > 63 overflow protection
    std::uint64_t cptr_depth60 = encode_cptr(1, 60);
    if (compose_cptr(cptr_depth60, 5, 4) != CPTR_NULL) return 39; // 60 + 4 = 64 > 63

    // 3. SyscallArgExtractor with SlotRef
    alignas(64) std::uint8_t root_cnode_buf[sizeof(CNode) + 16 * sizeof(Capability)];
    CNode* root_cnode = new (root_cnode_buf) CNode(4);

    Capability root_slot;
    constexpr CapRights cnode_rw = CapRights::for_cnode(
        SlotRights::NONE, CommRights::NONE,
        ObjectRights::CNode::LOOKUP | ObjectRights::CNode::INSERT | ObjectRights::CNode::REMOVE);
    constexpr CapRights cnode_insert = CapRights::for_cnode(
        SlotRights::NONE, CommRights::NONE, ObjectRights::CNode::INSERT);
    init_cnode_slot(&root_slot, root_cnode, cnode_rw);

    // Initialize slot 7 in root_cnode
    Capability* s7 = root_cnode->getSlot(7);
    init_frame_slot(s7, 0x50000000, CapRights::READ | CapRights::WRITE);

    std::uint64_t target_cptr = encode_cptr(7, 4);

    // Extraction with matching rights
    auto res_ok = SyscallArgExtractor<SlotRef<CapRights::READ, cnode_insert>>::extract(root_slot, target_cptr);
    if (!res_ok.ok()) return 4;
    if (res_ok.value->parent() != root_cnode || res_ok.value->slot() != s7) return 5;

    // Extraction with required parent right missing
    auto res_bad_parent = SyscallArgExtractor<SlotRef<CapRights::READ, CapRights::REVOKE>>::extract(root_slot, target_cptr);
    if (res_bad_parent.ok() || res_bad_parent.error != SYS_ERR_PERM) return 6;

    // Extraction with required slot right missing
    auto res_bad_slot = SyscallArgExtractor<SlotRef<CapRights::DUPLICATE, cnode_insert>>::extract(root_slot, target_cptr);
    if (res_bad_slot.ok() || res_bad_slot.error != SYS_ERR_PERM) return 7;

    return 0;
}

} // namespace oz
