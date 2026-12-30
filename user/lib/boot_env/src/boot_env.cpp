#include "boot_env_internal.hpp"
#include <oz/boot_env/boot_env.hpp>
#include <oz/kproto/cnode.hpp>
#include <oz/kproto/ram.hpp>
#include <oz/kproto/tcb.hpp>
#include <oz/kproto/vspace.hpp>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace oz::boot_env {
namespace {

constexpr std::size_t PAGE_SIZE = 4096;
constexpr std::size_t PT_CACHE_SIZE = 256;

struct PtEntry {
    std::uint64_t va_prefix{0};
    sys::CPtr pt_cptr{sys::CPTR_NULL};
    std::uint8_t level{0};
    bool valid{false};
    std::uint8_t pad[6]{};
};

BootInfo g_boot_info{};
bool g_has_boot_info = false;
PtEntry g_pt_cache[PT_CACHE_SIZE]{};

[[nodiscard]] std::size_t pt_cache_hash(std::uint8_t level, std::uint64_t va_prefix) noexcept {
    std::uint64_t h = (static_cast<std::uint64_t>(level) << 40) ^ va_prefix;
    h ^= (h >> 33);
    h *= 0xff51afd7ed558ccdULL;
    h ^= (h >> 33);
    return static_cast<std::size_t>(h & (PT_CACHE_SIZE - 1));
}

[[nodiscard]] sys::CPtr pt_cache_lookup_locked(std::uint8_t level, std::uint64_t va_prefix) noexcept {
    const std::size_t start = pt_cache_hash(level, va_prefix);
    for (std::size_t step = 0; step < PT_CACHE_SIZE; ++step) {
        const std::size_t idx = (start + step) & (PT_CACHE_SIZE - 1);
        if (!g_pt_cache[idx].valid) {
            return sys::CPTR_NULL;
        }
        if (g_pt_cache[idx].level == level && g_pt_cache[idx].va_prefix == va_prefix) {
            return g_pt_cache[idx].pt_cptr;
        }
    }
    return sys::CPTR_NULL;
}

bool pt_cache_insert_locked(std::uint8_t level, std::uint64_t va_prefix, sys::CPtr pt_cptr) noexcept {
    const std::size_t start = pt_cache_hash(level, va_prefix);
    for (std::size_t step = 0; step < PT_CACHE_SIZE; ++step) {
        const std::size_t idx = (start + step) & (PT_CACHE_SIZE - 1);
        if (!g_pt_cache[idx].valid) {
            g_pt_cache[idx].va_prefix = va_prefix;
            g_pt_cache[idx].pt_cptr = pt_cptr;
            g_pt_cache[idx].level = level;
            g_pt_cache[idx].valid = true;
            return true;
        }
        if (g_pt_cache[idx].level == level && g_pt_cache[idx].va_prefix == va_prefix) {
            g_pt_cache[idx].pt_cptr = pt_cptr;
            return true;
        }
    }
    return false;
}

[[nodiscard]] Result<sys::CPtr> ensure_pt_level_locked(sys::CPtr parent_pt,
                                                       std::uint64_t parent_index,
                                                       sys::CPtr ram,
                                                       std::uint8_t level,
                                                       std::uint64_t va_prefix) noexcept {
    if (const sys::CPtr cached = pt_cache_lookup_locked(level, va_prefix); cached.is_valid()) {
        return cached;
    }

    auto slot_res = rt::RootCSpace::alloc();
    if (!slot_res.is_ok()) {
        return slot_res.error();
    }
    rt::OwnedCPtr pt_owned = std::move(slot_res.value());

    if (auto res = kproto::ram::retype(ram, CapType::PageTable, level, pt_owned.cptr()); !res.is_ok()) {
        return res.error();
    }
    if (auto res = kproto::vspace::map_table(parent_pt, parent_index, pt_owned.cptr()); !res.is_ok()) {
        return res.error();
    }

    const sys::CPtr pt_raw = pt_owned.cptr();
    if (!pt_cache_insert_locked(level, va_prefix, pt_raw)) {
        (void)kproto::vspace::unmap(parent_pt, parent_index);
        return OzError::OutOfSlots;
    }
    (void)pt_owned.release();
    return pt_raw;
}

} // namespace

