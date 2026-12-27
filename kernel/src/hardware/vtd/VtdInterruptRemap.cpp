#include "hardware/vtd/VtdInternal.hpp"
// ozlib's <bits/exception_helper.hpp> leaves msg unused under -fno-exceptions
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include <optional>
#pragma GCC diagnostic pop

namespace oz::iommu::detail {

void clear_fault_record_overflow(const DrhdUnit& u, std::uint16_t idx) {
    std::uintptr_t fr_off = static_cast<std::uintptr_t>(u.fro_offset) + static_cast<std::uintptr_t>(idx) * 16ULL;
    mmio_write64(u, fr_off + 8, 1ULL << 63);
}

namespace {

FaultCallbackFn g_fault_callback = nullptr;

std::optional<std::uint16_t> allocate_irte_raw(std::uint16_t segment, std::uint16_t source_id,
                                                 std::uint8_t vector, std::uint8_t apic_id, bool trigger_level) {
    if (!g_iommu_enabled) return std::nullopt;
    std::uint8_t bus = static_cast<std::uint8_t>(source_id >> 8);
    std::uint8_t dev = static_cast<std::uint8_t>((source_id >> 3) & 0x1FU);
    std::uint8_t func = static_cast<std::uint8_t>(source_id & 0x7U);
    DrhdUnit* u = find_drhd_for_device(segment, bus, dev, func);
    if (!u || !u->active || !u->has_ir || !u->irte_table_virt) return std::nullopt;

    SpinlockGuard g(g_vtd_lock);
    for (std::size_t idx = 0; idx < IRTE_COUNT; ++idx) {
        std::size_t w = idx / 64;
        std::size_t b = idx % 64;
        if ((u->irte_used_bitmap[w] & (1ULL << b)) == 0) {
            u->irte_used_bitmap[w] |= (1ULL << b);
            // xAPIC mode (EIME=0): Destination ID resides in bits [47:40]
            std::uint64_t lo = 0x1ULL                                         // Present=1
                             | (trigger_level ? (1ULL << 4) : 0ULL)           // TM
                             | (static_cast<std::uint64_t>(vector) << 16)     // V
                             | (static_cast<std::uint64_t>(apic_id) << 40);   // DST (xAPIC)
            std::uint64_t hi = static_cast<std::uint64_t>(source_id)          // SID [15:0]
                             | (1ULL << 18);                                  // SVT=01b, SQ=00b
            publish_vtd_entry(*u, u->irte_table_virt[idx], lo, hi);
            g_iec_flush_pending = true;
            return static_cast<std::uint16_t>(idx);
        }
    }
    return std::nullopt;
}

void free_irte_raw(std::uint16_t segment, std::uint16_t source_id, std::uint16_t irte_index) {
    if (!g_iommu_enabled || irte_index >= IRTE_COUNT) return;
    std::uint8_t bus = static_cast<std::uint8_t>(source_id >> 8);
    std::uint8_t dev = static_cast<std::uint8_t>((source_id >> 3) & 0x1FU);
    std::uint8_t func = static_cast<std::uint8_t>(source_id & 0x7U);
    DrhdUnit* u = find_drhd_for_device(segment, bus, dev, func);
    if (!u || !u->active || !u->has_ir || !u->irte_table_virt) return;

    std::size_t idx = static_cast<std::size_t>(irte_index);
    SpinlockGuard g(g_vtd_lock);
    clear_vtd_entry(*u, u->irte_table_virt[idx]);
    // Defer clearing irte_used_bitmap until qi_flush_sync(..., inv_iec=true) succeeds
    u->pending_free_irte_bitmap[idx / 64] |= (1ULL << (idx % 64));
    g_iec_flush_pending = true;
}

} // namespace

} // namespace oz::iommu::detail

