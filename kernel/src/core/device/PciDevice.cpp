#include "core/device/PciDevice.hpp"
#include "core/device/IommuGroup.hpp"
#include "core/device/IRQHandler.hpp"
#include "core/cap/CapOperations.hpp"
#include "core/sched/CpuLocal.hpp"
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

void PciDeviceEntry::add_ref() {
    std::uint32_t prev = ref_count.fetch_add(1, std::impl::memory_order::relaxed);
    if (prev == 0xFFFFFFFFu) {
        kernel_panic("PciDeviceEntry: ref_count overflow");
    }
    if (group) group->add_ref();
}

void PciDeviceEntry::release() {
    std::uint32_t prev = ref_count.fetch_sub(1, std::impl::memory_order::acq_rel);
    if (prev == 0) {
        kernel_panic("PciDeviceEntry: ref_count underflow");
    }
    if (group) group->release();
}

void PciDeviceEntry::set_bus_master_locked(bool enable) {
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

void PciDeviceEntry::set_bus_master(bool enable) {
    SpinlockGuard g(state_lock_);
    set_bus_master_locked(enable);
}

void PciDeviceEntry::restore_cached_bars_locked() {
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

void PciDeviceEntry::restore_cached_bars() {
    SpinlockGuard g(state_lock_);
    restore_cached_bars_locked();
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
        DetachedCapSlot detached_irqs[MAX_DEVICE_IRQS]{};
        {
            SpinlockGuard g(state_lock_);
            if (flr_in_progress) {
                return SYS_ERR_BUSY;
            }
            set_bus_master_locked(false);
            for (std::size_t i = 0; i < MAX_DEVICE_IRQS; ++i) {
                if (!irq_cslots[i].is_null()) {
                    SpinlockGuard g_cdt(
                        cdt_lock_for_slot(irq_cslots[i].slot()),
                        "pci_flr_detach_irq_cdt");
                    irq_cslots[i].detach_into(detached_irqs[i]);
                }
            }
        }
        for (std::size_t i = 0; i < MAX_DEVICE_IRQS; ++i) {
            detached_irqs[i].reset();
        }
        bool tp_timeout = false;
        {
            SpinlockGuard g(state_lock_);
            if (flr_in_progress) {
                return SYS_ERR_BUSY;
            }
            set_bus_master_locked(false);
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
                tp_timeout = true;
            } else {
                std::uint16_t dev_ctrl = cfg.read16(dev_ctrl_off);
                cfg.write16(dev_ctrl_off, static_cast<std::uint16_t>(dev_ctrl | (1U << 15)));
                flr_start_tsc = oz::x86_64::rdtsc();
                flr_in_progress = true;
            }
        }
        if (tp_timeout) {
            dprint("[DeviceManager] WARNING: FLR Transactions Pending timeout\n\r");
            return SYS_ERR_BUSY;
        }
        return 0;
    } else if (phase == 1) {
        SpinlockGuard g(state_lock_);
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
        restore_cached_bars_locked();
        configure_pcie_acs_and_ats(*this, true);
        flr_in_progress = false;
        return 0;
    }
    return SYS_ERR_INVALID;
}

int PciDeviceEntry::derive_bar_frame(std::size_t bar_idx, CapSlot* device_slot, CapSlot* dst_slot) {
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
    *dst_slot = device_slot->create_child<FrameData>(
        frame_rights,
        bar.phys_base, static_cast<std::uint32_t>(page_count), FRAME_FLAG_IS_DEVICE,
        retain_embedded(this));
    return 0;
}

