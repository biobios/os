#pragma once

#include <oz/hwman/protocol.hpp>
#include <oz/ipc/ipc.hpp>
#include <oz/rt/owned_cptr.hpp>
#include <oz/sys/cptr.hpp>
#include <cstdint>

namespace oz::hwman {

enum class FlrState : std::uint8_t {
    NotApplicable = 0,
    PendingStart = 1,
    InProgress = 2,
    Done = 3,
};

struct IommuGroupRecord {
    rt::OwnedCPtr root_group_cap{};
    rt::OwnedCPtr lease_group_parent{};
    std::uint64_t owner_badge{0};
    std::uint32_t group_id{0};
    std::uint32_t device_offset{0};
    std::uint32_t device_count{0};
    std::uint32_t irq_count{0};
    std::uint32_t ioport_count{0};
    std::uint8_t state{static_cast<std::uint8_t>(GroupState::Free)};
    std::uint8_t lease_purpose{static_cast<std::uint8_t>(LeasePurpose::None)};
    bool all_flr_capable{false};
    std::uint8_t pad{0};
};
static_assert(sizeof(IommuGroupRecord) == 48);

struct DeviceRecord {
    rt::OwnedCPtr root_dev_cap{};
    rt::OwnedCPtr lease_dev_parent{};
    std::uint64_t device_flags{0};
    std::uint32_t segment_bdf{0};
    std::uint32_t vendor_device_id{0};
    std::uint32_t class_code{0};
    std::uint8_t flr_state{static_cast<std::uint8_t>(FlrState::NotApplicable)};
    bool flr_capable{false};
    std::uint8_t pad[2]{};
};
static_assert(sizeof(DeviceRecord) == 40);

struct CpuIrqPool {
    std::uint64_t allocated_vectors[4]{};
    sys::CPtr core_cptr{sys::CPTR_NULL};
    std::uint32_t cpu_id{0};
    std::uint32_t apic_id{0};
    bool present{false};
    std::uint8_t pad[7]{};
};
static_assert(sizeof(CpuIrqPool) == 56);

struct IrqRecord {
    rt::OwnedCPtr parent_cap{};
    std::uint64_t owner_badge{0};
    std::uint64_t generation{0};
    std::uint32_t group_id{NO_GROUP};
    std::uint32_t cpu_id{0};
    std::uint8_t vector{0};
    bool active{false};
    std::uint8_t pad[6]{};
};
static_assert(sizeof(IrqRecord) == 40);

struct IoPortRecord {
    rt::OwnedCPtr parent_cap{};
    std::uint64_t owner_badge{0};
    std::uint64_t generation{0};
    std::uint32_t group_id{NO_GROUP};
    std::uint32_t owner_tag{0};
    std::uint32_t count{0};
    std::uint16_t base_port{0};
    bool active{false};
    std::uint8_t pad{0};
};
static_assert(sizeof(IoPortRecord) == 40);

struct FrameBufferLease {
    rt::OwnedCPtr root_cap{};
    rt::OwnedCPtr lease_parent{};
    std::uint64_t owner_badge{0};
    std::uint64_t phys_addr{0};
    std::uint64_t size_bytes{0};
    std::uint32_t width{0};
    std::uint32_t height{0};
    bool present{false};
    bool leased{false};
    std::uint8_t pad[6]{};
};
static_assert(sizeof(FrameBufferLease) == 56);

class HardwareRegistry {
public:
    HardwareRegistry() noexcept = default;
    HardwareRegistry(const HardwareRegistry&) = delete;
    HardwareRegistry& operator=(const HardwareRegistry&) = delete;

    [[nodiscard]] bool init_device_control(sys::CPtr dev_ctrl) noexcept;
    [[nodiscard]] bool register_cpu_core(sys::CPtr core_cptr) noexcept;
    [[nodiscard]] bool register_ioport_low(sys::CPtr port_cptr) noexcept;
    [[nodiscard]] bool register_ioport_high(sys::CPtr port_cptr) noexcept;
    [[nodiscard]] bool register_framebuffer(sys::CPtr fb_cptr, std::uint32_t flags) noexcept;

