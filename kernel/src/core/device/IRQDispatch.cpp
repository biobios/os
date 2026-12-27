#include "core/device/IRQDispatch.hpp"
#include "core/device/IRQHandler.hpp"
#include "core/cap/CapOperations.hpp"
#include "core/sched/CpuLocal.hpp"
#include "core/sched/Scheduler.hpp"
#include "core/KernelUtils.hpp"
#include "memory/Address.hpp"
#include "memory/FrameManager.hpp"
#include <atomic>
#include <memory>

namespace oz {

IRQHandler::~IRQHandler() {
    unregisterHandler();
    sched_cslot.reset();
    irq_notif_cslot.reset();
    virtual_sched.bound_notif_cslot.reset();
}

bool IRQHandler::setNotification(CapSlot* notif_slot, NotifMask mask) {
    DetachedCapSlot old_slot{};
    bool ok = true;
    {
        SpinlockGuard g_src(maybe_slot_lock(notif_slot), "irq_set_notif_slot");
        if (notif_slot && !notif_slot->is_null()) {
            auto src_ref = CapSlotRefOf<SendNotificationData>::try_from(notif_slot);
            if (!src_ref || !(*src_ref)->notification) {
                return false;
            }
            SpinlockGuard g(state_lock_);
            if (!irq_notif_cslot.is_null()) {
                SpinlockGuard g_old(
                    cdt_lock_for_slot(irq_notif_cslot.slot()), "irq_unbind_notif_cdt");
                irq_notif_cslot.detach_into(old_slot);
            }
            SpinlockGuard g_cdt(
                (*src_ref)->notification->cdt_lock(), "irq_bind_notif_cdt");
            irq_notif_cslot = SendNotificationData::create_bound_notif(*src_ref, mask);
            if (irq_notif_cslot.is_null()) {
                ok = false;
            }
        } else {
            SpinlockGuard g(state_lock_);
            if (!irq_notif_cslot.is_null()) {
                SpinlockGuard g_old(
                    cdt_lock_for_slot(irq_notif_cslot.slot()), "irq_unbind_notif_cdt");
                irq_notif_cslot.detach_into(old_slot);
            }
        }
    }
    old_slot.reset();
    return ok;
}

bool IRQHandler::setBudgetNotif(CapSlot* notif_slot, NotifMask mask) {
    DetachedCapSlot old_slot{};
    bool ok = true;
    {
        SpinlockGuard g_src(maybe_slot_lock(notif_slot), "irq_set_bnotif_slot");
        if (notif_slot && !notif_slot->is_null()) {
            auto src_ref = CapSlotRefOf<SendNotificationData>::try_from(notif_slot);
            if (!src_ref || !(*src_ref)->notification) {
                return false;
            }
            SpinlockGuard g(state_lock_);
            SpinlockGuard g_vs(virtual_sched.state_lock());
            if (!virtual_sched.bound_notif_cslot.is_null()) {
                SpinlockGuard g_old(
                    cdt_lock_for_slot(virtual_sched.bound_notif_cslot.slot()), "irq_unbind_bnotif_cdt");
                virtual_sched.bound_notif_cslot.detach_into(old_slot);
            }
            SpinlockGuard g_cdt(
                (*src_ref)->notification->cdt_lock(), "irq_bind_bnotif_cdt");
            virtual_sched.bound_notif_cslot = SendNotificationData::create_bound_notif(*src_ref, mask);
            if (virtual_sched.bound_notif_cslot.is_null()) {
                ok = false;
            }
        } else {
            SpinlockGuard g(state_lock_);
            SpinlockGuard g_vs(virtual_sched.state_lock());
            if (!virtual_sched.bound_notif_cslot.is_null()) {
                SpinlockGuard g_old(
                    cdt_lock_for_slot(virtual_sched.bound_notif_cslot.slot()), "irq_unbind_bnotif_cdt");
                virtual_sched.bound_notif_cslot.detach_into(old_slot);
            }
        }
    }
    old_slot.reset();
    return ok;
}

bool IRQHandler::bindSchedNode(CapSlot* sched_slot) {
    DetachedCapSlot old_slot{};
    bool ok = true;
    {
        SpinlockGuard g_src(maybe_slot_lock(sched_slot), "irq_bind_sched_slot");
        if (sched_slot && !sched_slot->is_null()) {
            auto src_ref = CapSlotRefOf<SchedNodeData>::try_from(sched_slot);
            if (!src_ref || !(*src_ref)->sched_node) {
                return false;
            }
            SpinlockGuard g(state_lock_);
            if (!sched_cslot.is_null()) {
                SpinlockGuard g_old(
                    cdt_lock_for_slot(sched_cslot.slot()), "irq_unbind_sched_cdt");
                sched_cslot.detach_into(old_slot);
            }
            SpinlockGuard g_cdt(
                (*src_ref)->sched_node->cdt_lock(), "irq_bind_sched_cdt");
            sched_cslot = SchedNodeData::create_bound_irq_sched(*src_ref, this);
            if (sched_cslot.is_null()) {
                ok = false;
            }
        } else {
            SpinlockGuard g(state_lock_);
            if (!sched_cslot.is_null()) {
                SpinlockGuard g_old(
                    cdt_lock_for_slot(sched_cslot.slot()), "irq_unbind_sched_cdt");
                sched_cslot.detach_into(old_slot);
            }
        }
    }
    old_slot.reset();
    return ok;
}

SchedNode* IRQHandler::unlink_irq_callee() {
    SchedNode* s = virtual_sched.callee_sched;
    if (!s) {
        return nullptr;
    }
    if (!virtual_sched.callee_cslot.is_null() || !s->caller_cslot.is_null()) {
        kernel_panic("IRQHandler::unlink_irq_callee: unexpected bound delegation cslot on V_IRQ -> S");
    }

    SchedNode* unlinked = virtual_sched.detachCalleeFromTree(domain.cartesian_root, domain.running_sched);
    domain.running_sched = &virtual_sched;
    return unlinked;
}

void IRQHandler::on_sched_cslot_released(IRQHandler* owner, SchedNode* target) {
    if (!owner || !target) {
        return;
    }
    if (!owner->is_domain_active() || owner->virtual_sched.get_callee() != target) {
        return;
    }

    Scheduler* sched = g_scheduler_ptr;
    if (!sched) {
        (void)owner->unlink_irq_callee();
        if (target->dispatch_state() == SchedNodeDispatchState::Ready) {
            target->signal_bound_notif();
        }
        return;
    }

    const bool is_current = (sched->currentDomain() == &owner->domain);
    if (is_current) {
        const std::uint64_t now = oz::x86_64::rdtsc();
        CpuLocal& cpu = get_cpu_local();
        Thread* charge_t = (cpu.current_thread && cpu.current_thread->last_switched_in != 0)
                               ? cpu.current_thread
                               : (owner->domain.running_sched ? owner->domain.running_sched->get_effective_thread() : nullptr);
        (void)sched->chargeAndPause(charge_t, now);
        Thread* next = sched->finishAndPopIrqDomain(&owner->domain, target);
        sched->setPendingDestructionDecision({next});
    } else {
        sched->finishPausedIrqDomain(&owner->domain, target);
    }
}

namespace irq {

// SMP classification:
// - g_percpu_handlers / g_dispatch_tables / g_percpu_cpu_count: allocated once at boot, post-boot read-only.
// - Per-entry pointers inside g_dispatch_tables[cpu][vec]: atomic CAS synchronized.
// - unblock_fn: post-boot read-only (set once during Kernel::initSyscallAndStubs()).
static IRQHandler* g_percpu_handlers = nullptr;
static std::atomic<IRQHandler*>* g_dispatch_tables = nullptr;
static std::uint32_t g_percpu_cpu_count = 0;
static void (*unblock_fn)(Thread*) = nullptr;

void initPerCpuHandlers(std::uint32_t cpu_count, oz::x86_64::FrameManager& fm) {
    if (g_percpu_handlers != nullptr) {
        kernel_panic("irq::initPerCpuHandlers: already initialized");
    }
    if (cpu_count == 0 || cpu_count > oz::x86_64::MAX_CPUS) {
        kernel_panic("irq::initPerCpuHandlers: invalid cpu_count");
    }

    const std::size_t total_entries =
        static_cast<std::size_t>(cpu_count) * USER_IRQ_VECTOR_COUNT;
    const std::size_t handlers_bytes = total_entries * sizeof(IRQHandler);
    const std::size_t handlers_pages = (handlers_bytes + 4095ULL) / 4096ULL;
    const std::size_t table_bytes = total_entries * sizeof(std::atomic<IRQHandler*>);
    const std::size_t table_pages = (table_bytes + 4095ULL) / 4096ULL;

    PageFrameDescriptor* h_pfd = fm.allocatePages(handlers_pages);
    PageFrameDescriptor* t_pfd = fm.allocatePages(table_pages);
    if (!h_pfd || !t_pfd) {
        kernel_panic("irq::initPerCpuHandlers: out of memory");
    }

    const PhysFrame h_phys = fm.getPhysicalAddress(h_pfd);
    const PhysFrame t_phys = fm.getPhysicalAddress(t_pfd);
    auto* handlers = phys_to_virt<IRQHandler>(h_phys);
    auto* tables = phys_to_virt<std::atomic<IRQHandler*>>(t_phys);
    __builtin_memset(handlers, 0, handlers_pages * 4096ULL);
    __builtin_memset(tables, 0, table_pages * 4096ULL);

    for (std::uint32_t c = 0; c < cpu_count; ++c) {
        for (std::size_t i = 0; i < USER_IRQ_VECTOR_COUNT; ++i) {
            const std::size_t idx = static_cast<std::size_t>(c) * USER_IRQ_VECTOR_COUNT + i;
            const auto vec = static_cast<std::uint8_t>(USER_IRQ_VECTOR_MIN + i);
            std::construct_at(&handlers[idx], c, vec);
            std::construct_at(&tables[idx], nullptr);
        }
    }

    g_percpu_handlers = handlers;
    g_dispatch_tables = tables;
    g_percpu_cpu_count = cpu_count;
}

std::uint32_t perCpuHandlerCount() noexcept {
    return g_percpu_cpu_count;
}

IRQHandler* getPerCpuHandler(std::uint32_t cpu_id, std::uint8_t vector) noexcept {
    if (!g_percpu_handlers || cpu_id >= g_percpu_cpu_count || !isValidUserVector(vector)) {
        return nullptr;
    }
    const std::size_t idx =
        static_cast<std::size_t>(cpu_id) * USER_IRQ_VECTOR_COUNT +
        static_cast<std::size_t>(vector - USER_IRQ_VECTOR_MIN);
    return &g_percpu_handlers[idx];
}

static std::atomic<IRQHandler*>* dispatchSlot(std::uint32_t cpu_id, std::uint8_t vector) noexcept {
    if (!g_dispatch_tables || cpu_id >= g_percpu_cpu_count || !isValidUserVector(vector)) {
        return nullptr;
    }
    const std::size_t idx =
        static_cast<std::size_t>(cpu_id) * USER_IRQ_VECTOR_COUNT +
        static_cast<std::size_t>(vector - USER_IRQ_VECTOR_MIN);
    return &g_dispatch_tables[idx];
}

bool registerHandler(std::uint32_t cpu_id, std::uint8_t vector, IRQHandler* handler) {
    if (!isValidUserVector(vector) || handler == nullptr) {
        return false;
    }
    auto* slot = dispatchSlot(cpu_id, vector);
    if (!slot) {
        return false;
    }
    IRQHandler* expected = nullptr;
    return slot->compare_exchange_strong(
        expected, handler, std::impl::memory_order::acq_rel, std::impl::memory_order::relaxed);
}

bool unregisterHandler(std::uint32_t cpu_id, std::uint8_t vector, IRQHandler* handler) {
    auto* slot = dispatchSlot(cpu_id, vector);
    if (!slot) {
        return false;
    }
    IRQHandler* expected = handler;
    return slot->compare_exchange_strong(
        expected, nullptr, std::impl::memory_order::acq_rel, std::impl::memory_order::relaxed);
}

IRQHandler* getHandler(std::uint32_t cpu_id, std::uint8_t vector) {
    auto* slot = dispatchSlot(cpu_id, vector);
    if (!slot) {
        return nullptr;
    }
    return slot->load(std::impl::memory_order::acquire);
}

bool registerHandler(std::uint8_t vector, IRQHandler* handler) {
    return registerHandler(get_cpu_local().cpu_id, vector, handler);
}

bool unregisterHandler(std::uint8_t vector, IRQHandler* handler) {
    return unregisterHandler(get_cpu_local().cpu_id, vector, handler);
}

IRQHandler* getHandler(std::uint8_t vector) {
    return getHandler(get_cpu_local().cpu_id, vector);
}

void setUnblockFn(void (*fn)(Thread*)) {
    unblock_fn = fn;
}

void (*getUnblockFn())(Thread*) {
    return unblock_fn;
}

} // namespace irq
} // namespace oz