namespace oz::iommu {

using namespace detail;

UniqueIrte UniqueIrte::allocate(std::uint16_t segment, std::uint16_t source_id,
                                std::uint8_t vector, std::uint8_t apic_id, bool trigger_level) {
    auto idx = allocate_irte_raw(segment, source_id, vector, apic_id, trigger_level);
    return idx ? UniqueIrte(segment, source_id, static_cast<int>(*idx)) : UniqueIrte{};
}

void UniqueIrte::reset() noexcept {
    if (index_ >= 0) {
        free_irte_raw(segment_, source_id_, static_cast<std::uint16_t>(index_));
        index_ = -1;
    }
}

void set_fault_callback(FaultCallbackFn cb) {
    g_fault_callback = cb;
}

void handle_fault_interrupt() {
    static std::uint64_t s_fault_log_count = 0;
    constexpr std::size_t MAX_DRAIN_ITERS = 64;
    constexpr std::size_t MAX_BATCH_FAULTS = 32;

    struct CollectedFault {
        std::uint64_t addr{0};
        std::uint16_t segment{0};
        std::uint16_t sid{0};
        std::uint8_t  reason{0};
        bool          is_read{false};
    };

    CollectedFault batch[MAX_BATCH_FAULTS]{};
    std::size_t batch_count = 0;
    bool qi_err = false;
    std::uint32_t err_fsts = 0;
    bool qi_err_in_drain = false;

    // Collect fault records and clear HW RW1C bits under g_vtd_lock (Rank 7 leaf).
    // Logging (Rank 7 Serial) and callbacks (Rank 2 IommuGroup) run strictly after unlock.
    {
        SpinlockGuard g(g_vtd_lock);
        for (std::size_t u_idx = 0; u_idx < g_drhd_count && !qi_err; ++u_idx) {
            DrhdUnit& u = g_drhds[u_idx];
            if (!u.active) continue;

            std::uint32_t pre_fsts = FstsReg::read(u);
            if (FstsReg::has_qi_error(pre_fsts)) {
                qi_err = true;
                err_fsts = pre_fsts;
                qi_err_in_drain = false;
                break;
            }

            std::size_t iter = 0;
            do {
                for (std::uint16_t i = 0; i < u.nfr_count; ++i) {
                    std::uintptr_t fr_off = static_cast<std::uintptr_t>(u.fro_offset) + static_cast<std::uintptr_t>(i) * 16ULL;
                    std::uint64_t hi = mmio_read64(u, fr_off + 8);
                    if ((hi & (1ULL << 63)) == 0) continue;

                    std::uint64_t lo = mmio_read64(u, fr_off);
                    if (batch_count < MAX_BATCH_FAULTS) {
                        batch[batch_count++] = CollectedFault{
                            .addr = lo & ~0xFFFULL,
                            .segment = u.segment,
                            .sid = static_cast<std::uint16_t>(hi & 0xFFFFULL),
                            .reason = static_cast<std::uint8_t>((hi >> 32) & 0xFFULL),
                            .is_read = (hi & (1ULL << 62)) != 0,
                        };
                    }

                    clear_fault_record_overflow(u, i);
                }

                std::uint32_t post_fsts = FstsReg::read(u);
                if (FstsReg::has_qi_error(post_fsts)) {
                    qi_err = true;
                    err_fsts = post_fsts;
                    qi_err_in_drain = true;
                    break;
                }
                FstsReg::clear_fault_rw1c(u, post_fsts);
                ++iter;
            } while (FstsReg::has_pending_fault(FstsReg::read(u)) && iter < MAX_DRAIN_ITERS);
        }
    }

    if (qi_err) {
        dprint(qi_err_in_drain
                   ? "[IOMMU] ERROR: QI error detected during fault drain FSTS=0x"
                   : "[IOMMU] ERROR: QI error detected in fault interrupt FSTS=0x");
        dprint_hex(err_fsts);
        dprint("\n\r");
        kernel_panic("IOMMU: QI error in fault interrupt");
    }

    for (std::size_t i = 0; i < batch_count; ++i) {
        const CollectedFault& f = batch[i];
        ++s_fault_log_count;
        if (s_fault_log_count <= 16 || (s_fault_log_count & 0x3FFULL) == 0) {
            dprint("[IOMMU FAULT] seg=");
            dprint_dec(f.segment);
            dprint(" sid=0x");
            dprint_hex(f.sid);
            dprint(" reason=0x");
            dprint_hex(f.reason);
            dprint(f.is_read ? " R" : " W");
            dprint(" addr=0x");
            dprint_hex(f.addr);
            dprint("\n\r");
        }
        if (g_fault_callback) {
            g_fault_callback(f.segment, f.sid, f.addr, f.reason, f.is_read);
        }
    }
}

#ifdef OZ_DEBUG
int test_iommu_internal_invariants() {
    // 1. Multiple DRHD: explicit scope match on inactive unit must NOT fall back to INCLUDE_PCI_ALL
    DrhdUnit units[2]{};
    units[0].active = false;
    units[0].segment = 0;
    units[0].scope_count = 1;
    units[0].scopes[0] = {1, 0, 0, 2, 0, 0, 0};

    units[1].active = true;
    units[1].include_pci_all = true;
    units[1].segment = 0;

    if (find_drhd_index_in(units, 2, 0, 0, 2, 0) != -1) return 1;
    if (find_drhd_index_in(units, 2, 0, 0, 3, 0) != 1) return 2;

    // 2. QI ring full check (16 bytes/entry => IQH >> 4)
    if (!is_qi_ring_full(0, 1ULL << 4)) return 3;
    if (is_qi_ring_full(0, 2ULL << 4)) return 4;
    if (!is_qi_ring_full(255, 0ULL)) return 5;
    if (is_qi_ring_full(254, 0ULL)) return 6;

    // 3. Deferred-free DID bitmap: idempotency, bounds, full-pool reclaim without silent drop
    std::uint64_t used_dids[DID_BITMAP_WORDS]{};
    std::uint64_t pending_dids[DID_BITMAP_WORDS]{};
    for (auto& w : used_dids) w = ~0ULL; // mark all DIDs (including reserved 0) used

    // Out-of-range and reserved DID 0 must be ignored
    did_bitmap_mark_pending(pending_dids, 0, MAX_DOMAINS);
    did_bitmap_mark_pending(pending_dids, MAX_DOMAINS, MAX_DOMAINS);
    if (did_bitmap_has_pending(pending_dids)) return 7;

    // Duplicate defer-free of the same DID is idempotent
    did_bitmap_mark_pending(pending_dids, 42, MAX_DOMAINS);
    did_bitmap_mark_pending(pending_dids, 42, MAX_DOMAINS);
    if (!did_bitmap_has_pending(pending_dids)) return 8;
    did_bitmap_reclaim_pending(used_dids, pending_dids);
    if (did_bitmap_has_pending(pending_dids)) return 9;
    if ((used_dids[0] & (1ULL << 42)) != 0 || (used_dids[0] & 1ULL) == 0) return 10;

    // Defer-free every usable DID plus extra duplicates (> MAX_DOMAINS calls total)
    for (auto& w : used_dids) w = ~0ULL;
    for (std::uint16_t did = 1; did < MAX_DOMAINS; ++did) {
        did_bitmap_mark_pending(pending_dids, did, MAX_DOMAINS);
    }
    did_bitmap_mark_pending(pending_dids, 1, MAX_DOMAINS);
    did_bitmap_mark_pending(pending_dids, MAX_DOMAINS - 1, MAX_DOMAINS);
    did_bitmap_reclaim_pending(used_dids, pending_dids);
    if (did_bitmap_has_pending(pending_dids)) return 11;
    if (used_dids[0] != 1ULL) return 12;
    for (std::size_t w = 1; w < DID_BITMAP_WORDS; ++w) {
        if (used_dids[w] != 0ULL) return 12;
    }

    // 4. DMAR Device Scope Type 3 (IOAPIC) lookup by EnumerationID
    DrhdUnit ioapic_units[2]{};
    ioapic_units[0].active = true;
    ioapic_units[0].has_ir = false;
    ioapic_units[0].segment = 0;
    ioapic_units[0].scope_count = 1;
    ioapic_units[0].scopes[0] = {3, 2, 0xF0, 0x1F, 0x07, 0, 0};

    ioapic_units[1].active = true;
    ioapic_units[1].has_ir = true;
    ioapic_units[1].segment = 0;
    ioapic_units[1].scope_count = 1;
    ioapic_units[1].scopes[0] = {3, 0, 0x00, 0x1E, 0x00, 0, 0};

    if (find_ioapic_source_id_in(ioapic_units, 2, 2).valid) return 13; // has_ir=false must be ignored
    IoApicSourceId found = find_ioapic_source_id_in(ioapic_units, 2, 0);
    if (!found.valid || found.segment != 0 || found.source_id != ((0x1EU << 3) | 0x0U)) return 14;
    if (find_drhd_index_in(ioapic_units, 2, 0, 0x00, 0x1E, 0x00) != 1) return 15;
    if (find_ioapic_source_id_in(ioapic_units, 2, 9).valid) return 16;

    return 0;
}
#endif

} // namespace oz::iommu
