#include "pool.hpp"
#include <oz/CapabilityTypes.hpp>
#include <oz/kproto/cnode.hpp>
#include <oz/kproto/ram.hpp>
#include <oz/rt/root_cspace.hpp>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace oz::memman {

std::uint32_t RamPool::next_generation() noexcept {
    const std::uint32_t gen = next_chunk_gen_;
    ++next_chunk_gen_;
    if (next_chunk_gen_ == 0) {
        next_chunk_gen_ = 1;
    }
    return gen;
}

std::uint16_t RamPool::find_unused_chunk_slot() const noexcept {
    for (std::size_t i = 0; i < MAX_CHUNKS; ++i) {
        if (chunks_[i].state == ChunkState::Unused) {
            return static_cast<std::uint16_t>(i);
        }
    }
    return INVALID_CHUNK_IDX;
}

void RamPool::refresh_root_remaining(std::uint8_t root_idx) noexcept {
    if (root_idx >= MAX_ROOT_RAMS || !roots_[root_idx].valid) {
        return;
    }
    auto info_res = kproto::ram::get_info(roots_[root_idx].cap);
    if (info_res.is_ok()) {
        roots_[root_idx].total_bytes = info_res.value().total_bytes;
        roots_[root_idx].remaining_bytes = info_res.value().remaining_bytes;
    }
}

void RamPool::drop_free_chunks_for_root(std::uint8_t root_idx) noexcept {
    RootRamEntry& root = roots_[root_idx];
    for (std::size_t i = 0; i < MAX_CHUNKS; ++i) {
        ChunkEntry& entry = chunks_[i];
        if (entry.state != ChunkState::Free || entry.root_idx != root_idx) {
            continue;
        }
        entry.parent_cap.reset();
        const std::uint64_t sz = entry.size_bytes;
        entry.size_bytes = 0;
        entry.generation = 0;
        entry.owner_domain_slot = INVALID_DOMAIN_SLOT;
        entry.domain_prev = INVALID_CHUNK_IDX;
        entry.domain_next = INVALID_CHUNK_IDX;
        entry.root_idx = INVALID_ROOT_IDX;
        entry.state = ChunkState::Unused;

        if (root.free_chunk_count > 0) {
            --root.free_chunk_count;
        }
        if (free_chunk_count_ > 0) {
            --free_chunk_count_;
        }
        if (free_chunk_bytes_ >= sz) {
            free_chunk_bytes_ -= sz;
        } else {
            free_chunk_bytes_ = 0;
        }
    }
}

bool RamPool::register_root_ram(sys::CPtr cap) noexcept {
    if (cap.is_null() || root_count_ >= MAX_ROOT_RAMS) {
        return false;
    }

    for (std::size_t i = 0; i < MAX_ROOT_RAMS; ++i) {
        if (roots_[i].valid && roots_[i].cap.raw == cap.raw) {
            return false;
        }
    }

    auto id_res = kproto::cnode::identify(sys::CPTR_ROOT, cap);
    if (!id_res.is_ok()) {
        return false;
    }
    const CapInfo& id = id_res.value();
    if (static_cast<CapType>(id.type) != CapType::Ram) {
        return false;
    }
    if (!ROOT_RAM_REQUIRED_RIGHTS.is_subset_of(CapRights::from_raw(id.rights))) {
        return false;
    }

    auto info_res = kproto::ram::get_info(cap);
    if (!info_res.is_ok()) {
        return false;
    }
    const auto& info = info_res.value();
    if (info.remaining_bytes < CHUNK_SIZE_BYTES + SLICE_HEADER_RESERVE) {
        return false;
    }

    for (std::size_t i = 0; i < MAX_ROOT_RAMS; ++i) {
        if (!roots_[i].valid) {
            roots_[i] = RootRamEntry{
                .cap = cap,
                .total_bytes = info.total_bytes,
                .remaining_bytes = info.remaining_bytes,
                .active_chunk_count = 0,
                .free_chunk_count = 0,
                .valid = true,
                .can_reset = true,
                .pad = {},
            };
            ++root_count_;
            return true;
        }
    }
    return false;
}

