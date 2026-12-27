#include "core/mem/PageTableObject.hpp"
#include "core/mem/RamObject.hpp"
#include "core/mem/ShadowedPagingOps.hpp"
#include "core/cap/Capability.hpp"
#include <oz/SyscallNumbers.hpp>
#include "core/sched/CpuLocal.hpp"
#include "core/device/DeviceManager.hpp"
#include "core/device/PciDevice.hpp"
#include "core/Kernel.hpp"
#include "arch/x86_64/MmuOps.hpp"
#include <atomic>
#include <memory>

namespace oz {

namespace {

struct AtomicTlbShootdownStats {
    std::atomic<std::uint8_t>  last_kind{static_cast<std::uint8_t>(IpiKind::None)};
    std::atomic<std::uint8_t>  last_l4_count{0};
    std::atomic<std::uintptr_t> last_pml4{0};
    std::atomic<std::uintptr_t> last_va{0};
    std::atomic<std::uint64_t> last_target_cpus{0};
    std::atomic<std::uint64_t> fast_path_count{0};
    std::atomic<std::uint64_t> shared_fallback_count{0};
    std::atomic<std::uint64_t> skipped_inactive_count{0};
    std::atomic<std::uint64_t> inv_page_count{0};
    std::atomic<std::uint64_t> flush_context_count{0};
    std::atomic<std::uint64_t> flush_all_count{0};
};

std::atomic<std::uint32_t> g_inflight_frame_shootdowns{0};
AtomicTlbShootdownStats    g_tlb_stats{};

ByteSpinlockRef<LockClass::CdtRoot> cdt_lock_for_frame_owner(const FrameOwnerRef& owner) noexcept {
    if (owner.is_ram()) {
        return owner.ram()->children_root_ptr()->cdt_lock();
    }
    if (owner.is_device()) {
        return DeviceManager::instance().device_cdt_lock();
    }
    return boot_frame_cdt_root_ptr()->cdt_lock();
}

void record_shootdown_stat(IpiKind kind, PhysFrame pml4, std::uintptr_t va,
                           std::uint64_t cpus, std::uint8_t l4_count, bool shared) noexcept {
    g_tlb_stats.last_kind.store(static_cast<std::uint8_t>(kind), std::impl::memory_order::relaxed);
    g_tlb_stats.last_l4_count.store(l4_count, std::impl::memory_order::relaxed);
    g_tlb_stats.last_pml4.store(pml4.raw(), std::impl::memory_order::relaxed);
    g_tlb_stats.last_va.store(va, std::impl::memory_order::relaxed);
    g_tlb_stats.last_target_cpus.store(cpus, std::impl::memory_order::relaxed);
    if (shared) {
        g_tlb_stats.shared_fallback_count.fetch_add(1, std::impl::memory_order::relaxed);
    } else {
        g_tlb_stats.fast_path_count.fetch_add(1, std::impl::memory_order::relaxed);
    }
    switch (kind) {
        case IpiKind::TlbInvPage:
            g_tlb_stats.inv_page_count.fetch_add(1, std::impl::memory_order::relaxed);
            break;
        case IpiKind::TlbFlushContext:
            g_tlb_stats.flush_context_count.fetch_add(1, std::impl::memory_order::relaxed);
            break;
        case IpiKind::TlbFlushAll:
            g_tlb_stats.flush_all_count.fetch_add(1, std::impl::memory_order::relaxed);
            break;
        case IpiKind::None:
        case IpiKind::TlbEvictContext:
            break;
    }
}

bool contains_pt(const RefPtr<PageTableObject>* list, std::size_t count, const PageTableObject* pt) noexcept {
    for (std::size_t i = 0; i < count; ++i) {
        if (list[i].get() == pt) {
            return true;
        }
    }
    return false;
}

void perform_shared_dag_shootdown(const RefPtr<PageTableObject>& start_pt) noexcept {
    ASSERT_NO_LOCKS_HELD();
    constexpr std::size_t MAX_WORK = 32;
    RefPtr<PageTableObject> work[MAX_WORK]{};
    RefPtr<PageTableObject> l4_list[MAX_WORK]{};
    std::size_t work_count = 0;
    std::size_t l4_count = 0;
    bool overflow = false;
    bool missing_parent = false;

    work[work_count++] = start_pt;

    while (work_count > 0 && !overflow) {
        RefPtr<PageTableObject> cur = std::move(work[--work_count]);
        if (!cur) {
            continue;
        }
        if (cur->level() == 4) {
            if (!contains_pt(l4_list, l4_count, cur.get())) {
                if (l4_count >= MAX_WORK) {
                    overflow = true;
                    break;
                }
                l4_list[l4_count++] = std::move(cur);
            }
            continue;
        }

        std::size_t found_parents = 0;
        const std::uint32_t expected_maps = cur->map_count_debug();
        {
            SpinlockGuard g_cdt(cur->cdt_lock(), "pt_dag_walk_cdt");
            CdtHeader* root_hdr = cur->cdt_root_ptr()->cdt_header();
            CdtLink* link = cur->cdt_root_ptr()->first_child();
            while (link != nullptr) {
                if (link->is_pt_table_shadow()) {
                    auto* sh = reinterpret_cast<PageTableObject::TableShadow*>(link);
                    const std::size_t idx = sh->pt_shadow_index();
                    if (idx < PageTable::ENTRY_COUNT) {
                        PageTableObject* parent = PageTableObject::from_table_shadow(sh, idx);
                        RefPtr<PageTableObject> parent_ref = try_ref_from_this(parent);
                        if (parent_ref) {
                            ++found_parents;
                            if (parent_ref->level() == 4) {
                                if (!contains_pt(l4_list, l4_count, parent_ref.get())) {
                                    if (l4_count >= MAX_WORK) {
                                        overflow = true;
                                        break;
                                    }
                                    l4_list[l4_count++] = std::move(parent_ref);
                                }
                            } else if (!contains_pt(work, work_count, parent_ref.get())) {
                                if (work_count >= MAX_WORK) {
                                    overflow = true;
                                    break;
                                }
                                work[work_count++] = std::move(parent_ref);
                            }
                        }
                    }
                }

                // Stackless pre-order traversal of cur's CDT tree
                CdtLink* child = link->is_leaf_cdt_link()
                    ? nullptr
                    : reinterpret_cast<CdtNode*>(link)->first_child();
                if (child != nullptr) {
                    link = child;
                    continue;
                }
                while (link != nullptr && link->next_sibling() == nullptr) {
                    CdtHeader* p = link->resolve_parent();
                    if (p == nullptr || p == root_hdr) {
                        link = nullptr;
                        break;
                    }
                    link = reinterpret_cast<CdtLink*>(p);
                }
                if (link != nullptr) {
                    link = link->next_sibling();
                }
            }
        }
        if (overflow) {
            break;
        }
        if (found_parents == 0 && expected_maps > 0) {
            missing_parent = true;
            break;
        }
    }

    if (overflow || missing_parent) {
        const std::uint64_t all = online_cpu_mask();
        record_shootdown_stat(IpiKind::TlbFlushAll, PhysFrame::null(), 0, all, 0, /*shared=*/true);
        send_tlb_flush_all(all);
        return;
    }

    std::uint64_t union_cpus = 0;
    std::uint8_t active_l4_count = 0;
    PhysFrame last_pml4{};
    for (std::size_t i = 0; i < l4_count; ++i) {
        const std::uint64_t cpus = l4_list[i]->active_cpus();
        if (cpus == 0) {
            g_tlb_stats.skipped_inactive_count.fetch_add(1, std::impl::memory_order::relaxed);
            continue;
        }
        union_cpus |= cpus;
        last_pml4 = l4_list[i]->phys_addr();
        ++active_l4_count;
        send_tlb_flush_context(cpus, l4_list[i]->phys_addr());
    }
    if (active_l4_count > 0) {
        record_shootdown_stat(IpiKind::TlbFlushContext, last_pml4, 0,
                              union_cpus, active_l4_count, /*shared=*/true);
    }
}

void perform_tlb_shootdown(TlbShootdownHint& hint) noexcept {
    ASSERT_NO_LOCKS_HELD();
    if (hint.detached || !hint.owner_pt) {
        hint.parent_pt.reset();
        hint.owner_pt.reset();
        return;
    }

    // Ensure cleared PTE store is globally visible before sampling L4 active_cpus_
    std::atomic_thread_fence(std::impl::memory_order::seq_cst);

    const std::uint8_t owner_level = hint.owner_level;
    if (owner_level == 4) {
        const PhysFrame pml4 = hint.owner_pt->phys_addr();
        const std::uint64_t cpus = hint.owner_pt->active_cpus();
        hint.parent_pt.reset();
        hint.owner_pt.reset();
        if (cpus == 0) {
            g_tlb_stats.skipped_inactive_count.fetch_add(1, std::impl::memory_order::relaxed);
            return;
        }
        record_shootdown_stat(IpiKind::TlbFlushContext, pml4, 0, cpus, 1, /*shared=*/false);
        send_tlb_flush_context(cpus, pml4);
        return;
    }

    if (hint.shared) {
        RefPtr<PageTableObject> start = std::move(hint.owner_pt);
        hint.parent_pt.reset();
        perform_shared_dag_shootdown(start);
        return;
    }

    // Single-parent fast path: walk up at most 2 more hops (L2 -> L3 -> L4)
    std::uintptr_t va = static_cast<std::uintptr_t>(hint.entry_idx)
                        << (12u + 9u * static_cast<unsigned>(owner_level - 1u));
    RefPtr<PageTableObject> cur = std::move(hint.parent_pt);
    std::uint16_t cur_idx = hint.parent_idx;
    hint.owner_pt.reset();

    while (cur) {
        const std::uint8_t cur_level = cur->level();
        va |= static_cast<std::uintptr_t>(cur_idx)
              << (12u + 9u * static_cast<unsigned>(cur_level - 1u));
        if (cur_level == 4) {
            const PhysFrame pml4 = cur->phys_addr();
            const std::uint64_t cpus = cur->active_cpus();
            cur.reset();
            if (cpus == 0) {
                g_tlb_stats.skipped_inactive_count.fetch_add(1, std::impl::memory_order::relaxed);
                return;
            }
            if (owner_level == 1) {
                record_shootdown_stat(IpiKind::TlbInvPage, pml4, va, cpus, 1, /*shared=*/false);
                send_tlb_inv_page(cpus, pml4, va);
            } else {
                record_shootdown_stat(IpiKind::TlbFlushContext, pml4, 0, cpus, 1, /*shared=*/false);
                send_tlb_flush_context(cpus, pml4);
            }
            return;
        }

        // Hop to next parent under cur->state_lock() alone (no Rank 2 parent->child violation)
        TlbShootdownHint hop{};
        {
            SpinlockGuard g(cur->state_lock());
            cur->capture_shootdown_hint_locked(cur_idx, hop);
        }
        if (hop.detached) {
            return;
        }
        if (hop.shared) {
            perform_shared_dag_shootdown(cur);
            return;
        }
        cur_idx = hop.parent_idx;
        cur = std::move(hop.parent_pt);
    }
}

struct CpuTableShadowTraits {
    using Owner        = PageTableObject;
    using HwTable      = PageTable;
    using HwFlags      = PageFlags;
    using Shadow       = PageTableObject::TableShadow;
    using ShadowData   = RefPtr<PageTableObject>;
    using UnmapContext = TlbShootdownHint;

