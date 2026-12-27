#pragma once

#include "tests/lifecycle/LifecycleTestSupport.hpp"
#include "core/cap/Capability.hpp"
#include "core/cap/CapOperations.hpp"
#include "core/mem/PageTableObject.hpp"
#include "core/mem/IOPageTableObject.hpp"
#include "core/mem/RamObject.hpp"
#include "core/device/DeviceManager.hpp"
#include "core/device/IRQDispatch.hpp"
#include "core/ipc/Endpoint.hpp"
#include "core/ipc/Notification.hpp"
#include "core/sched/Thread.hpp"
#include "core/sched/Scheduler.hpp"
#include "hardware/IOMMU.hpp"
#include "hardware/x86_64.hpp"
#include "memory/IFrameManager.hpp"
#include "utils/ScopeExit.hpp"
#include "utils/Spinlock.hpp"
#include "utils/Unaligned.hpp"
#include "utils/utils.hpp"
#include <oz/Result.hpp>
#include <bit>
#include <cstdint>
// ozlib's <bits/exception_helper.hpp> leaves msg unused under -fno-exceptions
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include <optional>
#pragma GCC diagnostic pop

namespace oz {

[[gnu::noinline]] inline LifecycleTestResult test_sched_node_lifecycle(RamObject* test_ram) {
    constexpr const char* suite_name = "sched_node";

    // -------------------------------------------------------------------------
    // Test 17: SchedNode mutual Cap delegation link (Issue 0136)
    // -------------------------------------------------------------------------
    {
        // 17a. Deleting all user Caps to frozen root A does NOT release B or trigger Ready notif
        test_ram->reset();
        {
            RefPtr<SchedNode> sa_ref = test_ram->retype_sched_node();
            RefPtr<SchedNode> sb_ref = test_ram->retype_sched_node();
            RefPtr<Thread> tb_ref = test_ram->retype_tcb();
            RefPtr<Notification> nb_ref = test_ram->retype_notification();
            LC_CHECK_FALSE(!sa_ref || !sb_ref || !tb_ref || !nb_ref);

            SchedNode* sa = sa_ref.get();
            SchedNode* sb = sb_ref.get();
            Notification* nb = nb_ref.get();
            sa->remaining_us = 10000;
            sb->remaining_us = 20000;
            tb_ref->state = ThreadState::Runnable;

            CapSlot cap_a = CapSlot::create<SchedNodeData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(sa_ref));
            CapSlot cap_b = CapSlot::create<SchedNodeData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(sb_ref));
            auto cap_b_link = cap_b.derive();
            LC_CHECK_FALSE(!cap_b_link);
            CapSlot cap_tb = CapSlot::create<TcbData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(tb_ref));
            CapSlot cap_nb = CapSlot::create<SendNotificationData>(
                test_ram->children_root_ptr(), CapRights::ALL, nb_ref, 0x1360ULL, 0ULL);

            auto a_r = CapSlotRefOf<SchedNodeData>::try_from(cap_a);
            auto b_r = CapSlotRefOf<SchedNodeData>::try_from(cap_b);
            auto bl_r = CapSlotRefOf<SchedNodeData>::try_from(*cap_b_link);
            auto tb_r = CapSlotRefOf<TcbData>::try_from(cap_tb);
            auto nb_r = CapSlotRefOf<SendNotificationData>::try_from(cap_nb);
            LC_CHECK_FALSE(!a_r || !b_r || !bl_r || !tb_r || !nb_r);

            sb->bound_notif_cslot = SendNotificationData::create_bound_notif(*nb_r, NotifMask{0x1360ULL, 0});
            Thread* tb = cap_tb.as<TcbData>()->tcb.get();
            tb->own_sched = sb;
            tb->own_sched_cslot = SchedNodeData::create_bound_own_sched(*b_r, tb);
            sb->tcb_cslot = TcbData::create_bound_sched_tcb(*tb_r, sb);

            sa->callee_cslot = SchedNodeData::create_bound_callee_sched(*bl_r, sa);
            sb->caller_cslot = SchedNodeData::create_bound_caller_sched(*a_r, sb);
            sa->attach_prelinked_callee(sb);
            (void)nb->poll(); // drain any pre-link signal

            // Delete A's only user Cap -> A stays alive via sb->caller_cslot; B stays in chain
            cap_a.reset();
            LC_CHECK_FALSE(sa->get_ref_count() != 1);
            LC_CHECK_FALSE(sb->get_state() != SchedNodeState::RUNNING || sb->get_caller() != sa ||
                sb->caller_cslot.is_null() || sa->get_callee() != sb);
            LC_CHECK_FALSE(nb->poll().non_zero());

            // Revoke B's link Cap -> breaks A <-> B, transitions B to WAIT_START, fires Ready notif
            cap_b_link->revoke_children();
            LC_CHECK_FALSE(sb->get_state() != SchedNodeState::WAIT_START || sb->get_caller() != nullptr ||
                !sb->caller_cslot.is_null() || !sa->callee_cslot.is_null());
            LC_CHECK_FALSE(nb->poll().lo != 0x1360ULL);

