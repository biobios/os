#pragma once

#include <cstddef>
#include <cstdint>
// ozlib's <bits/exception_helper.hpp> leaves msg unused under -fno-exceptions
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include <optional>
#pragma GCC diagnostic pop

namespace oz {

class RamObject;

namespace iommu {

inline constexpr std::size_t   MAX_DRHD_UNITS = 8;
inline constexpr std::uint16_t MAX_DOMAINS    = 256;
inline constexpr std::size_t   IRTE_COUNT     = 256; // 256 * 16B = 4 KiB (IRTA.S = 7)

using FaultCallbackFn = void (*)(std::uint16_t segment, std::uint16_t source_id,
                                 std::uint64_t fault_addr, std::uint8_t reason, bool is_read);

// Initialize Intel VT-d units from ACPI DMAR table using boot_ram for tables.
void init(void* rsdp_virt, RamObject& boot_ram);

// Pre-allocate Context Table for a PCI (segment, bus, dev, func) from boot_ram.
bool ensure_context_table(std::uint16_t segment, std::uint8_t bus, std::uint8_t dev, std::uint8_t func, RamObject& boot_ram);

bool is_enabled();
std::uint8_t pt_levels();      // 3 (39-bit) or 4 (48-bit)
std::uint8_t aw_bits();        // 1 (001b = 39-bit) or 2 (010b = 48-bit)
bool is_caching_mode();        // true if any DRHD has CAP.CM == 1
bool is_non_coherent();        // true if any DRHD has ECAP.C == 0
std::uint16_t max_domains();   // usable domain ID limit (<= MAX_DOMAINS)

// Cache-line flush helper for non-coherent IOMMUs (ECAP.C == 0).
void clflush_range(const void* addr, std::size_t bytes);

// DRHD register MMIO range check (to exclude from user-space RamObjects).
bool is_drhd_mmio_overlap(std::uintptr_t base, std::size_t size);
std::size_t drhd_count();
std::uintptr_t drhd_mmio_base(std::size_t idx);
std::size_t drhd_mmio_size(std::size_t idx);

// Domain ID pool & deferred return (freed only after QI Wait completes).
[[nodiscard]] std::optional<std::uint16_t> allocate_domain_id();
void defer_free_domain_id(std::uint16_t did);

// Deferred invalidation flags & synchronous flush at user-exit / idle boundaries.
void mark_context_cache_flush_pending();
void mark_iotlb_flush_pending();
void mark_iec_flush_pending();
void mark_wbf_pending();
void flush_iotlb_if_pending();

// Pure helper for QI ring full check (16 bytes per entry: IQH >> 4)
constexpr bool is_qi_ring_full(std::size_t tail_idx, std::uint64_t iqh_reg) {
    std::size_t head_idx = static_cast<std::size_t>((iqh_reg >> 4) & 0xFFU);
    return ((tail_idx + 1U) & 0xFFU) == head_idx;
}

#ifdef OZ_DEBUG
int test_iommu_internal_invariants();
#endif

// Context Table programming (BDF -> SLPT + DID).
bool set_context_entry(std::uint16_t segment, std::uint8_t bus, std::uint8_t dev, std::uint8_t func,
                       std::uintptr_t slpt_phys, std::uint16_t did);
void clear_context_entry(std::uint16_t segment, std::uint8_t bus, std::uint8_t dev, std::uint8_t func);

// Interrupt Remapping Table Entry (IRTE) management.
[[nodiscard]] std::optional<std::uint16_t> allocate_irte(std::uint16_t segment, std::uint16_t source_id,
                                                         std::uint8_t vector, std::uint8_t apic_id, bool trigger_level);
void free_irte(std::uint16_t segment, std::uint16_t source_id, std::uint16_t irte_index);

// Primary Fault interrupt handling (called from vector IOMMU_FAULT_VECTOR).
void handle_fault_interrupt();
void set_fault_callback(FaultCallbackFn cb);

} // namespace iommu
} // namespace oz