    static constexpr CapType     SHADOW_CAP_TYPE = CapType::PtTableShadow;
    static constexpr std::size_t ENTRY_COUNT     = PageTable::ENTRY_COUNT;

    static bool is_shadow_present(const Shadow& s) { return s.is_pt_table_shadow(); }
    static bool is_shadow_link(const CdtLink* link) { return link->is_pt_table_shadow(); }
    static Owner* owner_from_shadow_node(Shadow* node, std::size_t idx) {
        return PageTableObject::from_table_shadow(node, idx);
    }
    static HwTable* hw_from_owner(Owner* owner) { return owner->hw_table(); }
    static ByteSpinlockRef<LockClass::CdtRoot> cdt_lock_for_shadow_data(const ShadowData& data) noexcept {
        return data->cdt_lock();
    }
    static void hw_map_entry(HwTable* hw, std::size_t idx, PhysFrame target_phys, HwFlags flags) {
        (*hw)[idx].set(target_phys, flags);
    }
    static bool hw_unmap_entry(HwTable* hw, std::size_t idx) {
        if ((*hw)[idx].isPresent()) {
            (*hw)[idx].clear();
            return true;
        }
        return false;
    }
    static void prepare_unmap_locked(Owner* owner, std::size_t idx,
                                     const ShadowData& held_child,
                                     UnmapContext& ctx) noexcept {
        if (held_child) {
            SpinlockGuard g_child(held_child->state_lock());
            held_child->on_unmapped_from_parent_locked(owner, static_cast<std::uint16_t>(idx));
        }
        owner->capture_shootdown_hint_locked(idx, ctx);
    }
    static void after_unmap_unlocked(UnmapContext& ctx) noexcept {
        perform_tlb_shootdown(ctx);
    }
};

struct CpuFrameShadowTraits {
    using Owner        = PageTableObject;
    using HwTable      = PageTable;
    using HwFlags      = PageFlags;
    using Shadow       = PageTableObject::FrameShadow;
    using ShadowData   = FrameOwnerRef;
    using UnmapContext = TlbShootdownHint;

