#pragma once

#include <cstddef>
#include <cstdint>
#include "drivers/pci/PciEcamView.hpp"

namespace oz::pci {

struct PciFunctionVisit {
    std::uint16_t segment{0};
    std::uint16_t vendor_id{0};
    std::uint8_t  bus{0};
    std::uint8_t  dev{0};
    std::uint8_t  func{0};
    bool          is_multifunction{false};
    PciEcamView   cfg{};
};

template <typename McfgTable, typename Fn>
void for_each_mcfg_function(const McfgTable* mcfg, Fn&& fn) {
    if (!mcfg) return;
    const std::size_t mcfg_cnt = mcfg->size();
    for (std::size_t i = 0; i < mcfg_cnt; ++i) {
        const auto* desc = mcfg->getDescription(i);
        const std::uint64_t base_addr = desc->getBaseAddress();
        if (base_addr == 0 || (base_addr & 0xFFFULL) != 0) continue;
        const std::uint16_t seg = desc->PCISegmentGroupNumber;
        for (std::uint32_t bus = desc->StartPCIBusNumber; bus <= desc->EndPCIBusNumber; ++bus) {
            for (std::uint8_t dev = 0; dev < 32; ++dev) {
                const auto f0_cfg = PciEcamView::from_phys(
                    PhysAddr::from_raw(desc->getEcamPhys(static_cast<std::uint8_t>(bus), dev, 0)));
                const std::uint16_t f0_vid = f0_cfg.read16(0x00);
                if (f0_vid == 0xFFFFU || f0_vid == 0x0000U) continue;
                const bool multi = (f0_cfg.read8(0x0E) & 0x80U) != 0;
                const std::uint8_t max_func = multi ? 8 : 1;
                for (std::uint8_t func = 0; func < max_func; ++func) {
                    const auto cfg = PciEcamView::from_phys(
                        PhysAddr::from_raw(desc->getEcamPhys(static_cast<std::uint8_t>(bus), dev, func)));
                    const std::uint16_t vid = (func == 0) ? f0_vid : cfg.read16(0x00);
                    if (vid == 0xFFFFU || vid == 0x0000U) continue;
                    fn(PciFunctionVisit{
                        seg, vid, static_cast<std::uint8_t>(bus), dev, func, multi, cfg});
                }
            }
        }
    }
}

}  // namespace oz::pci
