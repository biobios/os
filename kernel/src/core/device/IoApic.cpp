#include "core/device/IoApic.hpp"
#include "core/device/IRQDispatch.hpp"
#include "core/device/IRQHandler.hpp"
#include "core/sched/CpuLocal.hpp"
#include "memory/Address.hpp"
#include "utils/utils.hpp"
#include <oz/ErrorCodes.hpp>
#include <oz/SyscallNumbers.hpp>

namespace oz {

namespace {

constexpr std::uint8_t IOAPIC_REG_VER    = 0x01;
constexpr std::uint8_t IOAPIC_REG_REDTBL = 0x10;
constexpr std::uint64_t LEGACY_IRQ_VALID_FLAGS =
    LegacyIrqFlags::LEVEL | LegacyIrqFlags::ACTIVE_LOW | LegacyIrqFlags::USE_MADT_DEFAULT;

void ioapic_hw_mask(void* ctx, std::size_t /*gsi*/, bool masked) {
    auto* entry = static_cast<IoApicGsiEntry*>(ctx);
    if (!entry || !entry->unit || !entry->unit->mmio_virt) {
        return;
    }
    entry->unit->set_rte_mask(entry->pin, masked);
}

} // namespace

std::uint32_t IoApicUnit::read_reg_locked(std::uint8_t reg) const noexcept {
    mmio_virt[0] = static_cast<std::uint32_t>(reg);
    return mmio_virt[4];
}

void IoApicUnit::write_reg_locked(std::uint8_t reg, std::uint32_t val) const noexcept {
    mmio_virt[0] = static_cast<std::uint32_t>(reg);
    mmio_virt[4] = val;
}

std::uint64_t IoApicUnit::read_rte(std::uint8_t pin) const noexcept {
    if (!mmio_virt || pin >= pin_count) {
        return make_ioapic_masked_rte();
    }
    SpinlockGuard g(mmio_lock_);
    const auto lo_reg = static_cast<std::uint8_t>(IOAPIC_REG_REDTBL + pin * 2);
    const std::uint32_t lo = read_reg_locked(lo_reg);
    const std::uint32_t hi = read_reg_locked(static_cast<std::uint8_t>(lo_reg + 1));
    return static_cast<std::uint64_t>(lo) | (static_cast<std::uint64_t>(hi) << 32);
}

void IoApicUnit::write_rte(std::uint8_t pin, std::uint64_t rte) const noexcept {
    if (!mmio_virt || pin >= pin_count) {
        return;
    }
    SpinlockGuard g(mmio_lock_);
    const auto lo_reg = static_cast<std::uint8_t>(IOAPIC_REG_REDTBL + pin * 2);
    // Write masked low dword first, then high dword, then final low dword.
    write_reg_locked(lo_reg, static_cast<std::uint32_t>(rte) | (1U << 16));
    write_reg_locked(static_cast<std::uint8_t>(lo_reg + 1), static_cast<std::uint32_t>(rte >> 32));
    write_reg_locked(lo_reg, static_cast<std::uint32_t>(rte));
}

void IoApicUnit::set_rte_mask(std::uint8_t pin, bool masked) const noexcept {
    if (!mmio_virt || pin >= pin_count) {
        return;
    }
    SpinlockGuard g(mmio_lock_);
    const auto lo_reg = static_cast<std::uint8_t>(IOAPIC_REG_REDTBL + pin * 2);
    std::uint32_t lo = read_reg_locked(lo_reg);
    if (masked) {
        lo |= (1U << 16);
    } else {
        lo &= ~(1U << 16);
    }
    write_reg_locked(lo_reg, lo);
}

IoApicManager& IoApicManager::instance() {
    static IoApicManager inst;
    return inst;
}

void IoApicManager::init(const void* rsdp_virt) {
    if (initialized_) {
        return;
    }
    initialized_ = true;
    ioapic_count_ = 0;
    iso_count_ = 0;
    max_gsi_exclusive_ = 0;

    for (std::uint32_t g = 0; g < MAX_LEGACY_GSIS; ++g) {
        entries_[g].unit = nullptr;
        entries_[g].gsi = g;
        entries_[g].pin = 0;
        entries_[g].active = false;
        entries_[g].trigger_level = false;
        entries_[g].active_low = false;
    }

    const x86_64::IoApicTopology topo = x86_64::parseMadtIoApic(rsdp_virt);
    iso_count_ = topo.iso_count;
    for (std::size_t i = 0; i < iso_count_; ++i) {
        isos_[i] = topo.isos[i];
    }

    std::size_t vtd_scoped_count = 0;
    for (std::size_t i = 0; i < topo.ioapic_count; ++i) {
        const auto& info = topo.ioapics[i];
        PhysAddr mmio_pa{};
        if (!PhysAddr::try_from_raw(info.mmio_phys, mmio_pa) || mmio_pa.is_null()) {
            continue;
        }
        IoApicUnit& u = units_[ioapic_count_++];
        u.mmio_phys = info.mmio_phys;
        u.mmio_virt = phys_to_virt<volatile std::uint32_t>(mmio_pa);
        u.ioapic_id = info.ioapic_id;
        u.gsi_base = info.gsi_base;

        std::uint32_t ver = 0;
        {
            SpinlockGuard g(u.mmio_lock_);
            ver = u.read_reg_locked(IOAPIC_REG_VER);
        }
        const std::uint32_t max_redir = (ver >> 16) & 0xFFU;
        u.pin_count = max_redir + 1U;

        const iommu::IoApicSourceId sid = iommu::find_ioapic_source_id(u.ioapic_id);
        u.has_vtd_scope = sid.valid;
        u.vtd_segment = sid.segment;
        u.vtd_source_id = sid.source_id;
        if (u.has_vtd_scope) {
            ++vtd_scoped_count;
        }

        // Mask all pins at boot (fail-closed)
        for (std::uint32_t p = 0; p < u.pin_count; ++p) {
            u.write_rte(static_cast<std::uint8_t>(p), make_ioapic_masked_rte());
            const std::uint32_t gsi = u.gsi_base + p;
            if (gsi < MAX_LEGACY_GSIS) {
                entries_[gsi].unit = &u;
                entries_[gsi].gsi = gsi;
                entries_[gsi].pin = static_cast<std::uint8_t>(p);
                if (gsi + 1U > max_gsi_exclusive_) {
                    max_gsi_exclusive_ = gsi + 1U;
                }
            }
        }
    }

    dprint("[IOAPIC] Initialized ");
    dprint_dec(ioapic_count_);
    dprint(" controller(s), vtd_scoped=");
    dprint_dec(vtd_scoped_count);
    dprint(", max_gsi_exclusive=");
    dprint_dec(max_gsi_exclusive_);
    dprint(", isos=");
    dprint_dec(iso_count_);
    dprint("\n\r");
}

bool IoApicManager::resolve_default_from_isos(
    const x86_64::MadtIsoInfo* isos, std::size_t iso_count,
    std::uint32_t gsi, bool& out_level, bool& out_active_low) noexcept {
    if (isos != nullptr) {
        for (std::size_t i = 0; i < iso_count; ++i) {
            if (isos[i].gsi != gsi) {
                continue;
            }
            const std::uint16_t pol = isos[i].flags & 0x3U;
            const std::uint16_t trig = (isos[i].flags >> 2) & 0x3U;
            out_active_low = (pol == 0x3U);
            out_level = (trig == 0x3U);
            return true;
        }
    }
    if (gsi < 16U) {
        out_level = false;     // Edge
        out_active_low = false; // Active-High
    } else {
        out_level = true;      // Level
        out_active_low = true; // Active-Low
    }
    return false;
}

bool IoApicManager::resolve_default_trigger_polarity(
    std::uint32_t gsi, bool& out_level, bool& out_active_low) const noexcept {
    return resolve_default_from_isos(isos_, iso_count_, gsi, out_level, out_active_low);
}

int IoApicManager::configure_legacy_irq(
    std::uint32_t gsi, std::uint64_t flags, CapSlot* irq_slot) {
    if (gsi >= MAX_LEGACY_GSIS) {
        return SYS_ERR_INVALID;
    }
    if ((flags & ~LEGACY_IRQ_VALID_FLAGS) != 0) {
        return SYS_ERR_INVALID;
    }
    IoApicGsiEntry& entry = entries_[gsi];
    if (!entry.unit) {
        return SYS_ERR_INVALID;
    }

    if (!irq_slot) {
        DetachedCapSlot old_irq{};
        {
            SpinlockGuard g(entry.state_lock_);
            if (!entry.irq_cslot.is_null()) {
                SpinlockGuard g_cdt(
                    cdt_lock_for_slot(entry.irq_cslot.slot()),
                    "ioapic_unbind_irq_cdt");
                entry.irq_cslot.detach_into(old_irq);
            }
        }
        old_irq.reset();
        return 0;
    }

    bool trigger_level = (flags & LegacyIrqFlags::LEVEL) != 0;
    bool active_low = (flags & LegacyIrqFlags::ACTIVE_LOW) != 0;
    if ((flags & LegacyIrqFlags::USE_MADT_DEFAULT) != 0) {
        (void)resolve_default_trigger_polarity(gsi, trigger_level, active_low);
    }

    DetachedCapSlot old_irq{};
    iommu::UniqueIrte old_irte{};
    IRQHandler* prev_handler = nullptr;
    IRQHandler* new_handler = nullptr;
    int err = 0;

    {
        SpinlockGuard g_src(irq_slot->slot_lock(), "ioapic_cfg_irq_slot");
        if (irq_slot->is_null()) {
            SpinlockGuard g(entry.state_lock_);
            if (!entry.irq_cslot.is_null()) {
                SpinlockGuard g_cdt(
                    cdt_lock_for_slot(entry.irq_cslot.slot()),
                    "ioapic_unbind_irq_cdt");
                entry.irq_cslot.detach_into(old_irq);
            }
        } else {
            SpinlockGuard g_entry(entry.state_lock_);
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
            const auto vec = static_cast<std::uint8_t>(irq_cap->vector);
            if (!oz::irq::isValidUserVector(vec)) {
                return SYS_ERR_INVALID;
            }
            // Fail-closed: legacy IOAPIC interrupts require VT-d Interrupt Remapping and DMAR Type 3 Scope.
            if (!iommu::is_enabled() || !entry.unit->has_vtd_scope) {
                return SYS_ERR_NOT_SUPPORTED;
            }
            if (!entry.irq_cslot.is_null() && irq_slot->is_descendant_of(entry.irq_cslot.slot())) {
                return SYS_ERR_INVALID;
            }

            IRQHandler& handler = *irq_cap->handler;
            new_handler = &handler;
            CpuLocal* target_cpu = get_cpu_local_by_id(handler.owner_cpu_id);
            if (!target_cpu) {
                return SYS_ERR_INVALID;
            }

            SpinlockGuard g_irq(handler.state_lock());
            if (handler.hasHwMaskOwner_locked() && !handler.isHwMaskOwnedBy_locked(&entry, gsi)) {
                return SYS_ERR_BUSY;
            }

            iommu::UniqueIrte new_irte = iommu::UniqueIrte::allocate(
                entry.unit->vtd_segment,
                entry.unit->vtd_source_id,
                vec,
                target_cpu->lapic_id,
                trigger_level);
            if (!new_irte) {
                return SYS_ERR_NO_SLOTS;
            }
            iommu::mark_iec_flush_pending();
            iommu::flush_iotlb_if_pending();

            if (!entry.irq_cslot.is_null()) {
                if (const auto* old_cap = entry.irq_cslot.get()) {
                    prev_handler = old_cap->handler;
                }
                old_irte = std::move(entry.irte_handle);
                SpinlockGuard g_old(
                    cdt_lock_for_slot(entry.irq_cslot.slot()),
                    "ioapic_unbind_old_irq_cdt");
                entry.irq_cslot.detach_into(old_irq);
            }

            const std::uint64_t rte = make_ioapic_remappable_rte(
                vec,
                static_cast<std::uint16_t>(new_irte.index()),
                trigger_level,
                active_low,
                /*masked=*/true);
            entry.unit->write_rte(entry.pin, rte);

            {
                SpinlockGuard g_new(cpu_irq_cdt_root_ptr()->cdt_lock(), "ioapic_bind_irq_cdt");
                entry.irq_cslot = IRQHandlerData::create_bound_legacy_irq(irq_cap, gsi, &entry);
                if (entry.irq_cslot.is_null()) {
                    err = SYS_ERR_INVALID;
                }
            }

            if (err == 0) {
                entry.irte_handle = std::move(new_irte);
                entry.active = true;
                entry.trigger_level = trigger_level;
                entry.active_low = active_low;
                handler.is_masked = true;
                handler.setHwMaskOwner_locked(&entry, gsi, &ioapic_hw_mask);
            } else {
                entry.unit->write_rte(entry.pin, make_ioapic_masked_rte());
                old_irte = std::move(new_irte);
            }
        }
    }

    if (prev_handler && prev_handler != new_handler) {
        SpinlockGuard g_prev(prev_handler->state_lock());
        prev_handler->clearHwMaskOwner_locked(&entry, gsi);
    }
    old_irq.reset();
    old_irte.reset();
    return err;
}

void IoApicGsiEntry::on_irq_cslot_released(IoApicGsiEntry* entry, IRQHandler* old_irq) {
    if (!entry) {
        return;
    }
    iommu::UniqueIrte old_irte{};
    {
        SpinlockGuard g_entry(entry->state_lock_);
        if (entry->active && entry->irq_cslot.is_null()) {
            entry->active = false;
            if (old_irq) {
                SpinlockGuard g_irq(old_irq->state_lock());
                old_irq->clearHwMaskOwner_locked(entry, entry->gsi);
                if (entry->unit) {
                    entry->unit->write_rte(entry->pin, make_ioapic_masked_rte());
                }
            } else if (entry->unit) {
                entry->unit->write_rte(entry->pin, make_ioapic_masked_rte());
            }
            old_irte = std::move(entry->irte_handle);
        }
    }
    // Deferred IEC flush via UniqueIrte::~UniqueIrte()
    old_irte.reset();
}

} // namespace oz
