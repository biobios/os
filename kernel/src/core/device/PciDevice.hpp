#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include "core/cap/Capability.hpp"
#include "hardware/IOMMU.hpp"

namespace oz {

inline constexpr std::size_t MAX_DEVICE_IRQS = 4;

struct PciBarInfo {
    std::uint64_t phys_base{0};
    std::uint64_t size{0};
    bool          valid{false};
    bool          is_io{false};
    bool          is_64bit{false};
    bool          is_upper_64{false};
};

struct MsixInfo {
    bool          present{false};
    std::uint8_t  cap_offset{0};
    std::uint8_t  table_bar{0};
    std::uint8_t  pba_bar{0};
    std::uint32_t table_offset{0};
    std::uint32_t pba_offset{0};
    std::uint16_t num_vectors{0};
};

struct MsiInfo {
    bool         present{false};
    std::uint8_t cap_offset{0};
    bool         is_64bit{false};
    bool         per_vector_mask{false};
};

struct IommuGroupEntry;

struct PciDeviceEntry {
    mutable Spinlock   state_lock_{LockRank::Rank2_ObjectState, "pci_device_state", LockSubRank::PciDevice};
    BoundDeviceIrqSlot irq_cslots[MAX_DEVICE_IRQS]{};

    std::uintptr_t    config_virt{0};
    IommuGroupEntry*  group{nullptr};
    std::uint64_t     flr_start_tsc{0};
    PciBarInfo        bars[6]{};

    std::atomic<std::uint32_t> ref_count{0};
    MsixInfo          msix{};
    std::uint32_t     raw_bars[6]{};
    iommu::UniqueIrte irte_handles[MAX_DEVICE_IRQS]{};

    std::uint16_t     segment{0};
    std::uint16_t     vendor_id{0};
    std::uint16_t     device_id{0};
    std::uint16_t     alias_sid{0};

    std::uint8_t      bus{0};
    std::uint8_t      dev{0};
    std::uint8_t      func{0};
    std::uint8_t      base_class{0};
    std::uint8_t      sub_class{0};
    std::uint8_t      prog_if{0};
    std::uint8_t      header_type{0};
    bool              is_bridge{false};
    bool              is_multifunction{false};
    bool              is_pcie{false};
    std::uint8_t      device_port_type{0};
    bool              has_flr{false};
    std::uint8_t      pcie_cap_offset{0};
    bool              acs_isolated{false};
    std::uint8_t      secondary_bus{0};
    std::uint8_t      subordinate_bus{0};
    bool              has_alias_sid{false};
    bool              flr_in_progress{false};
    MsiInfo           msi{};
    bool              irq_active[MAX_DEVICE_IRQS]{};

    std::uint32_t segment_bdf() const {
        return (static_cast<std::uint32_t>(segment) << 16) |
               (static_cast<std::uint32_t>(bus) << 8) |
               (static_cast<std::uint32_t>(dev) << 3) |
               static_cast<std::uint32_t>(func);
    }
    std::uint16_t source_id() const {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(bus) << 8) |
                                          (static_cast<std::uint16_t>(dev) << 3) |
                                          static_cast<std::uint16_t>(func));
    }
    std::uint16_t effective_source_id() const {
        return has_alias_sid ? alias_sid : source_id();
    }

    bool is_msix_table_valid() const;

    Spinlock& state_lock() const noexcept { return state_lock_; }

    void add_ref();
    void release();

    void set_bus_master_locked(bool enable);
    void set_bus_master(bool enable);
    void restore_cached_bars_locked();
    void restore_cached_bars();
    int  reset_flr(std::uint64_t phase);
    int  derive_bar_frame(std::size_t bar_idx, CapSlot* device_slot, CapSlot* dst_slot);
    int  read_config(std::uint16_t offset, std::uint8_t width, std::uint32_t& out_val) const;
    int  write_config(std::uint16_t offset, std::uint8_t width, std::uint32_t val);
    void disable_msix_capability_locked();
    void disable_msix_capability();
    void disable_msi_capability_locked();
    void disable_msi_capability();
    [[nodiscard]] int configure_msi(std::size_t msi_idx, CapSlot* irq_slot);

    static void on_irq_cslot_released(PciDeviceEntry* dev, IRQHandler* old_irq);
};

// Boot-time BAR probing and PCIe ACS/ATS enforcement helpers (shared with DeviceManager)
void probe_device_bars(PciDeviceEntry& e);
void configure_pcie_acs_and_ats(PciDeviceEntry& e, bool panic_on_violation);

} // namespace oz
