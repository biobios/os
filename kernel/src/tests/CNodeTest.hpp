#pragma once

#include "core/cap/CNode.hpp"
#include "utils/utils.hpp"
#include <cstdint>

namespace oz {

inline int test_cnode_and_slotref_algorithms() {
    // 1. Basic CNode sizing
    static_assert(sizeof(CNode) == 32, "CNode header must be exactly 32 bytes");
    static_assert(alignof(CNode) == 8, "CNode must be 8-byte aligned");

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

    // 3. resolve_cslot permission & slot rights verification
    alignas(64) std::uint8_t root_slots_buf[16 * sizeof(CapSlot)];
    CNode root_cnode_obj(4, reinterpret_cast<CapSlot*>(root_slots_buf));
    CNode* root_cnode = &root_cnode_obj;

    CapSlot root_slot;
    constexpr CapRights cnode_rw = CapRights::for_cnode(
        SlotRights::NONE, CommRights::NONE,
        ObjectRights::CNode::LOOKUP | ObjectRights::CNode::INSERT | ObjectRights::CNode::REMOVE);
    root_slot.emplace_data<CNodeData>(nullptr, cnode_rw, retain_embedded(root_cnode));

    // Initialize slot 7 in root_cnode
    CapSlot* s7 = root_cnode->getSlot(7);
    s7->emplace_data<FrameData>(
        nullptr,
        CapRights::for_frame(SlotRights::NONE, CommRights::NONE,
                             ObjectRights::Memory::READ | ObjectRights::Memory::WRITE),
        0x50000000u, 1u);

    std::uint64_t target_cptr = encode_cptr(7, 4);

    ResolvedSlot res = resolve_cslot(root_slot, target_cptr);
    if (res.error != 0) return 4;
    if (res.parent_cnode != root_cnode || res.slot != s7) return 5;
    if (!res.parent_rights.has_object(ObjectRights::CNode::INSERT)) return 5;
    if (res.parent_rights.has(SlotRights::REVOKE)) return 6;
    if (!res.slot->rights().has_object(ObjectRights::Memory::READ)) return 7;
    if (res.slot->rights().has(SlotRights::DUPLICATE)) return 7;

    return 0;
}

} // namespace oz
