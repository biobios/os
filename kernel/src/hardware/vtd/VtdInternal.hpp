// Package-private header for the Intel VT-d implementation under hardware/vtd/.
// Do NOT include this file from outside kernel/src/hardware/vtd/*.cpp.
#pragma once

#include <cstddef>
#include <cstdint>
#include "hardware/IOMMU.hpp"
#include "memory/Address.hpp"
#include "utils/Spinlock.hpp"
#include "utils/utils.hpp"

namespace oz::iommu::detail {

// VT-d MMIO register offsets
inline constexpr std::uintptr_t REG_CAP     = 0x008;
inline constexpr std::uintptr_t REG_ECAP    = 0x010;
inline constexpr std::uintptr_t REG_GCMD    = 0x018;
inline constexpr std::uintptr_t REG_GSTS    = 0x01C;
inline constexpr std::uintptr_t REG_RTADDR  = 0x020;
inline constexpr std::uintptr_t REG_CCMD    = 0x028;
inline constexpr std::uintptr_t REG_FSTS    = 0x034;
inline constexpr std::uintptr_t REG_FECTL   = 0x038;
inline constexpr std::uintptr_t REG_FEDATA  = 0x03C;
inline constexpr std::uintptr_t REG_FEADDR  = 0x040;
inline constexpr std::uintptr_t REG_FEUADDR = 0x044;
inline constexpr std::uintptr_t REG_IQH     = 0x080;
inline constexpr std::uintptr_t REG_IQT     = 0x088;
inline constexpr std::uintptr_t REG_IQA     = 0x090;
inline constexpr std::uintptr_t REG_IRTA    = 0x0B8;

// GCMD / GSTS bit positions
inline constexpr std::uint32_t GCMD_TE    = 1U << 31;
inline constexpr std::uint32_t GCMD_SRTP  = 1U << 30;
inline constexpr std::uint32_t GCMD_SFL   = 1U << 29;
inline constexpr std::uint32_t GCMD_WBF   = 1U << 27;
inline constexpr std::uint32_t GCMD_QIE   = 1U << 26;
inline constexpr std::uint32_t GCMD_IRE   = 1U << 25;
inline constexpr std::uint32_t GCMD_SIRTP = 1U << 24;
inline constexpr std::uint32_t GCMD_CFI   = 1U << 23;
// One-shot bits in GSTS that must be masked to 0 when writing GCMD
inline constexpr std::uint32_t GCMD_ONESHOT_MASK = GCMD_SRTP | GCMD_SFL | GCMD_WBF | GCMD_SIRTP;

inline constexpr std::uint32_t FSTS_ALL_RW1C_MASK   = 0x7DU; // Startup clear: PFO(0), AFO(2), APF(3), IQE(4), ICE(5), ITE(6)
inline constexpr std::uint32_t FSTS_FAULT_RW1C_MASK = 0x0DU; // Fault runtime clear: PFO(0), AFO(2), APF(3) (PPF(1) is RO)
inline constexpr std::uint32_t FSTS_QI_ERR_MASK     = 0x70U; // IQE(4), ICE(5), ITE(6)
inline constexpr std::size_t   MAX_DRHD_SCOPES      = 32;

inline constexpr std::size_t DID_BITMAP_WORDS = (MAX_DOMAINS + 63) / 64;

struct alignas(16) VtdEntry128 {
    std::uint64_t lo{0};
    std::uint64_t hi{0};
};
static_assert(sizeof(VtdEntry128) == 16);

struct DeviceScopeEntry {
    std::uint8_t type{0}; // 1=Endpoint, 2=Sub-hierarchy, 3=IOAPIC
    std::uint8_t enumeration_id{0};
    std::uint8_t bus{0};
    std::uint8_t dev{0};
    std::uint8_t func{0};
    std::uint8_t sub_bus_start{0};
    std::uint8_t sub_bus_end{0};
};

struct DrhdUnit {
    PhysFrame      reg_phys{};
    std::uintptr_t reg_virt{0};
    std::size_t    mmio_size{4096};
    std::uint64_t  cap{0};
    std::uint64_t  ecap{0};
    std::size_t    scope_count{0};

    PhysFrame      root_table_phys{};
    VtdEntry128*   root_table_virt{nullptr};
    PhysFrame      context_tables_phys[256]{};
    VtdEntry128*   context_tables_virt[256]{};

