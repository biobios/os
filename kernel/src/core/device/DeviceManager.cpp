#include "core/device/DeviceManager.hpp"
#include "drivers/pci/PCI.hpp"
#include "drivers/pci/PCIe.hpp"
#include "drivers/pci/PciEcamView.hpp"
#include "hardware/ACPI.hpp"
#include "hardware/ACPIUtils.hpp"
#include "hardware/IOMMU.hpp"
#include "memory/Address.hpp"
#include "utils/utils.hpp"

namespace oz {

namespace {

void on_iommu_fault_callback(std::uint16_t segment, std::uint16_t source_id,
                             std::uint64_t fault_addr, std::uint8_t reason, bool is_read) {
    if (IommuGroupEntry* grp = DeviceManager::instance().find_group_by_bdf(segment, source_id)) {
        grp->record_and_notify_fault(source_id, fault_addr, reason, is_read);
    }
}

} // namespace

DeviceManager& DeviceManager::instance() {
    static DeviceManager inst;
    return inst;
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
    auto* xsdt = phys_to_virt<ACPI::ExtendedSystemDescriptionTable>(PhysAddr::from_raw(rsdp->XsdtAddress));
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
                auto f0_cfg = pci::PciEcamView::from_phys(
                    PhysAddr::from_raw(desc->getEcamPhys(static_cast<std::uint8_t>(bus), dev, 0)));
                std::uint16_t f0_vid = f0_cfg.read16(0x00);
                if (f0_vid == 0xFFFFU || f0_vid == 0x0000U) continue;

                std::uint8_t f0_ht = f0_cfg.read8(0x0E);
                bool multi = (f0_ht & 0x80U) != 0;
                std::uint8_t max_func = multi ? 8 : 1;

                for (std::uint8_t func = 0; func < max_func; ++func) {
                    pci::PciEcamView cfg{f0_cfg.base + (static_cast<std::uintptr_t>(func) << 12)};
                    std::uint16_t vid = cfg.read16(0x00);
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
                    e.device_id = cfg.read16(0x02);
                    e.prog_if = cfg.read8(0x09);
                    e.sub_class = cfg.read8(0x0A);
                    e.base_class = cfg.read8(0x0B);
                    e.header_type = cfg.read8(0x0E) & 0x7FU;
                    e.is_bridge = (e.header_type != 0);
                    e.is_multifunction = multi;
                    e.config_virt = cfg.base;

                    // Standard capabilities: PCIe (0x10), MSI (0x05), MSI-X (0x11)
                    std::uint8_t cap_off = 0;
                    if (cfg.find_std_cap(0x10, cap_off)) {
                        e.is_pcie = true;
                        e.pcie_cap_offset = cap_off;
                        std::uint16_t pcie_caps = cfg.read16(static_cast<std::uint16_t>(cap_off + 2));
                        e.device_port_type = static_cast<std::uint8_t>((pcie_caps >> 4) & 0xFU);
                        std::uint32_t dev_caps = cfg.read32(static_cast<std::uint16_t>(cap_off + 4));
                        e.has_flr = (dev_caps & (1U << 28)) != 0;
                    }

                    if (cfg.find_std_cap(PCI::CapabilityID_MSI, cap_off)) {
                        e.msi.present = true;
                        e.msi.cap_offset = cap_off;
                        std::uint16_t mc = cfg.read16(static_cast<std::uint16_t>(cap_off + 2));
                        e.msi.is_64bit = (mc & (1U << 7)) != 0;
                        e.msi.per_vector_mask = (mc & (1U << 8)) != 0;
                        // Disable MSI initially until configured by driver/kernel
                        cfg.write16(static_cast<std::uint16_t>(cap_off + 2), static_cast<std::uint16_t>(mc & ~1U));
                    }

                    if (cfg.find_std_cap(PCI::CapabilityID_MSIX, cap_off)) {
                        e.msix.present = true;
                        e.msix.cap_offset = cap_off;
                        std::uint16_t mc = cfg.read16(static_cast<std::uint16_t>(cap_off + 2));
                        e.msix.num_vectors = static_cast<std::uint16_t>((mc & 0x07FFU) + 1U);
                        std::uint32_t tbl = cfg.read32(static_cast<std::uint16_t>(cap_off + 4));
                        std::uint32_t pba = cfg.read32(static_cast<std::uint16_t>(cap_off + 8));
                        e.msix.table_bar = static_cast<std::uint8_t>(tbl & 0x7U);
                        e.msix.table_offset = tbl & ~0x7U;
                        e.msix.pba_bar = static_cast<std::uint8_t>(pba & 0x7U);
                        e.msix.pba_offset = pba & ~0x7U;
                        // Disable MSI-X initially
                        cfg.write16(static_cast<std::uint16_t>(cap_off + 2), static_cast<std::uint16_t>(mc & ~(1U << 15)));
                    }

                    // PCIe Extended Capabilities: enable ACS (0x000D) and disable ATS (0x000F)
                    configure_pcie_acs_and_ats(e, false);

                    if (e.is_bridge) {
                        e.secondary_bus = cfg.read8(0x19);
                        e.subordinate_bus = cfg.read8(0x1A);
                        // Ensure bridge Memory Space + Bus Master forwarding is active
                        std::uint16_t bcmd = cfg.read16(0x04);
                        cfg.write16(0x04, static_cast<std::uint16_t>(bcmd | 0x0006U));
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
