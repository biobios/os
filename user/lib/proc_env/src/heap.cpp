#include "proc_env_internal.hpp"
#include <oz/proc_env/proc_env.hpp>
#include <oz/kproto/ram.hpp>
#include <oz/kproto/vspace.hpp>
#include <oz/rt/heap.hpp>
#include <oz/rt/sync.hpp>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace {

constexpr std::size_t PAGE_SIZE = 4096;
constexpr std::uint64_t DEFAULT_DYN_HEAP_VADDR = 0x010000000000ULL; // PML4[2]
constexpr std::uint64_t PML4_STRIDE = 0x008000000000ULL;            // 512 GiB per PML4 entry
constexpr std::size_t PT_CACHE_SIZE = 64;

struct PtEntry {
    std::uint64_t va_prefix{0};
    oz::sys::CPtr pt_cptr{oz::sys::CPTR_NULL};
    std::uint8_t level{0};
    bool valid{false};
    std::uint8_t pad[6]{};
};

constinit oz::rt::Spinlock g_heap_backend_lock{};

bool g_has_premapped = false;
std::uint64_t g_premapped_base = 0;
std::size_t g_premapped_size = 0;
std::size_t g_premapped_offset = 0;
std::uint64_t g_dyn_heap_virt = DEFAULT_DYN_HEAP_VADDR;

PtEntry g_pt_cache[PT_CACHE_SIZE]{};

[[nodiscard]] oz::sys::CPtr pt_cache_lookup_locked(std::uint8_t level,
                                                   std::uint64_t va_prefix) noexcept {
    for (const auto& entry : g_pt_cache) {
        if (entry.valid && entry.level == level && entry.va_prefix == va_prefix) {
            return entry.pt_cptr;
        }
    }
    return oz::sys::CPTR_NULL;
}

bool pt_cache_insert_locked(std::uint8_t level,
                            std::uint64_t va_prefix,
                            oz::sys::CPtr pt_cptr) noexcept {
    for (auto& entry : g_pt_cache) {
        if (!entry.valid) {
            entry.va_prefix = va_prefix;
            entry.pt_cptr = pt_cptr;
            entry.level = level;
            entry.valid = true;
            return true;
        }
    }
    return false;
}

[[nodiscard]] oz::Result<oz::sys::CPtr> ensure_pt_level_locked(oz::sys::CPtr parent_pt,
                                                               std::uint64_t parent_index,
                                                               oz::sys::CPtr ram,
                                                               std::uint8_t level,
                                                               std::uint64_t va_prefix) noexcept {
    if (const oz::sys::CPtr cached = pt_cache_lookup_locked(level, va_prefix); cached.is_valid()) {
        return cached;
    }

    auto slot_res = oz::rt::RootCSpace::alloc();
    if (!slot_res.is_ok()) {
        return slot_res.error();
    }
    oz::rt::OwnedCPtr pt_owned = std::move(slot_res.value());

    if (auto res = oz::kproto::ram::retype(ram, oz::CapType::PageTable, level, pt_owned.cptr()); !res.is_ok()) {
        return res.error();
    }
    if (auto res = oz::kproto::vspace::map_table(parent_pt, parent_index, pt_owned.cptr()); !res.is_ok()) {
        return res.error();
    }

    const oz::sys::CPtr pt_raw = pt_owned.cptr();
    if (!pt_cache_insert_locked(level, va_prefix, pt_raw)) {
        (void)oz::kproto::vspace::unmap(parent_pt, parent_index);
        return oz::OzError::OutOfSlots;
    }
    (void)pt_owned.release();
    return pt_raw;
}

[[nodiscard]] oz::Result<oz::sys::CPtr> ensure_l1_pt_locked(oz::sys::CPtr vspace,
                                                            oz::sys::CPtr ram,
                                                            std::uint64_t vaddr) noexcept {
    const std::uint64_t pml4_idx = (vaddr >> 39) & 0x1FFULL;
    const std::uint64_t pdpt_idx = (vaddr >> 30) & 0x1FFULL;
    const std::uint64_t pd_idx = (vaddr >> 21) & 0x1FFULL;

    auto l3_res = ensure_pt_level_locked(vspace, pml4_idx, ram, 3, pml4_idx);
    if (!l3_res.is_ok()) {
        return l3_res.error();
    }

    const std::uint64_t pd_prefix = (pml4_idx << 9) | pdpt_idx;
    auto l2_res = ensure_pt_level_locked(l3_res.value(), pdpt_idx, ram, 2, pd_prefix);
    if (!l2_res.is_ok()) {
        return l2_res.error();
    }

    const std::uint64_t pt_prefix = (pd_prefix << 9) | pd_idx;
    return ensure_pt_level_locked(l2_res.value(), pd_idx, ram, 1, pt_prefix);
}

} // namespace

