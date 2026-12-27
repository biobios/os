#include "core/sched/Thread.hpp"
#include "core/sched/CpuLocal.hpp"
#include "core/cap/Capability.hpp"
#include "core/ipc/DeferredSignalList.hpp"
#include "core/ipc/Endpoint.hpp"
#include "core/ipc/Notification.hpp"
#include "core/sched/SchedNode.hpp"
#include "core/mem/PageTableObject.hpp"
#include "core/Kernel.hpp"
#include "core/sched/Scheduler.hpp"
#include "core/KernelUtils.hpp"
#include "arch/x86_64/CpuContext.hpp"
#include "arch/x86_64/MmuOps.hpp"
#include "hardware/x86_64.hpp"
#include "utils/utils.hpp"

namespace oz {

void unblock_thread_raw(Thread* t) {
    if (!t) return;
    if (!t->is_ipc_blocked()) return;
    t->state = ThreadState::Runnable;
}

void unblock_thread(Thread* t) {
    if (!t) return;
    SchedNodeNotifyTx tx(resolve_notify_sched_node(t->get_active_sched()));
    unblock_thread_raw(t);
}

Thread* get_current_context() {
    return get_cpu_local().current_thread;
}

Thread::Thread(std::uint64_t id)
    : ObjectHeader(KernelObjectKind::TCB), id(id), state(ThreadState::Runnable) {
    init_user_context(0, 0);
}

void promote_call_subchain(CallNode* new_root, DeferredSignalList* out_deferred) {
    if (!new_root) return;
    SchedNode* notify_s = new_root->own_sched;
    SchedNodeDispatchState before = notify_s ? notify_s->dispatch_state() : SchedNodeDispatchState::Unready;
    new_root->call_prev = nullptr;
    if (new_root->call_next == nullptr) {
        new_root->call_root = nullptr;
        new_root->call_leaf = nullptr;
    } else {
        CallNode* leaf = new_root;
        for (CallNode* p = new_root; p != nullptr; p = p->call_next) {
            p->call_root = new_root;
            p->call_leaf = nullptr;
            leaf = p;
        }
        new_root->call_leaf = leaf;
    }
    if (notify_s && before == SchedNodeDispatchState::Unready &&
        notify_s->dispatch_state() == SchedNodeDispatchState::Ready) {
        if (out_deferred) {
            SpinlockGuard g(notify_s->state_lock());
            notify_s->collect_bound_notif_locked(*out_deferred);
            wake_idle_cpu_for_root_sched(notify_s);
        } else {
            notify_s->signal_bound_notif();
        }
    }
}

std::int64_t cut_call_chain_after(CallNode* s, Thread* cur, DeferredSignalList* out_deferred) {
    if (!s || !s->call_next) {
        return SYS_ERR_INVALID_STATE;
    }

    Scheduler* sched = g_scheduler_ptr;
    SchedNode* b = get_call_chain_sched(s);
    Thread* leaf = (s->call_root && s->call_root->call_leaf)
                       ? as_thread(s->call_root->call_leaf)
                       : as_thread(find_call_leaf(s));

    bool self_leaf_handback = (cur != nullptr && cur == leaf &&
                               b != nullptr && sched != nullptr &&
                               sched->currentDomain()->running_sched == b);
    if (b != nullptr) {
        if (b->get_state() == SchedNodeState::WAIT_RETURN || b->is_frozen_root()) {
            return SYS_ERR_BUSY;
        }
        if (b->get_state() == SchedNodeState::RUNNING && !self_leaf_handback) {
            return SYS_ERR_BUSY;
        }
    }

    CallNode* child = s->call_next;
    CallNode* root = s->call_root;
    s->call_next = nullptr;
    if (s->call_prev == nullptr) {
        s->call_root = nullptr;
        s->call_leaf = nullptr;
    } else if (root) {
        root->call_leaf = s;
    }

    promote_call_subchain(child, out_deferred);

    return 0;
}

bool teardown_call_chain_on_death(Thread* t, bool set_pending_decision) {
    if (!t) return false;
    RefPtr<Thread> t_pin = (t->get_ref_count() > 0) ? ref_from_this(t) : RefPtr<Thread>{};
    bool needs_cleanup_t = !t->ipc_send_slot.is_null();
    auto cleanup_t_if_alive = [&]() {
        if (needs_cleanup_t) {
            cleanup_ipc_send_slot(t, /*allow_auto_revoke=*/false);
        }
    };
    consume_or_release_recv_placeholder(t);
    Scheduler* sched = g_scheduler_ptr;
    std::uint64_t now = oz::x86_64::rdtsc();
    bool handled_running_sched = false;

    // Step 1: Downstream children exist
    if (t->call_next != nullptr) {
        CallNode* child = t->call_next;
        SchedNode* call_b = get_call_chain_sched(t);
        Thread* leaf = (t->call_root && t->call_root->call_leaf)
                           ? as_thread(t->call_root->call_leaf)
                           : as_thread(find_call_leaf(t));
        t->call_next = nullptr;

        if (t->call_prev == nullptr) {
            // t was root of the call chain
            t->call_root = nullptr;
            t->call_leaf = nullptr;
            if (call_b) {
                LeafDetachResult res = sched
                    ? sched->detachAndUnwindLeafSchedNode(
                          call_b, leaf ? leaf : t, UnwindReason::Orphaned, now,
                          set_pending_decision)
                    : LeafDetachResult{};
                if (res.status == LeafDetachStatus::UnwoundCurrentDomain) {
                    handled_running_sched = true;
                }
            }
            if (t->own_sched == call_b) {
                t->own_sched = nullptr;
            }
        }
        promote_call_subchain(child);
    }

    // Step 2: Upstream caller exists
    if (t->call_prev != nullptr) {
        CallNode* caller_node = t->call_prev;
        CallNode* root_node = t->call_root;
        SchedNode* call_b = get_call_chain_sched(t);

        caller_node->call_next = nullptr;
        if (caller_node->call_prev == nullptr) {
            caller_node->call_root = nullptr;
            caller_node->call_leaf = nullptr;
        } else if (root_node) {
            root_node->call_leaf = caller_node;
        }
        t->call_prev = nullptr;
        t->call_root = nullptr;
        t->call_leaf = nullptr;

        Thread* caller = as_thread(caller_node);
        RefPtr<Thread> caller_pin =
            (caller && caller->get_ref_count() > 0) ? ref_from_this(caller) : RefPtr<Thread>{};
        SchedNodeNotifyTx call_tx(resolve_notify_sched_node(call_b));
        if (caller) {
            consume_or_release_recv_placeholder(caller);
            if (!caller->is_in_fault_ipc()) {
                set_ipc_status_only(caller, static_cast<std::uint64_t>(SYS_ERR_CANCELLED));
                oz::unblock_thread_raw(caller);
            } else {
                enter_blocked_on_fault_from_ipc_cancel(caller);
            }
        }
        call_tx.commit();

        LeafSchedNodeKind before_kind = sched ? sched->classifyLeafSchedNode(call_b) : LeafSchedNodeKind::NotLeaf;

        if (caller) {
            cleanup_ipc_send_slot(caller, /*allow_auto_revoke=*/false);
        }
        bool caller_alive = false;
        bool caller_pending_drain_with_upstream = false;
        if (caller) {
            if (caller_pin) {
                caller_alive = (caller->get_ref_count() > 1);
                if (!caller_alive) {
                    caller_pending_drain_with_upstream =
                        is_in_destruction_drain() && (caller->call_prev != nullptr);
                    caller_pin.reset();
                }
            } else {
                // caller->get_ref_count() == 0: already queued in dead list during drain
                caller_pending_drain_with_upstream =
                    is_in_destruction_drain() && (caller->call_prev != nullptr);
            }
        }
        LeafSchedNodeKind after_kind = sched ? sched->classifyLeafSchedNode(call_b) : LeafSchedNodeKind::NotLeaf;

        if (before_kind != LeafSchedNodeKind::NotLeaf && after_kind == LeafSchedNodeKind::NotLeaf) {
            if (before_kind == LeafSchedNodeKind::CurrentDomainRunning) {
                handled_running_sched = true;
            }
        } else if (after_kind != LeafSchedNodeKind::NotLeaf) {
            if (!caller_alive && !caller_pending_drain_with_upstream && call_b && call_b->get_effective_thread() != caller) {
                if (after_kind == LeafSchedNodeKind::CurrentDomainRunning) {
                    handled_running_sched = true;
                }
            } else {
                Thread* safe_caller = (caller_alive || caller_pending_drain_with_upstream) ? caller : nullptr;
                if (after_kind == LeafSchedNodeKind::CurrentDomainRunning &&
                    safe_caller && safe_caller->is_dispatchable()) {
                    handled_running_sched = true;
                    if (set_pending_decision && sched) {
                        CpuLocal& cpu = get_cpu_local();
                        if (t == cpu.current_thread && t->last_switched_in != 0) {
                            sched->chargeAndPause(t, now);
                        }
                        sched->setPendingDestructionDecision({safe_caller});
                    }
                } else if (!safe_caller || !safe_caller->is_dispatchable()) {
                    if (sched) {
                        LeafDetachResult res = sched->detachAndUnwindLeafSchedNode(
                            call_b, t,
                            safe_caller ? UnwindReason::Blocked : UnwindReason::Orphaned,
                            now,
                            set_pending_decision);
                        if (res.status == LeafDetachStatus::UnwoundCurrentDomain) {
                            handled_running_sched = true;
                        }
                    }
                }
            }
        }
    }

    cleanup_t_if_alive();
    return handled_running_sched;
}

Thread::~Thread() {
    if (this->own_sched != nullptr) {
        kernel_panic("Thread::~Thread: destroyed while own_sched != nullptr");
    }
    if (!own_sched_cslot.is_null()) {
        kernel_panic("Thread::~Thread: destroyed while own_sched_cslot still bound");
    }

    Scheduler* sched = g_scheduler_ptr;
    if (sched && sched->pendingDestructionDecision().next == this) {
        sched->setPendingDestructionDecision({});
    }

    CpuLocal& cpu = get_cpu_local();
    bool is_self = (cpu.current_thread == this);

    detach_ipc_wait_state();
    ipc_wait_cslot.reset();
    while (consume_or_release_recv_placeholder(this)) {}
    cleanup_ipc_send_slot(this, /*allow_auto_revoke=*/false);

    if (sched) {
        bool chain_handled = teardown_call_chain_on_death(this, true);
        if (!chain_handled) {
            SchedNode* b = this->get_active_sched();
            LeafDetachResult res = b
                ? sched->detachAndUnwindLeafSchedNode(
                      b, nullptr, UnwindReason::Orphaned, oz::x86_64::rdtsc(),
                      /*set_pending_decision=*/is_self)
                : LeafDetachResult{};
            if (res.status == LeafDetachStatus::NotLeaf && is_self &&
                sched->pendingDestructionDecision().next == nullptr) {
                sched->setPendingDestructionDecision({nullptr});
            }
        }
    }

    if (is_self) {
        cpu.current_thread = nullptr;
        cpu.current_trap_frame_end = 0;
        oz::arch::set_current_kernel_stack(0);
    }

    // 内部 CSlot 解放前にフォールトマスクをクリア
    this->fault_ep_mask = 0;
    ipc_wait_cslot.reset();
    fault_notif_cslot.reset();
    fault_ep_cslot.reset();
    vspace_cslot.reset();

    root_cslot.reset();
}

void Thread::on_vspace_cslot_released(Thread* t, PageTableObject* old_pt) {
    if (!t || !old_pt) return;
    PhysFrame my_phys = old_pt->phys_addr();
    CpuLocal& self = get_cpu_local();
    if (t == self.current_thread &&
        (self.active_vspace == old_pt || arch::is_address_space_active(my_phys))) {
        switch_to_kernel_vspace();
    }
    const std::uint64_t self_bit = (self.cpu_id < oz::x86_64::MAX_CPUS)
        ? (1ULL << self.cpu_id)
        : 0ULL;
    const std::uint64_t remote = old_pt->active_cpus() & ~self_bit;
    if (remote != 0) {
        send_tlb_evict_context(remote, my_phys);
    }
}

bool Thread::collect_fault_notif_locked(DeferredSignalList& out) const {
    const auto* cap = fault_notif_cslot.get();
    if (!cap || !cap->notification) {
        return false;
    }
    const NotifMask m{cap->mask[0], cap->mask[1]};
    if (m.non_zero()) {
        (void)out.push(cap->notification, m);
    }
    return true;
}

void Thread::log_unhandled_fault() const {
    char hexBuf[17];
    dprint("[Kernel] Unhandled user fault -> BlockedOnFault: TID=");
    dprint_dec(id);
    dprint(" vec=");
    dprint_dec(trap_frame.trap_num);
    dprint(" RIP=0x");
    oz::utils::to_hex(trap_frame.rip, hexBuf);
    dprint(hexBuf);
    dprint(" RSP=0x");
    oz::utils::to_hex(trap_frame.rsp, hexBuf);
    dprint(hexBuf);
    dprint(" err=0x");
    oz::utils::to_hex(trap_frame.error_code, hexBuf);
    dprint(hexBuf);
    if (trap_frame.trap_num == 14) {
        dprint(" CR2=0x");
        oz::utils::to_hex(fault_addr, hexBuf);
        dprint(hexBuf);
    }
    dprint("\n\r");
}

void Thread::signal_fault_notif() {
    DeferredSignalList deferred{};
    {
        SpinlockGuard g(state_lock_);
        (void)collect_fault_notif_locked(deferred);
    }
    deferred.flush();
}

void Thread::notify_or_log_fault() {
    DeferredSignalList deferred{};
    bool need_log = false;
    {
        SpinlockGuard g(state_lock_);
        if (!collect_fault_notif_locked(deferred)) {
            need_log = true;
        }
    }
    if (need_log) {
        log_unhandled_fault();
    } else {
        deferred.flush();
    }
}

void Thread::on_fault_ep_cslot_released(Thread* t, Endpoint* old_ep) {
    if (!t) return;
    if (!old_ep) {
        SpinlockGuard g_t(t->state_lock_);
        t->fault_ep_mask = 0;
        return;
    }
    DeferredSignalList deferred{};
    bool need_log = false;
    {
        SpinlockGuard g_ep(old_ep->state_lock());
        SpinlockGuard g_t(t->state_lock_);
        t->fault_ep_mask = 0;
        if (t->state == ThreadState::BlockedOnCall && t->blocking_ep == old_ep &&
            t->is_in_fault_ipc()) {
            old_ep->remove_send_waiter_locked(t);
            t->blocking_ep = nullptr;
            enter_blocked_on_fault_locked(t, deferred, need_log);
        }
    }
    if (need_log) {
        t->log_unhandled_fault();
    } else {
        deferred.flush();
    }
}

void Thread::detach_own_sched_binding() {
    RefPtr<Thread> self_pin = ref_from_this(this);
    RefPtr<SchedNode> sched_pin{};
    {
        SpinlockGuard g_t(state_lock_);
        SchedNode* old_sched = own_sched ? own_sched : get_bound_own_sched();
        if (old_sched && old_sched->get_ref_count() > 0) {
            sched_pin = ref_from_this(old_sched);
        }
    }

    DetachedCapSlot old_own_cslot{};
    DetachedCapSlot old_tcb_cslot{};
    if (sched_pin) {
        const std::uint32_t target_cpu = find_active_cpu_for_sched(sched_pin.get());
        RemoteCpuStopGuard g_exec(target_cpu);
        SpinlockGuard g_s(sched_pin->state_lock());
        SpinlockGuard g_t(state_lock_);
        own_sched = nullptr;
        if (!own_sched_cslot.is_null()) {
            SpinlockGuard g_cdt(
                cdt_lock_for_slot(own_sched_cslot.slot()),
                "tcb_detach_own_sched_cdt");
            own_sched_cslot.detach_into(old_own_cslot);
        }
        if (sched_pin->get_bound_tcb() == this && !sched_pin->tcb_cslot.is_null()) {
            SpinlockGuard g_cdt(
                cdt_lock_for_slot(sched_pin->tcb_cslot.slot()),
                "sched_detach_tcb_cdt");
            sched_pin->tcb_cslot.detach_into(old_tcb_cslot);
        }
    } else {
        SpinlockGuard g_t(state_lock_);
        own_sched = nullptr;
        if (!own_sched_cslot.is_null()) {
            SpinlockGuard g_cdt(
                cdt_lock_for_slot(own_sched_cslot.slot()),
                "tcb_detach_own_sched_cdt");
            own_sched_cslot.detach_into(old_own_cslot);
        }
    }
    old_own_cslot.reset();
    old_tcb_cslot.reset();
}

void Thread::on_own_sched_cslot_released(Thread* t, SchedNode* old_sched) {
    on_own_sched_binding_released(t, old_sched);
}

void Thread::on_own_sched_binding_released(Thread* t, SchedNode* old_sched) {
    if (!t || !old_sched) return;

    RefPtr<Thread> thread_pin = ref_from_this(t);
    RefPtr<SchedNode> sched_pin = ref_from_this(old_sched);

    DetachedCapSlot old_own_cslot{};
    DetachedCapSlot old_tcb_cslot{};
    Thread* effective_t = nullptr;
    bool was_running = false;
    {
        const std::uint32_t target_cpu = find_active_cpu_for_sched(old_sched);
        RemoteCpuStopGuard g_exec(target_cpu);
        SpinlockGuard g_s(old_sched->state_lock());
        SpinlockGuard g_t(t->state_lock_);
        if (t->own_sched != old_sched) {
            return;
        }
        effective_t = t->get_call_leaf();
        t->own_sched = nullptr;
        if (t->get_bound_own_sched() == old_sched && !t->own_sched_cslot.is_null()) {
            SpinlockGuard g_cdt(
                cdt_lock_for_slot(t->own_sched_cslot.slot()),
                "tcb_rel_own_sched_cdt");
            t->own_sched_cslot.detach_into(old_own_cslot);
        }
        if (old_sched->get_bound_tcb() == t && !old_sched->tcb_cslot.is_null()) {
            SpinlockGuard g_cdt(
                cdt_lock_for_slot(old_sched->tcb_cslot.slot()),
                "sched_rel_tcb_cdt");
            old_sched->tcb_cslot.detach_into(old_tcb_cslot);
        }
        was_running = (old_sched->get_state() == SchedNodeState::RUNNING);
    }

    old_own_cslot.reset();
    old_tcb_cslot.reset();

    if (was_running) {
        Scheduler& sched = Kernel::instance().getScheduler();
        (void)sched.detachAndUnwindLeafSchedNode(
            old_sched, effective_t, UnwindReason::Orphaned, oz::x86_64::rdtsc(),
            /*set_pending_decision=*/true);
    }
}

namespace {

bool cancel_ipc_two_phase(Thread* self, bool raw, bool allow_auto_revoke) {
    if (!self) return false;
    constexpr std::size_t MAX_RELOCK_ATTEMPTS = 8;

    for (std::size_t attempt = 0; attempt < MAX_RELOCK_ATTEMPTS; ++attempt) {
        RefPtr<Endpoint> ep_pin{};
        RefPtr<Notification> notif_pin{};
        bool was_notif = false;

        // Phase 1 (R5): inspect wait state and pin blocking EP/Notification
        {
            SpinlockGuard g_t(self->state_lock());
            if (!self->is_ipc_blocked()) {
                return false;
            }
            if (self->blocking_ep && self->blocking_ep->get_ref_count() > 0) {
                ep_pin = ref_from_this(self->blocking_ep);
            } else if (self->blocking_notif && self->blocking_notif->get_ref_count() > 0) {
                notif_pin = ref_from_this(self->blocking_notif);
            }
        }

        // Phase 2 (R2/R3 -> R5 -> R6): re-verify wait state and detach into outer DetachedCapSlots
        DetachedCapSlot old_wait_cslot{};
        DetachedCapSlot old_ph{};
        DeferredSignalList deferred{};
        bool need_log = false;
        bool detached = false;
        bool retry = false;

        if (ep_pin) {
            SpinlockGuard g_ep(ep_pin->state_lock());
            SpinlockGuard g_t(self->state_lock());
            if (!self->is_ipc_blocked()) {
                return false;
            }
            if (self->blocking_ep != ep_pin.get()) {
                retry = true;
            } else {
                was_notif = (self->state == ThreadState::BlockedOnNotif);
                if (self->state == ThreadState::BlockedOnRecv) {
                    ep_pin->remove_recv_waiter_locked(self);
                } else if (self->state == ThreadState::BlockedOnCall) {
                    ep_pin->remove_send_waiter_locked(self);
                }
                self->blocking_ep = nullptr;
                if (!self->ipc_wait_cslot.is_null()) {
                    SpinlockGuard g_cdt(
                        ep_pin->cdt_lock(), "tcb_cancel_ep_wait_cdt");
                    self->ipc_wait_cslot.detach_into(old_wait_cslot);
                }
                (void)consume_or_release_recv_placeholder_locked_tcb(self, old_ph);
                if (was_notif) {
                    set_invocation_result_words(self, static_cast<std::uint64_t>(SYS_ERR_CANCELLED), 0, 0);
                } else {
                    complete_ipc_cancel_status_locked(self, deferred, need_log, static_cast<int>(SYS_ERR_CANCELLED));
                }
                oz::unblock_thread_raw(self);
                detached = true;
            }
        } else if (notif_pin) {
            SpinlockGuard g_n(notif_pin->state_lock());
            SpinlockGuard g_t(self->state_lock());
            if (!self->is_ipc_blocked()) {
                return false;
            }
            if (self->blocking_notif != notif_pin.get()) {
                retry = true;
            } else {
                was_notif = (self->state == ThreadState::BlockedOnNotif);
                notif_pin->remove_waiter_locked(self);
                self->blocking_notif = nullptr;
                if (!self->ipc_wait_cslot.is_null()) {
                    SpinlockGuard g_cdt(
                        notif_pin->cdt_lock(), "tcb_cancel_notif_wait_cdt");
                    self->ipc_wait_cslot.detach_into(old_wait_cslot);
                }
                (void)consume_or_release_recv_placeholder_locked_tcb(self, old_ph);
                if (was_notif) {
                    set_invocation_result_words(self, static_cast<std::uint64_t>(SYS_ERR_CANCELLED), 0, 0);
                } else {
                    complete_ipc_cancel_status_locked(self, deferred, need_log, static_cast<int>(SYS_ERR_CANCELLED));
                }
                oz::unblock_thread_raw(self);
                detached = true;
            }
        } else {
            SpinlockGuard g_t(self->state_lock());
            if (!self->is_ipc_blocked()) {
                return false;
            }
            if (self->blocking_ep != nullptr || self->blocking_notif != nullptr) {
                retry = true;
            } else {
                was_notif = (self->state == ThreadState::BlockedOnNotif);
                if (!self->ipc_wait_cslot.is_null()) {
                    SpinlockGuard g_cdt(
                        cdt_lock_for_slot(self->ipc_wait_cslot),
                        "tcb_cancel_wait_cdt");
                    self->ipc_wait_cslot.detach_into(old_wait_cslot);
                }
                (void)consume_or_release_recv_placeholder_locked_tcb(self, old_ph);
                if (was_notif) {
                    set_invocation_result_words(self, static_cast<std::uint64_t>(SYS_ERR_CANCELLED), 0, 0);
                } else {
                    complete_ipc_cancel_status_locked(self, deferred, need_log, static_cast<int>(SYS_ERR_CANCELLED));
                }
                oz::unblock_thread_raw(self);
                detached = true;
            }
        }

        if (retry) {
            continue;
        }
        if (!detached) {
            return false;
        }

        old_wait_cslot.reset();
        old_ph.reset();
        cleanup_ipc_send_slot(self, allow_auto_revoke);

        if (!raw) {
            RefPtr<SchedNode> active_pin{};
            {
                SpinlockGuard g_t(self->state_lock());
                SchedNode* active_s = self->get_active_sched();
                if (active_s && active_s->get_ref_count() > 0) {
                    active_pin = ref_from_this(active_s);
                }
            }
            if (active_pin) {
                SchedNode* notify_target = resolve_notify_sched_node(active_pin.get());
                if (notify_target && notify_target->get_ref_count() > 0) {
                    RefPtr<SchedNode> target_pin = ref_from_this(notify_target);
                    bool notify_ready = false;
                    {
                        SpinlockGuard g_s(target_pin->state_lock());
                        if (target_pin->dispatch_state() == SchedNodeDispatchState::Ready) {
                            target_pin->collect_bound_notif_locked(deferred);
                            notify_ready = true;
                        }
                    }
                    if (notify_ready) {
                        wake_idle_cpu_for_root_sched(target_pin.get());
                    }
                }
            }
        }

        if (need_log) {
            self->log_unhandled_fault();
        }
        deferred.flush();
        return true;
    }

    kernel_panic("Thread::cancel_ipc: exceeded relock retry limit");
}

} // namespace

bool Thread::detach_ipc_wait_state() {
    constexpr std::size_t MAX_RELOCK_ATTEMPTS = 8;
    for (std::size_t attempt = 0; attempt < MAX_RELOCK_ATTEMPTS; ++attempt) {
        RefPtr<Endpoint> ep_pin{};
        RefPtr<Notification> notif_pin{};
        {
            SpinlockGuard g_t(state_lock_);
            if (!is_ipc_blocked()) {
                return false;
            }
            if (blocking_ep && blocking_ep->get_ref_count() > 0) {
                ep_pin = ref_from_this(blocking_ep);
            } else if (blocking_notif && blocking_notif->get_ref_count() > 0) {
                notif_pin = ref_from_this(blocking_notif);
            }
        }

        DetachedCapSlot old_wait_cslot{};
        DetachedCapSlot old_ph{};
        bool retry = false;

        if (ep_pin) {
            SpinlockGuard g_ep(ep_pin->state_lock());
            SpinlockGuard g_t(state_lock_);
            if (!is_ipc_blocked()) return false;
            if (blocking_ep != ep_pin.get()) {
                retry = true;
            } else {
                if (state == ThreadState::BlockedOnRecv) {
                    ep_pin->remove_recv_waiter_locked(this);
                } else if (state == ThreadState::BlockedOnCall) {
                    ep_pin->remove_send_waiter_locked(this);
                }
                blocking_ep = nullptr;
                if (!ipc_wait_cslot.is_null()) {
                    SpinlockGuard g_cdt(
                        ep_pin->cdt_lock(), "tcb_detach_ep_wait_cdt");
                    ipc_wait_cslot.detach_into(old_wait_cslot);
                }
                (void)consume_or_release_recv_placeholder_locked_tcb(this, old_ph);
            }
        } else if (notif_pin) {
            SpinlockGuard g_n(notif_pin->state_lock());
            SpinlockGuard g_t(state_lock_);
            if (!is_ipc_blocked()) return false;
            if (blocking_notif != notif_pin.get()) {
                retry = true;
            } else {
                notif_pin->remove_waiter_locked(this);
                blocking_notif = nullptr;
                if (!ipc_wait_cslot.is_null()) {
                    SpinlockGuard g_cdt(
                        notif_pin->cdt_lock(), "tcb_detach_notif_wait_cdt");
                    ipc_wait_cslot.detach_into(old_wait_cslot);
                }
                (void)consume_or_release_recv_placeholder_locked_tcb(this, old_ph);
            }
        } else {
            SpinlockGuard g_t(state_lock_);
            if (!is_ipc_blocked()) return false;
            if (blocking_ep != nullptr || blocking_notif != nullptr) {
                retry = true;
            } else {
                if (!ipc_wait_cslot.is_null()) {
                    SpinlockGuard g_cdt(
                        cdt_lock_for_slot(ipc_wait_cslot),
                        "tcb_detach_wait_cdt");
                    ipc_wait_cslot.detach_into(old_wait_cslot);
                }
                (void)consume_or_release_recv_placeholder_locked_tcb(this, old_ph);
            }
        }

        if (retry) {
            continue;
        }
        old_wait_cslot.reset();
        old_ph.reset();
        return true;
    }
    kernel_panic("Thread::detach_ipc_wait_state: exceeded relock retry limit");
}

bool Thread::cancel_ipc_raw() {
    return cancel_ipc_two_phase(this, /*raw=*/true, /*allow_auto_revoke=*/false);
}

bool Thread::cancel_ipc(bool allow_auto_revoke) {
    return cancel_ipc_two_phase(this, /*raw=*/false, allow_auto_revoke);
}

} // namespace oz
