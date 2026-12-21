#include "core/device/PciDevice.hpp"
#include "core/device/IommuGroup.hpp"
#include "core/cap/CapOperations.hpp"
#include "core/device/IRQHandler.hpp"
#include "drivers/pci/PCI.hpp"
#include "drivers/pci/PciEcamView.hpp"
#include "hardware/x86_64.hpp"
#include "memory/Address.hpp"
#include "utils/ScopeExit.hpp"
#include "utils/utils.hpp"
#include <oz/ErrorCodes.hpp>
#include <memory>
#include <utility>

namespace oz {

void probe_device_bars(PciDeviceEntry& e) {
    pci::PciEcamView cfg{e.config_virt};
    std::uint16_t orig_cmd = cfg.read16(0x04);
    // Disable I/O, Memory Space, and Bus Master during BAR sizing
    cfg.write16(0x04, static_cast<std::uint16_t>(orig_cmd & ~0x0007U));
    // Restore original Command with Bus Master Enable forced OFF (bit 2 = 0)
    auto cmd_guard = make_scope_exit([cfg, orig_cmd] {
        cfg.write16(0x04, static_cast<std::uint16_t>(orig_cmd & ~0x0004U));
    });

    for (std::uint8_t b = 0; b < 6; ++b) {
        std::uint16_t off = static_cast<std::uint16_t>(0x10 + b * 4);
        std::uint32_t orig_lo = cfg.read32(off);
        e.raw_bars[b] = orig_lo;

        if (orig_lo & 0x1U) {
            // I/O Space BAR
            cfg.write32(off, 0xFFFFFFFFU);
            std::uint32_t mask = cfg.read32(off);
            cfg.write32(off, orig_lo);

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
            std::uint32_t orig_hi = cfg.read32(off_hi);
            e.raw_bars[b + 1] = orig_hi;

            cfg.write32(off, 0xFFFFFFFFU);
            cfg.write32(off_hi, 0xFFFFFFFFU);
            std::uint32_t mask_lo = cfg.read32(off);
            std::uint32_t mask_hi = cfg.read32(off_hi);
            cfg.write32(off, orig_lo);
            cfg.write32(off_hi, orig_hi);

            std::uint64_t phys = (orig_lo & ~0xFULL) | (static_cast<std::uint64_t>(orig_hi) << 32);
            std::uint64_t mask64 = (static_cast<std::uint64_t>(mask_hi) << 32) | (mask_lo & ~0xFULL);
            std::uint64_t size = (~mask64) + 1ULL;
            if (phys != 0 && mask64 != 0 && (mask_lo != 0xFFFFFFFFU || mask_hi != 0xFFFFFFFFU) &&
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
            cfg.write32(off, 0xFFFFFFFFU);
            std::uint32_t mask_lo = cfg.read32(off);
            cfg.write32(off, orig_lo);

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
}

void configure_pcie_acs_and_ats(PciDeviceEntry& e, bool panic_on_violation) {
    pci::PciEcamView cfg{e.config_virt};
    if (!e.is_pcie || !cfg) return;
    bool was_acs_isolated = e.acs_isolated;
    bool is_downstream_port = (e.device_port_type == 4 || e.device_port_type == 6);
    std::uint16_t ext_off = 0;

    bool found_acs = cfg.find_ext_cap(0x000D, ext_off);
    bool now_acs_isolated = false;
    if (found_acs) {
        std::uint16_t acs_cap = cfg.read16(static_cast<std::uint16_t>(ext_off + 4));
        std::uint16_t acs_ctrl = cfg.read16(static_cast<std::uint16_t>(ext_off + 6));
        if (is_downstream_port || e.is_multifunction) {
            // Enable SV(0) | TB(1) | RR(2) | CR(3) | UF(4) where supported
            constexpr std::uint16_t ACS_REQ = 0x001FU;
            acs_ctrl = static_cast<std::uint16_t>((acs_ctrl & ~ACS_REQ) | (acs_cap & ACS_REQ));
            cfg.write16(static_cast<std::uint16_t>(ext_off + 6), acs_ctrl);
            acs_ctrl = cfg.read16(static_cast<std::uint16_t>(ext_off + 6));
        }
        now_acs_isolated = ((acs_ctrl & 0x001DU) == 0x001DU);
    }

    if (panic_on_violation && was_acs_isolated && !now_acs_isolated) {
        kernel_panic("DeviceManager: ACS isolation lost after FLR");
    }
    e.acs_isolated = now_acs_isolated;

    if (cfg.find_ext_cap(0x000F, ext_off)) {
        // Explicitly disable PCIe ATS (bit 15 of ATS Control at +6)
        std::uint16_t ats_ctrl = cfg.read16(static_cast<std::uint16_t>(ext_off + 6));
        if (ats_ctrl & (1U << 15)) {
            cfg.write16(static_cast<std::uint16_t>(ext_off + 6),
                        static_cast<std::uint16_t>(ats_ctrl & ~(1U << 15)));
            ats_ctrl = cfg.read16(static_cast<std::uint16_t>(ext_off + 6));
        }
        if (ats_ctrl & (1U << 15)) {
            if (panic_on_violation) {
                kernel_panic("DeviceManager: failed to disable ATS after FLR");
            }
            e.acs_isolated = false;
        }
    }
}

void init_device_slot(Capability* slot, PciDeviceEntry* dev, CapRights rights) {
    if (!slot || !slot->is_null()) {
        kernel_panic("init_device_slot: target slot is not null");
    }
    slot->clear_without_release();
    std::construct_at(reinterpret_cast<DeviceData*>(slot->data), DeviceData{
        .device = dev,
        .segment_bdf = dev ? dev->segment_bdf() : 0,
        .reserved = {}
    });
    if (dev) dev->add_ref();
    slot->init_header(CapType::Device, rights);
}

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
    pci::PciEcamView cfg{config_virt};
    if (!cfg || is_bridge) return;
    std::uint16_t cmd = cfg.read16(0x04);
    if (enable) {
        cmd |= 0x0006U; // Memory Space + Bus Master Enable
    } else {
        cmd &= ~0x0004U; // Clear Bus Master Enable
    }
    cfg.write16(0x04, cmd);
}

void PciDeviceEntry::restore_cached_bars() {
    pci::PciEcamView cfg{config_virt};
    if (!cfg || is_bridge) return;
    std::uint16_t cmd = cfg.read16(0x04);
    cfg.write16(0x04, static_cast<std::uint16_t>(cmd & ~0x0007U));
    // Restore Memory/IO enables while keeping BME cleared
    auto cmd_guard = make_scope_exit([cfg, cmd] {
        cfg.write16(0x04, static_cast<std::uint16_t>((cmd & ~0x0004U) | 0x0002U));
    });
    for (std::uint8_t b = 0; b < 6; ++b) {
        cfg.write32(static_cast<std::uint16_t>(0x10 + b * 4), raw_bars[b]);
    }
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
        pci::PciEcamView cfg{config_virt};
        std::uint16_t dev_sts_off  = static_cast<std::uint16_t>(pcie_cap_offset + 0x0A);
        std::uint16_t dev_ctrl_off = static_cast<std::uint16_t>(pcie_cap_offset + 0x08);
        // Wait for Transactions Pending (bit 5) to clear
        bool tp_cleared = false;
        for (int i = 0; i < 100000; ++i) {
            if ((cfg.read16(dev_sts_off) & (1U << 5)) == 0) {
                tp_cleared = true;
                break;
            }
            __asm__ volatile("pause");
        }
        if (!tp_cleared) {
            dprint("[DeviceManager] WARNING: FLR Transactions Pending timeout\n\r");
            return SYS_ERR_BUSY;
        }
        std::uint16_t dev_ctrl = cfg.read16(dev_ctrl_off);
        cfg.write16(dev_ctrl_off, static_cast<std::uint16_t>(dev_ctrl | (1U << 15)));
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
    pci::PciEcamView cfg{config_virt};
    if (!cfg) return SYS_ERR_INVALID;
    if (width != 1 && width != 2 && width != 4) return SYS_ERR_INVALID;
    if (static_cast<std::uint32_t>(offset) + width > 4096U) return SYS_ERR_INVALID;
    if ((offset & (width - 1)) != 0) return SYS_ERR_INVALID;

    if (width == 1)      out_val = cfg.read8(offset);
    else if (width == 2) out_val = cfg.read16(offset);
    else                 out_val = cfg.read32(offset);
    return 0;
}

int PciDeviceEntry::write_config(std::uint16_t offset, std::uint8_t width, std::uint32_t val) {
    if (flr_in_progress) return SYS_ERR_BUSY;
    pci::PciEcamView cfg{config_virt};
    if (!cfg) return SYS_ERR_INVALID;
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
        std::uint16_t cur = cfg.read16(0x04U);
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
        cfg.write16(0x04U, new_val);
        return 0;
    }
    if ((offset == 0x0CU || offset == 0x0DU || offset == 0x3CU) && width == 1) {
        cfg.write8(offset, static_cast<std::uint8_t>(val & 0xFFU));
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

    auto irq_cap = TypedCap<IRQHandlerData>::from(irq_slot);
    if (!irq_cap) {
        return SYS_ERR_INVALID_TYPE;
    }
    if (!irq_cap.has_right(ObjectRights::IRQHandler::BIND_MSI)) {
        return SYS_ERR_PERM;
    }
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

    // Reject irq_slot if it is the existing irq_cslot or a CDT descendant of it;
    // otherwise releasing irq_cslots[msi_idx] would invalidate irq_slot before binding.
    if (!irq_cslots[msi_idx].is_null() && is_descendant_of(irq_slot, &irq_cslots[msi_idx])) {
        return SYS_ERR_INVALID;
    }

    // Allocate new IRTE BEFORE releasing old irq_cslot so allocation failure preserves prior binding.
    // UniqueIrte automatically releases the newly allocated IRTE on any early return (deferred IEC flush).
    iommu::UniqueIrte new_irte{};
    std::uint64_t msg_addr = 0;
    std::uint32_t msg_data = 0;
    std::uint8_t apic_id = oz::x86_64::getLocalAPICID();
    std::uint16_t sid = effective_source_id();

    if (iommu::is_enabled()) {
        new_irte = iommu::UniqueIrte::allocate(segment, sid, vec, apic_id, false);
        if (!new_irte) {
            return SYS_ERR_NO_SLOTS;
        }
        // Synchronously flush Interrupt Entry Cache so IRTE is visible before MSI fires
        iommu::mark_iec_flush_pending();
        iommu::flush_iotlb_if_pending();

        // Remappable Interrupt Format (Intel VT-d §5.1.2.2): SHV=0, IntFmt=1 (bit 4)
        std::uint32_t handle = static_cast<std::uint32_t>(new_irte.index());
        msg_addr = 0xFEE00000ULL
                 | (1ULL << 4)
                 | (static_cast<std::uint64_t>(handle & 0x7FFFU) << 5)
                 | (static_cast<std::uint64_t>((handle >> 15) & 0x1U) << 2);
        msg_data = 0;
    } else {
        msg_addr = PCI::x86_64::makeMSIMessageAddress(apic_id);
        msg_data = PCI::x86_64::makeMSIMessageData(vec);
    }

    {
        Capability irq_pin;
        if (!cap_derive_temp(irq_slot, &irq_pin)) {
            return SYS_ERR_INVALID;
        }
        if (!irq_cslots[msi_idx].is_null()) {
            cdt_remove_and_reparent(&irq_cslots[msi_idx]);
        }

        if (irq_pin.is_null() ||
            !cap_bind_slot<BindingSlotKind::DeviceIrq>(&irq_cslots[msi_idx], &irq_pin, this)) {
            return SYS_ERR_INVALID;
        }
    }

    irte_handles[msi_idx] = std::move(new_irte);
    irq_active[msi_idx] = true;

    // Suppress legacy INTx when MSI/MSI-X is active
    pci::PciEcamView cfg{config_virt};
    std::uint16_t cmd = cfg.read16(0x04);
    cfg.write16(0x04, static_cast<std::uint16_t>(cmd | (1U << 10)));

    if (use_msix) {
        // Ensure Memory Space is enabled so MSI-X table MMIO writes reach the device
        if ((cmd & 0x0002U) == 0) {
            cfg.write16(0x04, static_cast<std::uint16_t>(cmd | (1U << 10) | 0x0002U));
        }
        auto* tbl = phys_to_virt<volatile PCI::MSIX::TableEntry>(
            PhysAddr::from_raw(bars[msix.table_bar].phys_base).add(msix.table_offset));
        tbl[msi_idx].Vector_Control = 1; // Mask vector before reprogramming address/data
        __asm__ volatile("" ::: "memory");
        tbl[msi_idx].MessageAddressLower32Bits = static_cast<std::uint32_t>(msg_addr);
        tbl[msi_idx].MessageAddressUpper32Bits = static_cast<std::uint32_t>(msg_addr >> 32);
        tbl[msi_idx].MessageData = msg_data;
        __asm__ volatile("" ::: "memory");
        auto msix_hw_mask = [](void* ctx, std::size_t idx, bool masked) {
            auto* d = static_cast<PciDeviceEntry*>(ctx);
            if (!d || !d->config_virt || !d->is_msix_table_valid() || idx >= d->msix.num_vectors) return;
            pci::PciEcamView d_cfg{d->config_virt};
            if ((d_cfg.read16(0x04) & 0x0002U) == 0) return;
            auto* t = phys_to_virt<volatile PCI::MSIX::TableEntry>(
                PhysAddr::from_raw(d->bars[d->msix.table_bar].phys_base).add(d->msix.table_offset));
            t[idx].Vector_Control = masked ? 1U : 0U;
        };
        handler.setHwMaskOwner(this, msi_idx, msix_hw_mask);
        tbl[msi_idx].Vector_Control = handler.isMasked() ? 1U : 0U;

        std::uint16_t mc = cfg.read16(static_cast<std::uint16_t>(msix.cap_offset + 2));
        mc = static_cast<std::uint16_t>((mc & ~(1U << 14)) | (1U << 15)); // Enable=1, FunctionMask=0
        cfg.write16(static_cast<std::uint16_t>(msix.cap_offset + 2), mc);
    } else {
        // Classic MSI
        auto msi_pvm_hw_mask = [](void* ctx, std::size_t idx, bool masked) {
            auto* d = static_cast<PciDeviceEntry*>(ctx);
            if (!d || !d->config_virt || !d->msi.present || !d->msi.per_vector_mask || idx != 0) return;
            std::uint16_t mask_off = static_cast<std::uint16_t>(d->msi.cap_offset + (d->msi.is_64bit ? 16U : 12U));
            pci::PciEcamView{d->config_virt}.write32(mask_off, masked ? 1U : 0U);
        };
        handler.setHwMaskOwner(this, msi_idx, msi.per_vector_mask ? msi_pvm_hw_mask : nullptr);
        std::uint32_t init_pvm = handler.isMasked() ? 1U : 0U;
        cfg.write32(static_cast<std::uint16_t>(msi.cap_offset + 4), static_cast<std::uint32_t>(msg_addr));
        if (msi.is_64bit) {
            cfg.write32(static_cast<std::uint16_t>(msi.cap_offset + 8), static_cast<std::uint32_t>(msg_addr >> 32));
            cfg.write16(static_cast<std::uint16_t>(msi.cap_offset + 12), static_cast<std::uint16_t>(msg_data));
            if (msi.per_vector_mask) {
                cfg.write32(static_cast<std::uint16_t>(msi.cap_offset + 16), init_pvm);
            }
        } else {
            cfg.write16(static_cast<std::uint16_t>(msi.cap_offset + 8), static_cast<std::uint16_t>(msg_data));
            if (msi.per_vector_mask) {
                cfg.write32(static_cast<std::uint16_t>(msi.cap_offset + 12), init_pvm);
            }
        }
        std::uint16_t mc = cfg.read16(static_cast<std::uint16_t>(msi.cap_offset + 2));
        // Clear Multiple Message Enable (bits [6:4]) and set MSI Enable (bit 0)
        cfg.write16(static_cast<std::uint16_t>(msi.cap_offset + 2),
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

            pci::PciEcamView cfg{dev->config_virt};
            if (dev->is_msix_table_valid() && i < dev->msix.num_vectors && cfg) {
                std::uint16_t cmd = cfg.read16(0x04);
                if (cmd & 0x0002U) {
                    auto* tbl = phys_to_virt<volatile PCI::MSIX::TableEntry>(
                        PhysAddr::from_raw(dev->bars[dev->msix.table_bar].phys_base).add(dev->msix.table_offset));
                    tbl[i].Vector_Control = 1; // Mask vector
                } else {
                    std::uint16_t mc = cfg.read16(static_cast<std::uint16_t>(dev->msix.cap_offset + 2));
                    cfg.write16(static_cast<std::uint16_t>(dev->msix.cap_offset + 2),
                                static_cast<std::uint16_t>(mc & ~(1U << 15)));
                }
            } else if (dev->msi.present && i == 0 && cfg) {
                std::uint16_t mc = cfg.read16(static_cast<std::uint16_t>(dev->msi.cap_offset + 2));
                cfg.write16(static_cast<std::uint16_t>(dev->msi.cap_offset + 2),
                            static_cast<std::uint16_t>(mc & ~1U));
            }

            dev->irte_handles[i].reset();
        }
    }

    if (dev->msix.present && dev->config_virt) {
        bool any_active = false;
        for (std::size_t i = 0; i < MAX_DEVICE_IRQS; ++i) {
            if (dev->irq_active[i]) { any_active = true; break; }
        }
        if (!any_active) {
            pci::PciEcamView cfg{dev->config_virt};
            std::uint16_t mc = cfg.read16(static_cast<std::uint16_t>(dev->msix.cap_offset + 2));
            cfg.write16(static_cast<std::uint16_t>(dev->msix.cap_offset + 2),
                        static_cast<std::uint16_t>(mc & ~(1U << 15)));
        }
    }
}

} // namespace oz
