#pragma once

#include <oz/CapabilityTypes.hpp>
#include <oz/ErrorCodes.hpp>
#include <oz/Cptr.hpp>
#include "core/cap/Capability.hpp"
#include <cstdint>
#include <cstddef>
#include <memory>

namespace oz {

class CNode : public ObjectHeader {
private:
    CapSlot*     slots_{nullptr}; // 8 bytes: 64B アラインで確保されたスロット配列先頭
    std::uint8_t size_bits_{0};   // 1 byte: Radix k (スロット数 = 1 << size_bits_)
    [[maybe_unused]] std::uint8_t pad_[7]{0}; // 7 bytes (計40バイト)

public:
    CNode(std::uint8_t size_bits, CapSlot* slots_buf)
        : ObjectHeader(KernelObjectKind::CNode), slots_(slots_buf), size_bits_(size_bits) {
        std::size_t count = slot_count();
        if (slots_) {
            auto* raw = reinterpret_cast<std::uint8_t*>(slots_);
            for (std::size_t i = 0; i < count; ++i) {
                std::construct_at(reinterpret_cast<CapSlot*>(raw + i * sizeof(CapSlot)));
            }
            slots_ = std::launder(reinterpret_cast<CapSlot*>(raw));
        }
    }

    std::uint8_t size_bits() const { return size_bits_; }
    std::size_t slot_count() const { return (size_bits_ < 64) ? (1ULL << size_bits_) : 0; }
    CapSlot* slots_base() { return slots_; }
    const CapSlot* slots_base() const { return slots_; }

    CapSlot* getSlot(std::size_t index) {
        if (slots_ && index < slot_count()) {
            return &slots_[index];
        }
        return nullptr;
    }

    const CapSlot* getSlot(std::size_t index) const {
        if (slots_ && index < slot_count()) {
            return &slots_[index];
        }
        return nullptr;
    }

