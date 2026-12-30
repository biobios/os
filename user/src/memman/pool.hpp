#pragma once

#include <oz/Result.hpp>
#include <oz/memman/protocol.hpp>
#include <oz/rt/owned_cptr.hpp>
#include <oz/sys/cptr.hpp>
#include <cstdint>

namespace oz::memman {

inline constexpr std::uint16_t INVALID_CHUNK_IDX = 0xFFFFU;
inline constexpr std::uint16_t INVALID_DOMAIN_SLOT = 0xFFFFU;
inline constexpr std::uint8_t INVALID_ROOT_IDX = 0xFFU;
// Upper bound for kernel RamObject header + alignment carved from front_offset_ on Slice.
inline constexpr std::uint64_t SLICE_HEADER_RESERVE = 256ULL;

enum class ChunkState : std::uint8_t {
    Unused = 0,
    Allocated = 1,
    Free = 2,
};

struct RootRamEntry {
    sys::CPtr cap{sys::CPTR_NULL};
    std::uint64_t total_bytes{0};
    std::uint64_t remaining_bytes{0};
    std::uint32_t active_chunk_count{0};
    std::uint32_t free_chunk_count{0};
    bool valid{false};
    bool can_reset{false};
    std::uint8_t pad[6]{};
};
static_assert(sizeof(RootRamEntry) == 40);

struct ChunkEntry {
    rt::OwnedCPtr parent_cap{};
    std::uint64_t size_bytes{0};
    std::uint32_t generation{0};
    std::uint16_t owner_domain_slot{INVALID_DOMAIN_SLOT};
    std::uint16_t domain_prev{INVALID_CHUNK_IDX};
    std::uint16_t domain_next{INVALID_CHUNK_IDX};
    std::uint8_t root_idx{INVALID_ROOT_IDX};
    ChunkState state{ChunkState::Unused};
    std::uint8_t pad[4]{};
};
static_assert(sizeof(ChunkEntry) == 32);

[[nodiscard]] constexpr std::uint64_t make_chunk_token(std::uint32_t generation,
                                                       std::uint16_t chunk_idx) noexcept {
    return (static_cast<std::uint64_t>(generation) << 16) | static_cast<std::uint64_t>(chunk_idx);
}

[[nodiscard]] constexpr bool decode_chunk_token(std::uint64_t token,
                                                std::uint16_t& out_idx,
                                                std::uint32_t& out_gen) noexcept {
    if (token == INVALID_CHUNK_TOKEN) {
        return false;
    }
    const std::uint64_t idx = token & 0xFFFFULL;
    const std::uint64_t gen = token >> 16;
    if (idx >= MAX_CHUNKS || gen == 0 || gen > 0xFFFFFFFFULL) {
        return false;
    }
    out_idx = static_cast<std::uint16_t>(idx);
    out_gen = static_cast<std::uint32_t>(gen);
    return true;
}

class RamPool {
public:
    RamPool() noexcept = default;
    RamPool(const RamPool&) = delete;
    RamPool& operator=(const RamPool&) = delete;

    bool register_root_ram(sys::CPtr cap) noexcept;

    [[nodiscard]] Result<std::uint16_t> acquire_chunk(std::uint64_t size_bytes,
                                                      AllocFailureDetail& out_detail) noexcept;
    [[nodiscard]] Result<void> reclaim_chunk(std::uint16_t chunk_idx) noexcept;

    void fill_stats(QueryPoolStatsResp& resp) const noexcept;

    [[nodiscard]] std::uint32_t root_count() const noexcept { return root_count_; }
    [[nodiscard]] ChunkEntry& chunk(std::uint16_t idx) noexcept { return chunks_[idx]; }
    [[nodiscard]] const ChunkEntry& chunk(std::uint16_t idx) const noexcept { return chunks_[idx]; }

private:
    [[nodiscard]] std::uint32_t next_generation() noexcept;
    [[nodiscard]] std::uint16_t find_unused_chunk_slot() const noexcept;
    [[nodiscard]] Result<std::uint16_t> try_slice_from_root(std::uint8_t root_idx,
                                                            std::uint16_t chunk_idx,
                                                            std::uint64_t size_bytes) noexcept;
    void refresh_root_remaining(std::uint8_t root_idx) noexcept;
    void drop_free_chunks_for_root(std::uint8_t root_idx) noexcept;

    RootRamEntry roots_[MAX_ROOT_RAMS]{};
    ChunkEntry chunks_[MAX_CHUNKS]{};
    std::uint64_t allocated_bytes_{0};
    std::uint64_t free_chunk_bytes_{0};
    std::uint32_t root_count_{0};
    std::uint32_t allocated_chunk_count_{0};
    std::uint32_t free_chunk_count_{0};
    std::uint32_t next_chunk_gen_{1};
};

} // namespace oz::memman