    [[nodiscard]] std::uint32_t group_count() const noexcept { return group_count_; }
    [[nodiscard]] std::uint32_t device_count() const noexcept { return device_count_; }
    [[nodiscard]] std::uint32_t cpu_count() const noexcept { return cpu_count_; }

    [[nodiscard]] ipc::ReplyMessage handle_request(ipc::IncomingMessage& req) noexcept;
    [[nodiscard]] sys::Message handle_reply_error(OzError err,
                                                  const sys::Message& failed) noexcept;

private:
    enum class RollbackKind : std::uint8_t {
        None = 0,
        AcquiredGroup = 1,
        CreatedLeaseDevice = 2,
        AllocatedIrq = 3,
        AcquiredIoPort = 4,
        AcquiredFrameBuffer = 5,
    };

    struct PendingRollback {
        RollbackKind kind{RollbackKind::None};
        std::uint8_t pad[3]{};
        std::uint32_t index{0};
    };

    [[nodiscard]] std::uint64_t next_generation() noexcept;
    [[nodiscard]] std::uint32_t alloc_irq_slot() const noexcept;
    [[nodiscard]] std::uint32_t alloc_ioport_slot() const noexcept;
    [[nodiscard]] bool alloc_vector(std::uint32_t cpu_id, std::uint8_t& out_vec) noexcept;
    void free_vector(std::uint32_t cpu_id, std::uint8_t vec) noexcept;
    [[nodiscard]] bool has_ioport_overlap(std::uint16_t base_port,
                                          std::uint32_t count) const noexcept;
    void reclaim_irq_entry(std::uint32_t idx) noexcept;
    void reclaim_ioport_entry(std::uint32_t idx) noexcept;
    void release_fb_internal() noexcept;

    [[nodiscard]] ipc::ReplyMessage handle_query_summary(std::uint64_t perms) const noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_get_group_info(
        std::uint64_t perms,
        const ipc::IncomingMessage& req) const noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_get_group_device_info(
        std::uint64_t perms,
        const ipc::IncomingMessage& req) const noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_acquire_group(
        std::uint64_t perms,
        const ipc::IncomingMessage& req) noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_get_group_device(
        std::uint64_t perms,
        const ipc::IncomingMessage& req) noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_alloc_irq(
        std::uint64_t perms,
        const ipc::IncomingMessage& req) noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_release_irq(
        std::uint64_t perms,
        const ipc::IncomingMessage& req) noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_acquire_ioport_range(
        std::uint64_t perms,
        const ipc::IncomingMessage& req) noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_release_ioport_range(
        std::uint64_t perms,
        const ipc::IncomingMessage& req) noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_acquire_framebuffer(
        std::uint64_t perms,
        const ipc::IncomingMessage& req) noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_release_framebuffer(
        std::uint64_t perms,
        const ipc::IncomingMessage& req) noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_begin_reset(
        std::uint64_t perms,
        const ipc::IncomingMessage& req) noexcept;
    [[nodiscard]] ipc::ReplyMessage handle_finish_reset(
        std::uint64_t perms,
        const ipc::IncomingMessage& req) noexcept;

    IommuGroupRecord groups_[MAX_IOMMU_GROUPS]{};
    DeviceRecord devices_[MAX_DEVICES]{};
    CpuIrqPool cpus_[MAX_CPUS]{};
    IrqRecord irqs_[MAX_IRQ_ENTRIES]{};
    IoPortRecord ioports_[MAX_IOPORT_ENTRIES]{};
    FrameBufferLease fb_{};
    sys::CPtr dev_ctrl_{sys::CPTR_NULL};
    sys::CPtr ioport_low_{sys::CPTR_NULL};
    sys::CPtr ioport_high_{sys::CPTR_NULL};
    std::uint64_t next_gen_{1};
    std::uint32_t group_count_{0};
    std::uint32_t device_count_{0};
    std::uint32_t cpu_count_{0};
    std::uint32_t active_irq_count_{0};
    std::uint32_t active_ioport_count_{0};
    std::uint8_t iommu_pt_levels_{0};
    bool iommu_enabled_{false};
    PendingRollback pending_rollback_{};
};

} // namespace oz::hwman
