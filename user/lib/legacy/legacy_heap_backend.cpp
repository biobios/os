#include "legacy/legacy_heap_backend.hpp"
#include "startup_info.hpp"
#include "syscall.hpp"
#include <oz/rt/heap.hpp>
#include <oz/rt/sync.hpp>
#include <cstddef>
#include <cstdint>

namespace {

constexpr std::size_t PAGE_SIZE = 4096;
constexpr std::uint64_t DEFAULT_HEAP_VIRT_BASE = 0x008000000000ULL;

// Serializes both virtual bump allocation and legacy sys_vspace_map_with_pagetables,
// which accesses an unprotected global g_pt_cache in lib/legacy/sys_mem.cpp.
constinit oz::rt::Spinlock g_backend_lock{};

bool g_use_premapped = false;
std::uint64_t g_premapped_base = 0;
std::size_t g_premapped_size = 0;
std::size_t g_premapped_offset = 0;
std::uint64_t g_ram_heap_virt = DEFAULT_HEAP_VIRT_BASE;

} // namespace

namespace oz {

void init_legacy_heap_backend(const ProcessStartupInfo* info) noexcept {
    rt::ScopedLock<rt::Spinlock> guard(g_backend_lock);
    if (info && info->has_premapped_heap()) {
        g_use_premapped = true;
        g_premapped_base = info->heap_base;
        g_premapped_size = info->heap_size;
        g_premapped_offset = 0;
        return;
    }

    g_use_premapped = false;
    g_premapped_base = 0;
    g_premapped_size = 0;
    g_premapped_offset = 0;
    g_ram_heap_virt = DEFAULT_HEAP_VIRT_BASE;
}

} // namespace oz

namespace oz::rt {

Result<void*> heap_acquire_pages(std::size_t pages) noexcept {
    if (pages == 0 || pages > (~std::size_t{0}) / PAGE_SIZE) {
        return OzError::OutOfMemory;
    }
    const std::size_t bytes = pages * PAGE_SIZE;

    ScopedLock<Spinlock> guard(g_backend_lock);
    if (g_use_premapped) {
        if (g_premapped_base == 0 || bytes > g_premapped_size - g_premapped_offset) {
            return OzError::OutOfMemory;
        }
        void* ptr = reinterpret_cast<void*>(g_premapped_base + g_premapped_offset);
        g_premapped_offset += bytes;
        return ptr;
    }

    const std::uint32_t frame_slot = sys_frame_alloc(CAP_RAM, pages);
    if (frame_slot == INVALID_CAP_ID) {
        return OzError::OutOfMemory;
    }

    const std::uint64_t allocated_base = g_ram_heap_virt;
    const int map_res = sys_vspace_map_with_pagetables(
        CAP_SELF_VSPACE,
        CAP_RAM,
        frame_slot,
        allocated_base,
        0x01,
        bytes);
    if (map_res != 0) {
        sys_cap_delete(frame_slot);
        return OzError::OutOfMemory;
    }

    g_ram_heap_virt += bytes;
    return reinterpret_cast<void*>(allocated_base);
}

void heap_release_pages(void* /*ptr*/, std::size_t /*pages*/) noexcept {
    // Backing pages are retained until process termination in the legacy backend.
}

} // namespace oz::rt
