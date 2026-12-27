#pragma once

#include "arch/x86_64/MmuOps.hpp"
#include "tests/lifecycle/LifecycleTestSupport.hpp"
#include "core/cap/Capability.hpp"
#include "core/cap/CapOperations.hpp"
#include "core/mem/PageTableObject.hpp"
#include "core/mem/IOPageTableObject.hpp"
#include "core/mem/RamObject.hpp"
#include "core/device/DeviceManager.hpp"
#include "core/device/IoApic.hpp"
#include "core/device/IRQDispatch.hpp"
#include "core/ipc/Endpoint.hpp"
#include "core/ipc/Notification.hpp"
#include "core/sched/Thread.hpp"
#include "core/sched/Scheduler.hpp"
#include "hardware/ACPI.hpp"
#include "hardware/IOMMU.hpp"
#include "hardware/x86_64.hpp"
#include "memory/IFrameManager.hpp"
#include "utils/LockAnnotations.hpp"
#include "utils/Lockdep.hpp"
#include "utils/Locked.hpp"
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

[[gnu::noinline]] inline LifecycleTestResult test_irq_and_hardware_lifecycle(RamObject* test_ram) {
    constexpr const char* suite_name = "irq_and_hardware";

    // -------------------------------------------------------------------------
    // Test 10: IDT/TSS IST vectors, irq::registerHandler checks, std::has_single_bit, Cptr
    // -------------------------------------------------------------------------
    {
        LC_CHECK_FALSE(oz::x86_64::getIdtEntryIst(2) != 2);  // NMI -> IST2
        LC_CHECK_FALSE(oz::x86_64::getIdtEntryIst(8) != 1);  // #DF -> IST1
        LC_CHECK_FALSE(oz::x86_64::getIdtEntryIst(18) != 3); // #MC -> IST3

        std::uint64_t df_ist = oz::x86_64::getTssIst(1);
        std::uint64_t nmi_ist = oz::x86_64::getTssIst(2);
        std::uint64_t mc_ist = oz::x86_64::getTssIst(3);
        LC_CHECK_FALSE(df_ist == 0 || nmi_ist == 0 || mc_ist == 0);
        LC_CHECK_FALSE((df_ist & 0xFULL) != 0 || (nmi_ist & 0xFULL) != 0 || (mc_ist & 0xFULL) != 0);
        LC_CHECK_FALSE(df_ist == nmi_ist || df_ist == mc_ist || nmi_ist == mc_ist);

        IRQHandler dummy1, dummy2;
        LC_CHECK_FALSE(oz::irq::registerHandler(0, &dummy1));
        LC_CHECK_FALSE(oz::irq::registerHandler(31, &dummy1));
        LC_CHECK_FALSE(oz::irq::isValidUserVector(32) || oz::irq::isValidUserVector(252) ||
                       oz::irq::isValidUserVector(253) || oz::irq::isValidUserVector(254) ||
                       oz::irq::isValidUserVector(255));
        LC_CHECK_FALSE(!oz::irq::isValidUserVector(33) || !oz::irq::isValidUserVector(251));
        LC_CHECK_FALSE(oz::irq::registerHandler(32, &dummy1));
        LC_CHECK_FALSE(oz::irq::registerHandler(252, &dummy1));
        LC_CHECK_FALSE(oz::irq::registerHandler(253, &dummy1));
        LC_CHECK_FALSE(oz::irq::registerHandler(254, &dummy1));
        LC_CHECK_FALSE(oz::irq::registerHandler(255, &dummy1));
        LC_CHECK_FALSE(oz::irq::registerHandler(250, nullptr));
        LC_CHECK_FALSE(!oz::irq::registerHandler(250, &dummy1));
        LC_CHECK_FALSE(oz::irq::registerHandler(250, &dummy2));
        LC_CHECK_FALSE(oz::irq::getHandler(250) != &dummy1);
        LC_CHECK_FALSE(!oz::irq::unregisterHandler(250, &dummy1));
        LC_CHECK_FALSE(oz::irq::getHandler(250) != nullptr);

        // Re-initializing an inactive IRQHandler via init() must preserve clean state without panicking
        dummy1.init(250);
        dummy1.init(251);
        LC_CHECK_FALSE(dummy1.get_vector() != 251 || !dummy1.isMasked() || dummy1.isRegistered());

        LC_CHECK_FALSE(std::has_single_bit(0ULL) || !std::has_single_bit(1ULL) || !std::has_single_bit(2ULL) ||
            std::has_single_bit(3ULL) || !std::has_single_bit(4ULL) ||
            !std::has_single_bit(1ULL << 63) || std::has_single_bit(~0ULL));

        std::uint64_t enc = encode_root_slot(5, 12);
        LC_CHECK_FALSE(enc == CPTR_NULL || encode_root_slot(5, 64) != CPTR_NULL);
        LC_CHECK_FALSE(to_root_cptr(5, 0) != CPTR_NULL || to_root_cptr(5, 63) != CPTR_NULL);
        LC_CHECK_FALSE(to_root_cptr(5, 12) != enc || to_root_cptr(enc, 12) != enc);
    }


    // -------------------------------------------------------------------------
    // Test 11: C++20 Result assignment, BAR shadow release & IOMMU/Switch invariants
    // -------------------------------------------------------------------------
    {
        // 11a. BAR Frame PtFrameShadow release (dedicated CdtLeaf<RefPtr<PciDeviceEntry>>)
        test_ram->reset();
        RefPtr<PageTableObject> pt_bar_ref = test_ram->retype_pagetable(1);
        LC_CHECK_FALSE(!pt_bar_ref);
        PageTableObject* pt_bar = pt_bar_ref.get();
        PciDeviceEntry dummy_dev{};
        dummy_dev.add_ref(); // ref_count = 1
        CapSlot pt_bar_cap = CapSlot::create<PageTableData>(test_ram->children_root_ptr(), CapType::PageTable, CapRights::ALL, std::move(pt_bar_ref));
        CapSlot bar_frame_cap = CapSlot::create<FrameData>(
            test_ram->children_root_ptr(), CapRights::ALL,
            0xE0000000ULL, 1u, FRAME_FLAG_IS_DEVICE, retain_embedded(&dummy_dev)); // ref = 2
        LC_CHECK_FALSE(pt_bar->map_frame(7, &bar_frame_cap, 0, MapFrameFlags::WRITABLE) != 0); // ref = 3
        LC_CHECK_FALSE(!pt_bar->frame_shadow_slots()[7].is_pt_frame_shadow() || pt_bar->frame_shadow_slots()[7].data().device() != &dummy_dev);
        LC_CHECK_FALSE(dummy_dev.ref_count != 3);
        LC_CHECK_FALSE(pt_bar->unmap_entry(7) != 0); // ref = 2
        LC_CHECK_FALSE(dummy_dev.ref_count != 2 || pt_bar->frame_shadow_slots()[7].is_pt_frame_shadow() || pt_bar->frame_shadow_slots()[7].data() != nullptr);
        bar_frame_cap.reset(); // ref = 1
        pt_bar_cap.reset();
        LC_CHECK_FALSE(dummy_dev.ref_count != 1);
        test_ram->reset();

        // 11b. Result<NonTrivial, OzError> 4 assignment combinations + self-assignment
        struct NonTrivialCounter {
            int val{0};
            int* alive_cnt{nullptr};
            NonTrivialCounter(int v, int* c) : val(v), alive_cnt(c) { ++(*alive_cnt); }
            NonTrivialCounter(const NonTrivialCounter& o) : val(o.val), alive_cnt(o.alive_cnt) { ++(*alive_cnt); }
            NonTrivialCounter(NonTrivialCounter&& o) noexcept : val(o.val), alive_cnt(o.alive_cnt) { ++(*alive_cnt); }
            ~NonTrivialCounter() { --(*alive_cnt); }
        };
        int live = 0;
        {
            using R = Result<NonTrivialCounter, OzError>;
            R r_ok1(NonTrivialCounter(10, &live));
            R r_ok2(NonTrivialCounter(20, &live));
            R r_err1(OzError::InvalidArgument);
            R r_err2(OzError::PermissionDenied);
            LC_CHECK_FALSE(live != 2);

            r_ok1 = r_ok2;   // Ok <- Ok
            LC_CHECK_FALSE(!r_ok1.is_ok() || r_ok1.value().val != 20 || live != 2);
            r_ok1 = r_err1;  // Ok <- Err
            LC_CHECK_FALSE(!r_ok1.is_err() || r_ok1.error() != OzError::InvalidArgument || live != 1);
            r_err2 = r_err1; // Err <- Err
            LC_CHECK_FALSE(!r_err2.is_err() || r_err2.error() != OzError::InvalidArgument || live != 1);
            r_err2 = r_ok2;  // Err <- Ok
            LC_CHECK_FALSE(!r_err2.is_ok() || r_err2.value().val != 20 || live != 2);

            // Self-assignment (copy and move)
            R& self_ref = r_err2;
            r_err2 = self_ref;
            LC_CHECK_FALSE(!r_err2.is_ok() || r_err2.value().val != 20 || live != 2);
            r_err2 = static_cast<R&&>(self_ref);
            LC_CHECK_FALSE(!r_err2.is_ok() || r_err2.value().val != 20 || live != 2);

            // Move assignments across Ok/Err
            r_err2 = R(OzError::Timeout);
            LC_CHECK_FALSE(!r_err2.is_err() || r_err2.error() != OzError::Timeout || live != 1);
            r_err2 = R(NonTrivialCounter(30, &live));
            LC_CHECK_FALSE(!r_err2.is_ok() || r_err2.value().val != 30 || live != 2);
        }
        LC_CHECK_FALSE(live != 0);

        // 11c. PCIe Switch Union-Find isolation (single-level & multi-level)
        {
            PciDeviceEntry devs[11]{};
            // 0: Root Switch Upstream Port (bus 1 -> sec 2..8)
            devs[0].is_bridge = true; devs[0].is_pcie = true; devs[0].device_port_type = 5;
            devs[0].bus = 1; devs[0].secondary_bus = 2; devs[0].subordinate_bus = 8;
            // 1: Non-ACS Downstream Port D1 (bus 2 -> sec 3..3), 2: Endpoint E1 (bus 3)
            devs[1].is_bridge = true; devs[1].is_pcie = true; devs[1].device_port_type = 6;
            devs[1].bus = 2; devs[1].dev = 0; devs[1].secondary_bus = 3; devs[1].subordinate_bus = 3; devs[1].acs_isolated = false;
            devs[2].is_bridge = false; devs[2].bus = 3;
            // 3: Non-ACS Downstream Port D2 (bus 2 -> sec 4..4), 4: Endpoint E2 (bus 4)
            devs[3].is_bridge = true; devs[3].is_pcie = true; devs[3].device_port_type = 6;
            devs[3].bus = 2; devs[3].dev = 1; devs[3].secondary_bus = 4; devs[3].subordinate_bus = 4; devs[3].acs_isolated = false;
            devs[4].is_bridge = false; devs[4].bus = 4;
            // 5: ACS-isolated Downstream Port D3 (bus 2 -> sec 5..7)
            devs[5].is_bridge = true; devs[5].is_pcie = true; devs[5].device_port_type = 6;
            devs[5].bus = 2; devs[5].dev = 2; devs[5].secondary_bus = 5; devs[5].subordinate_bus = 7; devs[5].acs_isolated = true;
            // 6: Nested Switch Upstream Port U1 (bus 5 -> sec 6..7)
            devs[6].is_bridge = true; devs[6].is_pcie = true; devs[6].device_port_type = 5;
            devs[6].bus = 5; devs[6].secondary_bus = 6; devs[6].subordinate_bus = 7;
            // 7: Nested non-ACS Downstream Port D4 (bus 6 -> sec 7..7), 8: Endpoint E3 (bus 7)
            devs[7].is_bridge = true; devs[7].is_pcie = true; devs[7].device_port_type = 6;
            devs[7].bus = 6; devs[7].secondary_bus = 7; devs[7].subordinate_bus = 7; devs[7].acs_isolated = false;
            devs[8].is_bridge = false; devs[8].bus = 7;
            // 9: ACS-isolated Downstream Port D5 (bus 2 -> sec 8..8), 10: Endpoint E4 (bus 8)
            devs[9].is_bridge = true; devs[9].is_pcie = true; devs[9].device_port_type = 6;
            devs[9].bus = 2; devs[9].dev = 3; devs[9].secondary_bus = 8; devs[9].subordinate_bus = 8; devs[9].acs_isolated = true;
            devs[10].is_bridge = false; devs[10].bus = 8;

            std::size_t uf[11]{};
            build_iommu_groups_uf(devs, 11, uf);
            auto find_root = [&](std::size_t x) {
                while (uf[x] != x) x = uf[x];
                return x;
            };
            // E1 and E2 share group with U0; E3 (nested switch) and E4 (ACS port) stay isolated
            LC_CHECK_FALSE(find_root(2) != find_root(4));
            LC_CHECK_FALSE(find_root(2) != find_root(0));
            LC_CHECK_FALSE(find_root(8) == find_root(2));
            LC_CHECK_FALSE(find_root(8) != find_root(6));
            LC_CHECK_FALSE(find_root(10) == find_root(2) || find_root(10) == find_root(8));
        }

        // 11d. Multi-DRHD no-fallback & QI ring full invariants
        LC_CHECK_FALSE(oz::iommu::test_iommu_internal_invariants() != 0);

        // 11e. derive_bar_frame LAPIC / DRHD MMIO overlap rejection
        {
            PciDeviceEntry overlap_dev{};
            overlap_dev.add_ref();
            overlap_dev.bars[0].valid = true;
            overlap_dev.bars[0].phys_base = 0xFEE00000ULL;
            overlap_dev.bars[0].size = 4096ULL;
            CapSlot odest_cap;
            CapSlot odev_cap = CapSlot::create<DeviceData>(nullptr, CapRights::ALL, retain_embedded(&overlap_dev), overlap_dev.segment_bdf());
            LC_CHECK_FALSE(overlap_dev.derive_bar_frame(0, &odev_cap, &odest_cap) != SYS_ERR_PERM);
            if (oz::iommu::drhd_count() > 0) {
                overlap_dev.bars[0].phys_base = oz::iommu::drhd_mmio_base(0) & ~0xFFFULL;
                LC_CHECK_FALSE(overlap_dev.derive_bar_frame(0, &odev_cap, &odest_cap) != SYS_ERR_PERM);
            }
            odev_cap.reset();
        }

        // 11f. PciDeviceEntry FLR state machine, ACS re-enable, ATS disable & IRQHandler exclusive MSI bind
        {
            test_ram->reset();
            PhysFrame cfg_phys{};
            void* cfg_ptr = test_ram->alloc_back_pages(1, cfg_phys, true);
            LC_CHECK_FALSE(!cfg_ptr);
            auto cfg_virt = reinterpret_cast<std::uintptr_t>(cfg_ptr);

            auto w16 = [&](std::uint16_t off, std::uint16_t v) {
                *reinterpret_cast<volatile std::uint16_t*>(cfg_virt + off) = v;
            };
            auto w32 = [&](std::uint16_t off, std::uint32_t v) {
                *reinterpret_cast<volatile std::uint32_t*>(cfg_virt + off) = v;
            };
            auto r16 = [&](std::uint16_t off) -> std::uint16_t {
                return *reinterpret_cast<const volatile std::uint16_t*>(cfg_virt + off);
            };

            w16(0x06, 1U << 4);        // Status: Capabilities List
            *reinterpret_cast<volatile std::uint8_t*>(cfg_virt + 0x34) = 0x40;
            w16(0x40, 0x0010U);        // PCIe Cap ID=0x10, Next=0
            w32(0x44, 1U << 28);       // DevCap: FLR supported
            w32(0x100, 0x000DU | (0x120U << 20)); // ExtCap ACS(0x000D) -> next 0x120
            w16(0x104, 0x001FU);       // ACS Cap: SV|TB|RR|CR|UF
            w16(0x106, 0x0000U);       // ACS Ctrl: cleared (simulating post-FLR reset)
            w32(0x120, 0x000FU);       // ExtCap ATS(0x000F) -> next 0
            w16(0x126, 1U << 15);      // ATS Ctrl: Enable=1 (must be cleared after FLR)

            PciDeviceEntry flr_dev{};
            flr_dev.is_pcie = true;
            flr_dev.has_flr = true;
            flr_dev.is_multifunction = true;
            flr_dev.pcie_cap_offset = 0x40;
            flr_dev.acs_isolated = true; // Was isolated prior to FLR
            flr_dev.config_virt = cfg_virt;
            flr_dev.msi.present = true;
            flr_dev.msi.cap_offset = 0x80;

            LC_CHECK_FALSE(flr_dev.reset_flr(1) != SYS_ERR_INVALID_STATE);
            LC_CHECK_FALSE(flr_dev.reset_flr(0) != 0 || !flr_dev.flr_in_progress);
            LC_CHECK_FALSE(flr_dev.reset_flr(0) != SYS_ERR_BUSY);

            std::uint32_t tmp_cfg = 0;
            LC_CHECK_FALSE(flr_dev.read_config(0x00, 2, tmp_cfg) != SYS_ERR_BUSY);
            LC_CHECK_FALSE(flr_dev.write_config(0x0C, 1, 0) != SYS_ERR_BUSY);
            CapSlot dummy_irq_slot;
            LC_CHECK_FALSE(flr_dev.configure_msi(0, &dummy_irq_slot) != SYS_ERR_BUSY);

            // Before 100ms elapsed: phase=1 must return SYS_ERR_BUSY
            flr_dev.flr_start_tsc = oz::x86_64::rdtsc();
            LC_CHECK_FALSE(flr_dev.reset_flr(1) != SYS_ERR_BUSY);

            // Simulate >100ms elapsed
            flr_dev.flr_start_tsc = 0;
            LC_CHECK_FALSE(flr_dev.reset_flr(1) != 0 || flr_dev.flr_in_progress);
            LC_CHECK_FALSE(!flr_dev.acs_isolated || (r16(0x106) & 0x001DU) != 0x001DU);
            LC_CHECK_FALSE((r16(0x126) & (1U << 15)) != 0);

            // Exclusive IRQHandler ownership check in configure_msi (checked before IRTE allocation)
            IRQHandler excl_irq;
            excl_irq.init(120, 0);
            excl_irq.setHwMaskOwner(&flr_dev, 0, nullptr);
            PciDeviceEntry other_dev{};
            other_dev.config_virt = cfg_virt;
            other_dev.msi.present = true;
            CapSlot irq_cap = CapSlot::create<IRQHandlerData>(cpu_irq_cdt_root_ptr(), CapRights::ALL, 120ULL, &excl_irq);
            LC_CHECK_FALSE(other_dev.configure_msi(0, &irq_cap) != SYS_ERR_BUSY);
            excl_irq.clearHwMaskOwner(&flr_dev, 0);
            irq_cap.reset();
            test_ram->reset();
        }

        // 11g. ACPI MADT Type 1/2 parsing, ISO decoding & IOAPIC Remappable Format RTE layout
        {
            alignas(8) std::uint8_t madt_buf[128]{};
            auto* madt = reinterpret_cast<ACPI::MadtTable*>(madt_buf);
            madt->SDTH.Signature[0] = 'A';
            madt->SDTH.Signature[1] = 'P';
            madt->SDTH.Signature[2] = 'I';
            madt->SDTH.Signature[3] = 'C';
            madt->LocalApicAddress = 0xFEE0'0000U;
            madt->Flags = 1;

            std::size_t off = sizeof(ACPI::MadtTable);
            ACPI::MadtIoApic ioa{};
            ioa.Header.Type = 1;
            ioa.Header.Length = sizeof(ACPI::MadtIoApic);
            ioa.IoApicId = 2;
            ioa.IoApicAddress = 0xFEC0'0000U;
            ioa.GlobalSystemInterruptBase = 0;
            __builtin_memcpy(madt_buf + off, &ioa, sizeof(ioa));
            off += sizeof(ioa);

            ACPI::MadtInterruptSourceOverride iso0{};
            iso0.Header.Type = 2;
            iso0.Header.Length = sizeof(ACPI::MadtInterruptSourceOverride);
            iso0.BusSource = 0;
            iso0.IrqSource = 0;
            iso0.GsiLo = 2;
            iso0.GsiHi = 0;
            iso0.Flags = 0x0; // Bus default: Edge / Active-High
            __builtin_memcpy(madt_buf + off, &iso0, sizeof(iso0));
            off += sizeof(iso0);

            ACPI::MadtInterruptSourceOverride iso9{};
            iso9.Header.Type = 2;
            iso9.Header.Length = sizeof(ACPI::MadtInterruptSourceOverride);
            iso9.BusSource = 0;
            iso9.IrqSource = 9;
            iso9.GsiLo = 9;
            iso9.GsiHi = 0;
            iso9.Flags = 0x000F; // Level (3<<2) | Active-Low (3)
            __builtin_memcpy(madt_buf + off, &iso9, sizeof(iso9));
            off += sizeof(iso9);

            madt->SDTH.Length = static_cast<std::uint32_t>(off);

            const x86_64::IoApicTopology io_topo = x86_64::parseMadtIoApicFromTable(madt);
            LC_CHECK_FALSE(io_topo.ioapic_count != 1);
            LC_CHECK_FALSE(io_topo.ioapics[0].ioapic_id != 2 ||
                           io_topo.ioapics[0].mmio_phys != 0xFEC0'0000ULL ||
                           io_topo.ioapics[0].gsi_base != 0);
            LC_CHECK_FALSE(io_topo.iso_count != 2);

            bool lvl = false, low = false;
            LC_CHECK_FALSE(!IoApicManager::resolve_default_from_isos(io_topo.isos, io_topo.iso_count, 2, lvl, low));
            LC_CHECK_FALSE(lvl || low);
            LC_CHECK_FALSE(!IoApicManager::resolve_default_from_isos(io_topo.isos, io_topo.iso_count, 9, lvl, low));
            LC_CHECK_FALSE(!lvl || !low);
            // Without ISO: GSI 0..15 = Edge/Active-High; GSI >= 16 = Level/Active-Low
            LC_CHECK_FALSE(IoApicManager::resolve_default_from_isos(io_topo.isos, io_topo.iso_count, 5, lvl, low));
            LC_CHECK_FALSE(lvl || low);
            LC_CHECK_FALSE(IoApicManager::resolve_default_from_isos(io_topo.isos, io_topo.iso_count, 16, lvl, low));
            LC_CHECK_FALSE(!lvl || !low);

            // Remappable Format RTE bit verification (including index MSB bit 15 -> bit 11)
            const std::uint64_t rte = make_ioapic_remappable_rte(0x45, 0x8123, true, true, true);
            LC_CHECK_FALSE((rte & 0xFFULL) != 0x45ULL);
            LC_CHECK_FALSE(((rte >> 11) & 1ULL) != 1ULL);
            LC_CHECK_FALSE(((rte >> 13) & 1ULL) != 1ULL);
            LC_CHECK_FALSE(((rte >> 15) & 1ULL) != 1ULL);
            LC_CHECK_FALSE(((rte >> 16) & 1ULL) != 1ULL);
            LC_CHECK_FALSE(((rte >> 48) & 1ULL) != 1ULL);
            LC_CHECK_FALSE(((rte >> 49) & 0x7FFFULL) != 0x0123ULL);

            // BoundLegacyIrq CDT revoke cleanup & exclusive IRQHandler ownership check
            IoApicManager& ioapic_mgr = IoApicManager::instance();
            if (ioapic_mgr.max_gsi_exclusive() > 0 && oz::iommu::is_enabled()) {
                if (IoApicGsiEntry* gsi0 = ioapic_mgr.debug_get_entry(0); gsi0 && gsi0->unit) {
                    if (gsi0->unit->has_vtd_scope) {
                        IRQHandler* h_a = oz::irq::getPerCpuHandler(0, 0x46);
                        IRQHandler* h_b = oz::irq::getPerCpuHandler(0, 0x47);
                        LC_CHECK_FALSE(!h_a || !h_b);
                        CapSlot c_a = CapSlot::create<IRQHandlerData>(
                            cpu_irq_cdt_root_ptr(),
                            CapRights::for_irq_handler(SlotRights::ALL, CommRights::ALL, ObjectRights::IRQHandler::ALL),
                            0x46ULL, h_a);
                        CapSlot c_b = CapSlot::create<IRQHandlerData>(
                            cpu_irq_cdt_root_ptr(),
                            CapRights::for_irq_handler(SlotRights::ALL, CommRights::ALL, ObjectRights::IRQHandler::ALL),
                            0x47ULL, h_b);

                        LC_CHECK_FALSE(ioapic_mgr.configure_legacy_irq(0, LegacyIrqFlags::USE_MADT_DEFAULT, &c_a) != 0);
                        LC_CHECK_FALSE(!gsi0->active || gsi0->irq_cslot.is_null());
                        LC_CHECK_FALSE(!h_a->isHwMaskOwnedBy(gsi0, 0) || !h_a->isMasked());
                        // Same IRQHandler cannot be bound to another GSI simultaneously
                        if (ioapic_mgr.max_gsi_exclusive() > 1) {
                            LC_CHECK_FALSE(ioapic_mgr.configure_legacy_irq(1, LegacyIrqFlags::USE_MADT_DEFAULT, &c_a) != SYS_ERR_BUSY);
                        }
                        // Overwrite GSI 0 with h_b
                        LC_CHECK_FALSE(ioapic_mgr.configure_legacy_irq(0, LegacyIrqFlags::USE_MADT_DEFAULT, &c_b) != 0);
                        LC_CHECK_FALSE(h_a->hasHwMaskOwner() || !h_b->isHwMaskOwnedBy(gsi0, 0));
                        // Explicit unbind via nullptr
                        LC_CHECK_FALSE(ioapic_mgr.configure_legacy_irq(0, 0, nullptr) != 0);
                        LC_CHECK_FALSE(gsi0->active || !gsi0->irq_cslot.is_null() || h_b->hasHwMaskOwner());
                        // Rebind then revoke parent IRQHandler Cap
                        LC_CHECK_FALSE(ioapic_mgr.configure_legacy_irq(0, LegacyIrqFlags::USE_MADT_DEFAULT, &c_a) != 0);
                        c_a.revoke_children();
                        LC_CHECK_FALSE(gsi0->active || !gsi0->irq_cslot.is_null() || h_a->hasHwMaskOwner());

                        c_b.reset();
                        c_a.reset();
                    } else {
                        IRQHandler* h_a = oz::irq::getPerCpuHandler(0, 0x46);
                        CapSlot c_a = CapSlot::create<IRQHandlerData>(
                            cpu_irq_cdt_root_ptr(),
                            CapRights::for_irq_handler(SlotRights::ALL, CommRights::ALL, ObjectRights::IRQHandler::ALL),
                            0x46ULL, h_a);
                        // Fail-closed when DMAR Type 3 Scope is absent
                        LC_CHECK_FALSE(ioapic_mgr.configure_legacy_irq(0, LegacyIrqFlags::USE_MADT_DEFAULT, &c_a) != SYS_ERR_NOT_SUPPORTED);
                        c_a.reset();
                    }
                }
            }
        }
    }


    // -------------------------------------------------------------------------
    // Test 12: Ownership APIs, Notif binding validation, Fault IPC guard, UB/type hardening
    // -------------------------------------------------------------------------
    {
        // 12a. RefPtr + CapSlot::create ownership & refcount symmetry
        test_ram->reset();
        RefPtr<Notification> n_owned_ref = test_ram->retype_notification();
        LC_CHECK_FALSE(!n_owned_ref);
        Notification* n_owned = n_owned_ref.get();
        CapSlot adopt_slot = CapSlot::create<RecvNotificationData>(
            test_ram->children_root_ptr(),
            CapRights::for_recv_notification(SlotRights::ALL, CommRights::ALL, ObjectRights::RecvNotification::ALL),
            std::move(n_owned_ref));
        LC_CHECK_FALSE(n_owned->get_ref_count() != 1 || adopt_slot.cdt().resolve_parent() != test_ram->children_root_ptr()->cdt_header());
        CapSlot send_unmasked = adopt_slot.create_child<SendNotificationData>(
            CapRights::for_send_notification(SlotRights::ALL, CommRights::ALL),
            retain_embedded(n_owned), 0ULL, 0ULL);
        CapSlot send_masked = adopt_slot.create_child<SendNotificationData>(
            CapRights::for_send_notification(SlotRights::ALL, CommRights::ALL),
            retain_embedded(n_owned), 0x10ULL, 0x20ULL);
        LC_CHECK_FALSE(n_owned->get_ref_count() != 3 || send_unmasked.cdt().resolve_parent() != adopt_slot.cdt().cdt_header());

        Endpoint ep_owned;
        CapSlot ep_recv_slot = adopt_slot.create_child<RecvEndpointData>(CapRights::ALL, retain_embedded(&ep_owned));
        LC_CHECK_FALSE(ep_owned.get_ref_count() != 2);
        CapSlot ep_send_slot = ep_recv_slot.create_child<SendEndpointData>(CapRights::ALL, retain_embedded(&ep_owned), 7ULL, 0ULL);
        LC_CHECK_FALSE(ep_owned.get_ref_count() != 3);
        ep_send_slot.reset();
        ep_recv_slot.reset();
        LC_CHECK_FALSE(ep_owned.get_ref_count() != 1);

        // 12b. validate_notification_binding (128-bit SendNotification)
        auto v_null = validate_notification_binding(nullptr, 0, 0);
        LC_CHECK_FALSE(v_null.error != 0 || v_null.notification != nullptr || v_null.effective_mask.non_zero());
        CapSlot empty_slot;
        LC_CHECK_FALSE(validate_notification_binding(&empty_slot, 1, 0).error != SYS_ERR_INVALID);
        CapSlot non_notif_slot = CapSlot::create<FrameData>(nullptr, CapRights::ALL, 0x5000u, 1u);
        LC_CHECK_FALSE(validate_notification_binding(&non_notif_slot, 1, 0).error != SYS_ERR_INVALID_TYPE);
        LC_CHECK_FALSE(validate_notification_binding(&adopt_slot, 1, 0).error != SYS_ERR_INVALID_TYPE);
        LC_CHECK_FALSE(validate_notification_binding(&send_unmasked, 0, 0).error != SYS_ERR_INVALID);
        auto v_128 = validate_notification_binding(&send_unmasked, 0x3, 0x5);
        LC_CHECK_FALSE(v_128.error != 0 || v_128.notification != n_owned ||
            v_128.effective_mask.lo != 0x3 || v_128.effective_mask.hi != 0x5);
        auto v_override = validate_notification_binding(&send_masked, 0x2, 0x4);
        LC_CHECK_FALSE(v_override.error != 0 || v_override.notification != n_owned ||
            v_override.effective_mask.lo != 0x10 || v_override.effective_mask.hi != 0x20);

        // 12b2. Notification 128-bit signal OR, hop limit & cycle natural termination
        n_owned->signal(0x11, 0x22);
        n_owned->signal(0x04, 0x40);
        NotifMask got = n_owned->poll();
        LC_CHECK_FALSE(got.lo != 0x15 || got.hi != 0x62 || n_owned->has_signals());

        // Hop limit check: chain of MAX_NOTIF_PROPAGATION_HOPS + 2 nodes
        {
            constexpr std::size_t CHAIN_LEN = MAX_NOTIF_PROPAGATION_HOPS + 2;
            Notification* nodes[CHAIN_LEN]{};
            CapSlot rcaps[CHAIN_LEN]{};
            CapSlot scaps[CHAIN_LEN]{};
            for (std::size_t i = 0; i < CHAIN_LEN; ++i) {
                RefPtr<Notification> node_ref = test_ram->retype_notification();
                LC_CHECK_FALSE(!node_ref);
                nodes[i] = node_ref.get();
                rcaps[i] = CapSlot::create<RecvNotificationData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(node_ref));
                scaps[i] = rcaps[i].create_child<SendNotificationData>(CapRights::ALL, retain_embedded(nodes[i]), 0ULL, 0ULL);
            }
            for (std::size_t i = 0; i + 1 < CHAIN_LEN; ++i) {
                LC_CHECK_FALSE(nodes[i]->bind_parent(&scaps[i + 1], NotifMask{1ULL << (i % 64), 1ULL << ((i + 1) % 64)}) != 0);
            }
            nodes[0]->signal(1ULL, 0ULL);
            LC_CHECK_FALSE(!nodes[MAX_NOTIF_PROPAGATION_HOPS]->has_signals());
            LC_CHECK_FALSE(nodes[MAX_NOTIF_PROPAGATION_HOPS + 1]->has_signals());
            for (std::size_t i = 0; i < CHAIN_LEN; ++i) {
                scaps[i].reset();
                rcaps[i].reset();
            }
        }

        // Cycle natural termination check (A -> B -> A)
        {
            RefPtr<Notification> na_ref = test_ram->retype_notification();
            RefPtr<Notification> nb_ref = test_ram->retype_notification();
            Notification* na = na_ref.get();
            Notification* nb = nb_ref.get();
            CapSlot ra = CapSlot::create<RecvNotificationData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(na_ref));
            CapSlot rb = CapSlot::create<RecvNotificationData>(test_ram->children_root_ptr(), CapRights::ALL, std::move(nb_ref));
            CapSlot sa = ra.create_child<SendNotificationData>(CapRights::ALL, retain_embedded(na), 0x1ULL, 0x0ULL);
            CapSlot sb = rb.create_child<SendNotificationData>(CapRights::ALL, retain_embedded(nb), 0x0ULL, 0x1ULL);
            LC_CHECK_FALSE(na->bind_parent(&sb, NotifMask{0x0, 0x1}) != 0);
            LC_CHECK_FALSE(nb->bind_parent(&sa, NotifMask{0x1, 0x0}) != 0);
            na->signal(0x2, 0x0);
            NotifMask ma = na->poll();
            NotifMask mb = nb->poll();
            LC_CHECK_FALSE(ma.lo != 0x3 || ma.hi != 0x0 || mb.lo != 0x0 || mb.hi != 0x1);
            na->unbind_parent();
            nb->unbind_parent();
            sa.reset();
            sb.reset();
            ra.reset();
            rb.reset();
        }

        send_masked.reset();
        send_unmasked.reset();
        adopt_slot.reset();
        test_ram->reset();

        // 12c. Thread::is_in_fault_ipc() & set_invocation_result_words() guard
        Thread ft(0);
        ft.trap_frame.trap_num = 14;
        ft.trap_frame.rax = 0xDEAD;
        ft.trap_frame.rsi = 0xBEEF;
        LC_CHECK_FALSE(!ft.is_in_fault_ipc());
        set_invocation_result_words(&ft, 0x11, 0x22);
        LC_CHECK_FALSE(ft.trap_frame.rax != 0xDEAD || ft.trap_frame.rsi != 0xBEEF);
        ft.trap_frame.trap_num = TRAP_NUM_SYSCALL;
        LC_CHECK_FALSE(ft.is_in_fault_ipc());
        set_invocation_result_words(&ft, 0x11, 0x22);
        LC_CHECK_FALSE(ft.trap_frame.rax != 0 || ft.trap_frame.rsi != 0x11 || ft.trap_frame.rdx != 0x22);

        // 12d. PageBlock conversion constraint & BootBumpEntry metadata
        static_assert(std::is_convertible_v<PageBlock<BootBumpEntry>, PageBlock<>>);
        static_assert(!std::is_convertible_v<PageBlock<>, PageBlock<BootBumpEntry>>);
        static_assert(!std::is_convertible_v<PageBlock<BootBumpEntry>, PageBlock<BuddyFreeListEntry>>);
        static_assert(!std::is_convertible_v<PageBlock<BuddyFreeListEntry>, PageBlock<BootBumpEntry>>);
        PageFrameDescriptor pfd{};
        pfd.ownerType = PageOwnerType::BOOT_BUMP;
        std::construct_at(reinterpret_cast<BootBumpEntry*>(pfd.ownerData), BootBumpEntry{0x1234000ULL});
        PageBlock<> blk(&pfd);
        auto typed_bump = blk.withMetadata<BootBumpEntry>();
        LC_CHECK_FALSE(!typed_bump || typed_bump[0].phys_addr != 0x1234000ULL);
        LC_CHECK_FALSE(blk.withMetadata<BuddyFreeListEntry>());

        // 12e. CallNode layout (call_leaf added in Issue 0145) & IRQHandler::init() clean-null checks
        static_assert(sizeof(CallNode) == 40);
        IRQHandler irq_test;
        irq_test.init(251);
        LC_CHECK_FALSE(!irq_test.irq_notif_cslot.is_clean_null());
        LC_CHECK_FALSE(!irq_test.sched_cslot.is_clean_null());
        LC_CHECK_FALSE(!irq_test.virtual_sched.bound_notif_cslot.is_clean_null());
        LC_CHECK_FALSE(!irq_test.isMasked() || irq_test.isRegistered() || irq_test.is_domain_active());

        // 12f. Unaligned volatile compound-assignment guard
        auto can_assign = []<typename U>(U*) consteval -> bool {
            return requires(U u, std::uint64_t v) { u = v; };
        };
        auto can_convert = []<typename U>(U*) consteval -> bool {
            return requires(U u) { static_cast<std::uint64_t>(u); };
        };
        auto can_or_eq = []<typename U>(U*) consteval -> bool {
            return requires(U u, std::uint64_t v) { u |= v; };
        };
        auto can_and_eq = []<typename U>(U*) consteval -> bool {
            return requires(U u, std::uint64_t v) { u &= v; };
        };
        using U64 = Unaligned<std::uint64_t, Aligned4>;
        static_assert(can_assign(static_cast<U64*>(nullptr)));
        static_assert(can_convert(static_cast<U64*>(nullptr)));
        static_assert(can_or_eq(static_cast<U64*>(nullptr)));
        static_assert(can_and_eq(static_cast<U64*>(nullptr)));
        static_assert(can_assign(static_cast<volatile U64*>(nullptr)));
        static_assert(can_convert(static_cast<volatile U64*>(nullptr)));
        static_assert(!can_or_eq(static_cast<volatile U64*>(nullptr)));
        static_assert(!can_and_eq(static_cast<volatile U64*>(nullptr)));

        // 12g. Freestanding std::optional<std::uint16_t> (without .value())
        std::optional<std::uint16_t> empty_opt = std::nullopt;
        LC_CHECK_FALSE(empty_opt || empty_opt.has_value() || empty_opt.value_or(7U) != 7U);
        std::optional<std::uint16_t> set_opt = static_cast<std::uint16_t>(42U);
        LC_CHECK_FALSE(!set_opt || !set_opt.has_value() || *set_opt != 42U || set_opt.value_or(7U) != 42U);

        // 12h. Strong address types (PhysAddr/PhysFrame/VirtAddr/UserVirtAddr)
        static_assert(sizeof(PhysAddr) == 8 && alignof(PhysAddr) == 8);
        static_assert(sizeof(PhysFrame) == 8 && alignof(PhysFrame) == 8);
        static_assert(sizeof(VirtAddr) == 8 && alignof(VirtAddr) == 8);
        static_assert(sizeof(UserVirtAddr) == 8 && alignof(UserVirtAddr) == 8);
        static_assert(__is_trivially_copyable(PhysAddr) && !__is_polymorphic(PhysAddr));
        static_assert(__is_trivially_copyable(PhysFrame) && !__is_polymorphic(PhysFrame));
        static_assert(__is_trivially_copyable(VirtAddr) && !__is_polymorphic(VirtAddr));
        static_assert(__is_trivially_copyable(UserVirtAddr) && !__is_polymorphic(UserVirtAddr));

        PhysAddr pa{};
        LC_CHECK_FALSE(!PhysAddr::null().is_null());
        LC_CHECK_FALSE(!PhysAddr::try_from_raw(MAX_PHYS_ADDR, pa) || pa.raw() != MAX_PHYS_ADDR);
        LC_CHECK_FALSE(PhysAddr::try_from_raw(MAX_PHYS_ADDR + 1ULL, pa));
        LC_CHECK_FALSE(pa.is_page_aligned() || !pa.align_down().is_page_aligned());
        LC_CHECK_FALSE(PhysAddr::from_raw(0x1234ULL).align_down().raw() != 0x1000ULL);
        LC_CHECK_FALSE(PhysAddr::from_raw(0x1000ULL).add(0x40ULL).raw() != 0x1040ULL);
        LC_CHECK_FALSE(!(PhysAddr::from_raw(0x1000ULL) < PhysAddr::from_raw(0x2000ULL)));

        PhysFrame pf{};
        LC_CHECK_FALSE(!PhysFrame::try_from_raw(0ULL, pf) || !pf.is_null());
        LC_CHECK_FALSE(!PhysFrame::try_from_raw(0x1000ULL, pf) || pf.pfn() != 1ULL || pf.raw() != 0x1000ULL);
        LC_CHECK_FALSE(PhysFrame::try_from_raw(0x1ULL, pf));
        LC_CHECK_FALSE(PhysFrame::try_from_raw(0x1001ULL, pf));
        LC_CHECK_FALSE(PhysFrame::try_from_raw(0x1FFFULL, pf));
        LC_CHECK_FALSE(PhysFrame::try_from_raw(MAX_PHYS_ADDR, pf));
        LC_CHECK_FALSE(PhysFrame::try_from_raw(MAX_PHYS_ADDR + 1ULL, pf));
        constexpr std::uintptr_t MAX_PHYS_FRAME = MAX_PHYS_ADDR & ~PAGE_MASK;
        LC_CHECK_FALSE(!PhysFrame::try_from_raw(MAX_PHYS_FRAME, pf) || pf.raw() != MAX_PHYS_FRAME);

        PhysFrame pf_next{};
        LC_CHECK_FALSE(!PhysFrame::from_raw_checked(0x2000ULL).try_next(3, pf_next) || pf_next.raw() != 0x5000ULL);
        LC_CHECK_FALSE(!pf.try_next(0, pf_next) || pf_next != pf);
        LC_CHECK_FALSE(pf.try_next(1, pf_next));
        LC_CHECK_FALSE(PhysFrame::from_raw_checked(0x1000ULL).try_next(~static_cast<std::size_t>(0), pf_next));

        VirtAddr va_user = VirtAddr::from_raw(USER_SPACE_LIMIT - 1ULL);
        VirtAddr va_non_user = VirtAddr::from_raw(USER_SPACE_LIMIT);
        VirtAddr va_high = kernel_virt_base();
        LC_CHECK_FALSE(!va_user.is_user() || !va_user.is_canonical());
        LC_CHECK_FALSE(va_non_user.is_user() || va_non_user.is_canonical());
        LC_CHECK_FALSE(va_high.is_user() || !va_high.is_canonical());
        VirtAddr va_idx = VirtAddr::from_raw((1ULL << 39) | (2ULL << 30) | (3ULL << 21) | (4ULL << 12) | 0x567ULL);
        LC_CHECK_FALSE(va_idx.pml4_index() != 1 || va_idx.pdpt_index() != 2 ||
            va_idx.pd_index() != 3 || va_idx.pt_index() != 4 || va_idx.page_offset() != 0x567ULL);

        UserVirtAddr uva{};
        LC_CHECK_FALSE(!UserVirtAddr::try_from(0ULL, uva) || uva.is_non_null());
        LC_CHECK_FALSE(!UserVirtAddr::try_from(USER_SPACE_LIMIT - 1ULL, uva) || !uva.is_non_null());
        LC_CHECK_FALSE(UserVirtAddr::try_from(USER_SPACE_LIMIT, uva));
        LC_CHECK_FALSE(!UserVirtAddr::try_from_range(USER_SPACE_LIMIT - PAGE_SIZE, PAGE_SIZE, uva));
        LC_CHECK_FALSE(UserVirtAddr::try_from_range(USER_SPACE_LIMIT - PAGE_SIZE, PAGE_SIZE + 1ULL, uva));
        LC_CHECK_FALSE(UserVirtAddr::try_from_range(USER_SPACE_LIMIT - PAGE_SIZE, ~static_cast<std::size_t>(0), uva));
        LC_CHECK_FALSE(UserVirtAddr::try_from_range(USER_SPACE_LIMIT, 0, uva));
        LC_CHECK_FALSE(!UserVirtAddr::try_from_range(0, USER_SPACE_LIMIT, uva));
        LC_CHECK_FALSE(UserVirtAddr::try_from_range(0, USER_SPACE_LIMIT + 1ULL, uva));

        LC_CHECK_FALSE(is_direct_mappable_span(PhysAddr::null(), PAGE_SIZE));
        LC_CHECK_FALSE(is_direct_mappable_span(PhysAddr::from_raw(PAGE_SIZE), ~static_cast<std::size_t>(0)));
        LC_CHECK_FALSE(!is_direct_mappable_span(PhysAddr::from_raw(PAGE_SIZE), PAGE_SIZE));

        PhysFrame rt_frame{};
        void* rt_virt = test_ram->alloc_back_pages(1, rt_frame, true);
        LC_CHECK_FALSE(!rt_virt);
        LC_CHECK_FALSE(phys_to_virt(rt_frame) != rt_virt);
        LC_CHECK_FALSE(virt_to_phys_direct(rt_virt) != rt_frame.addr());
        test_ram->reset();

        // 12i. Hardware RAII guards, TSA, OZ_LOCKDEP (LockClass DAG), VT-d encapsulation, MSI descendant guard & CpuLocal TLB flag
        using TestRamLock   = Spinlock<LockClass::Ram>;
        using TestSlotRef   = ByteSpinlockRef<LockClass::CapSlot>;
        using TestCdtRef    = ByteSpinlockRef<LockClass::CdtRoot>;
        using TestSchedLock = Spinlock<LockClass::SchedNode>;
        using TestTcbLock   = Spinlock<LockClass::TCB>;
        using TestEpLock    = Spinlock<LockClass::Endpoint>;
        using TestIrqLock   = Spinlock<LockClass::IRQHandler>;
        using TestLockGuard = SpinlockGuard<TestRamLock>;
        using TestByteGuard = SpinlockGuard<TestSlotRef>;

        static_assert(sizeof(RawByteSpinlock) == 1 && alignof(RawByteSpinlock) == 1 &&
                      __is_standard_layout(RawByteSpinlock) && __is_trivially_destructible(RawByteSpinlock));
