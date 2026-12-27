#pragma once

#include <cstddef>
#include <cstdint>
#include "core/cap/Capability.hpp"
#include "hardware/IOMMU.hpp"
#include "hardware/x86_64.hpp"
#include "utils/Spinlock.hpp"

namespace oz {

inline constexpr std::size_t MAX_LEGACY_GSIS = 256;

// Intel VT-d §5.1.2.1 Remappable Interrupt Format for 64-bit IOAPIC Redirection Table Entry.
constexpr std::uint64_t make_ioapic_remappable_rte(
    std::uint8_t vector,
    std::uint16_t irte_index,
    bool trigger_level,
    bool active_low,
    bool masked) noexcept {
    const std::uint64_t lo =
        static_cast<std::uint64_t>(vector) |
        (static_cast<std::uint64_t>((irte_index >> 15) & 0x1U) << 11) |
        (active_low ? (1ULL << 13) : 0ULL) |
        (trigger_level ? (1ULL << 15) : 0ULL) |
        (masked ? (1ULL << 16) : 0ULL);
    const std::uint64_t hi =
        (1ULL << 16) | // bit 48: Remappable format (1)
        (static_cast<std::uint64_t>(irte_index & 0x7FFFU) << 17); // bits [63:49]: handle[14:0]
    return lo | (hi << 32);
}

constexpr std::uint64_t make_ioapic_masked_rte() noexcept {
    return (1ULL << 16);
}

struct IoApicUnit {
    mutable Spinlock<LockClass::IoApicMmio> mmio_lock_{"ioapic_mmio"};
    volatile std::uint32_t* mmio_virt{nullptr};
    std::uint64_t           mmio_phys{0};
    std::uint32_t           gsi_base{0};
    std::uint32_t           pin_count{0};
    std::uint16_t           vtd_segment{0};
    std::uint16_t           vtd_source_id{0};
    std::uint8_t            ioapic_id{0};
    bool                    has_vtd_scope{false};

    std::uint32_t read_reg_locked(std::uint8_t reg) const noexcept;
    void write_reg_locked(std::uint8_t reg, std::uint32_t val) const noexcept;
    std::uint64_t read_rte(std::uint8_t pin) const noexcept;
    void write_rte(std::uint8_t pin, std::uint64_t rte) const noexcept;
    void set_rte_mask(std::uint8_t pin, bool masked) const noexcept;
};

struct IoApicGsiEntry {
    BoundLegacyIrqSlot irq_cslot{};
    mutable Spinlock<LockClass::IoApicGsiEntry> state_lock_{"ioapic_gsi_state"};
    iommu::UniqueIrte  irte_handle{};
    IoApicUnit*        unit{nullptr};
    std::uint32_t      gsi{0};
    std::uint8_t       pin{0};
    bool               active{false};
    bool               trigger_level{false};
    bool               active_low{false};

    Spinlock<LockClass::IoApicGsiEntry>& state_lock() const noexcept { return state_lock_; }

    static void on_irq_cslot_released(IoApicGsiEntry* entry, IRQHandler* old_irq);
};

class IoApicManager {
public:
    static IoApicManager& instance();

    void init(const void* rsdp_virt);

    std::size_t ioapic_count() const noexcept { return ioapic_count_; }
    std::uint32_t max_gsi_exclusive() const noexcept { return max_gsi_exclusive_; }

    bool resolve_default_trigger_polarity(
        std::uint32_t gsi, bool& out_level, bool& out_active_low) const noexcept;

    [[nodiscard]] int configure_legacy_irq(
        std::uint32_t gsi, std::uint64_t flags, CapSlot* irq_slot);

    // Pure helper shared with kernel unit tests (decodes MADT ISO or ACPI default for gsi).
    static bool resolve_default_from_isos(
        const x86_64::MadtIsoInfo* isos, std::size_t iso_count,
        std::uint32_t gsi, bool& out_level, bool& out_active_low) noexcept;

#ifdef OZ_DEBUG
    IoApicGsiEntry* debug_get_entry(std::uint32_t gsi) noexcept {
        return (gsi < MAX_LEGACY_GSIS) ? &entries_[gsi] : nullptr;
    }
#endif

private:
    IoApicManager() = default;

    // SMP classification:
    // - Post-boot read-only: units_ topology, isos_, ioapic_count_, iso_count_, max_gsi_exclusive_, initialized_.
    // - Runtime-mutable: per-GSI state inside entries_ (protected by Rank 2 IoApicGsiEntry lock)
    //   and IOREGSEL/IOWIN access inside IoApicUnit (protected by Rank 7 IoApicMmio leaf lock).
    IoApicUnit          units_[x86_64::MAX_IOAPICS]{};
    IoApicGsiEntry      entries_[MAX_LEGACY_GSIS]{};
    x86_64::MadtIsoInfo isos_[x86_64::MAX_MADT_ISOS]{};
    std::size_t         ioapic_count_{0};
    std::size_t         iso_count_{0};
    std::uint32_t       max_gsi_exclusive_{0};
    bool                initialized_{false};
};

} // namespace oz
