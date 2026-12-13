#include "hardware/IOMMU.hpp"
#include "core/RamObject.hpp"
#include "hardware/ACPI.hpp"
#include "hardware/ACPIUtils.hpp"
#include "hardware/x86_64.hpp"
#include "memory/Address.hpp"
#include "drivers/pci/PCIe.hpp"
#include "utils/utils.hpp"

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

constexpr std::uint32_t FSTS_RW1C_MASK = 0x7DU; // PFO(0), AFO(2), APF(3), IQE(4), ICE(5), ITE(6)

struct alignas(16) VtdEntry128 {
    std::uint64_t lo{0};
    std::uint64_t hi{0};
};
static_assert(sizeof(VtdEntry128) == 16);

struct DrhdUnit {
    bool           active{false};
    std::uint8_t   flags{0};
    std::uint16_t  segment{0};
    std::uintptr_t reg_phys{0};
    std::uintptr_t reg_virt{0};
    std::uint64_t  cap{0};
    std::uint64_t  ecap{0};
    bool           has_qi{false};
    bool           has_ir{false};
    bool           non_coherent{false};
    bool           caching_mode{false};
    std::uint16_t  iro_offset{0};
    std::uint16_t  fro_offset{0};
    std::uint16_t  nfr_count{0};

    std::uintptr_t root_table_phys{0};
    VtdEntry128*   root_table_virt{nullptr};
    std::uintptr_t context_tables_phys[256]{};
    VtdEntry128*   context_tables_virt[256]{};

    std::uintptr_t qi_ring_phys{0};
    VtdEntry128*   qi_ring_virt{nullptr};
    std::size_t    qi_tail_idx{0};
    std::uintptr_t qi_wait_phys{0};
    volatile std::uint32_t* qi_wait_virt{nullptr};
    std::uint32_t  qi_wait_seq{0};

    std::uintptr_t irte_table_phys{0};
    VtdEntry128*   irte_table_virt{nullptr};
    std::uint64_t  irte_used_bitmap[IRTE_COUNT / 64]{};
};

DrhdUnit      g_drhds[MAX_DRHD_UNITS]{};
std::size_t   g_drhd_count        = 0;
bool          g_iommu_enabled     = false;
std::uint8_t  g_iommu_pt_levels   = 4;
std::uint8_t  g_iommu_aw_bits     = 2;
bool          g_iommu_caching_mode = false;
bool          g_iommu_non_coherent = false;
std::uint16_t g_max_domains       = MAX_DOMAINS;

bool g_context_cache_flush_pending = false;
bool g_iotlb_flush_pending         = false;
bool g_iec_flush_pending           = false;

// Domain ID bitmap (1..g_max_domains-1; 0 reserved)
std::uint64_t g_did_bitmap[(MAX_DOMAINS + 63) / 64]{};
std::uint16_t g_pending_free_dids[MAX_DOMAINS]{};
std::size_t   g_pending_free_did_count = 0;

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

bool set_gcmd_bit(const DrhdUnit& u, std::uint32_t bit, bool enable) {
    std::uint32_t gsts = mmio_read32(u, REG_GSTS) & ~GCMD_ONESHOT_MASK;
    if (enable) {
        gsts |= bit;
    } else {
        gsts &= ~bit;
    }
    mmio_write32(u, REG_GCMD, gsts);
    for (std::uint32_t spin = 0; spin < 10000000; ++spin) {
        bool state = (mmio_read32(u, REG_GSTS) & bit) != 0;
        if (state == enable) return true;
        __asm__ volatile("pause");
    }
    return false;
}

bool trigger_gcmd_oneshot(const DrhdUnit& u, std::uint32_t bit) {
    std::uint32_t gsts = mmio_read32(u, REG_GSTS) & ~GCMD_ONESHOT_MASK;
    mmio_write32(u, REG_GCMD, gsts | bit);
    for (std::uint32_t spin = 0; spin < 10000000; ++spin) {
        if ((mmio_read32(u, REG_GSTS) & bit) != 0) return true;
        __asm__ volatile("pause");
    }
    return false;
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
    u.qi_ring_virt[idx].lo = lo;
    u.qi_ring_virt[idx].hi = hi;
    clflush_range(&u.qi_ring_virt[idx], sizeof(VtdEntry128));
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
    qi_enqueue(u, wait_lo, static_cast<std::uint64_t>(u.qi_wait_phys));

    __asm__ volatile("" ::: "memory");
    mmio_write64(u, REG_IQT, static_cast<std::uint64_t>(u.qi_tail_idx) << 4);

    for (std::uint32_t spin = 0; spin < 10000000; ++spin) {
        if (*u.qi_wait_virt == seq) {
            return true;
        }
        __asm__ volatile("pause");
    }
    dprint("[IOMMU] WARNING: QI wait timeout!\n\r");
    return false;
}

