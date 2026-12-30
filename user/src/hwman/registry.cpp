#include "registry.hpp"
#include <oz/CapabilityTypes.hpp>
#include <oz/ErrorCodes.hpp>
#include <oz/kproto/cnode.hpp>
#include <oz/kproto/cpu.hpp>
#include <oz/kproto/device.hpp>
#include <oz/kproto/frame.hpp>
#include <oz/kproto/ioport.hpp>
#include <oz/kproto/irq.hpp>
#include <oz/rt/root_cspace.hpp>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace oz::hwman {
namespace {

constexpr std::uint64_t TOKEN_GEN_MASK = (std::uint64_t{1} << 48) - 1ULL;
constexpr std::uint32_t INVALID_INDEX = 0xFFFFFFFFU;
constexpr std::size_t MAX_DEVICE_IRQS = 4;

[[nodiscard]] constexpr std::uint64_t make_token(std::uint64_t gen,
                                                 std::uint32_t index) noexcept {
    return ((gen & TOKEN_GEN_MASK) << 16) | (static_cast<std::uint64_t>(index) & 0xFFFFULL);
}

[[nodiscard]] constexpr bool decode_token(std::uint64_t token,
                                          std::uint32_t max_entries,
                                          std::uint32_t& out_idx,
                                          std::uint64_t& out_gen) noexcept {
    if (token == INVALID_TOKEN) {
        return false;
    }
    const auto idx = static_cast<std::uint32_t>(token & 0xFFFFULL);
    const std::uint64_t gen = token >> 16;
    if (idx >= max_entries || gen == 0 || gen > TOKEN_GEN_MASK) {
        return false;
    }
    out_idx = idx;
    out_gen = gen;
    return true;
}

[[nodiscard]] bool validate_cap_rights(sys::CPtr cptr,
                                       CapType expected_type,
                                       CapRights required_rights) noexcept {
    if (cptr.is_null()) {
        return false;
    }
    auto id_res = kproto::cnode::identify(sys::CPTR_ROOT, cptr);
    if (!id_res.is_ok()) {
        return false;
    }
    const CapInfo& info = id_res.value();
    if (static_cast<CapType>(info.type) != expected_type) {
        return false;
    }
    return required_rights.is_subset_of(CapRights::from_raw(info.rights));
}

[[nodiscard]] ipc::ReplyMessage status_reply(OzError err) noexcept {
    const StatusResp resp{
        .status = static_cast<std::int32_t>(err),
        .reserved = 0,
    };
    return ipc::ReplyMessage::from_payload(resp);
}

[[nodiscard]] ipc::ReplyMessage acquire_group_error_reply(
    OzError err,
    AcquireFailureDetail detail) noexcept {
    const AcquireGroupResp resp{
        .status = static_cast<std::int32_t>(err),
        .detail = static_cast<std::uint32_t>(detail),
        .group_id = 0,
        .device_count = 0,
    };
    return ipc::ReplyMessage::from_payload(resp);
}

[[nodiscard]] ipc::ReplyMessage finish_reset_resp(OzError status,
                                                  std::int32_t kernel_err,
                                                  std::uint32_t remaining_flr) noexcept {
    const FinishResetResp resp{
        .status = static_cast<std::int32_t>(status),
        .kernel_err = kernel_err,
        .remaining_flr_devices = remaining_flr,
        .reserved = 0,
    };
    return ipc::ReplyMessage::from_payload(resp);
}

} // namespace

bool HardwareRegistry::init_device_control(sys::CPtr dev_ctrl) noexcept {
    if (!validate_cap_rights(dev_ctrl, CapType::DeviceControl, DEVICE_CONTROL_REQUIRED_RIGHTS)) {
        return false;
    }
    auto cnt_res = kproto::device::control_get_group_count(dev_ctrl);
    if (!cnt_res.is_ok()) {
        return false;
    }
    const auto& cnt = cnt_res.value();
    if (cnt.group_count > MAX_IOMMU_GROUPS) {
        return false;
    }

    dev_ctrl_ = dev_ctrl;
    iommu_pt_levels_ = cnt.iommu_pt_levels;
    iommu_enabled_ = cnt.iommu_enabled;
    group_count_ = 0;
    device_count_ = 0;

    for (std::uint32_t gid = 0; gid < cnt.group_count; ++gid) {
        auto dcnt_res = kproto::device::control_get_group_device_count(dev_ctrl, gid);
        if (!dcnt_res.is_ok()) {
            return false;
        }
        const std::uint32_t dcnt = dcnt_res.value();
        if (device_count_ + dcnt > MAX_DEVICES) {
            return false;
        }

        auto grp_slot = rt::RootCSpace::alloc();
        if (!grp_slot.is_ok()) {
            return false;
        }
        rt::OwnedCPtr grp_cap = std::move(grp_slot.value());
        if (!kproto::device::control_create_group(dev_ctrl, gid, grp_cap.cptr()).is_ok()) {
            return false;
        }

        IommuGroupRecord& grecord = groups_[group_count_];
        grecord.root_group_cap = std::move(grp_cap);
        grecord.group_id = gid;
        grecord.device_offset = device_count_;
        grecord.device_count = dcnt;
        grecord.irq_count = 0;
        grecord.ioport_count = 0;
        grecord.owner_badge = 0;
        grecord.state = static_cast<std::uint8_t>(GroupState::Free);
        grecord.lease_purpose = static_cast<std::uint8_t>(LeasePurpose::None);

        bool all_flr = (dcnt > 0);
        for (std::uint32_t i = 0; i < dcnt; ++i) {
            auto info_res = kproto::device::control_get_group_device_info(dev_ctrl, gid, i);
            if (!info_res.is_ok()) {
                return false;
            }
            const auto& info = info_res.value();

            auto dev_slot = rt::RootCSpace::alloc();
            if (!dev_slot.is_ok()) {
                return false;
            }
            rt::OwnedCPtr dev_cap = std::move(dev_slot.value());
            if (!kproto::device::group_create_device(
                     grecord.root_group_cap.cptr(), info.segment_bdf, dev_cap.cptr())
                     .is_ok()) {
                return false;
            }

            DeviceRecord& drecord = devices_[device_count_++];
            drecord.root_dev_cap = std::move(dev_cap);
            drecord.device_flags = info.flags;
            drecord.segment_bdf = info.segment_bdf;
            drecord.vendor_device_id = info.vendor_device_id;
            drecord.class_code = info.class_code;
            drecord.flr_state = static_cast<std::uint8_t>(FlrState::NotApplicable);
            drecord.flr_capable = info.flr_capable();
            if (!drecord.flr_capable) {
                all_flr = false;
            }
        }
        grecord.all_flr_capable = all_flr;
        ++group_count_;
    }

    return true;
}