    PhysFrame      qi_ring_phys{};
    VtdEntry128*   qi_ring_virt{nullptr};
    std::size_t    qi_tail_idx{0};
    PhysAddr       qi_wait_phys{};
    volatile std::uint32_t* qi_wait_virt{nullptr};

    PhysFrame      irte_table_phys{};
    VtdEntry128*   irte_table_virt{nullptr};
    std::uint64_t  irte_used_bitmap[IRTE_COUNT / 64]{};
    std::uint64_t  pending_free_irte_bitmap[IRTE_COUNT / 64]{};

    std::uint32_t  qi_wait_seq{0};

    std::uint16_t  segment{0};
    std::uint16_t  iro_offset{0};
    std::uint16_t  fro_offset{0};
    std::uint16_t  nfr_count{0};

    bool           active{false};
    bool           include_pci_all{false};
    std::uint8_t   flags{0};
    bool           rwbf{false};
    bool           has_qi{false};
    bool           has_ir{false};
    bool           non_coherent{false};
    bool           caching_mode{false};
    DeviceScopeEntry scopes[MAX_DRHD_SCOPES]{};
};

inline std::uint32_t mmio_read32(const DrhdUnit& u, std::uintptr_t off) {
    return *reinterpret_cast<const volatile std::uint32_t*>(u.reg_virt + off);
}
inline void mmio_write32(const DrhdUnit& u, std::uintptr_t off, std::uint32_t val) {
    *reinterpret_cast<volatile std::uint32_t*>(u.reg_virt + off) = val;
}
inline std::uint64_t mmio_read64(const DrhdUnit& u, std::uintptr_t off) {
    return *reinterpret_cast<const volatile std::uint64_t*>(u.reg_virt + off);
}
inline void mmio_write64(const DrhdUnit& u, std::uintptr_t off, std::uint64_t val) {
    *reinterpret_cast<volatile std::uint64_t*>(u.reg_virt + off) = val;
}

struct GcmdReg {
    static std::uint32_t read_status(const DrhdUnit& u) {
        return mmio_read32(u, REG_GSTS);
    }

    static bool update_persistent(const DrhdUnit& u, std::uint32_t set_bits,
                                  std::uint32_t clear_bits = 0,
                                  std::uint32_t timeout_spins = 10000000U) {
        if (((set_bits | clear_bits) & GCMD_ONESHOT_MASK) != 0 ||
            (set_bits & clear_bits) != 0) {
            kernel_panic("IOMMU: invalid GCMD persistent bit mask");
        }
        std::uint32_t target_mask = set_bits | clear_bits;
        std::uint32_t gcmd = mmio_read32(u, REG_GSTS) & ~GCMD_ONESHOT_MASK;
        gcmd = (gcmd & ~clear_bits) | set_bits;
        mmio_write32(u, REG_GCMD, gcmd);
        for (std::uint32_t spin = 0; spin < timeout_spins; ++spin) {
            if ((mmio_read32(u, REG_GSTS) & target_mask) == set_bits) {
                return true;
            }
            __asm__ volatile("pause");
        }
        return false;
    }

    static bool trigger_oneshot(const DrhdUnit& u, std::uint32_t bit,
                                bool wait_cleared = false,
                                std::uint32_t timeout_spins = 10000000U) {
        if ((bit & ~GCMD_ONESHOT_MASK) != 0 || bit == 0 || (bit & (bit - 1U)) != 0) {
            kernel_panic("IOMMU: invalid GCMD one-shot bit");
        }
        std::uint32_t gcmd = mmio_read32(u, REG_GSTS) & ~GCMD_ONESHOT_MASK;
        mmio_write32(u, REG_GCMD, gcmd | bit);
        for (std::uint32_t spin = 0; spin < timeout_spins; ++spin) {
            bool is_set = (mmio_read32(u, REG_GSTS) & bit) != 0;
            if (is_set != wait_cleared) {
                return true;
            }
            __asm__ volatile("pause");
        }
        return false;
    }
};

struct FstsReg {
    static std::uint32_t read(const DrhdUnit& u) {
        return mmio_read32(u, REG_FSTS);
    }

    static constexpr bool has_qi_error(std::uint32_t fsts) {
        return (fsts & FSTS_QI_ERR_MASK) != 0;
    }

    static constexpr bool has_pending_fault(std::uint32_t fsts) {
        return (fsts & ((1U << 1) | FSTS_FAULT_RW1C_MASK)) != 0;
    }

    static void clear_all_rw1c(const DrhdUnit& u) {
        mmio_write32(u, REG_FSTS, FSTS_ALL_RW1C_MASK);
    }