#ifndef OZ_LOCKDEP
        static_assert(sizeof(TestRamLock) == 1 && alignof(TestRamLock) == 1,
                      "Spinlock<Cls> must be 1 byte when OZ_LOCKDEP is disabled");
#endif
        static_assert(!__is_constructible(TestRamLock, const TestRamLock&));
        static_assert(!__is_constructible(TestRamLock, TestRamLock&&));
        static_assert(!__is_constructible(RawByteSpinlock, const RawByteSpinlock&));
        static_assert(!__is_constructible(RawByteSpinlock, RawByteSpinlock&&));
        static_assert(!__is_constructible(TestLockGuard, const TestLockGuard&));
        static_assert(!__is_constructible(TestLockGuard, TestLockGuard&&));
        static_assert(!__is_assignable(TestLockGuard&, const TestLockGuard&));
        static_assert(!__is_assignable(TestLockGuard&, TestLockGuard&&));
        static_assert(!__is_constructible(TestByteGuard, const TestByteGuard&));
        static_assert(!__is_constructible(TestByteGuard, TestByteGuard&&));
        static_assert(!__is_assignable(TestByteGuard&, const TestByteGuard&));
        static_assert(!__is_assignable(TestByteGuard&, TestByteGuard&&));

        // Compile-time rejection of cross-class mixing and non-nestable classes
        auto can_pair_locks = []<typename A, typename B>(A*, B*) consteval -> bool {
            return requires(A& a, B& b) { lock_two_ordered(a, b); };
        };
        auto can_set_spinlocks = []<typename A, typename B>(A*, B*) consteval -> bool {
            return requires(A* a, B* b) { lock_set_ordered(a, b); };
        };
        auto can_set_byterefs = []<typename A, typename B>(A*, B*) consteval -> bool {
            return requires(A a, B b) { lock_set_ordered("test", a, b); };
        };
        static_assert(can_pair_locks(static_cast<TestSchedLock*>(nullptr), static_cast<TestSchedLock*>(nullptr)));
        static_assert(!can_pair_locks(static_cast<TestTcbLock*>(nullptr), static_cast<TestSchedLock*>(nullptr)));
        static_assert(!can_pair_locks(static_cast<TestEpLock*>(nullptr), static_cast<TestEpLock*>(nullptr)));
        static_assert(!can_pair_locks(static_cast<TestIrqLock*>(nullptr), static_cast<TestIrqLock*>(nullptr)));
        static_assert(can_pair_locks(static_cast<TestSlotRef*>(nullptr), static_cast<TestSlotRef*>(nullptr)));
        static_assert(!can_pair_locks(static_cast<TestSlotRef*>(nullptr), static_cast<TestCdtRef*>(nullptr)));
        static_assert(can_set_spinlocks(static_cast<TestSchedLock*>(nullptr), static_cast<TestSchedLock*>(nullptr)));
        static_assert(!can_set_spinlocks(static_cast<TestTcbLock*>(nullptr), static_cast<TestSchedLock*>(nullptr)));
        static_assert(!can_set_spinlocks(static_cast<TestEpLock*>(nullptr), static_cast<TestEpLock*>(nullptr)));
        static_assert(!can_set_spinlocks(static_cast<TestIrqLock*>(nullptr), static_cast<TestIrqLock*>(nullptr)));
        static_assert(can_set_byterefs(static_cast<TestSlotRef*>(nullptr), static_cast<TestSlotRef*>(nullptr)));
        static_assert(!can_set_byterefs(static_cast<TestSlotRef*>(nullptr), static_cast<TestCdtRef*>(nullptr)));
        {
            auto read_rflags = []() -> std::uint64_t {
                std::uint64_t rf = 0;
                __asm__ volatile("pushfq; popq %0" : "=r"(rf) :: "memory");
                return rf;
            };
            ASSERT_NO_LOCKS_HELD();
            TestRamLock lk("test_spinlock");
            LC_CHECK_FALSE(lk.is_locked_debug());
            std::uint64_t before_if = read_rflags() & (1ULL << 9);
            LC_CHECK_FALSE(before_if != 0);
            {
                auto guard = lk.acquire();
                LC_CHECK_FALSE(!lk.is_locked_debug());
                LC_CHECK_FALSE((read_rflags() & (1ULL << 9)) != 0);
#ifdef OZ_LOCKDEP
                LC_CHECK_FALSE(get_cpu_local().lockdep.lock_depth != 1);
#endif
            }
            LC_CHECK_FALSE(lk.is_locked_debug());
            LC_CHECK_FALSE((read_rflags() & (1ULL << 9)) != before_if);
            ASSERT_NO_LOCKS_HELD();

            // TSA-annotated local struct + Locked<T, LockClass>
            struct TsaCounter {
                TestRamLock mu{"tsa_counter"};
                int         count OZ_GUARDED_BY(mu){0};

                void add(int delta) noexcept OZ_REQUIRES(!mu) {
                    SpinlockGuard g(mu);
                    count += delta;
                }
                int read() const noexcept OZ_REQUIRES(mu) {
                    return count;
                }
                int get() noexcept OZ_REQUIRES(!mu) {
                    SpinlockGuard g(mu);
                    return read();
                }
            };
            TsaCounter tc{};
            tc.add(5);
            LC_CHECK_FALSE(tc.get() != 5);

            Locked<int, LockClass::Ram> locked_val(in_place_lock, "locked_val", 10);
            {
                auto g = locked_val.lock();
                *g += 7;
            }
            {
                const auto& const_locked = locked_val;
                auto g = const_locked.lock();
                LC_CHECK_FALSE(*g != 17);
            }

            // RawByteSpinlock + ByteSpinlockRef + lock_two_ordered (both orders & same-object deduplication)
            RawByteSpinlock bs_a{};
            RawByteSpinlock bs_b{};
            TestSlotRef ref_a(bs_a);
            TestSlotRef ref_b(bs_b);
            {
                auto pair1 = lock_two_ordered(ref_a, ref_b, "bs_pair");
                LC_CHECK_FALSE(!ref_a.is_locked_debug() || !ref_b.is_locked_debug());
#ifdef OZ_LOCKDEP
                LC_CHECK_FALSE(get_cpu_local().lockdep.lock_depth != 2);
#endif
            }
            LC_CHECK_FALSE(ref_a.is_locked_debug() || ref_b.is_locked_debug());
            {
                auto pair2 = lock_two_ordered(ref_b, ref_a, "bs_pair");
                LC_CHECK_FALSE(!ref_a.is_locked_debug() || !ref_b.is_locked_debug());
            }
            {
                auto pair_same = lock_two_ordered(ref_a, ref_a, "bs_same");
                LC_CHECK_FALSE(!ref_a.is_locked_debug() || ref_b.is_locked_debug());
#ifdef OZ_LOCKDEP
                LC_CHECK_FALSE(get_cpu_local().lockdep.lock_depth != 1);
#endif
            }
            LC_CHECK_FALSE(ref_a.is_locked_debug());

            // Spinlock lock_two_ordered (both orders & same-object deduplication)
            TestSchedLock sp_a("sp_a");
            TestSchedLock sp_b("sp_b");
            {
                auto sp_pair1 = lock_two_ordered(sp_a, sp_b);
                LC_CHECK_FALSE(!sp_a.is_locked_debug() || !sp_b.is_locked_debug());
            }
            {
                auto sp_pair2 = lock_two_ordered(sp_b, sp_a);
                LC_CHECK_FALSE(!sp_a.is_locked_debug() || !sp_b.is_locked_debug());
            }
            {
                auto sp_same = lock_two_ordered(sp_a, sp_a);
                LC_CHECK_FALSE(!sp_a.is_locked_debug() || sp_b.is_locked_debug());
            }
            ASSERT_NO_LOCKS_HELD();

            // Real nested DSL-permitted lock chain (ExecLock -> CapSlot -> SchedNode -> TCB -> CdtRoot -> Serial)
            {
                Spinlock<LockClass::ExecLock>  l_exec("l_exec");
                Spinlock<LockClass::CapSlot>   l_slot("l_slot");
                Spinlock<LockClass::SchedNode> l_sched("l_sched");
                Spinlock<LockClass::TCB>       l_tcb("l_tcb");
                Spinlock<LockClass::CdtRoot>   l_cdt("l_cdt");
                Spinlock<LockClass::Serial>    l_serial("l_serial");
                SpinlockGuard g_exec(l_exec);
                SpinlockGuard g_slot(l_slot);
                SpinlockGuard g_sched(l_sched);
                SpinlockGuard g_tcb(l_tcb);
                SpinlockGuard g_cdt(l_cdt);
                SpinlockGuard g_serial(l_serial);
#ifdef OZ_LOCKDEP
                LC_CHECK_FALSE(get_cpu_local().lockdep.lock_depth != 6);
#endif
            }
            ASSERT_NO_LOCKS_HELD();

#ifdef OZ_LOCKDEP
            // Isolated LockdepState unit tests for all violation conditions
            {
                LockdepState ld{};
                LC_CHECK_FALSE(ld.check_no_locks_held() != LockdepViolation::None);
                LC_CHECK_FALSE(ld.try_release(0x1000) != LockdepViolation::LifoViolation);

                // DSL-permitted edges, DisallowedEdge, RecursiveLock, SameClassOrder, LIFO release
                LC_CHECK_FALSE(ld.try_acquire(LockClass::CapSlot, 0, 0x2000, "slot") != LockdepViolation::None);
                LC_CHECK_FALSE(ld.check_no_locks_held() != LockdepViolation::LocksStillHeld);
                LC_CHECK_FALSE(ld.try_acquire(LockClass::ExecLock, 0, 0x1000, "exec") != LockdepViolation::DisallowedEdge);
                LC_CHECK_FALSE(ld.try_acquire(LockClass::CapSlot, 0, 0x2000, "slot_dup") != LockdepViolation::RecursiveLock);
                LC_CHECK_FALSE(ld.try_acquire(LockClass::CapSlot, 0, 0x1F00, "slot_lo") != LockdepViolation::SameClassOrder);
                LC_CHECK_FALSE(ld.try_acquire(LockClass::CapSlot, 0, 0x2100, "slot_hi") != LockdepViolation::None);
                LC_CHECK_FALSE(ld.try_acquire(LockClass::PageTable, 1, 0x3000, "pt_s1") != LockdepViolation::None);
                LC_CHECK_FALSE(ld.try_acquire(LockClass::PageTable, 0, 0x4000, "pt_s0") != LockdepViolation::SameClassOrder);
                // Higher sub_rank is allowed even with a lower address
                LC_CHECK_FALSE(ld.try_acquire(LockClass::PageTable, 2, 0x1000, "pt_s2") != LockdepViolation::None);
                // Non-LIFO release rejected
                LC_CHECK_FALSE(ld.try_release(0x2000) != LockdepViolation::LifoViolation);
                // Universal leaf (Serial) allowed under any non-leaf locks, but forbids acquiring anything else while held
                LC_CHECK_FALSE(ld.try_acquire(LockClass::Serial, 0, 0x7000, "serial") != LockdepViolation::None);
                LC_CHECK_FALSE(ld.try_acquire(LockClass::Serial, 0, 0x7000, "serial_dup") != LockdepViolation::RecursiveLock);
                LC_CHECK_FALSE(ld.try_acquire(LockClass::Serial, 0, 0x8000, "serial_next") != LockdepViolation::LeafHeld);
                LC_CHECK_FALSE(ld.try_acquire(LockClass::CdtRoot, 0, 0x9000, "cdt_after_leaf") != LockdepViolation::LeafHeld);
                LC_CHECK_FALSE(ld.try_release(0x7000) != LockdepViolation::None);
                LC_CHECK_FALSE(ld.try_release(0x1000) != LockdepViolation::None);
                LC_CHECK_FALSE(ld.try_release(0x3000) != LockdepViolation::None);
                LC_CHECK_FALSE(ld.try_release(0x2100) != LockdepViolation::None);
                LC_CHECK_FALSE(ld.try_release(0x2000) != LockdepViolation::None);
                LC_CHECK_FALSE(ld.check_no_locks_held() != LockdepViolation::None);

                // DisallowedEdge on unrelated classes & non-universal leaf (Vtd)
                LC_CHECK_FALSE(ld.try_acquire(LockClass::Endpoint, 0, 0xA000, "ep") != LockdepViolation::None);
                LC_CHECK_FALSE(ld.try_acquire(LockClass::IRQHandler, 0, 0xA100, "irq") != LockdepViolation::DisallowedEdge);
                LC_CHECK_FALSE(ld.try_acquire(LockClass::Endpoint, 0, 0xA200, "ep2") != LockdepViolation::SameClassForbidden);
                LC_CHECK_FALSE(ld.try_acquire(LockClass::Serial, 0, 0xA300, "serial") != LockdepViolation::None);
                LC_CHECK_FALSE(ld.try_release(0xA300) != LockdepViolation::None);
                LC_CHECK_FALSE(ld.try_release(0xA000) != LockdepViolation::None);

                LC_CHECK_FALSE(ld.try_acquire(LockClass::IRQHandler, 0, 0xB000, "irq1") != LockdepViolation::None);
                LC_CHECK_FALSE(ld.try_acquire(LockClass::IRQHandler, 0, 0xB100, "irq2") != LockdepViolation::SameClassForbidden);
                LC_CHECK_FALSE(ld.try_release(0xB000) != LockdepViolation::None);

                LC_CHECK_FALSE(ld.try_acquire(LockClass::ExecLock, 0, 0xC000, "exec") != LockdepViolation::None);
                LC_CHECK_FALSE(ld.try_acquire(LockClass::Vtd, 0, 0xC100, "vtd_disallowed") != LockdepViolation::DisallowedEdge);
                LC_CHECK_FALSE(ld.try_acquire(LockClass::Serial, 0, 0xC200, "serial_allowed") != LockdepViolation::None);
                LC_CHECK_FALSE(ld.try_release(0xC200) != LockdepViolation::None);
                LC_CHECK_FALSE(ld.try_release(0xC000) != LockdepViolation::None);

                // Non-universal leaf (Vtd) allowed from DSL parent (IOPageTable), forbids anything after
                LC_CHECK_FALSE(ld.try_acquire(LockClass::IOPageTable, 0, 0xD000, "iopt") != LockdepViolation::None);
                LC_CHECK_FALSE(ld.try_acquire(LockClass::Vtd, 0, 0xD100, "vtd_ok") != LockdepViolation::None);
                LC_CHECK_FALSE(ld.try_acquire(LockClass::Serial, 0, 0xD200, "serial_after_vtd") != LockdepViolation::LeafHeld);
                LC_CHECK_FALSE(ld.try_release(0xD100) != LockdepViolation::None);
                LC_CHECK_FALSE(ld.try_release(0xD000) != LockdepViolation::None);

                // Stack overflow check (> MAX_HELD_LOCKS)
                for (std::size_t i = 0; i < LockdepState::MAX_HELD_LOCKS; ++i) {
                    LC_CHECK_FALSE(ld.try_acquire(LockClass::CapSlot, 0, 0x10000 + i * 64, "fill") != LockdepViolation::None);
                }
                LC_CHECK_FALSE(ld.try_acquire(LockClass::CdtRoot, 0, 0x20000, "overflow") != LockdepViolation::StackOverflow);
            }
#endif
        }

        // ScopeExit / ScopeRollback behavior
        {
            int exit_cnt = 0;
            int rb_cnt = 0;
            {
                auto se = make_scope_exit([&] { ++exit_cnt; });
                auto rb_run = make_scope_rollback([&] { ++rb_cnt; });
                auto rb_skip = make_scope_rollback([&] { rb_cnt += 100; });
                LC_CHECK_FALSE(!rb_run.active() || !rb_skip.active());
                rb_skip.dismiss();
                LC_CHECK_FALSE(rb_skip.active());
            }
            LC_CHECK_FALSE(exit_cnt != 1 || rb_cnt != 1);
        }

        // UniqueIrte & UniqueDomainId move-only RAII invariants
        static_assert(sizeof(iommu::UniqueDomainId) == 2 && alignof(iommu::UniqueDomainId) == 2);
        static_assert(!__is_constructible(iommu::UniqueIrte, const iommu::UniqueIrte&));
        static_assert(__is_constructible(iommu::UniqueIrte, iommu::UniqueIrte&&));
        static_assert(!__is_constructible(iommu::UniqueDomainId, const iommu::UniqueDomainId&));
        static_assert(__is_constructible(iommu::UniqueDomainId, iommu::UniqueDomainId&&));
        {
            auto irte_has_release = []<typename R>(R*) consteval -> bool {
                return requires(R& r) { r.release(); };
            };
            static_assert(!irte_has_release(static_cast<iommu::UniqueIrte*>(nullptr)));

            iommu::UniqueIrte empty_irte;
            LC_CHECK_FALSE(empty_irte || empty_irte.valid() || empty_irte.index() != -1);

            iommu::UniqueDomainId d1 = iommu::UniqueDomainId::from_unbound_fallback();
            LC_CHECK_FALSE(!d1 || !d1.valid() || d1.get() != 1);
            iommu::UniqueDomainId d2 = std::move(d1);
            LC_CHECK_FALSE(d1.valid() || d1.get() != 0 || !d2.valid() || d2.get() != 1);
            d2.reset();
            LC_CHECK_FALSE(d2.valid() || d2.get() != 0);
        }

        // IoPageTableEntry / IoPageTable encapsulation (no external set/clear or non-const operator[])
        {
            auto can_entry_set_raw = []<typename E>(E*) consteval -> bool {
                return requires(E& e) { e.set(0ULL, 1ULL); };
            };
            auto can_entry_set_frame = []<typename E>(E*) consteval -> bool {
                return requires(E& e, PhysFrame f) { e.set(f, 1ULL); };
            };
            auto can_entry_clear = []<typename E>(E*) consteval -> bool {
                return requires(E& e) { e.clear(); };
            };
            auto can_table_nonconst_idx = []<typename T>(T*) consteval -> bool {
                return requires(T& t) { static_cast<IoPageTableEntry&>(t[0]); };
            };
            static_assert(!can_entry_set_raw(static_cast<IoPageTableEntry*>(nullptr)));
            static_assert(!can_entry_set_frame(static_cast<IoPageTableEntry*>(nullptr)));
            static_assert(!can_entry_clear(static_cast<IoPageTableEntry*>(nullptr)));
            static_assert(!can_table_nonconst_idx(static_cast<IoPageTable*>(nullptr)));
        }

        // PciDeviceEntry::configure_msi must reject CDT descendants before releasing existing binding
        {
            test_ram->reset();
            PhysFrame cfg_phys{};
            void* cfg_ptr = test_ram->alloc_back_pages(1, cfg_phys, true);
            LC_CHECK_FALSE(!cfg_ptr);
            auto cfg_virt = reinterpret_cast<std::uintptr_t>(cfg_ptr);
            auto w16 = [&](std::uint16_t off, std::uint16_t v) {
                *reinterpret_cast<volatile std::uint16_t*>(cfg_virt + off) = v;
            };
            w16(0x06, 1U << 4);
            *reinterpret_cast<volatile std::uint8_t*>(cfg_virt + 0x34) = 0x80;
            w16(0x80, 0x0005U); // MSI Cap ID=0x05, Next=0
            w16(0x82, 0x0080U); // 64-bit capable

            PciDeviceEntry msi_dev{};
            msi_dev.config_virt = cfg_virt;
            msi_dev.msi.present = true;
            msi_dev.msi.cap_offset = 0x80;
            msi_dev.msi.is_64bit = true;

            IRQHandler msi_irq;
            msi_irq.init(121);
            CapSlot root_irq_cap = CapSlot::create<IRQHandlerData>(nullptr, CapRights::ALL, 121ULL, &msi_irq);
            LC_CHECK_FALSE(msi_dev.configure_msi(0, &root_irq_cap) != 0);
            LC_CHECK_FALSE(!msi_dev.irq_active[0] || msi_dev.irq_cslots[0].is_null());
            LC_CHECK_FALSE(msi_dev.irq_cslots[0].type() != CapType::BoundDeviceIrq || msi_dev.irq_cslots[0].get()->owner != &msi_dev);

            CapSlot desc_irq_cap = msi_dev.irq_cslots[0].slot().create_child<IRQHandlerData>(CapRights::ALL, 121ULL, &msi_irq);
            LC_CHECK_FALSE(msi_dev.configure_msi(0, &desc_irq_cap) != SYS_ERR_INVALID);
            LC_CHECK_FALSE(!msi_dev.irq_active[0] || msi_dev.irq_cslots[0].is_null());

            desc_irq_cap.reset();
            msi_dev.irq_cslots[0].reset();
            root_irq_cap.reset();
            iommu::flush_iotlb_if_pending();
            test_ram->reset();
        }

        // CpuLocal::tlb_flush_pending state transition
        {
            bool saved_pending = get_cpu_local().tlb_flush_pending;
            get_cpu_local().tlb_flush_pending = false;
            mark_tlb_flush_pending();
            LC_CHECK_FALSE(!get_cpu_local().tlb_flush_pending);
            flush_tlb_if_pending();
            LC_CHECK_FALSE(get_cpu_local().tlb_flush_pending);
            get_cpu_local().tlb_flush_pending = saved_pending;
        }

        // Per-CPU TSS/IST, Scheduler execution state, atomic thread IDs, and MmuOps
        {
            LC_CHECK_FALSE(oz::x86_64::getTssIst(1, 0) != oz::getDfIstStackTop());
            LC_CHECK_FALSE(oz::x86_64::getTssIst(2, 0) != oz::getNmiIstStackTop());
            LC_CHECK_FALSE(oz::x86_64::getTssIst(3, 0) != oz::getMcIstStackTop());
            LC_CHECK_FALSE(oz::x86_64::getTssIst(1, oz::x86_64::MAX_CPUS) != 0);

            Scheduler& sched = Kernel::instance().getScheduler();
            LC_CHECK_FALSE(&sched.baseDomain() != &get_cpu_local().sched.base_domain);

            std::uint64_t tid1 = sched.allocateThreadId();
            std::uint64_t tid2 = sched.allocateThreadId();
            LC_CHECK_FALSE(tid2 != tid1 + 1);

            PhysFrame active_pml4{};
            LC_CHECK_FALSE(!PhysFrame::try_from_raw(oz::x86_64::readCR3() & ~PAGE_MASK, active_pml4));
            LC_CHECK_FALSE(!oz::arch::is_address_space_active(active_pml4));
        }
    }


    return LifecycleTestResult{};
}

} // namespace oz
