#pragma once

#include <cstddef>
#include <cstdint>
#include "core/device/IommuGroup.hpp"
#include "core/device/PciDevice.hpp"

namespace oz {

inline constexpr std::size_t MAX_PCI_DEVICES  = 128;
inline constexpr std::size_t MAX_IOMMU_GROUPS = 64;

class DeviceManager {
public:
    static DeviceManager& instance();

    void init(void* rsdp_virt);

    std::size_t group_count() const { return group_count_; }
    IommuGroupEntry* get_group(std::uint32_t group_id);
    IommuGroupEntry* find_group_by_bdf(std::uint16_t segment, std::uint16_t source_id);
    PciDeviceEntry*  find_device_by_segment_bdf(std::uint32_t segment_bdf);

    CdtRoot* device_cdt_root_ptr() noexcept { return &device_cdt_root_; }
    ByteSpinlockRef<LockClass::CdtRoot> device_cdt_lock() noexcept {
        return device_cdt_root_.cdt_lock();
    }

private:
    DeviceManager() = default;

    // SMP classification:
    // - Post-boot read-only: array topology (groups_/devices_ slots, device_count_, group_count_, initialized_).
    // - Runtime-mutable: per-entry mutable state inside IommuGroupEntry/PciDeviceEntry
    //   (protected by Rank 2 object locks in Issue 0140).
    IommuGroupEntry groups_[MAX_IOMMU_GROUPS]{};
    PciDeviceEntry  devices_[MAX_PCI_DEVICES]{};
    std::size_t     device_count_{0};
    std::size_t     group_count_{0};
    CdtRoot         device_cdt_root_{};
    bool            initialized_{false};
};

// Union-Find builder for PCIe/PCI IOMMU group construction (shared with kernel unit tests)
void build_iommu_groups_uf(PciDeviceEntry* devs, std::size_t count, std::size_t* uf);

} // namespace oz