namespace oz::proc_env::detail {

void init_heap(const StartupInfo* info) noexcept {
    rt::ScopedLock<rt::Spinlock> guard(g_heap_backend_lock);
    for (auto& entry : g_pt_cache) {
        entry = PtEntry{};
    }

    g_dyn_heap_virt = DEFAULT_DYN_HEAP_VADDR;

    if (info && info->is_valid() && info->has_premapped_heap()) {
        g_has_premapped = true;
        g_premapped_base = info->heap_base;
        g_premapped_size = static_cast<std::size_t>(info->heap_size);
        g_premapped_offset = 0;

        // Avoid sharing a PML4 entry between premapped and dynamic heap regions.
        const std::uint64_t pre_end = info->heap_base + info->heap_size;
        const std::uint64_t pre_pml4_start = info->heap_base & ~(PML4_STRIDE - 1);
        const std::uint64_t pre_pml4_end =
            (pre_end > info->heap_base) ? ((pre_end - 1) & ~(PML4_STRIDE - 1)) : pre_pml4_start;
        if (g_dyn_heap_virt >= pre_pml4_start && g_dyn_heap_virt <= pre_pml4_end) {
            g_dyn_heap_virt = pre_pml4_end + PML4_STRIDE;
        }
        return;
    }

    g_has_premapped = false;
    g_premapped_base = 0;
    g_premapped_size = 0;
    g_premapped_offset = 0;
}

} // namespace oz::proc_env::detail

namespace oz::rt {

Result<void*> heap_acquire_pages(std::size_t pages) noexcept {
    if (pages == 0 || pages > (~std::size_t{0}) / PAGE_SIZE) {
        return OzError::OutOfMemory;
    }
    const std::size_t bytes = pages * PAGE_SIZE;

    ScopedLock<Spinlock> guard(g_heap_backend_lock);

    // 1. Prefer premapped heap region when available and sufficient.
    if (g_has_premapped && bytes <= g_premapped_size - g_premapped_offset) {
        void* ptr = reinterpret_cast<void*>(g_premapped_base + g_premapped_offset);
        g_premapped_offset += bytes;
        return ptr;
    }

    // 2. Fallback to process-local "ram" capability (future: "svc/memman" IPC).
    const sys::CPtr ram = proc_env::find(proc_env::names::RAM);
    const sys::CPtr vspace = proc_env::find(proc_env::names::SELF_VSPACE);
    if (ram.is_null() || vspace.is_null()) {
        return OzError::OutOfMemory;
    }

    auto frame_res = RootCSpace::alloc();
    if (!frame_res.is_ok()) {
        return OzError::OutOfMemory;
    }
    OwnedCPtr frame = std::move(frame_res.value());

    if (!kproto::ram::retype(ram, CapType::Frame, static_cast<std::uint64_t>(pages), frame.cptr()).is_ok()) {
        return OzError::OutOfMemory;
    }

    const std::uint64_t base_va = g_dyn_heap_virt;
    for (std::size_t p = 0; p < pages; ++p) {
        const std::uint64_t cur_va = base_va + (static_cast<std::uint64_t>(p) * PAGE_SIZE);
        auto l1_res = ensure_l1_pt_locked(vspace, ram, cur_va);
        if (!l1_res.is_ok()) {
            for (std::size_t r = 0; r < p; ++r) {
                const std::uint64_t rb_va = base_va + (static_cast<std::uint64_t>(r) * PAGE_SIZE);
                auto rb_l1 = ensure_l1_pt_locked(vspace, ram, rb_va);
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
                auto rb_l1 = ensure_l1_pt_locked(vspace, ram, rb_va);
                if (rb_l1.is_ok()) {
                    const std::uint64_t rb_idx = (rb_va >> 12) & 0x1FFULL;
                    (void)kproto::vspace::unmap(rb_l1.value(), rb_idx);
                }
            }
            return OzError::OutOfMemory;
        }
    }

    g_dyn_heap_virt += bytes;
    // frame OwnedCPtr leaves scope here; kernel CDT reparents PtFrameShadow to "ram".
    return reinterpret_cast<void*>(base_va);
}

void heap_release_pages(void* /*ptr*/, std::size_t /*pages*/) noexcept {
    // Backing pages are retained until process termination.
}

} // namespace oz::rt
