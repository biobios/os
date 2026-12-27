#pragma once

#include <cstddef>
#include <cstdint>

namespace oz::iommu {

struct BootTableAllocator {
    void* ctx{nullptr};
    void* (*alloc_pages)(void* ctx, std::size_t page_count, std::uintptr_t& out_phys, bool zero){nullptr};
    void* (*alloc_bytes)(void* ctx, std::size_t size, std::size_t align, bool zero){nullptr};
};

inline constexpr std::size_t   MAX_DRHD_UNITS = 8;
inline constexpr std::uint16_t MAX_DOMAINS    = 256;
inline constexpr std::size_t   IRTE_COUNT     = 256; // 256 * 16B = 4 KiB (IRTA.S = 7)

using FaultCallbackFn = void (*)(std::uint16_t segment, std::uint16_t source_id,
                                 std::uint64_t fault_addr, std::uint8_t reason, bool is_read);

// Initialize Intel VT-d units from ACPI DMAR table using alloc for tables.
void init(void* rsdp_virt, const BootTableAllocator& alloc);

// Pre-allocate Context Table for a PCI (segment, bus, dev, func) using alloc.
bool ensure_context_table(std::uint16_t segment, std::uint8_t bus, std::uint8_t dev, std::uint8_t func,
                          const BootTableAllocator& alloc);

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

struct IoApicSourceId {
    std::uint16_t segment{0};
    std::uint16_t source_id{0};
    bool          valid{false};
};

// Resolve VT-d DMAR Device Scope Type 3 (IOAPIC) Source ID by MADT ioapic_id.
IoApicSourceId find_ioapic_source_id(std::uint8_t ioapic_id) noexcept;

// Move-only RAII handle for Interrupt Remapping Table Entry (IRTE).
// Intentionally provides no release() escape hatch to prevent leaking IRTE indices.
class UniqueIrte {
private:
    std::uint16_t segment_{0};
    std::uint16_t source_id_{0};
    int           index_{-1};

    UniqueIrte(std::uint16_t seg, std::uint16_t sid, int idx) noexcept
        : segment_(seg), source_id_(sid), index_(idx) {}

public:
    UniqueIrte() = default;
    ~UniqueIrte() { reset(); }

    UniqueIrte(const UniqueIrte&) = delete;
    UniqueIrte& operator=(const UniqueIrte&) = delete;

    UniqueIrte(UniqueIrte&& other) noexcept
        : segment_(other.segment_), source_id_(other.source_id_), index_(other.index_) {
        other.index_ = -1;
    }
    UniqueIrte& operator=(UniqueIrte&& other) noexcept {
        if (this != &other) {
            reset();
            segment_ = other.segment_;
            source_id_ = other.source_id_;
            index_ = other.index_;
            other.index_ = -1;
        }
        return *this;
    }

    [[nodiscard]] static UniqueIrte allocate(std::uint16_t segment, std::uint16_t source_id,
                                               std::uint8_t vector, std::uint8_t apic_id, bool trigger_level);

    void reset() noexcept;

    bool valid() const noexcept { return index_ >= 0; }
    explicit operator bool() const noexcept { return valid(); }
    int index() const noexcept { return index_; }
};

// Move-only RAII handle for IOMMU Domain ID (freed only after QI Wait completes).
class UniqueDomainId {
private:
    std::uint16_t did_{0};

    explicit UniqueDomainId(std::uint16_t did) noexcept : did_(did) {}

public:
    UniqueDomainId() = default;
    ~UniqueDomainId() { reset(); }

    UniqueDomainId(const UniqueDomainId&) = delete;
    UniqueDomainId& operator=(const UniqueDomainId&) = delete;

    UniqueDomainId(UniqueDomainId&& other) noexcept : did_(other.did_) {
        other.did_ = 0;
    }
    UniqueDomainId& operator=(UniqueDomainId&& other) noexcept {
        if (this != &other) {
            reset();
            did_ = other.did_;
            other.did_ = 0;
        }
        return *this;
    }

    [[nodiscard]] static UniqueDomainId allocate();
    [[nodiscard]] static UniqueDomainId from_unbound_fallback() noexcept { return UniqueDomainId(1); }

    void reset() noexcept;

    bool valid() const noexcept { return did_ != 0; }
    explicit operator bool() const noexcept { return valid(); }
    std::uint16_t get() const noexcept { return did_; }
};
static_assert(sizeof(UniqueDomainId) == 2 && alignof(UniqueDomainId) == 2,
              "UniqueDomainId must remain 2-byte aligned/sized for IOPageTableObject layout");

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

// Primary Fault interrupt handling (called from vector IOMMU_FAULT_VECTOR).
void handle_fault_interrupt();
void set_fault_callback(FaultCallbackFn cb);

} // namespace oz::iommu
