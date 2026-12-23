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
    root_slot = CapSlot::create<CNodeData>(nullptr, cnode_rw, retain_embedded(root_cnode));

    // Initialize slot 7 in root_cnode
    CapSlot* s7 = root_cnode->getSlot(7);
    *s7 = CapSlot::create<FrameData>(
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

    // 4. CNode object layout and slot access
    {
        alignas(64) std::uint8_t slots_buf[16 * sizeof(CapSlot)];
        CNode cnode(4, reinterpret_cast<CapSlot*>(slots_buf));
        if (cnode.size_bits() != 4 || cnode.slot_count() != 16) return 40;
        if (!cnode.getSlot(0) || !cnode.getSlot(0)->is_null()) return 41;
        if (!cnode.getSlot(15) || !cnode.getSlot(15)->is_null()) return 42;
        if (cnode.getSlot(16) != nullptr) return 43;
    }

    // 5. resolve_cslot CPTR_ROOT bypass (defaults to CapRights::NONE, explicit when provided)
    {
        alignas(64) std::uint8_t slots_buf[16 * sizeof(CapSlot)];
        CNode cnode(4, reinterpret_cast<CapSlot*>(slots_buf));
        CapSlot rslot;
        rslot = CapSlot::create<CNodeData>(nullptr, CapRights::ALL, retain_embedded(&cnode));

        ResolvedSlot res_def = resolve_cslot(rslot, CPTR_ROOT);
        if (res_def.error != 0 || res_def.parent_cnode != nullptr ||
            res_def.slot != &rslot || res_def.parent_rights != CapRights::NONE) return 45;

        ResolvedSlot res_exp = resolve_cslot(rslot, CPTR_ROOT, CapRights::ALL);
        if (res_exp.error != 0 || res_exp.parent_cnode != nullptr ||
            res_exp.slot != &rslot || res_exp.parent_rights != CapRights::ALL) return 46;
    }

    // 6. resolve_cslot single-level lookup & invalid depth
    {
        alignas(64) std::uint8_t slots_buf[16 * sizeof(CapSlot)];
        CNode cnode(4, reinterpret_cast<CapSlot*>(slots_buf));
        CapSlot rslot;
        rslot = CapSlot::create<CNodeData>(nullptr, CapRights::ALL, retain_embedded(&cnode));

        CapSlot* s5 = cnode.getSlot(5);
        *s5 = CapSlot::create<FrameData>(
            nullptr,
            CapRights::for_frame(SlotRights::NONE, CommRights::NONE,
                                 ObjectRights::Memory::READ | ObjectRights::Memory::WRITE),
            0x10000u, 1u);

        ResolvedSlot r_ok = resolve_cslot(rslot, encode_cptr(5, 4));
        if (r_ok.error != 0 || r_ok.parent_cnode != &cnode ||
            r_ok.slot != s5 || r_ok.slot->type() != CapType::Frame) return 50;

        ResolvedSlot r_bad_depth = resolve_cslot(rslot, encode_cptr(5, 3));
        if (r_bad_depth.error != SYS_ERR_INVALID_CPTR) return 51;
    }

    // 7. resolve_cslot multi-level lookup with Guard (path compression)
    {
        alignas(64) std::uint8_t child_slots_buf[8 * sizeof(CapSlot)];
        CNode child_cnode(3, reinterpret_cast<CapSlot*>(child_slots_buf));
        alignas(64) std::uint8_t root_slots_buf_ml[16 * sizeof(CapSlot)];
        CNode root_cnode_ml(4, reinterpret_cast<CapSlot*>(root_slots_buf_ml));
        CapSlot rslot;
        rslot = CapSlot::create<CNodeData>(nullptr, CapRights::ALL, retain_embedded(&root_cnode_ml));

        constexpr CapRights child_rights = CapRights::for_cnode(
            SlotRights::NONE, CommRights::NONE,
            ObjectRights::CNode::LOOKUP | ObjectRights::CNode::INSERT);
        CapSlot* s2 = root_cnode_ml.getSlot(2);
        *s2 = CapSlot::create<CNodeData>(
            nullptr, child_rights, retain_embedded(&child_cnode),
            0b101ULL, static_cast<std::uint8_t>(3));

        CapSlot* child_s6 = child_cnode.getSlot(6);
        *child_s6 = CapSlot::create<FrameData>(
            nullptr,
            CapRights::for_frame(SlotRights::NONE, CommRights::NONE,
                                 ObjectRights::Memory::READ | ObjectRights::Memory::WRITE),
            0x20000u, 1u);

        // Root index = 2 (4b), Guard = 5 (3b), Child index = 6 (3b) -> depth 10, addr 174
        ResolvedSlot r_ml = resolve_cslot(rslot, encode_cptr(174, 10));
        if (r_ml.error != 0 || r_ml.parent_cnode != &child_cnode ||
            r_ml.slot != child_s6 || r_ml.slot->type() != CapType::Frame ||
            r_ml.parent_rights != child_rights) return 55;
    }

    // 8. resolve_cslot guard mismatch rejection
    {
        alignas(64) std::uint8_t child_slots_buf[8 * sizeof(CapSlot)];
        CNode child_cnode(3, reinterpret_cast<CapSlot*>(child_slots_buf));
        alignas(64) std::uint8_t root_slots_buf_gm[16 * sizeof(CapSlot)];
        CNode root_cnode_gm(4, reinterpret_cast<CapSlot*>(root_slots_buf_gm));
        CapSlot rslot;
        rslot = CapSlot::create<CNodeData>(nullptr, CapRights::ALL, retain_embedded(&root_cnode_gm));

        CapSlot* s2 = root_cnode_gm.getSlot(2);
        *s2 = CapSlot::create<CNodeData>(
            nullptr,
            CapRights::for_cnode(SlotRights::NONE, CommRights::NONE,
                                 ObjectRights::CNode::LOOKUP | ObjectRights::CNode::INSERT),
            retain_embedded(&child_cnode), 0b101ULL, static_cast<std::uint8_t>(3));

        // Wrong guard 0b000 instead of 0b101 -> (2 << 6) | (0 << 3) | 6 = 134
        ResolvedSlot r_gm = resolve_cslot(rslot, encode_cptr(134, 10));
        if (r_gm.error != SYS_ERR_LOOKUP_GUARD_MISMATCH) return 60;
    }

    // 9. resolve_cslot intermediate validation & permissions
    {
        alignas(64) std::uint8_t child_slots_buf[8 * sizeof(CapSlot)];
        CNode child_cnode(3, reinterpret_cast<CapSlot*>(child_slots_buf));
        alignas(64) std::uint8_t root_slots_buf_iv[16 * sizeof(CapSlot)];
        CNode root_cnode_iv(4, reinterpret_cast<CapSlot*>(root_slots_buf_iv));
        CapSlot rslot;
        rslot = CapSlot::create<CNodeData>(nullptr, CapRights::ALL, retain_embedded(&root_cnode_iv));

        CapSlot* s5 = root_cnode_iv.getSlot(5);
        *s5 = CapSlot::create<FrameData>(nullptr, CapRights::ALL, 0x30000u, 1u);

        ResolvedSlot r_not_cnode = resolve_cslot(rslot, encode_cptr((5 << 3) | 1, 7));
        if (r_not_cnode.error != SYS_ERR_LOOKUP_NOT_CNODE) return 65;

        CapSlot* s3 = root_cnode_iv.getSlot(3);
        *s3 = CapSlot::create<CNodeData>(nullptr, CapRights::NONE, retain_embedded(&child_cnode));

        ResolvedSlot r_no_read = resolve_cslot(rslot, encode_cptr((3 << 3) | 1, 7));
        if (r_no_read.error != SYS_ERR_PERM) return 66;
    }

    return 0;
}

} // namespace oz