bool HardwareRegistry::register_cpu_core(sys::CPtr core_cptr) noexcept {
    if (!validate_cap_rights(core_cptr, CapType::CpuCore, CPU_CORE_REQUIRED_RIGHTS)) {
        return false;
    }
    auto info_res = kproto::cpu::get_core_info(core_cptr);
    if (!info_res.is_ok()) {
        return false;
    }
    const auto& info = info_res.value();
    if (info.cpu_id >= MAX_CPUS) {
        return false;
    }
    CpuIrqPool& pool = cpus_[info.cpu_id];
    if (pool.present) {
        return true;
    }
    pool.core_cptr = core_cptr;
    pool.cpu_id = info.cpu_id;
    pool.apic_id = info.apic_id;
    pool.present = true;
    ++cpu_count_;
    return true;
}

bool HardwareRegistry::register_ioport_low(sys::CPtr port_cptr) noexcept {
    if (!validate_cap_rights(port_cptr, CapType::IOPort, IOPORT_REQUIRED_RIGHTS)) {
        return false;
    }
    ioport_low_ = port_cptr;
    return true;
}

bool HardwareRegistry::register_ioport_high(sys::CPtr port_cptr) noexcept {
    if (!validate_cap_rights(port_cptr, CapType::IOPort, IOPORT_REQUIRED_RIGHTS)) {
        return false;
    }
    ioport_high_ = port_cptr;
    return true;
}

bool HardwareRegistry::register_framebuffer(sys::CPtr fb_cptr, std::uint32_t flags) noexcept {
    if (!validate_cap_rights(fb_cptr, CapType::Frame, FB_REQUIRED_RIGHTS)) {
        return false;
    }
    auto phys_res = kproto::frame::get_phys(fb_cptr);
    auto size_res = kproto::frame::get_size(fb_cptr);
    if (!phys_res.is_ok() || !size_res.is_ok()) {
        return false;
    }
    auto slot = rt::RootCSpace::alloc();
    if (!slot.is_ok()) {
        return false;
    }
    rt::OwnedCPtr root_copy = std::move(slot.value());
    if (!kproto::cnode::copy(sys::CPTR_ROOT, root_copy.cptr(), fb_cptr, FB_REQUIRED_RIGHTS).is_ok()) {
        return false;
    }
    fb_.root_cap = std::move(root_copy);
    fb_.phys_addr = phys_res.value();
    fb_.size_bytes = size_res.value();
    fb_.width = unpack_fb_width(flags);
    fb_.height = unpack_fb_height(flags);
    fb_.present = true;
    fb_.leased = false;
    fb_.owner_badge = 0;
    return true;
}

std::uint64_t HardwareRegistry::next_generation() noexcept {
    const std::uint64_t gen = next_gen_;
    next_gen_ = (next_gen_ + 1ULL) & TOKEN_GEN_MASK;
    if (next_gen_ == 0) {
        next_gen_ = 1;
    }
    return gen;
}

std::uint32_t HardwareRegistry::alloc_irq_slot() const noexcept {
    for (std::uint32_t i = 0; i < MAX_IRQ_ENTRIES; ++i) {
        if (!irqs_[i].active) {
            return i;
        }
    }
    return INVALID_INDEX;
}

std::uint32_t HardwareRegistry::alloc_ioport_slot() const noexcept {
    for (std::uint32_t i = 0; i < MAX_IOPORT_ENTRIES; ++i) {
        if (!ioports_[i].active) {
            return i;
        }
    }
    return INVALID_INDEX;
}

bool HardwareRegistry::alloc_vector(std::uint32_t cpu_id, std::uint8_t& out_vec) noexcept {
    if (cpu_id >= MAX_CPUS || !cpus_[cpu_id].present) {
        return false;
    }
    CpuIrqPool& pool = cpus_[cpu_id];
    for (std::uint32_t vec = USER_IRQ_VECTOR_MIN; vec <= USER_IRQ_VECTOR_MAX; ++vec) {
        const std::uint32_t word = vec >> 6;
        const std::uint64_t bit = std::uint64_t{1} << (vec & 63U);
        if ((pool.allocated_vectors[word] & bit) == 0) {
            pool.allocated_vectors[word] |= bit;
            out_vec = static_cast<std::uint8_t>(vec);
            return true;
        }
    }
    return false;
}

void HardwareRegistry::free_vector(std::uint32_t cpu_id, std::uint8_t vec) noexcept {
    if (cpu_id >= MAX_CPUS) {
        return;
    }
    const std::uint32_t word = static_cast<std::uint32_t>(vec) >> 6;
    const std::uint64_t bit = std::uint64_t{1} << (vec & 63U);
    cpus_[cpu_id].allocated_vectors[word] &= ~bit;
}

bool HardwareRegistry::has_ioport_overlap(std::uint16_t base_port,
                                          std::uint32_t count) const noexcept {
    const std::uint64_t req_start = base_port;
    const std::uint64_t req_end = req_start + count;
    bool overlap = false;
    for (const IoPortRecord& rec : ioports_) {
        if (!rec.active) {
            continue;
        }
        const std::uint64_t rec_start = rec.base_port;
        const std::uint64_t rec_end = rec_start + rec.count;
        if (req_start < rec_end && rec_start < req_end) {
            overlap = true;
            break;
        }
    }
    return overlap;
}

