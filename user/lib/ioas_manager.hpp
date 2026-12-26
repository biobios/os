#pragma once

#include "syscall.hpp"
#include <cstddef>
#include <cstdint>

namespace oz {

class IoasMapper {
public:
    static constexpr std::size_t MAX_CACHED_TABLES = 64;

    bool init(std::uint32_t ram_cap, std::uint32_t iommu_group_cap, std::uint64_t iova_base = 0x100000ULL) {
        ram_cap_ = ram_cap;
        iommu_group_cap_ = iommu_group_cap;
        next_iova_ = iova_base & ~0xFFFULL;
        cache_count_ = 0;

        root_iopt_ = sys_io_pagetable_alloc(ram_cap_, 0);
        if (root_iopt_ == INVALID_CAP_ID) {
            return false;
        }
        CapInfo info{};
        if (sys_cap_identify(root_iopt_, &info) != 0 || info.level < 1 || info.level > 4) {
            release_iopt_cap(root_iopt_);
            root_iopt_ = INVALID_CAP_ID;
            return false;
        }
        levels_ = info.level;

        if (sys_iommu_group_bind_ioas(iommu_group_cap_, root_iopt_) != 0) {
            release_iopt_cap(root_iopt_);
            root_iopt_ = INVALID_CAP_ID;
            return false;
        }
        return true;
    }

    std::uint32_t root_iopt() const { return root_iopt_; }
    std::uint8_t  levels() const { return levels_; }

    // Map all `num_pages` of `frame_cap` into contiguous IOVAs and return base IOVA (0 on failure).
    std::uint64_t map_frame(std::uint32_t frame_cap, std::size_t num_pages,
                            std::uint64_t io_flags = IoMapFrameFlags::READ | IoMapFrameFlags::WRITE) {
        if (root_iopt_ == INVALID_CAP_ID || num_pages == 0) return 0;

        std::uint64_t base_iova = next_iova_;
        for (std::size_t p = 0; p < num_pages; ++p) {
            std::uint64_t cur_iova = base_iova + static_cast<std::uint64_t>(p) * 4096ULL;
            std::uint32_t l1_cap = ensure_l1(cur_iova);
            if (l1_cap == INVALID_CAP_ID) return 0;
            if (sys_iopt_map_frame(l1_cap, static_cast<std::uint64_t>((cur_iova >> 12) & 0x1FFULL), frame_cap, io_flags, p) != 0) {
                return 0;
            }
        }
        next_iova_ += static_cast<std::uint64_t>(num_pages) * 4096ULL;
        return base_iova;
    }

private:
    struct CacheEntry {
        std::uint8_t  level{0};
        std::uint64_t prefix{0};
        std::uint32_t cap{INVALID_CAP_ID};
    };

    std::uint32_t ram_cap_{INVALID_CAP_ID};
    std::uint32_t iommu_group_cap_{INVALID_CAP_ID};
    std::uint32_t root_iopt_{INVALID_CAP_ID};
    std::uint8_t  levels_{4};
    std::uint64_t next_iova_{0x100000ULL};
    CacheEntry    cache_[MAX_CACHED_TABLES]{};
    std::size_t   cache_count_{0};

    std::uint32_t find_cached(std::uint8_t level, std::uint64_t prefix) const {
        for (std::size_t i = 0; i < cache_count_; ++i) {
            if (cache_[i].level == level && cache_[i].prefix == prefix) {
                return cache_[i].cap;
            }
        }
        return INVALID_CAP_ID;
    }

    void insert_cached(std::uint8_t level, std::uint64_t prefix, std::uint32_t cap) {
        if (cache_count_ < MAX_CACHED_TABLES) {
            cache_[cache_count_++] = {level, prefix, cap};
        }
    }

    static void release_iopt_cap(std::uint32_t cap) noexcept {
        if (cap == INVALID_CAP_ID) return;
        int res = sys_cap_delete(cap);
        // sys_cap_delete() already frees the dynamic slot on success (res == 0).
        // Only reclaim the slot manually if the kernel reports it is already empty.
        if (res == SYS_ERR_INVALID_CPTR) {
            g_slot_allocator.free(cap);
        }
    }

    std::uint32_t ensure_l1(std::uint64_t iova) {
        if (levels_ == 1) return root_iopt_;

        std::uint32_t parent_cap = root_iopt_;
        std::uint64_t prefix = 0;
        for (std::uint8_t lvl = levels_; lvl >= 2; --lvl) {
            std::uint64_t idx = (iova >> (12 + (lvl - 1) * 9)) & 0x1FFULL;
            prefix = (prefix << 9) | idx;
            std::uint8_t child_lvl = static_cast<std::uint8_t>(lvl - 1);

            std::uint32_t child_cap = find_cached(child_lvl, prefix);
            if (child_cap == INVALID_CAP_ID) {
                child_cap = sys_io_pagetable_alloc(ram_cap_, child_lvl);
                if (child_cap == INVALID_CAP_ID) return INVALID_CAP_ID;
                if (sys_iopt_map_table(parent_cap, idx, child_cap) != 0) {
                    release_iopt_cap(child_cap);
                    return INVALID_CAP_ID;
                }
                insert_cached(child_lvl, prefix, child_cap);
            }
            parent_cap = child_cap;
        }
        return parent_cap;
    }
};

} // namespace oz