            cap_nb.reset();
            cap_tb.reset();
            cap_b_link->reset();
            cap_b.reset();
            nb_ref.reset();
            test_ram->reset();
            LC_CHECK_FALSE(test_ram->remaining_bytes() != test_ram->total_bytes());
        }

        // 17b. Bidirectional Revoke via derived children (A_orig / B_orig) & middle-node revoke on F -> B -> C
        test_ram->reset();
        {
            for (int dir = 0; dir < 2; ++dir) {
                RefPtr<SchedNode> sa_ref = test_ram->retype_sched_node();
                RefPtr<SchedNode> sb_ref = test_ram->retype_sched_node();
                RefPtr<Thread> tb_ref = test_ram->retype_tcb();
                RefPtr<Notification> na_ref = test_ram->retype_notification();
                RefPtr<Notification> nb_ref = test_ram->retype_notification();
                LC_CHECK_FALSE(!sa_ref || !sb_ref || !tb_ref || !na_ref || !nb_ref);

                SchedNode* sa = sa_ref.get();
                SchedNode* sb = sb_ref.get();
                Notification* na = na_ref.get();
                Notification* nb = nb_ref.get();
                sa->remaining_us = 10000;
                sb->remaining_us = 20000;
                tb_ref->state = ThreadState::Runnable;

                CapSlot cap_a_orig = CapSlot::create<SchedNodeData>(
                    test_ram->children_root_ptr(), CapRights::ALL, std::move(sa_ref));
                CapSlot cap_b_orig = CapSlot::create<SchedNodeData>(
                    test_ram->children_root_ptr(), CapRights::ALL, std::move(sb_ref));
                auto cap_a_child = cap_a_orig.derive();
                auto cap_b_child = cap_b_orig.derive();
                auto cap_b_tcb = cap_b_orig.derive();
                LC_CHECK_FALSE(!cap_a_child || !cap_b_child || !cap_b_tcb);

                CapSlot cap_tb = CapSlot::create<TcbData>(
                    test_ram->children_root_ptr(), CapRights::ALL, std::move(tb_ref));
                CapSlot cap_na = CapSlot::create<SendNotificationData>(
                    test_ram->children_root_ptr(), CapRights::ALL, na_ref, 0x11ULL, 0ULL);
                CapSlot cap_nb = CapSlot::create<SendNotificationData>(
                    test_ram->children_root_ptr(), CapRights::ALL, nb_ref, 0x22ULL, 0ULL);

                auto ac_r = CapSlotRefOf<SchedNodeData>::try_from(*cap_a_child);
                auto bc_r = CapSlotRefOf<SchedNodeData>::try_from(*cap_b_child);
                auto bt_r = CapSlotRefOf<SchedNodeData>::try_from(*cap_b_tcb);
                auto tb_r = CapSlotRefOf<TcbData>::try_from(cap_tb);
                auto na_r = CapSlotRefOf<SendNotificationData>::try_from(cap_na);
                auto nb_r = CapSlotRefOf<SendNotificationData>::try_from(cap_nb);
                LC_CHECK_FALSE(!ac_r || !bc_r || !bt_r || !tb_r || !na_r || !nb_r);

                sa->bound_notif_cslot = SendNotificationData::create_bound_notif(*na_r, NotifMask{0x11ULL, 0});
                sb->bound_notif_cslot = SendNotificationData::create_bound_notif(*nb_r, NotifMask{0x22ULL, 0});
                Thread* tb = cap_tb.as<TcbData>()->tcb.get();
                tb->own_sched = sb;
                tb->own_sched_cslot = SchedNodeData::create_bound_own_sched(*bt_r, tb);
                sb->tcb_cslot = TcbData::create_bound_sched_tcb(*tb_r, sb);

                sa->callee_cslot = SchedNodeData::create_bound_callee_sched(*bc_r, sa);
                sb->caller_cslot = SchedNodeData::create_bound_caller_sched(*ac_r, sb);
                sa->attach_prelinked_callee(sb);
                (void)na->poll();
                (void)nb->poll();

                if (dir == 0) {
                    cap_a_orig.revoke_children();
                } else {
                    cap_b_child->revoke_children();
                }
                LC_CHECK_FALSE(!sa->callee_cslot.is_null() || !sb->caller_cslot.is_null());
                LC_CHECK_FALSE(sa->get_callee() != nullptr || sb->get_caller() != nullptr);
                LC_CHECK_FALSE(sa->get_state() != SchedNodeState::WAIT_START || sa->is_frozen_root());
                LC_CHECK_FALSE(sb->get_state() != SchedNodeState::WAIT_START);
                LC_CHECK_FALSE(na->poll().lo != 0x11ULL || nb->poll().lo != 0x22ULL);

                sa->bound_notif_cslot.reset();
                sb->bound_notif_cslot.reset();
                cap_na.reset();
                cap_nb.reset();
                cap_tb.reset();
                cap_b_tcb->reset();
                cap_b_child->reset();
                cap_a_child->reset();
                cap_b_orig.reset();
                cap_a_orig.reset();
                na_ref.reset();
                nb_ref.reset();
                test_ram->reset();
                LC_CHECK_FALSE(test_ram->remaining_bytes() != test_ram->total_bytes());
            }
        }

        // 17c. Same RamObject bulk reset() on 3-level frozen chain A -> B -> C (with live caps & after deleting caps)
        for (int delete_first = 0; delete_first < 2; ++delete_first) {
            test_ram->reset();
            RefPtr<SchedNode> sa_ref = test_ram->retype_sched_node();
            RefPtr<SchedNode> sb_ref = test_ram->retype_sched_node();
            RefPtr<SchedNode> sc_ref = test_ram->retype_sched_node();
            LC_CHECK_FALSE(!sa_ref || !sb_ref || !sc_ref);

            SchedNode* sa = sa_ref.get();
            SchedNode* sb = sb_ref.get();
            SchedNode* sc = sc_ref.get();
            sa->remaining_us = 10000;
            sb->remaining_us = 20000;
            sc->remaining_us = 30000;

            CapSlot cap_a = CapSlot::create<SchedNodeData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(sa_ref));
            CapSlot cap_b = CapSlot::create<SchedNodeData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(sb_ref));
            CapSlot cap_c = CapSlot::create<SchedNodeData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(sc_ref));

            auto a_r = CapSlotRefOf<SchedNodeData>::try_from(cap_a);
            auto b_r = CapSlotRefOf<SchedNodeData>::try_from(cap_b);
            auto c_r = CapSlotRefOf<SchedNodeData>::try_from(cap_c);
            LC_CHECK_FALSE(!a_r || !b_r || !c_r);

            sb->callee_cslot = SchedNodeData::create_bound_callee_sched(*c_r, sb);
            sc->caller_cslot = SchedNodeData::create_bound_caller_sched(*b_r, sc);
            sb->attach_prelinked_callee(sc);

            sa->callee_cslot = SchedNodeData::create_bound_callee_sched(*b_r, sa);
            sb->caller_cslot = SchedNodeData::create_bound_caller_sched(*a_r, sb);
            sa->attach_prelinked_callee(sb);

            if (delete_first) {
                cap_a.reset();
                cap_b.reset();
                cap_c.reset();
            }

            test_ram->reset();
            LC_CHECK_FALSE(!cap_a.is_null() || !cap_b.is_null() || !cap_c.is_null());
            LC_CHECK_FALSE(test_ram->remaining_bytes() != test_ram->total_bytes());
        }
    }


    // -------------------------------------------------------------------------
    // Test 18: SchedNode <-> TCB mutual Cap binding (Issue 0137)
    // -------------------------------------------------------------------------
    {
        // 18a. Deleting T's sole user Cap keeps T alive & S Ready; Revoke(S) severs both sides
        test_ram->reset();
        {
            RefPtr<SchedNode> s_ref = test_ram->retype_sched_node();
            RefPtr<Thread> t_ref = test_ram->retype_tcb();
            LC_CHECK_FALSE(!s_ref || !t_ref);
            SchedNode* s = s_ref.get();
            Thread* t = t_ref.get();
            s->remaining_us = 10000;
            t->state = ThreadState::Runnable;

            CapSlot cap_s = CapSlot::create<SchedNodeData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(s_ref));
            CapSlot cap_t = CapSlot::create<TcbData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(t_ref));
            auto s_r = CapSlotRefOf<SchedNodeData>::try_from(cap_s);
            auto t_r = CapSlotRefOf<TcbData>::try_from(cap_t);
            LC_CHECK_FALSE(!s_r || !t_r);

            t->own_sched_cslot = SchedNodeData::create_bound_own_sched(*s_r, t);
            s->tcb_cslot = TcbData::create_bound_sched_tcb(*t_r, s);
            t->own_sched = s;

            LC_CHECK_FALSE(s->tcb_cslot.type() != CapType::BoundSchedTcb || s->tcb_cslot.get()->owner != s);
            LC_CHECK_FALSE(s->get_bound_tcb() != t || t->get_bound_own_sched() != s);

            cap_t.reset();
            LC_CHECK_FALSE(t->get_ref_count() != 1);
            LC_CHECK_FALSE(s->get_effective_thread() != t || s->dispatch_state() != SchedNodeDispatchState::Ready);

            cap_s.revoke_children();
            LC_CHECK_FALSE(!t->own_sched_cslot.is_null() || !s->tcb_cslot.is_null());
            LC_CHECK_FALSE(s->get_effective_thread() != nullptr || s->dispatch_state() != SchedNodeDispatchState::Unready);

            cap_s.reset();
            test_ram->reset();
            LC_CHECK_FALSE(test_ram->remaining_bytes() != test_ram->total_bytes());
        }

        // 18b. Deleting standalone S's sole user Cap preserves bound_notif_cslot notification on T wakeup
        test_ram->reset();
        {
            RefPtr<SchedNode> s_ref = test_ram->retype_sched_node();
            RefPtr<Thread> t_ref = test_ram->retype_tcb();
            RefPtr<Notification> n_ref = test_ram->retype_notification();
            LC_CHECK_FALSE(!s_ref || !t_ref || !n_ref);
            SchedNode* s = s_ref.get();
            Thread* t = t_ref.get();
            Notification* n = n_ref.get();
            s->remaining_us = 10000;
            t->state = ThreadState::BlockedOnNotif;

            CapSlot cap_s = CapSlot::create<SchedNodeData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(s_ref));
            CapSlot cap_t = CapSlot::create<TcbData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(t_ref));
            CapSlot cap_n = CapSlot::create<SendNotificationData>(
                test_ram->children_root_ptr(), CapRights::ALL, n_ref, 0x1370ULL, 0ULL);
            auto s_r = CapSlotRefOf<SchedNodeData>::try_from(cap_s);
            auto t_r = CapSlotRefOf<TcbData>::try_from(cap_t);
            auto n_r = CapSlotRefOf<SendNotificationData>::try_from(cap_n);
            LC_CHECK_FALSE(!s_r || !t_r || !n_r);

            s->bound_notif_cslot = SendNotificationData::create_bound_notif(*n_r, NotifMask{0x1370ULL, 0});
            t->own_sched_cslot = SchedNodeData::create_bound_own_sched(*s_r, t);
            s->tcb_cslot = TcbData::create_bound_sched_tcb(*t_r, s);
            t->own_sched = s;

            cap_s.reset();
            LC_CHECK_FALSE(s->get_ref_count() != 1);

            unblock_thread(t);
            LC_CHECK_FALSE(n->poll().lo != 0x1370ULL);

            cap_t.revoke_children();
            cap_t.reset();
            cap_n.reset();
            n_ref.reset();
            test_ram->reset();
            LC_CHECK_FALSE(test_ram->remaining_bytes() != test_ram->total_bytes());
        }

        // 18c. Bidirectional Revoke(S_orig / T_orig) including IPC Call Chain root C -> S1
        for (int dir = 0; dir < 2; ++dir) {
            test_ram->reset();
            RefPtr<SchedNode> s_ref = test_ram->retype_sched_node();
            RefPtr<Thread> c_ref = test_ram->retype_tcb();
            RefPtr<Thread> s1_ref = test_ram->retype_tcb();
            LC_CHECK_FALSE(!s_ref || !c_ref || !s1_ref);
            SchedNode* s = s_ref.get();
            Thread* c = c_ref.get();
            Thread* s1 = s1_ref.get();
            s->remaining_us = 10000;
            c->state = ThreadState::BlockedOnCall;
            s1->state = ThreadState::Runnable;

            c->call_root = c;
            c->call_next = s1;
            c->call_leaf = s1;
            s1->call_root = c;
            s1->call_prev = c;
            s1->call_leaf = nullptr;

            CapSlot cap_s_orig = CapSlot::create<SchedNodeData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(s_ref));
            CapSlot cap_c_orig = CapSlot::create<TcbData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(c_ref));
            CapSlot cap_s1 = CapSlot::create<TcbData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(s1_ref));
            auto cap_s_child = cap_s_orig.derive();
            auto cap_c_child = cap_c_orig.derive();
            LC_CHECK_FALSE(!cap_s_child || !cap_c_child);
            auto sc_r = CapSlotRefOf<SchedNodeData>::try_from(*cap_s_child);
            auto cc_r = CapSlotRefOf<TcbData>::try_from(*cap_c_child);
            LC_CHECK_FALSE(!sc_r || !cc_r);

            c->own_sched_cslot = SchedNodeData::create_bound_own_sched(*sc_r, c);
            s->tcb_cslot = TcbData::create_bound_sched_tcb(*cc_r, s);
            c->own_sched = s;

            LC_CHECK_FALSE(s->get_bound_tcb() != c || s->get_effective_thread() != s1);

            if (dir == 0) {
                cap_s_orig.revoke_children();
            } else {
                cap_c_orig.revoke_children();
            }
            LC_CHECK_FALSE(!c->own_sched_cslot.is_null() || !s->tcb_cslot.is_null());
            LC_CHECK_FALSE(c->own_sched != nullptr || s->get_effective_thread() != nullptr);

            // Detach raw CallNode pointers before teardown
            c->call_next = nullptr;
            c->call_root = nullptr;
            c->call_leaf = nullptr;
            s1->call_prev = nullptr;
            s1->call_root = nullptr;
            s1->call_leaf = nullptr;

            cap_c_child->reset();
            cap_s_child->reset();
            cap_s1.reset();
            cap_c_orig.reset();
            cap_s_orig.reset();
            test_ram->reset();
            LC_CHECK_FALSE(test_ram->remaining_bytes() != test_ram->total_bytes());
        }

        // 18d. Same RamObject bulk reset() with A->B->C delegation chain AND T_A<->A, T_B<->B, T_C<->C
        for (int delete_first = 0; delete_first < 2; ++delete_first) {
            test_ram->reset();
            RefPtr<SchedNode> sa_ref = test_ram->retype_sched_node();
            RefPtr<SchedNode> sb_ref = test_ram->retype_sched_node();
            RefPtr<SchedNode> sc_ref = test_ram->retype_sched_node();
            RefPtr<Thread> ta_ref = test_ram->retype_tcb();
            RefPtr<Thread> tb_ref = test_ram->retype_tcb();
            RefPtr<Thread> tc_ref = test_ram->retype_tcb();
            LC_CHECK_FALSE(!sa_ref || !sb_ref || !sc_ref || !ta_ref || !tb_ref || !tc_ref);

            SchedNode* sa = sa_ref.get();
            SchedNode* sb = sb_ref.get();
            SchedNode* sc = sc_ref.get();
            Thread* ta = ta_ref.get();
            Thread* tb = tb_ref.get();
            Thread* tc = tc_ref.get();
            sa->remaining_us = 10000;
            sb->remaining_us = 20000;
            sc->remaining_us = 30000;

            CapSlot cap_a = CapSlot::create<SchedNodeData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(sa_ref));
            CapSlot cap_b = CapSlot::create<SchedNodeData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(sb_ref));
            CapSlot cap_c = CapSlot::create<SchedNodeData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(sc_ref));
            CapSlot cap_ta = CapSlot::create<TcbData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(ta_ref));
            CapSlot cap_tb = CapSlot::create<TcbData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(tb_ref));
            CapSlot cap_tc = CapSlot::create<TcbData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(tc_ref));

            auto a_r = CapSlotRefOf<SchedNodeData>::try_from(cap_a);
            auto b_r = CapSlotRefOf<SchedNodeData>::try_from(cap_b);
            auto c_r = CapSlotRefOf<SchedNodeData>::try_from(cap_c);
            auto ta_r = CapSlotRefOf<TcbData>::try_from(cap_ta);
            auto tb_r = CapSlotRefOf<TcbData>::try_from(cap_tb);
            auto tc_r = CapSlotRefOf<TcbData>::try_from(cap_tc);
            LC_CHECK_FALSE(!a_r || !b_r || !c_r || !ta_r || !tb_r || !tc_r);

            ta->own_sched_cslot = SchedNodeData::create_bound_own_sched(*a_r, ta);
            sa->tcb_cslot = TcbData::create_bound_sched_tcb(*ta_r, sa);
            ta->own_sched = sa;

            tb->own_sched_cslot = SchedNodeData::create_bound_own_sched(*b_r, tb);
            sb->tcb_cslot = TcbData::create_bound_sched_tcb(*tb_r, sb);
            tb->own_sched = sb;

            tc->own_sched_cslot = SchedNodeData::create_bound_own_sched(*c_r, tc);
            sc->tcb_cslot = TcbData::create_bound_sched_tcb(*tc_r, sc);
            tc->own_sched = sc;

            sb->callee_cslot = SchedNodeData::create_bound_callee_sched(*c_r, sb);
            sc->caller_cslot = SchedNodeData::create_bound_caller_sched(*b_r, sc);
            sb->attach_prelinked_callee(sc);

            sa->callee_cslot = SchedNodeData::create_bound_callee_sched(*b_r, sa);
            sb->caller_cslot = SchedNodeData::create_bound_caller_sched(*a_r, sb);
            sa->attach_prelinked_callee(sb);

            if (delete_first) {
                cap_a.reset();
                cap_b.reset();
                cap_c.reset();
                cap_ta.reset();
                cap_tb.reset();
                cap_tc.reset();
            }

            test_ram->reset();
            LC_CHECK_FALSE(!cap_a.is_null() || !cap_b.is_null() || !cap_c.is_null() ||
                !cap_ta.is_null() || !cap_tb.is_null() || !cap_tc.is_null());
            LC_CHECK_FALSE(test_ram->remaining_bytes() != test_ram->total_bytes());
        }
    }

    // -------------------------------------------------------------------------
    // Test 19: CallNode::call_leaf invariants & SchedNode::get_effective_thread() (Issue 0145)
    // -------------------------------------------------------------------------
    {
        // 19a. Standalone bound TCB
        test_ram->reset();
        {
            RefPtr<SchedNode> s_ref = test_ram->retype_sched_node();
            RefPtr<Thread> t_ref = test_ram->retype_tcb();
            LC_CHECK_FALSE(!s_ref || !t_ref);
            SchedNode* s = s_ref.get();
            Thread* t = t_ref.get();
            s->remaining_us = 10000;
            t->state = ThreadState::Runnable;

            CapSlot cap_s = CapSlot::create<SchedNodeData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(s_ref));
            CapSlot cap_t = CapSlot::create<TcbData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(t_ref));
            auto s_r = CapSlotRefOf<SchedNodeData>::try_from(cap_s);
            auto t_r = CapSlotRefOf<TcbData>::try_from(cap_t);
            LC_CHECK_FALSE(!s_r || !t_r);

            t->own_sched_cslot = SchedNodeData::create_bound_own_sched(*s_r, t);
            s->tcb_cslot = TcbData::create_bound_sched_tcb(*t_r, s);
            t->own_sched = s;

            LC_CHECK_FALSE(t->call_leaf != nullptr);
            LC_CHECK_FALSE(t->get_call_leaf() != t);
            LC_CHECK_FALSE(s->get_effective_thread() != t);

            test_ram->reset();
            LC_CHECK_FALSE(test_ram->remaining_bytes() != test_ram->total_bytes());
        }

        // 19b. 3-hop chain c -> s1 -> s2: cut_call_chain_after(s1) then cut_call_chain_after(c)
        test_ram->reset();
        {
            RefPtr<SchedNode> sr_ref = test_ram->retype_sched_node();
            RefPtr<SchedNode> sm_ref = test_ram->retype_sched_node();
            RefPtr<SchedNode> s_leaf_ref = test_ram->retype_sched_node();
            RefPtr<Thread> c_ref = test_ram->retype_tcb();
            RefPtr<Thread> s1_ref = test_ram->retype_tcb();
            RefPtr<Thread> s2_ref = test_ram->retype_tcb();
            RefPtr<Notification> nm_ref = test_ram->retype_notification();
            RefPtr<Notification> nl_ref = test_ram->retype_notification();
            LC_CHECK_FALSE(!sr_ref || !sm_ref || !s_leaf_ref || !c_ref || !s1_ref || !s2_ref || !nm_ref || !nl_ref);

            SchedNode* sr = sr_ref.get();
            SchedNode* sm = sm_ref.get();
            SchedNode* s_leaf = s_leaf_ref.get();
            Thread* c = c_ref.get();
            Thread* s1 = s1_ref.get();
            Thread* s2 = s2_ref.get();
            Notification* nm = nm_ref.get();
            Notification* nl = nl_ref.get();
            sr->remaining_us = 10000;
            sm->remaining_us = 10000;
            s_leaf->remaining_us = 10000;
            c->state = ThreadState::BlockedOnCall;
            s1->state = ThreadState::BlockedOnCall;
            s2->state = ThreadState::Runnable;

            CapSlot cap_sr = CapSlot::create<SchedNodeData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(sr_ref));
            CapSlot cap_sm = CapSlot::create<SchedNodeData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(sm_ref));
            CapSlot cap_s_leaf = CapSlot::create<SchedNodeData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(s_leaf_ref));
            CapSlot cap_c  = CapSlot::create<TcbData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(c_ref));
            CapSlot cap_s1 = CapSlot::create<TcbData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(s1_ref));
            CapSlot cap_s2 = CapSlot::create<TcbData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(s2_ref));
            CapSlot cap_nm = CapSlot::create<SendNotificationData>(test_ram->children_root_ptr(), CapRights::ALL, nm_ref, 0x1451ULL, 0ULL);
            CapSlot cap_nl = CapSlot::create<SendNotificationData>(test_ram->children_root_ptr(), CapRights::ALL, nl_ref, 0x1452ULL, 0ULL);

            auto sr_r = CapSlotRefOf<SchedNodeData>::try_from(cap_sr);
            auto sm_r = CapSlotRefOf<SchedNodeData>::try_from(cap_sm);
            auto s_leaf_r = CapSlotRefOf<SchedNodeData>::try_from(cap_s_leaf);
            auto c_r  = CapSlotRefOf<TcbData>::try_from(cap_c);
            auto s1_r = CapSlotRefOf<TcbData>::try_from(cap_s1);
            auto s2_r = CapSlotRefOf<TcbData>::try_from(cap_s2);
            auto nm_r = CapSlotRefOf<SendNotificationData>::try_from(cap_nm);
            auto nl_r = CapSlotRefOf<SendNotificationData>::try_from(cap_nl);
            LC_CHECK_FALSE(!sr_r || !sm_r || !s_leaf_r || !c_r || !s1_r || !s2_r || !nm_r || !nl_r);

            sm->bound_notif_cslot = SendNotificationData::create_bound_notif(*nm_r, NotifMask{0x1451ULL, 0});
            s_leaf->bound_notif_cslot = SendNotificationData::create_bound_notif(*nl_r, NotifMask{0x1452ULL, 0});

            c->own_sched_cslot  = SchedNodeData::create_bound_own_sched(*sr_r, c);
            sr->tcb_cslot       = TcbData::create_bound_sched_tcb(*c_r, sr);
            c->own_sched        = sr;
            s1->own_sched_cslot = SchedNodeData::create_bound_own_sched(*sm_r, s1);
            sm->tcb_cslot       = TcbData::create_bound_sched_tcb(*s1_r, sm);
            s1->own_sched       = sm;
            s2->own_sched_cslot = SchedNodeData::create_bound_own_sched(*s_leaf_r, s2);
            s_leaf->tcb_cslot   = TcbData::create_bound_sched_tcb(*s2_r, s_leaf);
            s2->own_sched       = s_leaf;

            c->call_root  = c;  c->call_prev  = nullptr; c->call_next  = s1; c->call_leaf  = s2;
            s1->call_root = c;  s1->call_prev = c;       s1->call_next = s2; s1->call_leaf = nullptr;
            s2->call_root = c;  s2->call_prev = s1;      s2->call_next = nullptr; s2->call_leaf = nullptr;

            LC_CHECK_FALSE(c->get_call_leaf() != s2 || sr->get_effective_thread() != s2);
            LC_CHECK_FALSE(sm->dispatch_state() != SchedNodeDispatchState::Unready);
            LC_CHECK_FALSE(s_leaf->dispatch_state() != SchedNodeDispatchState::Unready);

            LC_CHECK(cut_call_chain_after(s1) == 0);
            LC_CHECK_FALSE(c->call_leaf != s1 || s1->call_leaf != nullptr || s2->call_leaf != nullptr);
            LC_CHECK_FALSE(c->call_root != c || s1->call_root != c || s2->call_root != nullptr);
            LC_CHECK_FALSE(sr->get_effective_thread() != s1);
            LC_CHECK_FALSE(s_leaf->dispatch_state() != SchedNodeDispatchState::Ready);
            LC_CHECK_FALSE(nl->poll().lo != 0x1452ULL);

            s1->state = ThreadState::Runnable;
            LC_CHECK(cut_call_chain_after(c) == 0);
            LC_CHECK_FALSE(c->call_root != nullptr || c->call_leaf != nullptr);
            LC_CHECK_FALSE(s1->call_root != nullptr || s1->call_leaf != nullptr);
            LC_CHECK_FALSE(sr->get_effective_thread() != c);
            LC_CHECK_FALSE(sm->dispatch_state() != SchedNodeDispatchState::Ready);
            LC_CHECK_FALSE(nm->poll().lo != 0x1451ULL);

            nm_ref.reset();
            nl_ref.reset();
            test_ram->reset();
            LC_CHECK_FALSE(test_ram->remaining_bytes() != test_ram->total_bytes());
        }

        // 19c. Multi-hop promote_call_subchain via cut_call_chain_after(c) on c -> s1 -> s2
        test_ram->reset();
        {
            RefPtr<SchedNode> sr_ref = test_ram->retype_sched_node();
            RefPtr<SchedNode> sm_ref = test_ram->retype_sched_node();
            RefPtr<Thread> c_ref = test_ram->retype_tcb();
            RefPtr<Thread> s1_ref = test_ram->retype_tcb();
            RefPtr<Thread> s2_ref = test_ram->retype_tcb();
            RefPtr<Notification> nm_ref = test_ram->retype_notification();
            LC_CHECK_FALSE(!sr_ref || !sm_ref || !c_ref || !s1_ref || !s2_ref || !nm_ref);

            SchedNode* sr = sr_ref.get();
            SchedNode* sm = sm_ref.get();
            Thread* c = c_ref.get();
            Thread* s1 = s1_ref.get();
            Thread* s2 = s2_ref.get();
            Notification* nm = nm_ref.get();
            sr->remaining_us = 10000;
            sm->remaining_us = 10000;
            c->state = ThreadState::BlockedOnCall;
            s1->state = ThreadState::BlockedOnCall;
            s2->state = ThreadState::Runnable;

            CapSlot cap_sr = CapSlot::create<SchedNodeData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(sr_ref));
            CapSlot cap_sm = CapSlot::create<SchedNodeData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(sm_ref));
            CapSlot cap_c  = CapSlot::create<TcbData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(c_ref));
            CapSlot cap_s1 = CapSlot::create<TcbData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(s1_ref));
            CapSlot cap_s2 = CapSlot::create<TcbData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(s2_ref));
            CapSlot cap_nm = CapSlot::create<SendNotificationData>(test_ram->children_root_ptr(), CapRights::ALL, nm_ref, 0x1453ULL, 0ULL);

            auto sr_r = CapSlotRefOf<SchedNodeData>::try_from(cap_sr);
            auto sm_r = CapSlotRefOf<SchedNodeData>::try_from(cap_sm);
            auto c_r  = CapSlotRefOf<TcbData>::try_from(cap_c);
            auto s1_r = CapSlotRefOf<TcbData>::try_from(cap_s1);
            auto nm_r = CapSlotRefOf<SendNotificationData>::try_from(cap_nm);
            LC_CHECK_FALSE(!sr_r || !sm_r || !c_r || !s1_r || !nm_r);

            sm->bound_notif_cslot = SendNotificationData::create_bound_notif(*nm_r, NotifMask{0x1453ULL, 0});
            c->own_sched_cslot  = SchedNodeData::create_bound_own_sched(*sr_r, c);
            sr->tcb_cslot       = TcbData::create_bound_sched_tcb(*c_r, sr);
            c->own_sched        = sr;
            s1->own_sched_cslot = SchedNodeData::create_bound_own_sched(*sm_r, s1);
            sm->tcb_cslot       = TcbData::create_bound_sched_tcb(*s1_r, sm);
            s1->own_sched       = sm;

            c->call_root  = c;  c->call_prev  = nullptr; c->call_next  = s1; c->call_leaf  = s2;
            s1->call_root = c;  s1->call_prev = c;       s1->call_next = s2; s1->call_leaf = nullptr;
            s2->call_root = c;  s2->call_prev = s1;      s2->call_next = nullptr; s2->call_leaf = nullptr;

            LC_CHECK(cut_call_chain_after(c) == 0);
            LC_CHECK_FALSE(c->call_root != nullptr || c->call_leaf != nullptr || sr->get_effective_thread() != c);
            LC_CHECK_FALSE(s1->call_prev != nullptr || s1->call_root != s1 || s1->call_leaf != s2);
            LC_CHECK_FALSE(s2->call_root != s1 || s2->call_leaf != nullptr);
            LC_CHECK_FALSE(sm->get_effective_thread() != s2);
            LC_CHECK_FALSE(sm->dispatch_state() != SchedNodeDispatchState::Ready);
            LC_CHECK_FALSE(nm->poll().lo != 0x1453ULL);

            // Detach raw CallNode pointers before teardown
            s1->call_next = nullptr;
            s1->call_root = nullptr;
            s1->call_leaf = nullptr;
            s2->call_prev = nullptr;
            s2->call_root = nullptr;

            nm_ref.reset();
            test_ram->reset();
            LC_CHECK_FALSE(test_ram->remaining_bytes() != test_ram->total_bytes());
        }

        // 19d. teardown_call_chain_on_death on leaf (s2) and on middle node (s1) in c -> s1 -> s2
        test_ram->reset();
        {
            RefPtr<SchedNode> sr_ref = test_ram->retype_sched_node();
            RefPtr<Thread> c_ref = test_ram->retype_tcb();
            RefPtr<Thread> s1_ref = test_ram->retype_tcb();
            RefPtr<Thread> s2_ref = test_ram->retype_tcb();
            LC_CHECK_FALSE(!sr_ref || !c_ref || !s1_ref || !s2_ref);

            SchedNode* sr = sr_ref.get();
            Thread* c = c_ref.get();
            Thread* s1 = s1_ref.get();
            Thread* s2 = s2_ref.get();
            sr->remaining_us = 10000;
            c->state = ThreadState::BlockedOnCall;
            s1->state = ThreadState::BlockedOnCall;
            s2->state = ThreadState::Runnable;

            CapSlot cap_sr = CapSlot::create<SchedNodeData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(sr_ref));
            CapSlot cap_c  = CapSlot::create<TcbData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(c_ref));
            CapSlot cap_s1 = CapSlot::create<TcbData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(s1_ref));
            CapSlot cap_s2 = CapSlot::create<TcbData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(s2_ref));

            auto sr_r = CapSlotRefOf<SchedNodeData>::try_from(cap_sr);
            auto c_r  = CapSlotRefOf<TcbData>::try_from(cap_c);
            LC_CHECK_FALSE(!sr_r || !c_r);

            c->own_sched_cslot = SchedNodeData::create_bound_own_sched(*sr_r, c);
            sr->tcb_cslot      = TcbData::create_bound_sched_tcb(*c_r, sr);
            c->own_sched       = sr;

            // Teardown leaf s2 -> c->call_leaf becomes s1, s1 becomes Runnable
            c->call_root  = c;  c->call_prev  = nullptr; c->call_next  = s1; c->call_leaf  = s2;
            s1->call_root = c;  s1->call_prev = c;       s1->call_next = s2; s1->call_leaf = nullptr;
            s2->call_root = c;  s2->call_prev = s1;      s2->call_next = nullptr; s2->call_leaf = nullptr;

            (void)teardown_call_chain_on_death(s2, /*set_pending_decision=*/false);
            LC_CHECK_FALSE(c->call_leaf != s1 || s1->call_leaf != nullptr || s2->call_leaf != nullptr);
            LC_CHECK_FALSE(s1->state != ThreadState::Runnable);
            LC_CHECK_FALSE(sr->get_effective_thread() != s1);

            // Re-link c -> s1 -> s2 and teardown middle node s1 -> c & s2 standalone
            c->state = ThreadState::BlockedOnCall;
            s1->state = ThreadState::BlockedOnCall;
            s2->state = ThreadState::Runnable;
            c->call_root  = c;  c->call_prev  = nullptr; c->call_next  = s1; c->call_leaf  = s2;
            s1->call_root = c;  s1->call_prev = c;       s1->call_next = s2; s1->call_leaf = nullptr;
            s2->call_root = c;  s2->call_prev = s1;      s2->call_next = nullptr; s2->call_leaf = nullptr;

            (void)teardown_call_chain_on_death(s1, /*set_pending_decision=*/false);
            LC_CHECK_FALSE(c->call_root != nullptr || c->call_next != nullptr || c->call_leaf != nullptr);
            LC_CHECK_FALSE(s2->call_root != nullptr || s2->call_prev != nullptr || s2->call_leaf != nullptr);
            LC_CHECK_FALSE(c->state != ThreadState::Runnable);
            LC_CHECK_FALSE(sr->get_effective_thread() != c);

            test_ram->reset();
            LC_CHECK_FALSE(test_ram->remaining_bytes() != test_ram->total_bytes());
        }
    }

    // -------------------------------------------------------------------------
    // Scheduler::computeElapsedUs() quotient/remainder & read-only mode (Issue 0123 / B4)
    // -------------------------------------------------------------------------
    {
        std::uint64_t ticks_per_us = oz::x86_64::getTSCTicksPerUs();
        if (ticks_per_us == 0) ticks_per_us = 1;

        const std::uint64_t frac = ticks_per_us - 1;
        const std::uint64_t delta = ticks_per_us * 5 + 1;
        std::uint64_t rem = ~0ULL;
        const std::uint64_t us_with_rem = Scheduler::computeElapsedUs(frac, delta, &rem);
        const std::uint64_t us_readonly = Scheduler::computeElapsedUs(frac, delta, nullptr);
        LC_CHECK(us_with_rem == 6);
        LC_CHECK(rem == 0);
        LC_CHECK(us_readonly == 6);

        const std::uint64_t half = ticks_per_us / 2;
        if (ticks_per_us > 1) {
            std::uint64_t rem2 = ~0ULL;
            const std::uint64_t us2 = Scheduler::computeElapsedUs(1, ticks_per_us * 3 + half, &rem2);
            LC_CHECK(us2 == 3);
            LC_CHECK(rem2 == half + 1);
        }
    }

    return LifecycleTestResult{};
}

} // namespace oz
