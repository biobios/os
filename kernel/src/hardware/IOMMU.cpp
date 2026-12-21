#include "hardware/IOMMU.hpp"
#include "hardware/ACPI.hpp"
#include "hardware/ACPIUtils.hpp"
#include "hardware/x86_64.hpp"
#include "memory/Address.hpp"
#include "drivers/pci/PCIe.hpp"
#include "drivers/pci/PciEcamView.hpp"
#include "utils/utils.hpp"
// ozlib's <bits/exception_helper.hpp> leaves msg unused under -fno-exceptions
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include <optional>
#pragma GCC diagnostic pop

#ifndef SIZE_MAX
#define SIZE_MAX (~static_cast<std::size_t>(0))
#endif

namespace oz::iommu {

namespace {

// VT-d MMIO register offsets
constexpr std::uintptr_t REG_CAP     = 0x008;
constexpr std::uintptr_t REG_ECAP    = 0x010;
constexpr std::uintptr_t REG_GCMD    = 0x018;
constexpr std::uintptr_t REG_GSTS    = 0x01C;
constexpr std::uintptr_t REG_RTADDR  = 0x020;
constexpr std::uintptr_t REG_CCMD    = 0x028;
constexpr std::uintptr_t REG_FSTS    = 0x034;
constexpr std::uintptr_t REG_FECTL   = 0x038;
constexpr std::uintptr_t REG_FEDATA  = 0x03C;
constexpr std::uintptr_t REG_FEADDR  = 0x040;
constexpr std::uintptr_t REG_FEUADDR = 0x044;
constexpr std::uintptr_t REG_IQH     = 0x080;
constexpr std::uintptr_t REG_IQT     = 0x088;
constexpr std::uintptr_t REG_IQA     = 0x090;
constexpr std::uintptr_t REG_IRTA    = 0x0B8;

// GCMD / GSTS bit positions
constexpr std::uint32_t GCMD_TE    = 1U << 31;
constexpr std::uint32_t GCMD_SRTP  = 1U << 30;
constexpr std::uint32_t GCMD_SFL   = 1U << 29;
constexpr std::uint32_t GCMD_WBF   = 1U << 27;
constexpr std::uint32_t GCMD_QIE   = 1U << 26;
constexpr std::uint32_t GCMD_IRE   = 1U << 25;
constexpr std::uint32_t GCMD_SIRTP = 1U << 24;
constexpr std::uint32_t GCMD_CFI   = 1U << 23;
// One-shot bits in GSTS that must be masked to 0 when writing GCMD
constexpr std::uint32_t GCMD_ONESHOT_MASK = GCMD_SRTP | GCMD_SFL | GCMD_WBF | GCMD_SIRTP;

constexpr std::uint32_t FSTS_ALL_RW1C_MASK   = 0x7DU; // Startup clear: PFO(0), AFO(2), APF(3), IQE(4), ICE(5), ITE(6)
constexpr std::uint32_t FSTS_FAULT_RW1C_MASK = 0x0DU; // Fault runtime clear: PFO(0), AFO(2), APF(3) (PPF(1) is RO)
constexpr std::uint32_t FSTS_QI_ERR_MASK     = 0x70U; // IQE(4), ICE(5), ITE(6)
constexpr std::size_t   MAX_DRHD_SCOPES = 32;

struct alignas(16) VtdEntry128 {
    std::uint64_t lo{0};
    std::uint64_t hi{0};
};
static_assert(sizeof(VtdEntry128) == 16);

struct DeviceScopeEntry {
    std::uint8_t type{0}; // 1=Endpoint, 2=Sub-hierarchy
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

DrhdUnit      g_drhds[MAX_DRHD_UNITS]{};
std::size_t   g_drhd_count        = 0;
bool          g_iommu_enabled     = false;
std::uint8_t  g_iommu_pt_levels   = 4;
std::uint8_t  g_iommu_aw_bits     = 2;
bool          g_iommu_caching_mode = false;
bool          g_iommu_non_coherent = false;
bool          g_iommu_has_rwbf     = false;
std::uint16_t g_max_domains       = MAX_DOMAINS;

bool g_context_cache_flush_pending = false;
bool g_iotlb_flush_pending         = false;
bool g_iec_flush_pending           = false;
bool g_wbf_pending                 = false;

// Domain ID bitmap (1..g_max_domains-1; 0 reserved)
constexpr std::size_t DID_BITMAP_WORDS = (MAX_DOMAINS + 63) / 64;
std::uint64_t g_did_bitmap[DID_BITMAP_WORDS]{};
std::uint64_t g_pending_free_did_bitmap[DID_BITMAP_WORDS]{};

void did_bitmap_mark_pending(std::uint64_t (&pending_bitmap)[DID_BITMAP_WORDS],
                             std::uint16_t did, std::uint16_t max_domains) {
    if (did == 0 || did >= max_domains || did >= MAX_DOMAINS) return;
    pending_bitmap[did / 64] |= (1ULL << (did % 64));
}

bool did_bitmap_has_pending(const std::uint64_t (&pending_bitmap)[DID_BITMAP_WORDS]) {
    for (std::size_t w = 0; w < DID_BITMAP_WORDS; ++w) {
        if (pending_bitmap[w] != 0) return true;
    }
    return false;
}

void did_bitmap_reclaim_pending(std::uint64_t (&used_bitmap)[DID_BITMAP_WORDS],
                                std::uint64_t (&pending_bitmap)[DID_BITMAP_WORDS]) {
    for (std::size_t w = 0; w < DID_BITMAP_WORDS; ++w) {
        std::uint64_t mask = pending_bitmap[w];
        if (mask != 0) {
            used_bitmap[w] &= ~mask;
            pending_bitmap[w] = 0;
        }
    }
}

FaultCallbackFn g_fault_callback = nullptr;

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

void clear_fault_record_overflow(const DrhdUnit& u, std::uint16_t idx) {
    std::uintptr_t fr_off = static_cast<std::uintptr_t>(u.fro_offset) + static_cast<std::uintptr_t>(idx) * 16ULL;
    mmio_write64(u, fr_off + 8, 1ULL << 63);
}

void flush_write_buffer(const DrhdUnit& u) {
    if (!u.rwbf) return;
    if (!GcmdReg::trigger_oneshot(u, GCMD_WBF, /*wait_cleared=*/true)) {
        kernel_panic("IOMMU: WBF timeout");
    }
}

// Publish: write upper 64 bits (DID/AW or SID/SVT) first, barrier, then lower 64 bits (Present).
void publish_vtd_entry(const DrhdUnit& u, VtdEntry128& entry, std::uint64_t lo, std::uint64_t hi) {
    entry.hi = hi;
    __asm__ volatile("" ::: "memory");
    entry.lo = lo;
    clflush_range(&entry, sizeof(VtdEntry128));
    flush_write_buffer(u);
}

// Clear: zero lower 64 bits (Present) first, barrier, then upper 64 bits.
void clear_vtd_entry(const DrhdUnit& u, VtdEntry128& entry) {
    entry.lo = 0;
    __asm__ volatile("" ::: "memory");
    entry.hi = 0;
    clflush_range(&entry, sizeof(VtdEntry128));
    flush_write_buffer(u);
}

void write_qi_descriptor(VtdEntry128& slot, std::uint64_t lo, std::uint64_t hi) {
    slot.lo = lo;
    slot.hi = hi;
    clflush_range(&slot, sizeof(VtdEntry128));
}

void register_invalidate_context_and_iotlb(const DrhdUnit& u) {
    mmio_write64(u, REG_CCMD, (1ULL << 63) | (1ULL << 61));
    for (std::uint32_t spin = 0; spin < 10000000; ++spin) {
        if ((mmio_read64(u, REG_CCMD) & (1ULL << 63)) == 0) break;
        __asm__ volatile("pause");
    }

    std::uintptr_t iotlb_reg = static_cast<std::uintptr_t>(u.iro_offset) + 8;
    mmio_write64(u, iotlb_reg, (1ULL << 63) | (1ULL << 60) | (1ULL << 49) | (1ULL << 48));
    for (std::uint32_t spin = 0; spin < 10000000; ++spin) {
        if ((mmio_read64(u, iotlb_reg) & (1ULL << 63)) == 0) break;
        __asm__ volatile("pause");
    }
}

void qi_enqueue(DrhdUnit& u, std::uint64_t lo, std::uint64_t hi) {
    std::size_t idx = u.qi_tail_idx & 0xFFU;
    std::uint64_t iqh = mmio_read64(u, REG_IQH);
    if (is_qi_ring_full(idx, iqh)) {
        kernel_panic("IOMMU: QI ring full");
    }
    write_qi_descriptor(u.qi_ring_virt[idx], lo, hi);
    u.qi_tail_idx = (idx + 1) & 0xFFU;
}

bool qi_flush_sync(DrhdUnit& u, bool inv_ctx, bool inv_iotlb, bool inv_iec) {
    if (!u.has_qi || !u.qi_ring_virt || !u.qi_wait_virt) {
        if (inv_ctx || inv_iotlb) {
            register_invalidate_context_and_iotlb(u);
        }
        return true;
    }

    if (!inv_ctx && !inv_iotlb && !inv_iec) {
        return true;
    }

    if (inv_ctx) {
        // Context-cache Global Invalidation (type=1, G=01b)
        qi_enqueue(u, 0x1ULL | (1ULL << 4), 0ULL);
    }
    if (inv_iotlb) {
        // IOTLB Global Invalidation (type=2, G=01b, DW=1, DR=1)
        qi_enqueue(u, 0x2ULL | (1ULL << 4) | (1ULL << 6) | (1ULL << 7), 0ULL);
    }
    if (inv_iec && u.has_ir) {
        // Interrupt Entry Cache Global Invalidation (type=4, G=0)
        qi_enqueue(u, 0x4ULL, 0ULL);
    }

    std::uint32_t seq = ++u.qi_wait_seq;
    if (seq == 0) seq = ++u.qi_wait_seq;

    // Wait Descriptor (type=5, SW=1, FN=1, StatusData=seq)
    std::uint64_t wait_lo = 0x5ULL | (1ULL << 5) | (1ULL << 6) | (static_cast<std::uint64_t>(seq) << 32);
    qi_enqueue(u, wait_lo, static_cast<std::uint64_t>(u.qi_wait_phys.raw()));

    __asm__ volatile("" ::: "memory");
    mmio_write64(u, REG_IQT, static_cast<std::uint64_t>(u.qi_tail_idx) << 4);

    for (std::uint32_t spin = 0; spin < 10000000; ++spin) {
        if (*u.qi_wait_virt == seq) {
            return true;
        }
        std::uint32_t fsts = FstsReg::read(u);
        if (FstsReg::has_qi_error(fsts)) {
            dprint("[IOMMU] ERROR: QI fault detected FSTS=0x");
            dprint_hex(fsts);
            dprint("\n\r");
            return false;
        }
        __asm__ volatile("pause");
    }
    dprint("[IOMMU] WARNING: QI wait timeout!\n\r");
    return false;
}

bool scope_matches_device(const DeviceScopeEntry& s, std::uint8_t bus, std::uint8_t dev, std::uint8_t func) {
    if (s.type == 1) {
        return s.bus == bus && s.dev == dev && s.func == func;
    }
    if (s.type == 2) {
        if (s.bus == bus && s.dev == dev && s.func == func) return true;
        if (s.sub_bus_start != 0 && bus >= s.sub_bus_start && bus <= s.sub_bus_end) {
            return true;
        }
    }
    return false;
}

int find_drhd_index_in(
    const DrhdUnit* units, std::size_t count,
    std::uint16_t segment, std::uint8_t bus, std::uint8_t dev, std::uint8_t func) {
    // Priority 1: Explicit Device Scope match (Type 1 Endpoint or Type 2 Sub-hierarchy).
    // If an explicit match exists on a non-active unit, NEVER fall back to INCLUDE_PCI_ALL.
    for (std::size_t i = 0; i < count; ++i) {
        const DrhdUnit& u = units[i];
        if (u.segment != segment) continue;
        for (std::size_t s = 0; s < u.scope_count; ++s) {
            if (scope_matches_device(u.scopes[s], bus, dev, func)) {
                return u.active ? static_cast<int>(i) : -1;
            }
        }
    }
    // Priority 2: INCLUDE_PCI_ALL unit on the same PCI segment
    for (std::size_t i = 0; i < count; ++i) {
        const DrhdUnit& u = units[i];
        if (!u.active || u.segment != segment) continue;
        if (u.include_pci_all) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

DrhdUnit* find_drhd_for_device(std::uint16_t segment, std::uint8_t bus, std::uint8_t dev, std::uint8_t func) {
    int idx = find_drhd_index_in(g_drhds, g_drhd_count, segment, bus, dev, func);
    return (idx >= 0) ? &g_drhds[idx] : nullptr;
}

void* alloc_boot_pages(const BootTableAllocator& alloc, std::size_t page_count,
                       PhysFrame& out_frame, bool zero) {
    if (!alloc.alloc_pages) return nullptr;
    std::uintptr_t raw_phys = 0;
    void* virt = alloc.alloc_pages(alloc.ctx, page_count, raw_phys, zero);
    if (!virt) return nullptr;
    if (!PhysFrame::try_from_raw(raw_phys, out_frame)) {
        return nullptr;
    }
    return virt;
}

void* alloc_boot_bytes(const BootTableAllocator& alloc, std::size_t size,
                       std::size_t align, bool zero) {
    if (!alloc.alloc_bytes) return nullptr;
    return alloc.alloc_bytes(alloc.ctx, size, align, zero);
}

bool ensure_context_table_for_unit(DrhdUnit& u, std::uint8_t bus, const BootTableAllocator& alloc) {
    if (!u.root_table_virt) return false;
    if (u.context_tables_virt[bus] != nullptr) return true;

    PhysFrame ctx_phys{};
    void* ctx_virt = alloc_boot_pages(alloc, 1, ctx_phys, true);
    if (!ctx_virt) return false;

    u.context_tables_phys[bus] = ctx_phys;
    u.context_tables_virt[bus] = reinterpret_cast<VtdEntry128*>(ctx_virt);
    clflush_range(u.context_tables_virt[bus], 4096);

    publish_vtd_entry(u, u.root_table_virt[bus], ctx_phys.raw() | 0x1ULL, 0ULL); // Present
    if (g_iommu_caching_mode) {
        mark_context_cache_flush_pending();
    }
    return true;
}

void parse_drhd_device_scopes(
    DrhdUnit& unit,
    const std::uint8_t* drhd_base,
    std::size_t drhd_len,
    PCIe::MemorymappedConfigurationSpaceDescriptionTable* mcfg) {
    std::size_t off = sizeof(ACPI::DmarDrhd);
    while (off + sizeof(ACPI::DmarDeviceScope) <= drhd_len) {
        ACPI::DmarDeviceScope ds{};
        __builtin_memcpy(&ds, drhd_base + off, sizeof(ds));
        if (ds.Length < sizeof(ACPI::DmarDeviceScope) || off + ds.Length > drhd_len) {
            break;
        }
        std::size_t path_bytes = ds.Length - sizeof(ACPI::DmarDeviceScope);
        if ((path_bytes & 1U) == 0 && path_bytes >= 2 && (ds.Type == 1 || ds.Type == 2)) {
            const std::uint8_t* path = drhd_base + off + sizeof(ACPI::DmarDeviceScope);
            std::size_t hop_count = path_bytes / 2;
            std::uint8_t cur_bus = ds.StartBusNumber;
            bool path_ok = true;

            for (std::size_t h = 0; h + 1 < hop_count; ++h) {
                std::uint8_t h_dev = path[h * 2];
                std::uint8_t h_func = path[h * 2 + 1];
                if (h_dev >= 32 || h_func >= 8) {
                    kernel_panic("IOMMU: invalid DMAR Device Scope intermediate hop BDF");
                }
                auto cfg = pci::PciEcamView::from_mcfg(mcfg, unit.segment, cur_bus, h_dev, h_func);
                if (!cfg) {
                    path_ok = false;
                    break;
                }
                std::uint16_t vid = cfg.read16(0x00);
                std::uint8_t ht = cfg.read8(0x0E) & 0x7FU;
                if (vid == 0xFFFFU || vid == 0x0000U || ht == 0) {
                    path_ok = false;
                    break;
                }
                cur_bus = cfg.read8(0x19);
            }

            if (path_ok) {
                std::uint8_t t_dev = path[(hop_count - 1) * 2];
                std::uint8_t t_func = path[(hop_count - 1) * 2 + 1];
                if (t_dev >= 32 || t_func >= 8) {
                    kernel_panic("IOMMU: invalid DMAR Device Scope target BDF");
                }
                if (unit.scope_count >= MAX_DRHD_SCOPES) {
                    kernel_panic("IOMMU: MAX_DRHD_SCOPES exceeded");
                }
                DeviceScopeEntry entry{};
                entry.type = ds.Type;
                entry.bus = cur_bus;
                entry.dev = t_dev;
                entry.func = t_func;
                if (ds.Type == 2) {
                    auto cfg = pci::PciEcamView::from_mcfg(mcfg, unit.segment, cur_bus, t_dev, t_func);
                    if (cfg) {
                        std::uint16_t vid = cfg.read16(0x00);
                        std::uint8_t ht = cfg.read8(0x0E) & 0x7FU;
                        if (vid != 0xFFFFU && vid != 0x0000U && ht != 0) {
                            entry.sub_bus_start = cfg.read8(0x19);
                            entry.sub_bus_end = cfg.read8(0x1A);
                        }
                    }
                }
                unit.scopes[unit.scope_count++] = entry;
            }
        }
        off += ds.Length;
    }
}

bool init_drhd_unit(DrhdUnit& u, const BootTableAllocator& alloc) {
    u.reg_virt = reinterpret_cast<std::uintptr_t>(phys_to_virt(u.reg_phys));
    u.cap = mmio_read64(u, REG_CAP);
    u.ecap = mmio_read64(u, REG_ECAP);

    u.rwbf = (u.cap & (1ULL << 4)) != 0;
    u.has_qi = (u.ecap & (1ULL << 1)) != 0;
    u.has_ir = ((u.ecap & (1ULL << 3)) != 0) && u.has_qi;
    u.non_coherent = (u.ecap & (1ULL << 0)) == 0;
    u.caching_mode = (u.cap & (1ULL << 7)) != 0;
    u.iro_offset = static_cast<std::uint16_t>(((u.ecap >> 8) & 0x3FFULL) * 16ULL);
    u.fro_offset = static_cast<std::uint16_t>(((u.cap >> 24) & 0x3FFULL) * 16ULL);
    u.nfr_count  = static_cast<std::uint16_t>(((u.cap >> 40) & 0xFFULL) + 1ULL);

    std::size_t fro_end = (static_cast<std::size_t>(u.fro_offset) + static_cast<std::size_t>(u.nfr_count) * 16ULL + 4095ULL) & ~4095ULL;
    std::size_t iro_end = (static_cast<std::size_t>(u.iro_offset) + 16ULL + 4095ULL) & ~4095ULL;
    std::size_t sz = 4096ULL;
    if (fro_end > sz) sz = fro_end;
    if (iro_end > sz) sz = iro_end;
    u.mmio_size = sz;

    if (u.rwbf) g_iommu_has_rwbf = true;
    if (u.caching_mode) g_iommu_caching_mode = true;
    if (u.non_coherent) g_iommu_non_coherent = true;

    std::uint8_t nd = static_cast<std::uint8_t>(u.cap & 0x7ULL);
    std::uint32_t unit_domains = (nd <= 6) ? (16U << (2U * nd)) : MAX_DOMAINS;
    if (unit_domains > MAX_DOMAINS) unit_domains = MAX_DOMAINS;
    if (unit_domains < g_max_domains) g_max_domains = static_cast<std::uint16_t>(unit_domains);

    // Allocate Root Table (4 KiB), QI Ring (4 KiB), QI Wait Flag (64B), IRTE Table (4 KiB)
    void* root_virt = alloc_boot_pages(alloc, 1, u.root_table_phys, true);
    if (!root_virt) return false;
    u.root_table_virt = reinterpret_cast<VtdEntry128*>(root_virt);
    clflush_range(u.root_table_virt, 4096);

    if (u.has_qi) {
        void* qi_virt = alloc_boot_pages(alloc, 1, u.qi_ring_phys, true);
        if (!qi_virt) return false;
        u.qi_ring_virt = reinterpret_cast<VtdEntry128*>(qi_virt);
        void* wait_virt = alloc_boot_bytes(alloc, 64, 64, true);
        if (!wait_virt) return false;
        u.qi_wait_virt = reinterpret_cast<volatile std::uint32_t*>(wait_virt);
        u.qi_wait_phys = virt_to_phys_direct(wait_virt);
    }

    if (u.has_ir) {
        void* irte_virt = alloc_boot_pages(alloc, 1, u.irte_table_phys, true);
        if (!irte_virt) return false;
        u.irte_table_virt = reinterpret_cast<VtdEntry128*>(irte_virt);
        clflush_range(u.irte_table_virt, 4096);
    }

    // Pre-allocate Context Table for Bus 0 on this DRHD unit
    if (!ensure_context_table_for_unit(u, 0, alloc)) {
        return false;
    }

    // Ensure TE/IRE/QIE are off before reconfiguring tables
    std::uint32_t gsts = GcmdReg::read_status(u);
    if ((gsts & GCMD_TE) && !GcmdReg::update_persistent(u, 0, GCMD_TE)) return false;
    if ((gsts & GCMD_IRE) && !GcmdReg::update_persistent(u, 0, GCMD_IRE)) return false;
    if ((gsts & GCMD_QIE) && !GcmdReg::update_persistent(u, 0, GCMD_QIE)) return false;

    // 1. Configure Primary Fault Reporting (vector = IOMMU_FAULT_VECTOR)
    for (std::uint16_t i = 0; i < u.nfr_count; ++i) {
        std::uintptr_t fr_off = static_cast<std::uintptr_t>(u.fro_offset) + static_cast<std::uintptr_t>(i) * 16ULL;
        std::uint64_t hi = mmio_read64(u, fr_off + 8);
        if (hi & (1ULL << 63)) {
            clear_fault_record_overflow(u, i);
        }
    }
    FstsReg::clear_all_rw1c(u);
    mmio_write32(u, REG_FEUADDR, 0);
    mmio_write32(u, REG_FEADDR, 0xFEE00000U | (static_cast<std::uint32_t>(oz::x86_64::getLocalAPICID()) << 12));
    mmio_write32(u, REG_FEDATA, oz::x86_64::IOMMU_FAULT_VECTOR);
    mmio_write32(u, REG_FECTL, 0); // Unmask primary fault interrupt

    // 2. Set Root Table Address & latch via SRTP
    flush_write_buffer(u);
    mmio_write64(u, REG_RTADDR, u.root_table_phys.raw());
    if (!GcmdReg::trigger_oneshot(u, GCMD_SRTP)) {
        dprint("[IOMMU] ERROR: GCMD.SRTP timeout\n\r");
        return false;
    }

    // 3. Global Context & IOTLB invalidation before enabling QI
    register_invalidate_context_and_iotlb(u);

    // 4. Enable Queued Invalidation (QI)
    if (u.has_qi) {
        mmio_write64(u, REG_IQT, 0);
        mmio_write64(u, REG_IQA, u.qi_ring_phys.raw()); // QS=0 (4 KiB = 256 descriptors), DW=0 (128-bit)
        u.qi_tail_idx = 0;
        if (!GcmdReg::update_persistent(u, GCMD_QIE)) {
            dprint("[IOMMU] ERROR: GCMD.QIE timeout\n\r");
            return false;
        }
    }

    // 5. Set empty IRTE table (all Not-Present -> default deny) & enable Interrupt Remapping
    if (u.has_ir) {
        // IRTA: S = 7 -> 2^(7+1) = 256 entries, EIME = 0 (xAPIC mode)
        mmio_write64(u, REG_IRTA, u.irte_table_phys.raw() | 7ULL);
        if (!GcmdReg::trigger_oneshot(u, GCMD_SIRTP)) {
            dprint("[IOMMU] ERROR: GCMD.SIRTP timeout\n\r");
            return false;
        }
        if (!qi_flush_sync(u, true, true, true)) {
            return false;
        }
        // Ensure CFI = 0 (Compatibility Format Interrupts blocked) while enabling IRE
        if (!GcmdReg::update_persistent(u, GCMD_IRE, GCMD_CFI)) {
            dprint("[IOMMU] ERROR: GCMD.IRE timeout\n\r");
            return false;
        }
    } else {
        if (!qi_flush_sync(u, true, true, false)) {
            return false;
        }
    }

    // 6. Enable DMA Translation (TE)
    if (!GcmdReg::update_persistent(u, GCMD_TE)) {
        dprint("[IOMMU] ERROR: GCMD.TE timeout\n\r");
        return false;
    }

    u.active = true;
    return true;
}

std::optional<std::uint16_t> allocate_domain_id_raw() {
    for (std::uint16_t did = 1; did < g_max_domains; ++did) {
        std::size_t w = did / 64;
        std::size_t b = did % 64;
        if ((g_did_bitmap[w] & (1ULL << b)) == 0) {
            g_did_bitmap[w] |= (1ULL << b);
            return did;
        }
    }
    return std::nullopt;
}

void defer_free_domain_id_raw(std::uint16_t did) {
    if (did == 0 || did >= g_max_domains) return;
    did_bitmap_mark_pending(g_pending_free_did_bitmap, did, g_max_domains);
    mark_context_cache_flush_pending();
    mark_iotlb_flush_pending();
}

std::optional<std::uint16_t> allocate_irte_raw(std::uint16_t segment, std::uint16_t source_id,
                                                 std::uint8_t vector, std::uint8_t apic_id, bool trigger_level) {
    if (!g_iommu_enabled) return std::nullopt;
    std::uint8_t bus = static_cast<std::uint8_t>(source_id >> 8);
    std::uint8_t dev = static_cast<std::uint8_t>((source_id >> 3) & 0x1FU);
    std::uint8_t func = static_cast<std::uint8_t>(source_id & 0x7U);
    DrhdUnit* u = find_drhd_for_device(segment, bus, dev, func);
    if (!u || !u->active || !u->has_ir || !u->irte_table_virt) return std::nullopt;

    for (std::size_t idx = 0; idx < IRTE_COUNT; ++idx) {
        std::size_t w = idx / 64;
        std::size_t b = idx % 64;
        if ((u->irte_used_bitmap[w] & (1ULL << b)) == 0) {
            u->irte_used_bitmap[w] |= (1ULL << b);
            // xAPIC mode (EIME=0): Destination ID resides in bits [47:40]
            std::uint64_t lo = 0x1ULL                                         // Present=1
                             | (trigger_level ? (1ULL << 4) : 0ULL)           // TM
                             | (static_cast<std::uint64_t>(vector) << 16)     // V
                             | (static_cast<std::uint64_t>(apic_id) << 40);   // DST (xAPIC)
            std::uint64_t hi = static_cast<std::uint64_t>(source_id)          // SID [15:0]
                             | (1ULL << 18);                                  // SVT=01b, SQ=00b
            publish_vtd_entry(*u, u->irte_table_virt[idx], lo, hi);
            mark_iec_flush_pending();
            return static_cast<std::uint16_t>(idx);
        }
    }
    return std::nullopt;
}

void free_irte_raw(std::uint16_t segment, std::uint16_t source_id, std::uint16_t irte_index) {
    if (!g_iommu_enabled || irte_index >= IRTE_COUNT) return;
    std::uint8_t bus = static_cast<std::uint8_t>(source_id >> 8);
    std::uint8_t dev = static_cast<std::uint8_t>((source_id >> 3) & 0x1FU);
    std::uint8_t func = static_cast<std::uint8_t>(source_id & 0x7U);
    DrhdUnit* u = find_drhd_for_device(segment, bus, dev, func);
    if (!u || !u->active || !u->has_ir || !u->irte_table_virt) return;

    std::size_t idx = static_cast<std::size_t>(irte_index);
    clear_vtd_entry(*u, u->irte_table_virt[idx]);
    // Defer clearing irte_used_bitmap until qi_flush_sync(..., inv_iec=true) succeeds
    u->pending_free_irte_bitmap[idx / 64] |= (1ULL << (idx % 64));
    mark_iec_flush_pending();
}

} // namespace

void init(void* rsdp_virt, const BootTableAllocator& alloc) {
    g_drhd_count = 0;
    g_iommu_enabled = false;
    g_iommu_pt_levels = 4;
    g_iommu_aw_bits = 2;
    g_iommu_caching_mode = false;
    g_iommu_non_coherent = false;
    g_iommu_has_rwbf = false;
    g_max_domains = MAX_DOMAINS;
    g_context_cache_flush_pending = false;
    g_iotlb_flush_pending = false;
    g_iec_flush_pending = false;
    g_wbf_pending = false;
    for (auto& w : g_pending_free_did_bitmap) w = 0;
    for (auto& w : g_did_bitmap) w = 0;
    g_did_bitmap[0] |= 1ULL; // Domain ID 0 reserved (unassigned)

    if (!rsdp_virt) return;
    auto* rsdp = reinterpret_cast<ACPI::RootSystemDescriptionPointer*>(rsdp_virt);
    if (!ACPIUtils::isValidRsdpV2(rsdp)) return;
    auto* xsdt = phys_to_virt<ACPI::ExtendedSystemDescriptionTable>(PhysAddr::from_raw(rsdp->XsdtAddress));
    ACPIUtils::ExtendedSystemDescriptionTableWrapper xsdt_wrap(xsdt);

    auto* mcfg = xsdt_wrap.getTable<PCIe::MemorymappedConfigurationSpaceDescriptionTable>();
    auto* dmar = xsdt_wrap.getTable<ACPI::DmarTable>();
    if (!dmar) {
        dprint("[IOMMU] ACPI DMAR table not found; IOMMU disabled.\n\r");
        return;
    }

    // First pass: scan DMAR structures for DRHDs and RMRRs
    const auto* base = reinterpret_cast<const std::uint8_t*>(dmar);
    std::size_t offset = sizeof(ACPI::DmarTable);
    std::size_t total_len = dmar->SDTH.Length;

    while (offset + sizeof(ACPI::DmarRemappingHeader) <= total_len) {
        ACPI::DmarRemappingHeader hdr{};
        __builtin_memcpy(&hdr, base + offset, sizeof(hdr));
        if (hdr.Length < sizeof(ACPI::DmarRemappingHeader) || offset + hdr.Length > total_len) {
            break;
        }
        if (hdr.Type == 0 && hdr.Length >= sizeof(ACPI::DmarDrhd)) {
            ACPI::DmarDrhd drhd{};
            __builtin_memcpy(&drhd, base + offset, sizeof(drhd));
            PhysFrame drhd_reg_frame{};
            if (drhd.RegisterBaseAddress == 0 ||
                !PhysFrame::try_from_raw(drhd.RegisterBaseAddress, drhd_reg_frame)) {
                kernel_panic("IOMMU: invalid DRHD RegisterBaseAddress");
            }
            if (g_drhd_count >= MAX_DRHD_UNITS) {
                kernel_panic("IOMMU: MAX_DRHD_UNITS exceeded");
            }
            DrhdUnit& unit = g_drhds[g_drhd_count++];
            unit = DrhdUnit{};
            unit.flags = drhd.Flags;
            unit.include_pci_all = (drhd.Flags & 0x1U) != 0;
            unit.segment = drhd.SegmentNumber;
            unit.reg_phys = drhd_reg_frame;
            unit.mmio_size = 4096;
            parse_drhd_device_scopes(unit, base + offset, hdr.Length, mcfg);
        } else if (hdr.Type == 1 && hdr.Length >= sizeof(ACPI::DmarRmrr)) {
            ACPI::DmarRmrr rmrr{};
            __builtin_memcpy(&rmrr, base + offset, sizeof(rmrr));
            dprint("[IOMMU] WARNING: ACPI DMAR RMRR detected (ignored in Phase 1): base=0x");
            dprint_hex(rmrr.BaseAddress);
            dprint(" limit=0x");
            dprint_hex(rmrr.LimitAddress);
            dprint("\n\r");
        }
        offset += hdr.Length;
    }

    if (g_drhd_count == 0) {
        dprint("[IOMMU] No DRHD units in DMAR; IOMMU disabled.\n\r");
        return;
    }

    // Determine common SAGAW across all DRHDs (prefer 48-bit / 4-level, fallback 39-bit / 3-level)
    bool all_48 = true;
    bool all_39 = true;
    for (std::size_t i = 0; i < g_drhd_count; ++i) {
        auto vreg = reinterpret_cast<std::uintptr_t>(phys_to_virt(g_drhds[i].reg_phys));
        std::uint64_t cap = *reinterpret_cast<const volatile std::uint64_t*>(vreg + REG_CAP);
        std::uint32_t sagaw = static_cast<std::uint32_t>((cap >> 8) & 0x1FULL);
        if ((sagaw & (1U << 2)) == 0) all_48 = false;
        if ((sagaw & (1U << 1)) == 0) all_39 = false;
    }
    if (all_48) {
        g_iommu_pt_levels = 4;
        g_iommu_aw_bits   = 2; // 010b = 48-bit AGAW
    } else if (all_39) {
        g_iommu_pt_levels = 3;
        g_iommu_aw_bits   = 1; // 001b = 39-bit AGAW
    } else {
        kernel_panic("IOMMU: DRHDs do not share supported SAGAW (39/48-bit)");
    }

    // Initialize ALL DRHD units (Fail-Closed: partial initialization is forbidden)
    std::size_t active_units = 0;
    bool all_ire = true;
    for (std::size_t i = 0; i < g_drhd_count; ++i) {
        if (!init_drhd_unit(g_drhds[i], alloc)) {
            kernel_panic("IOMMU: failed to initialize DRHD unit");
        }
        ++active_units;
        if (!g_drhds[i].has_ir) all_ire = false;
    }

    // Pre-allocate Context Tables per discovered PCI function (and bridge alias bus)
    if (mcfg) {
        std::size_t mcfg_cnt = mcfg->size();
        for (std::size_t i = 0; i < mcfg_cnt; ++i) {
            auto* desc = mcfg->getDescription(i);
            std::uint64_t base_addr = desc->getBaseAddress();
            if (base_addr == 0 || (base_addr & 0xFFFULL) != 0) continue;
            std::uint16_t seg = desc->PCISegmentGroupNumber;
            for (std::uint32_t b = desc->StartPCIBusNumber; b <= desc->EndPCIBusNumber; ++b) {
                for (std::uint8_t dev = 0; dev < 32; ++dev) {
                    auto f0_cfg = pci::PciEcamView::from_phys(
                        PhysAddr::from_raw(desc->getEcamPhys(static_cast<std::uint8_t>(b), dev, 0)));
                    std::uint16_t f0_vid = f0_cfg.read16(0x00);
                    if (f0_vid == 0xFFFFU || f0_vid == 0x0000U) continue;

                    std::uint8_t max_func = (f0_cfg.read8(0x0E) & 0x80U) ? 8 : 1;
                    for (std::uint8_t func = 0; func < max_func; ++func) {
                        auto cfg = pci::PciEcamView::from_phys(
                            PhysAddr::from_raw(desc->getEcamPhys(static_cast<std::uint8_t>(b), dev, func)));
                        std::uint16_t vid = cfg.read16(0x00);
                        if (vid == 0xFFFFU || vid == 0x0000U) continue;

                        if (!ensure_context_table(seg, static_cast<std::uint8_t>(b), dev, func, alloc)) {
                            kernel_panic("IOMMU: failed to pre-allocate Context Table");
                        }

                        // Pre-allocate Context Table for secondary bus of legacy PCI-to-PCI, PCIe-to-PCI(7), or Reverse(8) bridges
                        std::uint8_t ht = cfg.read8(0x0E) & 0x7FU;
                        if (ht != 0) {
                            std::uint8_t pcie_off = 0;
                            bool has_pcie_cap = cfg.find_std_cap(0x10, pcie_off);
                            std::uint8_t port_type = 0;
                            if (has_pcie_cap) {
                                std::uint16_t pcie_caps = cfg.read16(static_cast<std::uint16_t>(pcie_off + 2));
                                port_type = static_cast<std::uint8_t>((pcie_caps >> 4) & 0xFU);
                            }
                            if (!has_pcie_cap || port_type == 7 || port_type == 8) {
                                std::uint8_t sec_bus = cfg.read8(0x19);
                                if (sec_bus != 0) {
                                    if (!ensure_context_table(seg, sec_bus, 0, 0, alloc)) {
                                        kernel_panic("IOMMU: failed to pre-allocate alias Context Table");
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    g_iommu_enabled = true;
    flush_iotlb_if_pending();
    dprint("[IOMMU] Intel VT-d enabled: units=");
    dprint_dec(active_units);
    dprint(" pt_levels=");
    dprint_dec(g_iommu_pt_levels);
    dprint(" max_domains=");
    dprint_dec(g_max_domains);
    dprint(" CM=");
    dprint_dec(g_iommu_caching_mode ? 1 : 0);
    dprint(" non_coherent=");
    dprint_dec(g_iommu_non_coherent ? 1 : 0);
    dprint(" IRE=");
    dprint_dec(all_ire ? 1 : 0);
    dprint(" TE=1\n\r");
}

bool ensure_context_table(std::uint16_t segment, std::uint8_t bus, std::uint8_t dev, std::uint8_t func,
                          const BootTableAllocator& alloc) {
    if (dev >= 32 || func >= 8) return false;
    DrhdUnit* u = find_drhd_for_device(segment, bus, dev, func);
    if (!u) return false;
    return ensure_context_table_for_unit(*u, bus, alloc);
}

bool is_enabled() { return g_iommu_enabled; }
std::uint8_t pt_levels() { return g_iommu_pt_levels; }
std::uint8_t aw_bits() { return g_iommu_aw_bits; }
bool is_caching_mode() { return g_iommu_caching_mode; }
bool is_non_coherent() { return g_iommu_non_coherent; }
std::uint16_t max_domains() { return g_max_domains; }

void clflush_range(const void* addr, std::size_t bytes) {
    if (!g_iommu_non_coherent || !addr || bytes == 0) return;
    std::uintptr_t start = reinterpret_cast<std::uintptr_t>(addr) & ~63ULL;
    std::uintptr_t end   = (reinterpret_cast<std::uintptr_t>(addr) + bytes + 63ULL) & ~63ULL;
    for (std::uintptr_t p = start; p < end; p += 64) {
        __asm__ volatile("clflush (%0)" :: "r"(p) : "memory");
    }
    __asm__ volatile("mfence" ::: "memory");
}

bool is_drhd_mmio_overlap(std::uintptr_t base, std::size_t size) {
    if (size == 0) return false;
    std::uintptr_t end = (base > SIZE_MAX - size) ? SIZE_MAX : (base + size);
    for (std::size_t i = 0; i < g_drhd_count; ++i) {
        std::uintptr_t mmio_start = g_drhds[i].reg_phys.raw();
        std::size_t msize = g_drhds[i].mmio_size;
        std::uintptr_t mmio_end = (mmio_start > SIZE_MAX - msize) ? SIZE_MAX : (mmio_start + msize);
        if (base < mmio_end && end > mmio_start) {
            return true;
        }
    }
    return false;
}

std::size_t drhd_count() { return g_drhd_count; }
std::uintptr_t drhd_mmio_base(std::size_t idx) {
    return (idx < g_drhd_count) ? g_drhds[idx].reg_phys.raw() : 0;
}
std::size_t drhd_mmio_size(std::size_t idx) {
    return (idx < g_drhd_count) ? g_drhds[idx].mmio_size : 0;
}

UniqueDomainId UniqueDomainId::allocate() {
    auto did = allocate_domain_id_raw();
    return did ? UniqueDomainId(*did) : UniqueDomainId{};
}

void UniqueDomainId::reset() noexcept {
    if (did_ != 0) {
        if (g_iommu_enabled) {
            defer_free_domain_id_raw(did_);
        }
        did_ = 0;
    }
}

UniqueIrte UniqueIrte::allocate(std::uint16_t segment, std::uint16_t source_id,
                                std::uint8_t vector, std::uint8_t apic_id, bool trigger_level) {
    auto idx = allocate_irte_raw(segment, source_id, vector, apic_id, trigger_level);
    return idx ? UniqueIrte(segment, source_id, static_cast<int>(*idx)) : UniqueIrte{};
}

void UniqueIrte::reset() noexcept {
    if (index_ >= 0) {
        free_irte_raw(segment_, source_id_, static_cast<std::uint16_t>(index_));
        index_ = -1;
    }
}

void mark_context_cache_flush_pending() { g_context_cache_flush_pending = true; }
void mark_iotlb_flush_pending()         { g_iotlb_flush_pending = true; }
void mark_iec_flush_pending()           { g_iec_flush_pending = true; }
void mark_wbf_pending()                 { if (g_iommu_has_rwbf) g_wbf_pending = true; }

void flush_iotlb_if_pending() {
    bool has_pending_irtes = false;
    for (std::size_t i = 0; i < g_drhd_count && !has_pending_irtes; ++i) {
        for (std::size_t w = 0; w < IRTE_COUNT / 64; ++w) {
            if (g_drhds[i].pending_free_irte_bitmap[w] != 0) {
                has_pending_irtes = true;
                break;
            }
        }
    }

    bool has_pending_dids = did_bitmap_has_pending(g_pending_free_did_bitmap);
    bool need_ctx   = g_context_cache_flush_pending || has_pending_dids;
    bool need_iotlb = g_iotlb_flush_pending || has_pending_dids;
    bool need_iec   = g_iec_flush_pending || has_pending_irtes;
    bool need_qi    = need_ctx || need_iotlb || need_iec;

    if (!need_qi && !g_wbf_pending) {
        return;
    }

    if (g_iommu_enabled) {
        for (std::size_t i = 0; i < g_drhd_count; ++i) {
            if (!g_drhds[i].active) continue;
            flush_write_buffer(g_drhds[i]);
            if (need_qi && !qi_flush_sync(g_drhds[i], need_ctx, need_iotlb, need_iec)) {
                std::uint32_t fsts = FstsReg::read(g_drhds[i]);
                dprint("[IOMMU] ERROR: qi_flush_sync failed on DRHD ");
                dprint_dec(i);
                dprint(" FSTS=0x");
                dprint_hex(fsts);
                dprint("\n\r");
                kernel_panic("IOMMU: QI flush failed");
            }
        }
    }

    g_context_cache_flush_pending = false;
    g_iotlb_flush_pending = false;
    g_iec_flush_pending = false;
    g_wbf_pending = false;

    did_bitmap_reclaim_pending(g_did_bitmap, g_pending_free_did_bitmap);

    for (std::size_t i = 0; i < g_drhd_count; ++i) {
        for (std::size_t w = 0; w < IRTE_COUNT / 64; ++w) {
            std::uint64_t mask = g_drhds[i].pending_free_irte_bitmap[w];
            if (mask != 0) {
                g_drhds[i].irte_used_bitmap[w] &= ~mask;
                g_drhds[i].pending_free_irte_bitmap[w] = 0;
            }
        }
    }
}

bool set_context_entry(std::uint16_t segment, std::uint8_t bus, std::uint8_t dev, std::uint8_t func,
                       std::uintptr_t slpt_phys, std::uint16_t did) {
    if (dev >= 32 || func >= 8) return false;
    if (!g_iommu_enabled) return true;
    DrhdUnit* u = find_drhd_for_device(segment, bus, dev, func);
    if (!u || !u->active) return false;
    VtdEntry128* ctx_tbl = u->context_tables_virt[bus];
    if (!ctx_tbl) return false;

    std::size_t idx = (static_cast<std::size_t>(dev) << 3) | static_cast<std::size_t>(func);
    // Write hi first (DID + AW), then lo (SLPTPTR + Present)
    std::uint64_t lo = (slpt_phys & ~0xFFFULL) | 0x1ULL;
    std::uint64_t hi = (static_cast<std::uint64_t>(did) << 8) | static_cast<std::uint64_t>(g_iommu_aw_bits & 0x7U);
    publish_vtd_entry(*u, ctx_tbl[idx], lo, hi);

    if (g_iommu_caching_mode) {
        mark_context_cache_flush_pending();
        mark_iotlb_flush_pending();
    }
    return true;
}

void clear_context_entry(std::uint16_t segment, std::uint8_t bus, std::uint8_t dev, std::uint8_t func) {
    if (dev >= 32 || func >= 8) return;
    if (!g_iommu_enabled) return;
    DrhdUnit* u = find_drhd_for_device(segment, bus, dev, func);
    if (!u || !u->active) return;
    VtdEntry128* ctx_tbl = u->context_tables_virt[bus];
    if (!ctx_tbl) return;

    std::size_t idx = (static_cast<std::size_t>(dev) << 3) | static_cast<std::size_t>(func);
    clear_vtd_entry(*u, ctx_tbl[idx]);
    mark_context_cache_flush_pending();
    mark_iotlb_flush_pending();
}

void set_fault_callback(FaultCallbackFn cb) {
    g_fault_callback = cb;
}

void handle_fault_interrupt() {
    static std::uint64_t s_fault_log_count = 0;
    constexpr std::size_t MAX_DRAIN_ITERS = 64;

    for (std::size_t u_idx = 0; u_idx < g_drhd_count; ++u_idx) {
        DrhdUnit& u = g_drhds[u_idx];
        if (!u.active) continue;

        std::uint32_t pre_fsts = FstsReg::read(u);
        if (FstsReg::has_qi_error(pre_fsts)) {
            dprint("[IOMMU] ERROR: QI error detected in fault interrupt FSTS=0x");
            dprint_hex(pre_fsts);
            dprint("\n\r");
            kernel_panic("IOMMU: QI error in fault interrupt");
        }

        std::size_t iter = 0;
        do {
            for (std::uint16_t i = 0; i < u.nfr_count; ++i) {
                std::uintptr_t fr_off = static_cast<std::uintptr_t>(u.fro_offset) + static_cast<std::uintptr_t>(i) * 16ULL;
                std::uint64_t hi = mmio_read64(u, fr_off + 8);
                if ((hi & (1ULL << 63)) == 0) continue;

                std::uint64_t lo = mmio_read64(u, fr_off);
                bool is_read = (hi & (1ULL << 62)) != 0;
                std::uint8_t reason = static_cast<std::uint8_t>((hi >> 32) & 0xFFULL);
                std::uint16_t sid = static_cast<std::uint16_t>(hi & 0xFFFFULL);
                std::uint64_t fi = lo & ~0xFFFULL;

                ++s_fault_log_count;
                if (s_fault_log_count <= 16 || (s_fault_log_count & 0x3FFULL) == 0) {
                    dprint("[IOMMU FAULT] seg=");
                    dprint_dec(u.segment);
                    dprint(" sid=0x");
                    dprint_hex(sid);
                    dprint(" reason=0x");
                    dprint_hex(reason);
                    dprint(is_read ? " R" : " W");
                    dprint(" addr=0x");
                    dprint_hex(fi);
                    dprint("\n\r");
                }

                // Clear F bit (RW1C)
                clear_fault_record_overflow(u, i);

                if (g_fault_callback) {
                    g_fault_callback(u.segment, sid, fi, reason, is_read);
                }
            }

            // Re-read FSTS after clearing fault records and clear only Fault RW1C bits
            std::uint32_t post_fsts = FstsReg::read(u);
            if (FstsReg::has_qi_error(post_fsts)) {
                dprint("[IOMMU] ERROR: QI error detected during fault drain FSTS=0x");
                dprint_hex(post_fsts);
                dprint("\n\r");
                kernel_panic("IOMMU: QI error in fault interrupt");
            }
            FstsReg::clear_fault_rw1c(u, post_fsts);
            ++iter;
        } while (FstsReg::has_pending_fault(FstsReg::read(u)) && iter < MAX_DRAIN_ITERS);
    }
}

#ifdef OZ_DEBUG
int test_iommu_internal_invariants() {
    // 1. Multiple DRHD: explicit scope match on inactive unit must NOT fall back to INCLUDE_PCI_ALL
    DrhdUnit units[2]{};
    units[0].active = false;
    units[0].segment = 0;
    units[0].scope_count = 1;
    units[0].scopes[0] = {1, 0, 2, 0, 0, 0};

    units[1].active = true;
    units[1].include_pci_all = true;
    units[1].segment = 0;

    if (find_drhd_index_in(units, 2, 0, 0, 2, 0) != -1) return 1;
    if (find_drhd_index_in(units, 2, 0, 0, 3, 0) != 1) return 2;

    // 2. QI ring full check (16 bytes/entry => IQH >> 4)
    if (!is_qi_ring_full(0, 1ULL << 4)) return 3;
    if (is_qi_ring_full(0, 2ULL << 4)) return 4;
    if (!is_qi_ring_full(255, 0ULL)) return 5;
    if (is_qi_ring_full(254, 0ULL)) return 6;

    // 3. Deferred-free DID bitmap: idempotency, bounds, full-pool reclaim without silent drop
    std::uint64_t used_dids[DID_BITMAP_WORDS]{};
    std::uint64_t pending_dids[DID_BITMAP_WORDS]{};
    for (auto& w : used_dids) w = ~0ULL; // mark all DIDs (including reserved 0) used

    // Out-of-range and reserved DID 0 must be ignored
    did_bitmap_mark_pending(pending_dids, 0, MAX_DOMAINS);
    did_bitmap_mark_pending(pending_dids, MAX_DOMAINS, MAX_DOMAINS);
    if (did_bitmap_has_pending(pending_dids)) return 7;

    // Duplicate defer-free of the same DID is idempotent
    did_bitmap_mark_pending(pending_dids, 42, MAX_DOMAINS);
    did_bitmap_mark_pending(pending_dids, 42, MAX_DOMAINS);
    if (!did_bitmap_has_pending(pending_dids)) return 8;
    did_bitmap_reclaim_pending(used_dids, pending_dids);
    if (did_bitmap_has_pending(pending_dids)) return 9;
    if ((used_dids[0] & (1ULL << 42)) != 0 || (used_dids[0] & 1ULL) == 0) return 10;

    // Defer-free every usable DID plus extra duplicates (> MAX_DOMAINS calls total)
    for (auto& w : used_dids) w = ~0ULL;
    for (std::uint16_t did = 1; did < MAX_DOMAINS; ++did) {
        did_bitmap_mark_pending(pending_dids, did, MAX_DOMAINS);
    }
    did_bitmap_mark_pending(pending_dids, 1, MAX_DOMAINS);
    did_bitmap_mark_pending(pending_dids, MAX_DOMAINS - 1, MAX_DOMAINS);
    did_bitmap_reclaim_pending(used_dids, pending_dids);
    if (did_bitmap_has_pending(pending_dids)) return 11;
    if (used_dids[0] != 1ULL) return 12;
    for (std::size_t w = 1; w < DID_BITMAP_WORDS; ++w) {
        if (used_dids[w] != 0ULL) return 12;
    }
    return 0;
}
#endif

} // namespace oz::iommu
