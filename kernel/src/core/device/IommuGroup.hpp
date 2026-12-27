#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include "core/cap/Capability.hpp"

namespace oz {

inline constexpr std::size_t MAX_GROUP_BDFS = 32;

struct BdfKey {
    std::uint16_t segment{0};
    std::uint8_t  bus{0};
    std::uint8_t  dev{0};
    std::uint8_t  func{0};

    std::uint16_t source_id() const {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(bus) << 8) |
                                          (static_cast<std::uint16_t>(dev) << 3) |
                                          static_cast<std::uint16_t>(func));
    }
};

struct IommuGroupEntry {
    mutable Spinlock<LockClass::IommuGroupEntry> state_lock_{"iommu_group_state"};

    BoundIoasSlot   ioas_cslot{};                   // CapType::BoundIommuGroupIoas
    SendNotifSlot   fault_notif_cslot{};            // CapType::SendNotification (CapRights::NONE)

    PciDeviceEntry* devices[MAX_GROUP_BDFS]{};      // Endpoints only (exposed to userspace)
    std::size_t     device_count{0};

    PciDeviceEntry* context_bdfs[MAX_GROUP_BDFS]{}; // Discovered functions (endpoints + bridges)
    std::size_t     context_bdf_count{0};

    std::size_t     alias_bdf_count{0};
    std::uint64_t   last_fault_addr{0};
    std::uint64_t   last_fault_info{0};

    std::uint32_t              group_id{0};
    std::atomic<std::uint32_t> ref_count{0};
    std::uint16_t   segment{0};
    BdfKey          alias_bdfs[MAX_GROUP_BDFS]{};   // PCIe-to-PCI bridge alias BDFs (seg, sec_bus, 0, 0)

    Spinlock<LockClass::IommuGroupEntry>& state_lock() const noexcept { return state_lock_; }

    void add_alias_bdf(std::uint16_t seg, std::uint8_t bus, std::uint8_t dev, std::uint8_t func);

    void add_ref();
    void release();

    [[nodiscard]] int bind_ioas(CapSlot* iopt_slot);
    int unbind_ioas();
    [[nodiscard]] int set_fault_notification(CapSlot* notif_slot, NotifMask mask);
    void record_and_notify_fault(std::uint16_t source_id, std::uint64_t fault_addr, std::uint8_t reason, bool is_read);

    static void on_ioas_cslot_released(IommuGroupEntry* grp, IOPageTableObject* old_iopt);
};

} // namespace oz
