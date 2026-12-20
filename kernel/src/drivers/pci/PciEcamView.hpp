#pragma once

#include <cstddef>
#include <cstdint>
#include "drivers/pci/PCIe.hpp"
#include "memory/Address.hpp"

namespace oz::pci {

struct PciEcamView {
    std::uintptr_t base{0};

    explicit constexpr operator bool() const { return base != 0; }

    std::uint8_t read8(std::uint16_t off) const {
        return *reinterpret_cast<const volatile std::uint8_t*>(base + off);
    }
    std::uint16_t read16(std::uint16_t off) const {
        return *reinterpret_cast<const volatile std::uint16_t*>(base + off);
    }
    std::uint32_t read32(std::uint16_t off) const {
        return *reinterpret_cast<const volatile std::uint32_t*>(base + off);
    }

    void write8(std::uint16_t off, std::uint8_t val) const {
        *reinterpret_cast<volatile std::uint8_t*>(base + off) = val;
    }
    void write16(std::uint16_t off, std::uint16_t val) const {
        *reinterpret_cast<volatile std::uint16_t*>(base + off) = val;
    }
    void write32(std::uint16_t off, std::uint32_t val) const {
        *reinterpret_cast<volatile std::uint32_t*>(base + off) = val;
    }

    bool find_std_cap(std::uint8_t target_id, std::uint8_t& out_off) const {
        if (!base) return false;
        std::uint16_t status = read16(0x06);
        if ((status & (1U << 4)) == 0) return false;
        std::uint8_t ptr = read8(0x34) & 0xFCU;
        for (int iter = 0; iter < 64 && ptr >= 0x40; ++iter) {
            std::uint8_t cap_id = read8(ptr);
            if (cap_id == target_id) {
                out_off = ptr;
                return true;
            }
            std::uint8_t next = read8(static_cast<std::uint16_t>(ptr + 1)) & 0xFCU;
            if (next == ptr) break;
            ptr = next;
        }
        return false;
    }

    bool find_ext_cap(std::uint16_t target_id, std::uint16_t& out_off) const {
        if (!base) return false;
        std::uint16_t ptr = 0x100;
        for (int iter = 0; iter < 64 && ptr >= 0x100 && ptr <= 0xFFC; ++iter) {
            std::uint32_t hdr = read32(ptr);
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

    static PciEcamView from_phys(PhysAddr phys) {
        return PciEcamView{reinterpret_cast<std::uintptr_t>(phys_to_virt(phys))};
    }

    static PciEcamView from_mcfg(
        ::PCIe::MemorymappedConfigurationSpaceDescriptionTable* mcfg,
        std::uint16_t segment, std::uint8_t bus, std::uint8_t dev, std::uint8_t func) {
        if (!mcfg) return {};
        std::size_t cnt = mcfg->size();
        for (std::size_t i = 0; i < cnt; ++i) {
            auto* desc = mcfg->getDescription(i);
            std::uint64_t base_addr = desc->getBaseAddress();
            if (base_addr == 0 || (base_addr & 0xFFFULL) != 0) continue;
            if (desc->PCISegmentGroupNumber == segment &&
                bus >= desc->StartPCIBusNumber && bus <= desc->EndPCIBusNumber) {
                return from_phys(PhysAddr::from_raw(desc->getEcamPhys(bus, dev, func)));
            }
        }
        return {};
    }
};

}  // namespace oz::pci
