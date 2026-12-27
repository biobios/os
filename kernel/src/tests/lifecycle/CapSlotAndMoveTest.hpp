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

[[gnu::noinline]] inline LifecycleTestResult test_cap_slot_and_cdt_move_semantics(RamObject* test_ram) {
    constexpr const char* suite_name = "cap_slot_and_move";

    // -------------------------------------------------------------------------
    // Test 12: CdtNode / CdtLeaf move semantics, RAII destruction & CdtParentPtr factories
    // -------------------------------------------------------------------------
    {
        // 12a. CdtNode single move (rootless, under CdtRoot, under CdtNode)
        {
            CdtNode rootless_src = CdtNode::create_rootless(CapType::RamRoot);
            LC_CHECK_FALSE(!rootless_src.is_ram_root() || rootless_src.is_linked());
            CdtNode rootless_dst(std::move(rootless_src));
            LC_CHECK_FALSE(!rootless_dst.is_ram_root() || rootless_dst.is_linked());
            LC_CHECK_FALSE(!rootless_src.is_null_node() || rootless_src.is_linked() || rootless_src.first_child() != nullptr);

            CdtRoot root{};
            CdtNode n1 = root.create_child_node(CapType::RamRoot);
            LC_CHECK_FALSE(root.first_child() != n1.cdt_link() || n1.resolve_parent() != root.cdt_header());
            CdtNode n1_moved(std::move(n1));
            LC_CHECK_FALSE(root.first_child() != n1_moved.cdt_link() || n1_moved.resolve_parent() != root.cdt_header());
            LC_CHECK_FALSE(!n1.is_null_node() || n1.is_linked() || n1.first_child() != nullptr);

            CdtNode sub = n1_moved.create_child_node(CapType::RamRoot);
            CdtNode sub_moved(std::move(sub));
            LC_CHECK_FALSE(n1_moved.first_child() != sub_moved.cdt_link() || sub_moved.resolve_parent() != n1_moved.cdt_header());
            LC_CHECK_FALSE(!sub.is_null_node() || sub.is_linked());
        }

        // 12b. CdtNode move with siblings (head, middle, tail under CdtRoot)
        {
            CdtRoot root{};
            // List order is LIFO: tail -> mid -> head -> nullptr
            CdtNode head = root.create_child_node(CapType::RamRoot);
            CdtNode mid  = root.create_child_node(CapType::RamRoot);
            CdtNode tail = root.create_child_node(CapType::RamRoot);
            LC_CHECK_FALSE(root.first_child() != tail.cdt_link() || tail.next_sibling() != mid.cdt_link() || mid.next_sibling() != head.cdt_link());

            CdtNode tail_m(std::move(tail));
            LC_CHECK_FALSE(root.first_child() != tail_m.cdt_link() || tail_m.next_sibling() != mid.cdt_link() || tail_m.resolve_parent() != root.cdt_header());
            LC_CHECK_FALSE(!tail_m.prev_is_parent() || tail_m.prev_as_parent() != root.cdt_header());
            LC_CHECK_FALSE(!mid.prev_is_sibling() || mid.prev_as_sibling() != tail_m.cdt_link());
            LC_CHECK_FALSE(!tail.is_null_node());

            CdtNode mid_m(std::move(mid));
            LC_CHECK_FALSE(tail_m.next_sibling() != mid_m.cdt_link() || mid_m.next_sibling() != head.cdt_link() || mid_m.resolve_parent() != root.cdt_header());
            LC_CHECK_FALSE(!mid_m.prev_is_sibling() || mid_m.prev_as_sibling() != tail_m.cdt_link());
            LC_CHECK_FALSE(!head.prev_is_sibling() || head.prev_as_sibling() != mid_m.cdt_link());
            LC_CHECK_FALSE(!mid.is_null_node());

            CdtNode head_m(std::move(head));
            LC_CHECK_FALSE(mid_m.next_sibling() != head_m.cdt_link() || head_m.next_sibling() != nullptr || head_m.resolve_parent() != root.cdt_header());
            LC_CHECK_FALSE(!head_m.prev_is_sibling() || head_m.prev_as_sibling() != mid_m.cdt_link());
            LC_CHECK_FALSE(!head.is_null_node());
        }

        // 12c. CdtNode move with children & revoke_children
        {
            CdtRoot root{};
            CdtNode parent = root.create_child_node(CapType::RamRoot);
            CdtNode c1 = parent.create_child_node(CapType::RamRoot);
            CdtNode c2 = parent.create_child_node(CapType::RamRoot);

            CdtNode parent_m(std::move(parent));
            LC_CHECK_FALSE(root.first_child() != parent_m.cdt_link());
            LC_CHECK_FALSE(!parent.is_null_node() || parent.first_child() != nullptr || parent.is_linked());
            LC_CHECK_FALSE(parent_m.first_child() != c2.cdt_link() || c2.next_sibling() != c1.cdt_link());
            LC_CHECK_FALSE(!c2.prev_is_parent() || c2.prev_as_parent() != parent_m.cdt_header());
            LC_CHECK_FALSE(!c1.prev_is_sibling() || c1.prev_as_sibling() != c2.cdt_link());
            LC_CHECK_FALSE(c1.resolve_parent() != parent_m.cdt_header() || c2.resolve_parent() != parent_m.cdt_header());
            LC_CHECK_FALSE(!c1.is_descendant_of(parent_m) || !c2.is_descendant_of(parent_m));

            root.revoke_children();
            LC_CHECK_FALSE(root.first_child() != nullptr);
            LC_CHECK_FALSE(!parent_m.is_null_node() || !c1.is_null_node() || !c2.is_null_node());
        }

        // 12d. CdtNode move assignment (live replace w/ reparent, self-move, null assign)
        {
            CdtRoot root{};
            CdtNode victim = root.create_child_node(CapType::RamRoot);
            CdtNode reparented = victim.create_child_node(CapType::RamRoot);
            CdtNode replacement = root.create_child_node(CapType::RamRoot);

            victim = std::move(replacement);
            LC_CHECK_FALSE(!replacement.is_null_node() || !victim.is_ram_root());
            LC_CHECK_FALSE(reparented.resolve_parent() != root.cdt_header());
            LC_CHECK_FALSE(root.first_child() != victim.cdt_link() || victim.next_sibling() != reparented.cdt_link());

            CdtNode& self = victim;
            victim = static_cast<CdtNode&&>(self);
            LC_CHECK_FALSE(!victim.is_ram_root() || victim.resolve_parent() != root.cdt_header() || root.first_child() != victim.cdt_link());

            CdtNode empty_src{};
            victim = std::move(empty_src);
            LC_CHECK_FALSE(!victim.is_null_node() || victim.is_linked() || root.first_child() != reparented.cdt_link());
        }

        // 12e. CdtNode RAII destructor auto-release & reparenting
        {
            CdtRoot root{};
            CdtNode surviving_child{};
            {
                CdtNode inner = root.create_child_node(CapType::RamRoot);
                surviving_child = inner.create_child_node(CapType::RamRoot);
                LC_CHECK_FALSE(surviving_child.resolve_parent() != inner.cdt_header());
            }
            LC_CHECK_FALSE(surviving_child.resolve_parent() != root.cdt_header() || root.first_child() != surviving_child.cdt_link());
            surviving_child.reset();
            LC_CHECK_FALSE(root.first_child() != nullptr || !surviving_child.is_null_node());
        }

        // 12f. CdtLeaf<FrameOwnerRef> move, siblings, move-assign, self-move & RAII
        {
            PciDeviceEntry dev_a{}, dev_b{};
            dev_a.add_ref(); // ref_count = 1
            dev_b.add_ref(); // ref_count = 1
            {
                CdtRoot root{};
                // aux >= 512 keeps shadow release from touching from_frame_shadow outside PageTableObject
                auto leaf1 = root.create_child_leaf<FrameOwnerRef>(
                    CapType::PtFrameShadow, 512, FrameOwnerRef(retain_embedded(&dev_a)));
                auto leaf2 = root.create_child_leaf<FrameOwnerRef>(
                    CapType::PtFrameShadow, 513, FrameOwnerRef(retain_embedded(&dev_b)));
                LC_CHECK_FALSE(dev_a.ref_count != 2 || dev_b.ref_count != 2);
                LC_CHECK_FALSE(root.first_child() != leaf2.cdt_link() || leaf2.next_sibling() != leaf1.cdt_link());

                // Single move of head (leaf2) with sibling (leaf1)
                auto leaf2_m(std::move(leaf2));
                LC_CHECK_FALSE(!leaf2.is_null_node() || leaf2.data() != nullptr || leaf2.is_linked());
                LC_CHECK_FALSE(root.first_child() != leaf2_m.cdt_link() || leaf2_m.next_sibling() != leaf1.cdt_link());
                LC_CHECK_FALSE(!leaf2_m.prev_is_parent() || leaf2_m.prev_as_parent() != root.cdt_header());
                LC_CHECK_FALSE(!leaf1.prev_is_sibling() || leaf1.prev_as_sibling() != leaf2_m.cdt_link());
                LC_CHECK_FALSE(leaf2_m.data().device() != &dev_b || dev_b.ref_count != 2);

                // Self move-assignment
                auto& self_leaf = leaf2_m;
                leaf2_m = static_cast<PageTableObject::FrameShadow&&>(self_leaf);
                LC_CHECK_FALSE(!leaf2_m.is_pt_frame_shadow() || leaf2_m.data().device() != &dev_b || dev_b.ref_count != 2);

                // Move-assign leaf1 (dev_a) onto leaf2_m (dev_b): releases dev_b, keeps dev_a
                leaf2_m = std::move(leaf1);
                LC_CHECK_FALSE(dev_b.ref_count != 1 || dev_a.ref_count != 2);
                LC_CHECK_FALSE(!leaf1.is_null_node() || leaf1.data() != nullptr);
                LC_CHECK_FALSE(root.first_child() != leaf2_m.cdt_link() || leaf2_m.next_sibling() != nullptr);
                LC_CHECK_FALSE(leaf2_m.data().device() != &dev_a || leaf2_m.pt_shadow_index() != 512);
            }
            LC_CHECK_FALSE(dev_a.ref_count != 1 || dev_b.ref_count != 1);
        }

        // 12g. Real PageTableObject RAII destruction without explicit unmap_entry
        {
            test_ram->reset();
            RefPtr<PageTableObject> pt_ref = test_ram->retype_pagetable(1);
            LC_CHECK_FALSE(!pt_ref);
            PageTableObject* pt = pt_ref.get();
            PciDeviceEntry bar_dev{};
            bar_dev.add_ref(); // ref_count = 1
            CapSlot bar_cap = CapSlot::create<FrameData>(
                test_ram->children_root_ptr(), CapRights::ALL,
                0xE1000000ULL, 1u, FRAME_FLAG_IS_DEVICE, retain_embedded(&bar_dev)); // ref_count = 2
            LC_CHECK_FALSE(pt->map_frame(5, &bar_cap, 0, MapFrameFlags::WRITABLE) != 0); // ref_count = 3
            LC_CHECK_FALSE(bar_dev.ref_count != 3 || !(*pt->hw_table())[5].isPresent() || bar_cap.cdt().first_child() == nullptr);

            pt_ref.reset(); // ~PageTableObject() -> std::destroy_at(frame_body()) -> ~CdtLeaf()
            LC_CHECK_FALSE(bar_dev.ref_count != 2 || bar_cap.cdt().first_child() != nullptr);
            bar_cap.reset();
            LC_CHECK_FALSE(bar_dev.ref_count != 1);
            test_ram->reset();
        }

        // 12h. CdtParentPtr delegation from CdtRoot* and CdtNode*
        {
            CdtRoot root{};
            CdtParentPtr p_root(&root);
            CdtNode child = p_root.create_child_node(CapType::RamRoot);
            LC_CHECK_FALSE(child.resolve_parent() != root.cdt_header() || root.first_child() != child.cdt_link());

            CdtParentPtr p_node(&child);
            auto grandchild = p_node.create_child_node(CapType::RamRoot);
            auto leaf = p_node.create_child_leaf<FrameOwnerRef>(CapType::PtFrameShadow, 515, {});
            LC_CHECK_FALSE(grandchild.resolve_parent() != child.cdt_header() || leaf.resolve_parent() != child.cdt_header());
            LC_CHECK_FALSE(child.first_child() != leaf.cdt_link() || leaf.next_sibling() != grandchild.cdt_link());
            LC_CHECK_FALSE(leaf.pt_shadow_index() != 515);
        }
    }


    // -------------------------------------------------------------------------
    // Test 14: CapSlot / CapSlotOf move, operator CapSlot() && & CapSlotRefOf (Issue 0131)
    // -------------------------------------------------------------------------
    {
        // 14a. Incomplete-type template declaration & CapSlot lacks has_right()
        struct IncompleteCapData;
        struct IncompleteDeclCheck {
            CapSlotOf<IncompleteCapData> make_slot();
            void take_ref(CapSlotRefOf<IncompleteCapData>&);
            void take_const_ref(CapSlotRefOf<const IncompleteCapData>&);
        };
        static_assert(sizeof(IncompleteDeclCheck*) == sizeof(void*));
        auto slot_can_has_right = []<typename SlotT, typename RightT>(SlotT*, RightT*) consteval -> bool {
            return requires(SlotT& s, RightT r) { s.has_right(r); };
        };
        static_assert(!slot_can_has_right(static_cast<CapSlot*>(nullptr), static_cast<ObjectRights::Memory*>(nullptr)));
        static_assert(!slot_can_has_right(static_cast<const CapSlot*>(nullptr), static_cast<ObjectRights::CNode*>(nullptr)));

        // 14b. CapSlot move constructor (rootless refcount + parent/siblings/children)
        {
            PciDeviceEntry dev{};
            dev.add_ref(); // ref_count = 1
            {
                CapSlot rootless = CapSlot::create<FrameData>(
                    nullptr, CapRights::ALL, 0xA0000ULL, 1u, FRAME_FLAG_IS_DEVICE, retain_embedded(&dev));
                LC_CHECK_FALSE(dev.ref_count != 2);
                CapSlot moved(std::move(rootless));
                LC_CHECK_FALSE(!rootless.is_clean_null());
                LC_CHECK_FALSE(moved.type() != CapType::Frame || dev.ref_count != 2);
                const auto* f = moved.as<FrameData>();
                LC_CHECK_FALSE(!f || f->phys_base != 0xA0000ULL || f->owner_device != &dev);
            }
            LC_CHECK_FALSE(dev.ref_count != 1);

            CdtRoot root{};
            CapSlot sib1 = CapSlot::create<FrameData>(&root, CapRights::ALL, 0xB0000ULL, 1u);
            CapSlot mid  = CapSlot::create<FrameData>(&root, CapRights::ALL, 0xB1000ULL, 1u);
            CapSlot sib2 = CapSlot::create<FrameData>(&root, CapRights::ALL, 0xB2000ULL, 1u);
            CapSlot child = mid.create_child<FrameData>(CapRights::ALL, 0xB3000ULL, 1u);

            CapSlot mid_moved(std::move(mid));
            LC_CHECK_FALSE(!mid.is_clean_null());
            LC_CHECK_FALSE(root.first_child() != sib2.cdt().cdt_link() ||
                sib2.cdt().next_sibling() != mid_moved.cdt().cdt_link() ||
                mid_moved.cdt().next_sibling() != sib1.cdt().cdt_link());
            LC_CHECK_FALSE(child.cdt().resolve_parent() != mid_moved.cdt().cdt_header() ||
                !child.is_descendant_of(mid_moved));

            mid_moved.revoke_children();
            LC_CHECK_FALSE(!child.is_clean_null() || mid_moved.cdt().first_child() != nullptr);
            root.revoke_children();
            LC_CHECK_FALSE(!sib1.is_clean_null() || !sib2.is_clean_null() || !mid_moved.is_clean_null());
        }

        // 14c. CapSlot move assignment (overwrite w/ reparent, self-move, empty assign, cascade nullify)
        {
            PciDeviceEntry dev_old{}, dev_new{};
            dev_old.add_ref();
            dev_new.add_ref();
            {
                CdtRoot root{};
                CapSlot dst = CapSlot::create<FrameData>(
                    &root, CapRights::ALL, 0xC0000ULL, 1u, FRAME_FLAG_IS_DEVICE, retain_embedded(&dev_old));
                CapSlot child = dst.create_child<FrameData>(CapRights::ALL, 0xC1000ULL, 1u);
                CapSlot src = CapSlot::create<FrameData>(
                    &root, CapRights::ALL, 0xC2000ULL, 2u, FRAME_FLAG_IS_DEVICE, retain_embedded(&dev_new));

                dst = std::move(src);
                LC_CHECK_FALSE(!src.is_clean_null());
                LC_CHECK_FALSE(dev_old.ref_count != 1 || dev_new.ref_count != 2);
                LC_CHECK_FALSE(child.cdt().resolve_parent() != root.cdt_header());
                const auto* f = dst.as<FrameData>();
                LC_CHECK_FALSE(!f || f->phys_base != 0xC2000ULL || f->page_count != 2u);

                // Self move-assignment must be a safe no-op
                CapSlot& self = dst;
                dst = static_cast<CapSlot&&>(self);
                LC_CHECK_FALSE(!dst.is_valid() || dev_new.ref_count != 2 || dst.as<FrameData>() == nullptr);

                // Assigning an empty slot releases dst cleanly
                CapSlot empty_src{};
                dst = std::move(empty_src);
                LC_CHECK_FALSE(!dst.is_clean_null() || dev_new.ref_count != 1);
            }
            LC_CHECK_FALSE(dev_old.ref_count != 1 || dev_new.ref_count != 1);

            // Cascade reset during move-assignment: this->reset() nullifies live `other`
            // (~PlaceholderData() -> Thread::cancel_ipc() -> wt.ipc_wait_cslot.reset())
            {
                Thread wt(0);
                Endpoint ep{};
                CapSlot recv_parent = CapSlot::create<RecvEndpointData>(
                    nullptr, CapRights::ALL, retain_embedded(&ep)); // ref = 2
                auto recv_parent_ref = CapSlotRefOf<RecvEndpointData>::try_from(recv_parent);
                LC_CHECK_FALSE(!recv_parent_ref);
                wt.state = ThreadState::BlockedOnRecv;
                wt.blocking_ep = &ep;
                wt.ipc_wait_cslot = RecvEndpointData::create_bound_recv_waiter(*recv_parent_ref, &wt); // ref = 3
                ep.add_recv_waiter(&wt);
                CapSlot ph = CapSlot::create<PlaceholderData>(
                    &wt.recv_placeholder_root, CapRights::NONE, &wt);
                LC_CHECK_FALSE(ep.get_ref_count() != 3 || !ep.has_recv_waiters());

                ph = std::move(wt.ipc_wait_cslot);
                LC_CHECK_FALSE(!ph.is_clean_null() || !wt.ipc_wait_cslot.is_clean_null());
                LC_CHECK_FALSE(ep.has_recv_waiters() || ep.get_ref_count() != 2);
                recv_parent.reset();
                LC_CHECK_FALSE(ep.get_ref_count() != 1);
            }
        }

        // 14d. CapSlotOf<T> composition, move, move-assign & operator CapSlot() &&
        {
            static_assert(sizeof(SendNotifSlot) == 64 && alignof(SendNotifSlot) == 64 &&
                          __is_standard_layout(SendNotifSlot) && SendNotifSlot::verify_layout());

            Notification n{}; // ObjectHeader starts at ref_count = 1
            {
                CapSlot parent = CapSlot::create<SendNotificationData>(
                    nullptr, CapRights::ALL, retain_embedded(&n), 0x1ULL, 0ULL);
                SendNotifSlot s1 = parent.create_child_of<SendNotificationData>(
                    CapRights::ALL, retain_embedded(&n), 0x2ULL, 0ULL);
                LC_CHECK_FALSE(&s1.slot() != reinterpret_cast<CapSlot*>(&s1));
                LC_CHECK_FALSE(n.get_ref_count() != 3);
                LC_CHECK_FALSE(s1.cdt().resolve_parent() != parent.cdt().cdt_header());

                SendNotifSlot s2(std::move(s1));
                LC_CHECK_FALSE(!s1.is_clean_null() || !s2.is_valid() || n.get_ref_count() != 3);
                LC_CHECK_FALSE(parent.cdt().first_child() != s2.cdt().cdt_link());

                SendNotifSlot s3{};
                s3 = std::move(s2);
                LC_CHECK_FALSE(!s2.is_clean_null() || s3.get() == nullptr || s3.get()->mask[0] != 0x2ULL);

                // Implicit conversion operator CapSlot() &&
                CapSlot generic = std::move(s3);
                LC_CHECK_FALSE(!s3.is_clean_null() || generic.type() != CapType::SendNotification);
                LC_CHECK_FALSE(generic.as<SendNotificationData>() == nullptr || n.get_ref_count() != 3);
                LC_CHECK_FALSE(parent.cdt().first_child() != generic.cdt().cdt_link());

                parent.revoke_children();
                LC_CHECK_FALSE(!generic.is_clean_null() || n.get_ref_count() != 2);
            }
            LC_CHECK_FALSE(n.get_ref_count() != 1);
        }

        // 14e. CapSlotRefOf<T>::try_from(), VSpace/PageTable match, const conversion & optional reassign
        {
            test_ram->reset();
            RefPtr<PageTableObject> pt1 = test_ram->retype_pagetable(1);
            RefPtr<PageTableObject> pt4 = test_ram->retype_pagetable(4);
            LC_CHECK_FALSE(!pt1 || !pt4);

            constexpr CapRights pt_r = CapRights::for_pagetable(
                SlotRights::DUPLICATE | SlotRights::REVOKE,
                CommRights::GRANT,
                ObjectRights::PageTable::MAP | ObjectRights::PageTable::BIND_VSPACE);
            CapSlot pt_slot = CapSlot::create<PageTableData>(
                test_ram->children_root_ptr(), CapType::PageTable, pt_r, std::move(pt1));
            CapSlot vs_slot = CapSlot::create<PageTableData>(
                test_ram->children_root_ptr(), CapType::VSpace, pt_r, std::move(pt4));
            CapSlot empty_slot{};

            LC_CHECK_FALSE(CapSlotRefOf<PageTableData>::try_from(static_cast<CapSlot*>(nullptr)).has_value());
            LC_CHECK_FALSE(CapSlotRefOf<PageTableData>::try_from(empty_slot).has_value());
            LC_CHECK_FALSE(CapSlotRefOf<FrameData>::try_from(pt_slot).has_value());

            auto ref_opt = CapSlotRefOf<PageTableData>::try_from(pt_slot);
            LC_CHECK_FALSE(!ref_opt);
            auto ref = *ref_opt;
            LC_CHECK_FALSE(&ref.slot() != &pt_slot || &ref.data() != pt_slot.as<PageTableData>());
            LC_CHECK_FALSE(ref->self_pt.get() != (*ref).self_pt.get());
            LC_CHECK_FALSE(ref.rights() != pt_r);
            LC_CHECK_FALSE(!ref.has_slot_right(SlotRights::DUPLICATE | SlotRights::REVOKE));
            LC_CHECK_FALSE(!ref.has_comm_right(CommRights::GRANT) || ref.has_comm_right(CommRights::GRANT_REPLY));
            LC_CHECK_FALSE(!ref.has_right(ObjectRights::PageTable::MAP) || ref.has_right(ObjectRights::PageTable::UNMAP));

            // Implicit non-const -> const conversion and const CapSlot construction
            CapSlotRefOf<const PageTableData> cref = ref;
            LC_CHECK_FALSE(&cref.slot() != &pt_slot || &cref.data() != &ref.data());
            const CapSlot& const_vs = vs_slot;
            auto cvs_opt = CapSlotRefOf<const PageTableData>::try_from(const_vs);
            LC_CHECK_FALSE(!cvs_opt || !(*cvs_opt).has_right(ObjectRights::PageTable::BIND_VSPACE));

            // Reassignment of std::optional<CapSlotRefOf<T>> (verifies pointer members allow move-assign)
            ref_opt = CapSlotRefOf<PageTableData>::try_from(&vs_slot);
            LC_CHECK_FALSE(!ref_opt || &(*ref_opt).slot() != &vs_slot);

            test_ram->reset();
        }

        // 14f. CapSlot::derive / derive_via / derive_unchecked & SendNotificationData::create_bound_notif
        {
            test_ram->reset();

            // 1. CapSlot::derive()
            constexpr CapRights frame_reduced = CapRights::for_frame(
                SlotRights::DUPLICATE | SlotRights::REVOKE,
                CommRights::GRANT,
                ObjectRights::Memory::READ);
            CapSlot frame_src = CapSlot::create<FrameData>(nullptr, frame_reduced, 0x2000u, 1u);
            auto frame_dup = frame_src.derive();
            LC_CHECK_FALSE(!frame_dup || frame_dup->rights() != frame_reduced);
            LC_CHECK_FALSE(frame_dup->cdt().resolve_parent() != frame_src.cdt().cdt_header());

            constexpr CapRights frame_sub = CapRights::for_frame(
                SlotRights::REVOKE, CommRights::NONE, ObjectRights::Memory::READ);
            auto frame_sub_dup = frame_src.derive(frame_sub);
            LC_CHECK_FALSE(!frame_sub_dup || frame_sub_dup->rights() != frame_sub);

            constexpr CapRights frame_escalated = CapRights::for_frame(
                SlotRights::DUPLICATE | SlotRights::REVOKE,
                CommRights::GRANT,
                ObjectRights::Memory::READ | ObjectRights::Memory::WRITE);
            LC_CHECK_FALSE(frame_src.derive(frame_escalated).has_value());
            LC_CHECK_FALSE(frame_sub_dup->derive().has_value()); // lacks DUPLICATE
            LC_CHECK_FALSE(frame_src.derive(CapRights::ALL, 0x1ULL, 0ULL).has_value()); // badge on Frame

            CapSlot null_slot{};
            LC_CHECK_FALSE(null_slot.derive().has_value());
            Thread dummy_t(0);
            CapSlot placeholder_slot = CapSlot::create<PlaceholderData>(nullptr, CapRights::ALL, &dummy_t);
            LC_CHECK_FALSE(placeholder_slot.derive().has_value());
            placeholder_slot.reset();

            // Bound* slot cannot be derived
            RefPtr<PageTableObject> pt4_ref = test_ram->retype_pagetable(4);
            LC_CHECK_FALSE(!pt4_ref);
            CapSlot vs_src = CapSlot::create<PageTableData>(
                test_ram->children_root_ptr(), CapType::VSpace, CapRights::ALL, std::move(pt4_ref));
            auto vs_ref = CapSlotRefOf<PageTableData>::try_from(vs_src);
            LC_CHECK_FALSE(!vs_ref);
            BoundVSpaceSlot bound_vs = PageTableData::create_bound_vspace(*vs_ref, &dummy_t);
            LC_CHECK_FALSE(bound_vs.slot().derive().has_value());
            LC_CHECK_FALSE(bound_vs.slot().derive_unchecked().has_value());

            // SendEndpoint badge minting & object rights clearing
            Endpoint ep{};
            constexpr CapRights ep_rights = CapRights::from_parts(
                SlotRights::DUPLICATE | SlotRights::REVOKE, CommRights::GRANT, 0xFFu);
            CapSlot send_ep = CapSlot::create<SendEndpointData>(
                nullptr, ep_rights, retain_embedded(&ep), 0ULL, 0ULL);
            auto badged_ep = send_ep.derive(ep_rights, 0x1234ULL, 0ULL);
            LC_CHECK_FALSE(!badged_ep || badged_ep->rights().object != 0);
            const auto* sep = badged_ep->as<SendEndpointData>();
            LC_CHECK(sep != nullptr && sep->badge == 0x1234ULL);
            LC_CHECK_FALSE(send_ep.derive(ep_rights, 0x1ULL, 0x2ULL).has_value()); // badge_hi != 0
            LC_CHECK_FALSE(badged_ep->derive(ep_rights, 0x5678ULL, 0ULL).has_value()); // re-badge denied

            // SendNotification 128-bit mask minting & object rights clearing
            Notification notif{};
            constexpr CapRights notif_rights = CapRights::from_parts(
                SlotRights::DUPLICATE | SlotRights::REVOKE, CommRights::GRANT, 0xFFu);
            CapSlot send_notif = CapSlot::create<SendNotificationData>(
                nullptr, notif_rights, retain_embedded(&notif), 0ULL, 0ULL);
            auto masked_notif = send_notif.derive(notif_rights, 0xAAULL, 0xBBULL);
            LC_CHECK_FALSE(!masked_notif || masked_notif->rights().object != 0);
            const auto* sn = masked_notif->as<SendNotificationData>();
            LC_CHECK(sn != nullptr && sn->mask[0] == 0xAAULL && sn->mask[1] == 0xBBULL);
            LC_CHECK_FALSE(masked_notif->derive(notif_rights, 0x1ULL, 0ULL).has_value()); // re-mask denied

            // 2. CapSlot::derive_via(receiver, ...)
            // Same kernel object: bounded by both this and receiver rights
            CapSlot frame_recv = CapSlot::create<FrameData>(nullptr, frame_sub, 0x2000u, 1u);
            LC_CHECK_FALSE(frame_src.derive_via(frame_recv, CapRights::ALL).has_value());
            LC_CHECK_FALSE(frame_src.derive_via(frame_recv, frame_reduced).has_value());
            auto frame_via_same = frame_src.derive_via(frame_recv, frame_sub);
            LC_CHECK_FALSE(!frame_via_same || frame_via_same->rights() != frame_sub);

            // CNode receiver with INSERT: checks slot/comm subset, preserves source object rights
            RefPtr<CNode> cn_ins_ref = test_ram->retype_cnode(2);
            RefPtr<CNode> cn_noins_ref = test_ram->retype_cnode(2);
            LC_CHECK_FALSE(!cn_ins_ref || !cn_noins_ref);
            CapSlot cn_ins = CapSlot::create<CNodeData>(
                test_ram->children_root_ptr(),
                CapRights::for_cnode(SlotRights::ALL, CommRights::ALL, ObjectRights::CNode::INSERT),
                std::move(cn_ins_ref));
            CapSlot cn_noins = CapSlot::create<CNodeData>(
                test_ram->children_root_ptr(),
                CapRights::for_cnode(SlotRights::ALL, CommRights::ALL, ObjectRights::CNode::REMOVE),
                std::move(cn_noins_ref));

            constexpr CapRights req_slot_comm_only = CapRights::for_frame(
                SlotRights::REVOKE, CommRights::NONE, ObjectRights::Memory::WRITE);
            auto frame_via_cn = frame_src.derive_via(cn_ins, req_slot_comm_only);
            LC_CHECK_FALSE(!frame_via_cn);
            LC_CHECK_FALSE(frame_via_cn->rights().slot != SlotRights::REVOKE ||
                frame_via_cn->rights().comm != CommRights::NONE ||
                frame_via_cn->rights().object != frame_reduced.object);
            LC_CHECK_FALSE(frame_src.derive_via(cn_noins, req_slot_comm_only).has_value());
            // Unrelated non-CNode receiver rejected
            LC_CHECK_FALSE(frame_src.derive_via(send_ep, frame_sub).has_value());

            // 3. CapSlot::derive_unchecked()
            auto unchecked_dup = frame_sub_dup->derive_unchecked();
            LC_CHECK_FALSE(!unchecked_dup || unchecked_dup->rights() != frame_sub);
            LC_CHECK_FALSE(unchecked_dup->cdt().resolve_parent() != frame_sub_dup->cdt().cdt_header());
            LC_CHECK_FALSE(null_slot.derive_unchecked().has_value());
            CapSlot ph2 = CapSlot::create<PlaceholderData>(nullptr, CapRights::ALL, &dummy_t);
            LC_CHECK_FALSE(ph2.derive_unchecked().has_value());
            ph2.reset();

            // 4. SendNotificationData::create_bound_notif
            auto unmasked_ref = CapSlotRefOf<SendNotificationData>::try_from(send_notif);
            LC_CHECK_FALSE(!unmasked_ref);
            SendNotifSlot bound_default = SendNotificationData::create_bound_notif(
                *unmasked_ref, NotifMask{0x11ULL, 0x22ULL});
            LC_CHECK_FALSE(!bound_default.get() ||
                bound_default.get()->mask[0] != 0x11ULL ||
                bound_default.get()->mask[1] != 0x22ULL);
            LC_CHECK_FALSE(bound_default.cdt().resolve_parent() != send_notif.cdt().cdt_header());

            auto masked_ref = CapSlotRefOf<SendNotificationData>::try_from(*masked_notif);
            LC_CHECK_FALSE(!masked_ref);
            SendNotifSlot bound_preserved = SendNotificationData::create_bound_notif(
                *masked_ref, NotifMask{0x99ULL, 0x88ULL});
            LC_CHECK_FALSE(!bound_preserved.get() ||
                bound_preserved.get()->mask[0] != 0xAAULL ||
                bound_preserved.get()->mask[1] != 0xBBULL);

            send_notif.revoke_children();
            LC_CHECK_FALSE(!bound_default.is_null() || !bound_preserved.is_null());

            bound_vs.reset();
            test_ram->reset();
        }
    }


    // -------------------------------------------------------------------------
    // Test 14g: PinnedCap & PinnedCapRefOf (non-CDT Tx 0 RefPtr pinning)
    // -------------------------------------------------------------------------
    {
        static_assert(sizeof(PinnedCap) == 40 && alignof(PinnedCap) == 8 && __is_standard_layout(PinnedCap));
        test_ram->reset();

        // 1. Frame, CNode, SendNotification, PageTable/VSpace: zero CDT mutation + RefPtr survival
        {
            PciDeviceEntry dev{};
            dev.add_ref(); // ref_count = 1
            RefPtr<CNode> cn_ref = test_ram->retype_cnode(2);
            RefPtr<PageTableObject> pt4_ref = test_ram->retype_pagetable(4);
            Notification notif{};
            LC_CHECK_FALSE(!cn_ref || !pt4_ref);
            CNode* cn_ptr = cn_ref.get();
            PageTableObject* pt4_ptr = pt4_ref.get();

            CapSlot frame_slot = CapSlot::create<FrameData>(
                nullptr,
                CapRights::for_frame(SlotRights::DUPLICATE, CommRights::GRANT, ObjectRights::Memory::READ),
                0xE2000000ULL, 2u, FRAME_FLAG_IS_DEVICE, retain_embedded(&dev)); // dev rc = 2
            CapSlot frame_child = frame_slot.create_child<FrameData>(CapRights::ALL, 0xE2000000ULL, 1u);
            CapSlot cn_slot = CapSlot::create<CNodeData>(
                test_ram->children_root_ptr(), CapRights::ALL, std::move(cn_ref));
            CapSlot sn_slot = CapSlot::create<SendNotificationData>(
                nullptr,
                CapRights::for_send_notification(SlotRights::DUPLICATE, CommRights::GRANT),
                retain_embedded(&notif), 0x11ULL, 0x22ULL);
            CapSlot vs_slot = CapSlot::create<PageTableData>(
                test_ram->children_root_ptr(),
                CapType::VSpace,
                CapRights::for_pagetable(SlotRights::DUPLICATE, CommRights::GRANT, ObjectRights::PageTable::BIND_VSPACE),
                std::move(pt4_ref));

            const CdtLink* orig_first = frame_slot.cdt().first_child();
            const bool orig_linked = frame_slot.cdt().is_linked();
            const CdtLink* orig_next = frame_slot.cdt().next_sibling();

            auto f_pin = PinnedCap::try_from(frame_slot);
            auto cn_pin = PinnedCap::try_from(cn_slot);
            auto sn_pin = PinnedCap::try_from(sn_slot);
            auto vs_pin = PinnedCap::try_from(vs_slot);
            LC_CHECK_FALSE(!f_pin || !cn_pin || !sn_pin || !vs_pin);

            // CDT of source slots must be completely untouched
            LC_CHECK_FALSE(frame_slot.cdt().first_child() != orig_first ||
                           frame_slot.cdt().is_linked() != orig_linked ||
                           frame_slot.cdt().next_sibling() != orig_next);
            LC_CHECK_FALSE(dev.ref_count != 3 || cn_ptr->get_ref_count() != 2 ||
                           notif.get_ref_count() != 3 || pt4_ptr->get_ref_count() != 2);

            // PinnedCapRefOf type checks and rights forwarding
            auto f_ref = PinnedCapRefOf<FrameData>::try_from(*f_pin);
            auto sn_ref = PinnedCapRefOf<SendNotificationData>::try_from(*sn_pin);
            auto vs_ref = PinnedCapRefOf<PageTableData>::try_from(*vs_pin);
            LC_CHECK_FALSE(!f_ref || !sn_ref || !vs_ref);
            LC_CHECK_FALSE(PinnedCapRefOf<CNodeData>::try_from(*f_pin).has_value());
            LC_CHECK_FALSE(!f_ref->has_right(ObjectRights::Memory::READ) ||
                           f_ref->has_right(ObjectRights::Memory::WRITE));
            LC_CHECK_FALSE((*sn_ref)->mask[0] != 0x11ULL || (*sn_ref)->mask[1] != 0x22ULL);
            LC_CHECK_FALSE(!vs_ref->has_right(ObjectRights::PageTable::BIND_VSPACE));

            // Original slot reset keeps objects alive while PinnedCap lives
            frame_child.reset();
            frame_slot.reset();
            cn_slot.reset();
            sn_slot.reset();
            vs_slot.reset();
            LC_CHECK_FALSE(dev.ref_count != 2 || cn_ptr->get_ref_count() != 1 ||
                           notif.get_ref_count() != 2 || pt4_ptr->get_ref_count() != 1);

            // Move constructor and move assignment
            PinnedCap f_moved(std::move(*f_pin));
            LC_CHECK_FALSE(!f_pin->is_null() || !f_moved.is_valid() || dev.ref_count != 2);
            f_moved = std::move(*cn_pin);
            LC_CHECK_FALSE(!cn_pin->is_null() || f_moved.type() != CapType::CNode);
            LC_CHECK_FALSE(dev.ref_count != 1 || cn_ptr->get_ref_count() != 1);

            // Self move-assignment is a safe no-op
            PinnedCap& self_pin = f_moved;
            f_moved = static_cast<PinnedCap&&>(self_pin);
            LC_CHECK_FALSE(f_moved.type() != CapType::CNode || cn_ptr->get_ref_count() != 1);

            f_moved.reset();
            sn_pin->reset();
            vs_pin->reset();
            LC_CHECK_FALSE(notif.get_ref_count() != 1);
        }

        // 2. Reject Null, Placeholder, and Bound* slots
        {
            CapSlot null_slot{};
            LC_CHECK_FALSE(PinnedCap::try_from(null_slot).has_value());
            LC_CHECK_FALSE(PinnedCap::try_from(static_cast<const CapSlot*>(nullptr)).has_value());

            Thread dummy_t(0);
            CapSlot ph = CapSlot::create<PlaceholderData>(nullptr, CapRights::ALL, &dummy_t);
            LC_CHECK_FALSE(PinnedCap::try_from(ph).has_value());
            ph.reset();

            RefPtr<PageTableObject> pt4_ref = test_ram->retype_pagetable(4);
            LC_CHECK_FALSE(!pt4_ref);
            CapSlot vs_src = CapSlot::create<PageTableData>(
                test_ram->children_root_ptr(), CapType::VSpace, CapRights::ALL, std::move(pt4_ref));
            auto vs_ref = CapSlotRefOf<PageTableData>::try_from(vs_src);
            LC_CHECK_FALSE(!vs_ref);
            BoundVSpaceSlot bound_vs = PageTableData::create_bound_vspace(*vs_ref, &dummy_t);
            LC_CHECK_FALSE(PinnedCap::try_from(bound_vs.slot()).has_value());
            bound_vs.reset();
            vs_src.reset();
        }

        test_ram->reset();
    }


    return LifecycleTestResult{};
}

} // namespace oz
