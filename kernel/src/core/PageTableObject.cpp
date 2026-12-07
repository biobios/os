#include "core/PageTableObject.hpp"
#include <oz/SyscallNumbers.hpp>
#include "core/Thread.hpp"
#include "core/Endpoint.hpp"
#include "core/Notification.hpp"
#include "core/IRQHandler.hpp"
#include "core/Kernel.hpp"
#include "hardware/x86_64.hpp"
#include "core/ExecutionContext.hpp"

namespace oz {

bool g_tlb_flush_pending = false;

void flush_tlb_if_pending() {
    if (g_tlb_flush_pending) {
        x86_64::writeCR3(x86_64::readCR3());
        g_tlb_flush_pending = false;
    }
}

PageTableObject::PageTableObject(std::uint8_t level, bool placement_backed)
    : KernelObject(level == 4 ? ObjectType::VSpace : ObjectType::PageTable, placement_backed),
      level_(level) {
    PageTable* hw = hw_table();
    hw->clear();
    if (level_ == 4) {
        PageTable* master = getMasterPML4();
        if (master) {
            for (std::size_t i = 256; i < 512; ++i) {
                (*hw)[i] = (*master)[i];
            }
        }
    }
    __builtin_memset(shadow_slots(), 0, 512 * sizeof(CdtNode));
}

PageTableObject::~PageTableObject() {
    if (level_ == 4) {
        evict_pml4_from_threads_and_cr3();
    }
    std::size_t limit = (level_ == 4) ? 256 : 512;
    CdtNode* shadows = shadow_slots();
    for (std::size_t i = 0; i < limit; ++i) {
        if (shadows[i].is_pt_shadow()) {
            cdt_remove_and_reparent(&shadows[i]);
        }
    }
    hw_table()->clear();
}

void PageTableObject::evict_pml4_from_threads_and_cr3() {
    std::uintptr_t my_phys = phys_addr();
    Thread* cur = Kernel::instance().getScheduler().getCurrentThread();
    for_each_registered_thread([my_phys, cur](Thread* t) {
        if (t && t->pml4_phys.get() == my_phys) {
            t->pml4_phys = PhysicalAddressProvider::nullPhysicalAddress<PageTable>();
            if (!t->is_dead()) {
                if (t->blocking_ep) {
                    if (t->state == ThreadState::BlockedOnRecv) {
                        t->blocking_ep->remove_recv_waiter(t);
                    } else if (t->state == ThreadState::BlockedOnCall) {
                        t->blocking_ep->remove_send_waiter(t);
                    }
                    t->blocking_ep = nullptr;
                }
                consume_or_release_recv_placeholder(t);
                remove_thread_from_all_notifications(t);
                for (std::size_t i = 0; i < 256; ++i) {
                    if (g_irq_handlers[i].inflight_handler == t) {
                        g_irq_handlers[i].inflight_handler = nullptr;
                    }
                }
                if (t != cur) {
                    t->state = ThreadState::Unconfigured;
                    teardown_call_chain_on_death(t, false);
                } else {
                    cleanup_ipc_send_slot(t);
                }
            }
        }
    });
    if ((x86_64::readCR3() & ~0xFFFULL) == (my_phys & ~0xFFFULL)) {
        Kernel::instance().getKernelSpace().activate();
    }
}

int PageTableObject::map_child_table(std::uint64_t idx, Capability* child_slot) {
    if (!child_slot) return static_cast<int>(SYS_ERR_INVALID);
    auto child = TypedCap<PageTableData>::from(child_slot);
    if (!child) return static_cast<int>(SYS_ERR_INVALID);

    auto* child_pt = child->self_pt;
    if (!child_pt || level_ != child_pt->level() + 1) return static_cast<int>(SYS_ERR_INVALID);
    if (level_ == 4 && idx >= 256) return static_cast<int>(SYS_ERR_INVALID);
    if (idx >= 512) return static_cast<int>(SYS_ERR_INVALID);

    PageTable* hw = hw_table();
    CdtNode* shadow = &shadow_slots()[idx];
    if ((*hw)[idx].isPresent() || shadow->is_pt_shadow()) {
        return static_cast<int>(SYS_ERR_BUSY);
    }

    // Intermediate page table entries stay Present | User | Writable (no NX propagation);
    // effective R/W/X/CacheDisable permissions are enforced solely at L1 leaf frames.
    PageFlags pflags = PageFlags::Present | PageFlags::User | PageFlags::Writable;

    child_pt->add_ref();
    (*hw)[idx].set(child_pt->phys_addr(), pflags);

    shadow->init_internal_node(NODE_FLAG_PT_SHADOW);
    cdt_insert_child(child_slot, shadow);

    return 0;
}

int PageTableObject::map_frame(std::uint64_t pt_idx, Capability* frame_slot, std::uint64_t page_offset, std::uint64_t req_flags) {
    if (level_ != 1 || pt_idx >= 512 || !frame_slot) return static_cast<int>(SYS_ERR_INVALID);
    auto frame = TypedCap<FrameData>::from(frame_slot);
    if (!frame) return static_cast<int>(SYS_ERR_INVALID);
    if (page_offset >= frame->page_count) return static_cast<int>(SYS_ERR_INVALID);

    PageTable* hw = hw_table();
    CdtNode* shadow = &shadow_slots()[pt_idx];
    if ((*hw)[pt_idx].isPresent() || shadow->is_pt_shadow()) {
        return static_cast<int>(SYS_ERR_BUSY);
    }

    if ((req_flags & MapFrameFlags::WRITABLE) && !frame_slot->has_rights(CapRights::WRITE)) {
        return static_cast<int>(SYS_ERR_PERM);
    }
    if ((req_flags & MapFrameFlags::EXECUTABLE) && !frame_slot->has_rights(CapRights::EXEC)) {
        return static_cast<int>(SYS_ERR_PERM);
    }
    if ((req_flags & MapFrameFlags::NO_CACHE) && !frame_slot->has_rights(CapRights::NOCACHE)) {
        return static_cast<int>(SYS_ERR_PERM);
    }

    PageFlags pflags = PageFlags::Present | PageFlags::User;
    if (req_flags & MapFrameFlags::WRITABLE) {
        pflags = pflags | PageFlags::Writable;
    }
    if (!(req_flags & MapFrameFlags::EXECUTABLE)) {
        pflags = pflags | PageFlags::NoExecute;
    }
    if ((frame->frame_flags & FRAME_FLAG_IS_DEVICE) ||
        !frame_slot->has_rights(CapRights::CACHED) ||
        (req_flags & MapFrameFlags::NO_CACHE)) {
        pflags = pflags | PageFlags::CacheDisable;
    }

    std::uintptr_t target_phys = frame->phys_base + page_offset * 4096ULL;
    (*hw)[pt_idx].set(target_phys, pflags);

    shadow->init_internal_node(NODE_FLAG_PT_SHADOW);
    cdt_insert_child(frame_slot, shadow);

    return 0;
}

int PageTableObject::unmap_entry(std::size_t idx) {
    if (idx >= 512 || (level_ == 4 && idx >= 256)) return static_cast<int>(SYS_ERR_INVALID);
    CdtNode* shadow = &shadow_slots()[idx];
    if (!shadow->is_pt_shadow()) {
        return static_cast<int>(SYS_ERR_INVALID);
    }
    cdt_remove_and_reparent(shadow);
    return 0;
}

void pt_shadow_release(CdtNode* node) {
    if (!node || !node->is_pt_shadow()) return;

    std::uintptr_t node_addr = reinterpret_cast<std::uintptr_t>(node);
    auto* parent_pt = reinterpret_cast<PageTableObject*>(node_addr & ~PageTableObject::BLOCK_MASK);
    std::size_t idx = static_cast<std::size_t>(node - parent_pt->shadow_slots());

    PageTable* hw = parent_pt->hw_table();
    PageTableObject* child_pt = nullptr;
    if (idx < 512 && (*hw)[idx].isPresent()) {
        if (parent_pt->level() > 1) {
            std::uintptr_t child_hw_phys = (*hw)[idx].getAddress();
            if (child_hw_phys != 0) {
                child_pt = reinterpret_cast<PageTableObject*>(
                    child_hw_phys + DIRECT_MAP_OFFSET - PageTableObject::HW_OFFSET);
            }
        }
        (*hw)[idx].clear();
        mark_tlb_flush_pending();
    }

    node->cdt_parent       = nullptr;
    node->cdt_next_child   = nullptr;
    node->cdt_next_sibling = nullptr;
    node->flags            = 0;

    if (child_pt) {
        child_pt->release();
    }
}

} // namespace oz
