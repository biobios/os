#include "ktest_helpers.hpp"

namespace oz::ktest {
namespace {


void run_iommu_and_device_capability_tests() {
    oz::sys_debug_print("\n\r--- 35. IOMMU, IOPageTable, DeviceControl, IommuGroup & Device Tests ---\n\r");

    // [1/9] IOPageTable Retype & Non-retypeable Device Types
    {
        std::uint32_t io_ram = oz::sys_ram_slice(oz::CAP_RAM, 64);
        std::uint32_t root_iopt = oz::sys_io_pagetable_alloc(io_ram, 0);
        std::uint32_t l1_iopt   = oz::sys_io_pagetable_alloc(io_ram, 1);
        std::uint32_t bad_l0    = oz::sys_io_pagetable_alloc(io_ram, 99);

        oz::CapInfo root_info{};
        int id_res = oz::sys_cap_identify(root_iopt, &root_info);

        std::uint32_t tmp_slot = oz::g_slot_allocator.allocate_one();
        int r_dc  = oz::sys_ram_retype(io_ram, oz::ObjectType::DeviceControl, 0, oz::CAP_SELF_CSPACE, tmp_slot);
        int r_grp = oz::sys_ram_retype(io_ram, oz::ObjectType::IommuGroup, 0, oz::CAP_SELF_CSPACE, tmp_slot);
        int r_dev = oz::sys_ram_retype(io_ram, oz::ObjectType::Device, 0, oz::CAP_SELF_CSPACE, tmp_slot);
        oz::g_slot_allocator.free(tmp_slot);

        bool ok = (io_ram != oz::INVALID_CAP_ID) &&
                  (root_iopt != oz::INVALID_CAP_ID) &&
                  (l1_iopt != oz::INVALID_CAP_ID) &&
                  (bad_l0 == oz::INVALID_CAP_ID) &&
                  (id_res == 0 && root_info.type == static_cast<std::uint8_t>(oz::CapType::IOPageTable) && root_info.level >= 3) &&
                  (r_dc == oz::SYS_ERR_INVALID_TYPE && r_grp == oz::SYS_ERR_INVALID_TYPE && r_dev == oz::SYS_ERR_INVALID_TYPE);

        if (l1_iopt != oz::INVALID_CAP_ID) oz::sys_cap_delete(l1_iopt);
        if (root_iopt != oz::INVALID_CAP_ID) oz::sys_cap_delete(root_iopt);
        if (io_ram != oz::INVALID_CAP_ID) oz::sys_cap_delete(io_ram);
        TEST_REPORT("KTEST", "IOMMU [1/9] IOPageTable Retype & DeviceControl/Group/Device Retype rejected", ok);
    }

    // [2/9] IOPTOp::{MapTable, MapFrame, Unmap}, IoMapFrameFlags, FRAME_FLAG_IS_DEVICE rejection, CDT auto-unmap
    {
        std::uint32_t io_ram = oz::sys_ram_slice(oz::CAP_RAM, 64);
        std::uint32_t l2 = oz::sys_io_pagetable_alloc(io_ram, 2);
        std::uint32_t l1 = oz::sys_io_pagetable_alloc(io_ram, 1);
        std::uint32_t fr_rw = oz::sys_frame_alloc(io_ram, 2);

        // Create Read-Only and Write-Only frames
        oz::CapRights ro_r = oz::CapRights::for_frame(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::Memory::READ);
        oz::CapRights wo_r = oz::CapRights::for_frame(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::Memory::WRITE);
        std::uint32_t fr_ro = oz::sys_cap_mint(fr_rw, ro_r.raw());
        std::uint32_t fr_wo = oz::sys_cap_mint(fr_rw, wo_r.raw());

        // Map l1 into l2 at slot 511 (verifies full 512-entry range)
        int map_tbl_ok = oz::sys_iopt_map_table(l2, 511, l1);
        int map_tbl_dup = oz::sys_iopt_map_table(l2, 511, l1); // SYS_ERR_BUSY

        // Map Read-Only & Write-Only independently
        int map_ro_ok  = oz::sys_iopt_map_frame(l1, 0, fr_ro, oz::IoMapFrameFlags::READ);
        int map_ro_bad = oz::sys_iopt_map_frame(l1, 1, fr_ro, oz::IoMapFrameFlags::WRITE); // SYS_ERR_PERM
        int map_wo_ok  = oz::sys_iopt_map_frame(l1, 2, fr_wo, oz::IoMapFrameFlags::WRITE);
        int map_zero   = oz::sys_iopt_map_frame(l1, 3, fr_rw, oz::IoMapFrameFlags::NONE);  // SYS_ERR_INVALID
        int map_dev_fb = oz::sys_iopt_map_frame(l1, 4, oz::CAP_FRAMEBUFFER, oz::IoMapFrameFlags::READ); // SYS_ERR_PERM

        // Rights check on IOPageTable (UNMAP-only cannot map, MAP-only cannot unmap)
        oz::CapRights map_only_r = oz::CapRights::for_io_pagetable(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::IOPageTable::MAP);
        oz::CapRights unmap_only_r = oz::CapRights::for_io_pagetable(oz::SlotRights::ALL, oz::CommRights::GRANT, oz::ObjectRights::IOPageTable::UNMAP);
        std::uint32_t l1_map_only = oz::sys_cap_mint(l1, map_only_r.raw());
        std::uint32_t l1_unmap_only = oz::sys_cap_mint(l1, unmap_only_r.raw());
        int perm_unmap_denied = oz::sys_iopt_unmap(l1_map_only, 0);
        int perm_map_denied = oz::sys_iopt_map_frame(l1_unmap_only, 5, fr_rw, oz::IoMapFrameFlags::READ);
        int unmap_ok = oz::sys_iopt_unmap(l1_unmap_only, 0);

        // CDT revoke on fr_wo auto-unmaps slot 2 -> remapping slot 2 succeeds
        oz::sys_cap_revoke(fr_wo);
        oz::sys_cap_delete(fr_wo);
        int remap_after_revoke = oz::sys_iopt_map_frame(l1, 2, fr_rw, oz::IoMapFrameFlags::READ | oz::IoMapFrameFlags::WRITE, 1);

        bool ok = (map_tbl_ok == 0 && map_tbl_dup == oz::SYS_ERR_BUSY) &&
                  (map_ro_ok == 0 && map_ro_bad == oz::SYS_ERR_PERM) &&
                  (map_wo_ok == 0 && map_zero == oz::SYS_ERR_INVALID && map_dev_fb == oz::SYS_ERR_PERM) &&
                  (perm_unmap_denied == oz::SYS_ERR_PERM && perm_map_denied == oz::SYS_ERR_PERM && unmap_ok == 0) &&
                  (remap_after_revoke == 0);

        oz::sys_cap_delete(l1_unmap_only);
        oz::sys_cap_delete(l1_map_only);
        oz::sys_cap_delete(fr_ro);
        oz::sys_cap_delete(fr_rw);
        oz::sys_cap_delete(l1);
        oz::sys_cap_delete(l2);
        oz::sys_cap_delete(io_ram);
        TEST_REPORT("KTEST", "IOMMU [2/9] IOPTOp MapTable/MapFrame(RO/WO/Device)/Unmap & CDT auto-unmap", ok);
    }

    // Locate AHCI (01:06:01) & another group for BindIOAS/Device tests
    std::uint32_t gcnt = 0;
    std::uint8_t pt_levels = 0;
    bool iommu_on = false;
    int gc_res = oz::sys_device_control_get_group_count(oz::CAP_DEVICE_CONTROL, &gcnt, &pt_levels, &iommu_on);

    std::uint32_t ahci_gid = 0xFFFFFFFFU, ahci_sbdf = 0, other_gid = 0xFFFFFFFFU;
    for (std::uint32_t g = 0; g < gcnt; ++g) {
        std::uint32_t dcnt = 0;
        if (oz::sys_device_control_get_group_device_count(oz::CAP_DEVICE_CONTROL, g, &dcnt) != 0 || dcnt == 0) continue;
        bool is_ahci_grp = false;
        for (std::uint32_t i = 0; i < dcnt; ++i) {
            std::uint32_t sbdf = 0, vd = 0, cls = 0;
            if (oz::sys_device_control_get_group_device_info(oz::CAP_DEVICE_CONTROL, g, i, &sbdf, &vd, &cls) == 0) {
                if (cls == 0x010601U) {
                    ahci_gid = g;
                    ahci_sbdf = sbdf;
                    is_ahci_grp = true;
                }
            }
        }
        if (!is_ahci_grp && other_gid == 0xFFFFFFFFU) {
            other_gid = g;
        }
    }

    TEST_REPORT("KTEST", "IOMMU [3/9] DeviceControl enumeration & VT-d active",
                gc_res == 0 && gcnt >= 2 && pt_levels >= 3 && iommu_on && ahci_gid != 0xFFFFFFFFU && other_gid != 0xFFFFFFFFU);

    // [4/9] IommuGroupOp::{BindIOAS, UnbindIOAS}: non-root rejected, duplicate SYS_ERR_BUSY, shared IOAS, CDT revoke auto-unbind
    {
        std::uint32_t io_ram = oz::sys_ram_slice(oz::CAP_RAM, 64);
        std::uint32_t root_iopt = oz::sys_io_pagetable_alloc(io_ram, 0);
        std::uint32_t l1_iopt   = oz::sys_io_pagetable_alloc(io_ram, 1);

        std::uint32_t grp1 = oz::g_slot_allocator.allocate_one();
        std::uint32_t grp2 = oz::g_slot_allocator.allocate_one();
        int cg1 = oz::sys_device_control_create_group(oz::CAP_DEVICE_CONTROL, ahci_gid, oz::CAP_SELF_CSPACE, grp1);
        int cg2 = oz::sys_device_control_create_group(oz::CAP_DEVICE_CONTROL, other_gid, oz::CAP_SELF_CSPACE, grp2);

        int bind_l1_err  = oz::sys_iommu_group_bind_ioas(grp1, l1_iopt);          // SYS_ERR_INVALID (non-root)
        int bind_ok1     = oz::sys_iommu_group_bind_ioas(grp1, root_iopt);        // 0
        int bind_busy    = oz::sys_iommu_group_bind_ioas(grp1, root_iopt);        // SYS_ERR_BUSY
        int bind_shared2 = oz::sys_iommu_group_bind_ioas(grp2, root_iopt);        // 0 (shared IOAS)
        int unbind1      = oz::sys_iommu_group_unbind_ioas(grp1);                 // 0
        int rebind1      = oz::sys_iommu_group_bind_ioas(grp1, root_iopt);        // 0

        // Revoking root_iopt auto-unbinds BOTH grp1 and grp2!
        oz::sys_cap_revoke(root_iopt);
        oz::sys_cap_delete(root_iopt);
        int unbind_after_revoke = oz::sys_iommu_group_unbind_ioas(grp1); // SYS_ERR_INVALID_STATE

        bool ok = (cg1 == 0 && cg2 == 0) &&
                  (bind_l1_err == oz::SYS_ERR_INVALID) &&
                  (bind_ok1 == 0 && bind_busy == oz::SYS_ERR_BUSY) &&
                  (bind_shared2 == 0 && unbind1 == 0 && rebind1 == 0) &&
                  (unbind_after_revoke == oz::SYS_ERR_INVALID_STATE);

        oz::sys_cap_delete(grp2);
        oz::sys_cap_delete(grp1);
        oz::sys_cap_delete(l1_iopt);
        oz::sys_cap_delete(io_ram);
        TEST_REPORT("KTEST", "IOMMU [4/9] IommuGroup BindIOAS/UnbindIOAS/Share/Busy & CDT revoke auto-unbind", ok);
    }

    // [5/9] DeviceOp::SetBusMaster requires bound IOAS & clears on IOAS revoke
    {
        std::uint32_t io_ram = oz::sys_ram_slice(oz::CAP_RAM, 32);
        std::uint32_t root_iopt = oz::sys_io_pagetable_alloc(io_ram, 0);
        std::uint32_t grp = oz::g_slot_allocator.allocate_one();
        std::uint32_t dev = oz::g_slot_allocator.allocate_one();
        oz::sys_device_control_create_group(oz::CAP_DEVICE_CONTROL, ahci_gid, oz::CAP_SELF_CSPACE, grp);
        oz::sys_iommu_group_create_device(grp, ahci_sbdf, oz::CAP_SELF_CSPACE, dev);

        int bme_unbound = oz::sys_device_set_bus_master(dev, true); // SYS_ERR_INVALID_STATE
        int bind_ok = oz::sys_iommu_group_bind_ioas(grp, root_iopt);
        int bme_bound = oz::sys_device_set_bus_master(dev, true);   // 0
        std::uint32_t cmd_on = 0;
        oz::sys_device_read_config(dev, 0x04, 2, &cmd_on);

        // Delete root_iopt -> Binding CSlot auto-releases -> BME cleared synchronously!
        oz::sys_cap_revoke(root_iopt);
        oz::sys_cap_delete(root_iopt);
        std::uint32_t cmd_off = 0;
        oz::sys_device_read_config(dev, 0x04, 2, &cmd_off);
        int bme_re_err = oz::sys_device_set_bus_master(dev, true); // SYS_ERR_INVALID_STATE

        bool ok = (bme_unbound == oz::SYS_ERR_INVALID_STATE) &&
                  (bind_ok == 0 && bme_bound == 0 && (cmd_on & 0x4U) != 0) &&
                  ((cmd_off & 0x4U) == 0 && bme_re_err == oz::SYS_ERR_INVALID_STATE);

        oz::sys_cap_delete(dev);
        oz::sys_cap_delete(grp);
        oz::sys_cap_delete(io_ram);
        TEST_REPORT("KTEST", "IOMMU [5/9] Device SetBusMaster IOAS guard & crash/revoke immediate BME stop", ok);
    }

    // [6/9] Delete NEVER triggers Revoke: Group delete keeps Device alive; Device delete reparents BAR Frame
    {
        std::uint32_t io_ram = oz::sys_ram_slice(oz::CAP_RAM, 32);
        std::uint32_t root_iopt = oz::sys_io_pagetable_alloc(io_ram, 0);
        std::uint32_t grp = oz::g_slot_allocator.allocate_one();
        std::uint32_t dev = oz::g_slot_allocator.allocate_one();
        std::uint32_t bar = oz::g_slot_allocator.allocate_one();

        oz::sys_device_control_create_group(oz::CAP_DEVICE_CONTROL, ahci_gid, oz::CAP_SELF_CSPACE, grp);
        oz::sys_iommu_group_bind_ioas(grp, root_iopt);
        oz::sys_iommu_group_create_device(grp, ahci_sbdf, oz::CAP_SELF_CSPACE, dev);
        int bar_ok = oz::sys_device_derive_bar_frame(dev, 5, oz::CAP_SELF_CSPACE, bar);

        // Delete IommuGroup Cap: Device Cap reparents to DeviceControl, IOAS stays bound!
        oz::sys_cap_delete(grp);
        int bme_after_grp_del = oz::sys_device_set_bus_master(dev, true);

        // Delete Device Cap: BAR Frame Cap reparents to DeviceControl (NOT revoked!)
        oz::sys_cap_delete(dev);
        std::uint64_t bar_sz = oz::sys_frame_size(bar);

        // Explicit Revoke on DeviceControl reclaims reparented BAR Frame Cap;
        // reaching ref_count == 0 on IommuGroupEntry / PciDeviceEntry must NOT implicitly reset IOAS or BME (Issue 0135)
        oz::sys_cap_revoke(oz::CAP_DEVICE_CONTROL);
        std::uint64_t bar_sz_after_rev = oz::sys_frame_size(bar);
        oz::g_slot_allocator.free(bar);

        std::uint32_t grp2 = oz::g_slot_allocator.allocate_one();
        std::uint32_t dev2 = oz::g_slot_allocator.allocate_one();
        oz::sys_device_control_create_group(oz::CAP_DEVICE_CONTROL, ahci_gid, oz::CAP_SELF_CSPACE, grp2);
        oz::sys_iommu_group_create_device(grp2, ahci_sbdf, oz::CAP_SELF_CSPACE, dev2);
        std::uint32_t cmd_kept = 0;
        oz::sys_device_read_config(dev2, 0x04, 2, &cmd_kept);
        int bind_still_busy = oz::sys_iommu_group_bind_ioas(grp2, root_iopt);

        // Explicit Revoke on root_iopt clears IOAS binding and BME synchronously
        oz::sys_cap_revoke(root_iopt);
        std::uint32_t cmd_after = 0;
        oz::sys_device_read_config(dev2, 0x04, 2, &cmd_after);
        int unbind_after = oz::sys_iommu_group_unbind_ioas(grp2);

        oz::sys_cap_delete(dev2);
        oz::sys_cap_delete(grp2);
        oz::sys_cap_delete(root_iopt);
        oz::sys_cap_delete(io_ram);
        TEST_REPORT("KTEST", "IOMMU [6/9] Delete never revokes or resets ref_count==0 device; IOAS Revoke stops DMA",
                    bar_ok == 0 && bme_after_grp_del == 0 && bar_sz >= 4096 && bar_sz_after_rev == 0 &&
                    (cmd_kept & 0x4U) != 0 && bind_still_busy == oz::SYS_ERR_BUSY &&
                    (cmd_after & 0x4U) == 0 && unbind_after == oz::SYS_ERR_INVALID_STATE);
    }

    // [7/9] Device Config Whitelist (ext space & BME & BAR write denied) + BAR Frame rejected by IOPTOp::MapFrame
    {
        std::uint32_t io_ram = oz::sys_ram_slice(oz::CAP_RAM, 32);
        std::uint32_t l1_iopt = oz::sys_io_pagetable_alloc(io_ram, 1);
        std::uint32_t grp = oz::g_slot_allocator.allocate_one();
        std::uint32_t dev = oz::g_slot_allocator.allocate_one();
        std::uint32_t bar = oz::g_slot_allocator.allocate_one();

        oz::sys_device_control_create_group(oz::CAP_DEVICE_CONTROL, ahci_gid, oz::CAP_SELF_CSPACE, grp);
        oz::sys_iommu_group_create_device(grp, ahci_sbdf, oz::CAP_SELF_CSPACE, dev);
        oz::sys_device_derive_bar_frame(dev, 5, oz::CAP_SELF_CSPACE, bar);

        std::uint32_t vid = 0;
        int rc_ok = oz::sys_device_read_config(dev, 0x00, 2, &vid);
        int wc_ext = oz::sys_device_write_config(dev, 0x100, 4, 0);     // SYS_ERR_PERM
        int wc_bar = oz::sys_device_write_config(dev, 0x24, 4, 0);      // SYS_ERR_PERM
        std::uint32_t cur_cmd = 0;
        oz::sys_device_read_config(dev, 0x04, 2, &cur_cmd);
        int wc_bme = oz::sys_device_write_config(dev, 0x04, 2, cur_cmd | 0x4U); // SYS_ERR_PERM
        int wc_intx = oz::sys_device_write_config(dev, 0x04, 2, cur_cmd | (1U << 10)); // 0 (INTx disable allowed)
        oz::sys_device_write_config(dev, 0x04, 2, cur_cmd);

        int map_bar_to_ioas = oz::sys_iopt_map_frame(l1_iopt, 0, bar, oz::IoMapFrameFlags::READ | oz::IoMapFrameFlags::WRITE);

        oz::sys_cap_delete(bar);
        oz::sys_cap_delete(dev);
        oz::sys_cap_delete(grp);
        oz::sys_cap_delete(l1_iopt);
        oz::sys_cap_delete(io_ram);

        TEST_REPORT("KTEST", "IOMMU [7/9] Device WriteConfig strict whitelist & BAR Frame denied in IOAS",
                    rc_ok == 0 && vid == 0x8086U && wc_ext == oz::SYS_ERR_PERM &&
                    wc_bar == oz::SYS_ERR_PERM && wc_bme == oz::SYS_ERR_PERM &&
                    wc_intx == 0 && map_bar_to_ioas == oz::SYS_ERR_PERM);
    }

    // [8/9] CAP_ROOT_IOPORT / CAP_ROOT_IOPORT_HIGH exclude 0xCF8..0xCFF
    {
        std::uint32_t s_low = oz::g_slot_allocator.allocate_one();
        std::uint32_t s_high = oz::g_slot_allocator.allocate_one();
        int c_cf8_low  = oz::sys_ioport_create(oz::CAP_ROOT_IOPORT, 0xCF8, 8, oz::CAP_SELF_CSPACE, s_low);
        int c_cf8_high = oz::sys_ioport_create(oz::CAP_ROOT_IOPORT_HIGH, 0xCF8, 8, oz::CAP_SELF_CSPACE, s_high);
        int w_cf8_low  = oz::sys_ioport_write(oz::CAP_ROOT_IOPORT, 0xCF8, 0, 4);
        int w_cf8_high = oz::sys_ioport_write(oz::CAP_ROOT_IOPORT_HIGH, 0xCFC, 0, 4);
        int c_high_ok  = oz::sys_ioport_create(oz::CAP_ROOT_IOPORT_HIGH, 0x1000, 4, oz::CAP_SELF_CSPACE, s_high);
        if (c_high_ok == 0) oz::sys_cap_delete(s_high);
        oz::g_slot_allocator.free(s_high);
        oz::g_slot_allocator.free(s_low);

        TEST_REPORT("KTEST", "IOMMU [8/9] PCI config ports 0xCF8..0xCFF excluded from IOPort caps",
                    c_cf8_low == oz::SYS_ERR_INVALID && c_cf8_high == oz::SYS_ERR_INVALID &&
                    w_cf8_low == oz::SYS_ERR_INVALID && w_cf8_high == oz::SYS_ERR_INVALID && c_high_ok == 0);
    }

    // [9/9] FaultNotification, ConfigureMsi + IRQHandler binding, and GENERIC_OP_DERIVE on new Cap types
    {
        std::uint32_t io_ram = oz::sys_ram_slice(oz::CAP_RAM, 32);
        std::uint32_t iopt = oz::sys_io_pagetable_alloc(io_ram, 0);
        std::uint32_t notif = oz::sys_notification_create(oz::CAP_RAM);
        std::uint32_t irq = oz::sys_irq_get(oz::CAP_IRQ_CNODE, 0x55);

        std::uint32_t grp = oz::g_slot_allocator.allocate_one();
        std::uint32_t dev = oz::g_slot_allocator.allocate_one();
        oz::sys_device_control_create_group(oz::CAP_DEVICE_CONTROL, ahci_gid, oz::CAP_SELF_CSPACE, grp);
        oz::sys_iommu_group_create_device(grp, ahci_sbdf, oz::CAP_SELF_CSPACE, dev);

        int fn_ok = ktest_bind_iommu_fault_notif(grp, notif, 0xABCD);
        std::uint64_t faddr = 0, finfo = 0;
        int gf_ok = oz::sys_iommu_group_get_last_fault(grp, &faddr, &finfo);
        int fn_clr = ktest_bind_iommu_fault_notif(grp, 0, 0);

        int msi_ok = oz::sys_device_configure_msi(dev, 0, irq);
        // Revoking irq automatically cleans up Device's bound IRQ & IRTE
        oz::sys_cap_revoke(irq);
        int msi_clr = oz::sys_device_configure_msi(dev, 0, 0);

        // GENERIC_OP_DERIVE attenuation on all 4 new Cap types
        std::uint32_t d_iopt = oz::g_slot_allocator.allocate_one();
        std::uint32_t d_dc   = oz::g_slot_allocator.allocate_one();
        std::uint32_t d_grp  = oz::g_slot_allocator.allocate_one();
        std::uint32_t d_dev  = oz::g_slot_allocator.allocate_one();
        int drv1 = oz::sys_cap_derive(iopt, d_iopt, oz::CapRights::for_io_pagetable(oz::SlotRights::NONE, oz::CommRights::NONE, oz::ObjectRights::IOPageTable::MAP).raw());
        int drv2 = oz::sys_cap_derive(oz::CAP_DEVICE_CONTROL, d_dc, oz::CapRights::for_device_control(oz::SlotRights::NONE, oz::CommRights::NONE).raw());
        int drv3 = oz::sys_cap_derive(grp, d_grp, oz::CapRights::for_iommu_group(oz::SlotRights::NONE, oz::CommRights::NONE, oz::ObjectRights::IommuGroup::BIND_IOAS).raw());
        int drv4 = oz::sys_cap_derive(dev, d_dev, oz::CapRights::for_device(oz::SlotRights::NONE, oz::CommRights::NONE, oz::ObjectRights::Device::CONFIG_READ).raw());

        // Attenuated Device Cap denies BUS_MASTER
        int denied_bme = oz::sys_device_set_bus_master(d_dev, true);
        // Attenuated IommuGroup Cap denies CREATE_DEVICE
        std::uint32_t tmp = oz::g_slot_allocator.allocate_one();
        int denied_cdev = oz::sys_iommu_group_create_device(d_grp, ahci_sbdf, oz::CAP_SELF_CSPACE, tmp);
        oz::g_slot_allocator.free(tmp);

        oz::sys_cap_delete(d_dev);
        oz::sys_cap_delete(d_grp);
        oz::sys_cap_delete(d_dc);
        oz::sys_cap_delete(d_iopt);
        oz::sys_cap_delete(dev);
        oz::sys_cap_delete(grp);
        oz::sys_cap_delete(irq);
        oz::sys_cap_delete(notif);
        oz::sys_cap_delete(iopt);
        oz::sys_cap_delete(io_ram);

        TEST_REPORT("KTEST", "IOMMU [9/9] FaultNotif, ConfigureMsi+IRTE revoke cleanup & Derive attenuation",
                    fn_ok == 0 && gf_ok == 0 && finfo == 0 && fn_clr == 0 &&
                    msi_ok == 0 && msi_clr == 0 &&
                    drv1 == 0 && drv2 == 0 && drv3 == 0 && drv4 == 0 &&
                    denied_bme == oz::SYS_ERR_PERM && denied_cdev == oz::SYS_ERR_PERM);
    }
}

REGISTER_TEST_SUITE("iommu_device/iommu_and_device_capability", run_iommu_and_device_capability_tests);

} // namespace
} // namespace oz::ktest