    static void clear_fault_rw1c(const DrhdUnit& u, std::uint32_t fsts) {
        std::uint32_t rw1c = fsts & FSTS_FAULT_RW1C_MASK;
        if (rw1c != 0) {
            mmio_write32(u, REG_FSTS, rw1c);
        }
    }
};

// Shared state defined in VtdInit.cpp
// SMP classification:
// - Post-boot read-only: g_drhd_count, g_iommu_enabled, g_iommu_pt_levels, g_iommu_aw_bits,
//   g_iommu_caching_mode, g_iommu_non_coherent, g_iommu_has_rwbf, g_max_domains.
// - Mixed: g_drhds (topology/table pointers post-boot read-only; QI/IRTE runtime state
//   protected by Rank 7 hardware leaf lock in Issue 0140+).
extern DrhdUnit      g_drhds[MAX_DRHD_UNITS];
extern std::size_t   g_drhd_count;
extern bool          g_iommu_enabled;
extern std::uint8_t  g_iommu_pt_levels;
extern std::uint8_t  g_iommu_aw_bits;
extern bool          g_iommu_caching_mode;
extern bool          g_iommu_non_coherent;
extern bool          g_iommu_has_rwbf;
extern std::uint16_t g_max_domains;

// Rank 7 hardware leaf lock protecting all mutable VT-d state (QI ring, DID/IRTE bitmaps, pending flags).
// Never call dprint() (Rank 7 Serial) or g_fault_callback() (Rank 2 IommuGroup) while holding g_vtd_lock.
extern Spinlock<LockClass::Vtd> g_vtd_lock;

// Shared state defined in VtdInvalidation.cpp
// SMP classification: runtime-mutable (protected by Rank 7 g_vtd_lock).
extern bool g_context_cache_flush_pending OZ_GUARDED_BY(g_vtd_lock);
extern bool g_iotlb_flush_pending OZ_GUARDED_BY(g_vtd_lock);
extern bool g_iec_flush_pending OZ_GUARDED_BY(g_vtd_lock);
extern bool g_wbf_pending OZ_GUARDED_BY(g_vtd_lock);

// Shared state defined in VtdDomain.cpp
// SMP classification: runtime-mutable (protected by Rank 7 g_vtd_lock).
extern std::uint64_t g_did_bitmap[DID_BITMAP_WORDS] OZ_GUARDED_BY(g_vtd_lock);
extern std::uint64_t g_pending_free_did_bitmap[DID_BITMAP_WORDS] OZ_GUARDED_BY(g_vtd_lock);

// Internal helpers in VtdInit.cpp
int find_drhd_index_in(const DrhdUnit* units, std::size_t count,
                       std::uint16_t segment, std::uint8_t bus, std::uint8_t dev, std::uint8_t func);
IoApicSourceId find_ioapic_source_id_in(const DrhdUnit* units, std::size_t count, std::uint8_t ioapic_id) noexcept;
DrhdUnit* find_drhd_for_device(std::uint16_t segment, std::uint8_t bus, std::uint8_t dev, std::uint8_t func);

// Internal helpers in VtdInvalidation.cpp
void flush_write_buffer(const DrhdUnit& u);
void publish_vtd_entry(const DrhdUnit& u, VtdEntry128& entry, std::uint64_t lo, std::uint64_t hi);
void clear_vtd_entry(const DrhdUnit& u, VtdEntry128& entry);
void register_invalidate_context_and_iotlb(const DrhdUnit& u);
bool qi_flush_sync(DrhdUnit& u, bool inv_ctx, bool inv_iotlb, bool inv_iec, std::uint32_t& out_err_fsts) OZ_REQUIRES(g_vtd_lock);

// Internal helpers in VtdDomain.cpp
void did_bitmap_mark_pending(std::uint64_t (&pending_bitmap)[DID_BITMAP_WORDS],
                             std::uint16_t did, std::uint16_t max_domains);
bool did_bitmap_has_pending(const std::uint64_t (&pending_bitmap)[DID_BITMAP_WORDS]);
void did_bitmap_reclaim_pending(std::uint64_t (&used_bitmap)[DID_BITMAP_WORDS],
                                std::uint64_t (&pending_bitmap)[DID_BITMAP_WORDS]);

// Internal helpers in VtdInterruptRemap.cpp
void clear_fault_record_overflow(const DrhdUnit& u, std::uint16_t idx);

} // namespace oz::iommu::detail