DrhdUnit* find_drhd_for_segment(std::uint16_t segment) {
    for (std::size_t i = 0; i < g_drhd_count; ++i) {
        if (g_drhds[i].active && g_drhds[i].segment == segment) {
            return &g_drhds[i];
        }
    }
    return nullptr;
}

bool init_drhd_unit(DrhdUnit& u, RamObject& boot_ram) {
    u.reg_virt = u.reg_phys + DIRECT_MAP_OFFSET;
    u.cap = mmio_read64(u, REG_CAP);
    u.ecap = mmio_read64(u, REG_ECAP);

    u.has_qi = (u.ecap & (1ULL << 1)) != 0;
    u.has_ir = (u.ecap & (1ULL << 3)) != 0;
    u.non_coherent = (u.ecap & (1ULL << 0)) == 0;
    u.caching_mode = (u.cap & (1ULL << 7)) != 0;
    u.iro_offset = static_cast<std::uint16_t>(((u.ecap >> 8) & 0x3FFULL) * 16ULL);
    u.fro_offset = static_cast<std::uint16_t>(((u.cap >> 24) & 0x3FFULL) * 16ULL);
    u.nfr_count  = static_cast<std::uint16_t>(((u.cap >> 40) & 0xFFULL) + 1ULL);

    if (u.caching_mode) g_iommu_caching_mode = true;
    if (u.non_coherent) g_iommu_non_coherent = true;

    std::uint8_t nd = static_cast<std::uint8_t>(u.cap & 0x7ULL);
    std::uint32_t unit_domains = (nd <= 6) ? (16U << (2U * nd)) : MAX_DOMAINS;
    if (unit_domains > MAX_DOMAINS) unit_domains = MAX_DOMAINS;
    if (unit_domains < g_max_domains) g_max_domains = static_cast<std::uint16_t>(unit_domains);

    // Allocate Root Table (4 KiB), QI Ring (4 KiB), QI Wait Flag (64B), IRTE Table (4 KiB)
    void* root_virt = boot_ram.alloc_back_pages(1, u.root_table_phys, true);
    if (!root_virt) return false;
    u.root_table_virt = reinterpret_cast<VtdEntry128*>(root_virt);
    clflush_range(u.root_table_virt, 4096);

    if (u.has_qi) {
        void* qi_virt = boot_ram.alloc_back_pages(1, u.qi_ring_phys, true);
        if (!qi_virt) return false;
        u.qi_ring_virt = reinterpret_cast<VtdEntry128*>(qi_virt);
        void* wait_virt = boot_ram.alloc_front(64, 64, true);
        if (!wait_virt) return false;
        u.qi_wait_virt = reinterpret_cast<volatile std::uint32_t*>(wait_virt);
        u.qi_wait_phys = reinterpret_cast<std::uintptr_t>(wait_virt) - DIRECT_MAP_OFFSET;
    }

    if (u.has_ir) {
        void* irte_virt = boot_ram.alloc_back_pages(1, u.irte_table_phys, true);
        if (!irte_virt) return false;
        u.irte_table_virt = reinterpret_cast<VtdEntry128*>(irte_virt);
        clflush_range(u.irte_table_virt, 4096);
    }

    // Pre-allocate Context Table for Bus 0 on this segment
    ensure_context_table(u.segment, 0, boot_ram);

    // Ensure TE/IRE/QIE are off before reconfiguring tables
    std::uint32_t gsts = mmio_read32(u, REG_GSTS);
    if (gsts & GCMD_TE)  set_gcmd_bit(u, GCMD_TE, false);
    if (gsts & GCMD_IRE) set_gcmd_bit(u, GCMD_IRE, false);
    if (gsts & GCMD_QIE) set_gcmd_bit(u, GCMD_QIE, false);

    // 1. Configure Primary Fault Reporting (vector = IOMMU_FAULT_VECTOR)
    for (std::uint16_t i = 0; i < u.nfr_count; ++i) {
        std::uintptr_t fr_off = static_cast<std::uintptr_t>(u.fro_offset) + static_cast<std::uintptr_t>(i) * 16ULL;
        std::uint64_t hi = mmio_read64(u, fr_off + 8);
        if (hi & (1ULL << 63)) {
            mmio_write64(u, fr_off + 8, 1ULL << 63);
        }
    }
    mmio_write32(u, REG_FSTS, FSTS_RW1C_MASK);
    mmio_write32(u, REG_FEUADDR, 0);
    mmio_write32(u, REG_FEADDR, 0xFEE00000U | (static_cast<std::uint32_t>(oz::x86_64::getLocalAPICID()) << 12));
    mmio_write32(u, REG_FEDATA, oz::x86_64::IOMMU_FAULT_VECTOR);
    mmio_write32(u, REG_FECTL, 0); // Unmask primary fault interrupt

    // 2. Set Root Table Address & latch via SRTP
    mmio_write64(u, REG_RTADDR, u.root_table_phys);
    if (!trigger_gcmd_oneshot(u, GCMD_SRTP)) {
        dprint("[IOMMU] ERROR: GCMD.SRTP timeout\n\r");
        return false;
    }

    // 3. Global Context & IOTLB invalidation before enabling QI
    register_invalidate_context_and_iotlb(u);

    // 4. Enable Queued Invalidation (QI)
    if (u.has_qi) {
        mmio_write64(u, REG_IQT, 0);
        mmio_write64(u, REG_IQA, u.qi_ring_phys); // QS=0 (4 KiB = 256 descriptors), DW=0 (128-bit)
        u.qi_tail_idx = 0;
        if (!set_gcmd_bit(u, GCMD_QIE, true)) {
            dprint("[IOMMU] ERROR: GCMD.QIE timeout\n\r");
            return false;
        }
    }

    // 5. Set empty IRTE table (all Not-Present -> default deny) & enable Interrupt Remapping
    if (u.has_ir) {
        // IRTA: S = 7 -> 2^(7+1) = 256 entries, EIME = 0 (xAPIC mode)
        mmio_write64(u, REG_IRTA, u.irte_table_phys | 7ULL);
        if (!trigger_gcmd_oneshot(u, GCMD_SIRTP)) {
            dprint("[IOMMU] ERROR: GCMD.SIRTP timeout\n\r");
            return false;
        }
        qi_flush_sync(u, true, true, true);
        // Ensure CFI = 0 (Compatibility Format Interrupts blocked) while enabling IRE
        std::uint32_t gsts_ire = mmio_read32(u, REG_GSTS) & ~(GCMD_ONESHOT_MASK | GCMD_CFI);
        mmio_write32(u, REG_GCMD, gsts_ire | GCMD_IRE);
        bool ire_ok = false;
        for (std::uint32_t spin = 0; spin < 10000000; ++spin) {
            std::uint32_t cur = mmio_read32(u, REG_GSTS);
            if ((cur & GCMD_IRE) != 0 && (cur & GCMD_CFI) == 0) {
                ire_ok = true;
                break;
            }
            __asm__ volatile("pause");
        }
        if (!ire_ok) {
            dprint("[IOMMU] ERROR: GCMD.IRE timeout\n\r");
            return false;
        }
    } else {
        qi_flush_sync(u, true, true, false);
    }

    // 6. Enable DMA Translation (TE)
    if (!set_gcmd_bit(u, GCMD_TE, true)) {
        dprint("[IOMMU] ERROR: GCMD.TE timeout\n\r");
        return false;
    }

    u.active = true;
    return true;
}

} // namespace

