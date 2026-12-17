#include "core/DeviceManager.hpp"
#include "core/CapOperations.hpp"
#include "core/IRQHandler.hpp"
#include "core/Notification.hpp"
#include "hardware/ACPI.hpp"
#include "hardware/ACPIUtils.hpp"
#include "hardware/IOMMU.hpp"
#include "hardware/x86_64.hpp"
#include "drivers/pci/PCI.hpp"
#include "drivers/pci/PCIe.hpp"
#include "memory/Address.hpp"
#include "utils/utils.hpp"
#include <oz/ErrorCodes.hpp>
#include <memory>

namespace oz {

namespace {

inline std::uint8_t cfg_read8(std::uintptr_t base, std::uint16_t off) {
    return *reinterpret_cast<const volatile std::uint8_t*>(base + off);
}
inline std::uint16_t cfg_read16(std::uintptr_t base, std::uint16_t off) {
    return *reinterpret_cast<const volatile std::uint16_t*>(base + off);
}
inline std::uint32_t cfg_read32(std::uintptr_t base, std::uint16_t off) {
    return *reinterpret_cast<const volatile std::uint32_t*>(base + off);
}
inline void cfg_write8(std::uintptr_t base, std::uint16_t off, std::uint8_t val) {
    *reinterpret_cast<volatile std::uint8_t*>(base + off) = val;
}
inline void cfg_write16(std::uintptr_t base, std::uint16_t off, std::uint16_t val) {
    *reinterpret_cast<volatile std::uint16_t*>(base + off) = val;
}
inline void cfg_write32(std::uintptr_t base, std::uint16_t off, std::uint32_t val) {
    *reinterpret_cast<volatile std::uint32_t*>(base + off) = val;
}

bool find_std_cap(std::uintptr_t cfg, std::uint8_t target_id, std::uint8_t& out_off) {
    std::uint16_t status = cfg_read16(cfg, 0x06);
    if ((status & (1U << 4)) == 0) return false;
    std::uint8_t ptr = cfg_read8(cfg, 0x34) & 0xFCU;
    for (int iter = 0; iter < 64 && ptr >= 0x40; ++iter) {
        std::uint8_t cap_id = cfg_read8(cfg, ptr);
        if (cap_id == target_id) {
            out_off = ptr;
            return true;
        }
        std::uint8_t next = cfg_read8(cfg, static_cast<std::uint16_t>(ptr + 1)) & 0xFCU;
        if (next == ptr) break;
        ptr = next;
    }
    return false;
}

bool find_ext_cap(std::uintptr_t cfg, std::uint16_t target_id, std::uint16_t& out_off) {
    std::uint16_t ptr = 0x100;
    for (int iter = 0; iter < 64 && ptr >= 0x100 && ptr <= 0xFFC; ++iter) {
        std::uint32_t hdr = cfg_read32(cfg, ptr);
        if (hdr == 0 || hdr == 0xFFFFFFFFU) break;
        std::uint16_t cap_id = static_cast<std::uint16_t>(hdr & 0xFFFFU);
        if (cap_id == target_id) {
            out_off = ptr;
            return true;
        }
        std::uint16_t next = static_cast<std::uint16_t>((hdr >> 20) & 0xFFCU);
        if (next == 0 || next == ptr) break;
        ptr = next;
    }
    return false;
}

void probe_device_bars(PciDeviceEntry& e) {
    std::uintptr_t cfg = e.config_virt;
    std::uint16_t orig_cmd = cfg_read16(cfg, 0x04);
    // Disable I/O, Memory Space, and Bus Master during BAR sizing
    cfg_write16(cfg, 0x04, static_cast<std::uint16_t>(orig_cmd & ~0x0007U));

    for (std::uint8_t b = 0; b < 6; ++b) {
        std::uint16_t off = static_cast<std::uint16_t>(0x10 + b * 4);
        std::uint32_t orig_lo = cfg_read32(cfg, off);
        e.raw_bars[b] = orig_lo;

        if (orig_lo & 0x1U) {
            // I/O Space BAR
            cfg_write32(cfg, off, 0xFFFFFFFFU);
            std::uint32_t mask = cfg_read32(cfg, off);
            cfg_write32(cfg, off, orig_lo);

            std::uint32_t size_bits = mask & ~0x3U;
            if (size_bits != 0 && mask != 0xFFFFFFFFU) {
                e.bars[b].valid = true;
                e.bars[b].is_io = true;
                e.bars[b].phys_base = orig_lo & ~0x3ULL;
                e.bars[b].size = static_cast<std::uint32_t>((~size_bits) + 1U) & 0xFFFFU;
            }
            continue;
        }

        // Memory Space BAR
        std::uint8_t mem_type = static_cast<std::uint8_t>((orig_lo >> 1) & 0x3U);
        if (mem_type == 0x2U) {
            if (b + 1 >= 6) {
                // Invalid 64-bit BAR starting at the last BAR slot (BAR5)
                continue;
            }
            // 64-bit MMIO BAR
            std::uint16_t off_hi = static_cast<std::uint16_t>(0x10 + (b + 1) * 4);
            std::uint32_t orig_hi = cfg_read32(cfg, off_hi);
            e.raw_bars[b + 1] = orig_hi;

            cfg_write32(cfg, off, 0xFFFFFFFFU);
            cfg_write32(cfg, off_hi, 0xFFFFFFFFU);
            std::uint32_t mask_lo = cfg_read32(cfg, off);
            std::uint32_t mask_hi = cfg_read32(cfg, off_hi);
            cfg_write32(cfg, off, orig_lo);
            cfg_write32(cfg, off_hi, orig_hi);

            std::uint64_t phys = (orig_lo & ~0xFULL) | (static_cast<std::uint64_t>(orig_hi) << 32);
            std::uint64_t mask64 = (static_cast<std::uint64_t>(mask_hi) << 32) | (mask_lo & ~0xFULL);
            std::uint64_t size = (~mask64) + 1ULL;
            if (phys != 0 && mask64 != 0 && !(mask_lo == 0xFFFFFFFFU && mask_hi == 0xFFFFFFFFU) &&
                size != 0 && (size & (size - 1)) == 0 && phys <= (~0ULL - size)) {
                e.bars[b].valid = true;
                e.bars[b].is_64bit = true;
                e.bars[b].phys_base = phys;
                e.bars[b].size = size;
            }
            e.bars[b + 1].is_upper_64 = true;
            ++b;
        } else if (mem_type == 0x0U) {
            // 32-bit MMIO BAR
            cfg_write32(cfg, off, 0xFFFFFFFFU);
            std::uint32_t mask_lo = cfg_read32(cfg, off);
            cfg_write32(cfg, off, orig_lo);

            std::uint32_t phys32 = orig_lo & ~0xFU;
            std::uint32_t mask32 = mask_lo & ~0xFU;
            std::uint64_t size = static_cast<std::uint32_t>((~mask32) + 1U);
            if (phys32 != 0 && mask32 != 0 && mask_lo != 0xFFFFFFFFU &&
                size != 0 && (size & (size - 1)) == 0 && static_cast<std::uint64_t>(phys32) <= (~0ULL - size)) {
                e.bars[b].valid = true;
                e.bars[b].phys_base = phys32;
                e.bars[b].size = size;
            }
        }
    }

    // Restore original Command with Bus Master Enable forced OFF (bit 2 = 0)
    cfg_write16(cfg, 0x04, static_cast<std::uint16_t>(orig_cmd & ~0x0004U));
}

void configure_pcie_acs_and_ats(PciDeviceEntry& e, bool panic_on_violation) {
    if (!e.is_pcie || !e.config_virt) return;
    bool was_acs_isolated = e.acs_isolated;
    bool is_downstream_port = (e.device_port_type == 4 || e.device_port_type == 6);
    std::uint16_t ext_off = 0;

    bool found_acs = find_ext_cap(e.config_virt, 0x000D, ext_off);
    bool now_acs_isolated = false;
    if (found_acs) {
        std::uint16_t acs_cap = cfg_read16(e.config_virt, static_cast<std::uint16_t>(ext_off + 4));
        std::uint16_t acs_ctrl = cfg_read16(e.config_virt, static_cast<std::uint16_t>(ext_off + 6));
        if (is_downstream_port || e.is_multifunction) {
            // Enable SV(0) | TB(1) | RR(2) | CR(3) | UF(4) where supported
            constexpr std::uint16_t ACS_REQ = 0x001FU;
            acs_ctrl = static_cast<std::uint16_t>((acs_ctrl & ~ACS_REQ) | (acs_cap & ACS_REQ));
            cfg_write16(e.config_virt, static_cast<std::uint16_t>(ext_off + 6), acs_ctrl);
            acs_ctrl = cfg_read16(e.config_virt, static_cast<std::uint16_t>(ext_off + 6));
        }
        now_acs_isolated = ((acs_ctrl & 0x001DU) == 0x001DU);
    }

    if (panic_on_violation && was_acs_isolated && !now_acs_isolated) {
        kernel_panic("DeviceManager: ACS isolation lost after FLR");
    }
    e.acs_isolated = now_acs_isolated;

    if (find_ext_cap(e.config_virt, 0x000F, ext_off)) {
        // Explicitly disable PCIe ATS (bit 15 of ATS Control at +6)
        std::uint16_t ats_ctrl = cfg_read16(e.config_virt, static_cast<std::uint16_t>(ext_off + 6));
        if (ats_ctrl & (1U << 15)) {
            cfg_write16(e.config_virt, static_cast<std::uint16_t>(ext_off + 6),
                        static_cast<std::uint16_t>(ats_ctrl & ~(1U << 15)));
            ats_ctrl = cfg_read16(e.config_virt, static_cast<std::uint16_t>(ext_off + 6));
        }
        if (ats_ctrl & (1U << 15)) {
            if (panic_on_violation) {
                kernel_panic("DeviceManager: failed to disable ATS after FLR");
            }
            e.acs_isolated = false;
        }
    }
}

} // namespace

void init_iommu_group_slot(Capability* slot, IommuGroupEntry* group, CapRights rights) {
    slot->clear_without_release();
    std::construct_at(reinterpret_cast<IommuGroupData*>(slot->data), IommuGroupData{
        .group = group,
        .group_id = group ? group->group_id : 0,
        .reserved = {}
    });
    if (group) group->add_ref();
    slot->init_header(CapType::IommuGroup, rights);
}

void init_device_slot(Capability* slot, PciDeviceEntry* dev, CapRights rights) {
    slot->clear_without_release();
    std::construct_at(reinterpret_cast<DeviceData*>(slot->data), DeviceData{
        .device = dev,
        .segment_bdf = dev ? dev->segment_bdf() : 0,
        .reserved = {}
    });
    if (dev) dev->add_ref();
    slot->init_header(CapType::Device, rights);
}

// ---------------------------------------------------------------------------
// PciDeviceEntry
// ---------------------------------------------------------------------------

void PciDeviceEntry::add_ref() {
    ++ref_count;
    if (group) group->add_ref();
}

void PciDeviceEntry::release_ref() {
    if (ref_count > 0) {
        --ref_count;
        if (ref_count == 0) {
            // Synchronous destruction path: clear BME only (no 100ms FLR, no child BAR Frame revoke)
            set_bus_master(false);
            for (std::size_t i = 0; i < MAX_DEVICE_IRQS; ++i) {
                if (!irq_cslots[i].is_null()) {
                    cdt_remove_and_reparent(&irq_cslots[i]);
                }
            }
        }
    }
    if (group) group->release_ref();
}

void PciDeviceEntry::set_bus_master(bool enable) {
    if (!config_virt || is_bridge) return;
    std::uint16_t cmd = cfg_read16(config_virt, 0x04);
    if (enable) {
        cmd |= 0x0006U; // Memory Space + Bus Master Enable
    } else {
        cmd &= ~0x0004U; // Clear Bus Master Enable
    }
    cfg_write16(config_virt, 0x04, cmd);
}

void PciDeviceEntry::restore_cached_bars() {
    if (!config_virt || is_bridge) return;
    std::uint16_t cmd = cfg_read16(config_virt, 0x04);
    cfg_write16(config_virt, 0x04, static_cast<std::uint16_t>(cmd & ~0x0007U));
    for (std::uint8_t b = 0; b < 6; ++b) {
        cfg_write32(config_virt, static_cast<std::uint16_t>(0x10 + b * 4), raw_bars[b]);
    }
    // Restore Memory/IO enables while keeping BME cleared
    cfg_write16(config_virt, 0x04, static_cast<std::uint16_t>((cmd & ~0x0004U) | 0x0002U));
}

bool PciDeviceEntry::is_msix_table_valid() const {
    if (!msix.present || msix.table_bar >= 6 || msix.num_vectors == 0) return false;
    const PciBarInfo& bar = bars[msix.table_bar];
    if (!bar.valid || bar.is_io || bar.is_upper_64) return false;
    std::uint64_t tbl_bytes = static_cast<std::uint64_t>(msix.num_vectors) * 16ULL;
    if (static_cast<std::uint64_t>(msix.table_offset) > bar.size) return false;
    return tbl_bytes <= (bar.size - static_cast<std::uint64_t>(msix.table_offset));
}

int PciDeviceEntry::reset_flr(std::uint64_t phase) {
    if (!is_pcie || !has_flr || pcie_cap_offset == 0) {
        return SYS_ERR_NOT_SUPPORTED;
    }
    if (phase == 0) {
        if (flr_in_progress) {
            return SYS_ERR_BUSY;
        }
        set_bus_master(false);
        for (std::size_t i = 0; i < MAX_DEVICE_IRQS; ++i) {
            if (!irq_cslots[i].is_null()) {
                cdt_remove_and_reparent(&irq_cslots[i]);
            }
        }
        std::uint16_t dev_sts_off  = static_cast<std::uint16_t>(pcie_cap_offset + 0x0A);
        std::uint16_t dev_ctrl_off = static_cast<std::uint16_t>(pcie_cap_offset + 0x08);
        // Wait for Transactions Pending (bit 5) to clear
        bool tp_cleared = false;
        for (int i = 0; i < 100000; ++i) {
            if ((cfg_read16(config_virt, dev_sts_off) & (1U << 5)) == 0) {
                tp_cleared = true;
                break;
            }
            __asm__ volatile("pause");
        }
        if (!tp_cleared) {
            dprint("[DeviceManager] WARNING: FLR Transactions Pending timeout\n\r");
            return SYS_ERR_BUSY;
        }
        std::uint16_t dev_ctrl = cfg_read16(config_virt, dev_ctrl_off);
        cfg_write16(config_virt, dev_ctrl_off, static_cast<std::uint16_t>(dev_ctrl | (1U << 15)));
        flr_start_tsc = oz::x86_64::rdtsc();
        flr_in_progress = true;
        return 0;
    } else if (phase == 1) {
        if (!flr_in_progress) {
            return SYS_ERR_INVALID_STATE;
        }
        std::uint64_t ticks_per_us = oz::x86_64::getTSCTicksPerUs();
        if (ticks_per_us == 0) ticks_per_us = 1;
        std::uint64_t required_ticks = 100000ULL * ticks_per_us;
        std::uint64_t now = oz::x86_64::rdtsc();
        if (now >= flr_start_tsc && (now - flr_start_tsc) < required_ticks) {
            return SYS_ERR_BUSY;
        }
        restore_cached_bars();
        configure_pcie_acs_and_ats(*this, true);
        flr_in_progress = false;
        return 0;
    }
    return SYS_ERR_INVALID;
}

int PciDeviceEntry::derive_bar_frame(std::size_t bar_idx, Capability* device_slot, Capability* dst_slot) {
    if (bar_idx >= 6 || !device_slot || !dst_slot || !dst_slot->is_null()) {
        return SYS_ERR_INVALID;
    }
    const PciBarInfo& bar = bars[bar_idx];
    if (!bar.valid || bar.is_io || bar.is_upper_64 || bar.size < 4096ULL || (bar.phys_base & 0xFFFULL) != 0) {
        return SYS_ERR_INVALID;
    }

    std::uint64_t safe_size = bar.size;
    if (msix.present) {
        if (msix.table_bar == bar_idx) {
            std::uint64_t page_off = msix.table_offset & ~0xFFFULL;
            if (page_off < safe_size) safe_size = page_off;
        }
        if (msix.pba_bar == bar_idx) {
            std::uint64_t page_off = msix.pba_offset & ~0xFFFULL;
            if (page_off < safe_size) safe_size = page_off;
        }
    }

    if (safe_size < 4096ULL) {
        return SYS_ERR_PERM;
    }
    if (bar.phys_base > (~0ULL - safe_size)) {
        return SYS_ERR_INVALID;
    }
    if (iommu::is_drhd_mmio_overlap(bar.phys_base, safe_size)) {
        return SYS_ERR_PERM;
    }
    std::uint64_t bar_end = bar.phys_base + safe_size;
    if (bar.phys_base < 0xFEF00000ULL && bar_end > 0xFEE00000ULL) {
        return SYS_ERR_PERM;
    }

    std::uint64_t page_count = safe_size / 4096ULL;
    if (page_count > 0xFFFFFFFFULL) {
        return SYS_ERR_INVALID;
    }

    CapRights parent_r = device_slot->rights();
    CapRights frame_rights = CapRights::for_frame(
        parent_r.slot,
        parent_r.comm,
        ObjectRights::Memory::READ | ObjectRights::Memory::WRITE | ObjectRights::Memory::NOCACHE);
    init_frame_slot(dst_slot, bar.phys_base, static_cast<std::uint32_t>(page_count),
                    frame_rights, FRAME_FLAG_IS_DEVICE, this);
    cdt_insert_child(device_slot, dst_slot);
    return 0;
}

int PciDeviceEntry::read_config(std::uint16_t offset, std::uint8_t width, std::uint32_t& out_val) const {
    if (flr_in_progress) return SYS_ERR_BUSY;
    if (!config_virt) return SYS_ERR_INVALID;
    if (width != 1 && width != 2 && width != 4) return SYS_ERR_INVALID;
    if (static_cast<std::uint32_t>(offset) + width > 4096U) return SYS_ERR_INVALID;
    if ((offset & (width - 1)) != 0) return SYS_ERR_INVALID;

    if (width == 1)      out_val = cfg_read8(config_virt, offset);
    else if (width == 2) out_val = cfg_read16(config_virt, offset);
    else                 out_val = cfg_read32(config_virt, offset);
    return 0;
}

int PciDeviceEntry::write_config(std::uint16_t offset, std::uint8_t width, std::uint32_t val) {
    if (flr_in_progress) return SYS_ERR_BUSY;
    if (!config_virt) return SYS_ERR_INVALID;
    if (width != 1 && width != 2 && width != 4) return SYS_ERR_INVALID;
    if (static_cast<std::uint32_t>(offset) + width > 4096U) return SYS_ERR_INVALID;
    if ((offset & (width - 1)) != 0) return SYS_ERR_INVALID;

    // Extended config space (>= 0x100) is unconditionally forbidden (protects ACS/ATS/etc.)
    if (offset >= 0x100U) {
        return SYS_ERR_PERM;
    }

    // Strict whitelist for standard PCI header fields
    if (offset == 0x04U && width == 2) {
        // Only allow modifying Interrupt Disable (bit 10), Memory Space (bit 1), I/O Space (bit 0).
        // Bus Master Enable (bit 2) MUST go through DeviceOp::SetBusMaster.
        constexpr std::uint16_t ALLOWED_CMD_BITS = (1U << 10) | (1U << 1) | (1U << 0);
        std::uint16_t cur = cfg_read16(config_virt, 0x04U);
        std::uint16_t new_val = static_cast<std::uint16_t>(val & 0xFFFFU);
        if (((new_val ^ cur) & ~ALLOWED_CMD_BITS) != 0) {
            return SYS_ERR_PERM;
        }
        if ((new_val & (1U << 10)) == 0) {
            for (std::size_t i = 0; i < MAX_DEVICE_IRQS; ++i) {
                if (irq_active[i]) {
                    return SYS_ERR_PERM;
                }
            }
        }
        cfg_write16(config_virt, 0x04U, new_val);
        return 0;
    }
    if ((offset == 0x0CU || offset == 0x0DU || offset == 0x3CU) && width == 1) {
        cfg_write8(config_virt, offset, static_cast<std::uint8_t>(val & 0xFFU));
        return 0;
    }

    return SYS_ERR_PERM;
}

int PciDeviceEntry::configure_msi(std::size_t msi_idx, Capability* irq_slot) {
    if (flr_in_progress) return SYS_ERR_BUSY;
    if (msi_idx >= MAX_DEVICE_IRQS || !config_virt || is_bridge) {
        return SYS_ERR_INVALID;
    }

    if (!irq_slot || irq_slot->is_null()) {
        if (!irq_cslots[msi_idx].is_null()) {
            cdt_remove_and_reparent(&irq_cslots[msi_idx]);
        }
        return 0;
    }

    if (irq_slot->type() != CapType::IRQHandler) {
        return SYS_ERR_INVALID_TYPE;
    }
    if (!irq_slot->rights().has_object(ObjectRights::IRQHandler::BIND_MSI)) {
        return SYS_ERR_PERM;
    }
    auto irq_cap = TypedCap<IRQHandlerData>::from(irq_slot);
    if (!irq_cap) return SYS_ERR_INVALID;
    std::uint8_t vec = static_cast<std::uint8_t>(irq_cap->vector);
    if (!oz::irq::isValidUserVector(vec)) {
        return SYS_ERR_INVALID;
    }
    IRQHandler& handler = irq_cap->handler ? *irq_cap->handler : oz::g_irq_handlers[vec];

    if (handler.hasHwMaskOwner() && !handler.isHwMaskOwnedBy(this, msi_idx)) {
        return SYS_ERR_BUSY;
    }

    bool use_msix = is_msix_table_valid() && (msi_idx < msix.num_vectors);
    bool use_msi = !use_msix && msi.present && (msi_idx == 0);
    if (!use_msix && !use_msi) {
        return SYS_ERR_NOT_SUPPORTED;
    }

    // Allocate new IRTE BEFORE releasing old irq_cslot so allocation failure preserves prior binding
    int irte_idx = -1;
    std::uint64_t msg_addr = 0;
    std::uint32_t msg_data = 0;
    std::uint8_t apic_id = oz::x86_64::getLocalAPICID();
    std::uint16_t sid = effective_source_id();

    if (iommu::is_enabled()) {
        irte_idx = iommu::allocate_irte(segment, sid, vec, apic_id, false);
        if (irte_idx < 0) {
            return SYS_ERR_NO_SLOTS;
        }
        // Synchronously flush Interrupt Entry Cache so IRTE is visible before MSI fires
        iommu::mark_iec_flush_pending();
        iommu::flush_iotlb_if_pending();

        // Remappable Interrupt Format (Intel VT-d §5.1.2.2): SHV=0, IntFmt=1 (bit 4)
        std::uint32_t handle = static_cast<std::uint32_t>(irte_idx);
        msg_addr = 0xFEE00000ULL
                 | (1ULL << 4)
                 | (static_cast<std::uint64_t>(handle & 0x7FFFU) << 5)
                 | (static_cast<std::uint64_t>((handle >> 15) & 0x1U) << 2);
        msg_data = 0;
    } else {
        msg_addr = PCI::x86_64::makeMSIMessageAddress(apic_id);
        msg_data = PCI::x86_64::makeMSIMessageData(vec);
    }

    bool bind_ok = false;
    {
        Capability irq_pin;
        cap_derive_temp(irq_slot, &irq_pin);
        if (!irq_cslots[msi_idx].is_null()) {
            cdt_remove_and_reparent(&irq_cslots[msi_idx]);
        }

        bind_ok = !irq_pin.is_null() &&
                  cap_bind_slot(&irq_cslots[msi_idx], &irq_pin, BindingSlotKind::DeviceIrq, this);
    }

    if (!bind_ok) {
        if (irte_idx >= 0) {
            iommu::free_irte(segment, sid, irte_idx);
            iommu::flush_iotlb_if_pending();
        }
        return SYS_ERR_INVALID;
    }

    irte_indices[msi_idx] = irte_idx;
    irq_active[msi_idx] = true;

    // Suppress legacy INTx when MSI/MSI-X is active
    std::uint16_t cmd = cfg_read16(config_virt, 0x04);
    cfg_write16(config_virt, 0x04, static_cast<std::uint16_t>(cmd | (1U << 10)));

    if (use_msix) {
        // Ensure Memory Space is enabled so MSI-X table MMIO writes reach the device
        if ((cmd & 0x0002U) == 0) {
            cfg_write16(config_virt, 0x04, static_cast<std::uint16_t>(cmd | (1U << 10) | 0x0002U));
        }
        std::uintptr_t tbl_virt = bars[msix.table_bar].phys_base + msix.table_offset + DIRECT_MAP_OFFSET;
        auto* tbl = reinterpret_cast<volatile PCI::MSIX::TableEntry*>(tbl_virt);
        tbl[msi_idx].Vector_Control = 1; // Mask vector before reprogramming address/data
        __asm__ volatile("" ::: "memory");
        tbl[msi_idx].MessageAddressLower32Bits = static_cast<std::uint32_t>(msg_addr);
        tbl[msi_idx].MessageAddressUpper32Bits = static_cast<std::uint32_t>(msg_addr >> 32);
        tbl[msi_idx].MessageData = msg_data;
        __asm__ volatile("" ::: "memory");
        auto msix_hw_mask = [](void* ctx, std::size_t idx, bool masked) {
            auto* d = static_cast<PciDeviceEntry*>(ctx);
            if (!d || !d->config_virt || !d->is_msix_table_valid() || idx >= d->msix.num_vectors) return;
            if ((cfg_read16(d->config_virt, 0x04) & 0x0002U) == 0) return;
            std::uintptr_t t_virt = d->bars[d->msix.table_bar].phys_base +
                                    d->msix.table_offset + DIRECT_MAP_OFFSET;
            auto* t = reinterpret_cast<volatile PCI::MSIX::TableEntry*>(t_virt);
            t[idx].Vector_Control = masked ? 1U : 0U;
        };
        handler.setHwMaskOwner(this, msi_idx, msix_hw_mask);
        tbl[msi_idx].Vector_Control = handler.isMasked() ? 1U : 0U;

        std::uint16_t mc = cfg_read16(config_virt, static_cast<std::uint16_t>(msix.cap_offset + 2));
        mc = static_cast<std::uint16_t>((mc & ~(1U << 14)) | (1U << 15)); // Enable=1, FunctionMask=0
        cfg_write16(config_virt, static_cast<std::uint16_t>(msix.cap_offset + 2), mc);
    } else {
        // Classic MSI
        auto msi_pvm_hw_mask = [](void* ctx, std::size_t idx, bool masked) {
            auto* d = static_cast<PciDeviceEntry*>(ctx);
            if (!d || !d->config_virt || !d->msi.present || !d->msi.per_vector_mask || idx != 0) return;
            std::uint16_t mask_off = static_cast<std::uint16_t>(d->msi.cap_offset + (d->msi.is_64bit ? 16U : 12U));
            cfg_write32(d->config_virt, mask_off, masked ? 1U : 0U);
        };
        handler.setHwMaskOwner(this, msi_idx, msi.per_vector_mask ? msi_pvm_hw_mask : nullptr);
        std::uint32_t init_pvm = handler.isMasked() ? 1U : 0U;
        cfg_write32(config_virt, static_cast<std::uint16_t>(msi.cap_offset + 4), static_cast<std::uint32_t>(msg_addr));
        if (msi.is_64bit) {
            cfg_write32(config_virt, static_cast<std::uint16_t>(msi.cap_offset + 8), static_cast<std::uint32_t>(msg_addr >> 32));
            cfg_write16(config_virt, static_cast<std::uint16_t>(msi.cap_offset + 12), static_cast<std::uint16_t>(msg_data));
            if (msi.per_vector_mask) {
                cfg_write32(config_virt, static_cast<std::uint16_t>(msi.cap_offset + 16), init_pvm);
            }
        } else {
            cfg_write16(config_virt, static_cast<std::uint16_t>(msi.cap_offset + 8), static_cast<std::uint16_t>(msg_data));
            if (msi.per_vector_mask) {
                cfg_write32(config_virt, static_cast<std::uint16_t>(msi.cap_offset + 12), init_pvm);
            }
        }
        std::uint16_t mc = cfg_read16(config_virt, static_cast<std::uint16_t>(msi.cap_offset + 2));
        // Clear Multiple Message Enable (bits [6:4]) and set MSI Enable (bit 0)
        cfg_write16(config_virt, static_cast<std::uint16_t>(msi.cap_offset + 2),
                    static_cast<std::uint16_t>((mc & ~(0x7U << 4)) | 1U));
    }

    return 0;
}

void PciDeviceEntry::on_irq_cslot_released(PciDeviceEntry* dev, IRQHandler* old_irq) {
    if (!dev) return;
    for (std::size_t i = 0; i < MAX_DEVICE_IRQS; ++i) {
        if (dev->irq_active[i] && dev->irq_cslots[i].is_null()) {
            dev->irq_active[i] = false;
            if (old_irq) {
                old_irq->clearHwMaskOwner(dev, i);
            }

            if (dev->is_msix_table_valid() && i < dev->msix.num_vectors && dev->config_virt) {
                std::uint16_t cmd = cfg_read16(dev->config_virt, 0x04);
                if (cmd & 0x0002U) {
                    std::uintptr_t tbl_virt = dev->bars[dev->msix.table_bar].phys_base +
                                              dev->msix.table_offset + DIRECT_MAP_OFFSET;
                    auto* tbl = reinterpret_cast<volatile PCI::MSIX::TableEntry*>(tbl_virt);
                    tbl[i].Vector_Control = 1; // Mask vector
                } else {
                    std::uint16_t mc = cfg_read16(dev->config_virt, static_cast<std::uint16_t>(dev->msix.cap_offset + 2));
                    cfg_write16(dev->config_virt, static_cast<std::uint16_t>(dev->msix.cap_offset + 2),
                                static_cast<std::uint16_t>(mc & ~(1U << 15)));
                }
            } else if (dev->msi.present && i == 0 && dev->config_virt) {
                std::uint16_t mc = cfg_read16(dev->config_virt, static_cast<std::uint16_t>(dev->msi.cap_offset + 2));
                cfg_write16(dev->config_virt, static_cast<std::uint16_t>(dev->msi.cap_offset + 2),
                            static_cast<std::uint16_t>(mc & ~1U));
            }

            if (dev->irte_indices[i] >= 0) {
                iommu::free_irte(dev->segment, dev->effective_source_id(), dev->irte_indices[i]);
                dev->irte_indices[i] = -1;
            }
        }
    }

    if (dev->msix.present && dev->config_virt) {
        bool any_active = false;
        for (std::size_t i = 0; i < MAX_DEVICE_IRQS; ++i) {
            if (dev->irq_active[i]) { any_active = true; break; }
        }
        if (!any_active) {
            std::uint16_t mc = cfg_read16(dev->config_virt, static_cast<std::uint16_t>(dev->msix.cap_offset + 2));
            cfg_write16(dev->config_virt, static_cast<std::uint16_t>(dev->msix.cap_offset + 2),
                        static_cast<std::uint16_t>(mc & ~(1U << 15)));
        }
    }
}

// ---------------------------------------------------------------------------
// IommuGroupEntry
// ---------------------------------------------------------------------------

void IommuGroupEntry::add_alias_bdf(std::uint16_t seg, std::uint8_t bus, std::uint8_t dev, std::uint8_t func) {
    for (std::size_t i = 0; i < context_bdf_count; ++i) {
        if (context_bdfs[i] &&
            context_bdfs[i]->segment == seg &&
            context_bdfs[i]->bus == bus &&
            context_bdfs[i]->dev == dev &&
            context_bdfs[i]->func == func) {
            return;
        }
    }
    for (std::size_t i = 0; i < alias_bdf_count; ++i) {
        if (alias_bdfs[i].segment == seg &&
            alias_bdfs[i].bus == bus &&
            alias_bdfs[i].dev == dev &&
            alias_bdfs[i].func == func) {
            return;
        }
    }
    if (alias_bdf_count >= MAX_GROUP_BDFS) {
        kernel_panic("DeviceManager: MAX_GROUP_BDFS exceeded (alias)");
    }
    alias_bdfs[alias_bdf_count++] = {seg, bus, dev, func};
}

void IommuGroupEntry::add_ref() {
    ++ref_count;
}

void IommuGroupEntry::release_ref() {
    if (ref_count > 0) {
        --ref_count;
        if (ref_count == 0) {
            if (!ioas_cslot.is_null()) {
                cdt_remove_and_reparent(&ioas_cslot);
            }
            if (!fault_notif_cslot.is_null()) {
                cdt_remove_and_reparent(&fault_notif_cslot);
            }
        }
    }
}

int IommuGroupEntry::bind_ioas(Capability* iopt_slot) {
    if (!iopt_slot || iopt_slot->type() != CapType::IOPageTable) {
        return SYS_ERR_INVALID_TYPE;
    }
    if (!ioas_cslot.is_null()) {
        // Intel VT-d §6.5.2.3: never overwrite a Present Context Entry directly
        return SYS_ERR_BUSY;
    }
    if (!iopt_slot->rights().has_object(ObjectRights::IOPageTable::BIND_GROUP)) {
        return SYS_ERR_PERM;
    }

    auto iopt_cap = TypedCap<IOPageTableData>::from(iopt_slot);
    if (!iopt_cap || !iopt_cap->table) return SYS_ERR_INVALID;
    IOPageTableObject* iopt = iopt_cap->table;
    if (iopt->level() != iommu::pt_levels()) {
        return SYS_ERR_INVALID;
    }

    if (!iopt->acquire_domain_id_for_bind()) {
        return SYS_ERR_NO_MEMORY;
    }

    std::size_t ctx_done = 0;
    std::size_t alias_done = 0;
    bool ctx_ok = true;

    for (std::size_t i = 0; i < context_bdf_count; ++i) {
        PciDeviceEntry* bdf_ent = context_bdfs[i];
        if (bdf_ent) {
            if (!iommu::set_context_entry(bdf_ent->segment, bdf_ent->bus, bdf_ent->dev, bdf_ent->func,
                                          iopt->phys_addr(), iopt->domain_id())) {
                ctx_ok = false;
                break;
            }
        }
        ctx_done = i + 1;
    }
    if (ctx_ok) {
        for (std::size_t i = 0; i < alias_bdf_count; ++i) {
            const BdfKey& ak = alias_bdfs[i];
            if (!iommu::set_context_entry(ak.segment, ak.bus, ak.dev, ak.func,
                                          iopt->phys_addr(), iopt->domain_id())) {
                ctx_ok = false;
                break;
            }
            alias_done = i + 1;
        }
    }

    if (!ctx_ok || !cap_bind_slot(&ioas_cslot, iopt_slot, BindingSlotKind::IommuGroupIoas, this)) {
        for (std::size_t i = 0; i < alias_done; ++i) {
            const BdfKey& ak = alias_bdfs[i];
            iommu::clear_context_entry(ak.segment, ak.bus, ak.dev, ak.func);
        }
        for (std::size_t i = 0; i < ctx_done; ++i) {
            PciDeviceEntry* bdf_ent = context_bdfs[i];
            if (bdf_ent) {
                iommu::clear_context_entry(bdf_ent->segment, bdf_ent->bus, bdf_ent->dev, bdf_ent->func);
            }
        }
        iopt->release_domain_id_for_unbind();
        return SYS_ERR_INVALID;
    }
    return 0;
}

int IommuGroupEntry::unbind_ioas() {
    if (ioas_cslot.is_null()) {
        return SYS_ERR_INVALID_STATE;
    }
    cdt_remove_and_reparent(&ioas_cslot);
    return 0;
}

int IommuGroupEntry::set_fault_notification(Capability* notif_slot, std::uint64_t badge) {
    if (notif_slot != nullptr) {
        if (notif_slot->is_null()) {
            return SYS_ERR_INVALID;
        }
        if (notif_slot->type() != CapType::Notification) {
            return SYS_ERR_INVALID_TYPE;
        }
        if (!notif_slot->rights().has_object(ObjectRights::Notification::WRITE)) {
            return SYS_ERR_PERM;
        }
        auto notif_cap = TypedCap<NotificationData>::from(notif_slot);
        if (!notif_cap || !notif_cap->notification) {
            return SYS_ERR_INVALID;
        }
        if (notif_cap->badge != 0) {
            badge = notif_cap->badge;
        }
        if (badge == 0) {
            return SYS_ERR_INVALID;
        }
    }

    Capability notif_pin;
    if (notif_slot != nullptr) {
        cap_derive_temp(notif_slot, &notif_pin);
    }
    if (!fault_notif_cslot.is_null()) {
        cdt_remove_and_reparent(&fault_notif_cslot);
    }
    bool ok = true;
    if (notif_slot != nullptr) {
        ok = !notif_pin.is_null() &&
             cap_bind_slot(&fault_notif_cslot, &notif_pin, BindingSlotKind::IommuGroupFaultNotif, this, badge, true);
    }
    return ok ? 0 : SYS_ERR_INVALID;
}

void IommuGroupEntry::record_and_notify_fault(std::uint16_t source_id, std::uint64_t fault_addr,
                                              std::uint8_t reason, bool is_read) {
    last_fault_addr = fault_addr;
    last_fault_info = (1ULL << 63)
                    | (is_read ? (1ULL << 62) : 0ULL)
                    | (static_cast<std::uint64_t>(reason) << 32)
                    | static_cast<std::uint64_t>(source_id);
    if (auto cap = TypedCap<NotificationData>::from(&fault_notif_cslot)) {
        if (cap->notification && cap->badge != 0) {
            cap->notification->signal(cap->badge);
        }
    }
}

void IommuGroupEntry::on_ioas_cslot_released(IommuGroupEntry* grp, IOPageTableObject* old_iopt) {
    if (!grp) return;

    // 1. Clear Bus Master Enable on all endpoints in this group immediately
    for (std::size_t i = 0; i < grp->device_count; ++i) {
        if (grp->devices[i]) {
            grp->devices[i]->set_bus_master(false);
        }
    }

    // 2. Clear VT-d Context Entries for all BDFs (endpoints + bridges + alias BDFs)
    for (std::size_t i = 0; i < grp->context_bdf_count; ++i) {
        PciDeviceEntry* bdf_ent = grp->context_bdfs[i];
        if (bdf_ent) {
            iommu::clear_context_entry(bdf_ent->segment, bdf_ent->bus, bdf_ent->dev, bdf_ent->func);
        }
    }
    for (std::size_t i = 0; i < grp->alias_bdf_count; ++i) {
        const BdfKey& ak = grp->alias_bdfs[i];
        iommu::clear_context_entry(ak.segment, ak.bus, ak.dev, ak.func);
    }

    // 3. Decrement IOAS bound count and defer DID return until IOTLB flush completes
    if (old_iopt) {
        old_iopt->release_domain_id_for_unbind();
    }

    // 4. Schedule Context Cache & IOTLB invalidation
    iommu::mark_context_cache_flush_pending();
    iommu::mark_iotlb_flush_pending();
}

// ---------------------------------------------------------------------------
// DeviceManager
// ---------------------------------------------------------------------------

DeviceManager& DeviceManager::instance() {
    static DeviceManager inst;
    return inst;
}

void on_iommu_fault_callback(std::uint16_t segment, std::uint16_t source_id,
                             std::uint64_t fault_addr, std::uint8_t reason, bool is_read) {
    if (IommuGroupEntry* grp = DeviceManager::instance().find_group_by_bdf(segment, source_id)) {
        grp->record_and_notify_fault(source_id, fault_addr, reason, is_read);
    }
}

void build_iommu_groups_uf(PciDeviceEntry* devs, std::size_t count, std::size_t* uf) {
    for (std::size_t i = 0; i < count; ++i) uf[i] = i;

    auto uf_find = [&](std::size_t x) -> std::size_t {
        while (uf[x] != x) {
            uf[x] = uf[uf[x]];
            x = uf[x];
        }
        return x;
    };
    auto uf_unite = [&](std::size_t a, std::size_t b) {
        std::size_t ra = uf_find(a);
        std::size_t rb = uf_find(b);
        if (ra != rb) uf[rb] = ra;
    };

    for (std::size_t i = 0; i < count; ++i) {
        PciDeviceEntry& di = devs[i];
        // 1. Merge functions behind non-ACS bridges or PCIe-to-PCI bridges (aliasing)
        for (std::size_t j = 0; j < count; ++j) {
            if (i == j) continue;
            const PciDeviceEntry& dj = devs[j];
            if (dj.is_bridge && dj.segment == di.segment &&
                dj.secondary_bus != 0 &&
                di.bus >= dj.secondary_bus && di.bus <= dj.subordinate_bus) {
                bool pcie_to_pci = (dj.is_pcie && dj.device_port_type == 7);
                bool switch_upstream = (dj.is_pcie && dj.device_port_type == 5);
                if (pcie_to_pci) {
                    uf_unite(i, j);
                    std::uint16_t cand_sid = static_cast<std::uint16_t>(dj.secondary_bus) << 8;
                    if (!di.has_alias_sid || cand_sid < di.alias_sid) {
                        di.has_alias_sid = true;
                        di.alias_sid = cand_sid;
                    }
                } else if (!switch_upstream && !dj.acs_isolated) {
                    uf_unite(i, j);
                }
            }
        }
        // 1b. Merge non-ACS PCIe Switch Downstream Port (port_type == 6) with its direct Switch Upstream Port (port_type == 5)
        if (di.is_bridge && di.is_pcie && di.device_port_type == 6 && !di.acs_isolated) {
            for (std::size_t j = 0; j < count; ++j) {
                if (i == j) continue;
                const PciDeviceEntry& uj = devs[j];
                if (uj.is_bridge && uj.is_pcie && uj.device_port_type == 5 &&
                    uj.segment == di.segment && uj.secondary_bus != 0 && uj.secondary_bus == di.bus) {
                    uf_unite(i, j);
                }
            }
        }
        // 2. Merge multifunction functions sharing (segment, bus, dev) unless all are ACS-isolated
        if (di.is_multifunction) {
            for (std::size_t j = i + 1; j < count; ++j) {
                const PciDeviceEntry& dj = devs[j];
                if (dj.segment == di.segment && dj.bus == di.bus && dj.dev == di.dev) {
                    if (!di.acs_isolated || !dj.acs_isolated) {
                        uf_unite(i, j);
                    }
                }
            }
        }
    }
}

void DeviceManager::init(void* rsdp_virt) {
    if (initialized_) return;
    initialized_ = true;
    device_count_ = 0;
    group_count_ = 0;
    iommu::set_fault_callback(&on_iommu_fault_callback);

    if (!rsdp_virt) return;
    auto* rsdp = reinterpret_cast<ACPI::RootSystemDescriptionPointer*>(rsdp_virt);
    if (!ACPIUtils::isValidRsdpV2(rsdp)) return;
    auto* xsdt = reinterpret_cast<ACPI::ExtendedSystemDescriptionTable*>(rsdp->XsdtAddress + DIRECT_MAP_OFFSET);
    ACPIUtils::ExtendedSystemDescriptionTableWrapper xsdt_wrap(xsdt);

    auto* mcfg = xsdt_wrap.getTable<PCIe::MemorymappedConfigurationSpaceDescriptionTable>();
    if (!mcfg) {
        dprint("[DeviceManager] ACPI MCFG not found.\n\r");
        return;
    }

    std::size_t mcfg_cnt = mcfg->size();
    for (std::size_t m = 0; m < mcfg_cnt; ++m) {
        auto* desc = mcfg->getDescription(m);
        std::uint64_t base_addr = desc->getBaseAddress();
        if (base_addr == 0 || (base_addr & 0xFFFULL) != 0) continue;
        std::uint16_t seg = desc->PCISegmentGroupNumber;

        for (std::uint32_t bus = desc->StartPCIBusNumber; bus <= desc->EndPCIBusNumber; ++bus) {
            for (std::uint8_t dev = 0; dev < 32; ++dev) {
                std::uintptr_t f0_phys = desc->getEcamPhys(static_cast<std::uint8_t>(bus), dev, 0);
                std::uintptr_t f0_virt = f0_phys + DIRECT_MAP_OFFSET;
                std::uint16_t f0_vid = cfg_read16(f0_virt, 0x00);
                if (f0_vid == 0xFFFFU || f0_vid == 0x0000U) continue;

                std::uint8_t f0_ht = cfg_read8(f0_virt, 0x0E);
                bool multi = (f0_ht & 0x80U) != 0;
                std::uint8_t max_func = multi ? 8 : 1;

                for (std::uint8_t func = 0; func < max_func; ++func) {
                    std::uintptr_t cfg_virt = f0_virt + (static_cast<std::uintptr_t>(func) << 12);
                    std::uint16_t vid = cfg_read16(cfg_virt, 0x00);
                    if (vid == 0xFFFFU || vid == 0x0000U) continue;
                    if (device_count_ >= MAX_PCI_DEVICES) {
                        kernel_panic("DeviceManager: MAX_PCI_DEVICES exceeded");
                    }

                    PciDeviceEntry& e = devices_[device_count_++];
                    e.segment = seg;
                    e.bus = static_cast<std::uint8_t>(bus);
                    e.dev = dev;
                    e.func = func;
                    e.vendor_id = vid;
                    e.device_id = cfg_read16(cfg_virt, 0x02);
                    e.prog_if = cfg_read8(cfg_virt, 0x09);
                    e.sub_class = cfg_read8(cfg_virt, 0x0A);
                    e.base_class = cfg_read8(cfg_virt, 0x0B);
                    e.header_type = cfg_read8(cfg_virt, 0x0E) & 0x7FU;
                    e.is_bridge = (e.header_type != 0);
                    e.is_multifunction = multi;
                    e.config_virt = cfg_virt;

                    // Standard capabilities: PCIe (0x10), MSI (0x05), MSI-X (0x11)
                    std::uint8_t cap_off = 0;
                    if (find_std_cap(cfg_virt, 0x10, cap_off)) {
                        e.is_pcie = true;
                        e.pcie_cap_offset = cap_off;
                        std::uint16_t pcie_caps = cfg_read16(cfg_virt, static_cast<std::uint16_t>(cap_off + 2));
                        e.device_port_type = static_cast<std::uint8_t>((pcie_caps >> 4) & 0xFU);
                        std::uint32_t dev_caps = cfg_read32(cfg_virt, static_cast<std::uint16_t>(cap_off + 4));
                        e.has_flr = (dev_caps & (1U << 28)) != 0;
                    }

                    if (find_std_cap(cfg_virt, PCI::CapabilityID_MSI, cap_off)) {
                        e.msi.present = true;
                        e.msi.cap_offset = cap_off;
                        std::uint16_t mc = cfg_read16(cfg_virt, static_cast<std::uint16_t>(cap_off + 2));
                        e.msi.is_64bit = (mc & (1U << 7)) != 0;
                        e.msi.per_vector_mask = (mc & (1U << 8)) != 0;
                        // Disable MSI initially until configured by driver/kernel
                        cfg_write16(cfg_virt, static_cast<std::uint16_t>(cap_off + 2), static_cast<std::uint16_t>(mc & ~1U));
                    }

                    if (find_std_cap(cfg_virt, PCI::CapabilityID_MSIX, cap_off)) {
                        e.msix.present = true;
                        e.msix.cap_offset = cap_off;
                        std::uint16_t mc = cfg_read16(cfg_virt, static_cast<std::uint16_t>(cap_off + 2));
                        e.msix.num_vectors = static_cast<std::uint16_t>((mc & 0x07FFU) + 1U);
                        std::uint32_t tbl = cfg_read32(cfg_virt, static_cast<std::uint16_t>(cap_off + 4));
                        std::uint32_t pba = cfg_read32(cfg_virt, static_cast<std::uint16_t>(cap_off + 8));
                        e.msix.table_bar = static_cast<std::uint8_t>(tbl & 0x7U);
                        e.msix.table_offset = tbl & ~0x7U;
                        e.msix.pba_bar = static_cast<std::uint8_t>(pba & 0x7U);
                        e.msix.pba_offset = pba & ~0x7U;
                        // Disable MSI-X initially
                        cfg_write16(cfg_virt, static_cast<std::uint16_t>(cap_off + 2), static_cast<std::uint16_t>(mc & ~(1U << 15)));
                    }

                    // PCIe Extended Capabilities: enable ACS (0x000D) and disable ATS (0x000F)
                    configure_pcie_acs_and_ats(e, false);

                    if (e.is_bridge) {
                        e.secondary_bus = cfg_read8(cfg_virt, 0x19);
                        e.subordinate_bus = cfg_read8(cfg_virt, 0x1A);
                        // Ensure bridge Memory Space + Bus Master forwarding is active
                        std::uint16_t bcmd = cfg_read16(cfg_virt, 0x04);
                        cfg_write16(cfg_virt, 0x04, static_cast<std::uint16_t>(bcmd | 0x0006U));
                    } else {
                        // Cache BARs once at boot while Memory/IO/BME are off, then leave BME=0
                        probe_device_bars(e);
                        if (e.msix.present && !e.is_msix_table_valid()) {
                            e.msix.present = false;
                        }
                    }
                }
            }
        }
    }

    // Build IOMMU Groups via union-find over discovered PCI functions
    std::size_t uf[MAX_PCI_DEVICES]{};
    build_iommu_groups_uf(devices_, device_count_, uf);

    auto uf_find = [&](std::size_t x) -> std::size_t {
        while (uf[x] != x) {
            uf[x] = uf[uf[x]];
            x = uf[x];
        }
        return x;
    };

    // Create IommuGroupEntry for each union-find component containing >= 1 endpoint
    for (std::size_t root = 0; root < device_count_; ++root) {
        if (uf_find(root) != root) continue;
        bool has_endpoint = false;
        for (std::size_t k = 0; k < device_count_; ++k) {
            if (uf_find(k) == root && !devices_[k].is_bridge) {
                has_endpoint = true;
                break;
            }
        }
        if (!has_endpoint) continue;
        if (group_count_ >= MAX_IOMMU_GROUPS) {
            kernel_panic("DeviceManager: MAX_IOMMU_GROUPS exceeded");
        }

        std::uint32_t gid = static_cast<std::uint32_t>(group_count_);
        IommuGroupEntry& grp = groups_[group_count_++];
        grp.group_id = gid;
        grp.segment = devices_[root].segment;

        for (std::size_t k = 0; k < device_count_; ++k) {
            if (uf_find(k) != root) continue;
            if (grp.context_bdf_count >= MAX_GROUP_BDFS) {
                kernel_panic("DeviceManager: MAX_GROUP_BDFS exceeded (context)");
            }
            grp.context_bdfs[grp.context_bdf_count++] = &devices_[k];
            if (devices_[k].is_bridge && devices_[k].secondary_bus != 0 &&
                (!devices_[k].is_pcie || devices_[k].device_port_type == 7 || devices_[k].device_port_type == 8)) {
                grp.add_alias_bdf(devices_[k].segment, devices_[k].secondary_bus, 0, 0);
            }
            if (!devices_[k].is_bridge) {
                if (grp.device_count >= MAX_GROUP_BDFS) {
                    kernel_panic("DeviceManager: MAX_GROUP_BDFS exceeded (device)");
                }
                grp.devices[grp.device_count++] = &devices_[k];
                devices_[k].group = &grp;
            }
        }
    }

    dprint("[DeviceManager] Probed ");
    dprint_dec(device_count_);
    dprint(" PCI functions into ");
    dprint_dec(group_count_);
    dprint(" IOMMU groups.\n\r");
}

IommuGroupEntry* DeviceManager::get_group(std::uint32_t group_id) {
    if (group_id >= group_count_) return nullptr;
    return &groups_[group_id];
}

IommuGroupEntry* DeviceManager::find_group_by_bdf(std::uint16_t segment, std::uint16_t source_id) {
    for (std::size_t g = 0; g < group_count_; ++g) {
        if (groups_[g].segment != segment) continue;
        for (std::size_t i = 0; i < groups_[g].context_bdf_count; ++i) {
            PciDeviceEntry* e = groups_[g].context_bdfs[i];
            if (e && e->source_id() == source_id) {
                return &groups_[g];
            }
        }
        for (std::size_t i = 0; i < groups_[g].alias_bdf_count; ++i) {
            if (groups_[g].alias_bdfs[i].source_id() == source_id) {
                return &groups_[g];
            }
        }
    }
    return nullptr;
}

PciDeviceEntry* DeviceManager::find_device_by_segment_bdf(std::uint32_t segment_bdf) {
    for (std::size_t i = 0; i < device_count_; ++i) {
        if (!devices_[i].is_bridge && devices_[i].segment_bdf() == segment_bdf) {
            return &devices_[i];
        }
    }
    return nullptr;
}

} // namespace oz
