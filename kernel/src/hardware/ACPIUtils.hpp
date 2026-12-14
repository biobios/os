#pragma once

#include "hardware/ACPI.hpp"
#include "memory/Address.hpp"

namespace ACPIUtils {

inline bool verifyChecksum(const void* data, std::size_t length) {
    if (!data || length == 0) return false;
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    std::uint8_t sum = 0;
    for (std::size_t i = 0; i < length; ++i) {
        sum = static_cast<std::uint8_t>(sum + bytes[i]);
    }
    return sum == 0;
}

inline bool isValidRsdpV2(const ACPI::RootSystemDescriptionPointer* rsdp) {
    if (!rsdp) return false;
    static constexpr std::uint8_t kSig[8] = {'R', 'S', 'D', ' ', 'P', 'T', 'R', ' '};
    for (std::size_t i = 0; i < 8; ++i) {
        if (rsdp->Signature[i] != kSig[i]) return false;
    }
    if (!verifyChecksum(rsdp, 20)) return false;
    if (rsdp->Revision < 2) return false;
    if (rsdp->Length < 36 || rsdp->Length > 1024) return false;
    if (!verifyChecksum(rsdp, rsdp->Length)) return false;
    if (rsdp->XsdtAddress == 0) return false;
    return true;
}

inline bool isValidSdtHeader(const ACPI::SystemDescriptionTableHeader* hdr) {
    if (!hdr) return false;
    if (hdr->Length < sizeof(ACPI::SystemDescriptionTableHeader) || hdr->Length > 1024U * 1024U) return false;
    return verifyChecksum(hdr, hdr->Length);
}

class ExtendedSystemDescriptionTableWrapper : public oz::PhysicalAddressProvider {
    ACPI::ExtendedSystemDescriptionTable* table;
   public:
    ExtendedSystemDescriptionTableWrapper(ACPI::ExtendedSystemDescriptionTable* table) : table(table) {}
    template <typename T>
    T* getTable() {
        if (!table || !isValidSdtHeader(&table->SDTH)) {
            return nullptr;
        }
        std::size_t size = table->size();
        for (std::size_t i = 0; i < size; i++) {
            std::uint64_t entry_phys = table->getEntry(i);
            if (entry_phys == 0) continue;
            auto entryPhysPtr = createPhysicalAddress<ACPI::SystemDescriptionTableHeader>(entry_phys);
            ACPI::SystemDescriptionTableHeader* entry = oz::phys_to_virt(entryPhysPtr);
            if (entry->sameSignature(T::SIGNATURE) &&
                isValidSdtHeader(entry) &&
                entry->Length >= sizeof(T)) {
                return reinterpret_cast<T*>(entry);
            }
        }
        return nullptr;
    }
};
}  // namespace ACPIUtils