int PciDeviceEntry::read_config(std::uint16_t offset, std::uint8_t width, std::uint32_t& out_val) const {
    SpinlockGuard g(state_lock_);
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
    SpinlockGuard g(state_lock_);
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

namespace {

struct MsiMessage {
    iommu::UniqueIrte irte{};
    std::uint64_t     addr{0};
    std::uint32_t     data{0};
};

int allocate_msi_message(const PciDeviceEntry& dev, std::uint8_t vec,
                         std::uint8_t dest_apic_id, MsiMessage& out) {
    out = MsiMessage{};
    if (iommu::is_enabled()) {
        std::uint16_t sid = dev.effective_source_id();
        out.irte = iommu::UniqueIrte::allocate(dev.segment, sid, vec, dest_apic_id, false);
        if (!out.irte) {
            return SYS_ERR_NO_SLOTS;
        }
        // Synchronously flush Interrupt Entry Cache so IRTE is visible before MSI fires
        iommu::mark_iec_flush_pending();
        iommu::flush_iotlb_if_pending();

        // Remappable Interrupt Format (Intel VT-d §5.1.2.2): SHV=0, IntFmt=1 (bit 4)
        std::uint32_t handle = static_cast<std::uint32_t>(out.irte.index());
        out.addr = 0xFEE00000ULL
                 | (1ULL << 4)
                 | (static_cast<std::uint64_t>(handle & 0x7FFFU) << 5)
                 | (static_cast<std::uint64_t>((handle >> 15) & 0x1U) << 2);
        out.data = 0;
    } else {
        out.addr = PCI::x86_64::makeMSIMessageAddress(dest_apic_id);
        out.data = PCI::x86_64::makeMSIMessageData(vec);
    }
    return 0;
}

void program_msix_entry(PciDeviceEntry& dev, std::size_t msi_idx, IRQHandler& handler,
                        const MsiMessage& msg, pci::PciEcamView cfg, std::uint16_t cmd) {
    // Ensure Memory Space is enabled so MSI-X table MMIO writes reach the device
    if ((cmd & 0x0002U) == 0) {
        cfg.write16(0x04, static_cast<std::uint16_t>(cmd | (1U << 10) | 0x0002U));
    }
    auto* tbl = phys_to_virt<volatile PCI::MSIX::TableEntry>(
        PhysAddr::from_raw(dev.bars[dev.msix.table_bar].phys_base).add(dev.msix.table_offset));
    tbl[msi_idx].Vector_Control = 1; // Mask vector before reprogramming address/data
    __asm__ volatile("" ::: "memory");
    tbl[msi_idx].MessageAddressLower32Bits = static_cast<std::uint32_t>(msg.addr);
    tbl[msi_idx].MessageAddressUpper32Bits = static_cast<std::uint32_t>(msg.addr >> 32);
    tbl[msi_idx].MessageData = msg.data;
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
    handler.setHwMaskOwner_locked(&dev, msi_idx, msix_hw_mask);
    tbl[msi_idx].Vector_Control = handler.isMasked_locked() ? 1U : 0U;

    std::uint16_t mc = cfg.read16(static_cast<std::uint16_t>(dev.msix.cap_offset + 2));
    mc = static_cast<std::uint16_t>((mc & ~(1U << 14)) | (1U << 15)); // Enable=1, FunctionMask=0
    cfg.write16(static_cast<std::uint16_t>(dev.msix.cap_offset + 2), mc);
}

void program_classic_msi(PciDeviceEntry& dev, std::size_t msi_idx, IRQHandler& handler,
                         const MsiMessage& msg, pci::PciEcamView cfg) {
    auto msi_pvm_hw_mask = [](void* ctx, std::size_t idx, bool masked) {
        auto* d = static_cast<PciDeviceEntry*>(ctx);
        if (!d || !d->config_virt || !d->msi.present || !d->msi.per_vector_mask || idx != 0) return;
        std::uint16_t mask_off = static_cast<std::uint16_t>(d->msi.cap_offset + (d->msi.is_64bit ? 16U : 12U));
        pci::PciEcamView{d->config_virt}.write32(mask_off, masked ? 1U : 0U);
    };
    handler.setHwMaskOwner_locked(&dev, msi_idx, dev.msi.per_vector_mask ? msi_pvm_hw_mask : nullptr);
    std::uint32_t init_pvm = handler.isMasked_locked() ? 1U : 0U;
    cfg.write32(static_cast<std::uint16_t>(dev.msi.cap_offset + 4), static_cast<std::uint32_t>(msg.addr));
    if (dev.msi.is_64bit) {
        cfg.write32(static_cast<std::uint16_t>(dev.msi.cap_offset + 8), static_cast<std::uint32_t>(msg.addr >> 32));
        cfg.write16(static_cast<std::uint16_t>(dev.msi.cap_offset + 12), static_cast<std::uint16_t>(msg.data));
        if (dev.msi.per_vector_mask) {
            cfg.write32(static_cast<std::uint16_t>(dev.msi.cap_offset + 16), init_pvm);
        }
    } else {
        cfg.write16(static_cast<std::uint16_t>(dev.msi.cap_offset + 8), static_cast<std::uint16_t>(msg.data));
        if (dev.msi.per_vector_mask) {
            cfg.write32(static_cast<std::uint16_t>(dev.msi.cap_offset + 12), init_pvm);
        }
    }
    std::uint16_t mc = cfg.read16(static_cast<std::uint16_t>(dev.msi.cap_offset + 2));
    // Clear Multiple Message Enable (bits [6:4]) and set MSI Enable (bit 0)
    cfg.write16(static_cast<std::uint16_t>(dev.msi.cap_offset + 2),
                static_cast<std::uint16_t>((mc & ~(0x7U << 4)) | 1U));
}

} // namespace

void PciDeviceEntry::disable_msix_capability_locked() {
    if (!msix.present || !config_virt) return;
    pci::PciEcamView cfg{config_virt};
    std::uint16_t mc = cfg.read16(static_cast<std::uint16_t>(msix.cap_offset + 2));
    cfg.write16(static_cast<std::uint16_t>(msix.cap_offset + 2),
                static_cast<std::uint16_t>(mc & ~(1U << 15)));
}

void PciDeviceEntry::disable_msix_capability() {
    SpinlockGuard g(state_lock_);
    disable_msix_capability_locked();
}

void PciDeviceEntry::disable_msi_capability_locked() {
    if (!msi.present || !config_virt) return;
    pci::PciEcamView cfg{config_virt};
    std::uint16_t mc = cfg.read16(static_cast<std::uint16_t>(msi.cap_offset + 2));
    cfg.write16(static_cast<std::uint16_t>(msi.cap_offset + 2),
                static_cast<std::uint16_t>(mc & ~1U));
}

void PciDeviceEntry::disable_msi_capability() {
    SpinlockGuard g(state_lock_);
    disable_msi_capability_locked();
}

int PciDeviceEntry::configure_msi(std::size_t msi_idx, CapSlot* irq_slot) {
    if (msi_idx >= MAX_DEVICE_IRQS || !config_virt || is_bridge) {
        return SYS_ERR_INVALID;
    }

    if (!irq_slot) {
        DetachedCapSlot old_irq{};
        {
            SpinlockGuard g(state_lock_);
            if (flr_in_progress) return SYS_ERR_BUSY;
            if (!irq_cslots[msi_idx].is_null()) {
                SpinlockGuard g_cdt(
                    cdt_lock_for_slot(irq_cslots[msi_idx].slot()),
                    "pci_unbind_irq_cdt");
                irq_cslots[msi_idx].detach_into(old_irq);
            }
        }
        old_irq.reset();
        return 0;
    }

    DetachedCapSlot old_irq{};
    iommu::UniqueIrte old_irte{};
    IRQHandler* prev_handler = nullptr;
    IRQHandler* new_handler = nullptr;
    int err = 0;
    {
        SpinlockGuard g_src(irq_slot->slot_lock(), "pci_cfg_msi_slot");
        if (irq_slot->is_null()) {
            SpinlockGuard g(state_lock_);
            if (flr_in_progress) return SYS_ERR_BUSY;
            if (!irq_cslots[msi_idx].is_null()) {
                SpinlockGuard g_cdt(
                    cdt_lock_for_slot(irq_cslots[msi_idx].slot()),
                    "pci_unbind_irq_cdt");
                irq_cslots[msi_idx].detach_into(old_irq);
            }
        } else {
            SpinlockGuard g_dev(state_lock_);
            if (flr_in_progress) return SYS_ERR_BUSY;

            auto irq_opt = CapSlotRefOf<IRQHandlerData>::try_from(irq_slot);
            if (!irq_opt) {
                return SYS_ERR_INVALID_TYPE;
            }
            auto irq_cap = *irq_opt;
            if (!irq_cap.has_right(ObjectRights::IRQHandler::BIND_HW_IRQ)) {
                return SYS_ERR_PERM;
            }
            if (!irq_cap->handler) {
                return SYS_ERR_INVALID;
            }
            std::uint8_t vec = static_cast<std::uint8_t>(irq_cap->vector);
            if (!oz::irq::isValidUserVector(vec)) {
                return SYS_ERR_INVALID;
            }
            IRQHandler& handler = *irq_cap->handler;
            new_handler = &handler;
            CpuLocal* target_cpu = get_cpu_local_by_id(handler.owner_cpu_id);
            if (!target_cpu) {
                return SYS_ERR_INVALID;
            }

            bool use_msix = is_msix_table_valid() && (msi_idx < msix.num_vectors);
            bool use_msi = !use_msix && msi.present && (msi_idx == 0);
            if (!use_msix && !use_msi) {
                return SYS_ERR_NOT_SUPPORTED;
            }

            // Reject irq_slot if it is the existing irq_cslot or a CDT descendant of it.
            if (!irq_cslots[msi_idx].is_null() && irq_slot->is_descendant_of(irq_cslots[msi_idx].slot())) {
                return SYS_ERR_INVALID;
            }

            SpinlockGuard g_irq(handler.state_lock());
            if (handler.hasHwMaskOwner_locked() && !handler.isHwMaskOwnedBy_locked(this, msi_idx)) {
                return SYS_ERR_BUSY;
            }

            // Allocate new IRTE BEFORE releasing old irq_cslot so allocation failure preserves prior binding.
            MsiMessage msg{};
            if (int alloc_err = allocate_msi_message(*this, vec, target_cpu->lapic_id, msg); alloc_err != 0) {
                return alloc_err;
            }

            if (!irq_cslots[msi_idx].is_null()) {
                if (const auto* old_cap = irq_cslots[msi_idx].get()) {
                    prev_handler = old_cap->handler;
                }
                old_irte = std::move(irte_handles[msi_idx]);
                SpinlockGuard g_old(
                    cdt_lock_for_slot(irq_cslots[msi_idx].slot()),
                    "pci_unbind_old_irq_cdt");
                irq_cslots[msi_idx].detach_into(old_irq);
            }
            {
                SpinlockGuard g_new(cpu_irq_cdt_root_ptr()->cdt_lock(), "pci_bind_irq_cdt");
                irq_cslots[msi_idx] = IRQHandlerData::create_bound_device_irq(irq_cap, this);
                if (irq_cslots[msi_idx].is_null()) {
                    err = SYS_ERR_INVALID;
                }
            }
            if (err == 0) {
                irte_handles[msi_idx] = std::move(msg.irte);
                irq_active[msi_idx] = true;

                // Suppress legacy INTx when MSI/MSI-X is active
                pci::PciEcamView cfg{config_virt};
                std::uint16_t cmd = cfg.read16(0x04);
                cfg.write16(0x04, static_cast<std::uint16_t>(cmd | (1U << 10)));

                if (use_msix) {
                    program_msix_entry(*this, msi_idx, handler, msg, cfg, cmd);
                } else {
                    program_classic_msi(*this, msi_idx, handler, msg, cfg);
                }
            }
        }
    }

    if (prev_handler && prev_handler != new_handler) {
        SpinlockGuard g_prev(prev_handler->state_lock());
        prev_handler->clearHwMaskOwner_locked(this, msi_idx);
    }
    old_irq.reset();
    old_irte.reset();
    return err;
}

void PciDeviceEntry::on_irq_cslot_released(PciDeviceEntry* dev, IRQHandler* old_irq) {
    if (!dev) return;
    iommu::UniqueIrte old_irtes[MAX_DEVICE_IRQS]{};
    {
        SpinlockGuard g_dev(dev->state_lock_);
        for (std::size_t i = 0; i < MAX_DEVICE_IRQS; ++i) {
            if (dev->irq_active[i] && dev->irq_cslots[i].is_null()) {
                dev->irq_active[i] = false;
                if (old_irq) {
                    SpinlockGuard g_irq(old_irq->state_lock());
                    old_irq->clearHwMaskOwner_locked(dev, i);
                }

                pci::PciEcamView cfg{dev->config_virt};
                if (dev->is_msix_table_valid() && i < dev->msix.num_vectors && cfg) {
                    std::uint16_t cmd = cfg.read16(0x04);
                    if (cmd & 0x0002U) {
                        auto* tbl = phys_to_virt<volatile PCI::MSIX::TableEntry>(
                            PhysAddr::from_raw(dev->bars[dev->msix.table_bar].phys_base).add(dev->msix.table_offset));
                        tbl[i].Vector_Control = 1; // Mask vector
                    } else {
                        dev->disable_msix_capability_locked();
                    }
                } else if (dev->msi.present && i == 0 && cfg) {
                    dev->disable_msi_capability_locked();
                }

                old_irtes[i] = std::move(dev->irte_handles[i]);
            }
        }

        if (dev->msix.present && dev->config_virt) {
            bool any_active = false;
            for (std::size_t i = 0; i < MAX_DEVICE_IRQS; ++i) {
                if (dev->irq_active[i]) { any_active = true; break; }
            }
            if (!any_active) {
                dev->disable_msix_capability_locked();
            }
        }
    }
    for (std::size_t i = 0; i < MAX_DEVICE_IRQS; ++i) {
        old_irtes[i].reset();
    }
}

} // namespace oz