namespace detail {

constinit rt::Spinlock g_vspace_lock{};

void capture_boot_info() noexcept {
    const sys::CPtr info_cap = boot_info_cap();
    auto id_res = kproto::cnode::identify(sys::CPTR_ROOT, info_cap);
    if (!id_res.is_ok() || id_res.value().type != static_cast<std::uint8_t>(CapType::Frame)) {
        g_has_boot_info = false;
        return;
    }

    const sys::CPtr vspace = self_vspace();
    const sys::CPtr ram = ram_cap();
    if (vspace.is_null() || ram.is_null()) {
        g_has_boot_info = false;
        return;
    }

    auto l3_res = rt::RootCSpace::alloc();
    auto l2_res = rt::RootCSpace::alloc();
    auto l1_res = rt::RootCSpace::alloc();
    if (!l3_res.is_ok() || !l2_res.is_ok() || !l1_res.is_ok()) {
        g_has_boot_info = false;
        return;
    }

    rt::OwnedCPtr l3 = std::move(l3_res.value());
    rt::OwnedCPtr l2 = std::move(l2_res.value());
    rt::OwnedCPtr l1 = std::move(l1_res.value());

    const std::uint64_t pml4_idx = (BOOTINFO_TEMP_VADDR >> 39) & 0x1FFULL;
    const std::uint64_t pdpt_idx = (BOOTINFO_TEMP_VADDR >> 30) & 0x1FFULL;
    const std::uint64_t pd_idx = (BOOTINFO_TEMP_VADDR >> 21) & 0x1FFULL;
    const std::uint64_t pt_idx = (BOOTINFO_TEMP_VADDR >> 12) & 0x1FFULL;

    bool mapped_l3 = false;
    bool mapped_l2 = false;
    bool mapped_l1 = false;
    bool mapped_leaf = false;

    if (kproto::ram::retype(ram, CapType::PageTable, 3, l3.cptr()).is_ok() &&
        kproto::ram::retype(ram, CapType::PageTable, 2, l2.cptr()).is_ok() &&
        kproto::ram::retype(ram, CapType::PageTable, 1, l1.cptr()).is_ok()) {
        if (kproto::vspace::map_table(vspace, pml4_idx, l3.cptr()).is_ok()) {
            mapped_l3 = true;
            if (kproto::vspace::map_table(l3.cptr(), pdpt_idx, l2.cptr()).is_ok()) {
                mapped_l2 = true;
                if (kproto::vspace::map_table(l2.cptr(), pd_idx, l1.cptr()).is_ok()) {
                    mapped_l1 = true;
                    if (kproto::vspace::map_frame(l1.cptr(), pt_idx, info_cap, MapFrameFlags::NONE, 0).is_ok()) {
                        mapped_leaf = true;
                        const auto* mapped = reinterpret_cast<const BootInfo*>(BOOTINFO_TEMP_VADDR);
                        g_boot_info = *mapped;
                        g_has_boot_info = true;
                    }
                }
            }
        }
    }

    if (mapped_leaf) {
        (void)kproto::vspace::unmap(l1.cptr(), pt_idx);
    }
    if (mapped_l1) {
        (void)kproto::vspace::unmap(l2.cptr(), pd_idx);
    }
    if (mapped_l2) {
        (void)kproto::vspace::unmap(l3.cptr(), pdpt_idx);
    }
    if (mapped_l3) {
        (void)kproto::vspace::unmap(vspace, pml4_idx);
    }
}

Result<sys::CPtr> ensure_l1_pt_locked(sys::CPtr vspace,
                                      sys::CPtr ram,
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

} // namespace detail

const BootInfo* boot_info() noexcept {
    return g_has_boot_info ? &g_boot_info : nullptr;
}

void reserve_kernel_slots() noexcept {
    constexpr std::size_t reserved_count =
        static_cast<std::size_t>(CAP_RESERVED_SYSTEM_END) -
        static_cast<std::size_t>(CAP_RESERVED_SYSTEM_START) + 1;
    rt::RootCSpace::reserve_range(CAP_RESERVED_SYSTEM_START, reserved_count);

    if (g_has_boot_info && g_boot_info.ram_cap_count > 0) {
        rt::RootCSpace::reserve_range(g_boot_info.ram_cap_start, g_boot_info.ram_cap_count);
    }
}

void reserve_active_slots() noexcept {
    reserve_kernel_slots();

    rt::ScopedLock<rt::Spinlock> guard(detail::g_vspace_lock);
    for (const auto& entry : g_pt_cache) {
        if (!entry.valid || entry.pt_cptr.is_null()) {
            continue;
        }
        const std::uint32_t slot = rt::RootCSpace::decode_root_cptr(entry.pt_cptr);
        if (slot != rt::RootCSpace::INVALID_SLOT) {
            rt::RootCSpace::reserve_slot(slot);
        }
    }
}

Result<void> map_frame(std::uint64_t vaddr,
                       sys::CPtr frame,
                       std::size_t page_count,
                       std::uint64_t map_flags,
                       sys::CPtr ram) noexcept {
    if ((vaddr & (PAGE_SIZE - 1)) != 0 || frame.is_null() || page_count == 0) {
        return OzError::InvalidArgument;
    }
    const sys::CPtr eff_ram = ram.is_valid() ? ram : ram_cap();
    const sys::CPtr vspace = self_vspace();
    if (eff_ram.is_null() || vspace.is_null()) {
        return OzError::InvalidCptr;
    }

    rt::ScopedLock<rt::Spinlock> guard(detail::g_vspace_lock);
    for (std::size_t p = 0; p < page_count; ++p) {
        const std::uint64_t cur_va = vaddr + (static_cast<std::uint64_t>(p) * PAGE_SIZE);
        auto l1_res = detail::ensure_l1_pt_locked(vspace, eff_ram, cur_va);
        if (!l1_res.is_ok()) {
            for (std::size_t r = 0; r < p; ++r) {
                const std::uint64_t rb_va = vaddr + (static_cast<std::uint64_t>(r) * PAGE_SIZE);
                auto rb_l1 = detail::ensure_l1_pt_locked(vspace, eff_ram, rb_va);
                if (rb_l1.is_ok()) {
                    const std::uint64_t rb_idx = (rb_va >> 12) & 0x1FFULL;
                    (void)kproto::vspace::unmap(rb_l1.value(), rb_idx);
                }
            }
            return l1_res.error();
        }
        const std::uint64_t pt_idx = (cur_va >> 12) & 0x1FFULL;
        auto map_res = kproto::vspace::map_frame(
            l1_res.value(), pt_idx, frame, map_flags, static_cast<std::uint64_t>(p));
        if (!map_res.is_ok()) {
            for (std::size_t r = 0; r < p; ++r) {
                const std::uint64_t rb_va = vaddr + (static_cast<std::uint64_t>(r) * PAGE_SIZE);
                auto rb_l1 = detail::ensure_l1_pt_locked(vspace, eff_ram, rb_va);
                if (rb_l1.is_ok()) {
                    const std::uint64_t rb_idx = (rb_va >> 12) & 0x1FFULL;
                    (void)kproto::vspace::unmap(rb_l1.value(), rb_idx);
                }
            }
            return map_res.error();
        }
    }
    return {};
}

[[noreturn]] void halt() noexcept {
    const sys::CPtr tcb = self_tcb();
    while (true) {
        if (tcb.is_valid()) {
            (void)kproto::tcb::unbind_sched_node(tcb);
        }
        __asm__ volatile("pause" ::: "memory");
    }
}

} // namespace oz::boot_env
