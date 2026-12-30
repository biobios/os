#include "syscall.hpp"
#include "detail/invoke_helpers.hpp"
#include "handle/mem_handle.hpp"

namespace oz {

namespace {

struct PtCacheEntry {
    std::uint32_t vspace_cap{0};
    std::uint32_t pt_cap{0};
    std::uint8_t  level{0}; // 1: PT, 2: PD, 3: PDPT
    bool          valid{false};
    std::uint64_t va_prefix{0};
};

constexpr std::size_t PT_CACHE_SIZE = 1024;
PtCacheEntry g_pt_cache[PT_CACHE_SIZE];

inline std::size_t pt_cache_hash(std::uint32_t vspace_cap, std::uint8_t level, std::uint64_t va_prefix) {
    std::uint64_t h = (static_cast<std::uint64_t>(vspace_cap) << 32) ^ (static_cast<std::uint64_t>(level) << 24) ^ va_prefix;
    h ^= (h >> 33);
    h *= 0xff51afd7ed558ccdULL;
    h ^= (h >> 33);
    return static_cast<std::size_t>(h & (PT_CACHE_SIZE - 1));
}

std::uint32_t cache_lookup(std::uint32_t vspace_cap, std::uint8_t level, std::uint64_t va_prefix) {
    std::size_t start_idx = pt_cache_hash(vspace_cap, level, va_prefix);
    for (std::size_t step = 0; step < PT_CACHE_SIZE; ++step) {
        std::size_t i = (start_idx + step) & (PT_CACHE_SIZE - 1);
        if (!g_pt_cache[i].valid) {
            return 0; // Empty slot: not found
        }
        if (g_pt_cache[i].vspace_cap == vspace_cap &&
            g_pt_cache[i].level == level &&
            g_pt_cache[i].va_prefix == va_prefix) {
            return g_pt_cache[i].pt_cap;
        }
    }
    return 0;
}

void cache_insert(std::uint32_t vspace_cap, std::uint8_t level, std::uint64_t va_prefix, std::uint32_t pt_cap) {
    std::size_t start_idx = pt_cache_hash(vspace_cap, level, va_prefix);
    for (std::size_t step = 0; step < PT_CACHE_SIZE; ++step) {
        std::size_t i = (start_idx + step) & (PT_CACHE_SIZE - 1);
        if (!g_pt_cache[i].valid) {
            g_pt_cache[i].vspace_cap = vspace_cap;
            g_pt_cache[i].level = level;
            g_pt_cache[i].va_prefix = va_prefix;
            g_pt_cache[i].pt_cap = pt_cap;
            g_pt_cache[i].valid = true;
            return;
        }
        if (g_pt_cache[i].vspace_cap == vspace_cap &&
            g_pt_cache[i].level == level &&
            g_pt_cache[i].va_prefix == va_prefix) {
            g_pt_cache[i].pt_cap = pt_cap;
            return;
        }
    }
    // Cache is full: never evict existing entries to avoid permanent SYS_ERR_BUSY map failures
}

std::uint32_t pagetable_alloc_cptr(std::uint64_t ram_cptr, std::uint32_t level) {
    std::uint32_t slot = g_slot_allocator.allocate_one();
    if (slot == INVALID_CAP_ID) return INVALID_CAP_ID;
    CapType t = (level == 4) ? CapType::VSpace : CapType::PageTable;
    std::int64_t err = RamHandle::borrow(detail::frame_cap_to_cptr(ram_cptr))
                           .retype(t, level, encode_cptr(slot, 12));
    if (err != 0) {
        g_slot_allocator.free(slot);
        return INVALID_CAP_ID;
    }
    return slot;
}

} // namespace

void pt_cache_release_vspace(std::uint32_t vspace_cap) {
    for (std::size_t i = 0; i < PT_CACHE_SIZE; ++i) {
        if (g_pt_cache[i].valid && g_pt_cache[i].vspace_cap == vspace_cap) {
            sys_cap_delete(g_pt_cache[i].pt_cap);
            g_pt_cache[i].valid = false;
        }
    }
}

std::uint32_t pt_cache_delegate_vspace(std::uint32_t vspace_cap, std::uint32_t dest_cspace,
                                       std::uint32_t start_slot, std::uint32_t end_slot) {
    std::uint32_t next_slot = start_slot;
    for (std::size_t i = 0; i < PT_CACHE_SIZE && next_slot <= end_slot; ++i) {
        if (g_pt_cache[i].valid && g_pt_cache[i].vspace_cap == vspace_cap) {
            if (sys_cspace_cap_insert(dest_cspace, next_slot, g_pt_cache[i].pt_cap,
                                      static_cast<std::uint32_t>(CapRights::ALL.raw())) == 0) {
                next_slot++;
                sys_cap_delete(g_pt_cache[i].pt_cap);
            }
            g_pt_cache[i].valid = false;
        }
    }
    return next_slot;
}

std::uint32_t sys_ensure_intermediate_pt_cptr(std::uint32_t vspace_cap, std::uint64_t ram_cptr, std::uint64_t virt_addr, std::uint32_t target_level) {
    if (target_level < 1 || target_level > 3) return static_cast<std::uint32_t>(-1);

    std::uint64_t pml4_idx = (virt_addr >> 39) & 0x1FFULL;
    std::uint64_t pdpt_idx = (virt_addr >> 30) & 0x1FFULL;
    std::uint64_t pd_idx   = (virt_addr >> 21) & 0x1FFULL;

    // 1. Level 3 (PDPT)
    std::uint32_t pdpt_cap = cache_lookup(vspace_cap, 3, pml4_idx);
    if (pdpt_cap == 0) {
        pdpt_cap = pagetable_alloc_cptr(ram_cptr, 3);
        if (pdpt_cap == static_cast<std::uint32_t>(-1)) return static_cast<std::uint32_t>(-1);
        int res = sys_pagetable_map(vspace_cap, static_cast<std::uint32_t>(pml4_idx), pdpt_cap);
        if (res != 0) {
            sys_cap_delete(pdpt_cap);
            return static_cast<std::uint32_t>(-1);
        }
        cache_insert(vspace_cap, 3, pml4_idx, pdpt_cap);
    }
    if (target_level == 3) return pdpt_cap;

    // 2. Level 2 (PD)
    std::uint64_t prefix_pd = (pml4_idx << 9) | pdpt_idx;
    std::uint32_t pd_cap = cache_lookup(vspace_cap, 2, prefix_pd);
    if (pd_cap == 0) {
        pd_cap = pagetable_alloc_cptr(ram_cptr, 2);
        if (pd_cap == static_cast<std::uint32_t>(-1)) return static_cast<std::uint32_t>(-1);
        int res = sys_pagetable_map(pdpt_cap, static_cast<std::uint32_t>(pdpt_idx), pd_cap);
        if (res != 0) {
            sys_cap_delete(pd_cap);
            return static_cast<std::uint32_t>(-1);
        }
        cache_insert(vspace_cap, 2, prefix_pd, pd_cap);
    }
    if (target_level == 2) return pd_cap;

    // 3. Level 1 (PT)
    std::uint64_t prefix_pt = (prefix_pd << 9) | pd_idx;
    std::uint32_t pt_cap = cache_lookup(vspace_cap, 1, prefix_pt);
    if (pt_cap == 0) {
        pt_cap = pagetable_alloc_cptr(ram_cptr, 1);
        if (pt_cap == static_cast<std::uint32_t>(-1)) return static_cast<std::uint32_t>(-1);
        int res = sys_pagetable_map(pd_cap, static_cast<std::uint32_t>(pd_idx), pt_cap);
        if (res != 0) {
            sys_cap_delete(pt_cap);
            return static_cast<std::uint32_t>(-1);
        }
        cache_insert(vspace_cap, 1, prefix_pt, pt_cap);
    }
    return pt_cap;
}

int sys_vspace_map_with_pagetables_cptr(std::uint32_t vspace_cap, std::uint64_t ram_cptr,
                                        std::uint64_t cap_cptr, std::uint64_t virt_addr,
                                        std::uint64_t flags, std::uint64_t size) {
    std::uint64_t norm_cap_cptr = detail::frame_cap_to_cptr(cap_cptr);
    CapInfo info{};
    int id_res = static_cast<int>(sys_cnode_identify_cptr(CPTR_ROOT, norm_cap_cptr, &info));
    if (id_res != 0) {
        info.type = static_cast<std::uint8_t>(CapType::Frame);
        info.size = 4096;
    }

    if (info.type == static_cast<std::uint8_t>(CapType::Frame)) {
        std::uint64_t cap_pages = (info.size > 0) ? ((info.size + 4095) / 4096) : 1;
        std::uint64_t req_pages = (size > 0) ? ((size + 4095) / 4096) : cap_pages;
        std::uint64_t num_pages = (req_pages <= cap_pages) ? req_pages : cap_pages;
        for (std::uint64_t p = 0; p < num_pages; ++p) {
            std::uint64_t cur_virt = virt_addr + p * 4096;
            std::uint32_t pt_cap = sys_ensure_intermediate_pt_cptr(vspace_cap, ram_cptr, cur_virt, 1);
            if (pt_cap == static_cast<std::uint32_t>(-1)) {
                for (std::uint64_t r = 0; r < p; ++r) {
                    sys_vspace_unmap(vspace_cap, virt_addr + r * 4096);
                }
                return -1;
            }
            std::uint16_t pt_idx = static_cast<std::uint16_t>((cur_virt >> 12) & 0x1FFULL);
            int res = sys_pagetable_map_frame(pt_cap, pt_idx, norm_cap_cptr, flags, p);
            if (res != 0) {
                for (std::uint64_t r = 0; r < p; ++r) {
                    sys_vspace_unmap(vspace_cap, virt_addr + r * 4096);
                }
                return res;
            }
        }
        return 0;
    }
    if (info.type == static_cast<std::uint8_t>(CapType::PageTable)) {
        if (info.level == 1 || info.level == 2) {
            std::uint32_t target_level = (info.level == 1) ? 2 : 3;
            std::uint32_t parent_pt_cap = sys_ensure_intermediate_pt_cptr(vspace_cap, ram_cptr, virt_addr, target_level);
            if (parent_pt_cap == static_cast<std::uint32_t>(-1)) return -1;
            std::uint16_t pt_idx = (info.level == 1)
                ? static_cast<std::uint16_t>((virt_addr >> 21) & 0x1FFULL)
                : static_cast<std::uint16_t>((virt_addr >> 30) & 0x1FFULL);
            return static_cast<int>(
                PageTableHandle::borrow(detail::root_slot_cptr(parent_pt_cap)).map_child(pt_idx, norm_cap_cptr));
        }
    }
    return -1;
}

extern "C" {

int sys_ram_retype(std::uint32_t ram_cap, CapType target_type, std::uint64_t arg, std::uint32_t target_cspace, std::uint32_t target_slot, std::uint8_t child_size_bits) {
    std::uint64_t dest_cptr = detail::make_target_cptr(target_cspace, target_slot, child_size_bits);
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
    return static_cast<int>(RamHandle::borrow(detail::root_slot_cptr(ram_cap)).retype(target_type, arg, dest_cptr));
}

int sys_ram_slice(std::uint32_t ram_cap, std::uint64_t page_count, std::uint32_t target_cspace, std::uint32_t target_slot, std::uint8_t child_size_bits) {
    std::uint64_t dest_cptr = detail::make_target_cptr(target_cspace, target_slot, child_size_bits);
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
    return static_cast<int>(RamHandle::borrow(detail::root_slot_cptr(ram_cap)).slice(page_count, dest_cptr));
}

int sys_ram_reset(std::uint32_t ram_cap) {
    return static_cast<int>(RamHandle::borrow(detail::root_slot_cptr(ram_cap)).reset_ram());
}

int sys_ram_get_info(std::uint32_t ram_cap, std::uint64_t* out_total_bytes, std::uint64_t* out_remaining_bytes, std::uint64_t* out_remaining_pages) {
    auto res = detail::invoke_call(detail::root_slot_cptr(ram_cap), static_cast<std::uint64_t>(RamOp::GetInfo));
    std::int64_t st = detail::unpack_status(res);
    if (st != 0) return static_cast<int>(st);
    if (out_total_bytes) *out_total_bytes = res.rdx;
    if (out_remaining_bytes) *out_remaining_bytes = res.r10;
    if (out_remaining_pages) *out_remaining_pages = res.r8;
    return 0;
}

int sys_frame_derive_subframe(std::uint32_t frame_cap, std::uint64_t offset_pages, std::uint64_t count_pages, std::uint32_t req_rights, std::uint32_t target_cspace, std::uint32_t target_slot) {
    std::uint64_t dest_cptr = detail::make_target_cptr(target_cspace, target_slot, 12);
    if (dest_cptr == CPTR_NULL) return SYS_ERR_INVALID_CPTR;
    return static_cast<int>(FrameHandle::borrow(detail::root_slot_cptr(frame_cap))
                                .derive_subframe(offset_pages, count_pages, req_rights, dest_cptr));
}

int sys_pagetable_map(std::uint32_t parent_pt_cap, std::uint32_t index, std::uint32_t child_pt_cap) {
    if (index >= 512) {
        return -1;
    }
    if (child_pt_cap == INVALID_CAP_ID) {
        return SYS_ERR_INVALID_CPTR;
    }
    return static_cast<int>(PageTableHandle::borrow(detail::root_slot_cptr(parent_pt_cap))
                                .map_child(index, detail::root_slot_cptr(child_pt_cap)));
}

int sys_pagetable_map_frame(std::uint32_t pt_cap, std::uint32_t index, std::uint64_t frame_cap, std::uint64_t flags, std::uint64_t page_offset) {
    if (index >= 512) {
        return -1;
    }
    return static_cast<int>(PageTableHandle::borrow(detail::root_slot_cptr(pt_cap))
                                .map_frame(index, detail::frame_cap_to_cptr(frame_cap), flags, page_offset));
}

int sys_pt_unmap(std::uint32_t pt_cap, std::uint64_t index) {
    return static_cast<int>(PageTableHandle::borrow(detail::root_slot_cptr(pt_cap)).unmap(index));
}

std::uint32_t sys_pagetable_alloc(std::uint32_t ram_cap, std::uint32_t level) {
    CapType t = (level == 4) ? CapType::VSpace : CapType::PageTable;
    return sys_ram_retype(ram_cap, t, level);
}

std::uint32_t sys_io_pagetable_alloc(std::uint32_t ram_cap, std::uint32_t level) {
    return sys_ram_retype(ram_cap, CapType::IOPageTable, level);
}

int sys_iopt_map_table(std::uint32_t parent_iopt_cap, std::uint64_t index, std::uint32_t child_iopt_cap) {
    if (child_iopt_cap == INVALID_CAP_ID) {
        return SYS_ERR_INVALID_CPTR;
    }
    return static_cast<int>(IOPageTableHandle::borrow(detail::root_slot_cptr(parent_iopt_cap))
                                .map_child(index, detail::root_slot_cptr(child_iopt_cap)));
}

int sys_iopt_map_frame(std::uint32_t iopt_cap, std::uint64_t index, std::uint64_t frame_cap,
                       std::uint64_t io_flags, std::uint64_t page_offset) {
    return static_cast<int>(IOPageTableHandle::borrow(detail::root_slot_cptr(iopt_cap))
                                .map_frame(index, detail::frame_cap_to_cptr(frame_cap), io_flags, page_offset));
}

int sys_iopt_unmap(std::uint32_t iopt_cap, std::uint64_t index) {
    return static_cast<int>(IOPageTableHandle::borrow(detail::root_slot_cptr(iopt_cap)).unmap(index));
}

std::uint32_t sys_alloc_shared_pt(std::uint32_t ram_cap, std::size_t num_pages, std::uint64_t flags) {
    (void)flags;
    if (num_pages == 0) return INVALID_CAP_ID;
    return sys_frame_alloc(ram_cap, num_pages);
}

std::uint32_t sys_ensure_intermediate_pt(std::uint32_t vspace_cap, std::uint32_t ram_cap, std::uint64_t virt_addr, std::uint32_t target_level) {
    return sys_ensure_intermediate_pt_cptr(vspace_cap, detail::root_slot_cptr(ram_cap), virt_addr, target_level);
}

std::uint32_t sys_vspace_create(std::uint32_t ram_cap) {
    return sys_pagetable_alloc(ram_cap, 4);
}

int sys_vspace_ensure_pagetables_range(std::uint32_t vspace_cap, std::uint32_t ram_cap,
                                       std::uint64_t start_vaddr, std::uint64_t size) {
    std::uint64_t end_vaddr = start_vaddr + size;
    std::uint64_t cur = start_vaddr & ~0xFFFULL;
    while (cur < end_vaddr) {
        if (sys_ensure_intermediate_pt(vspace_cap, ram_cap, cur, 1) == static_cast<std::uint32_t>(-1)) {
            return -1;
        }
        cur += 0x200000ULL;
    }
    return 0;
}

int sys_vspace_map_with_pagetables(std::uint32_t vspace_cap, std::uint32_t ram_cap,
                                   std::uint32_t frame_cap, std::uint64_t virt_addr,
                                   std::uint64_t flags, std::uint64_t size) {
    return sys_vspace_map_with_pagetables_cptr(vspace_cap, detail::root_slot_cptr(ram_cap),
                                               detail::root_slot_cptr(frame_cap), virt_addr, flags, size);
}

int sys_vspace_map(std::uint32_t vspace_cap, std::uint32_t frame_cap,
                   std::uint64_t virt_addr, std::uint64_t flags) {
    return sys_vspace_map_with_pagetables(vspace_cap, CAP_RAM, frame_cap, virt_addr, flags, 4096);
}

int sys_vspace_unmap(std::uint32_t vspace_cap, std::uint64_t virt_addr) {
    if (virt_addr < 4096) return SYS_ERR_INVALID;
    std::uint64_t prefix_pt = (virt_addr >> 21) & 0x7FFFFFFULL;
    std::uint32_t pt_cap = cache_lookup(vspace_cap, 1, prefix_pt);
    if (pt_cap == 0) return SYS_ERR_INVALID;
    return sys_pt_unmap(pt_cap, (virt_addr >> 12) & 0x1FFULL);
}

int sys_vspace_unmap_range(std::uint32_t vspace_cap, std::uint64_t start_virt_addr, std::uint64_t size) {
    std::uint64_t num_pages = (size + 4095) / 4096;
    int last_err = 0;
    for (std::uint64_t p = 0; p < num_pages; ++p) {
        int r = sys_vspace_unmap(vspace_cap, start_virt_addr + p * 4096);
        if (r != 0 && last_err == 0) last_err = r;
    }
    return last_err;
}

std::uint64_t sys_frame_phys_addr(std::uint32_t frame_cap) {
    auto res = detail::invoke_call(detail::root_slot_cptr(frame_cap), static_cast<std::uint64_t>(FrameOp::GetPhys));
    return (res.code == 0 && res.rsi == 0) ? res.rdx : 0;
}

std::uint64_t sys_frame_size(std::uint32_t frame_cap) {
    auto res = detail::invoke_call(detail::root_slot_cptr(frame_cap), static_cast<std::uint64_t>(FrameOp::GetSize));
    return (res.code == 0 && res.rsi == 0) ? res.rdx : 0;
}

} // extern "C"

} // namespace oz
