#pragma once

#include "core/Capability.hpp"
#include "core/Channel.hpp"
#include "core/UntypedMemory.hpp"

namespace oz {

inline bool cdt_swap_slots(Capability* a, Capability* b) {
    if (!a || !b || a == b) return false;
    if (a->is_null() && b->is_null()) return true;
    if (a->is_null()) return cdt_move_slot(a, b);
    if (b->is_null()) return cdt_move_slot(b, a);

    Capability scratch;
    scratch.clear_without_release();
    if (!cdt_move_slot(&scratch, a)) return false;
    if (!cdt_move_slot(a, b)) return false;
    if (!cdt_move_slot(b, &scratch)) return false;
    return true;
}

inline bool cap_copy_slot(Capability* dest_slot, Capability* src_slot, CapRights requested_rights, std::uint64_t badge = 0, bool set_badge_flag = false) {
    if (!dest_slot || !src_slot || src_slot->is_null() || !dest_slot->is_null()) return false;

    // DUPLICATE 権限チェック (Linear は複製不可)
    if (!src_slot->can_duplicate()) return false;

    // PT裏付け中の Frame は複製不可
    if (src_slot->type() == CapType::Frame && src_slot->has_slot_flag(SLOT_FLAG_PT_BACKING)) {
        return false;
    }

    // 単一ビットマスクによる権限昇格防止チェック: (requested & ~parent) == 0
    if (requested_rights == CapRights::ALL) {
        requested_rights = src_slot->rights();
    } else if ((static_cast<std::uint32_t>(requested_rights) & ~static_cast<std::uint32_t>(src_slot->rights())) != 0) {
        return false;
    }

    // 生データコピー
    __builtin_memcpy(dest_slot->data, src_slot->data, sizeof(dest_slot->data));
    dest_slot->flags = src_slot->flags;
    dest_slot->set_rights(requested_rights);

    // バッジ上書き (Mint 時)
    if (set_badge_flag) {
        if (dest_slot->type() != CapType::ChannelEndpoint && dest_slot->type() != CapType::Notification) {
            return false;
        }
        if (src_slot->badge() != 0) {
            return false;
        }
        dest_slot->set_badge(badge);
    }

    // KernelObject 参照型であれば add_ref
    if (dest_slot->has_slot_flag(SLOT_FLAG_HAS_KERNEL_OBJECT)) {
        if (KernelObject* obj = dest_slot->object()) {
            obj->add_ref();
        }
    }

    // Frame / PageTable / VSpace の複製時は未マップ状態に初期化
    if (dest_slot->type() == CapType::Frame) {
        dest_slot->clear_slot_flag(SLOT_FLAG_ORIGINAL | SLOT_FLAG_IS_MAPPED | SLOT_FLAG_PT_BACKING);
        dest_slot->set_map_entry_index(0);
        if (auto frame = TypedCap<FrameData>::from(dest_slot)) {
            frame->parent_pt = nullptr;
            frame->map_next  = nullptr;
            frame->map_prev  = nullptr;
        }
    } else if (dest_slot->type() == CapType::PageTable || dest_slot->type() == CapType::VSpace) {
        dest_slot->clear_slot_flag(SLOT_FLAG_ORIGINAL | SLOT_FLAG_IS_MAPPED | SLOT_FLAG_PT_BACKING);
        dest_slot->set_map_entry_index(0);
        if (auto pt = TypedCap<PageTableData>::from(dest_slot)) {
            pt->parent_pt       = nullptr;
            pt->parent_map_next = nullptr;
            pt->self_map_next   = nullptr;
        }
    }

    // CDT 派生ツリーへ挿入
    cdt_insert_child(src_slot, dest_slot);
    return true;
}

inline bool is_valid_channel_pair(ChannelMode m0, ChannelMode m1) {
    if (static_cast<std::uint8_t>(m0) > 2 || static_cast<std::uint8_t>(m1) > 2) return false;
    if (m0 == ChannelMode::RECV_NONBLOCK && m1 == ChannelMode::RECV_NONBLOCK) return false;
    if (m0 == ChannelMode::CALL_NONBLOCK && m1 == ChannelMode::CALL_NONBLOCK) return false;
    return true;
}

} // namespace oz
