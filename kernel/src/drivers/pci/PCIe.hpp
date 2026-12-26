#pragma once

#include "hardware/ACPI.hpp"

#pragma GCC diagnostic push
#pragma GCC diagnostic error "-Wpadded"


namespace PCIe {

struct MemorymappedConfigurationSpaceDescription {
    std::uint32_t BaseAddressLo;
    std::uint32_t BaseAddressHi;
    std::uint16_t PCISegmentGroupNumber;
    std::uint8_t StartPCIBusNumber;
    std::uint8_t EndPCIBusNumber;
    std::uint8_t Reserved[4];

    std::uint64_t getBaseAddress() const {
        return static_cast<std::uint64_t>(BaseAddressLo) | (static_cast<std::uint64_t>(BaseAddressHi) << 32);
    }

    std::uintptr_t getEcamPhys(std::uint8_t bus, std::uint8_t dev, std::uint8_t func) const {
        return (static_cast<std::uintptr_t>(getBaseAddress()) & ~0xFFFULL) +
               (static_cast<std::uintptr_t>(bus) << 20) +
               (static_cast<std::uintptr_t>(dev) << 15) +
               (static_cast<std::uintptr_t>(func) << 12);
    }
};

struct MemorymappedConfigurationSpaceDescriptionTable {
    ACPI::SystemDescriptionTableHeader SDTH;
    std::uint8_t Reserved[8];
    
    static constexpr std::uint8_t SIGNATURE[4] = {'M', 'C', 'F', 'G'};

    MemorymappedConfigurationSpaceDescription* getDescription(std::size_t index) {
        return &reinterpret_cast<MemorymappedConfigurationSpaceDescription*>(this + 1)[index];
    }
    const MemorymappedConfigurationSpaceDescription* getDescription(std::size_t index) const {
        return &reinterpret_cast<const MemorymappedConfigurationSpaceDescription*>(this + 1)[index];
    }
    std::size_t size() const {
        if (SDTH.Length < sizeof(MemorymappedConfigurationSpaceDescriptionTable)) {
            return 0;
        }
        std::size_t length =
            SDTH.Length - sizeof(MemorymappedConfigurationSpaceDescriptionTable);
        return length / sizeof(MemorymappedConfigurationSpaceDescription);
    }
};
}  // namespace PCIe
#pragma GCC diagnostic pop
