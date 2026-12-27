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

inline bool isValidRsdpV1(const ACPI::RootSystemDescriptionPointer* rsdp) {
    if (!rsdp) return false;
    static constexpr std::uint8_t kSig[8] = {'R', 'S', 'D', ' ', 'P', 'T', 'R', ' '};
    for (std::size_t i = 0; i < 8; ++i) {
        if (rsdp->Signature[i] != kSig[i]) return false;
    }
    if (!verifyChecksum(rsdp, 20)) return false;
    if (rsdp->RsdtAddress == 0) return false;
    return true;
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

class ExtendedSystemDescriptionTableWrapper {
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
            auto* entry = oz::phys_to_virt<ACPI::SystemDescriptionTableHeader>(oz::PhysAddr::from_raw(entry_phys));
            if (entry->sameSignature(T::SIGNATURE) &&
                isValidSdtHeader(entry) &&
                entry->Length >= sizeof(T)) {
                return reinterpret_cast<T*>(entry);
            }
        }
        return nullptr;
    }
};
class RootSystemDescriptionTableWrapper {
    const ACPI::RootSystemDescriptionTable* table;
   public:
    explicit RootSystemDescriptionTableWrapper(const ACPI::RootSystemDescriptionTable* table) : table(table) {}
    template <typename T>
    T* getTable() {
        if (!table || !isValidSdtHeader(&table->SDTH)) {
            return nullptr;
        }
        std::size_t size = table->size();
        for (std::size_t i = 0; i < size; i++) {
            std::uint32_t entry_phys = table->getEntry(i);
            if (entry_phys == 0) continue;
            auto* entry = oz::phys_to_virt<ACPI::SystemDescriptionTableHeader>(oz::PhysAddr::from_raw(entry_phys));
            if (entry->sameSignature(T::SIGNATURE) &&
                isValidSdtHeader(entry) &&
                entry->Length >= sizeof(T)) {
                return reinterpret_cast<T*>(entry);
            }
        }
        return nullptr;
    }
};

template <typename T>
inline T* findTable(const void* rsdp_virt) {
    if (!rsdp_virt) return nullptr;
    const auto* rsdp = reinterpret_cast<const ACPI::RootSystemDescriptionPointer*>(rsdp_virt);
    if (isValidRsdpV2(rsdp)) {
        auto* xsdt = oz::phys_to_virt<ACPI::ExtendedSystemDescriptionTable>(oz::PhysAddr::from_raw(rsdp->XsdtAddress));
        ExtendedSystemDescriptionTableWrapper wrap(xsdt);
        if (T* tbl = wrap.getTable<T>()) {
            return tbl;
        }
    }
    if (isValidRsdpV1(rsdp)) {
        auto* rsdt = oz::phys_to_virt<ACPI::RootSystemDescriptionTable>(oz::PhysAddr::from_raw(rsdp->RsdtAddress));
        RootSystemDescriptionTableWrapper wrap(rsdt);
        return wrap.getTable<T>();
    }
    return nullptr;
}
}  // namespace ACPIUtils