Result<std::uint16_t> RamPool::try_slice_from_root(std::uint8_t root_idx,
                                                   std::uint16_t chunk_idx,
                                                   std::uint64_t size_bytes) noexcept {
    RootRamEntry& root = roots_[root_idx];
    auto slot_res = rt::RootCSpace::alloc();
    if (!slot_res.is_ok()) {
        return slot_res.error();
    }
    rt::OwnedCPtr child_cap = std::move(slot_res.value());
    const std::uint64_t pages = size_bytes / PAGE_SIZE_BYTES;
    auto slice_res = kproto::ram::slice(root.cap, child_cap.cptr(), pages);
    refresh_root_remaining(root_idx);
    if (!slice_res.is_ok()) {
        return slice_res.error();
    }

    ChunkEntry& entry = chunks_[chunk_idx];
    entry.parent_cap = std::move(child_cap);
    entry.size_bytes = size_bytes;
    entry.generation = next_generation();
    entry.owner_domain_slot = INVALID_DOMAIN_SLOT;
    entry.domain_prev = INVALID_CHUNK_IDX;
    entry.domain_next = INVALID_CHUNK_IDX;
    entry.root_idx = root_idx;
    entry.state = ChunkState::Allocated;

    ++root.active_chunk_count;
    ++allocated_chunk_count_;
    allocated_bytes_ += size_bytes;
    return chunk_idx;
}

Result<std::uint16_t> RamPool::acquire_chunk(std::uint64_t size_bytes,
                                             AllocFailureDetail& out_detail) noexcept {
    out_detail = AllocFailureDetail::None;
    if (size_bytes == 0 || (size_bytes % CHUNK_SIZE_BYTES) != 0) {
        return OzError::InvalidArgument;
    }

    // Pass 1: exact-size reuse from revoked+reset free chunks.
    for (std::size_t i = 0; i < MAX_CHUNKS; ++i) {
        ChunkEntry& entry = chunks_[i];
        if (entry.state != ChunkState::Free || entry.size_bytes != size_bytes) {
            continue;
        }
        entry.generation = next_generation();
        entry.owner_domain_slot = INVALID_DOMAIN_SLOT;
        entry.domain_prev = INVALID_CHUNK_IDX;
        entry.domain_next = INVALID_CHUNK_IDX;
        entry.state = ChunkState::Allocated;

        RootRamEntry& root = roots_[entry.root_idx];
        if (root.free_chunk_count > 0) {
            --root.free_chunk_count;
        }
        ++root.active_chunk_count;
        if (free_chunk_count_ > 0) {
            --free_chunk_count_;
        }
        if (free_chunk_bytes_ >= size_bytes) {
            free_chunk_bytes_ -= size_bytes;
        } else {
            free_chunk_bytes_ = 0;
        }
        ++allocated_chunk_count_;
        allocated_bytes_ += size_bytes;
        return static_cast<std::uint16_t>(i);
    }

    // Pass 2: on-demand RamOp::Slice from unsliced tail of any root RamObject.
    bool saw_table_full = false;
    const std::uint16_t unused_idx = find_unused_chunk_slot();
    if (unused_idx == INVALID_CHUNK_IDX) {
        saw_table_full = true;
    } else if (size_bytes <= ~std::uint64_t{0} - SLICE_HEADER_RESERVE) {
        const std::uint64_t min_needed = size_bytes + SLICE_HEADER_RESERVE;
        for (std::size_t r = 0; r < MAX_ROOT_RAMS; ++r) {
            if (!roots_[r].valid || roots_[r].remaining_bytes < min_needed) {
                continue;
            }
            auto slice_res =
                try_slice_from_root(static_cast<std::uint8_t>(r), unused_idx, size_bytes);
            if (slice_res.is_ok()) {
                return slice_res.value();
            }
            if (slice_res.error() == OzError::OutOfSlots) {
                out_detail = AllocFailureDetail::TableExhausted;
                return OzError::OutOfSlots;
            }
        }
    }

    // Pass 3: coalesce idle roots (no active chunks, at least one free chunk) via RamOp::Reset.
    if (size_bytes <= ~std::uint64_t{0} - SLICE_HEADER_RESERVE) {
        const std::uint64_t min_needed = size_bytes + SLICE_HEADER_RESERVE;
        for (std::size_t r = 0; r < MAX_ROOT_RAMS; ++r) {
            RootRamEntry& root = roots_[r];
            if (!root.valid || !root.can_reset || root.active_chunk_count != 0 ||
                root.free_chunk_count == 0 || root.total_bytes < min_needed) {
                continue;
            }
            drop_free_chunks_for_root(static_cast<std::uint8_t>(r));
            auto reset_res = kproto::ram::reset(root.cap);
            refresh_root_remaining(static_cast<std::uint8_t>(r));
            if (!reset_res.is_ok()) {
                root.can_reset = false;
                continue;
            }
            const std::uint16_t slot_after = find_unused_chunk_slot();
            if (slot_after == INVALID_CHUNK_IDX) {
                out_detail = AllocFailureDetail::TableExhausted;
                return OzError::OutOfMemory;
            }
            saw_table_full = false;
            auto slice_res =
                try_slice_from_root(static_cast<std::uint8_t>(r), slot_after, size_bytes);
            if (slice_res.is_ok()) {
                return slice_res.value();
            }
            if (slice_res.error() == OzError::OutOfSlots) {
                out_detail = AllocFailureDetail::TableExhausted;
                return OzError::OutOfSlots;
            }
        }
    }

    out_detail = saw_table_full ? AllocFailureDetail::TableExhausted
                                : AllocFailureDetail::PoolExhausted;
    return OzError::OutOfMemory;
}

