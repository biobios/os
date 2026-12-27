#include "hardware/vtd/VtdInternal.hpp"

namespace oz::iommu::detail {

Spinlock g_vtd_lock{LockRank::Rank7_HwLeaf, "vtd_hw"};

bool g_context_cache_flush_pending = false;
bool g_iotlb_flush_pending         = false;
bool g_iec_flush_pending           = false;
bool g_wbf_pending                 = false;

namespace {

void write_qi_descriptor(VtdEntry128& slot, std::uint64_t lo, std::uint64_t hi) {
    slot.lo = lo;
    slot.hi = hi;
    clflush_range(&slot, sizeof(VtdEntry128));
}

void qi_enqueue(DrhdUnit& u, std::uint64_t lo, std::uint64_t hi) {
    std::size_t idx = u.qi_tail_idx & 0xFFU;
    std::uint64_t iqh = mmio_read64(u, REG_IQH);
    if (is_qi_ring_full(idx, iqh)) {
        kernel_panic("IOMMU: QI ring full");
    }
    write_qi_descriptor(u.qi_ring_virt[idx], lo, hi);
    u.qi_tail_idx = (idx + 1) & 0xFFU;
}

} // namespace

void flush_write_buffer(const DrhdUnit& u) {
    if (!u.rwbf) return;
    if (!GcmdReg::trigger_oneshot(u, GCMD_WBF, /*wait_cleared=*/true)) {
        kernel_panic("IOMMU: WBF timeout");
    }
}

// Publish: write upper 64 bits (DID/AW or SID/SVT) first, barrier, then lower 64 bits (Present).
void publish_vtd_entry(const DrhdUnit& u, VtdEntry128& entry, std::uint64_t lo, std::uint64_t hi) {
    entry.hi = hi;
    __asm__ volatile("" ::: "memory");
    entry.lo = lo;
    clflush_range(&entry, sizeof(VtdEntry128));
    flush_write_buffer(u);
}

// Clear: zero lower 64 bits (Present) first, barrier, then upper 64 bits.
void clear_vtd_entry(const DrhdUnit& u, VtdEntry128& entry) {
    entry.lo = 0;
    __asm__ volatile("" ::: "memory");
    entry.hi = 0;
    clflush_range(&entry, sizeof(VtdEntry128));
    flush_write_buffer(u);
}

void register_invalidate_context_and_iotlb(const DrhdUnit& u) {
    mmio_write64(u, REG_CCMD, (1ULL << 63) | (1ULL << 61));
    for (std::uint32_t spin = 0; spin < 10000000; ++spin) {
        if ((mmio_read64(u, REG_CCMD) & (1ULL << 63)) == 0) break;
        __asm__ volatile("pause");
    }

    std::uintptr_t iotlb_reg = static_cast<std::uintptr_t>(u.iro_offset) + 8;
    mmio_write64(u, iotlb_reg, (1ULL << 63) | (1ULL << 60) | (1ULL << 49) | (1ULL << 48));
    for (std::uint32_t spin = 0; spin < 10000000; ++spin) {
        if ((mmio_read64(u, iotlb_reg) & (1ULL << 63)) == 0) break;
        __asm__ volatile("pause");
    }
}

bool qi_flush_sync(DrhdUnit& u, bool inv_ctx, bool inv_iotlb, bool inv_iec, std::uint32_t& out_err_fsts) {
    out_err_fsts = 0;
    if (!u.has_qi || !u.qi_ring_virt || !u.qi_wait_virt) {
        if (inv_ctx || inv_iotlb) {
            register_invalidate_context_and_iotlb(u);
        }
        return true;
    }

    if (!inv_ctx && !inv_iotlb && !inv_iec) {
        return true;
    }

    if (inv_ctx) {
        // Context-cache Global Invalidation (type=1, G=01b)
        qi_enqueue(u, 0x1ULL | (1ULL << 4), 0ULL);
    }
    if (inv_iotlb) {
        // IOTLB Global Invalidation (type=2, G=01b, DW=1, DR=1)
        qi_enqueue(u, 0x2ULL | (1ULL << 4) | (1ULL << 6) | (1ULL << 7), 0ULL);
    }
    if (inv_iec && u.has_ir) {
        // Interrupt Entry Cache Global Invalidation (type=4, G=0)
        qi_enqueue(u, 0x4ULL, 0ULL);
    }

    std::uint32_t seq = ++u.qi_wait_seq;
    if (seq == 0) seq = ++u.qi_wait_seq;

    // Wait Descriptor (type=5, SW=1, FN=1, StatusData=seq)
    std::uint64_t wait_lo = 0x5ULL | (1ULL << 5) | (1ULL << 6) | (static_cast<std::uint64_t>(seq) << 32);
    qi_enqueue(u, wait_lo, static_cast<std::uint64_t>(u.qi_wait_phys.raw()));

    __asm__ volatile("" ::: "memory");
    mmio_write64(u, REG_IQT, static_cast<std::uint64_t>(u.qi_tail_idx) << 4);

    for (std::uint32_t spin = 0; spin < 10000000; ++spin) {
        if (*u.qi_wait_virt == seq) {
            return true;
        }
        std::uint32_t fsts = FstsReg::read(u);
        if (FstsReg::has_qi_error(fsts)) {
            out_err_fsts = fsts;
            return false;
        }
        __asm__ volatile("pause");
    }
    out_err_fsts = 0xFFFFFFFFu;
    return false;
}

} // namespace oz::iommu::detail