    ~CNode() {
        if (!slots_) return;
        std::size_t count = slot_count();
        for (std::size_t i = 0; i < count; ++i) {
            std::destroy_at(&slots_[i]);
        }
    }
};
static_assert(sizeof(CNode) == 80, "CNode header must be exactly 80 bytes");
static_assert(alignof(CNode) >= 8, "CNode must be at least 8-byte aligned");
static_assert(!__is_polymorphic(CNode), "CNode must be non-polymorphic");

struct ResolvedSlot {
    RefPtr<CNode> parent_cnode{};                 // 親 CNode の生存保証 (Root CSlot 指定時は nullptr)
    CapSlot*      slot{nullptr};                  // 対象スロット
    CapRights     parent_rights{CapRights::NONE}; // 親 CNode に対する権限
    int           error{0};
};

inline ResolvedSlot resolve_cslot(CapSlot* root_slot, std::uint64_t packed_cptr,
                                  CapRights root_parent_rights = CapRights::NONE) {
    DecodedCptr decoded = decode_cptr(packed_cptr);
    if (!decoded.is_valid) {
        return {{}, nullptr, CapRights::NONE, SYS_ERR_INVALID_CPTR};
    }

    // 1. Root CSlot 自体の直接参照 (depth = 0)
    if (decoded.is_root) {
        return {{}, root_slot, root_parent_rights, 0};
    }

    if (!root_slot) {
        return {{}, nullptr, CapRights::NONE, SYS_ERR_LOOKUP_NOT_CNODE};
    }

    // 2. 階層走査: ホップごとに Rank 1 slot_lock() を取得して RefPtr<CNode>/guard/rights をコピー
    RefPtr<CNode> current_cnode{};
    CapRights current_rights = CapRights::NONE;
    std::uint64_t guard_val  = 0;
    std::uint8_t  guard_size = 0;
    {
        ByteSpinlockGuard g(root_slot->slot_lock(), LockRank::Rank1_CapSlot, "cnode_lookup_root");
        if (root_slot->type() != CapType::CNode) {
            return {{}, nullptr, CapRights::NONE, SYS_ERR_LOOKUP_NOT_CNODE};
        }
        if (!root_slot->rights().has_object(ObjectRights::CNode::LOOKUP)) {
            return {{}, nullptr, CapRights::NONE, SYS_ERR_PERM};
        }
        const auto* root_cap = root_slot->as<CNodeData>();
        if (!root_cap || !root_cap->cnode) {
            return {{}, nullptr, CapRights::NONE, SYS_ERR_INVALID};
        }
        current_cnode = root_cap->cnode;
        current_rights = root_slot->rights();
        guard_val = root_cap->guard_val;
        guard_size = root_cap->guard_size;
    }

    std::uint64_t rem_bits = decoded.address;
    std::uint8_t  rem_depth = decoded.depth;

    while (true) {
        std::uint8_t radix_bits = current_cnode->size_bits();

        // 進行不能判定: guard_size + radix_bits == 0 の場合は即座にエラーで無限ループを防止
        if (guard_size + radix_bits == 0) {
            return {{}, nullptr, CapRights::NONE, SYS_ERR_INVALID_CPTR};
        }

        // 1. Guard の検証 (下位詰め比較)
        if (guard_size > 0) {
            if (rem_depth < guard_size) return {{}, nullptr, CapRights::NONE, SYS_ERR_INVALID_CPTR};
            std::uint64_t guard_mask = (guard_size == 64) ? ~0ULL : ((1ULL << guard_size) - 1);
            std::uint64_t path_guard = (rem_bits >> (rem_depth - guard_size)) & guard_mask;
            if (path_guard != guard_val) {
                return {{}, nullptr, CapRights::NONE, SYS_ERR_LOOKUP_GUARD_MISMATCH};
            }
            rem_depth -= guard_size;
        }

        // 2. Radix bits によるスロットインデックス取得
        if (rem_depth < radix_bits) return {{}, nullptr, CapRights::NONE, SYS_ERR_INVALID_CPTR};
        std::uint64_t radix_mask = (radix_bits == 64) ? ~0ULL : ((1ULL << radix_bits) - 1);
        std::uint64_t slot_index = (rem_bits >> (rem_depth - radix_bits)) & radix_mask;
        rem_depth -= radix_bits;

        CapSlot* slot = current_cnode->getSlot(slot_index);
        if (!slot) return {{}, nullptr, CapRights::NONE, SYS_ERR_INVALID_CPTR};

        // 3. 終端到達判定
        if (rem_depth == 0) {
            return {std::move(current_cnode), slot, current_rights, 0};
        }

        // 4. 中間ノードの検証と次レベル走査（Rank 1 slot_lock() を取得して値コピー後すぐ解放）
        RefPtr<CNode> next_cnode{};
        CapRights next_rights = CapRights::NONE;
        std::uint64_t next_guard_val = 0;
        std::uint8_t next_guard_size = 0;
        {
            ByteSpinlockGuard g(slot->slot_lock(), LockRank::Rank1_CapSlot, "cnode_lookup_hop");
            if (slot->type() != CapType::CNode) {
                return {{}, nullptr, CapRights::NONE, SYS_ERR_LOOKUP_NOT_CNODE};
            }
            if (!slot->rights().has_object(ObjectRights::CNode::LOOKUP)) {
                return {{}, nullptr, CapRights::NONE, SYS_ERR_PERM};
            }
            const auto* next_cap = slot->as<CNodeData>();
            if (!next_cap || !next_cap->cnode) {
                return {{}, nullptr, CapRights::NONE, SYS_ERR_INVALID};
            }
            next_cnode = next_cap->cnode;
            next_rights = slot->rights();
            next_guard_val = next_cap->guard_val;
            next_guard_size = next_cap->guard_size;
        }
        current_cnode = std::move(next_cnode);
        current_rights = next_rights;
        guard_val = next_guard_val;
        guard_size = next_guard_size;
    }
}

inline ResolvedSlot resolve_cslot(CapSlot& root_slot, std::uint64_t packed_cptr,
                                  CapRights root_parent_rights = CapRights::NONE) {
    return resolve_cslot(&root_slot, packed_cptr, root_parent_rights);
}

class Thread;
ResolvedSlot resolve_cslot(Thread* ctx, std::uint64_t packed_cptr);

} // namespace oz