Result<void> RamPool::reclaim_chunk(std::uint16_t chunk_idx) noexcept {
    if (chunk_idx >= MAX_CHUNKS) {
        return OzError::InvalidArgument;
    }
    ChunkEntry& entry = chunks_[chunk_idx];
    if (entry.state != ChunkState::Allocated || entry.parent_cap.is_null() ||
        entry.root_idx >= MAX_ROOT_RAMS) {
        return OzError::InvalidArgument;
    }

    // Strict Issue 0153 §3.2 sequence: (1) Revoke derived client caps, (2) RamOp::Reset, (3) return to pool.
    if (auto revoke_res = kproto::cnode::revoke(sys::CPTR_ROOT, entry.parent_cap.cptr());
        !revoke_res.is_ok()) {
        return revoke_res.error();
    }
    if (auto reset_res = kproto::ram::reset(entry.parent_cap.cptr()); !reset_res.is_ok()) {
        return reset_res.error();
    }

    const std::uint64_t sz = entry.size_bytes;
    entry.owner_domain_slot = INVALID_DOMAIN_SLOT;
    entry.domain_prev = INVALID_CHUNK_IDX;
    entry.domain_next = INVALID_CHUNK_IDX;
    entry.state = ChunkState::Free;

    RootRamEntry& root = roots_[entry.root_idx];
    if (root.active_chunk_count > 0) {
        --root.active_chunk_count;
    }
    ++root.free_chunk_count;

    if (allocated_chunk_count_ > 0) {
        --allocated_chunk_count_;
    }
    if (allocated_bytes_ >= sz) {
        allocated_bytes_ -= sz;
    } else {
        allocated_bytes_ = 0;
    }
    ++free_chunk_count_;
    free_chunk_bytes_ += sz;
    return {};
}

void RamPool::fill_stats(QueryPoolStatsResp& resp) const noexcept {
    constexpr std::uint64_t STRIDE = CHUNK_SIZE_BYTES + SLICE_HEADER_RESERVE;
    std::uint64_t unsliced_bytes = 0;
    for (std::size_t r = 0; r < MAX_ROOT_RAMS; ++r) {
        if (!roots_[r].valid) {
            continue;
        }
        const std::uint64_t fit_chunks = roots_[r].remaining_bytes / STRIDE;
        unsliced_bytes += fit_chunks * CHUNK_SIZE_BYTES;
    }

    resp.root_ram_count = root_count_;
    resp.allocated_chunk_count = allocated_chunk_count_;
    resp.free_chunk_count = free_chunk_count_;
    resp.allocated_bytes = allocated_bytes_;
    resp.free_bytes = free_chunk_bytes_ + unsliced_bytes;
    resp.total_managed_bytes = resp.allocated_bytes + resp.free_bytes;
}

} // namespace oz::memman