void HardwareRegistry::reclaim_irq_entry(std::uint32_t idx) noexcept {
    IrqRecord& entry = irqs_[idx];
    if (!entry.active) {
        return;
    }
    if (entry.parent_cap.is_valid()) {
        // Revoke client copies and BoundDeviceIrq/BoundLegacyIrq first, then sanitize handler state.
        (void)kproto::cnode::revoke(sys::CPTR_ROOT, entry.parent_cap.cptr());
        (void)kproto::irq::configure_budget(entry.parent_cap.cptr(), 0, 0);
        (void)kproto::irq::set_notification(entry.parent_cap.cptr(), sys::CPTR_NULL);
        (void)kproto::irq::set_budget_notif(entry.parent_cap.cptr(), sys::CPTR_NULL);
        (void)kproto::irq::bind_sched_node(entry.parent_cap.cptr(), sys::CPTR_NULL);
        entry.parent_cap.reset();
    }
    free_vector(entry.cpu_id, entry.vector);
    if (entry.group_id < group_count_ && groups_[entry.group_id].irq_count > 0) {
        --groups_[entry.group_id].irq_count;
    }
    entry.owner_badge = 0;
    entry.generation = 0;
    entry.group_id = NO_GROUP;
    entry.cpu_id = 0;
    entry.vector = 0;
    entry.active = false;
    if (active_irq_count_ > 0) {
        --active_irq_count_;
    }
}

void HardwareRegistry::reclaim_ioport_entry(std::uint32_t idx) noexcept {
    IoPortRecord& entry = ioports_[idx];
    if (!entry.active) {
        return;
    }
    if (entry.parent_cap.is_valid()) {
        (void)kproto::cnode::revoke(sys::CPTR_ROOT, entry.parent_cap.cptr());
        entry.parent_cap.reset();
    }
    if (entry.group_id < group_count_ && groups_[entry.group_id].ioport_count > 0) {
        --groups_[entry.group_id].ioport_count;
    }
    entry.owner_badge = 0;
    entry.generation = 0;
    entry.group_id = NO_GROUP;
    entry.owner_tag = 0;
    entry.count = 0;
    entry.base_port = 0;
    entry.active = false;
    if (active_ioport_count_ > 0) {
        --active_ioport_count_;
    }
}

void HardwareRegistry::release_fb_internal() noexcept {
    if (fb_.lease_parent.is_valid()) {
        (void)kproto::cnode::revoke(sys::CPTR_ROOT, fb_.lease_parent.cptr());
        fb_.lease_parent.reset();
    }
    fb_.owner_badge = 0;
    fb_.leased = false;
}

