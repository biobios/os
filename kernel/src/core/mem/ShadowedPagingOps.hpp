#pragma once

#include <cstddef>
#include <cstdint>
#include <utility>
#include <oz/ErrorCodes.hpp>
#include "core/cap/Capability.hpp"
#include "memory/Address.hpp"

namespace oz {

template <typename Traits>
struct ShadowedPagingOps {
    using Owner      = typename Traits::Owner;
    using HwTable    = typename Traits::HwTable;
    using HwFlags    = typename Traits::HwFlags;
    using Shadow     = typename Traits::Shadow;
    using ShadowData = typename Traits::ShadowData;

    static bool is_occupied(const HwTable* hw, const Shadow* slots, std::size_t idx) {
        return (*hw)[idx].isPresent() || Traits::is_shadow_present(slots[idx]);
    }

    static int map_shadow_entry(
        HwTable* hw,
        Shadow* slots,
        std::size_t idx,
        PhysFrame target_phys,
        HwFlags hw_flags,
        CapSlot* parent_slot,
        ShadowData shadow_data)
    {
        if (is_occupied(hw, slots, idx)) {
            return SYS_ERR_BUSY;
        }
        Traits::hw_map_entry(hw, idx, target_phys, hw_flags);
        slots[idx] = parent_slot->create_child_leaf<ShadowData>(
            Traits::SHADOW_CAP_TYPE, static_cast<std::uint16_t>(idx), std::move(shadow_data));
        return 0;
    }

    static int unmap_shadow_entry(Shadow* slots, std::size_t idx) {
        Shadow* shadow = &slots[idx];
        if (!Traits::is_shadow_present(*shadow)) {
            return SYS_ERR_INVALID;
        }
        shadow->reset();
        return 0;
    }

    static void release_shadow_node(CdtLink* link) {
        if (!link || !Traits::is_shadow_link(link)) return;
        auto* node = reinterpret_cast<Shadow*>(link);

        std::size_t idx = node->pt_shadow_index();
        [[maybe_unused]] ShadowData held_ref = node->take_data();

        if (idx < Traits::ENTRY_COUNT) {
            Owner* owner = Traits::owner_from_shadow_node(node, idx);
            HwTable* hw = Traits::hw_from_owner(owner);
            Traits::hw_unmap_entry(hw, idx);
        }

        detail::CdtAccess::clear_fields(node);
    }
};

} // namespace oz