void init(void* rsdp_virt, RamObject& boot_ram) {
    g_drhd_count = 0;
    g_iommu_enabled = false;
    g_iommu_pt_levels = 4;
    g_iommu_aw_bits = 2;
    g_iommu_caching_mode = false;
    g_iommu_non_coherent = false;
    g_max_domains = MAX_DOMAINS;
    g_context_cache_flush_pending = false;
    g_iotlb_flush_pending = false;
    g_iec_flush_pending = false;
    g_pending_free_did_count = 0;
    for (auto& w : g_did_bitmap) w = 0;
    g_did_bitmap[0] |= 1ULL; // Domain ID 0 reserved (unassigned)

    if (!rsdp_virt) return;
    auto* rsdp = reinterpret_cast<ACPI::RootSystemDescriptionPointer*>(rsdp_virt);
    if (!rsdp->XsdtAddress) return;
    auto* xsdt = reinterpret_cast<ACPI::ExtendedSystemDescriptionTable*>(rsdp->XsdtAddress + DIRECT_MAP_OFFSET);
    ACPIUtils::ExtendedSystemDescriptionTableWrapper xsdt_wrap(xsdt);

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
        const auto* hdr = reinterpret_cast<const ACPI::DmarRemappingHeader*>(base + offset);
        if (hdr->Length < sizeof(ACPI::DmarRemappingHeader) || offset + hdr->Length > total_len) {
            break;
        }
        if (hdr->Type == 0 && hdr->Length >= sizeof(ACPI::DmarDrhd)) {
            const auto* drhd = reinterpret_cast<const ACPI::DmarDrhd*>(hdr);
            if (g_drhd_count < MAX_DRHD_UNITS) {
                DrhdUnit& unit = g_drhds[g_drhd_count++];
                __builtin_memset(&unit, 0, sizeof(unit));
                unit.flags = drhd->Flags;
                unit.segment = drhd->SegmentNumber;
                unit.reg_phys = drhd->RegisterBaseAddress;
            }
        } else if (hdr->Type == 1 && hdr->Length >= sizeof(ACPI::DmarRmrr)) {
            const auto* rmrr = reinterpret_cast<const ACPI::DmarRmrr*>(hdr);
            dprint("[IOMMU] WARNING: ACPI DMAR RMRR detected (ignored in Phase 1): base=0x");
            dprint_hex(rmrr->BaseAddress);
            dprint(" limit=0x");
            dprint_hex(rmrr->LimitAddress);
            dprint("\n\r");
        }
        offset += hdr->Length;
    }

    if (g_drhd_count == 0) {
        dprint("[IOMMU] No DRHD units in DMAR; IOMMU disabled.\n\r");
        return;
    }

    // Determine common SAGAW across all DRHDs (prefer 48-bit / 4-level, fallback 39-bit / 3-level)
    bool all_48 = true;
    bool all_39 = true;
    for (std::size_t i = 0; i < g_drhd_count; ++i) {
        std::uintptr_t vreg = g_drhds[i].reg_phys + DIRECT_MAP_OFFSET;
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
        dprint("[IOMMU] ERROR: DRHDs do not share supported SAGAW (39/48-bit); IOMMU disabled.\n\r");
        g_drhd_count = 0;
        return;
    }

    // Initialize each DRHD unit
    std::size_t active_units = 0;
    for (std::size_t i = 0; i < g_drhd_count; ++i) {
        if (init_drhd_unit(g_drhds[i], boot_ram)) {
            ++active_units;
        }
    }

    if (active_units == 0) {
        dprint("[IOMMU] ERROR: Failed to initialize any DRHD unit.\n\r");
        return;
    }

    // Pre-allocate Context Tables for buses advertised in MCFG
    if (auto* mcfg = xsdt_wrap.getTable<PCIe::MemorymappedConfigurationSpaceDescriptionTable>()) {
        std::size_t mcfg_cnt = mcfg->size();
        for (std::size_t i = 0; i < mcfg_cnt; ++i) {
            auto* desc = mcfg->getDescription(i);
            for (std::uint32_t b = desc->StartPCIBusNumber; b <= desc->EndPCIBusNumber; ++b) {
                // Bus 0..max_bus: check if bus 0 or device 0 exists before allocating?
                // Wait: Q35 MCFG covers 0..255 (256 * 4 KiB = 1 MiB); only allocate buses that have at least one device!
                bool bus_has_dev = false;
                for (std::uint8_t dev = 0; dev < 32 && !bus_has_dev; ++dev) {
                    std::uintptr_t cfg_phys = (desc->getBaseAddress() & ~0xFFFULL) +
                        ((b - desc->StartPCIBusNumber) << 20) + (static_cast<std::uintptr_t>(dev) << 15);
                    auto* hdr = reinterpret_cast<const volatile std::uint16_t*>(cfg_phys + DIRECT_MAP_OFFSET);
                    if (hdr[0] != 0xFFFFU && hdr[0] != 0x0000U) {
                        bus_has_dev = true;
                    }
                }
                if (bus_has_dev) {
                    ensure_context_table(desc->PCISegmentGroupNumber, static_cast<std::uint8_t>(b), boot_ram);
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
    dprint(" IRE=1 TE=1\n\r");
}

bool ensure_context_table(std::uint16_t segment, std::uint8_t bus, RamObject& boot_ram) {
    DrhdUnit* u = nullptr;
    for (std::size_t i = 0; i < g_drhd_count; ++i) {
        if (g_drhds[i].root_table_virt != nullptr && g_drhds[i].segment == segment) {
            u = &g_drhds[i];
            break;
        }
    }
    if (!u) return false;
    if (u->context_tables_virt[bus] != nullptr) return true;

    std::uintptr_t ctx_phys = 0;
    void* ctx_virt = boot_ram.alloc_back_pages(1, ctx_phys, true);
    if (!ctx_virt) return false;

    u->context_tables_phys[bus] = ctx_phys;
    u->context_tables_virt[bus] = reinterpret_cast<VtdEntry128*>(ctx_virt);
    clflush_range(u->context_tables_virt[bus], 4096);

    u->root_table_virt[bus].hi = 0;
    u->root_table_virt[bus].lo = (ctx_phys & ~0xFFFULL) | 0x1ULL; // Present
    clflush_range(&u->root_table_virt[bus], sizeof(VtdEntry128));
    if (g_iommu_caching_mode) {
        mark_context_cache_flush_pending();
    }
    return true;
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
    std::uintptr_t end = base + size;
    for (std::size_t i = 0; i < g_drhd_count; ++i) {
        std::uintptr_t mmio_start = g_drhds[i].reg_phys & ~0xFFFULL;
        std::uintptr_t mmio_end   = mmio_start + 4096ULL;
        if (base < mmio_end && end > mmio_start) {
            return true;
        }
    }
    return false;
}

std::size_t drhd_count() { return g_drhd_count; }
std::uintptr_t drhd_mmio_base(std::size_t idx) {
    return (idx < g_drhd_count) ? g_drhds[idx].reg_phys : 0;
}

std::uint16_t allocate_domain_id() {
    for (std::uint16_t did = 1; did < g_max_domains; ++did) {
        std::size_t w = did / 64;
        std::size_t b = did % 64;
        if ((g_did_bitmap[w] & (1ULL << b)) == 0) {
            g_did_bitmap[w] |= (1ULL << b);
            return did;
        }
    }
    return 0;
}

void defer_free_domain_id(std::uint16_t did) {
    if (did == 0 || did >= g_max_domains) return;
    if (g_pending_free_did_count < MAX_DOMAINS) {
        g_pending_free_dids[g_pending_free_did_count++] = did;
    }
    mark_context_cache_flush_pending();
    mark_iotlb_flush_pending();
}

void mark_context_cache_flush_pending() { g_context_cache_flush_pending = true; }
void mark_iotlb_flush_pending()         { g_iotlb_flush_pending = true; }
void mark_iec_flush_pending()           { g_iec_flush_pending = true; }

void flush_iotlb_if_pending() {
    bool need_ctx   = g_context_cache_flush_pending;
    bool need_iotlb = g_iotlb_flush_pending;
    bool need_iec   = g_iec_flush_pending;

    if (!need_ctx && !need_iotlb && !need_iec && g_pending_free_did_count == 0) {
        return;
    }

    if (g_iommu_enabled) {
        for (std::size_t i = 0; i < g_drhd_count; ++i) {
            if (!g_drhds[i].active) continue;
            qi_flush_sync(g_drhds[i], need_ctx, need_iotlb, need_iec);
        }
    }

    g_context_cache_flush_pending = false;
    g_iotlb_flush_pending = false;
    g_iec_flush_pending = false;

    for (std::size_t i = 0; i < g_pending_free_did_count; ++i) {
        std::uint16_t did = g_pending_free_dids[i];
        if (did > 0 && did < g_max_domains) {
            g_did_bitmap[did / 64] &= ~(1ULL << (did % 64));
        }
    }
    g_pending_free_did_count = 0;
}

bool set_context_entry(std::uint16_t segment, std::uint8_t bus, std::uint8_t dev, std::uint8_t func,
                       std::uintptr_t slpt_phys, std::uint16_t did) {
    if (!g_iommu_enabled) return true;
    DrhdUnit* u = find_drhd_for_segment(segment);
    if (!u || !u->active) return false;
    VtdEntry128* ctx_tbl = u->context_tables_virt[bus];
    if (!ctx_tbl) return false;

    std::size_t idx = (static_cast<std::size_t>(dev) << 3) | static_cast<std::size_t>(func);
    // Write hi first (DID + AW), then lo (SLPTPTR + Present)
    ctx_tbl[idx].hi = (static_cast<std::uint64_t>(did) << 8) | static_cast<std::uint64_t>(g_iommu_aw_bits & 0x7U);
    __asm__ volatile("" ::: "memory");
    ctx_tbl[idx].lo = (slpt_phys & ~0xFFFULL) | 0x1ULL;
    clflush_range(&ctx_tbl[idx], sizeof(VtdEntry128));

    if (g_iommu_caching_mode) {
        mark_context_cache_flush_pending();
        mark_iotlb_flush_pending();
    }
    return true;
}

void clear_context_entry(std::uint16_t segment, std::uint8_t bus, std::uint8_t dev, std::uint8_t func) {
    if (!g_iommu_enabled) return;
    DrhdUnit* u = find_drhd_for_segment(segment);
    if (!u || !u->active) return;
    VtdEntry128* ctx_tbl = u->context_tables_virt[bus];
    if (!ctx_tbl) return;

    std::size_t idx = (static_cast<std::size_t>(dev) << 3) | static_cast<std::size_t>(func);
    ctx_tbl[idx].lo = 0;
    ctx_tbl[idx].hi = 0;
    clflush_range(&ctx_tbl[idx], sizeof(VtdEntry128));
    mark_context_cache_flush_pending();
    mark_iotlb_flush_pending();
}

int allocate_irte(std::uint16_t segment, std::uint16_t source_id,
                  std::uint8_t vector, std::uint8_t apic_id, bool trigger_level) {
    if (!g_iommu_enabled) return -1;
    DrhdUnit* u = find_drhd_for_segment(segment);
    if (!u || !u->active || !u->has_ir || !u->irte_table_virt) return -1;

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
            u->irte_table_virt[idx].hi = hi;
            __asm__ volatile("" ::: "memory");
            u->irte_table_virt[idx].lo = lo;
            clflush_range(&u->irte_table_virt[idx], sizeof(VtdEntry128));
            mark_iec_flush_pending();
            return static_cast<int>(idx);
        }
    }
    return -1;
}

void free_irte(std::uint16_t segment, int irte_index) {
    if (!g_iommu_enabled || irte_index < 0 || irte_index >= static_cast<int>(IRTE_COUNT)) return;
    DrhdUnit* u = find_drhd_for_segment(segment);
    if (!u || !u->active || !u->has_ir || !u->irte_table_virt) return;

    std::size_t idx = static_cast<std::size_t>(irte_index);
    u->irte_table_virt[idx].lo = 0;
    u->irte_table_virt[idx].hi = 0;
    clflush_range(&u->irte_table_virt[idx], sizeof(VtdEntry128));
    u->irte_used_bitmap[idx / 64] &= ~(1ULL << (idx % 64));
    mark_iec_flush_pending();
}

void set_fault_callback(FaultCallbackFn cb) {
    g_fault_callback = cb;
}

void handle_fault_interrupt() {
    for (std::size_t u_idx = 0; u_idx < g_drhd_count; ++u_idx) {
        DrhdUnit& u = g_drhds[u_idx];
        if (!u.active) continue;

        std::uint32_t fsts = mmio_read32(u, REG_FSTS);
        for (std::uint16_t i = 0; i < u.nfr_count; ++i) {
            std::uintptr_t fr_off = static_cast<std::uintptr_t>(u.fro_offset) + static_cast<std::uintptr_t>(i) * 16ULL;
            std::uint64_t hi = mmio_read64(u, fr_off + 8);
            if ((hi & (1ULL << 63)) == 0) continue;

            std::uint64_t lo = mmio_read64(u, fr_off);
            bool is_read = (hi & (1ULL << 62)) != 0;
            std::uint8_t reason = static_cast<std::uint8_t>((hi >> 32) & 0xFFULL);
            std::uint16_t sid = static_cast<std::uint16_t>(hi & 0xFFFFULL);
            std::uint64_t fi = lo & ~0xFFFULL;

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

            // Clear F bit (RW1C)
            mmio_write64(u, fr_off + 8, 1ULL << 63);

            if (g_fault_callback) {
                g_fault_callback(u.segment, sid, fi, reason, is_read);
            }
        }

        // Clear FSTS RW1C bits (including PFO) to prevent overflow lockup
        if (fsts & FSTS_RW1C_MASK) {
            mmio_write32(u, REG_FSTS, fsts & FSTS_RW1C_MASK);
        }
    }
}

} // namespace oz::iommu
