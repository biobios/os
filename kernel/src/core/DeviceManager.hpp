#pragma once

#include <cstdint>
#include <cstddef>
// ozlib's <bits/exception_helper.hpp> leaves msg unused under -fno-exceptions
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include <optional>
#pragma GCC diagnostic pop
#include "core/Capability.hpp"
#include "core/IOPageTableObject.hpp"

namespace oz {

inline constexpr std::size_t MAX_PCI_DEVICES  = 128;
inline constexpr std::size_t MAX_IOMMU_GROUPS = 64;
inline constexpr std::size_t MAX_GROUP_BDFS   = 32;
inline constexpr std::size_t MAX_DEVICE_IRQS  = 4;

struct PciBarInfo {
    std::uint64_t phys_base{0};
    std::uint64_t size{0};
    bool          valid{false};
    bool          is_io{false};
    bool          is_64bit{false};
    bool          is_upper_64{false};
};

struct MsixInfo {
    bool          present{false};
    std::uint8_t  cap_offset{0};
    std::uint8_t  table_bar{0};
    std::uint8_t  pba_bar{0};
    std::uint32_t table_offset{0};
    std::uint32_t pba_offset{0};
    std::uint16_t num_vectors{0};
};

struct MsiInfo {
    bool         present{false};
    std::uint8_t cap_offset{0};
    bool         is_64bit{false};
    bool         per_vector_mask{false};
};

struct BdfKey {
    std::uint16_t segment{0};
    std::uint8_t  bus{0};
    std::uint8_t  dev{0};
    std::uint8_t  func{0};

    std::uint16_t source_id() const {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(bus) << 8) |
                                          (static_cast<std::uint16_t>(dev) << 3) |
                                          static_cast<std::uint16_t>(func));
    }
};

struct IommuGroupEntry;

struct PciDeviceEntry {
    std::uint16_t segment{0};
    std::uint8_t  bus{0};
    std::uint8_t  dev{0};
    std::uint8_t  func{0};

    std::uint16_t vendor_id{0};
    std::uint16_t device_id{0};
    std::uint8_t  base_class{0};
    std::uint8_t  sub_class{0};
    std::uint8_t  prog_if{0};
    std::uint8_t  header_type{0};

    bool          is_bridge{false};
    bool          is_multifunction{false};
    bool          is_pcie{false};
    std::uint8_t  device_port_type{0};
    bool          has_flr{false};
    std::uint8_t  pcie_cap_offset{0};
    bool          acs_isolated{false};
    std::uint8_t  secondary_bus{0};
    std::uint8_t  subordinate_bus{0};

    std::uintptr_t config_virt{0};
    PciBarInfo     bars[6]{};
    std::uint32_t  raw_bars[6]{};
    MsixInfo       msix{};
    MsiInfo        msi{};

    Capability     irq_cslots[MAX_DEVICE_IRQS]{};
    std::optional<std::uint16_t> irte_indices[MAX_DEVICE_IRQS]{};
    bool           irq_active[MAX_DEVICE_IRQS]{};

    IommuGroupEntry* group{nullptr};
    std::uint32_t    ref_count{0};
    bool             has_alias_sid{false};
    std::uint16_t    alias_sid{0};
    std::uint64_t    flr_start_tsc{0};
    bool             flr_in_progress{false};

    std::uint32_t segment_bdf() const {
        return (static_cast<std::uint32_t>(segment) << 16) |
               (static_cast<std::uint32_t>(bus) << 8) |
               (static_cast<std::uint32_t>(dev) << 3) |
               static_cast<std::uint32_t>(func);
    }
    std::uint16_t source_id() const {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(bus) << 8) |
                                          (static_cast<std::uint16_t>(dev) << 3) |
                                          static_cast<std::uint16_t>(func));
    }
    std::uint16_t effective_source_id() const {
        return has_alias_sid ? alias_sid : source_id();
    }

    bool is_msix_table_valid() const;

    void add_ref();
    void release_ref();

    void set_bus_master(bool enable);
    void restore_cached_bars();
    int  reset_flr(std::uint64_t phase);
    int  derive_bar_frame(std::size_t bar_idx, Capability* device_slot, Capability* dst_slot);
    int  read_config(std::uint16_t offset, std::uint8_t width, std::uint32_t& out_val) const;
    int  write_config(std::uint16_t offset, std::uint8_t width, std::uint32_t val);
    [[nodiscard]] int configure_msi(std::size_t msi_idx, Capability* irq_slot);

    static void on_irq_cslot_released(PciDeviceEntry* dev, IRQHandler* old_irq);
};

struct IommuGroupEntry {
    Capability      ioas_cslot{};                   // BindingSlotKind::IommuGroupIoas
    Capability      fault_notif_cslot{};            // BindingSlotKind::IommuGroupFaultNotif

    PciDeviceEntry* devices[MAX_GROUP_BDFS]{};      // Endpoints only (exposed to userspace)
    std::size_t     device_count{0};

    PciDeviceEntry* context_bdfs[MAX_GROUP_BDFS]{}; // Discovered functions (endpoints + bridges)
    std::size_t     context_bdf_count{0};

    std::size_t     alias_bdf_count{0};
    std::uint64_t   last_fault_addr{0};
    std::uint64_t   last_fault_info{0};

    std::uint32_t   group_id{0};
    std::uint32_t   ref_count{0};
    std::uint16_t   segment{0};
    BdfKey          alias_bdfs[MAX_GROUP_BDFS]{};   // PCIe-to-PCI bridge alias BDFs (seg, sec_bus, 0, 0)

    void add_alias_bdf(std::uint16_t seg, std::uint8_t bus, std::uint8_t dev, std::uint8_t func);

    void add_ref();
    void release_ref();

    [[nodiscard]] int bind_ioas(Capability* iopt_slot);
    int unbind_ioas();
    [[nodiscard]] int set_fault_notification(Capability* notif_slot, std::uint64_t badge);
    void record_and_notify_fault(std::uint16_t source_id, std::uint64_t fault_addr, std::uint8_t reason, bool is_read);

    static void on_ioas_cslot_released(IommuGroupEntry* grp, IOPageTableObject* old_iopt);
};

class DeviceManager {
public:
    static DeviceManager& instance();

    void init(void* rsdp_virt);

    std::size_t group_count() const { return group_count_; }
    IommuGroupEntry* get_group(std::uint32_t group_id);
    IommuGroupEntry* find_group_by_bdf(std::uint16_t segment, std::uint16_t source_id);
    PciDeviceEntry*  find_device_by_segment_bdf(std::uint32_t segment_bdf);

private:
    DeviceManager() = default;

    IommuGroupEntry groups_[MAX_IOMMU_GROUPS]{};
    PciDeviceEntry  devices_[MAX_PCI_DEVICES]{};
    std::size_t     device_count_{0};
    std::size_t     group_count_{0};
    bool            initialized_{false};
};

// Union-Find builder for PCIe/PCI IOMMU group construction (shared with kernel unit tests)
void build_iommu_groups_uf(PciDeviceEntry* devs, std::size_t count, std::size_t* uf);

} // namespace oz
