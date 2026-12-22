#pragma once

#include <cstdint>
#include <cstddef>
#include <new>
#include "core/cap/Cdt.hpp"
#include "core/cap/RefPtr.hpp"
#include "hardware/IOMMU.hpp"
#include "memory/Address.hpp"

namespace oz {

class CapSlotPtr;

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
    using IoShadow = CdtLeaf<RefPtr<IOPageTableObject>>;
    using Body     = ShadowedTableBody<IoPageTable, IoShadow>;
    static constexpr std::size_t    BODY_PAGES    = Body::BODY_PAGES;
    static constexpr std::uintptr_t BODY_SIZE     = Body::BODY_SIZE;
    static constexpr std::uintptr_t SHADOW_OFFSET = Body::SHADOW_OFFSET;

private:
    PhysFrame             hw_phys_{};
    std::uint32_t         bound_group_count_{0};
    iommu::UniqueDomainId domain_id_{};
    std::uint8_t          level_{1};
    [[maybe_unused]] std::uint8_t pad_{0};

public:
    explicit IOPageTableObject(PhysFrame hw_phys, std::uint8_t level = 1);
    ~IOPageTableObject();

    std::uint8_t level() const { return level_; }
    std::uint16_t domain_id() const { return domain_id_.get(); }
    std::uint32_t bound_group_count() const { return bound_group_count_; }

    Body* body() const {
        return std::launder(phys_to_virt<Body>(hw_phys_));
    }
    IoPageTable* hw_table() const {
        return &body()->hw;
    }
    PhysFrame phys_addr() const noexcept {
        return hw_phys_;
    }
    IoShadow* shadow_slots() const {
        return body()->shadow.slots;
    }

    bool validate_index(std::uint64_t idx, std::size_t& out_index) const {
        if (idx >= 512) {
            return false;
        }
        out_index = static_cast<std::size_t>(idx);
        return true;
    }

    [[nodiscard]] int map_child_table(std::size_t idx, CapSlotPtr child_slot);
    [[nodiscard]] int map_frame(std::size_t idx, CapSlotPtr frame_slot, std::uint64_t page_offset, std::uint64_t io_map_flags);
    [[nodiscard]] int unmap_entry(std::size_t idx);

    [[nodiscard]] bool acquire_domain_id_for_bind();
    void release_domain_id_for_unbind();
};

static_assert(sizeof(IOPageTableObject) == 32, "IOPageTableObject header must be 32 bytes");
static_assert(alignof(IOPageTableObject) >= 8, "IOPageTableObject must be at least 8-byte aligned");
static_assert(!__is_polymorphic(IOPageTableObject), "IOPageTableObject must be non-polymorphic");
static_assert(__is_standard_layout(IOPageTableObject::Body),
              "IOPageTableObject::Body must be standard-layout");
static_assert(sizeof(IOPageTableObject::Body) == IOPageTableObject::BODY_SIZE,
              "IOPageTableObject::Body size mismatch");
static_assert(__builtin_offsetof(IOPageTableObject::Body, hw) == 0,
              "IOPageTableObject::Body::hw must be at offset 0");
static_assert(__builtin_offsetof(IOPageTableObject::Body, shadow) == IOPageTableObject::SHADOW_OFFSET,
              "IOPageTableObject::Body::shadow must be at SHADOW_OFFSET");
static_assert(IOPageTableObject::SHADOW_OFFSET + 512 * sizeof(IOPageTableObject::IoShadow) == IOPageTableObject::BODY_SIZE,
              "IO shadow slots must occupy +0x1000..+0x4FFF");

void io_pt_shadow_release(CdtLink* link);

} // namespace oz
