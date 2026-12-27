#pragma once
#include <cstddef>
#include <cstdint>
#include "utils/Unaligned.hpp"

#pragma GCC diagnostic push
#pragma GCC diagnostic error "-Wpadded"


namespace ACPI {

struct SystemDescriptionTableHeader {
    std::uint8_t Signature[4];
    std::uint32_t Length;
    std::uint8_t Revision;
    std::uint8_t Checksum;
    std::uint8_t OEMID[6];
    std::uint8_t OEMTableID[8];
    std::uint32_t OEMRevision;
    std::uint32_t CreatorID;
    std::uint32_t CreatorRevision;
    void getSignature(char* out) {
        for (std::size_t i = 0; i < sizeof(Signature); i++) {
            out[i] = static_cast<char>(this->Signature[i]);
        }
    }

    bool sameSignature(const std::uint8_t* sig){
        for(std::size_t i = 0; i < 4; i++){
            if(Signature[i] != sig[i]){
                return false;
            }
        }
        return true;
    }
};

struct RootSystemDescriptionTable {
    SystemDescriptionTableHeader SDTH;

    std::uint32_t getEntry(std::size_t index) const {
        return reinterpret_cast<const std::uint32_t*>(this + 1)[index];
    }
    std::size_t size() const {
        if (SDTH.Length < sizeof(SystemDescriptionTableHeader)) {
            return 0;
        }
        std::size_t length = SDTH.Length - sizeof(SystemDescriptionTableHeader);
        return length / sizeof(std::uint32_t);
    }
};

struct ExtendedSystemDescriptionTable {
    SystemDescriptionTableHeader SDTH;
    
    std::uint64_t getEntry(std::size_t index) const {
        const std::uint32_t* entries = reinterpret_cast<const std::uint32_t*>(this + 1) + (2 * index);
        return static_cast<std::uint64_t>(entries[0]) | (static_cast<std::uint64_t>(entries[1]) << 32);
    }
    std::size_t size() const {
        if (SDTH.Length < sizeof(SystemDescriptionTableHeader)) {
            return 0;
        }
        std::size_t length = SDTH.Length - sizeof(SystemDescriptionTableHeader);
        return length / (sizeof(std::uint64_t));
    }
};

struct RootSystemDescriptionPointer {
    std::uint8_t Signature[8];
    std::uint8_t Checksum;
    std::uint8_t OEMID[6];
    std::uint8_t Revision;
    std::uint32_t RsdtAddress;
    std::uint32_t Length;
    std::uint64_t XsdtAddress;
    std::uint8_t ExtendedChecksum;
    std::uint8_t Reserved[3];
    [[deprecated("Dummy field for alignment warning, do not use")]]
    std::uint8_t dummy[4];
};

struct DmarRemappingHeader {
    std::uint16_t Type;
    std::uint16_t Length;
};

struct DmarDrhd {
    DmarRemappingHeader Header;
    std::uint8_t Flags;
    std::uint8_t Reserved;
    std::uint16_t SegmentNumber;
    std::uint64_t RegisterBaseAddress;
};

struct DmarRmrr {
    DmarRemappingHeader Header;
    std::uint16_t Reserved;
    std::uint16_t SegmentNumber;
    std::uint64_t BaseAddress;
    std::uint64_t LimitAddress;
};

struct DmarDeviceScope {
    std::uint8_t Type;
    std::uint8_t Length;
    std::uint16_t Reserved;
    std::uint8_t EnumerationID;
    std::uint8_t StartBusNumber;
};

struct DmarTable {
    SystemDescriptionTableHeader SDTH;
    std::uint8_t HostAddressWidth;
    std::uint8_t Flags;
    std::uint8_t Reserved[10];

    static constexpr std::uint8_t SIGNATURE[4] = {'D', 'M', 'A', 'R'};
};

struct MadtTable {
    SystemDescriptionTableHeader SDTH;
    std::uint32_t LocalApicAddress;
    std::uint32_t Flags;

    static constexpr std::uint8_t SIGNATURE[4] = {'A', 'P', 'I', 'C'};
};
static_assert(sizeof(MadtTable) == 44, "MadtTable must be 44 bytes with no padding");

struct MadtEntryHeader {
    std::uint8_t Type;
    std::uint8_t Length;
};
static_assert(sizeof(MadtEntryHeader) == 2, "MadtEntryHeader must be 2 bytes");

struct MadtLocalApic {
    MadtEntryHeader Header;
    std::uint8_t AcpiProcessorUid;
    std::uint8_t ApicId;
    std::uint32_t Flags; // bit 0: Enabled, bit 1: Online Capable
};
static_assert(sizeof(MadtLocalApic) == 8, "MadtLocalApic must be 8 bytes with no padding");

struct MadtLapicAddrOverride {
    MadtEntryHeader Header;
    std::uint16_t Reserved;
    std::uint32_t LocalApicAddressLo;
    std::uint32_t LocalApicAddressHi;
};
static_assert(sizeof(MadtLapicAddrOverride) == 12, "MadtLapicAddrOverride must be 12 bytes with no padding");

struct MadtIoApic {
    MadtEntryHeader Header;
    std::uint8_t IoApicId;
    std::uint8_t Reserved;
    std::uint32_t IoApicAddress;
    std::uint32_t GlobalSystemInterruptBase;
};
static_assert(sizeof(MadtIoApic) == 12, "MadtIoApic must be 12 bytes with no padding");

struct MadtInterruptSourceOverride {
    MadtEntryHeader Header;
    std::uint8_t BusSource;
    std::uint8_t IrqSource;
    std::uint16_t GsiLo;
    std::uint16_t GsiHi;
    std::uint16_t Flags; // [1:0]=polarity (0=bus,1=high,3=low), [3:2]=trigger (0=bus,1=edge,3=level)

    std::uint32_t global_system_interrupt() const noexcept {
        return static_cast<std::uint32_t>(GsiLo) |
               (static_cast<std::uint32_t>(GsiHi) << 16);
    }
};
static_assert(sizeof(MadtInterruptSourceOverride) == 10, "MadtInterruptSourceOverride must be 10 bytes with no padding");
}  // namespace ACPI
#pragma GCC diagnostic pop
