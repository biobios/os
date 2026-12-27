#include "hardware/vtd/VtdInternal.hpp"
#include "hardware/ACPI.hpp"
#include "hardware/ACPIUtils.hpp"
#include "hardware/x86_64.hpp"
#include "drivers/pci/PCIe.hpp"
#include "drivers/pci/PciEcamView.hpp"
#include "drivers/pci/PciEnum.hpp"

#ifndef SIZE_MAX
#define SIZE_MAX (~static_cast<std::size_t>(0))
#endif

namespace oz::iommu::detail {

// SMP classification:
// - Post-boot read-only: g_drhd_count, g_iommu_enabled, g_iommu_pt_levels, g_iommu_aw_bits,
//   g_iommu_caching_mode, g_iommu_non_coherent, g_iommu_has_rwbf, g_max_domains.
// - Mixed: g_drhds (topology/table pointers post-boot read-only; QI/IRTE runtime fields
//   protected by Rank 7 hardware leaf lock in Issue 0140+).
DrhdUnit      g_drhds[MAX_DRHD_UNITS]{};
std::size_t   g_drhd_count         = 0;
bool          g_iommu_enabled      = false;
std::uint8_t  g_iommu_pt_levels    = 4;
std::uint8_t  g_iommu_aw_bits      = 2;
bool          g_iommu_caching_mode = false;
bool          g_iommu_non_coherent = false;
bool          g_iommu_has_rwbf     = false;
std::uint16_t g_max_domains        = MAX_DOMAINS;

namespace {

bool scope_matches_device(const DeviceScopeEntry& s, std::uint8_t bus, std::uint8_t dev, std::uint8_t func) {
    if (s.type == 1 || s.type == 3) {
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
        if ((path_bytes & 1U) == 0 && path_bytes >= 2 && (ds.Type == 1 || ds.Type == 2 || ds.Type == 3)) {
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
                entry.enumeration_id = ds.EnumerationID;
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
        std::uint32_t err_fsts = 0;
        bool flush_ok = false;
        {
            SpinlockGuard g(g_vtd_lock);
            flush_ok = qi_flush_sync(u, true, true, true, err_fsts);
        }
        if (err_fsts != 0) {
            dprint("[IOMMU] ERROR: QI error during SIRTP flush FSTS=0x");
            dprint_hex(err_fsts);
            dprint("\n\r");
        }
        if (!flush_ok) {
            return false;
        }
        // Ensure CFI = 0 (Compatibility Format Interrupts blocked) while enabling IRE
        if (!GcmdReg::update_persistent(u, GCMD_IRE, GCMD_CFI)) {
            dprint("[IOMMU] ERROR: GCMD.IRE timeout\n\r");
            return false;
        }
    } else {
        std::uint32_t err_fsts = 0;
        bool flush_ok = false;
        {
            SpinlockGuard g(g_vtd_lock);
            flush_ok = qi_flush_sync(u, true, true, false, err_fsts);
        }
        if (err_fsts != 0) {
            dprint("[IOMMU] ERROR: QI error during init flush FSTS=0x");
            dprint_hex(err_fsts);
            dprint("\n\r");
        }
        if (!flush_ok) {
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

} // namespace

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

IoApicSourceId find_ioapic_source_id_in(
    const DrhdUnit* units, std::size_t count, std::uint8_t ioapic_id) noexcept {
    for (std::size_t i = 0; i < count; ++i) {
        const DrhdUnit& u = units[i];
        if (!u.active || !u.has_ir) continue;
        for (std::size_t s = 0; s < u.scope_count; ++s) {
            const DeviceScopeEntry& sc = u.scopes[s];
            if (sc.type == 3 && sc.enumeration_id == ioapic_id) {
                const auto sid = static_cast<std::uint16_t>(
                    (static_cast<std::uint16_t>(sc.bus) << 8) |
                    (static_cast<std::uint16_t>(sc.dev) << 3) |
                    static_cast<std::uint16_t>(sc.func));
                return IoApicSourceId{
                    .segment = u.segment,
                    .source_id = sid,
                    .valid = true,
                };
            }
        }
    }
    return IoApicSourceId{};
}

} // namespace oz::iommu::detail

namespace oz::iommu {

using namespace detail;

void init(void* rsdp_virt, const BootTableAllocator& alloc) {
    g_drhd_count = 0;
    g_iommu_enabled = false;
    g_iommu_pt_levels = 4;
    g_iommu_aw_bits = 2;
    g_iommu_caching_mode = false;
    g_iommu_non_coherent = false;
    g_iommu_has_rwbf = false;
    g_max_domains = MAX_DOMAINS;
    {
        SpinlockGuard g(g_vtd_lock);
        g_context_cache_flush_pending = false;
        g_iotlb_flush_pending = false;
        g_iec_flush_pending = false;
        g_wbf_pending = false;
        for (auto& w : g_pending_free_did_bitmap) w = 0;
        for (auto& w : g_did_bitmap) w = 0;
        g_did_bitmap[0] |= 1ULL; // Domain ID 0 reserved (unassigned)
    }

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
    pci::for_each_mcfg_function(mcfg, [&](const pci::PciFunctionVisit& v) {
        if (!ensure_context_table(v.segment, v.bus, v.dev, v.func, alloc)) {
            kernel_panic("IOMMU: failed to pre-allocate Context Table");
        }

        // Pre-allocate Context Table for secondary bus of legacy PCI-to-PCI, PCIe-to-PCI(7), or Reverse(8) bridges
        std::uint8_t ht = v.cfg.read8(0x0E) & 0x7FU;
        if (ht != 0) {
            std::uint8_t pcie_off = 0;
            bool has_pcie_cap = v.cfg.find_std_cap(0x10, pcie_off);
            std::uint8_t port_type = 0;
            if (has_pcie_cap) {
                std::uint16_t pcie_caps = v.cfg.read16(static_cast<std::uint16_t>(pcie_off + 2));
                port_type = static_cast<std::uint8_t>((pcie_caps >> 4) & 0xFU);
            }
            if (!has_pcie_cap || port_type == 7 || port_type == 8) {
                std::uint8_t sec_bus = v.cfg.read8(0x19);
                if (sec_bus != 0) {
                    if (!ensure_context_table(v.segment, sec_bus, 0, 0, alloc)) {
                        kernel_panic("IOMMU: failed to pre-allocate alias Context Table");
                    }
                }
            }
        }
    });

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

IoApicSourceId find_ioapic_source_id(std::uint8_t ioapic_id) noexcept {
    if (!g_iommu_enabled) {
        return IoApicSourceId{};
    }
    return find_ioapic_source_id_in(g_drhds, g_drhd_count, ioapic_id);
}

} // namespace oz::iommu