    static constexpr CapType     SHADOW_CAP_TYPE = CapType::PtFrameShadow;
    static constexpr std::size_t ENTRY_COUNT     = PageTable::ENTRY_COUNT;

    static bool is_shadow_present(const Shadow& s) { return s.is_pt_frame_shadow(); }
    static bool is_shadow_link(const CdtLink* link) { return link->is_pt_frame_shadow(); }
    static Owner* owner_from_shadow_node(Shadow* node, std::size_t idx) {
        return PageTableObject::from_frame_shadow(node, idx);
    }
    static HwTable* hw_from_owner(Owner* owner) { return owner->hw_table(); }
    static ByteSpinlockRef<LockClass::CdtRoot> cdt_lock_for_shadow_data(const ShadowData& data) noexcept {
        return cdt_lock_for_frame_owner(data);
    }
    static void hw_map_entry(HwTable* hw, std::size_t idx, PhysFrame target_phys, HwFlags flags) {
        (*hw)[idx].set(target_phys, flags);
    }
    static bool hw_unmap_entry(HwTable* hw, std::size_t idx) {
        if ((*hw)[idx].isPresent()) {
            begin_inflight_frame_shootdown();
            (*hw)[idx].clear();
            return true;
        }
        return false;
    }
    static void prepare_unmap_locked(Owner* owner, std::size_t idx,
                                     const ShadowData&,
                                     UnmapContext& ctx) noexcept {
        owner->capture_shootdown_hint_locked(idx, ctx);
    }
    static void after_unmap_unlocked(UnmapContext& ctx) noexcept {
        perform_tlb_shootdown(ctx);
        end_inflight_frame_shootdown();
    }
};

} // namespace

TlbShootdownStats get_tlb_shootdown_stats() noexcept {
    TlbShootdownStats out{};
    out.last_kind = static_cast<IpiKind>(g_tlb_stats.last_kind.load(std::impl::memory_order::relaxed));
    out.last_l4_count = g_tlb_stats.last_l4_count.load(std::impl::memory_order::relaxed);
    const std::uintptr_t raw_pml4 = g_tlb_stats.last_pml4.load(std::impl::memory_order::relaxed);
    out.last_pml4 = (raw_pml4 != 0) ? PhysFrame::from_raw_checked(raw_pml4) : PhysFrame::null();
    out.last_va = g_tlb_stats.last_va.load(std::impl::memory_order::relaxed);
    out.last_target_cpus = g_tlb_stats.last_target_cpus.load(std::impl::memory_order::relaxed);
    out.fast_path_count = g_tlb_stats.fast_path_count.load(std::impl::memory_order::relaxed);
    out.shared_fallback_count = g_tlb_stats.shared_fallback_count.load(std::impl::memory_order::relaxed);
    out.skipped_inactive_count = g_tlb_stats.skipped_inactive_count.load(std::impl::memory_order::relaxed);
    out.inv_page_count = g_tlb_stats.inv_page_count.load(std::impl::memory_order::relaxed);
    out.flush_context_count = g_tlb_stats.flush_context_count.load(std::impl::memory_order::relaxed);
    out.flush_all_count = g_tlb_stats.flush_all_count.load(std::impl::memory_order::relaxed);
    return out;
}

void reset_tlb_shootdown_stats() noexcept {
    g_tlb_stats.last_kind.store(static_cast<std::uint8_t>(IpiKind::None), std::impl::memory_order::relaxed);
    g_tlb_stats.last_l4_count.store(0, std::impl::memory_order::relaxed);
    g_tlb_stats.last_pml4.store(0, std::impl::memory_order::relaxed);
    g_tlb_stats.last_va.store(0, std::impl::memory_order::relaxed);
    g_tlb_stats.last_target_cpus.store(0, std::impl::memory_order::relaxed);
    g_tlb_stats.fast_path_count.store(0, std::impl::memory_order::relaxed);
    g_tlb_stats.shared_fallback_count.store(0, std::impl::memory_order::relaxed);
    g_tlb_stats.skipped_inactive_count.store(0, std::impl::memory_order::relaxed);
    g_tlb_stats.inv_page_count.store(0, std::impl::memory_order::relaxed);
    g_tlb_stats.flush_context_count.store(0, std::impl::memory_order::relaxed);
    g_tlb_stats.flush_all_count.store(0, std::impl::memory_order::relaxed);
}

void begin_inflight_frame_shootdown() noexcept {
    std::uint32_t prev = g_inflight_frame_shootdowns.fetch_add(1, std::impl::memory_order::acq_rel);
    if (prev == 0xFFFFFFFFu) {
        kernel_panic("g_inflight_frame_shootdowns overflow");
    }
}

void end_inflight_frame_shootdown() noexcept {
    std::uint32_t prev = g_inflight_frame_shootdowns.fetch_sub(1, std::impl::memory_order::release);
    if (prev == 0) {
        kernel_panic("g_inflight_frame_shootdowns underflow");
    }
}

std::uint32_t inflight_frame_shootdown_count() noexcept {
    return g_inflight_frame_shootdowns.load(std::impl::memory_order::acquire);
}

void PageTableObject::on_mapped_into_parent_locked(PageTableObject* parent, std::uint16_t idx) noexcept {
    if (map_count_ == 0xFFFFFFFFu) {
        kernel_panic("PageTableObject: map_count overflow");
    }
    if (map_count_ == 0) {
        parent_pt_ = parent;
        parent_idx_ = idx;
    } else if (map_count_ == 1) {
        // Transition to DAG shared state; cleared until map_count_ returns to 0
        parent_pt_ = nullptr;
        parent_idx_ = 0;
    }
    ++map_count_;
}

void PageTableObject::on_unmapped_from_parent_locked(PageTableObject*, std::uint16_t) noexcept {
    if (map_count_ == 0) {
        kernel_panic("PageTableObject: map_count underflow");
    }
    --map_count_;
    if (map_count_ == 0) {
        parent_pt_ = nullptr;
        parent_idx_ = 0;
    }
    // 2 -> 1 deliberately keeps parent_pt_ == nullptr (shared fallback) until 0 -> 1.
}

void PageTableObject::capture_shootdown_hint_locked(std::size_t idx, TlbShootdownHint& out) noexcept {
    if (get_ref_count() == 0) {
        out.detached = true;
        return;
    }
    out.owner_pt = ref_from_this(this);
    out.owner_level = level_;
    out.entry_idx = static_cast<std::uint16_t>(idx);
    if (level_ == 4) {
        return;
    }
    if (map_count_ == 0) {
        out.detached = true;
        return;
    }
    if (map_count_ == 1 && parent_pt_ != nullptr) {
        RefPtr<PageTableObject> p_ref = try_ref_from_this(parent_pt_);
        if (!p_ref) {
            out.detached = true;
            return;
        }
        out.parent_pt = std::move(p_ref);
        out.parent_idx = parent_idx_;
        return;
    }
    out.shared = true;
}

PageTableObject* PageTableObject::from_table_shadow(TableShadow* node, std::size_t idx) noexcept {
    TableShadow* base = node - idx;
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
    constexpr std::size_t off = __builtin_offsetof(PageTableObject, shadow_);
#pragma GCC diagnostic pop
    return std::launder(reinterpret_cast<PageTableObject*>(
        reinterpret_cast<std::uintptr_t>(base) - off));
}

PageTableObject* PageTableObject::from_frame_shadow(FrameShadow* node, std::size_t idx) noexcept {
    FrameShadow* base = node - idx;
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
    constexpr std::size_t off = __builtin_offsetof(PageTableObject, shadow_);
#pragma GCC diagnostic pop
    return std::launder(reinterpret_cast<PageTableObject*>(
        reinterpret_cast<std::uintptr_t>(base) - off));
}

void mark_tlb_flush_pending() {
    get_cpu_local().tlb_flush_pending = true;
}

void flush_tlb_if_pending() {
    CpuLocal& cpu = get_cpu_local();
    if (cpu.tlb_flush_pending) {
        arch::flush_current_tlb();
        cpu.tlb_flush_pending = false;
    }
}

PageTableObject::PageTableObject(PhysFrame hw_phys, std::uint8_t level)
    : ObjectHeader(KernelObjectKind::PageTableObject),
      hw_phys_(hw_phys),
      level_(level),
      state_lock_("pt_state", static_cast<std::uint8_t>(level <= 4 ? (4 - level) : 0)) {
    PageTable* hw = std::construct_at(phys_to_virt<PageTable>(hw_phys_));
    hw->clear();
    if (level_ == 1) {
        std::construct_at(&shadow_.frame_slots);
    } else {
        std::construct_at(&shadow_.table_slots);
        if (level_ == 4) {
            PageTable* master = getMasterPML4();
            if (master) {
                for (std::size_t i = 256; i < 512; ++i) {
                    (*hw)[i] = (*master)[i];
                }
            }
        }
    }
}

PageTableObject::~PageTableObject() {
    if (level_ == 4) {
        evict_pml4_from_cr3();
        if (active_cpus_.load(std::impl::memory_order::acquire) != 0) {
            kernel_panic("~PageTableObject: destroyed while active_cpus_ != 0");
        }
        PageTable* hw = hw_table();
        for (std::size_t i = 256; i < 512; ++i) {
            (*hw)[i].clear();
        }
    }
    if (level_ == 1) {
        std::destroy_at(&shadow_.frame_slots);
    } else {
        std::destroy_at(&shadow_.table_slots);
    }
    std::destroy_at(hw_table());
}

void PageTableObject::evict_pml4_from_cr3() {
    CpuLocal& self = get_cpu_local();
    if (self.active_vspace == this || arch::is_address_space_active(hw_phys_)) {
        switch_to_kernel_vspace();
        clear_cpu_active(self.cpu_id);
    }
    const std::uint64_t self_bit = (self.cpu_id < oz::x86_64::MAX_CPUS)
        ? (1ULL << self.cpu_id)
        : 0ULL;
    const std::uint64_t remote = active_cpus_.load(std::impl::memory_order::acquire) & ~self_bit;
    if (remote != 0) {
        send_tlb_evict_context(remote, hw_phys_);
    }
}

int PageTableObject::map_child_table(std::size_t idx, CapSlot* child_slot) {
    if (level_ == 1 || !child_slot) return SYS_ERR_INVALID;
    const auto* child = child_slot->as<PageTableData>();
    if (!child) return SYS_ERR_INVALID;

    auto* child_pt = child->self_pt.get();
    if (!child_pt || level_ != child_pt->level() + 1) return SYS_ERR_INVALID;

    std::size_t valid_idx = 0;
    if (!validate_index(idx, valid_idx)) return SYS_ERR_INVALID;

    // Intermediate page table entries stay Present | User | Writable (no NX propagation);
    // effective R/W/X/CacheDisable permissions are enforced solely at L1 leaf frames.
    PageFlags pflags = PageFlags::Present | PageFlags::User | PageFlags::Writable;

    SpinlockGuard g_pt(state_lock_);
    int rc = ShadowedPagingOps<CpuTableShadowTraits>::map_shadow_entry_locked(
        hw_table(), table_shadow_slots(), valid_idx,
        child_pt->phys_addr(), pflags, child_slot, child->self_pt);
    if (rc == 0) {
        // Rank 2 parent (lower sub_rank) -> child (higher sub_rank)
        SpinlockGuard g_child(child_pt->state_lock());
        child_pt->on_mapped_into_parent_locked(this, static_cast<std::uint16_t>(valid_idx));
    }
    return rc;
}

int PageTableObject::map_frame(std::size_t pt_idx, CapSlot* frame_slot, std::uint64_t page_offset, std::uint64_t req_flags) {
    std::size_t valid_idx = 0;
    if (level_ != 1 || !frame_slot || !validate_index(pt_idx, valid_idx)) return SYS_ERR_INVALID;
    if ((req_flags & ~(MapFrameFlags::WRITABLE | MapFrameFlags::EXECUTABLE | MapFrameFlags::NO_CACHE)) != 0) {
        return SYS_ERR_INVALID;
    }
    auto frame_opt = CapSlotRefOf<FrameData>::try_from(frame_slot);
    if (!frame_opt) return SYS_ERR_INVALID;
    auto frame = *frame_opt;
    if (!frame.has_right(ObjectRights::Memory::READ)) {
        return SYS_ERR_PERM;
    }
    if (page_offset >= frame->page_count) return SYS_ERR_INVALID;

    PageTable* hw = hw_table();
    FrameShadow* slots = frame_shadow_slots();

    if ((req_flags & MapFrameFlags::WRITABLE) && !frame.has_right(ObjectRights::Memory::WRITE)) {
        return SYS_ERR_PERM;
    }
    if ((req_flags & MapFrameFlags::EXECUTABLE) && !frame.has_right(ObjectRights::Memory::EXECUTE)) {
        return SYS_ERR_PERM;
    }
    if ((req_flags & MapFrameFlags::NO_CACHE) && !frame.has_right(ObjectRights::Memory::NOCACHE)) {
        return SYS_ERR_PERM;
    }

    PageFlags pflags = PageFlags::Present | PageFlags::User;
    if (req_flags & MapFrameFlags::WRITABLE) {
        pflags = pflags | PageFlags::Writable;
    }
    if (!(req_flags & MapFrameFlags::EXECUTABLE)) {
        pflags = pflags | PageFlags::NoExecute;
    }
    if ((frame->frame_flags & FRAME_FLAG_IS_DEVICE) ||
        !frame.has_right(ObjectRights::Memory::CACHED) ||
        (req_flags & MapFrameFlags::NO_CACHE)) {
        pflags = pflags | PageFlags::CacheDisable;
    }

    PhysFrame base_frame{};
    PhysFrame target_phys{};
    if (!PhysFrame::try_from_raw(frame->phys_base, base_frame) ||
        !base_frame.try_next(page_offset, target_phys)) {
        return SYS_ERR_INVALID;
    }

    FrameOwnerRef owner_ref = frame->owner_device
        ? FrameOwnerRef(frame->owner_device)
        : (frame->owner_ram ? FrameOwnerRef(frame->owner_ram) : FrameOwnerRef{});

    SpinlockGuard g_pt(state_lock_);
    return ShadowedPagingOps<CpuFrameShadowTraits>::map_shadow_entry_locked(
        hw, slots, valid_idx, target_phys, pflags, frame_slot, std::move(owner_ref));
}

int PageTableObject::unmap_entry(std::size_t idx) {
    std::size_t valid_idx = 0;
    if (!validate_index(idx, valid_idx)) return SYS_ERR_INVALID;
    if (level_ == 1) {
        return ShadowedPagingOps<CpuFrameShadowTraits>::unmap_shadow_entry(
            this, frame_shadow_slots(), valid_idx);
    }
    return ShadowedPagingOps<CpuTableShadowTraits>::unmap_shadow_entry(
        this, table_shadow_slots(), valid_idx);
}

void pt_table_shadow_release(CdtLink* link) {
    ShadowedPagingOps<CpuTableShadowTraits>::release_shadow_node(link);
}

void pt_frame_shadow_release(CdtLink* link) {
    ShadowedPagingOps<CpuFrameShadowTraits>::release_shadow_node(link);
}

} // namespace oz