ipc::ReplyMessage HardwareRegistry::handle_query_summary(std::uint64_t perms) const noexcept {
    if ((perms & badge::PERM_ENUMERATE) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    const QuerySummaryResp resp{
        .status = static_cast<std::int32_t>(OzError::Success),
        .group_count = group_count_,
        .device_count = device_count_,
        .cpu_count = cpu_count_,
        .active_irq_count = active_irq_count_,
        .active_ioport_count = active_ioport_count_,
        .iommu_pt_levels = iommu_pt_levels_,
        .iommu_enabled = iommu_enabled_ ? 1U : 0U,
        .fb_present = fb_.present ? 1U : 0U,
        .fb_leased = fb_.leased ? 1U : 0U,
    };
    return ipc::ReplyMessage::from_payload(resp);
}

ipc::ReplyMessage HardwareRegistry::handle_get_group_info(
    std::uint64_t perms,
    const ipc::IncomingMessage& req) const noexcept {
    if ((perms & badge::PERM_ENUMERATE) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    const auto payload = req.unpack<GetGroupInfoReq>();
    if (payload.group_id >= group_count_) {
        return status_reply(OzError::NotFound);
    }
    const IommuGroupRecord& grp = groups_[payload.group_id];
    std::uint32_t flags = 0;
    if (grp.all_flr_capable) {
        flags |= GroupInfoFlags::ALL_FLR_CAPABLE;
        if (grp.device_count > 0) {
            flags |= GroupInfoFlags::PASSTHROUGH_ELIGIBLE;
        }
    }
    const GetGroupInfoResp resp{
        .status = static_cast<std::int32_t>(OzError::Success),
        .group_id = grp.group_id,
        .state = grp.state,
        .lease_purpose = grp.lease_purpose,
        .device_count = grp.device_count,
        .flags = flags,
        .irq_count = grp.irq_count,
        .ioport_count = grp.ioport_count,
        .owner_badge = grp.owner_badge,
    };
    return ipc::ReplyMessage::from_payload(resp);
}

ipc::ReplyMessage HardwareRegistry::handle_get_group_device_info(
    std::uint64_t perms,
    const ipc::IncomingMessage& req) const noexcept {
    if ((perms & badge::PERM_ENUMERATE) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    const auto payload = req.unpack<GetGroupDeviceInfoReq>();
    if (payload.group_id >= group_count_) {
        return status_reply(OzError::NotFound);
    }
    const IommuGroupRecord& grp = groups_[payload.group_id];
    if (payload.index >= grp.device_count) {
        return status_reply(OzError::NotFound);
    }
    const DeviceRecord& dev = devices_[grp.device_offset + payload.index];
    const GetGroupDeviceInfoResp resp{
        .status = static_cast<std::int32_t>(OzError::Success),
        .segment_bdf = dev.segment_bdf,
        .vendor_device_id = dev.vendor_device_id,
        .class_code = dev.class_code,
        .device_flags = dev.device_flags,
        .group_id = grp.group_id,
        .index = payload.index,
    };
    return ipc::ReplyMessage::from_payload(resp);
}

ipc::ReplyMessage HardwareRegistry::handle_acquire_group(
    std::uint64_t perms,
    const ipc::IncomingMessage& req) noexcept {
    const auto payload = req.unpack<AcquireGroupReq>();
    const auto purpose = static_cast<LeasePurpose>(payload.purpose);
    if (purpose == LeasePurpose::HostDriver) {
        if ((perms & badge::PERM_LEASE_HOST) == 0) {
            return acquire_group_error_reply(OzError::PermissionDenied, AcquireFailureDetail::None);
        }
    } else if (purpose == LeasePurpose::Passthrough) {
        if ((perms & badge::PERM_LEASE_PASSTHROUGH) == 0) {
            return acquire_group_error_reply(OzError::PermissionDenied, AcquireFailureDetail::None);
        }
    } else {
        return acquire_group_error_reply(OzError::InvalidArgument, AcquireFailureDetail::None);
    }

    if (payload.group_id >= group_count_) {
        return acquire_group_error_reply(OzError::NotFound, AcquireFailureDetail::None);
    }
    IommuGroupRecord& grp = groups_[payload.group_id];
    if (grp.state == static_cast<std::uint8_t>(GroupState::Leased)) {
        return acquire_group_error_reply(OzError::AlreadyExists,
                                         AcquireFailureDetail::AlreadyLeased);
    }
    if (grp.state == static_cast<std::uint8_t>(GroupState::Resetting)) {
        return acquire_group_error_reply(OzError::AlreadyExists,
                                         AcquireFailureDetail::ResetInProgress);
    }
    if (grp.device_count == 0) {
        return acquire_group_error_reply(OzError::InvalidArgument,
                                         AcquireFailureDetail::EmptyGroup);
    }
    if (purpose == LeasePurpose::Passthrough && !grp.all_flr_capable) {
        return acquire_group_error_reply(OzError::NotSupported,
                                         AcquireFailureDetail::FlrRequiredForPassthrough);
    }

    auto parent_slot = rt::RootCSpace::alloc();
    if (!parent_slot.is_ok()) {
        return acquire_group_error_reply(parent_slot.error(), AcquireFailureDetail::None);
    }
    auto client_slot = rt::RootCSpace::alloc();
    if (!client_slot.is_ok()) {
        return acquire_group_error_reply(client_slot.error(), AcquireFailureDetail::None);
    }
    rt::OwnedCPtr lease_parent = std::move(parent_slot.value());
    rt::OwnedCPtr client_cap = std::move(client_slot.value());

    // Derive a per-lease parent from root_group_cap (never revoke root_group_cap directly).
    if (auto res = kproto::cnode::copy(
            sys::CPTR_ROOT, lease_parent.cptr(), grp.root_group_cap.cptr(), LEASE_GROUP_PARENT_RIGHTS);
        !res.is_ok()) {
        return acquire_group_error_reply(res.error(), AcquireFailureDetail::None);
    }
    if (auto res = kproto::cnode::copy(
            sys::CPTR_ROOT, client_cap.cptr(), lease_parent.cptr(), CLIENT_GROUP_RIGHTS);
        !res.is_ok()) {
        (void)kproto::cnode::revoke(sys::CPTR_ROOT, lease_parent.cptr());
        return acquire_group_error_reply(res.error(), AcquireFailureDetail::None);
    }

    grp.lease_group_parent = std::move(lease_parent);
    grp.owner_badge = req.badge;
    grp.lease_purpose = static_cast<std::uint8_t>(purpose);
    grp.state = static_cast<std::uint8_t>(GroupState::Leased);

    pending_rollback_ = PendingRollback{
        .kind = RollbackKind::AcquiredGroup,
        .pad = {},
        .index = payload.group_id,
    };

    const AcquireGroupResp resp{
        .status = static_cast<std::int32_t>(OzError::Success),
        .detail = static_cast<std::uint32_t>(AcquireFailureDetail::None),
        .group_id = grp.group_id,
        .device_count = grp.device_count,
    };
    return ipc::ReplyMessage::with_owned_cap(resp, std::move(client_cap), IpcSendCapMode::COPY_DELETE);
}

ipc::ReplyMessage HardwareRegistry::handle_get_group_device(
    std::uint64_t perms,
    const ipc::IncomingMessage& req) noexcept {
    const auto payload = req.unpack<GetGroupDeviceReq>();
    if (payload.group_id >= group_count_) {
        return status_reply(OzError::NotFound);
    }
    const IommuGroupRecord& grp = groups_[payload.group_id];
    if (grp.state != static_cast<std::uint8_t>(GroupState::Leased)) {
        return status_reply(OzError::InvalidArgument);
    }
    const auto purpose = static_cast<LeasePurpose>(grp.lease_purpose);
    const std::uint64_t needed_perm =
        (purpose == LeasePurpose::Passthrough) ? badge::PERM_LEASE_PASSTHROUGH
                                               : badge::PERM_LEASE_HOST;
    if ((perms & needed_perm) == 0 || grp.owner_badge != req.badge) {
        return status_reply(OzError::PermissionDenied);
    }
    if (payload.index >= grp.device_count) {
        return status_reply(OzError::NotFound);
    }

    const std::uint32_t dev_idx = grp.device_offset + payload.index;
    DeviceRecord& dev = devices_[dev_idx];
    bool created_parent = false;
    rt::OwnedCPtr new_parent{};
    if (!dev.lease_dev_parent.is_valid()) {
        auto parent_slot = rt::RootCSpace::alloc();
        if (!parent_slot.is_ok()) {
            return status_reply(parent_slot.error());
        }
        new_parent = std::move(parent_slot.value());
        if (auto res = kproto::cnode::copy(
                sys::CPTR_ROOT, new_parent.cptr(), dev.root_dev_cap.cptr(), LEASE_DEVICE_PARENT_RIGHTS);
            !res.is_ok()) {
            return status_reply(res.error());
        }
        created_parent = true;
    }

    auto client_slot = rt::RootCSpace::alloc();
    if (!client_slot.is_ok()) {
        if (created_parent) {
            (void)kproto::cnode::revoke(sys::CPTR_ROOT, new_parent.cptr());
        }
        return status_reply(client_slot.error());
    }
    rt::OwnedCPtr client_dev = std::move(client_slot.value());
    const sys::CPtr parent_src = created_parent ? new_parent.cptr() : dev.lease_dev_parent.cptr();
    if (auto res = kproto::cnode::copy(
            sys::CPTR_ROOT, client_dev.cptr(), parent_src, CLIENT_DEVICE_RIGHTS);
        !res.is_ok()) {
        if (created_parent) {
            (void)kproto::cnode::revoke(sys::CPTR_ROOT, new_parent.cptr());
        }
        return status_reply(res.error());
    }

    if (created_parent) {
        dev.lease_dev_parent = std::move(new_parent);
        pending_rollback_ = PendingRollback{
            .kind = RollbackKind::CreatedLeaseDevice,
            .pad = {},
            .index = dev_idx,
        };
    }

    const GetGroupDeviceInfoResp resp{
        .status = static_cast<std::int32_t>(OzError::Success),
        .segment_bdf = dev.segment_bdf,
        .vendor_device_id = dev.vendor_device_id,
        .class_code = dev.class_code,
        .device_flags = dev.device_flags,
        .group_id = grp.group_id,
        .index = payload.index,
    };
    return ipc::ReplyMessage::with_owned_cap(resp, std::move(client_dev), IpcSendCapMode::COPY_DELETE);
}

ipc::ReplyMessage HardwareRegistry::handle_alloc_irq(
    std::uint64_t perms,
    const ipc::IncomingMessage& req) noexcept {
    if ((perms & badge::PERM_ALLOC_IRQ) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    const auto payload = req.unpack<AllocIrqReq>();
    if (payload.cpu_id >= MAX_CPUS || !cpus_[payload.cpu_id].present) {
        return status_reply(OzError::NotFound);
    }
    if (payload.group_id != NO_GROUP) {
        if (payload.group_id >= group_count_) {
            return status_reply(OzError::NotFound);
        }
        const IommuGroupRecord& grp = groups_[payload.group_id];
        if (grp.state != static_cast<std::uint8_t>(GroupState::Leased)) {
            return status_reply(OzError::InvalidArgument);
        }
        if (grp.owner_badge != req.badge) {
            return status_reply(OzError::PermissionDenied);
        }
    }

    const std::uint32_t idx = alloc_irq_slot();
    if (idx == INVALID_INDEX) {
        return status_reply(OzError::OutOfSlots);
    }
    std::uint8_t vec = 0;
    if (!alloc_vector(payload.cpu_id, vec)) {
        return status_reply(OzError::OutOfSlots);
    }

    auto parent_slot = rt::RootCSpace::alloc();
    if (!parent_slot.is_ok()) {
        free_vector(payload.cpu_id, vec);
        return status_reply(parent_slot.error());
    }
    auto client_slot = rt::RootCSpace::alloc();
    if (!client_slot.is_ok()) {
        free_vector(payload.cpu_id, vec);
        return status_reply(client_slot.error());
    }
    rt::OwnedCPtr parent_irq = std::move(parent_slot.value());
    rt::OwnedCPtr client_irq = std::move(client_slot.value());

    if (auto res = kproto::cpu::create_irq_handler(
            cpus_[payload.cpu_id].core_cptr, vec, parent_irq.cptr());
        !res.is_ok()) {
        free_vector(payload.cpu_id, vec);
        return status_reply(res.error());
    }
    if (auto res = kproto::cnode::copy(
            sys::CPTR_ROOT, client_irq.cptr(), parent_irq.cptr(), CLIENT_IRQ_RIGHTS);
        !res.is_ok()) {
        (void)kproto::cnode::revoke(sys::CPTR_ROOT, parent_irq.cptr());
        free_vector(payload.cpu_id, vec);
        return status_reply(res.error());
    }

    const std::uint64_t gen = next_generation();
    IrqRecord& entry = irqs_[idx];
    entry.parent_cap = std::move(parent_irq);
    entry.owner_badge = req.badge;
    entry.generation = gen;
    entry.group_id = payload.group_id;
    entry.cpu_id = payload.cpu_id;
    entry.vector = vec;
    entry.active = true;
    ++active_irq_count_;
    if (payload.group_id != NO_GROUP) {
        ++groups_[payload.group_id].irq_count;
    }

    pending_rollback_ = PendingRollback{
        .kind = RollbackKind::AllocatedIrq,
        .pad = {},
        .index = idx,
    };

    const AllocIrqResp resp{
        .status = static_cast<std::int32_t>(OzError::Success),
        .cpu_id = payload.cpu_id,
        .irq_token = make_token(gen, idx),
        .vector = vec,
        .group_id = payload.group_id,
    };
    return ipc::ReplyMessage::with_owned_cap(resp, std::move(client_irq), IpcSendCapMode::COPY_DELETE);
}

ipc::ReplyMessage HardwareRegistry::handle_release_irq(
    std::uint64_t perms,
    const ipc::IncomingMessage& req) noexcept {
    if ((perms & badge::PERM_ALLOC_IRQ) == 0 && (perms & badge::PERM_FORCE_RESET) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    const auto payload = req.unpack<ReleaseIrqReq>();
    std::uint32_t idx = 0;
    std::uint64_t gen = 0;
    if (!decode_token(payload.irq_token, MAX_IRQ_ENTRIES, idx, gen)) {
        return status_reply(OzError::NotFound);
    }
    const IrqRecord& entry = irqs_[idx];
    if (!entry.active || entry.generation != gen) {
        return status_reply(OzError::NotFound);
    }
    if (entry.owner_badge != req.badge && (perms & badge::PERM_FORCE_RESET) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    reclaim_irq_entry(idx);
    return status_reply(OzError::Success);
}

ipc::ReplyMessage HardwareRegistry::handle_acquire_ioport_range(
    std::uint64_t perms,
    const ipc::IncomingMessage& req) noexcept {
    if ((perms & badge::PERM_LEASE_IOPORT) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    const auto payload = req.unpack<AcquireIOPortRangeReq>();
    if (payload.count == 0 || payload.count > IOPORT_HIGH_END) {
        return status_reply(OzError::InvalidArgument);
    }
    if (payload.group_id != NO_GROUP) {
        if (payload.group_id >= group_count_) {
            return status_reply(OzError::NotFound);
        }
        const IommuGroupRecord& grp = groups_[payload.group_id];
        if (grp.state != static_cast<std::uint8_t>(GroupState::Leased)) {
            return status_reply(OzError::InvalidArgument);
        }
        if (grp.owner_badge != req.badge) {
            return status_reply(OzError::PermissionDenied);
        }
    }

    const std::uint64_t start = payload.base_port;
    const std::uint64_t end = start + payload.count;
    sys::CPtr root_port = sys::CPTR_NULL;
    if (end <= IOPORT_LOW_END) {
        root_port = ioport_low_;
    } else if (start >= IOPORT_HIGH_BASE && end <= IOPORT_HIGH_END) {
        root_port = ioport_high_;
    } else {
        return status_reply(OzError::InvalidArgument);
    }
    if (root_port.is_null()) {
        return status_reply(OzError::NotFound);
    }
    if (has_ioport_overlap(payload.base_port, payload.count)) {
        return status_reply(OzError::AlreadyExists);
    }

    const std::uint32_t idx = alloc_ioport_slot();
    if (idx == INVALID_INDEX) {
        return status_reply(OzError::OutOfSlots);
    }

    auto parent_slot = rt::RootCSpace::alloc();
    if (!parent_slot.is_ok()) {
        return status_reply(parent_slot.error());
    }
    auto client_slot = rt::RootCSpace::alloc();
    if (!client_slot.is_ok()) {
        return status_reply(client_slot.error());
    }
    rt::OwnedCPtr parent_io = std::move(parent_slot.value());
    rt::OwnedCPtr client_io = std::move(client_slot.value());

    if (auto res = kproto::ioport::create(root_port, payload.base_port, payload.count, parent_io.cptr());
        !res.is_ok()) {
        return status_reply(res.error());
    }
    if (auto res = kproto::cnode::copy(
            sys::CPTR_ROOT, client_io.cptr(), parent_io.cptr(), CLIENT_IOPORT_RIGHTS);
        !res.is_ok()) {
        (void)kproto::cnode::revoke(sys::CPTR_ROOT, parent_io.cptr());
        return status_reply(res.error());
    }

    const std::uint64_t gen = next_generation();
    IoPortRecord& entry = ioports_[idx];
    entry.parent_cap = std::move(parent_io);
    entry.owner_badge = req.badge;
    entry.generation = gen;
    entry.group_id = payload.group_id;
    entry.owner_tag = payload.owner_tag;
    entry.count = payload.count;
    entry.base_port = payload.base_port;
    entry.active = true;
    ++active_ioport_count_;
    if (payload.group_id != NO_GROUP) {
        ++groups_[payload.group_id].ioport_count;
    }

    pending_rollback_ = PendingRollback{
        .kind = RollbackKind::AcquiredIoPort,
        .pad = {},
        .index = idx,
    };

    const AcquireIOPortRangeResp resp{
        .status = static_cast<std::int32_t>(OzError::Success),
        .count = payload.count,
        .port_token = make_token(gen, idx),
        .base_port = payload.base_port,
        .reserved16 = 0,
        .group_id = payload.group_id,
    };
    return ipc::ReplyMessage::with_owned_cap(resp, std::move(client_io), IpcSendCapMode::COPY_DELETE);
}

ipc::ReplyMessage HardwareRegistry::handle_release_ioport_range(
    std::uint64_t perms,
    const ipc::IncomingMessage& req) noexcept {
    if ((perms & badge::PERM_LEASE_IOPORT) == 0 && (perms & badge::PERM_FORCE_RESET) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    const auto payload = req.unpack<ReleaseIOPortRangeReq>();
    std::uint32_t idx = 0;
    std::uint64_t gen = 0;
    if (!decode_token(payload.port_token, MAX_IOPORT_ENTRIES, idx, gen)) {
        return status_reply(OzError::NotFound);
    }
    const IoPortRecord& entry = ioports_[idx];
    if (!entry.active || entry.generation != gen) {
        return status_reply(OzError::NotFound);
    }
    if (entry.owner_badge != req.badge && (perms & badge::PERM_FORCE_RESET) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    reclaim_ioport_entry(idx);
    return status_reply(OzError::Success);
}

ipc::ReplyMessage HardwareRegistry::handle_acquire_framebuffer(
    std::uint64_t perms,
    const ipc::IncomingMessage& req) noexcept {
    if ((perms & badge::PERM_LEASE_FB) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    if (!fb_.present) {
        return status_reply(OzError::NotFound);
    }
    if (fb_.leased) {
        return status_reply(OzError::AlreadyExists);
    }

    auto parent_slot = rt::RootCSpace::alloc();
    if (!parent_slot.is_ok()) {
        return status_reply(parent_slot.error());
    }
    auto client_slot = rt::RootCSpace::alloc();
    if (!client_slot.is_ok()) {
        return status_reply(client_slot.error());
    }
    rt::OwnedCPtr lease_parent = std::move(parent_slot.value());
    rt::OwnedCPtr client_fb = std::move(client_slot.value());

    if (auto res = kproto::cnode::copy(
            sys::CPTR_ROOT, lease_parent.cptr(), fb_.root_cap.cptr(), LEASE_FB_PARENT_RIGHTS);
        !res.is_ok()) {
        return status_reply(res.error());
    }
    if (auto res = kproto::cnode::copy(
            sys::CPTR_ROOT, client_fb.cptr(), lease_parent.cptr(), CLIENT_FB_RIGHTS);
        !res.is_ok()) {
        (void)kproto::cnode::revoke(sys::CPTR_ROOT, lease_parent.cptr());
        return status_reply(res.error());
    }

    fb_.lease_parent = std::move(lease_parent);
    fb_.owner_badge = req.badge;
    fb_.leased = true;

    pending_rollback_ = PendingRollback{
        .kind = RollbackKind::AcquiredFrameBuffer,
        .pad = {},
        .index = 0,
    };

    const AcquireFrameBufferResp resp{
        .status = static_cast<std::int32_t>(OzError::Success),
        .width = fb_.width,
        .phys_addr = fb_.phys_addr,
        .size_bytes = fb_.size_bytes,
        .height = fb_.height,
        .reserved = 0,
    };
    return ipc::ReplyMessage::with_owned_cap(resp, std::move(client_fb), IpcSendCapMode::COPY_DELETE);
}

ipc::ReplyMessage HardwareRegistry::handle_release_framebuffer(
    std::uint64_t perms,
    const ipc::IncomingMessage& req) noexcept {
    if ((perms & badge::PERM_LEASE_FB) == 0 && (perms & badge::PERM_FORCE_RESET) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    if (!fb_.present || !fb_.leased) {
        return status_reply(OzError::InvalidArgument);
    }
    if (fb_.owner_badge != req.badge && (perms & badge::PERM_FORCE_RESET) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    release_fb_internal();
    return status_reply(OzError::Success);
}

ipc::ReplyMessage HardwareRegistry::handle_begin_reset(
    std::uint64_t perms,
    const ipc::IncomingMessage& req) noexcept {
    if ((perms & badge::PERM_RESET) == 0) {
        return status_reply(OzError::PermissionDenied);
    }
    const auto payload = req.unpack<ResetGroupReq>();
    if (payload.group_id >= group_count_) {
        return status_reply(OzError::NotFound);
    }
    IommuGroupRecord& grp = groups_[payload.group_id];
    if (grp.state == static_cast<std::uint8_t>(GroupState::Free)) {
        return status_reply(OzError::InvalidArgument);
    }
    if (grp.state == static_cast<std::uint8_t>(GroupState::Resetting)) {
        return status_reply(OzError::AlreadyExists);
    }
    if (grp.owner_badge != req.badge && (perms & badge::PERM_FORCE_RESET) == 0) {
        return status_reply(OzError::PermissionDenied);
    }

    // 1. Revoke per-lease group and device parent caps (never root_group_cap / root_dev_cap).
    if (grp.lease_group_parent.is_valid()) {
        (void)kproto::cnode::revoke(sys::CPTR_ROOT, grp.lease_group_parent.cptr());
        grp.lease_group_parent.reset();
    }
    for (std::uint32_t i = 0; i < grp.device_count; ++i) {
        DeviceRecord& dev = devices_[grp.device_offset + i];
        if (dev.lease_dev_parent.is_valid()) {
            (void)kproto::cnode::revoke(sys::CPTR_ROOT, dev.lease_dev_parent.cptr());
            dev.lease_dev_parent.reset();
        }
    }

    // 2. Reclaim all IRQs and IOPort ranges bound to this group.
    std::uint32_t revoked_irqs = 0;
    for (std::uint32_t i = 0; i < MAX_IRQ_ENTRIES; ++i) {
        if (irqs_[i].active && irqs_[i].group_id == grp.group_id) {
            reclaim_irq_entry(i);
            ++revoked_irqs;
        }
    }
    std::uint32_t revoked_ioports = 0;
    for (std::uint32_t i = 0; i < MAX_IOPORT_ENTRIES; ++i) {
        if (ioports_[i].active && ioports_[i].group_id == grp.group_id) {
            reclaim_ioport_entry(i);
            ++revoked_ioports;
        }
    }

    // 3. Quiesce group fault notification, endpoint bus masters, and MSI slots.
    (void)kproto::device::group_set_fault_notification(
        grp.root_group_cap.cptr(), sys::CPTR_NULL, 0, 0);
    for (std::uint32_t i = 0; i < grp.device_count; ++i) {
        DeviceRecord& dev = devices_[grp.device_offset + i];
        (void)kproto::device::set_bus_master(dev.root_dev_cap.cptr(), false);
        for (std::uint32_t m = 0; m < MAX_DEVICE_IRQS; ++m) {
            (void)kproto::device::configure_msi(dev.root_dev_cap.cptr(), m, sys::CPTR_NULL);
        }
    }

    // 4. Unbind IOAS before initiating FLR so on_ioas_cslot_released never touches config space
    //    during the 100ms FLR window while VT-d context entries are immediately cleared.
    (void)kproto::device::group_unbind_ioas(grp.root_group_cap.cptr());

    // 5. Initiate non-blocking FLR phase 0 on FLR-capable endpoints.
    std::uint32_t flr_count = 0;
    for (std::uint32_t i = 0; i < grp.device_count; ++i) {
        DeviceRecord& dev = devices_[grp.device_offset + i];
        if (!dev.flr_capable) {
            dev.flr_state = static_cast<std::uint8_t>(FlrState::NotApplicable);
            continue;
        }
        auto rst = kproto::device::reset(dev.root_dev_cap.cptr(), 0);
        if (rst.is_ok()) {
            dev.flr_state = static_cast<std::uint8_t>(FlrState::InProgress);
            ++flr_count;
        } else if (rst.error() == OzError::AlreadyExists) {
            dev.flr_state = static_cast<std::uint8_t>(FlrState::PendingStart);
            ++flr_count;
        } else {
            dev.flr_state = static_cast<std::uint8_t>(FlrState::NotApplicable);
        }
    }

    grp.state = static_cast<std::uint8_t>(GroupState::Resetting);

    const BeginResetResp resp{
        .status = static_cast<std::int32_t>(OzError::Success),
        .flr_device_count = flr_count,
        .revoked_irq_count = revoked_irqs,
        .revoked_ioport_count = revoked_ioports,
    };
    return ipc::ReplyMessage::from_payload(resp);
}

ipc::ReplyMessage HardwareRegistry::handle_finish_reset(
    std::uint64_t perms,
    const ipc::IncomingMessage& req) noexcept {
    if ((perms & badge::PERM_RESET) == 0) {
        return finish_reset_resp(OzError::PermissionDenied, 0, 0);
    }
    const auto payload = req.unpack<ResetGroupReq>();
    if (payload.group_id >= group_count_) {
        return finish_reset_resp(OzError::NotFound, 0, 0);
    }
    IommuGroupRecord& grp = groups_[payload.group_id];
    if (grp.state != static_cast<std::uint8_t>(GroupState::Resetting)) {
        return finish_reset_resp(OzError::InvalidArgument, 0, 0);
    }
    if (grp.owner_badge != req.badge && (perms & badge::PERM_FORCE_RESET) == 0) {
        return finish_reset_resp(OzError::PermissionDenied, 0, 0);
    }

    std::uint32_t remaining_flr = 0;
    for (std::uint32_t i = 0; i < grp.device_count; ++i) {
        DeviceRecord& dev = devices_[grp.device_offset + i];
        const auto st = static_cast<FlrState>(dev.flr_state);
        if (st == FlrState::PendingStart) {
            auto rst0 = kproto::device::reset(dev.root_dev_cap.cptr(), 0);
            if (rst0.is_ok()) {
                dev.flr_state = static_cast<std::uint8_t>(FlrState::InProgress);
                ++remaining_flr;
            } else if (rst0.error() == OzError::AlreadyExists) {
                ++remaining_flr;
            } else {
                dev.flr_state = static_cast<std::uint8_t>(FlrState::NotApplicable);
            }
        } else if (st == FlrState::InProgress) {
            auto rst1 = kproto::device::reset(dev.root_dev_cap.cptr(), 1);
            if (rst1.is_ok()) {
                dev.flr_state = static_cast<std::uint8_t>(FlrState::Done);
            } else if (rst1.error() == OzError::AlreadyExists) {
                ++remaining_flr;
            } else {
                return finish_reset_resp(rst1.error(), 0, remaining_flr + 1);
            }
        }
    }

    if (remaining_flr > 0) {
        return finish_reset_resp(OzError::WouldBlock, SYS_ERR_BUSY, remaining_flr);
    }

    // Confirm IOAS is unbound before returning group to Free state.
    auto unbind_res = kproto::device::group_unbind_ioas(grp.root_group_cap.cptr());
    if (!unbind_res.is_ok() && unbind_res.error() != OzError::InvalidArgument) {
        return finish_reset_resp(unbind_res.error(), 0, 0);
    }

    for (std::uint32_t i = 0; i < grp.device_count; ++i) {
        devices_[grp.device_offset + i].flr_state =
            static_cast<std::uint8_t>(FlrState::NotApplicable);
    }
    grp.owner_badge = 0;
    grp.lease_purpose = static_cast<std::uint8_t>(LeasePurpose::None);
    grp.state = static_cast<std::uint8_t>(GroupState::Free);
    return finish_reset_resp(OzError::Success, 0, 0);
}

ipc::ReplyMessage HardwareRegistry::handle_request(ipc::IncomingMessage& req) noexcept {
    pending_rollback_ = PendingRollback{};
    bool badge_valid = false;
    const std::uint64_t perms = badge::effective_perms(req.badge, badge_valid);
    if (!badge_valid) {
        return status_reply(OzError::PermissionDenied);
    }

    const auto op = static_cast<Op>(req.data[0] & 0xFFFFFFFFULL);
    switch (op) {
        case Op::QuerySummary:
            return handle_query_summary(perms);
        case Op::GetGroupInfo:
            return handle_get_group_info(perms, req);
        case Op::GetGroupDeviceInfo:
            return handle_get_group_device_info(perms, req);
        case Op::AcquireGroup:
            return handle_acquire_group(perms, req);
        case Op::GetGroupDevice:
            return handle_get_group_device(perms, req);
        case Op::AllocIrq:
            return handle_alloc_irq(perms, req);
        case Op::ReleaseIrq:
            return handle_release_irq(perms, req);
        case Op::AcquireIOPortRange:
            return handle_acquire_ioport_range(perms, req);
        case Op::ReleaseIOPortRange:
            return handle_release_ioport_range(perms, req);
        case Op::AcquireFrameBuffer:
            return handle_acquire_framebuffer(perms, req);
        case Op::ReleaseFrameBuffer:
            return handle_release_framebuffer(perms, req);
        case Op::BeginReset:
            return handle_begin_reset(perms, req);
        case Op::FinishReset:
            return handle_finish_reset(perms, req);
        default:
            return status_reply(OzError::InvalidArgument);
    }
}

sys::Message HardwareRegistry::handle_reply_error(OzError err,
                                                  const sys::Message& /*failed*/) noexcept {
    const PendingRollback rb = pending_rollback_;
    pending_rollback_ = PendingRollback{};

    switch (rb.kind) {
        case RollbackKind::AcquiredGroup:
            if (rb.index < group_count_) {
                IommuGroupRecord& grp = groups_[rb.index];
                if (grp.lease_group_parent.is_valid()) {
                    (void)kproto::cnode::revoke(sys::CPTR_ROOT, grp.lease_group_parent.cptr());
                    grp.lease_group_parent.reset();
                }
                grp.owner_badge = 0;
                grp.lease_purpose = static_cast<std::uint8_t>(LeasePurpose::None);
                grp.state = static_cast<std::uint8_t>(GroupState::Free);
            }
            break;
        case RollbackKind::CreatedLeaseDevice:
            if (rb.index < device_count_) {
                DeviceRecord& dev = devices_[rb.index];
                if (dev.lease_dev_parent.is_valid()) {
                    (void)kproto::cnode::revoke(sys::CPTR_ROOT, dev.lease_dev_parent.cptr());
                    dev.lease_dev_parent.reset();
                }
            }
            break;
        case RollbackKind::AllocatedIrq:
            if (rb.index < MAX_IRQ_ENTRIES) {
                reclaim_irq_entry(rb.index);
            }
            break;
        case RollbackKind::AcquiredIoPort:
            if (rb.index < MAX_IOPORT_ENTRIES) {
                reclaim_ioport_entry(rb.index);
            }
            break;
        case RollbackKind::AcquiredFrameBuffer:
            release_fb_internal();
            break;
        case RollbackKind::None:
        default:
            break;
    }

    const StatusResp resp{
        .status = static_cast<std::int32_t>(err),
        .reserved = 0,
    };
    return ipc::pack(resp);
}

} // namespace oz::hwman
