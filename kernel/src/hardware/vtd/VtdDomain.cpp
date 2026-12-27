#include "hardware/vtd/VtdInternal.hpp"
// ozlib's <bits/exception_helper.hpp> leaves msg unused under -fno-exceptions
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include <optional>
#pragma GCC diagnostic pop

namespace oz::iommu::detail {

// Domain ID bitmap (1..g_max_domains-1; 0 reserved)
std::uint64_t g_did_bitmap[DID_BITMAP_WORDS]{};
std::uint64_t g_pending_free_did_bitmap[DID_BITMAP_WORDS]{};

void did_bitmap_mark_pending(std::uint64_t (&pending_bitmap)[DID_BITMAP_WORDS],
                             std::uint16_t did, std::uint16_t max_domains) {
    if (did == 0 || did >= max_domains || did >= MAX_DOMAINS) return;
    pending_bitmap[did / 64] |= (1ULL << (did % 64));
}

bool did_bitmap_has_pending(const std::uint64_t (&pending_bitmap)[DID_BITMAP_WORDS]) {
    for (std::size_t w = 0; w < DID_BITMAP_WORDS; ++w) {
        if (pending_bitmap[w] != 0) return true;
    }
    return false;
}

void did_bitmap_reclaim_pending(std::uint64_t (&used_bitmap)[DID_BITMAP_WORDS],
                                std::uint64_t (&pending_bitmap)[DID_BITMAP_WORDS]) {
    for (std::size_t w = 0; w < DID_BITMAP_WORDS; ++w) {
        std::uint64_t mask = pending_bitmap[w];
        if (mask != 0) {
            used_bitmap[w] &= ~mask;
            pending_bitmap[w] = 0;
        }
    }
}

namespace {

std::optional<std::uint16_t> allocate_domain_id_raw() {
    SpinlockGuard g(g_vtd_lock);
    for (std::uint16_t did = 1; did < g_max_domains; ++did) {
        std::size_t w = did / 64;
        std::size_t b = did % 64;
        if ((g_did_bitmap[w] & (1ULL << b)) == 0) {
            g_did_bitmap[w] |= (1ULL << b);
            return did;
        }
    }
    return std::nullopt;
}

void defer_free_domain_id_raw(std::uint16_t did) {
    if (did == 0 || did >= g_max_domains) return;
    SpinlockGuard g(g_vtd_lock);
    did_bitmap_mark_pending(g_pending_free_did_bitmap, did, g_max_domains);
    g_context_cache_flush_pending = true;
    g_iotlb_flush_pending = true;
}

} // namespace

} // namespace oz::iommu::detail

namespace oz::iommu {

using namespace detail;

UniqueDomainId UniqueDomainId::allocate() {
    auto did = allocate_domain_id_raw();
    return did ? UniqueDomainId(*did) : UniqueDomainId{};
}

void UniqueDomainId::reset() noexcept {
    if (did_ != 0) {
        if (g_iommu_enabled) {
            defer_free_domain_id_raw(did_);
        }
        did_ = 0;
    }
}

bool set_context_entry(std::uint16_t segment, std::uint8_t bus, std::uint8_t dev, std::uint8_t func,
                       std::uintptr_t slpt_phys, std::uint16_t did) {
    if (dev >= 32 || func >= 8) return false;
    if (!g_iommu_enabled) return true;
    DrhdUnit* u = find_drhd_for_device(segment, bus, dev, func);
    if (!u || !u->active) return false;
    VtdEntry128* ctx_tbl = u->context_tables_virt[bus];
    if (!ctx_tbl) return false;

    std::size_t idx = (static_cast<std::size_t>(dev) << 3) | static_cast<std::size_t>(func);
    // Write hi first (DID + AW), then lo (SLPTPTR + Present)
    std::uint64_t lo = (slpt_phys & ~0xFFFULL) | 0x1ULL;
    std::uint64_t hi = (static_cast<std::uint64_t>(did) << 8) | static_cast<std::uint64_t>(g_iommu_aw_bits & 0x7U);
    SpinlockGuard g(g_vtd_lock);
    publish_vtd_entry(*u, ctx_tbl[idx], lo, hi);

    if (g_iommu_caching_mode) {
        g_context_cache_flush_pending = true;
        g_iotlb_flush_pending = true;
    }
    return true;
}

void clear_context_entry(std::uint16_t segment, std::uint8_t bus, std::uint8_t dev, std::uint8_t func) {
    if (dev >= 32 || func >= 8) return;
    if (!g_iommu_enabled) return;
    DrhdUnit* u = find_drhd_for_device(segment, bus, dev, func);
    if (!u || !u->active) return;
    VtdEntry128* ctx_tbl = u->context_tables_virt[bus];
    if (!ctx_tbl) return;

    std::size_t idx = (static_cast<std::size_t>(dev) << 3) | static_cast<std::size_t>(func);
    SpinlockGuard g(g_vtd_lock);
    clear_vtd_entry(*u, ctx_tbl[idx]);
    g_context_cache_flush_pending = true;
    g_iotlb_flush_pending = true;
}

} // namespace oz::iommu
