#include "core/device/IommuGroup.hpp"
#include "core/device/PciDevice.hpp"
#include "core/cap/CapOperations.hpp"
#include "core/mem/IOPageTableObject.hpp"
#include "core/ipc/Notification.hpp"
#include "hardware/IOMMU.hpp"
#include "utils/ScopeExit.hpp"
#include "utils/utils.hpp"
#include <oz/ErrorCodes.hpp>
#include <memory>

namespace oz {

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
    if (ref_count == 0xFFFFFFFFu) {
        kernel_panic("IommuGroupEntry: ref_count overflow");
    }
    ++ref_count;
}

void IommuGroupEntry::release() {
    if (ref_count == 0) {
        kernel_panic("IommuGroupEntry: ref_count underflow");
    }
    --ref_count;
    if (ref_count == 0) {
        ioas_cslot.reset();
        fault_notif_cslot.reset();
    }
}

int IommuGroupEntry::bind_ioas(CapSlot* iopt_slot) {
    auto iopt_opt = CapSlotRefOf<IOPageTableData>::try_from(iopt_slot);
    if (!iopt_opt) {
        return SYS_ERR_INVALID_TYPE;
    }
    auto iopt_cap = *iopt_opt;
    if (!ioas_cslot.is_null()) {
        // Intel VT-d §6.5.2.3: never overwrite a Present Context Entry directly
        return SYS_ERR_BUSY;
    }
    if (!iopt_cap.has_right(ObjectRights::IOPageTable::BIND_GROUP)) {
        return SYS_ERR_PERM;
    }
    if (!iopt_cap->table) return SYS_ERR_INVALID;
    IOPageTableObject* iopt = iopt_cap->table.get();
    if (iopt->level() != iommu::pt_levels()) {
        return SYS_ERR_INVALID;
    }

    if (!iopt->acquire_domain_id_for_bind()) {
        return SYS_ERR_NO_MEMORY;
    }
    auto did_rollback = make_scope_rollback([iopt] {
        iopt->release_domain_id_for_unbind();
    });

    std::size_t ctx_done = 0;
    std::size_t alias_done = 0;
    auto ctx_rollback = make_scope_rollback([this, &ctx_done, &alias_done] {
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
    });

    for (std::size_t i = 0; i < context_bdf_count; ++i) {
        PciDeviceEntry* bdf_ent = context_bdfs[i];
        if (bdf_ent) {
            if (!iommu::set_context_entry(bdf_ent->segment, bdf_ent->bus, bdf_ent->dev, bdf_ent->func,
                                          iopt->phys_addr().raw(), iopt->domain_id())) {
                return SYS_ERR_INVALID;
            }
        }
        ctx_done = i + 1;
    }
    for (std::size_t i = 0; i < alias_bdf_count; ++i) {
        const BdfKey& ak = alias_bdfs[i];
        if (!iommu::set_context_entry(ak.segment, ak.bus, ak.dev, ak.func,
                                      iopt->phys_addr().raw(), iopt->domain_id())) {
            return SYS_ERR_INVALID;
        }
        alias_done = i + 1;
    }

    ioas_cslot = IOPageTableData::create_bound_ioas(iopt_cap, this);
    ctx_rollback.dismiss();
    did_rollback.dismiss();
    return 0;
}

int IommuGroupEntry::unbind_ioas() {
    if (ioas_cslot.is_null()) {
        return SYS_ERR_INVALID_STATE;
    }
    ioas_cslot.reset();
    return 0;
}

int IommuGroupEntry::set_fault_notification(CapSlot* notif_slot, NotifMask mask) {
    auto notif_val = validate_notification_binding(notif_slot, mask.lo, mask.hi);
    if (notif_val.error != 0) {
        return notif_val.error;
    }
    mask = notif_val.effective_mask;

    std::optional<CapSlot> notif_pin;
    if (notif_slot) {
        notif_pin = notif_slot->derive_unchecked();
    }
    fault_notif_cslot.reset();
    bool ok = true;
    if (notif_slot != nullptr) {
        ok = false;
        if (notif_pin) {
            if (auto notif_ref = CapSlotRefOf<SendNotificationData>::try_from(*notif_pin)) {
                fault_notif_cslot = SendNotificationData::create_bound_notif(*notif_ref, mask);
                ok = true;
            }
        }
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
    if (const auto* cap = fault_notif_cslot.get()) {
        const NotifMask m{cap->mask[0], cap->mask[1]};
        if (cap->notification && m.non_zero()) {
            cap->notification->signal(m.lo, m.hi);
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

} // namespace oz
