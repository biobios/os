#pragma once

#include <cstdint>
#include <cstddef>
#include <new>
#include "core/cap/Cdt.hpp"
#include "core/cap/RefPtr.hpp"
#include "hardware/IOMMU.hpp"
#include "memory/Address.hpp"

namespace oz {

class CapSlot;

struct IoPageTableEntry {
private:
    std::uint64_t value{0};

    constexpr void set(std::uintptr_t phys_addr, std::uint64_t flags) {
        value = (phys_addr & PHYS_MASK) | (flags & (READ | WRITE));
    }
    constexpr void set(PhysFrame frame, std::uint64_t flags) noexcept {
        set(frame.raw(), flags);
    }
    constexpr void clear() { value = 0; }

    friend struct IoPageTable;

public:
    static constexpr std::uint64_t READ      = 1ULL << 0;
    static constexpr std::uint64_t WRITE     = 1ULL << 1;
    static constexpr std::uint64_t PHYS_MASK = 0x000F'FFFF'FFFF'F000ULL;

    constexpr bool isPresent() const { return (value & (READ | WRITE)) != 0; }
    constexpr bool isPresent() const volatile { return (value & (READ | WRITE)) != 0; }

    constexpr std::uintptr_t getAddress() const { return value & PHYS_MASK; }
    constexpr PhysFrame getFrame() const noexcept {
        PhysFrame out{};
        (void)PhysFrame::try_from_raw(value & PHYS_MASK, out);
        return out;
    }
};
static_assert(sizeof(IoPageTableEntry) == 8, "IoPageTableEntry must be 8 bytes");

struct alignas(4096) IoPageTable {
public:
    static constexpr std::size_t ENTRY_COUNT = 512;

private:
    IoPageTableEntry entries[ENTRY_COUNT];

public:
    constexpr const IoPageTableEntry& operator[](std::size_t index) const { return entries[index]; }

    // VT-d protocol-complete mutators (implemented in IOPageTableObject.cpp)
    void map_entry(std::size_t idx, PhysFrame frame, std::uint64_t flags);
    void unmap_entry(std::size_t idx);
    void clear_all();
};
static_assert(sizeof(IoPageTable) == 4096, "IoPageTable must be 4096 bytes");
static_assert(alignof(IoPageTable) == 4096, "IoPageTable must be 4096-byte aligned");

class IOPageTableObject : public ObjectHeader {
public:
    using IoShadow    = CdtLeaf<RefPtr<IOPageTableObject>>;
    using TableShadow = IoShadow;
    using FrameShadow = CdtLeaf<FrameOwnerRef>;

    static constexpr std::size_t HW_PAGES = 1;

    union ShadowStorage {
        ShadowSlotArray<TableShadow> table_slots;
        ShadowSlotArray<FrameShadow> frame_slots;

        constexpr ShadowStorage() noexcept {}
        ~ShadowStorage() {}
    };

private:
    PhysFrame                     hw_phys_{};
    std::uint32_t                 bound_group_count_{0};
    iommu::UniqueDomainId         domain_id_{};
    std::uint8_t                  level_{1};
    [[maybe_unused]] std::uint8_t pad_{0};
    ShadowStorage                 shadow_{};

public:
    explicit IOPageTableObject(PhysFrame hw_phys, std::uint8_t level = 1);
    ~IOPageTableObject();

    std::uint8_t level() const { return level_; }
    std::uint16_t domain_id() const { return domain_id_.get(); }
    std::uint32_t bound_group_count() const { return bound_group_count_; }

    IoPageTable* hw_table() const {
        return std::launder(phys_to_virt<IoPageTable>(hw_phys_));
    }
    PhysFrame phys_addr() const noexcept {
        return hw_phys_;
    }
    TableShadow* shadow_slots() noexcept {
        return shadow_.table_slots.slots;
    }
    const TableShadow* shadow_slots() const noexcept {
        return shadow_.table_slots.slots;
    }
    TableShadow* table_shadow_slots() noexcept {
        return shadow_.table_slots.slots;
    }
    const TableShadow* table_shadow_slots() const noexcept {
        return shadow_.table_slots.slots;
    }
    FrameShadow* frame_shadow_slots() noexcept {
        return shadow_.frame_slots.slots;
    }
    const FrameShadow* frame_shadow_slots() const noexcept {
        return shadow_.frame_slots.slots;
    }

    static IOPageTableObject* from_table_shadow(TableShadow* node, std::size_t idx) noexcept;
    static IOPageTableObject* from_frame_shadow(FrameShadow* node, std::size_t idx) noexcept;

    bool validate_index(std::uint64_t idx, std::size_t& out_index) const {
        if (idx >= 512) {
            return false;
        }
        out_index = static_cast<std::size_t>(idx);
        return true;
    }

    [[nodiscard]] int map_child_table(std::size_t idx, CapSlot* child_slot);
    [[nodiscard]] int map_frame(std::size_t idx, CapSlot* frame_slot, std::uint64_t page_offset, std::uint64_t io_map_flags);
    [[nodiscard]] int unmap_entry(std::size_t idx);

    [[nodiscard]] bool acquire_domain_id_for_bind();
    void release_domain_id_for_unbind();
};

static_assert(sizeof(IOPageTableObject) == sizeof(ObjectHeader) + 16 + sizeof(IOPageTableObject::ShadowStorage),
              "IOPageTableObject size mismatch");
static_assert(alignof(IOPageTableObject) >= 8, "IOPageTableObject must be at least 8-byte aligned");
static_assert(!__is_polymorphic(IOPageTableObject), "IOPageTableObject must be non-polymorphic");
static_assert(__is_standard_layout(IOPageTableObject::TableShadow),
              "IOPageTableObject::TableShadow must be standard-layout");
static_assert(__is_standard_layout(IOPageTableObject::FrameShadow),
              "IOPageTableObject::FrameShadow must be standard-layout");
static_assert(sizeof(IOPageTableObject::ShadowStorage) == 512 * 32,
              "ShadowStorage must occupy exactly 16 KiB");

void io_pt_shadow_release(CdtLink* link);
void io_pt_frame_shadow_release(CdtLink* link);

} // namespace oz