namespace oz::iommu {

using namespace detail;

void clflush_range(const void* addr, std::size_t bytes) {
    if (!g_iommu_non_coherent || !addr || bytes == 0) return;
    std::uintptr_t start = reinterpret_cast<std::uintptr_t>(addr) & ~63ULL;
    std::uintptr_t end   = (reinterpret_cast<std::uintptr_t>(addr) + bytes + 63ULL) & ~63ULL;
    for (std::uintptr_t p = start; p < end; p += 64) {
        __asm__ volatile("clflush (%0)" :: "r"(p) : "memory");
    }
    __asm__ volatile("mfence" ::: "memory");
}

void mark_context_cache_flush_pending() {
    SpinlockGuard g(g_vtd_lock);
    g_context_cache_flush_pending = true;
}
void mark_iotlb_flush_pending() {
    SpinlockGuard g(g_vtd_lock);
    g_iotlb_flush_pending = true;
}
void mark_iec_flush_pending() {
    SpinlockGuard g(g_vtd_lock);
    g_iec_flush_pending = true;
}
void mark_wbf_pending() {
    if (!g_iommu_has_rwbf) return;
    SpinlockGuard g(g_vtd_lock);
    g_wbf_pending = true;
}

void flush_iotlb_if_pending() {
    bool failed = false;
    std::size_t failed_idx = 0;
    std::uint32_t failed_fsts = 0;
    std::uint32_t qi_err_fsts = 0;

    {
        SpinlockGuard g(g_vtd_lock);
        bool has_pending_irtes = false;
        for (std::size_t i = 0; i < g_drhd_count && !has_pending_irtes; ++i) {
            for (std::size_t w = 0; w < IRTE_COUNT / 64; ++w) {
                if (g_drhds[i].pending_free_irte_bitmap[w] != 0) {
                    has_pending_irtes = true;
                    break;
                }
            }
        }

        bool has_pending_dids = did_bitmap_has_pending(g_pending_free_did_bitmap);
        bool need_ctx   = g_context_cache_flush_pending || has_pending_dids;
        bool need_iotlb = g_iotlb_flush_pending || has_pending_dids;
        bool need_iec   = g_iec_flush_pending || has_pending_irtes;
        bool need_qi    = need_ctx || need_iotlb || need_iec;

        if (!need_qi && !g_wbf_pending) {
            return;
        }

        if (g_iommu_enabled) {
            for (std::size_t i = 0; i < g_drhd_count; ++i) {
                if (!g_drhds[i].active) continue;
                flush_write_buffer(g_drhds[i]);
                if (need_qi && !qi_flush_sync(g_drhds[i], need_ctx, need_iotlb, need_iec, qi_err_fsts)) {
                    failed = true;
                    failed_idx = i;
                    failed_fsts = FstsReg::read(g_drhds[i]);
                    break;
                }
            }
        }

        if (!failed) {
            g_context_cache_flush_pending = false;
            g_iotlb_flush_pending = false;
            g_iec_flush_pending = false;
            g_wbf_pending = false;

            did_bitmap_reclaim_pending(g_did_bitmap, g_pending_free_did_bitmap);

            for (std::size_t i = 0; i < g_drhd_count; ++i) {
                for (std::size_t w = 0; w < IRTE_COUNT / 64; ++w) {
                    std::uint64_t mask = g_drhds[i].pending_free_irte_bitmap[w];
                    if (mask != 0) {
                        g_drhds[i].irte_used_bitmap[w] &= ~mask;
                        g_drhds[i].pending_free_irte_bitmap[w] = 0;
                    }
                }
            }
        }
    }

    if (failed) {
        if (qi_err_fsts == 0xFFFFFFFFu) {
            dprint("[IOMMU] WARNING: QI wait timeout!\n\r");
        } else if (qi_err_fsts != 0) {
            dprint("[IOMMU] ERROR: QI fault detected FSTS=0x");
            dprint_hex(qi_err_fsts);
            dprint("\n\r");
        }
        dprint("[IOMMU] ERROR: qi_flush_sync failed on DRHD ");
        dprint_dec(failed_idx);
        dprint(" FSTS=0x");
        dprint_hex(failed_fsts);
        dprint("\n\r");
        kernel_panic("IOMMU: QI flush failed");
    }
}

} // namespace oz::iommu
