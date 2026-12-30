#include "boot_env_internal.hpp"
#include <oz/boot_env/boot_env.hpp>
#include <oz/kproto/ram.hpp>
#include <oz/kproto/vspace.hpp>
#include <oz/rt/heap.hpp>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace {

constexpr std::size_t PAGE_SIZE = 4096;
std::uint64_t g_heap_virt = oz::boot_env::HEAP_VIRT_BASE;

} // namespace

namespace oz::rt {

Result<void*> heap_acquire_pages(std::size_t pages) noexcept {
    if (pages == 0 || pages > (~std::size_t{0}) / PAGE_SIZE) {
        return OzError::OutOfMemory;
    }

    const sys::CPtr vspace = boot_env::self_vspace();
    const sys::CPtr ram = boot_env::ram_cap();
    if (vspace.is_null() || ram.is_null()) {
        return OzError::OutOfMemory;
    }

    ScopedLock<Spinlock> guard(boot_env::detail::g_vspace_lock);

    auto frame_res = RootCSpace::alloc();
    if (!frame_res.is_ok()) {
        return OzError::OutOfMemory;
    }
    OwnedCPtr frame = std::move(frame_res.value());

    if (!kproto::ram::retype(ram, CapType::Frame, static_cast<std::uint64_t>(pages), frame.cptr()).is_ok()) {
        return OzError::OutOfMemory;
    }

    const std::uint64_t base_va = g_heap_virt;
    for (std::size_t p = 0; p < pages; ++p) {
        const std::uint64_t cur_va = base_va + (static_cast<std::uint64_t>(p) * PAGE_SIZE);
        auto l1_res = boot_env::detail::ensure_l1_pt_locked(vspace, ram, cur_va);
        if (!l1_res.is_ok()) {
            for (std::size_t r = 0; r < p; ++r) {
                const std::uint64_t rb_va = base_va + (static_cast<std::uint64_t>(r) * PAGE_SIZE);
                auto rb_l1 = boot_env::detail::ensure_l1_pt_locked(vspace, ram, rb_va);
                if (rb_l1.is_ok()) {
                    const std::uint64_t rb_idx = (rb_va >> 12) & 0x1FFULL;
                    (void)kproto::vspace::unmap(rb_l1.value(), rb_idx);
                }
            }
            return OzError::OutOfMemory;
        }
        const std::uint64_t pt_idx = (cur_va >> 12) & 0x1FFULL;
        if (!kproto::vspace::map_frame(
                l1_res.value(), pt_idx, frame.cptr(), MapFrameFlags::WRITABLE, static_cast<std::uint64_t>(p))
                 .is_ok()) {
            for (std::size_t r = 0; r < p; ++r) {
                const std::uint64_t rb_va = base_va + (static_cast<std::uint64_t>(r) * PAGE_SIZE);
                auto rb_l1 = boot_env::detail::ensure_l1_pt_locked(vspace, ram, rb_va);
                if (rb_l1.is_ok()) {
                    const std::uint64_t rb_idx = (rb_va >> 12) & 0x1FFULL;
                    (void)kproto::vspace::unmap(rb_l1.value(), rb_idx);
                }
            }
            return OzError::OutOfMemory;
        }
    }

    g_heap_virt += static_cast<std::uint64_t>(pages) * PAGE_SIZE;
    // frame OwnedCPtr leaves scope here: kernel CDT reparents PtFrameShadow to CAP_RAM,
    // keeping mappings live while immediately reclaiming the RootCSpace slot.
    return reinterpret_cast<void*>(base_va);
}

void heap_release_pages(void* /*ptr*/, std::size_t /*pages*/) noexcept {
    // Backing pages are retained for the lifetime of the root task.
}

} // namespace oz::rt
